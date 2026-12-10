// A frame-aware sampling profiler for the handheld (no perf there), for whole play sessions: LD_PRELOAD it into
// halo3_probe. The kernel runs at HZ=100, so CPU-time timers (ITIMER_PROF) give only ~100 samples a second; instead a
// sampler thread wakes every SLOWPROF_US microseconds (default 4000, a high-resolution sleep) and signals each busy
// thread of the game (tgkill): wall-clock samples of where each thread is, waits included. A thread is busy when it
// used at least SLOWPROF_MIN_PERCENT (default 3) of a core over the last second (/proc/self/task/*/schedstat), at most
// 6 of them. Each sample: the thread, a monotonic time, the number of the frame being made, whether the thread sat in
// a system call (the instruction before its pc is an svc), the pc, lr and the frame-pointer chain. Frames are counted
// at each eglSwapBuffers: the backend looks the function up with dlsym(libEGL handle, ...), so this library interposes
// dlsym and hands out a wrapper for that one name. A writer thread streams samples, swaps and each thread's CPU time per
// second from rings to SLOWPROF_FILE (default /userdata/h3/runs/slowprof.bin) every 100 ms, so a session of any length
// fits. SLOWPROF_START (seconds, default 0) delays sampling. Only the process named halo3_probe samples (the launcher's
// other processes inherit LD_PRELOAD).
//   LD_PRELOAD=/userdata/h3/slowprof.so ./halo3_probe ...      report: tools/slowprof_report.py
// File: "SPRF" u32 version (3), u32 sampling period (us); records: u32 kind; 1 sample: u32 tid, u32 frame, u64 ns, u32 flags (1: in a system
// call), u32 n, u64 pc[n]; 2 swap: u32 frame, u64 ns; 3 text line: u32 length, text (maps lines, "thread TID NAME");
// 4 cpu: u32 tid, u64 ns (time), u64 cpu ns (the thread's total on-CPU time then).
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

enum { k_frames = 20, k_ring = 1 << 15, k_swaps = 1 << 12, k_threads = 128, k_watch = 6 };
struct sample {
    uint32_t tid, frame, flags, count, ready;
    uint64_t ns;
    uint64_t pc[k_frames + 2]; // pc, lr, then return addresses
};
static struct sample g_ring[k_ring];
static volatile uint32_t g_head; // next sample slot (handlers)
static uint32_t g_tail;          // next sample to write (writer)
static struct { uint32_t frame; uint64_t ns; } g_swaps[k_swaps];
static volatile uint32_t g_swap_head;
static uint32_t g_swap_tail;
static volatile uint32_t g_frame;
static volatile uint32_t g_dropped;
static volatile int g_on;
static pid_t g_pid;
static volatile pid_t g_sampler_tid;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void on_prof(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)info;
    if (!g_on)
        return;
    const uint32_t i = __atomic_fetch_add(&g_head, 1u, __ATOMIC_RELAXED);
    struct sample *s = &g_ring[i & (k_ring - 1)];
    if (__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) != 0) { // the writer has not caught up: drop
        __atomic_fetch_add(&g_dropped, 1u, __ATOMIC_RELAXED);
        return;
    }
    const ucontext_t *uc = (const ucontext_t *)context;
    s->tid = (uint32_t)syscall(SYS_gettid);
    s->frame = g_frame;
    s->ns = now_ns();
    const uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
    // interrupted in a system call: the pc is just after its svc #0 (0xd4000001), or on it when the kernel rewound the
    // pc to restart the call after the handler (SA_RESTART)
    s->flags = ((pc & 3u) == 0 && pc >= 4096 &&
                (*(const uint32_t *)(pc - 4) == 0xd4000001u || *(const uint32_t *)pc == 0xd4000001u)) ? 1u : 0u;
    s->pc[0] = pc;
    s->pc[1] = uc->uc_mcontext.regs[30];
    uint32_t n = 2;
    // the frame chain, only while it stays within 8 MB above the interrupted stack pointer and grows
    const uintptr_t low = (uintptr_t)uc->uc_mcontext.sp, high = low + (8u << 20);
    uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29];
    while (n < k_frames + 2 && fp >= low && fp < high && (fp & 15u) == 0) {
        const uintptr_t next = ((const uintptr_t *)fp)[0], ret = ((const uintptr_t *)fp)[1];
        if (ret == 0)
            break;
        s->pc[n++] = ret;
        if (next <= fp)
            break;
        fp = next;
    }
    s->count = n;
    __atomic_store_n(&s->ready, 1u, __ATOMIC_RELEASE);
}

// ---- frame marks: eglSwapBuffers through an interposed dlsym ----
typedef unsigned (*swap_fn)(void *, void *);
static swap_fn g_real_swap;

