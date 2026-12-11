// swapgate: does GPU work submitted after eglSwapBuffers wait for the display's flip on the Mali fbdev EGL? batch75's
// counter timelines: after the game's present the GPU idles while the next frame's passes are queued, and it starts
// again in phase with a 60 Hz grid (/dev/fb0 is double-buffered, 720x1440 virtual). Each frame: an offscreen pass
// (~6 ms of GPU) right after the last frame's swap, its latency timed with a fence (submit to done), then 40 ms of
// CPU sleep (the game's long frames), then the present (that texture drawn to the window) and the swap.
//   pbuffer       no window: the pass's own GPU time
//   window        one context on the window surface, the pass in an FBO (the game's setup), swap interval 1, then 0
//   two contexts  the pass on a pbuffer context, the present on a second context (thread) with the window surface,
//                 sampling the first context's texture: whether that is gated too, and whether the shared texture
//                 reads right (the Mali rendered objects made on a second context black; here the reverse)
// EmulationStation must be stopped (the framebuffer). Build (WSL):
//   tools/device/build_tool.sh swapgate.c swapgate -I ~/h700/deps/glinc -ldl -lpthread
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>

#define GLFNS(X) \
    X(glCreateShader) X(glShaderSource) X(glCompileShader) X(glGetShaderiv) X(glGetShaderInfoLog) \
    X(glCreateProgram) X(glAttachShader) X(glLinkProgram) X(glGetProgramiv) X(glGetProgramInfoLog) X(glUseProgram) \
    X(glGetUniformLocation) X(glUniform1i) X(glGenTextures) X(glBindTexture) X(glTexStorage2D) X(glTexParameteri) \
    X(glActiveTexture) X(glGenFramebuffers) X(glBindFramebuffer) X(glFramebufferTexture2D) \
    X(glCheckFramebufferStatus) X(glViewport) X(glDrawArrays) X(glFinish) X(glFlush) X(glGetError) \
    X(glGenVertexArrays) X(glBindVertexArray) X(glFenceSync) X(glClientWaitSync) X(glWaitSync) X(glDeleteSync) \
    X(glReadPixels) X(glGetString)
#define DECL(name) static typeof(&name) p_##name;
GLFNS(DECL)
#define EGLFNS(X) \
    X(eglGetDisplay) X(eglInitialize) X(eglChooseConfig) X(eglCreatePbufferSurface) X(eglCreateWindowSurface) \
    X(eglBindAPI) X(eglCreateContext) X(eglMakeCurrent) X(eglSwapBuffers) X(eglSwapInterval) X(eglGetError) \
    X(eglDestroySurface) X(eglDestroyContext)
#define EDECL(name) static typeof(&name) e_##name;
EGLFNS(EDECL)

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static void sleep_ms(double ms)
{
    struct timespec t = { (time_t)(ms / 1000.0), (long)((ms - (time_t)(ms / 1000.0) * 1000.0) * 1e6) };
    nanosleep(&t, 0);
}

static GLuint shader(GLenum type, const char *text)
{
    GLuint s = p_glCreateShader(type);
    p_glShaderSource(s, 1, &text, 0);
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        p_glGetShaderInfoLog(s, sizeof(log), 0, log);
        printf("compile: %s\n", log);
        exit(1);
    }
    return s;
}

static GLuint program(const char *fs)
{
    static const char *vs = "#version 310 es\n"
                            "void main() {\n"
                            "  gl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0);\n"
                            "}\n";
    GLuint p = p_glCreateProgram();
    p_glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
    p_glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
    p_glLinkProgram(p);
    GLint ok = 0;
    p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        printf("link failed\n");
        exit(1);
    }
    p_glUseProgram(p);
    GLint t0 = p_glGetUniformLocation(p, "t0");
    if (t0 >= 0)
        p_glUniform1i(t0, 0);
    return p;
}

