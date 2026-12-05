// glsl_check: compiles (and links) GLSL ES 3.20 shaders with a real GLES 3.2 driver: Mesa's llvmpipe through a
// surfaceless EGL context on the PC (WSL), so the translator's GLSL output (port/tools/xenos_spirv glsl*.odin) is
// checked by a real compiler before it reaches the Mali.
//
//   cc -O2 -o glsl_check glsl_check.c -lEGL -lGLESv2
//   LIBGL_ALWAYS_SOFTWARE=1 EGL_PLATFORM=surfaceless ./glsl_check [-v] < jobs.txt > results.txt
//
// Jobs, one per line on stdin (paths without spaces; DEFINES: `NAME=VALUE` items separated by ';', or `-` for none;
// they are inserted after the #version line):
//   C <stage> <path> [DEFINES]          compile one shader (stage: vert, frag, comp, tesc, tese, geom)
//   P <stage> <path> [DEFINES]          compile it and link it alone as a separable program (glCreateShaderProgramv)
//   L <vs> <fs> [DEFINES]               compile a vertex and a fragment shader and link them into one program
//   G <vs> <gs> <fs> [DEFINES]          the same with a geometry shader between them
//   X <DEFINES> <stage>:<path> ...      compile any set of stages (up to 6) and link them into one program
// Output, one line per job: `OK <job line>` or `FAIL <job line>` followed by the info log lines indented by a tab, then
// a summary line `# ok N fail M` on stderr. Exit status 0 when nothing failed.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_verbose;

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = malloc((size_t)n + 1);
    if (fread(s, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(s);
        return 0;
    }
    fclose(f);
    s[n] = 0;
    return s;
}

static GLenum stage_enum(const char *s)
{
    if (!strcmp(s, "vert")) return GL_VERTEX_SHADER;
    if (!strcmp(s, "frag")) return GL_FRAGMENT_SHADER;
    if (!strcmp(s, "comp")) return GL_COMPUTE_SHADER;
    if (!strcmp(s, "tesc")) return GL_TESS_CONTROL_SHADER;
    if (!strcmp(s, "tese")) return GL_TESS_EVALUATION_SHADER;
    if (!strcmp(s, "geom")) return GL_GEOMETRY_SHADER;
    return 0;
}

// the source with `#define NAME VALUE` lines after its first line (#version)
static char *with_defines(const char *src, const char *defines)
{
    size_t extra = 0;
    if (defines && strcmp(defines, "-"))
        extra = strlen(defines) * 2 + 64;
    char *out = malloc(strlen(src) + extra + 2);
    const char *nl = strchr(src, '\n');
    size_t head = nl ? (size_t)(nl - src) + 1 : strlen(src);
    memcpy(out, src, head);
    char *w = out + head;
    if (extra) {
        const char *d = defines;
        while (*d) {
            const char *end = strchr(d, ';');
            size_t len = end ? (size_t)(end - d) : strlen(d);
            if (len) {
                w += sprintf(w, "#define ");
                for (size_t i = 0; i < len; i++)
                    *w++ = d[i] == '=' ? ' ' : d[i];
                *w++ = '\n';
            }
            d += len + (end ? 1 : 0);
        }
    }
    strcpy(w, src + head);
    return out;
}

static void print_log(const char *log)
{
    const char *p = log;
    while (p && *p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n)
            printf("\t%.*s\n", (int)n, p);
        p += n + (e ? 1 : 0);
    }
}

static GLuint compile(GLenum type, const char *path, const char *defines, int *ok)
{
    char *src = read_file(path);
    if (!src) {
        printf("\tcannot read %s\n", path);
        *ok = 0;
        return 0;
    }
    char *text = with_defines(src, defines);
    GLuint sh = glCreateShader(type);
    const char *texts[1] = {text};
    glShaderSource(sh, 1, texts, 0);
    glCompileShader(sh);
    GLint status = 0, len = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &status);
    glGetShaderiv(sh, GL_INFO_LOG_LENGTH, &len);
    if (!status || (g_verbose && len > 1)) {
        char *log = malloc((size_t)len + 1);
        log[0] = 0;
        glGetShaderInfoLog(sh, len, 0, log);
        printf("\t[%s]\n", path);
        print_log(log);
        free(log);
    }
    *ok = status != 0;
    free(src);
    free(text);
    return sh;
}