static unsigned slowprof_swap(void *display, void *surface)
{
    const unsigned r = g_real_swap(display, surface);
    const uint32_t f = __atomic_add_fetch(&g_frame, 1u, __ATOMIC_RELAXED);
    const uint32_t i = __atomic_fetch_add(&g_swap_head, 1u, __ATOMIC_RELAXED);
    g_swaps[i & (k_swaps - 1)].frame = f;
    g_swaps[i & (k_swaps - 1)].ns = now_ns();
    return r;
}

typedef void *(*dlsym_fn)(void *, const char *);
static dlsym_fn g_real_dlsym;

void *dlsym(void *handle, const char *name)
{
    if (g_real_dlsym == 0)
        g_real_dlsym = (dlsym_fn)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
    void *p = g_real_dlsym(handle, name);
    if (p != 0 && name != 0 && strcmp(name, "eglSwapBuffers") == 0) {
        g_real_swap = (swap_fn)p;
        return (void *)slowprof_swap;
    }
    return p;
}

// ---- output (the writer thread, and the destructor at exit) ----
static FILE *g_out;
static pthread_mutex_t g_out_lock = PTHREAD_MUTEX_INITIALIZER;

static void write_text(const char *line)
{
    const uint32_t kind = 3, length = (uint32_t)strlen(line);
    fwrite(&kind, 4, 1, g_out);
    fwrite(&length, 4, 1, g_out);
    fwrite(line, 1, length, g_out);
}

static void write_maps(void)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[512];
    while (maps != 0 && fgets(line, sizeof(line), maps) != 0)
        if (strstr(line, "halo3_probe") != 0 || strstr(line, "libmali") != 0 || strstr(line, "libc-") != 0 ||
            strstr(line, "libc.so") != 0 || strstr(line, "libm") != 0 || strstr(line, "libpthread") != 0 ||
            strstr(line, "libpulse") != 0 || strstr(line, "libasound") != 0 || strstr(line, "ld-") != 0)
            write_text(line);
    if (maps != 0)
        fclose(maps);
}

// Writes the samples claimed up to `margin` claims ago (a handler fills its slot in microseconds); slots a handler
// dropped (the ring was full) stay empty and are skipped.
static void drain(uint32_t margin)
{
    const uint32_t head = g_head;
    for (; (int32_t)(head - margin - g_tail) > 0; g_tail++) {
        struct sample *s = &g_ring[g_tail & (k_ring - 1)];
        if (__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) == 0)
            continue;
        const uint32_t kind = 1;
        fwrite(&kind, 4, 1, g_out);
        fwrite(&s->tid, 4, 1, g_out);
        fwrite(&s->frame, 4, 1, g_out);
        fwrite(&s->ns, 8, 1, g_out);
        fwrite(&s->flags, 4, 1, g_out);
        fwrite(&s->count, 4, 1, g_out);
        fwrite(s->pc, 8, s->count, g_out);
        __atomic_store_n(&s->ready, 0u, __ATOMIC_RELEASE);
    }
    const uint32_t swap_head = g_swap_head;
    for (; g_swap_tail != swap_head; g_swap_tail++) {
        const uint32_t kind = 2;
        fwrite(&kind, 4, 1, g_out);
        fwrite(&g_swaps[g_swap_tail & (k_swaps - 1)].frame, 4, 1, g_out);
        fwrite(&g_swaps[g_swap_tail & (k_swaps - 1)].ns, 8, 1, g_out);
    }
    fflush(g_out);
}

static double env_number(const char *name, double fallback)
{
    const char *v = getenv(name);
    return v != 0 ? atof(v) : fallback;
}

// ---- busy threads ----
static struct { pid_t tid; uint64_t cpu; int seen; } g_threads[k_threads];
static pid_t g_watch[k_watch];
static volatile int g_watch_count;

