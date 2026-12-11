// passlimit: where the Mali driver (r20p0) blocks the calling thread around render passes - the bloom chain's waits
// (batch74: the GL thread blocks in the chain until the GPU has finished the frame's big passes, then the GPU idles).
// Two explanations: a limit on the render passes queued (each tiny chain pass and copy counts), or write-after-read:
// writing a texture a queued pass still reads (rendering into it, copying into it) waits on the CPU. Each test puts a
// heavy pass first (a long fragment loop, ~20 ms of GPU) and times every call after it: a wait shows as milliseconds.
//   A  40 tiny passes into distinct 8x8 RGBA16F textures (no hazards): which bind / draw blocks (a queue limit)
//   B  the heavy pass samples X, then X is written: a pass into X (load, clear, invalidate), glCopyTexSubImage2D into
//      X, glTexSubImage2D into X, glCopyImageSubData into X
//   C  the chain's draw-copy-draw inside one pass (glCopyTexSubImage2D from the pass's own target, then the next draw
//      into it), against the copy-free form (the second draw into a fresh texture, sampling the first's)
//   D  copies out of a texture the GPU has yet to render (behind the heavy pass): glCopyImageSubData, glReadPixels to
//      a buffer
// Build (WSL): tools/device/build_tool.sh passlimit.c passlimit -I ~/h700/deps/glinc -ldl
// Run: ./passlimit [heavy pass ms, default 20]
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>

#define GLFNS(X) \
    X(glCreateShader) X(glShaderSource) X(glCompileShader) X(glGetShaderiv) X(glGetShaderInfoLog) \
    X(glCreateProgram) X(glAttachShader) X(glLinkProgram) X(glGetProgramiv) X(glGetProgramInfoLog) X(glUseProgram) \
    X(glGetUniformLocation) X(glUniform1i) X(glGenTextures) X(glBindTexture) X(glTexStorage2D) X(glTexSubImage2D) \
    X(glTexParameteri) X(glActiveTexture) X(glGenFramebuffers) X(glBindFramebuffer) X(glFramebufferTexture2D) \
    X(glCheckFramebufferStatus) X(glViewport) X(glClear) X(glClearColor) X(glDrawArrays) X(glFinish) X(glFlush) \
    X(glGetError) X(glGenVertexArrays) X(glBindVertexArray) X(glCopyTexSubImage2D) X(glReadBuffer) \
    X(glInvalidateFramebuffer) X(glGetString) X(glCopyImageSubData) X(glReadPixels) X(glGenBuffers) X(glBindBuffer) \
    X(glBufferData)
#define DECL(name) static typeof(&name) p_##name;
GLFNS(DECL)

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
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
        char log[2048];
        p_glGetProgramInfoLog(p, sizeof(log), 0, log);
        printf("link: %s\n", log);
        exit(1);
    }
    p_glUseProgram(p);
    p_glUniform1i(p_glGetUniformLocation(p, "t0"), 0);
    return p;
}

enum { k_small = 48, k_heavy_size = 360 };
static GLuint g_heavy_prog, g_tiny_prog, g_heavy_fbo, g_heavy_tex;
static GLint g_iters_loc;
static GLuint g_tex[k_small], g_fbo[k_small], g_dummy, g_x, g_x_fbo;

static GLuint small_texture(void)
{
    static unsigned short half[8 * 8 * 4];
    for (int i = 0; i < 8 * 8 * 4; i++)
        half[i] = 0x3800; // 0.5
    GLuint t;
    p_glGenTextures(1, &t);
    p_glBindTexture(GL_TEXTURE_2D, t);
    p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, 8, 8);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 8, 8, GL_RGBA, GL_HALF_FLOAT, half);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    return t;
}

static GLuint fbo_of(GLuint texture)
{
    GLuint f;
    p_glGenFramebuffers(1, &f);
    p_glBindFramebuffer(GL_FRAMEBUFFER, f);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        printf("incomplete framebuffer\n");
        exit(1);
    }
    return f;
}

static void heavy(GLuint sampled, int iters)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, g_heavy_fbo);
    p_glViewport(0, 0, k_heavy_size, k_heavy_size);
    p_glUseProgram(g_heavy_prog);
    p_glUniform1i(g_iters_loc, iters);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, sampled);
    p_glDrawArrays(GL_TRIANGLES, 0, 3);
}