static const char *k_heavy_fs = "#version 310 es\n"
                                "precision highp float;\n"
                                "uniform int u_iters;\n"
                                "layout(location = 0) out vec4 c0;\n"
                                "void main() {\n"
                                "  vec4 a = gl_FragCoord.xyxy * 0.003;\n"
                                "  for (int i = 0; i < u_iters; i++) a = sin(a * 1.01 + 0.1);\n"
                                "  c0 = vec4(0.25, 0.5, 0.75, 1.0) + a * 1e-6;\n" // a known colour, kept live
                                "}\n";
static const char *k_present_fs = "#version 310 es\n"
                                  "precision mediump float;\n"
                                  "uniform sampler2D t0;\n"
                                  "layout(location = 0) out vec4 c0;\n"
                                  "void main() { c0 = texture(t0, gl_FragCoord.xy / 720.0); }\n";

struct fbdev_window { unsigned short width, height; };
static struct fbdev_window g_window = { 720, 720 };
static EGLDisplay g_d;
static EGLConfig g_config;
static int g_iters = 16;
enum { k_size = 360, k_frames = 48 };

struct s_offscreen { GLuint program, tex[2], fbo[2]; GLint iters; };

static void offscreen_init(struct s_offscreen *o)
{
    o->program = program(k_heavy_fs);
    o->iters = p_glGetUniformLocation(o->program, "u_iters");
    for (int i = 0; i < 2; i++) {
        p_glGenTextures(1, &o->tex[i]);
        p_glBindTexture(GL_TEXTURE_2D, o->tex[i]);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, k_size, k_size);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        p_glGenFramebuffers(1, &o->fbo[i]);
        p_glBindFramebuffer(GL_FRAMEBUFFER, o->fbo[i]);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, o->tex[i], 0);
    }
    GLuint vao;
    p_glGenVertexArrays(1, &vao);
    p_glBindVertexArray(vao);
}

// the offscreen pass into texture `i`; returns its latency (submit to GPU done), ms
static double offscreen_pass(struct s_offscreen *o, int i)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, o->fbo[i]);
    p_glViewport(0, 0, k_size, k_size);
    p_glUseProgram(o->program);
    p_glUniform1i(o->iters, g_iters);
    p_glDrawArrays(GL_TRIANGLES, 0, 3);
    GLsync f = p_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    const double t = now_ms();
    p_glClientWaitSync(f, GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
    const double done = now_ms();
    p_glDeleteSync(f);
    return done - t;
}

static void present(GLuint prog, GLuint tex, unsigned char *pixel)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p_glViewport(0, 0, 720, 720);
    p_glUseProgram(prog);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glDrawArrays(GL_TRIANGLES, 0, 3);
    if (pixel != 0)
        p_glReadPixels(360, 360, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
}