// Reads every thread's on-CPU time, records it, and picks the busiest threads over the last interval to sample.
static void refresh_threads(double seconds, double min_percent, pid_t self)
{
    DIR *tasks = opendir("/proc/self/task");
    if (tasks == 0)
        return;
    for (int i = 0; i < k_threads; i++)
        g_threads[i].seen = 0;
    struct { pid_t tid; double used; } busy[k_threads];
    int busy_count = 0;
    const uint64_t t = now_ns();
    struct dirent *e;
    while ((e = readdir(tasks)) != 0) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        const pid_t tid = (pid_t)atoi(e->d_name);
        char path[64];
        snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
        FILE *f = fopen(path, "r");
        unsigned long long cpu = 0;
        if (f == 0)
            continue;
        if (fscanf(f, "%llu", &cpu) != 1)
            cpu = 0;
        fclose(f);
        int slot = -1;
        for (int i = 0; i < k_threads && slot < 0; i++)
            if (g_threads[i].tid == tid)
                slot = i;
        if (slot < 0)
            for (int i = 0; i < k_threads && slot < 0; i++)
                if (g_threads[i].tid == 0) {
                    slot = i;
                    g_threads[i].tid = tid;
                    g_threads[i].cpu = cpu;
                }
        if (slot < 0)
            continue;
        const double used = (double)(cpu - g_threads[slot].cpu) / (seconds * 1e9) * 100.0;
        g_threads[slot].cpu = cpu;
        g_threads[slot].seen = 1;
        const uint32_t kind = 4, tid32 = (uint32_t)tid;
        const uint64_t cpu64 = cpu;
        fwrite(&kind, 4, 1, g_out);
        fwrite(&tid32, 4, 1, g_out);
        fwrite(&t, 8, 1, g_out);
        fwrite(&cpu64, 8, 1, g_out);
        if (tid != self && tid != g_sampler_tid && used >= min_percent && busy_count < k_threads) {
            busy[busy_count].tid = tid;
            busy[busy_count].used = used;
            busy_count++;
        }
    }
    closedir(tasks);
    for (int i = 0; i < k_threads; i++)
        if (!g_threads[i].seen)
            g_threads[i].tid = 0;
    // the busiest first
    for (int i = 1; i < busy_count; i++)
        for (int j = i; j > 0 && busy[j].used > busy[j - 1].used; j--) {
            const pid_t tt = busy[j].tid;
            const double tu = busy[j].used;
            busy[j] = busy[j - 1];
            busy[j - 1].tid = tt;
            busy[j - 1].used = tu;
        }
    const int n = busy_count < k_watch ? busy_count : k_watch;
    for (int i = 0; i < n; i++)
        g_watch[i] = busy[i].tid;
    __atomic_store_n(&g_watch_count, n, __ATOMIC_RELEASE);
}

static void write_thread_names(void)
{
    DIR *tasks = opendir("/proc/self/task");
    struct dirent *e;
    char line[128];
    while (tasks != 0 && (e = readdir(tasks)) != 0) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        char path[64], comm[32] = "";
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
        FILE *c = fopen(path, "r");
        if (c != 0) {
            if (fgets(comm, sizeof(comm), c) == 0)
                comm[0] = 0;
            fclose(c);
        }
        snprintf(line, sizeof(line), "thread %s %s", e->d_name, comm);
        write_text(line);
    }
    if (tasks != 0)
        closedir(tasks);
}

static void *sampler(void *unused)
{
    (void)unused;
    g_sampler_tid = (pid_t)syscall(SYS_gettid);
    const long us = (long)env_number("SLOWPROF_US", 4000.0);
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (1) {
        next.tv_nsec += us * 1000L;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, 0);
        if (!g_on)
            continue;
        const int n = __atomic_load_n(&g_watch_count, __ATOMIC_ACQUIRE);
        for (int i = 0; i < n; i++)
            syscall(SYS_tgkill, g_pid, g_watch[i], SIGPROF);
    }
    return 0;
}

static void *writer(void *unused)
{
    (void)unused;
    const pid_t self = (pid_t)syscall(SYS_gettid);
    const double start = env_number("SLOWPROF_START", 0.0), min_percent = env_number("SLOWPROF_MIN_PERCENT", 3.0);
    const char *path = getenv("SLOWPROF_FILE");
    g_out = fopen(path != 0 ? path : "/userdata/h3/runs/slowprof.bin", "wb");
    if (g_out == 0)
        return 0;
    fwrite("SPRF", 1, 4, g_out);
    const uint32_t version = 3, period = (uint32_t)env_number("SLOWPROF_US", 4000.0);
    fwrite(&version, 4, 1, g_out);
    fwrite(&period, 4, 1, g_out);
    if (start > 0.0)
        usleep((useconds_t)(start * 1e6));
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&thread, &attr, sampler, 0);
    pthread_attr_destroy(&attr);
    g_on = 1;
    for (unsigned tick = 0;; tick++) {
        usleep(100000);
        pthread_mutex_lock(&g_out_lock);
        if (tick % 5 == 4)
            refresh_threads(0.5, min_percent, self);
        if (tick == 50 || tick % 600 == 599) { // the GL libraries are loaded by now; new threads later
            write_maps();
            write_thread_names();
        }
        drain(64);
        pthread_mutex_unlock(&g_out_lock);
    }
    return 0;
}

__attribute__((destructor)) static void slowprof_end(void)
{
    if (g_out == 0)
        return;
    g_on = 0;
    usleep(20000); // (a handler still running)
    pthread_mutex_lock(&g_out_lock);
    write_maps();
    write_thread_names();
    drain(0);
    pthread_mutex_unlock(&g_out_lock);
}

__attribute__((constructor)) static void slowprof_start(void)
{
    extern char *program_invocation_short_name;
    if (strcmp(program_invocation_short_name, "halo3_probe") != 0)
        return;
    g_pid = getpid();
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = on_prof;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGPROF, &action, 0);
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&thread, &attr, writer, 0);
    pthread_attr_destroy(&attr);
}
