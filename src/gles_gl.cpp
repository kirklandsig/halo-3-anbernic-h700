// port/sdk/d3d/gles_gl.cpp (H700 port): run-time loading of EGL and OpenGL ES 3.2 (gles_gl.h). GL entry points come from
// eglGetProcAddress, then libGLESv2's own symbols (Mali's eglGetProcAddress returns core GL functions too; Mesa's only
// extensions). Host code (halo3_gpu).
#include "gles_gl.h"
#include "../runtime/port_runtime.h"

#include <dlfcn.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

s_gles_funcs g_gl, g_gl_direct;

// placement new without <new> (the ARM64 sysroot has no C++ library headers): a tagged form of our own
struct s_in_place {};
inline void *operator new(size_t, void *at, s_in_place) noexcept { return at; }
inline void operator delete(void *, void *, s_in_place) noexcept {}

namespace {
bool g_stubs; // gles_thread_enable installed them
}

extern "C" int gles_load(const char **missing)
{
    static void *egl, *gles;
    if (g_stubs)
        return 1; // (loaded, and g_gl is the stubs)
    if (!egl)
        egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!egl)
        egl = dlopen("libEGL.so", RTLD_NOW | RTLD_GLOBAL);
    if (!gles)
        gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
    if (!gles)
        gles = dlopen("libGLESv2.so", RTLD_NOW | RTLD_GLOBAL);
    if (!egl || !gles) {
        *missing = !egl ? "libEGL.so.1" : "libGLESv2.so.2";
        return 0;
    }
#define LOAD_EGL(ret, name, args) g_gl.name = (ret(*) args)dlsym(egl, #name);
    GLES_EGL_FUNCS(LOAD_EGL)
#undef LOAD_EGL
#define CHECK_EGL(ret, name, args)                                                                                     \
    if (!g_gl.name) {                                                                                                  \
        *missing = #name;                                                                                              \
        return 0;                                                                                                      \
    }
    GLES_EGL_FUNCS(CHECK_EGL)
#undef CHECK_EGL
    g_gl.eglGetPlatformDisplayEXT =
        (EGLDisplay(*)(EGLenum, void *, const EGLint *))g_gl.eglGetProcAddress("eglGetPlatformDisplayEXT");
#define LOAD_GL(ret, name, args)                                                                                       \
    g_gl.name = (ret(*) args)g_gl.eglGetProcAddress(#name);                                                            \
    if (!g_gl.name)                                                                                                    \
        g_gl.name = (ret(*) args)dlsym(gles, #name);                                                                   \
    if (!g_gl.name) {                                                                                                  \
        *missing = #name;                                                                                              \
        return 0;                                                                                                      \
    }
    GLES_GL_FUNCS(LOAD_GL)
#undef LOAD_GL
    g_gl.glBufferStorageEXT = (decltype(g_gl.glBufferStorageEXT))g_gl.eglGetProcAddress("glBufferStorageEXT");
    g_gl.glDebugMessageCallback = (decltype(g_gl.glDebugMessageCallback))g_gl.eglGetProcAddress("glDebugMessageCallback");
    if (!g_gl.glDebugMessageCallback)
        g_gl.glDebugMessageCallback = (decltype(g_gl.glDebugMessageCallback))g_gl.eglGetProcAddress("glDebugMessageCallbackKHR");
    g_gl.glPrimitiveBoundingBox = (decltype(g_gl.glPrimitiveBoundingBox))g_gl.eglGetProcAddress("glPrimitiveBoundingBox");
    return 1;
}

// ---- HALO3_GLES_THREAD (default on): the recording thread's GL calls on a GL thread of their own ----
//
// The recording thread (the frontend's translation and the backend) spends about half its time inside the Mali driver
// (H700 combat: ~30 of ~55 ms a frame, most of it in glDrawElements). With its calls queued, the GL thread runs the
// driver while the recording thread goes on to the next draws. On the deferred thread (the one producer), a call with
// no result and by-value arguments is queued (the arrays a few read are copied with them); any other call waits for the
// GL thread to run everything queued before it, then it, and returns its result. Fences are proxies (a frame's fence
// costs no wait). Other threads call the driver directly; their deletes first drain the queue (no queued bind may meet
// a deleted name).

namespace {

constexpr uint32_t k_ring_bytes = 16u << 20; // a combat frame's calls are ~0.3 MB
constexpr uint32_t k_align = 16;
constexpr uint32_t k_done_batch = 32;        // the GL thread publishes its progress every this many calls (and when idle)

struct s_entry {
    void (*run)(s_entry *); // 0: skip to the ring's start
    uint32_t size;          // bytes, this header included, a multiple of k_align
    int32_t id;             // the GL function, for HALO3_GLES_THREAD_TIMING
};
static_assert(sizeof(s_entry) == 16, "an entry's header");

#define GLES_ID(ret, name, args) k_id_##name,
enum : int { GLES_EGL_FUNCS(GLES_ID) GLES_GL_FUNCS(GLES_ID) k_id_glBufferStorageEXT, k_id_drain, k_id_call, k_id_post,
             k_id_label, k_id_idle, k_id_count };
#undef GLES_ID
#define GLES_NAME(ret, name, args) #name,
const char *const k_names[] = { GLES_EGL_FUNCS(GLES_NAME) GLES_GL_FUNCS(GLES_NAME) "glBufferStorageEXT", "drain",
                                 "gles_thread_call", "gles_thread_post", "gles_thread_label", "gl_idle" };
#undef GLES_NAME
constexpr uint32_t k_passes = 40; // HALO3_GLES_THREAD_TIMING's by-pass report: a frame's framebuffer binds

// (cache lines: what one thread writes on every call apart from what the other reads)
struct s_queue {
    uint8_t *ring;                  // set before the GL thread starts
    bool started, timing;
    alignas(64) uint64_t pos;       // producer only: bytes written (committed or not)
    uint64_t done_seen;             // producer only: `done` when last read
    uint32_t queued;                // producer only: calls since the last report
    alignas(64) uint64_t written;   // bytes committed (the producer's release)
    alignas(64) uint64_t done;      // bytes run (the GL thread's release, every k_done_batch calls)
    alignas(64) uint32_t sleeping;  // the GL thread waits on `wake`
    uint32_t wake;
    alignas(64) uint32_t syncs[k_id_count], others[k_id_count]; // since the last report: waits; other threads' calls
    uint64_t sync_ns[k_id_count];                               // and the time the waits took
    uint64_t run_ns[k_id_count];                                // HALO3_GLES_THREAD_TIMING=1: the GL thread's time in each
    uint64_t cpu_ns[k_id_count];                                // (and its CPU time, for the few cpu_timed ones)
    uint32_t runs[k_id_count];
    // ... and by pass: a frame's n-th glBindFramebuffer (labelled by gles_thread_label) and the calls up to the next,
    // for which pass switch waits for the GPU and what each pass's recording costs
    uint32_t pass, frames;
    uint64_t label, pass_label[k_passes];
    uint64_t pass_ns[k_passes], bind_ns[k_passes], bind_cpu_ns[k_passes];
    uint32_t pass_runs[k_passes];
};
s_queue g_q;

// HALO3_GLES_THREAD_TIMING: the GL thread's last k_events framebuffer binds, copies and swaps, and the times it had no
// calls to run (gl_idle, over 50 us), timed by CLOCK_MONOTONIC_RAW (kbase's clock for the GPU counters: `mali_hwcnt
// SECONDS MS t` lines up with them); written out by gles_thread_timeline. GL thread only.
struct s_event {
    uint64_t start, end, label;
    int32_t id;
};
constexpr uint32_t k_events = 16384;
s_event *g_events;
uint32_t g_event_next;
__thread bool t_defer;
__thread bool t_quiet;  // the GL thread: its calls (gles_thread_call's, posted ones) neither count nor drain
__thread bool t_waiter; // the deferred thread has a context of its own current, for waiting on fences

inline void relax()
{
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __builtin_ia32_pause();
#endif
}
inline void futex_wait(uint32_t *word, uint32_t value) { syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, value, 0, 0, 0); }
inline void futex_wake(uint32_t *word, int count = 1) { syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, 0, 0, 0); }