static int link_program(GLuint program)
{
    GLint status = 0, len = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &len);
    if (!status || (g_verbose && len > 1)) {
        char *log = malloc((size_t)len + 1);
        log[0] = 0;
        glGetProgramInfoLog(program, len, 0, log);
        print_log(log);
        free(log);
    }
    return status != 0;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v"))
            g_verbose = 1;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = get_platform_display ? get_platform_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0)
                                          : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major, minor;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) {
        fprintf(stderr, "glsl_check: no EGL display\n");
        return 2;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, config_attribs, &config, 1, &n) || n < 1) {
        const EGLint any[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
        if (!eglChooseConfig(dpy, any, &config, 1, &n) || n < 1) {
            fprintf(stderr, "glsl_check: no ES3 EGL config\n");
            return 2;
        }
    }
    const EGLint ctx_attribs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, ctx_attribs);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        fprintf(stderr, "glsl_check: no GLES 3.2 context (0x%x)\n", eglGetError());
        return 2;
    }
    fprintf(stderr, "# %s | %s | %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION),
            glGetString(GL_SHADING_LANGUAGE_VERSION));

    char line[8192];
    int ok_count = 0, fail_count = 0;
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#')
            continue;
        char kind[4] = {0}, a[2048] = {0}, b[2048] = {0}, c[2048] = {0}, d[4096] = {0};
        int fields = sscanf(line, "%3s %2047s %2047s %2047s %4095s", kind, a, b, c, d);
        int ok = 1;
        // collect the output of this job, then print it after the verdict line
        fflush(stdout);
        char *buf = 0;
        size_t buf_len = 0;
        FILE *mem = open_memstream(&buf, &buf_len);
        FILE *saved = stdout;
        stdout = mem;
        if (kind[0] == 'C' || kind[0] == 'P') {
            GLenum type = stage_enum(a);
            if (!type || fields < 3) {
                printf("\tbad job\n");
                ok = 0;
            } else {
                GLuint sh = compile(type, b, fields > 3 ? c : 0, &ok);
                if (ok && kind[0] == 'P') {
                    char *src = read_file(b);
                    char *text = with_defines(src, fields > 3 ? c : 0);
                    const char *texts[1] = {text};
                    GLuint program = glCreateShaderProgramv(type, 1, texts);
                    ok = link_program(program);
                    glDeleteProgram(program);
                    free(src);
                    free(text);
                }
                glDeleteShader(sh);
            }
        } else if (kind[0] == 'L' || kind[0] == 'G') {
            int geometry = kind[0] == 'G';
            const char *defines = geometry ? (fields > 4 ? d : 0) : (fields > 3 ? c : 0);
            int vok = 0, gok = 1, fok = 0;
            GLuint vs = compile(GL_VERTEX_SHADER, a, defines, &vok);
            GLuint gs = geometry ? compile(GL_GEOMETRY_SHADER, b, defines, &gok) : 0;
            GLuint fs = compile(GL_FRAGMENT_SHADER, geometry ? c : b, defines, &fok);
            ok = vok && gok && fok;
            if (ok) {
                GLuint program = glCreateProgram();
                glAttachShader(program, vs);
                if (gs)
                    glAttachShader(program, gs);
                glAttachShader(program, fs);
                glLinkProgram(program);
                ok = link_program(program);
                glDeleteProgram(program);
            }
            glDeleteShader(vs);
            if (gs)
                glDeleteShader(gs);
            glDeleteShader(fs);
        } else if (kind[0] == 'X') {
            char defines[4096] = {0}, rest[8192] = {0};
            GLuint program = glCreateProgram();
            GLuint shaders[6];
            int count = 0, pos = 0;
            if (sscanf(line, "%*s %4095s %n", defines, &pos) < 1)
                ok = 0;
            strncpy(rest, line + pos, sizeof rest - 1);
            for (char *tok = strtok(rest, " "); ok && tok && count < 6; tok = strtok(0, " ")) {
                char *colon = strchr(tok, ':');
                GLenum type = 0;
                if (colon) {
                    *colon = 0;
                    type = stage_enum(tok);
                }
                if (!type) {
                    printf("\tbad stage %s\n", tok);
                    ok = 0;
                    break;
                }
                int sok = 0;
                shaders[count] = compile(type, colon + 1, defines, &sok);
                glAttachShader(program, shaders[count++]);
                ok = ok && sok;
            }
            if (ok) {
                glLinkProgram(program);
                ok = link_program(program);
            }
            for (int i = 0; i < count; i++)
                glDeleteShader(shaders[i]);
            glDeleteProgram(program);
        } else {
            printf("\tunknown job kind\n");
            ok = 0;
        }
        fclose(mem);
        stdout = saved;
        printf("%s %s\n", ok ? "OK" : "FAIL", line);
        if (buf_len)
            fwrite(buf, 1, buf_len, stdout);
        free(buf);
        if (ok)
            ok_count++;
        else
            fail_count++;
    }
    fprintf(stderr, "# ok %d fail %d\n", ok_count, fail_count);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    return fail_count ? 1 : 0;
}