// a tiny pass's draw into the bound 8x8 framebuffer
static void tiny(GLuint sampled)
{
    p_glViewport(0, 0, 8, 8);
    p_glUseProgram(g_tiny_prog);
    p_glActiveTexture(GL_TEXTURE0);
    p_glBindTexture(GL_TEXTURE_2D, sampled);
    p_glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void pass(GLuint fbo, GLuint sampled)
{
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    tiny(sampled);
}

static int g_iters;
static double g_t;
// the time since the last lap, ms
static double lap(void)
{
    const double t = now_ms(), d = t - g_t;
    g_t = t;
    return d;
}

static void test_a(int chained, int flush)
{
    double bind[40], draw[40];
    p_glFinish();
    heavy(g_dummy, g_iters);
    lap();
    for (int i = 0; i < 40; i++) {
        p_glBindFramebuffer(GL_FRAMEBUFFER, g_fbo[i]);
        bind[i] = lap();
        tiny(chained && i > 0 ? g_tex[i - 1] : g_dummy);
        if (flush)
            p_glFlush();
        draw[i] = lap();
    }
    p_glFinish();
    const double finish = lap();
    printf("A %s%s: ", chained ? "chained (each samples the last)" : "independent", flush ? ", glFlush each" : "");
    int shown = 0;
    for (int i = 0; i < 40; i++)
        if (bind[i] > 0.5 || draw[i] > 0.5) {
            printf("pass %d bind %.2f draw %.2f; ", i, bind[i], draw[i]);
            shown++;
        }
    double sum = 0;
    for (int i = 0; i < 40; i++)
        sum += bind[i] + draw[i];
    printf("%s40 passes issued in %.2f ms, then glFinish %.2f\n", shown ? "" : "no call over 0.5 ms; ", sum, finish);
}

// B: X sampled by the heavy pass, then written
static void test_b(int how)
{
    static const char *names[] = {"a pass into X (loads)", "a pass into X, glClear first", "a pass into X, invalidated first",
                                  "glCopyTexSubImage2D into X", "glTexSubImage2D into X", "glCopyImageSubData into X"};
    static unsigned short half[8 * 8 * 4];
    p_glFinish();
    pass(g_fbo[0], g_dummy); // (a source for the copies, rendered before the heavy pass)
    heavy(g_x, g_iters);
    lap();
    double write = 0, after = 0;
    switch (how) {
    case 0:
    case 1:
    case 2:
        p_glBindFramebuffer(GL_FRAMEBUFFER, g_x_fbo);
        if (how == 1) {
            p_glClearColor(0, 0, 0, 0);
            p_glClear(GL_COLOR_BUFFER_BIT);
        } else if (how == 2) {
            const GLenum a = GL_COLOR_ATTACHMENT0;
            p_glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &a);
        }
        tiny(g_dummy);
        write = lap();
        break;
    case 3:
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo[0]);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, g_x);
        p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, 8, 8);
        write = lap();
        break;
    case 4:
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, g_x);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 8, 8, GL_RGBA, GL_HALF_FLOAT, half);
        write = lap();
        break;
    case 5:
        p_glCopyImageSubData(g_tex[0], GL_TEXTURE_2D, 0, 0, 0, 0, g_x, GL_TEXTURE_2D, 0, 0, 0, 0, 8, 8, 1);
        write = lap();
        break;
    }
    pass(g_fbo[1], g_dummy);
    pass(g_fbo[2], g_dummy);
    after = lap();
    p_glFinish();
    printf("B %-34s the write %6.2f ms, the next two passes %6.2f, glFinish %6.2f\n", names[how], write, after, lap());
}

// C: the chain's draw-copy-draw in one pass (target T = tex 3, copy to Y = tex 4), against the copy-free form
static void test_c(int copy_free)
{
    p_glFinish();
    heavy(g_dummy, g_iters);
    pass(g_fbo[3], g_dummy); // draw 1 into T
    lap();
    double copy = 0, draw2 = 0, next = 0;
    if (!copy_free) {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo[3]);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, g_tex[4]);
        p_glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, 8, 8);
        copy = lap();
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_fbo[3]);
        tiny(g_tex[4]); // draw 2 into T, sampling the copy
    } else {
        p_glBindFramebuffer(GL_FRAMEBUFFER, g_fbo[5]);
        tiny(g_tex[3]); // draw 2 into a fresh texture, sampling draw 1's
    }
    draw2 = lap();
    pass(g_fbo[6], copy_free ? g_tex[5] : g_tex[3]); // the next pass samples draw 2's result
    next = lap();
    p_glFinish();
    printf("C %-34s copy %6.2f ms, draw 2 %6.2f, the next pass %6.2f, glFinish %6.2f\n",
           copy_free ? "copy-free (draw 2 to a new texture)" : "draw, glCopyTexSubImage2D, draw", copy, draw2, next,
           lap());
}

// D: copies out of a texture the GPU renders behind the heavy pass
static void test_d(int how)
{
    static GLuint pbo;
    if (pbo == 0) {
        p_glGenBuffers(1, &pbo);
        p_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
        p_glBufferData(GL_PIXEL_PACK_BUFFER, 8 * 8 * 16, 0, GL_STREAM_READ);
        p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    p_glFinish();
    heavy(g_dummy, g_iters);
    pass(g_fbo[7], g_dummy);
    lap();
    if (how == 0) {
        p_glCopyImageSubData(g_tex[7], GL_TEXTURE_2D, 0, 0, 0, 0, g_tex[8], GL_TEXTURE_2D, 0, 0, 0, 0, 8, 8, 1);
    } else {
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo[7]);
        p_glReadBuffer(GL_COLOR_ATTACHMENT0);
        p_glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
        p_glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, 0);
        p_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    const double copy = lap();
    pass(g_fbo[9], g_dummy);
    const double next = lap();
    p_glFinish();
    printf("D %-34s the call %6.2f ms, the next pass %6.2f, glFinish %6.2f\n",
           how == 0 ? "glCopyImageSubData out of it" : "glReadPixels 1x1 into a buffer", copy, next, lap());
}