// A wait that may last a frame: a short spin, then naps (the core goes to the threads with work).
template <typename F> void wait_until(const F &ready)
{
    for (int spin = 0; spin < 200; spin++) {
        if (ready())
            return;
        relax();
    }
    const struct timespec nap = { 0, 50000 };
    while (!ready())
        nanosleep(&nap, 0);
}

uint64_t now_ns(clockid_t clock = CLOCK_MONOTONIC)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// Calls few and long enough for a CPU-time read each (a system call): is their time the driver's work or a wait?
bool cpu_timed(int id)
{
    return id == k_id_glBindFramebuffer || id == k_id_glCopyTexSubImage2D || id == k_id_glDrawArraysInstanced ||
           id == k_id_glReadPixels || id == k_id_glFenceSync || id == k_id_eglSwapBuffers || id == k_id_glClearBufferfv ||
           id == k_id_glInvalidateFramebuffer || id == k_id_glBlitFramebuffer;
}

void run_timed(s_entry *e)
{
    const int id = e->id;
    const bool cpu = cpu_timed(id), bind = id == k_id_glBindFramebuffer;
    if (bind && g_q.pass + 1 < k_passes)
        g_q.pass++;
    const uint32_t pass = g_q.pass;
    const bool event = g_events != 0 && (bind || id == k_id_eglSwapBuffers || id == k_id_glCopyTexSubImage2D ||
                                         id == k_id_glFinish); // (glFinish: HALO3_GLES_PROFILE=1's pass ends)
    const uint64_t raw_start = event ? now_ns(CLOCK_MONOTONIC_RAW) : 0;
    const uint64_t start = now_ns(), cpu_start = cpu ? now_ns(CLOCK_THREAD_CPUTIME_ID) : 0;
    e->run(e);
    const uint64_t wall = now_ns() - start;
    if (event) {
        s_event &v = g_events[g_event_next++ % k_events];
        v.start = raw_start;
        v.end = now_ns(CLOCK_MONOTONIC_RAW);
        v.label = g_q.label;
        v.id = id;
    }
    g_q.run_ns[id] += wall;
    g_q.runs[id]++;
    g_q.pass_ns[pass] += wall;
    g_q.pass_runs[pass]++;
    if (cpu) {
        const uint64_t cpu_ns = now_ns(CLOCK_THREAD_CPUTIME_ID) - cpu_start;
        g_q.cpu_ns[id] += cpu_ns;
        if (bind) {
            g_q.bind_ns[pass] += wall;
            g_q.bind_cpu_ns[pass] += cpu_ns;
            g_q.pass_label[pass] = g_q.label;
        }
    }
    if (id == k_id_eglSwapBuffers) {
        g_q.pass = 0;
        g_q.frames++;
    }
}

