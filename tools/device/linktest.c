// linktest: what one linked program costs the Mali driver in process memory and time. Compiles and links a vertex /
// fragment pair N times (a different #define each time, so nothing is cached), printing the process's resident memory
// after each link; then the same with glReleaseShaderCompiler after each link. With --binaries: what loading cached
// program binaries costs.
// Build (WSL): tools/device/build_linktest.sh
// Run: ./linktest VS.vert FS.frag N  |  ./linktest --binaries finish|nofinish CACHE/*.bin
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>

#define FN(lib, name) typeof(&name) p_##name = (typeof(&name))dlsym(lib, #name)

static char *read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { printf("cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *t = malloc(n + 1);
    fread(t, 1, n, f);
    t[n] = 0;
    fclose(f);
    return t;
}

static long rss_kb(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    long size = 0, resident = 0;
    fscanf(f, "%ld %ld", &size, &resident);
    fclose(f);
    return resident * 4;
}

static long rss_anon_kb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    long kb = 0;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "RssAnon: %ld", &kb) == 1)
            break;
    fclose(f);
    return kb;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    if (argc < 4) { printf("usage: linktest VS FS N\n"); return 1; }
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!egl) egl = dlopen("libEGL.so", RTLD_NOW);
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW);
    if (!gles) gles = dlopen("libGLESv2.so", RTLD_NOW);
    FN(egl, eglGetDisplay); FN(egl, eglInitialize); FN(egl, eglChooseConfig); FN(egl, eglCreatePbufferSurface);
    FN(egl, eglBindAPI); FN(egl, eglCreateContext); FN(egl, eglMakeCurrent);
    FN(gles, glCreateShader); FN(gles, glShaderSource); FN(gles, glCompileShader); FN(gles, glGetShaderiv);
    FN(gles, glGetShaderInfoLog); FN(gles, glCreateProgram); FN(gles, glAttachShader); FN(gles, glLinkProgram);
    FN(gles, glGetProgramiv); FN(gles, glDeleteShader); FN(gles, glDetachShader); FN(gles, glReleaseShaderCompiler);
    FN(gles, glGetProgramInfoLog); FN(gles, glDeleteProgram);
    EGLDisplay d = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    p_eglInitialize(d, 0, 0);
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40, EGL_NONE};
    EGLConfig config; EGLint n = 0;
    p_eglChooseConfig(d, attrs, &config, 1, &n);
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLSurface s = p_eglCreatePbufferSurface(d, config, pb);
    p_eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctx[] = {0x3098, 3, 0x30FB, 2, EGL_NONE};
    EGLContext c = p_eglCreateContext(d, config, EGL_NO_CONTEXT, ctx);
    p_eglMakeCurrent(d, s, s, c);
    if (strcmp(argv[1], "--binaries") == 0) {
        // the program binary cache (gles_programs/*.bin: magic, format, length, binary): load each, glFinish, then
        // the process's anonymous memory
        FN(gles, glProgramBinary); FN(gles, glFinish);
        const int count = argc - 3;
        long before = rss_anon_kb(), start = before;
        for (int i = 0; i < count; i++) {
            FILE *f = fopen(argv[3 + i], "rb");
            unsigned header[3] = {0};
            if (!f || fread(header, sizeof(header), 1, f) != 1) { printf("cannot read %s\n", argv[3 + i]); return 1; }
            void *data = malloc(header[2]);
            fread(data, header[2], 1, f);
            fclose(f);
            double t0 = now_ms();
            GLuint p = p_glCreateProgram();
            p_glProgramBinary(p, header[1], data, (GLsizei)header[2]);
            free(data);
            GLint ok = 0;
            p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
            const double load = now_ms() - t0;
            const long loaded = rss_anon_kb();
            if (strcmp(argv[2], "finish") == 0)
                p_glFinish();
            printf("%2d %s %u bytes: %s %.1f ms, anon +%ld KB after load, +%ld KB after finish (total +%ld KB)\n", i,
                   strrchr(argv[3 + i], '/') + 1, header[2], ok ? "ok" : "FAILED", load, loaded - before,
                   rss_anon_kb() - loaded, rss_anon_kb() - start);
            before = rss_anon_kb();
        }
        return 0;
    }
    if (strstr(argv[1], ".comp") != 0) {
        // a compute shader alone: compile and link once, rss and time
        char *cs = read_text(argv[1]);
        const char *parts[2] = {"#version 320 es\n#define XE_LINKED 1\n", strchr(cs, '\n') + 1};
        double t0 = now_ms();
        GLuint c = p_glCreateShader(0x91B9 /* GL_COMPUTE_SHADER */);
        p_glShaderSource(c, 2, parts, 0);
        p_glCompileShader(c);
        GLint ok = 0;
        p_glGetShaderiv(c, GL_COMPILE_STATUS, &ok);
        printf("compute compile %s: %.0f ms, rss %ld KB\n", ok ? "ok" : "FAILED", now_ms() - t0, rss_kb());
        GLuint p = p_glCreateProgram();
        p_glAttachShader(p, c);
        p_glLinkProgram(p);
        p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
        GLint binary = 0;
        p_glGetProgramiv(p, 0x8741, &binary);
        printf("compute link %s: %.0f ms total, rss %ld KB, binary %d bytes\n", ok ? "ok" : "FAILED", now_ms() - t0,
               rss_kb(), binary);
        return 0;
    }
    char *vs = read_text(argv[1]), *fs = read_text(argv[2]);
    char *vbody = strchr(vs, '\n') + 1, *fbody = strchr(fs, '\n') + 1;
    const int count = atoi(argv[3]);
    printf("start rss %ld KB\n", rss_kb());
    for (int pass = 0; pass < 2; pass++) {
        long before = rss_kb();
        for (int i = 0; i < count; i++) {
            char defines[256];
            snprintf(defines, sizeof(defines), "#define LINKTEST_%d_%d 1\n", pass, i);
            const char *vparts[3] = {"#version 320 es\n", defines, vbody};
            const char *fparts[3] = {"#version 320 es\n", defines, fbody};
            double t0 = now_ms();
            GLuint v = p_glCreateShader(GL_VERTEX_SHADER), f = p_glCreateShader(GL_FRAGMENT_SHADER);
            p_glShaderSource(v, 3, vparts, 0);
            p_glShaderSource(f, 3, fparts, 0);
            p_glCompileShader(v);
            p_glCompileShader(f);
            GLint ok = 0;
            p_glGetShaderiv(v, GL_COMPILE_STATUS, &ok);
            if (!ok) { char log[512]; p_glGetShaderInfoLog(v, 512, 0, log); printf("vs: %s\n", log); }
            p_glGetShaderiv(f, GL_COMPILE_STATUS, &ok);
            if (!ok) { char log[512]; p_glGetShaderInfoLog(f, 512, 0, log); printf("fs: %s\n", log); }
            GLuint p = p_glCreateProgram();
            p_glAttachShader(p, v);
            p_glAttachShader(p, f);
            p_glLinkProgram(p);
            p_glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (!ok) { char log[512]; p_glGetProgramInfoLog(p, 512, 0, log); printf("link: %s\n", log); }
            p_glDetachShader(p, v);
            p_glDetachShader(p, f);
            p_glDeleteShader(v);
            p_glDeleteShader(f);
            if (pass == 1)
                p_glReleaseShaderCompiler();
            GLint binary = 0;
            p_glGetProgramiv(p, 0x8741 /* GL_PROGRAM_BINARY_LENGTH */, &binary);
            printf("pass %d link %d: %.0f ms, rss %ld KB (+%ld), binary %d bytes\n", pass, i, now_ms() - t0, rss_kb(),
                   rss_kb() - before, binary);
            before = rss_kb();
        }
    }
    return 0;
}