static int cmp(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void report(const char *name, double *lat, int n, double swap_ms)
{
    qsort(lat, n, sizeof(double), cmp);
    int over = 0;
    for (int i = 0; i < n; i++)
        over += lat[i] > lat[0] + 2.0;
    printf("%-44s latency min %5.2f median %5.2f p90 %5.2f max %5.2f ms; %2d/%d over min+2 ms; swap call %.2f ms\n",
           name, lat[0], lat[n / 2], lat[n * 9 / 10], lat[n - 1], over, n, swap_ms);
}

static EGLContext context(EGLContext share)
{
    const EGLint attrs[] = { 0x3098, 3, 0x30FB, 2, EGL_NONE };
    return e_eglCreateContext(g_d, g_config, share, attrs);
}

// one context on the window surface: the game's setup
static void run_window(int interval)
{
    EGLSurface ws = e_eglCreateWindowSurface(g_d, g_config, (EGLNativeWindowType)&g_window, 0);
    EGLContext c = context(EGL_NO_CONTEXT);
    if (ws == EGL_NO_SURFACE || !e_eglMakeCurrent(g_d, ws, ws, c)) {
        printf("window: no surface / context (0x%x)\n", e_eglGetError());
        return;
    }
    e_eglSwapInterval(g_d, interval);
    struct s_offscreen o;
    offscreen_init(&o);
    GLuint prog = program(k_present_fs);
    double lat[k_frames], swap = 0;
    unsigned char px[4] = {0};
    for (int f = 0; f < k_frames + 4; f++) {
        const double l = offscreen_pass(&o, f & 1);
        if (f >= 4)
            lat[f - 4] = l;
        sleep_ms(40.0);
        present(prog, o.tex[f & 1], f == k_frames ? px : 0);
        const double t = now_ms();
        e_eglSwapBuffers(g_d, ws);
        if (f >= 4)
            swap += now_ms() - t;
    }
    char name[64];
    snprintf(name, sizeof(name), "window, one context, swap interval %d", interval);
    report(name, lat, k_frames, swap / k_frames);
    printf("    window pixel %u %u %u (expected ~64 128 191)\n", px[0], px[1], px[2]);
    e_eglMakeCurrent(g_d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    e_eglDestroySurface(g_d, ws);
    e_eglDestroyContext(g_d, c);
}

static void run_pbuffer(void)
{
    const EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface s = e_eglCreatePbufferSurface(g_d, g_config, pb);
    EGLContext c = context(EGL_NO_CONTEXT);
    e_eglMakeCurrent(g_d, s, s, c);
    struct s_offscreen o;
    offscreen_init(&o);
    double lat[k_frames];
    for (int f = 0; f < k_frames + 4; f++) {
        const double l = offscreen_pass(&o, f & 1);
        if (f >= 4)
            lat[f - 4] = l;
        sleep_ms(40.0);
    }
    report("pbuffer only (no window)", lat, k_frames, 0.0);
    e_eglMakeCurrent(g_d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    e_eglDestroySurface(g_d, s);
    e_eglDestroyContext(g_d, c);
}

// two contexts: the pass on a pbuffer context (this thread), the present on a window context (a thread of its own)
static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int ready, done, quit, index;
    GLsync fence;
    GLuint tex[2];
    EGLContext share;
    double swap;
    unsigned char px[4];
} g_two = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };

static void *presenter(void *arg)
{
    (void)arg;
    EGLSurface ws = e_eglCreateWindowSurface(g_d, g_config, (EGLNativeWindowType)&g_window, 0);
    EGLContext c = context(g_two.share);
    if (ws == EGL_NO_SURFACE || !e_eglMakeCurrent(g_d, ws, ws, c)) {
        printf("presenter: no surface / context (0x%x)\n", e_eglGetError());
        exit(1);
    }
    e_eglSwapInterval(g_d, 1);
    GLuint prog = program(k_present_fs);
    GLuint vao;
    p_glGenVertexArrays(1, &vao);
    p_glBindVertexArray(vao);
    for (int n = 0;; n++) {
        pthread_mutex_lock(&g_two.lock);
        while (!g_two.ready && !g_two.quit)
            pthread_cond_wait(&g_two.cond, &g_two.lock);
        if (g_two.quit) {
            pthread_mutex_unlock(&g_two.lock);
            break;
        }
        g_two.ready = 0;
        const int i = g_two.index;
        GLsync f = g_two.fence;
        pthread_mutex_unlock(&g_two.lock);
        p_glWaitSync(f, 0, GL_TIMEOUT_IGNORED);
        present(prog, g_two.tex[i], n == k_frames ? g_two.px : 0);
        const double t = now_ms();
        e_eglSwapBuffers(g_d, ws);
        if (n >= 4)
            g_two.swap += now_ms() - t;
        pthread_mutex_lock(&g_two.lock);
        g_two.done++;
        pthread_cond_broadcast(&g_two.cond);
        pthread_mutex_unlock(&g_two.lock);
    }
    e_eglMakeCurrent(g_d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    e_eglDestroySurface(g_d, ws);
    e_eglDestroyContext(g_d, c);
    return 0;
}

static void run_two_contexts(void)
{
    const EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface s = e_eglCreatePbufferSurface(g_d, g_config, pb);
    EGLContext c = context(EGL_NO_CONTEXT);
    e_eglMakeCurrent(g_d, s, s, c);
    struct s_offscreen o;
    offscreen_init(&o);
    p_glFinish();
    g_two.share = c;
    g_two.tex[0] = o.tex[0];
    g_two.tex[1] = o.tex[1];
    pthread_t thread;
    pthread_create(&thread, 0, presenter, 0);
    double lat[k_frames];
    for (int f = 0; f < k_frames + 4; f++) {
        // (the presenter is done with this texture: it presented it two frames ago and waited for that frame)
        const double l = offscreen_pass(&o, f & 1);
        if (f >= 4)
            lat[f - 4] = l;
        sleep_ms(40.0);
        GLsync fence = p_glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        p_glFlush();
        pthread_mutex_lock(&g_two.lock);
        while (g_two.done < f) // the last present has been swapped
            pthread_cond_wait(&g_two.cond, &g_two.lock);
        g_two.index = f & 1;
        g_two.fence = fence;
        g_two.ready = 1;
        pthread_cond_broadcast(&g_two.cond);
        pthread_mutex_unlock(&g_two.lock);
    }
    pthread_mutex_lock(&g_two.lock);
    while (g_two.done < k_frames + 4)
        pthread_cond_wait(&g_two.cond, &g_two.lock);
    g_two.quit = 1;
    pthread_cond_broadcast(&g_two.cond);
    pthread_mutex_unlock(&g_two.lock);
    pthread_join(thread, 0);
    report("two contexts (present on its own thread)", lat, k_frames, g_two.swap / k_frames);
    printf("    window pixel %u %u %u (expected ~64 128 191; 0 0 0 = the shared texture reads black)\n", g_two.px[0],
           g_two.px[1], g_two.px[2]);
    e_eglMakeCurrent(g_d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    e_eglDestroySurface(g_d, s);
    e_eglDestroyContext(g_d, c);
}

int main(int argc, char **argv)
{
    const double target = argc > 1 ? atof(argv[1]) : 6.0;
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!egl) egl = dlopen("libEGL.so", RTLD_NOW);
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW);
    if (!gles) gles = dlopen("libGLESv2.so", RTLD_NOW);
#define LOAD(name) p_##name = (typeof(&name))dlsym(gles, #name); if (!p_##name) { printf("no %s\n", #name); return 1; }
    GLFNS(LOAD)
#define ELOAD(name) e_##name = (typeof(&name))dlsym(egl, #name); if (!e_##name) { printf("no %s\n", #name); return 1; }
    EGLFNS(ELOAD)
    g_d = e_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    e_eglInitialize(g_d, 0, 0);
    const EGLint attrs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40,
                             EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLint n = 0;
    e_eglChooseConfig(g_d, attrs, &g_config, 1, &n);
    e_eglBindAPI(EGL_OPENGL_ES_API);
    if (n < 1) {
        printf("no config\n");
        return 1;
    }
    { // the pass's loop count for `target` ms
        const EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
        EGLSurface s = e_eglCreatePbufferSurface(g_d, g_config, pb);
        EGLContext c = context(EGL_NO_CONTEXT);
        e_eglMakeCurrent(g_d, s, s, c);
        printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));
        struct s_offscreen o;
        offscreen_init(&o);
        for (int round = 0; round < 3; round++) {
            const double ms = offscreen_pass(&o, 0);
            printf("offscreen pass, %d iterations: %.2f ms\n", g_iters, ms);
            if (round < 2 && ms > 0.05)
                g_iters = (int)(g_iters * target / ms) > 1 ? (int)(g_iters * target / ms) : 1;
        }
        e_eglMakeCurrent(g_d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        e_eglDestroySurface(g_d, s);
        e_eglDestroyContext(g_d, c);
    }
    run_pbuffer();
    run_window(1);
    run_window(0);
    run_two_contexts();
    return 0;
}