void *gl_thread_main(void *)
{
    pthread_setname_np(pthread_self(), "gl_replay");
    t_quiet = true;
    uint8_t *const ring = g_q.ring;
    const bool timing = g_q.timing;
    uint64_t at = 0;
    uint64_t idle_since = 0; // the timeline's: when the GL thread ran out of calls (the recording thread behind)
    for (;;) {
        uint64_t end = __atomic_load_n(&g_q.written, __ATOMIC_ACQUIRE);
        if (end == at && g_events != 0 && idle_since == 0)
            idle_since = now_ns(CLOCK_MONOTONIC_RAW);
        for (int spin = 0; spin < 2000 && end == at; spin++) {
            relax();
            end = __atomic_load_n(&g_q.written, __ATOMIC_ACQUIRE);
        }
        if (end == at) {
            __atomic_store_n(&g_q.sleeping, 1u, __ATOMIC_SEQ_CST);
            const uint32_t wake = __atomic_load_n(&g_q.wake, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&g_q.written, __ATOMIC_SEQ_CST) == at)
                futex_wait(&g_q.wake, wake);
            __atomic_store_n(&g_q.sleeping, 0u, __ATOMIC_RELAXED);
            continue;
        }
        if (idle_since != 0) {
            const uint64_t now = now_ns(CLOCK_MONOTONIC_RAW);
            if (now - idle_since > 50000u) {
                s_event &v = g_events[g_event_next++ % k_events];
                v.start = idle_since;
                v.end = now;
                v.label = g_q.label;
                v.id = k_id_idle;
            }
            idle_since = 0;
        }
        for (uint32_t run = 1; at != end; run++) {
            s_entry *e = (s_entry *)(ring + (at & (k_ring_bytes - 1)));
            at += e->size;
            if (e->run != 0) {
                if (timing)
                    run_timed(e);
                else
                    e->run(e);
            }
            if (run % k_done_batch == 0 || at == end)
                __atomic_store_n(&g_q.done, at, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

// Producer: until the ring has room for writing up to byte `end` (the GL thread is less than a ring behind it).
void wait_room(uint64_t end)
{
    if (end - g_q.done_seen <= k_ring_bytes)
        return;
    wait_until([end] { return end - (g_q.done_seen = __atomic_load_n(&g_q.done, __ATOMIC_ACQUIRE)) <= k_ring_bytes; });
}

// Producer: room for `bytes` at the ring's write position (a skip entry first when they would cross its end).
void *queue_alloc(uint32_t bytes)
{
    uint32_t index = (uint32_t)(g_q.pos & (k_ring_bytes - 1));
    if (index + bytes > k_ring_bytes) {
        const uint32_t rest = k_ring_bytes - index;
        wait_room(g_q.pos + rest);
        s_entry *skip = (s_entry *)(g_q.ring + index);
        skip->run = 0;
        skip->size = rest;
        g_q.pos += rest;
        index = 0;
    }
    wait_room(g_q.pos + bytes); // (full: the GL thread is a ring behind)
    return g_q.ring + index;
}

void queue_commit(uint32_t bytes)
{
    g_q.pos += bytes;
    __atomic_store_n(&g_q.written, g_q.pos, __ATOMIC_SEQ_CST);
    // one wake for a sleep (the commits before the GL thread runs again see `sleeping` cleared)
    if (__atomic_load_n(&g_q.sleeping, __ATOMIC_SEQ_CST) != 0 &&
        __atomic_exchange_n(&g_q.sleeping, 0u, __ATOMIC_SEQ_CST) != 0) {
        __atomic_fetch_add(&g_q.wake, 1u, __ATOMIC_SEQ_CST);
        futex_wake(&g_q.wake);
    }
}

constexpr uint32_t aligned(uint32_t bytes) { return (bytes + k_align - 1) & ~(k_align - 1); }

// Queues f(copy) with a copy of `data_bytes` of `data` (f: a lambda capturing by value, trivially copyable, taking the
// copy's address).
template <typename F> void queue_call_data(const F &f, const void *data, uint32_t data_bytes, int id)
{
    static_assert(__is_trivially_destructible(F), "a queued call is copied as bytes");
    struct s_call : s_entry {
        F f;
    };
    constexpr uint32_t head = aligned(sizeof(s_call));
    const uint32_t bytes = aligned(head + data_bytes);
    s_call *c = (s_call *)queue_alloc(bytes);
    c->run = [](s_entry *e) { ((s_call *)e)->f((const uint8_t *)e + head); };
    c->size = bytes;
    c->id = id;
    new (&c->f, s_in_place{}) F(f);
    if (data_bytes != 0)
        memcpy((uint8_t *)c + head, data, data_bytes);
    g_q.queued++;
    queue_commit(bytes);
}

// Queues f().
template <typename F> void queue_call(const F &f, int id)
{
    queue_call_data([f](const uint8_t *) { f(); }, 0, 0, id);
}

struct s_wait {
    uint32_t done, sleeping;
};

void wait_done(s_wait &w)
{
    for (int spin = 0; spin < 4000; spin++) {
        if (__atomic_load_n(&w.done, __ATOMIC_ACQUIRE) != 0)
            return;
        relax();
    }
    __atomic_store_n(&w.sleeping, 1u, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&w.done, __ATOMIC_SEQ_CST) == 0)
        futex_wait(&w.done, 0);
}

void signal_done(s_wait *w)
{
    __atomic_store_n(&w->done, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST) != 0)
        futex_wake(&w->done);
}

struct s_sync_timer {
    int id;
    uint64_t start = now_ns();
    ~s_sync_timer() { g_q.sync_ns[id] += now_ns() - start; }
};

// Runs f() on the GL thread after everything queued, and returns its result.
template <typename R, typename F> R queue_sync(int id, const F &f)
{
    g_q.syncs[id]++;
    const s_sync_timer timer{ id };
    s_wait w = {};
    s_wait *const pw = &w;
    const F *const pf = &f;
    if constexpr (__is_same(R, void)) {
        queue_call([pw, pf] {
            (*pf)();
            signal_done(pw);
        }, id);
        wait_done(w);
    } else {
        R result{};
        R *const pr = &result;
        queue_call([pw, pf, pr] {
            *pr = (*pf)();
            signal_done(pw);
        }, id);
        wait_done(w);
        return result;
    }
}

// Calls queued without waiting: no result, arguments by value (a pointer argument here is an offset into a bound
// buffer, as glDrawElements' indices).
template <auto M> constexpr bool k_async = false;
#define GLES_ASYNC(name) template <> constexpr bool k_async<&s_gles_funcs::name> = true;
GLES_ASYNC(glBeginQuery) GLES_ASYNC(glEndQuery) GLES_ASYNC(glCompileShader) GLES_ASYNC(glAttachShader)
GLES_ASYNC(glDetachShader) GLES_ASYNC(glLinkProgram) GLES_ASYNC(glProgramParameteri) GLES_ASYNC(glUseProgram)
GLES_ASYNC(glUniform1i) GLES_ASYNC(glCopyBufferSubData) GLES_ASYNC(glCopyTexSubImage2D)
GLES_ASYNC(glBindBufferRange) GLES_ASYNC(glBindBufferBase) GLES_ASYNC(glFlushMappedBufferRange)
GLES_ASYNC(glBindVertexArray) GLES_ASYNC(glEnableVertexAttribArray) GLES_ASYNC(glDisableVertexAttribArray)
GLES_ASYNC(glVertexAttribIFormat) GLES_ASYNC(glVertexAttribFormat) GLES_ASYNC(glVertexAttribBinding)
GLES_ASYNC(glBindVertexBuffer) GLES_ASYNC(glVertexBindingDivisor) GLES_ASYNC(glVertexAttribI4ui)
GLES_ASYNC(glDrawArraysInstanced) GLES_ASYNC(glDrawElements) GLES_ASYNC(glDrawElementsInstanced)
GLES_ASYNC(glDrawElementsInstancedBaseVertex) GLES_ASYNC(glDispatchCompute) GLES_ASYNC(glMemoryBarrier)
GLES_ASYNC(glBindTexture) GLES_ASYNC(glActiveTexture) GLES_ASYNC(glTexStorage2D) GLES_ASYNC(glTexStorage3D)
GLES_ASYNC(glTexParameteri) GLES_ASYNC(glTexBufferRange) GLES_ASYNC(glBindImageTexture) GLES_ASYNC(glCopyImageSubData)
GLES_ASYNC(glBindSampler) GLES_ASYNC(glSamplerParameteri) GLES_ASYNC(glSamplerParameterf) GLES_ASYNC(glBindFramebuffer)
GLES_ASYNC(glFramebufferTexture2D) GLES_ASYNC(glFramebufferTextureLayer) GLES_ASYNC(glReadBuffer)
GLES_ASYNC(glBlitFramebuffer) GLES_ASYNC(glViewport) GLES_ASYNC(glScissor) GLES_ASYNC(glEnable) GLES_ASYNC(glDisable)
GLES_ASYNC(glEnablei) GLES_ASYNC(glDisablei) GLES_ASYNC(glDepthFunc) GLES_ASYNC(glDepthMask) GLES_ASYNC(glDepthRangef)
GLES_ASYNC(glCullFace) GLES_ASYNC(glFrontFace) GLES_ASYNC(glStencilFuncSeparate) GLES_ASYNC(glStencilOpSeparate)
GLES_ASYNC(glStencilMaskSeparate) GLES_ASYNC(glBlendFuncSeparatei) GLES_ASYNC(glBlendEquationSeparatei)
GLES_ASYNC(glBlendColor) GLES_ASYNC(glColorMaski) GLES_ASYNC(glColorMask) GLES_ASYNC(glPolygonOffset)
GLES_ASYNC(glClearBufferfi) GLES_ASYNC(glFlush) GLES_ASYNC(glDeleteShader)
GLES_ASYNC(glDeleteProgram)
#undef GLES_ASYNC

// Another thread's call that first drains the queue: a program another thread deleted may be in a queued glUseProgram.
// (Shaders are only ever named by the thread that made them: the compile thread deletes its own without waiting; the
// other deletes are delete_names'.)
template <auto M> constexpr bool k_drains = false;
template <> constexpr bool k_drains<&s_gles_funcs::glDeleteProgram> = true;

void count_other(int id)
{
    if (g_q.started && !t_quiet)
        __atomic_fetch_add(&g_q.others[id], 1u, __ATOMIC_RELAXED);
}

// Another thread's delete: the queue first (a queued call may still name it; gles_thread_drain is a no-op before the
// GL thread starts)
void drain_for_delete()
{
    if (!t_quiet)
        gles_thread_drain();
}

template <int Id, auto M, typename Fn> struct s_stub;
template <int Id, auto M, typename R, typename... A> struct s_stub<Id, M, R (*)(A...)> {
    static R call(A... a)
    {
        if (!t_defer) {
            count_other(Id);
            if constexpr (k_drains<M>)
                drain_for_delete();
            return (g_gl_direct.*M)(a...);
        }
        if constexpr (k_async<M>) {
            static_assert(__is_same(R, void), "a queued call has no result");
            queue_call([=] { (g_gl_direct.*M)(a...); }, Id);
        } else {
            return queue_sync<R>(Id, [&]() -> R { return (g_gl_direct.*M)(a...); });
        }
    }
};

// Arrays the call reads: copied into the queue (count elements of T at the given argument)
template <typename T> uint32_t array_bytes(GLsizei count) { return count > 0 ? (uint32_t)count * (uint32_t)sizeof(T) : 0u; }

void uniform4fv(GLint location, GLsizei count, const GLfloat *v)
{
    if (!t_defer)
        return count_other(k_id_glUniform4fv), g_gl_direct.glUniform4fv(location, count, v);
    queue_call_data([=](const uint8_t *d) { g_gl_direct.glUniform4fv(location, count, (const GLfloat *)d); }, v,
                    array_bytes<GLfloat>(count * 4), k_id_glUniform4fv);
}

void uniform4uiv(GLint location, GLsizei count, const GLuint *v)
{
    if (!t_defer)
        return count_other(k_id_glUniform4uiv), g_gl_direct.glUniform4uiv(location, count, v);
    queue_call_data([=](const uint8_t *d) { g_gl_direct.glUniform4uiv(location, count, (const GLuint *)d); }, v,
                    array_bytes<GLuint>(count * 4), k_id_glUniform4uiv);
}

void sampler_parameterfv(GLuint sampler, GLenum name, const GLfloat *v)
{
    if (!t_defer)
        return count_other(k_id_glSamplerParameterfv), g_gl_direct.glSamplerParameterfv(sampler, name, v);
    // (4 values: the border colour; one for the others, read as the first)
    queue_call_data([=](const uint8_t *d) { g_gl_direct.glSamplerParameterfv(sampler, name, (const GLfloat *)d); }, v,
                    array_bytes<GLfloat>(4), k_id_glSamplerParameterfv);
}

template <typename T, void (*s_gles_funcs::*M)(GLenum, GLint, const T *), int Id>
void clear_buffer(GLenum buffer, GLint drawbuffer, const T *value)
{
    if (!t_defer)
        return count_other(Id), (g_gl_direct.*M)(buffer, drawbuffer, value);
    queue_call_data([=](const uint8_t *d) { (g_gl_direct.*M)(buffer, drawbuffer, (const T *)d); }, value,
                    array_bytes<T>(buffer == GL_COLOR ? 4 : 1), Id);
}

void invalidate_framebuffer(GLenum target, GLsizei count, const GLenum *attachments)
{
    if (!t_defer)
        return count_other(k_id_glInvalidateFramebuffer), g_gl_direct.glInvalidateFramebuffer(target, count, attachments);
    queue_call_data([=](const uint8_t *d) { g_gl_direct.glInvalidateFramebuffer(target, count, (const GLenum *)d); },
                    attachments, array_bytes<GLenum>(count), k_id_glInvalidateFramebuffer);
}

void draw_buffers(GLsizei count, const GLenum *buffers)
{
    if (!t_defer)
        return count_other(k_id_glDrawBuffers), g_gl_direct.glDrawBuffers(count, buffers);
    queue_call_data([=](const uint8_t *d) { g_gl_direct.glDrawBuffers(count, (const GLenum *)d); }, buffers,
                    array_bytes<GLenum>(count), k_id_glDrawBuffers);
}

template <void (*s_gles_funcs::*M)(GLsizei, const GLuint *), int Id> void delete_names(GLsizei count, const GLuint *names)
{
    if (!t_defer) {
        count_other(Id);
        drain_for_delete();
        return (g_gl_direct.*M)(count, names);
    }
    queue_call_data([=](const uint8_t *d) { (g_gl_direct.*M)(count, (const GLuint *)d); }, names,
                    array_bytes<GLuint>(count), Id);
}

// Fences: the producer's are proxies from this pool; the GL thread makes the driver's.
struct s_fence {
    GLsync real;
    uint32_t made, used, waiting;
};
s_fence g_fences[64];

s_fence *proxy_of(GLsync sync)
{
    const uintptr_t at = (uintptr_t)sync, start = (uintptr_t)g_fences;
    return at >= start && at < start + sizeof(g_fences) ? (s_fence *)sync : 0;
}

GLsync real_of(GLsync sync) // (any thread: waits, asleep, until the GL thread made it)
{
    s_fence *f = proxy_of(sync);
    if (f == 0)
        return sync;
    for (int spin = 0; spin < 200 && __atomic_load_n(&f->made, __ATOMIC_ACQUIRE) == 0; spin++)
        relax();
    if (__atomic_load_n(&f->made, __ATOMIC_ACQUIRE) == 0) {
        __atomic_store_n(&f->waiting, 1u, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&f->made, __ATOMIC_SEQ_CST) == 0)
            futex_wait(&f->made, 0);
    }
    return f->real;
}