int main(int argc, char **argv)
{
    const double target = argc > 1 ? atof(argv[1]) : 20.0;
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!egl) egl = dlopen("libEGL.so", RTLD_NOW);
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW);
    if (!gles) gles = dlopen("libGLESv2.so", RTLD_NOW);
#define LOAD(name) p_##name = (typeof(&name))dlsym(gles, #name); if (!p_##name) { printf("no %s\n", #name); return 1; }
    GLFNS(LOAD)
    typeof(&eglGetDisplay) gd = dlsym(egl, "eglGetDisplay");
    typeof(&eglInitialize) ei = dlsym(egl, "eglInitialize");
    typeof(&eglChooseConfig) cc = dlsym(egl, "eglChooseConfig");
    typeof(&eglCreatePbufferSurface) cps = dlsym(egl, "eglCreatePbufferSurface");
    typeof(&eglBindAPI) ba = dlsym(egl, "eglBindAPI");
    typeof(&eglCreateContext) cctx = dlsym(egl, "eglCreateContext");
    typeof(&eglMakeCurrent) mc = dlsym(egl, "eglMakeCurrent");
    EGLDisplay d = gd(EGL_DEFAULT_DISPLAY);
    ei(d, 0, 0);
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40, EGL_NONE};
    EGLConfig config; EGLint n = 0;
    cc(d, attrs, &config, 1, &n);
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLSurface s = cps(d, config, pb);
    ba(EGL_OPENGL_ES_API);
    const EGLint ctx_attrs[] = {0x3098, 3, 0x30FB, 2, EGL_NONE};
    EGLContext c = cctx(d, config, EGL_NO_CONTEXT, ctx_attrs);
    if (!mc(d, s, s, c)) { printf("no context\n"); return 1; }
    printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));

    g_heavy_prog = program("#version 310 es\n"
                           "precision highp float;\n"
                           "uniform sampler2D t0;\n"
                           "uniform int u_iters;\n"
                           "layout(location = 0) out vec4 c0;\n"
                           "void main() {\n"
                           "  vec2 p = gl_FragCoord.xy * 0.003;\n"
                           "  vec4 a = texture(t0, p) + p.xyxy;\n"
                           "  for (int i = 0; i < u_iters; i++) a = sin(a * 1.01 + 0.1);\n"
                           "  c0 = a;\n"
                           "}\n");
    g_iters_loc = p_glGetUniformLocation(g_heavy_prog, "u_iters");
    g_tiny_prog = program("#version 310 es\n"
                          "precision mediump float;\n"
                          "uniform sampler2D t0;\n"
                          "layout(location = 0) out vec4 c0;\n"
                          "void main() { c0 = texture(t0, gl_FragCoord.xy * 0.05) * 0.9 + vec4(0.01); }\n");
    GLuint vao;
    p_glGenVertexArrays(1, &vao);
    p_glBindVertexArray(vao);
    p_glGenTextures(1, &g_heavy_tex);
    p_glBindTexture(GL_TEXTURE_2D, g_heavy_tex);
    p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, k_heavy_size, k_heavy_size);
    g_heavy_fbo = fbo_of(g_heavy_tex);
    for (int i = 0; i < k_small; i++) {
        g_tex[i] = small_texture();
        g_fbo[i] = fbo_of(g_tex[i]);
    }
    g_dummy = small_texture();
    g_x = small_texture();
    g_x_fbo = fbo_of(g_x);

    // the heavy pass's loop count for `target` ms (scaled from a short run, then checked)
    g_iters = 16;
    for (int round = 0; round < 3; round++) {
        p_glFinish();
        lap();
        heavy(g_dummy, g_iters);
        p_glFinish();
        const double ms = lap();
        printf("heavy pass, %d iterations: %.2f ms\n", g_iters, ms);
        if (round < 2 && ms > 0.05)
            g_iters = (int)(g_iters * target / ms) > 1 ? (int)(g_iters * target / ms) : 1;
    }
    for (int rep = 0; rep < 2; rep++) {
        printf("-- repetition %d\n", rep + 1);
        test_a(0, 0);
        test_a(1, 0);
        test_a(0, 1);
        for (int how = 0; how < 6; how++)
            test_b(how);
        test_c(0);
        test_c(1);
        test_d(0);
        test_d(1);
    }
    printf("gl error 0x%x\n", p_glGetError());
    return 0;
}