GLsync fence_sync(GLenum condition, GLbitfield flags)
{
    if (!t_defer)
        return count_other(k_id_glFenceSync), g_gl_direct.glFenceSync(condition, flags);
    for (s_fence &f : g_fences)
        if (__atomic_exchange_n(&f.used, 1u, __ATOMIC_ACQ_REL) == 0) {
            __atomic_store_n(&f.made, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&f.waiting, 0u, __ATOMIC_RELAXED);
            s_fence *const pf = &f;
            queue_call([=] {
                pf->real = g_gl_direct.glFenceSync(condition, flags);
                g_gl_direct.glFlush(); // (another context may wait on it as soon as it is made)
                __atomic_store_n(&pf->made, 1u, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&pf->waiting, __ATOMIC_SEQ_CST) != 0)
                    futex_wake(&pf->made, 0x7fffffff);
            }, k_id_glFenceSync);
            return (GLsync)pf;
        }
    return queue_sync<GLsync>(k_id_glFenceSync, [&] { return g_gl_direct.glFenceSync(condition, flags); });
}

GLenum client_wait_sync(GLsync sync, GLbitfield flags, GLuint64 timeout)
{
    if (!t_defer)
        return count_other(k_id_glClientWaitSync), g_gl_direct.glClientWaitSync(real_of(sync), flags, timeout);
    if (t_waiter) // (the fence only: not the calls queued after it)
        return g_gl_direct.glClientWaitSync(real_of(sync), flags & ~GL_SYNC_FLUSH_COMMANDS_BIT, timeout);
    return queue_sync<GLenum>(k_id_glClientWaitSync,
                              [&] { return g_gl_direct.glClientWaitSync(real_of(sync), flags, timeout); });
}

// gles_thread_mark: the GL thread's own (without one, the only thread's)
GLsync g_mark;
uint32_t g_mark_busy = ~0u;

void wait_sync(GLsync sync, GLbitfield flags, GLuint64 timeout)
{
    if (!t_defer)
        return count_other(k_id_glWaitSync), g_gl_direct.glWaitSync(real_of(sync), flags, timeout);
    queue_call([=] { g_gl_direct.glWaitSync(real_of(sync), flags, timeout); }, k_id_glWaitSync);
}

void delete_sync(GLsync sync)
{
    const auto remove = [sync] {
        g_gl_direct.glDeleteSync(real_of(sync));
        if (s_fence *f = proxy_of(sync))
            __atomic_store_n(&f->used, 0u, __ATOMIC_RELEASE);
    };
    if (t_defer)
        return queue_call(remove, k_id_glDeleteSync);
    count_other(k_id_glDeleteSync);
    remove();
}

// glGen*: names handed out from a pool of 64 (a name is the driver's however late it is used); the GL thread fills the
// spare pool while this one is used, so a wait (for everything queued, up to a frame) comes only with the first
template <void (*s_gles_funcs::*M)(GLsizei, GLuint *), int Id> void gen_names(GLsizei count, GLuint *names)
{
    if (!t_defer)
        return count_other(Id), (g_gl_direct.*M)(count, names);
    static GLuint pool[2][64];
    static uint32_t left, side, spare_ready;
    static bool spare_asked;
    for (GLsizei i = 0; i < count; i++) {
        if (left == 0) {
            if (spare_asked) {
                if (__atomic_load_n(&spare_ready, __ATOMIC_ACQUIRE) == 0)
                    queue_sync<void>(Id, [] {}); // (the spare's fill was queued before)
                side ^= 1u;
            } else {
                queue_sync<void>(Id, [] { (g_gl_direct.*M)(64, pool[side]); });
            }
            left = 64;
            const uint32_t spare = side ^ 1u;
            spare_asked = true;
            __atomic_store_n(&spare_ready, 0u, __ATOMIC_RELAXED);
            queue_call([spare] {
                (g_gl_direct.*M)(64, pool[spare]);
                __atomic_store_n(&spare_ready, 1u, __ATOMIC_RELEASE);
            }, Id);
        }
        names[i] = pool[side][--left];
    }
}

// Pixel pack and unpack buffer bindings and unpack parameters, this thread's (a context's state travels with it to the
// GL thread): with a buffer bound, a transfer's pointer is an offset and the call is queued as it is; without, an
// upload's data is copied into the queue.
__thread GLuint t_pack_buffer, t_unpack_buffer;
__thread GLint t_unpack_row_length, t_unpack_image_height, t_unpack_skips, t_unpack_alignment = 4;
constexpr uint32_t k_copy_max = 4u << 20; // larger uploads wait for the GL thread instead

void pixel_storei(GLenum name, GLint value)
{
    switch (name) {
    case GL_UNPACK_ROW_LENGTH: t_unpack_row_length = value; break;
    case GL_UNPACK_IMAGE_HEIGHT: t_unpack_image_height = value; break;
    case GL_UNPACK_ALIGNMENT: t_unpack_alignment = value; break;
    case GL_UNPACK_SKIP_ROWS: case GL_UNPACK_SKIP_PIXELS: case GL_UNPACK_SKIP_IMAGES:
        t_unpack_skips = value != 0 ? 1 : 0; // (any skip: uploads wait instead of being copied)
        break;
    }
    if (!t_defer)
        return count_other(k_id_glPixelStorei), g_gl_direct.glPixelStorei(name, value);
    queue_call([=] { g_gl_direct.glPixelStorei(name, value); }, k_id_glPixelStorei);
}

void bind_buffer(GLenum target, GLuint buffer)
{
    if (target == GL_PIXEL_PACK_BUFFER)
        t_pack_buffer = buffer;
    else if (target == GL_PIXEL_UNPACK_BUFFER)
        t_unpack_buffer = buffer;
    if (!t_defer)
        return count_other(k_id_glBindBuffer), g_gl_direct.glBindBuffer(target, buffer);
    queue_call([=] { g_gl_direct.glBindBuffer(target, buffer); }, k_id_glBindBuffer);
}

// Bytes a pixel of (format, type) takes in client memory; 0 when not known here.
uint32_t pixel_bytes(GLenum format, GLenum type)
{
    switch (type) {
    case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_5_6_5: return 2;
    case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_10F_11F_11F_REV: case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8: return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8;
    }
    uint32_t size = 0;
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: size = 1; break;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: case GL_HALF_FLOAT_OES: size = 2; break;
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: size = 4; break;
    default: return 0;
    }
    switch (format) {
    case GL_RED: case GL_RED_INTEGER: case GL_ALPHA: case GL_LUMINANCE: case GL_DEPTH_COMPONENT: return size;
    case GL_RG: case GL_RG_INTEGER: case GL_LUMINANCE_ALPHA: return 2 * size;
    case GL_RGB: case GL_RGB_INTEGER: return 3 * size;
    case GL_RGBA: case GL_RGBA_INTEGER: case GL_BGRA_EXT: return 4 * size;
    }
    return 0;
}

// Bytes an uncompressed upload of width x height x depth reads from client memory; 0 when not known (it then waits).
uint32_t upload_bytes(GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type)
{
    const uint32_t pixel = pixel_bytes(format, type);
    if (pixel == 0 || t_unpack_skips != 0 || width <= 0 || height <= 0 || depth <= 0)
        return 0;
    const uint64_t alignment = t_unpack_alignment > 0 ? (uint64_t)t_unpack_alignment : 1u;
    const uint64_t row_pixels = t_unpack_row_length > 0 ? (uint64_t)t_unpack_row_length : (uint64_t)width;
    const uint64_t row = (row_pixels * pixel + alignment - 1) / alignment * alignment;
    const uint64_t rows = t_unpack_image_height > 0 ? (uint64_t)t_unpack_image_height : (uint64_t)height;
    const uint64_t last_image = row * (uint64_t)(height - 1) + (uint64_t)width * pixel;
    const uint64_t bytes = row * rows * (uint64_t)(depth - 1) + last_image;
    return bytes <= k_copy_max ? (uint32_t)bytes : 0u;
}

uint32_t copy_bytes(int64_t size) { return size > 0 && (uint64_t)size <= k_copy_max ? (uint32_t)size : 0u; }

// A transfer through `data`: queued as it is (an offset into a bound buffer), queued with a copy of `bytes` of it, or
// (bytes 0: not known, too many, or read back into it) run by the GL thread while this one waits. f(pointer) makes it.
template <int Id, typename F> void transfer(bool offset, uint32_t bytes, const void *data, const F &f)
{
    if (offset)
        queue_call([=] { f(data); }, Id);
    else if (bytes != 0)
        queue_call_data([=](const uint8_t *copy) { f(copy); }, data, bytes, Id);
    else
        queue_sync<void>(Id, [&] { f(data); });
}

void tex_sub_image_2d(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format,
                      GLenum type, const void *pixels)
{
    if (!t_defer)
        return count_other(k_id_glTexSubImage2D),
               g_gl_direct.glTexSubImage2D(target, level, x, y, width, height, format, type, pixels);
    transfer<k_id_glTexSubImage2D>(t_unpack_buffer != 0, upload_bytes(width, height, 1, format, type), pixels,
                                   [=](const void *p) {
                                       g_gl_direct.glTexSubImage2D(target, level, x, y, width, height, format, type, p);
                                   });
}

void tex_sub_image_3d(GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei width, GLsizei height,
                      GLsizei depth, GLenum format, GLenum type, const void *pixels)
{
    if (!t_defer)
        return count_other(k_id_glTexSubImage3D),
               g_gl_direct.glTexSubImage3D(target, level, x, y, z, width, height, depth, format, type, pixels);
    transfer<k_id_glTexSubImage3D>(t_unpack_buffer != 0, upload_bytes(width, height, depth, format, type), pixels,
                                   [=](const void *p) {
                                       g_gl_direct.glTexSubImage3D(target, level, x, y, z, width, height, depth, format,
                                                                   type, p);
                                   });
}

void compressed_tex_sub_image_2d(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height,
                                 GLenum format, GLsizei size, const void *data)
{
    if (!t_defer)
        return count_other(k_id_glCompressedTexSubImage2D),
               g_gl_direct.glCompressedTexSubImage2D(target, level, x, y, width, height, format, size, data);
    transfer<k_id_glCompressedTexSubImage2D>(t_unpack_buffer != 0, copy_bytes(size), data, [=](const void *p) {
        g_gl_direct.glCompressedTexSubImage2D(target, level, x, y, width, height, format, size, p);
    });
}

void compressed_tex_sub_image_3d(GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei width, GLsizei height,
                                 GLsizei depth, GLenum format, GLsizei size, const void *data)
{
    if (!t_defer)
        return count_other(k_id_glCompressedTexSubImage3D),
               g_gl_direct.glCompressedTexSubImage3D(target, level, x, y, z, width, height, depth, format, size, data);
    transfer<k_id_glCompressedTexSubImage3D>(t_unpack_buffer != 0, copy_bytes(size), data, [=](const void *p) {
        g_gl_direct.glCompressedTexSubImage3D(target, level, x, y, z, width, height, depth, format, size, p);
    });
}

void buffer_sub_data(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    if (!t_defer)
        return count_other(k_id_glBufferSubData), g_gl_direct.glBufferSubData(target, offset, size, data);
    transfer<k_id_glBufferSubData>(false, data != 0 ? copy_bytes(size) : 0u, data,
                                   [=](const void *p) { g_gl_direct.glBufferSubData(target, offset, size, p); });
}

void read_pixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels)
{
    if (!t_defer)
        return count_other(k_id_glReadPixels), g_gl_direct.glReadPixels(x, y, width, height, format, type, pixels);
    transfer<k_id_glReadPixels>(t_pack_buffer != 0, 0u, pixels, [=](const void *p) {
        g_gl_direct.glReadPixels(x, y, width, height, format, type, (void *)p);
    });
}

// The swap: queued (it blocks in the driver for the display; a failure is logged), and the intervals between swaps
// kept for the report (the frames as shown)
struct s_swaps {
    uint64_t last;      // when the last swap returned (ns)
    uint32_t us[256];   // intervals (a ring)
    uint32_t count;     // intervals so far
    uint32_t reported;  // count at the last report
    uint32_t failures;
};
s_swaps g_swaps;

EGLBoolean swap_buffers(EGLDisplay display, EGLSurface surface)
{
    if (!t_defer)
        return count_other(k_id_eglSwapBuffers), g_gl_direct.eglSwapBuffers(display, surface);
    queue_call([=] {
        if (!g_gl_direct.eglSwapBuffers(display, surface) && g_swaps.failures++ < 8) {
            char text[96];
            snprintf(text, sizeof(text), "gles: eglSwapBuffers failed on the GL thread (0x%x)\n",
                     (unsigned)g_gl_direct.eglGetError());
            port_write_error(text);
        }
        const uint64_t now = now_ns();
        if (g_swaps.last != 0)
            g_swaps.us[g_swaps.count++ % 256u] = (uint32_t)((now - g_swaps.last) / 1000u);
        g_swaps.last = now;
    }, k_id_eglSwapBuffers);
    return EGL_TRUE;
}

// snprintf into a buffer, piece by piece (nothing more once it is full)
struct s_line {
    char *at;
    size_t left;
    __attribute__((format(printf, 2, 3))) void add(const char *format, ...)
    {
        if (left <= 1)
            return;
        va_list list;
        va_start(list, format);
        const int n = vsnprintf(at, left, format, list);
        va_end(list);
        const size_t used = n < 0 ? 0u : (size_t)n < left ? (size_t)n : left - 1;
        at += used;
        left -= used;
    }
};

} // namespace

void gles_thread_call(void (*fn)(void *), void *context)
{
    if (t_defer)
        queue_sync<void>(k_id_call, [=] { fn(context); });
    else
        fn(context);
}

void gles_thread_post(void (*fn)(void *), const void *args, uint32_t bytes)
{
    if (t_defer)
        queue_call_data([fn](const uint8_t *copy) { fn((void *)copy); }, args, bytes, k_id_post);
    else
        fn((void *)args);
}

bool gles_thread_enable(bool timing)
{
    if (g_stubs)
        return true;
    g_q.ring = (uint8_t *)aligned_alloc(4096, k_ring_bytes);
    if (g_q.ring == 0)
        return false;
    g_q.timing = timing;
    if (timing)
        g_events = (s_event *)calloc(k_events, sizeof(s_event));
    g_gl_direct = g_gl;
#define GLES_STUB(ret, name, args) g_gl.name = &s_stub<k_id_##name, &s_gles_funcs::name, ret(*) args>::call;
    GLES_EGL_FUNCS(GLES_STUB)
    GLES_GL_FUNCS(GLES_STUB)
#undef GLES_STUB
    g_gl.eglGetProcAddress = g_gl_direct.eglGetProcAddress; // (no context needed)
    if (g_gl_direct.glBufferStorageEXT != 0)
        g_gl.glBufferStorageEXT = &s_stub<k_id_glBufferStorageEXT, &s_gles_funcs::glBufferStorageEXT,
                                          decltype(g_gl.glBufferStorageEXT)>::call;
    g_gl.glPrimitiveBoundingBox = 0; // (unused by the backend: nothing to queue)
    g_gl.glUniform4fv = uniform4fv;
    g_gl.glUniform4uiv = uniform4uiv;
    g_gl.glSamplerParameterfv = sampler_parameterfv;
    g_gl.glClearBufferfv = clear_buffer<GLfloat, &s_gles_funcs::glClearBufferfv, k_id_glClearBufferfv>;
    g_gl.glClearBufferiv = clear_buffer<GLint, &s_gles_funcs::glClearBufferiv, k_id_glClearBufferiv>;
    g_gl.glClearBufferuiv = clear_buffer<GLuint, &s_gles_funcs::glClearBufferuiv, k_id_glClearBufferuiv>;
    g_gl.glInvalidateFramebuffer = invalidate_framebuffer;
    g_gl.glDrawBuffers = draw_buffers;
    g_gl.glDeleteQueries = delete_names<&s_gles_funcs::glDeleteQueries, k_id_glDeleteQueries>;
    g_gl.glDeleteBuffers = delete_names<&s_gles_funcs::glDeleteBuffers, k_id_glDeleteBuffers>;
    g_gl.glDeleteVertexArrays = delete_names<&s_gles_funcs::glDeleteVertexArrays, k_id_glDeleteVertexArrays>;
    g_gl.glDeleteTextures = delete_names<&s_gles_funcs::glDeleteTextures, k_id_glDeleteTextures>;
    g_gl.glDeleteSamplers = delete_names<&s_gles_funcs::glDeleteSamplers, k_id_glDeleteSamplers>;
    g_gl.glDeleteFramebuffers = delete_names<&s_gles_funcs::glDeleteFramebuffers, k_id_glDeleteFramebuffers>;
    g_gl.glFenceSync = fence_sync;
    g_gl.glClientWaitSync = client_wait_sync;
    g_gl.glWaitSync = wait_sync;
    g_gl.glDeleteSync = delete_sync;
    g_gl.eglSwapBuffers = swap_buffers;
    g_gl.glBindBuffer = bind_buffer;
    g_gl.glReadPixels = read_pixels;
    g_gl.glPixelStorei = pixel_storei;
    g_gl.glTexSubImage2D = tex_sub_image_2d;
    g_gl.glTexSubImage3D = tex_sub_image_3d;
    g_gl.glCompressedTexSubImage2D = compressed_tex_sub_image_2d;
    g_gl.glCompressedTexSubImage3D = compressed_tex_sub_image_3d;
    g_gl.glBufferSubData = buffer_sub_data;
    g_gl.glGenBuffers = gen_names<&s_gles_funcs::glGenBuffers, k_id_glGenBuffers>;
    g_gl.glGenTextures = gen_names<&s_gles_funcs::glGenTextures, k_id_glGenTextures>;
    g_gl.glGenSamplers = gen_names<&s_gles_funcs::glGenSamplers, k_id_glGenSamplers>;
    g_gl.glGenQueries = gen_names<&s_gles_funcs::glGenQueries, k_id_glGenQueries>;
    g_gl.glGenFramebuffers = gen_names<&s_gles_funcs::glGenFramebuffers, k_id_glGenFramebuffers>;
    g_stubs = true;
    return true;
}

bool gles_thread_deferred(void) { return t_defer; }

void gles_thread_set_waiter(void) { t_waiter = t_defer; }

bool gles_thread_defer_this_thread(void)
{
    if (!g_stubs || g_q.started)
        return t_defer;
    pthread_t thread;
    if (pthread_create(&thread, 0, gl_thread_main, 0) != 0)
        return false;
    pthread_detach(thread);
    g_q.started = true;
    t_defer = true;
    return true;
}

void gles_thread_drain(void)
{
    if (!g_q.started)
        return;
    if (t_defer) {
        queue_sync<void>(k_id_drain, [] {});
        return;
    }
    const uint64_t end = __atomic_load_n(&g_q.written, __ATOMIC_ACQUIRE);
    wait_until([end] { return __atomic_load_n(&g_q.done, __ATOMIC_ACQUIRE) >= end; });
}

void gles_thread_mark(void)
{
    const auto mark = [] {
        const s_gles_funcs &gl = g_stubs ? g_gl_direct : g_gl;
        if (g_mark != 0)
            gl.glDeleteSync(g_mark);
        g_mark = gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    };
    if (t_defer)
        queue_call(mark, k_id_glFenceSync);
    else if (!g_stubs)
        mark();
}

void gles_thread_mark_look(void)
{
    const auto look = [] {
        const s_gles_funcs &gl = g_stubs ? g_gl_direct : g_gl;
        const GLenum state = g_mark != 0 ? gl.glClientWaitSync(g_mark, 0, 0) : GL_WAIT_FAILED;
        if (state == GL_TIMEOUT_EXPIRED || state == GL_ALREADY_SIGNALED || state == GL_CONDITION_SATISFIED)
            __atomic_store_n(&g_mark_busy, state == GL_TIMEOUT_EXPIRED ? 1u : 0u, __ATOMIC_RELAXED); // (failed: unknown)
    };
    if (t_defer)
        queue_call(look, k_id_glClientWaitSync);
    else if (!g_stubs)
        look();
}

uint32_t gles_thread_mark_busy(void)
{
    return __atomic_exchange_n(&g_mark_busy, ~0u, __ATOMIC_RELAXED);
}

void gles_thread_report(char *text, size_t size)
{
    s_line line = { text, size };
    if (size != 0)
        text[0] = 0;
    line.add("gl thread: %u calls queued", g_q.queued);
    g_q.queued = 0;
    { // the swap intervals since the last report (racy with the GL thread: a diagnostic)
        const uint32_t count = __atomic_load_n(&g_swaps.count, __ATOMIC_RELAXED);
        const uint32_t k = count - g_swaps.reported > 256u ? 256u : count - g_swaps.reported;
        uint32_t v[256];
        for (uint32_t i = 0; i < k; i++)
            v[i] = g_swaps.us[(count - 1u - i) % 256u];
        g_swaps.reported = count;
        if (k != 0) {
            for (uint32_t i = 1; i < k; i++) // (insertion sort: 180 values)
                for (uint32_t j = i; j > 0 && v[j - 1] > v[j]; j--) {
                    const uint32_t x = v[j];
                    v[j] = v[j - 1];
                    v[j - 1] = x;
                }
            uint64_t sum = 0;
            for (uint32_t i = 0; i < k; i++)
                sum += v[i];
            // (p99 as HALO3_FRAME_STATS takes it: the value at round((n - 1) * 0.99))
            line.add("; swaps %u: avg %.1f median %.1f p99 %.1f worst %.1f ms", k, (double)sum / k / 1000.0,
                     v[k / 2] / 1000.0, v[(uint32_t)((k - 1) * 0.99 + 0.5)] / 1000.0, v[k - 1] / 1000.0);
        }
    }
    line.add("; waits:");
    for (int i = 0; i < k_id_count; i++)
        if (g_q.syncs[i] != 0) {
            line.add(" %s %u (%.1f ms)", k_names[i], g_q.syncs[i], (double)g_q.sync_ns[i] / 1e6);
            g_q.syncs[i] = 0;
            g_q.sync_ns[i] = 0;
        }
    if (g_q.timing) { // (racy with the GL thread: a diagnostic)
        line.add("; GL thread, ms (calls):");
        uint64_t ns[k_id_count], cpu[k_id_count];
        uint32_t runs[k_id_count];
        for (int i = 0; i < k_id_count; i++) {
            ns[i] = __atomic_exchange_n(&g_q.run_ns[i], 0u, __ATOMIC_RELAXED);
            cpu[i] = __atomic_exchange_n(&g_q.cpu_ns[i], 0u, __ATOMIC_RELAXED);
            runs[i] = __atomic_exchange_n(&g_q.runs[i], 0u, __ATOMIC_RELAXED);
        }
        for (int shown = 0; shown < 16; shown++) {
            int top = -1;
            for (int i = 0; i < k_id_count; i++)
                if (ns[i] != 0 && (top < 0 || ns[i] > ns[top]))
                    top = i;
            if (top < 0)
                break;
            if (cpu_timed(top))
                line.add(" %s %.1f (%u, CPU %.1f)", k_names[top], (double)ns[top] / 1e6, runs[top],
                         (double)cpu[top] / 1e6);
            else
                line.add(" %s %.1f (%u)", k_names[top], (double)ns[top] / 1e6, runs[top]);
            ns[top] = 0;
        }
    }
    line.add("; other threads:");
    for (int i = 0; i < k_id_count; i++)
        if (const uint32_t others = __atomic_exchange_n(&g_q.others[i], 0u, __ATOMIC_RELAXED))
            line.add(" %s %u", k_names[i], others);
}

void gles_thread_label(uint64_t label)
{
    if (g_q.timing && t_defer)
        queue_call([label] { g_q.label = label; }, k_id_label);
}

void gles_thread_timeline(const char *path)
{
    struct s_args {
        char path[240];
    } args = {};
    snprintf(args.path, sizeof(args.path), "%s", path);
    if (!g_q.timing || g_events == 0)
        return;
    gles_thread_post(
        [](void *p) {
            FILE *f = fopen(((s_args *)p)->path, "w");
            if (f == 0)
                return;
            // oldest first: ms start, ms in the call, the call, the label as gles_thread_report_passes prints it
            const uint32_t count = g_event_next < k_events ? g_event_next : k_events;
            for (uint32_t i = g_event_next - count; i != g_event_next; i++) {
                const s_event &v = g_events[i % k_events];
                fprintf(f, "%.3f %.3f %s %c%u.%ux%u\n", v.start / 1e6, (v.end - v.start) / 1e6, k_names[v.id],
                        (int)(v.label >> 56) != 0 ? (int)(v.label >> 56) : '?', (unsigned)(v.label >> 32) & 0xFFFFFFu,
                        (unsigned)(v.label >> 16) & 0xFFFFu, (unsigned)v.label & 0xFFFFu);
            }
            fclose(f);
        },
        &args, sizeof(args));
}

void gles_thread_report_passes(char *text, size_t size)
{
    s_line line = { text, size };
    if (size != 0)
        text[0] = 0;
    if (!g_q.timing)
        return;
    // (racy with the GL thread: a diagnostic)
    const uint32_t frames = __atomic_exchange_n(&g_q.frames, 0u, __ATOMIC_RELAXED);
    const double per_frame = frames != 0 ? 1.0 / frames : 0.0;
    line.add("gl thread by pass over %u frames, ms a frame (n:label bind/CPU all calls):", frames);
    for (uint32_t p = 0; p < k_passes; p++) {
        const uint64_t ns = __atomic_exchange_n(&g_q.pass_ns[p], 0u, __ATOMIC_RELAXED);
        const uint64_t bind = __atomic_exchange_n(&g_q.bind_ns[p], 0u, __ATOMIC_RELAXED);
        const uint64_t cpu = __atomic_exchange_n(&g_q.bind_cpu_ns[p], 0u, __ATOMIC_RELAXED);
        const uint32_t runs = __atomic_exchange_n(&g_q.pass_runs[p], 0u, __ATOMIC_RELAXED);
        if (runs == 0)
            continue;
        const uint64_t label = g_q.pass_label[p];
        line.add(" %u:%c%u.%ux%u %.2f/%.2f %.2f %.0f", p, (int)(label >> 56) != 0 ? (int)(label >> 56) : '?',
                 (unsigned)(label >> 32) & 0xFFFFFFu, (unsigned)(label >> 16) & 0xFFFFu, (unsigned)label & 0xFFFFu,
                 bind / 1e6 * per_frame, cpu / 1e6 * per_frame, ns / 1e6 * per_frame, runs * per_frame);
    }
}
