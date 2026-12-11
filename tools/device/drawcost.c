// drawcost: what one draw costs the Mali driver's CPU side, by the state that changes between draws. Draws N small
// indexed meshes a frame into a 360x360 FBO (RGBA8 + depth/stencil), the game's shape: a program reading five
// uniform blocks bound by range from one ring buffer (as gles_backend.cpp bind_blocks), four textures, six vertex
// attributes; per case one kind of change per draw. Prints the issue time per draw (glDraw* calls and the binds,
// without the frame's glFinish) and the frame time with it.
// Build (WSL): tools/device/build_tool.sh drawcost.c drawcost -I ~/h700/deps/glinc -ldl
// Run: ./drawcost [draws per frame] [frames]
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
    X(glGenBuffers) X(glBindBuffer) X(glBufferData) X(glBindBufferRange) X(glGetUniformBlockIndex) \
    X(glUniformBlockBinding) X(glGenVertexArrays) X(glBindVertexArray) X(glVertexAttribPointer) \
    X(glEnableVertexAttribArray) X(glVertexAttribI4ui) X(glGenTextures) X(glBindTexture) X(glTexStorage2D) \
    X(glTexSubImage2D) X(glTexParameteri) X(glActiveTexture) X(glGetUniformLocation) X(glUniform1i) X(glUniform4fv) \
    X(glGenFramebuffers) X(glBindFramebuffer) X(glFramebufferTexture2D) X(glGenRenderbuffers) X(glBindRenderbuffer) \
    X(glRenderbufferStorage) X(glFramebufferRenderbuffer) X(glCheckFramebufferStatus) X(glViewport) X(glClear) \
    X(glEnable) X(glDisable) X(glDepthFunc) X(glDrawElements) X(glDrawRangeElements) \
    X(glDrawElementsInstancedBaseVertex) X(glFinish) X(glGetError) X(glGenerateMipmap) X(glGetIntegerv) \
    X(glBlendFunc) X(glDepthMask) X(glStencilFunc) X(glStencilOp) X(glStencilMask) X(glGetString) \
    X(glBufferSubData) X(glMapBufferRange) X(glUnmapBuffer) X(glInvalidateFramebuffer) X(glClearColor)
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

// Five blocks as the translated modules declare them (system, float_vs, float_ps, bool_loop, fetch); the vertex
// shader reads six rows of xe_c_vs and a draw-index attribute, the fragment shader four rows of xe_c_ps and four
// textures. `variant` changes a constant so two programs differ.
static GLuint program(int variant)
{
    static const char *vs_fmt =
        "#version 320 es\n"
        "layout(std140) uniform xe_system { vec4 xe_sys[16]; };\n"
        "layout(std140) uniform xe_float_vs { vec4 xe_c_vs[256]; };\n"
        "layout(std140) uniform xe_bool_loop { uvec4 xe_b[16]; };\n"
        "layout(location = 0) in vec4 a0; layout(location = 1) in vec4 a1; layout(location = 2) in vec4 a2;\n"
        "layout(location = 3) in vec4 a3; layout(location = 4) in vec4 a4; layout(location = 5) in vec4 a5;\n"
        "layout(location = 6) in uvec4 a_draw;\n"
        "uniform vec4 u_vs[32];\n"
        "out vec4 v0; out vec4 v1; out vec4 v2;\n"
        "void main() {\n"
        "  vec4 p = vec4(a0.xyz, 1.0);\n"
        "  float k = float(a_draw.x & 1u) * 1e-6;\n"
        "  gl_Position = vec4(dot(p, xe_c_vs[0]), dot(p, xe_c_vs[1]), dot(p, xe_c_vs[2]), dot(p, xe_c_vs[3]) + k);\n"
        "  v0 = a1 * xe_c_vs[4] + a2 + u_vs[0]; v1 = a3 * xe_c_vs[5] + a4 * %d.0 + u_vs[31];\n"
        "  v2 = a5 + xe_sys[1] + vec4(xe_b[1]);\n"
        "}\n";
    static const char *fs_fmt =
        "#version 320 es\n"
        "precision mediump float;\n"
        "layout(std140) uniform xe_system { vec4 xe_sys[16]; };\n"
        "layout(std140) uniform xe_float_ps { vec4 xe_c_ps[256]; };\n"
        "layout(std140) uniform xe_fetch { uvec4 xe_f[32]; };\n"
        "uniform sampler2D t0, t1, t2, t3;\n"
        "uniform vec4 u_extra[32];\n"
        "in vec4 v0; in vec4 v1; in vec4 v2;\n"
        "layout(location = 0) out vec4 c0;\n"
        "void main() {\n"
        "  vec4 a = texture(t0, v0.xy) * xe_c_ps[0] + texture(t1, v0.zw) * xe_c_ps[1];\n"
        "  vec4 b = texture(t2, v1.xy) * xe_c_ps[2] + texture(t3, v1.zw) * xe_c_ps[3];\n"
        "  c0 = a + b + v2 * xe_sys[0] + vec4(xe_f[1]) * 1e-9 + u_extra[0] + u_extra[31] + vec4(%d.0 * 1e-6);\n"
        "}\n";
    char vs[4096], fs[4096];
    snprintf(vs, sizeof(vs), vs_fmt, variant + 1);
    snprintf(fs, sizeof(fs), fs_fmt, variant);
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
    static const char *blocks[5] = {"xe_system", "xe_float_vs", "xe_float_ps", "xe_bool_loop", "xe_fetch"};
    for (int b = 0; b < 5; b++) {
        GLuint i = p_glGetUniformBlockIndex(p, blocks[b]);
        if (i != GL_INVALID_INDEX)
            p_glUniformBlockBinding(p, i, b);
    }
    p_glUseProgram(p);
    static const char *units[4] = {"t0", "t1", "t2", "t3"};
    for (int t = 0; t < 4; t++)
        p_glUniform1i(p_glGetUniformLocation(p, units[t]), t);
    return p;
}

enum { k_static, k_ubo1, k_ubo5, k_ubo5_fs2, k_uniform16, k_uniform4, k_uniform64, k_tex1, k_tex4, k_prog, k_attr,
       k_vao, k_basevertex, k_range, k_state, k_game, k_game_uniform, k_game_attr, k_cases };
static const char *k_names[k_cases] = {
    "static (nothing changes)", "1 block rebound", "5 blocks rebound", "2 blocks rebound (vs, ps)",
    "glUniform4fv 16 vec4", "glUniform4fv 4 vec4", "glUniform4fv 64 vec4 (2 calls)", "1 texture rebound",
    "4 textures rebound", "program switch", "constant attribute (draw id)", "VAO switch", "base vertex varies",
    "glDrawRangeElements", "depth/blend toggles", "game-like (2 blocks, 2 tex, prog/4)",
    "game-like, constants by glUniform4fv 2x16", "game-like with attribute id"};

int main(int argc, char **argv)
{
    const int draws = argc > 1 ? atoi(argv[1]) : 600;
    const int frames = argc > 2 ? atoi(argv[2]) : 30;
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
    if (argc > 1 && strcmp(argv[1], "ext") == 0) { // `drawcost ext`: the driver's extensions (one a line)
        printf("%s / %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));
        for (const char *e = (const char *)p_glGetString(GL_EXTENSIONS); e && *e; e++)
            putchar(*e == ' ' ? '\n' : *e);
        putchar('\n');
        return 0;
    }
    printf("%s / %s, %d draws a frame, %d frames\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION), draws, frames);

    GLuint fbo, color, depth;
    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glGenTextures(1, &color);
    p_glBindTexture(GL_TEXTURE_2D, color);
    p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 360, 360);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    p_glGenRenderbuffers(1, &depth);
    p_glBindRenderbuffer(GL_RENDERBUFFER, depth);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 360, 360);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("fbo\n"); return 1; }
    p_glViewport(0, 0, 360, 360);

    GLuint programs[2] = {program(0), program(1)};
    // the ring: every draw's blocks at their own offsets (256-byte aligned), filled once
    GLint align = 256;
    p_glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &align);
    const int sizes[5] = {256, 4096, 4096, 256, 512};
    int per_draw = 0;
    for (int b = 0; b < 5; b++)
        per_draw += (sizes[b] + align - 1) / align * align;
    const size_t ring_size = (size_t)per_draw * (size_t)draws;
    float *fill = malloc(ring_size);
    for (size_t i = 0; i < ring_size / 4; i++)
        fill[i] = (i % 4 == 3) ? 1.0f : 0.001f * (float)(i % 97);
    GLuint ring;
    p_glGenBuffers(1, &ring);
    p_glBindBuffer(GL_UNIFORM_BUFFER, ring);
    p_glBufferData(GL_UNIFORM_BUFFER, ring_size, fill, GL_DYNAMIC_DRAW);
    // meshes: 64 vertices x 6 attributes, 300 indices each, 16 meshes in one buffer
    const int verts = 64 * 16;
    float *vdata = malloc((size_t)verts * 24 * sizeof(float));
    for (int v = 0; v < verts; v++)
        for (int a = 0; a < 24; a++)
            vdata[v * 24 + a] = (a < 3) ? ((float)((v * 7 + a * 13) % 64) / 64.0f - 0.5f) * 0.1f : 0.5f;
    unsigned short *idx = malloc(16 * 300 * sizeof(unsigned short));
    for (int m = 0; m < 16; m++)
        for (int i = 0; i < 300; i++)
            idx[m * 300 + i] = (unsigned short)(m * 64 + (i * 5) % 64);
    GLuint vbo, ibo, vaos[2];
    p_glGenBuffers(1, &vbo);
    p_glGenBuffers(1, &ibo);
    p_glGenVertexArrays(2, vaos);
    for (int k = 0; k < 2; k++) {
        p_glBindVertexArray(vaos[k]);
        p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        if (k == 0) p_glBufferData(GL_ARRAY_BUFFER, (size_t)verts * 24 * sizeof(float), vdata, GL_STATIC_DRAW);
        for (int a = 0; a < 6; a++) {
            p_glVertexAttribPointer(a, 4, GL_FLOAT, GL_FALSE, 24 * sizeof(float), (const void *)(uintptr_t)(a * 16 + k * 0));
            p_glEnableVertexAttribArray(a);
        }
        p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        if (k == 0) p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, 16 * 300 * sizeof(unsigned short), idx, GL_STATIC_DRAW);
    }
    p_glBindVertexArray(vaos[0]);
    GLuint tex[8];
    p_glGenTextures(8, tex);
    unsigned char *texels = malloc(256 * 256 * 4);
    for (int i = 0; i < 256 * 256 * 4; i++)
        texels[i] = (unsigned char)(i * 31);
    for (int t = 0; t < 8; t++) {
        p_glBindTexture(GL_TEXTURE_2D, tex[t]);
        p_glTexStorage2D(GL_TEXTURE_2D, 9, GL_RGBA8, 256, 256);
        p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, texels);
        p_glGenerateMipmap(GL_TEXTURE_2D);
        p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    }
    for (int t = 0; t < 4; t++) {
        p_glActiveTexture(GL_TEXTURE0 + t);
        p_glBindTexture(GL_TEXTURE_2D, tex[t]);
    }
    float uni[256];
    for (int i = 0; i < 256; i++)
        uni[i] = 0.001f * i;
    GLint loc_ps[2], loc_vs[2];
    for (int k = 0; k < 2; k++) {
        loc_ps[k] = p_glGetUniformLocation(programs[k], "u_extra");
        loc_vs[k] = p_glGetUniformLocation(programs[k], "u_vs");
    }
    int bound = 0; // the program in use (the k_game cases switch it)
    p_glEnable(GL_DEPTH_TEST);
    p_glDepthFunc(GL_GEQUAL);

    for (int kase = 0; kase < k_cases; kase++) {
        double issue = 0.0, total = 0.0, worst = 0.0;
        for (int f = 0; f < frames + 3; f++) {
            p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            p_glUseProgram(programs[0]);
            p_glBindVertexArray(vaos[0]);
            for (int b = 0; b < 5; b++)
                p_glBindBufferRange(GL_UNIFORM_BUFFER, b, ring, 0, sizes[b]);
            p_glClearColor(0, 0, 0, 0);
            p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            const double t0 = now_ms();
            for (int i = 0; i < draws; i++) {
                const size_t base = (size_t)per_draw * (size_t)i;
                size_t at = base;
                GLintptr offs[5];
                for (int b = 0; b < 5; b++) {
                    offs[b] = (GLintptr)at;
                    at += (sizes[b] + align - 1) / align * align;
                }
                const void *indices = (const void *)(uintptr_t)((i % 16) * 300 * sizeof(unsigned short));
                switch (kase) {
                case k_ubo1:
                    p_glBindBufferRange(GL_UNIFORM_BUFFER, 1, ring, offs[1], sizes[1]);
                    break;
                case k_ubo5:
                    for (int b = 0; b < 5; b++)
                        p_glBindBufferRange(GL_UNIFORM_BUFFER, b, ring, offs[b], sizes[b]);
                    break;
                case k_ubo5_fs2:
                case k_game:
                    p_glBindBufferRange(GL_UNIFORM_BUFFER, 1, ring, offs[1], sizes[1]);
                    p_glBindBufferRange(GL_UNIFORM_BUFFER, 2, ring, offs[2], sizes[2]);
                    break;
                case k_uniform16:
                    uni[0] = (float)i;
                    p_glUniform4fv(loc_ps[0], 16, uni);
                    break;
                case k_uniform4:
                    uni[0] = (float)i;
                    p_glUniform4fv(loc_ps[0], 4, uni);
                    break;
                case k_uniform64:
                    uni[0] = (float)i;
                    p_glUniform4fv(loc_ps[0], 32, uni);
                    p_glUniform4fv(loc_vs[0], 32, uni + 128);
                    break;
                case k_tex1:
                    p_glActiveTexture(GL_TEXTURE0);
                    p_glBindTexture(GL_TEXTURE_2D, tex[(i & 1) * 4]);
                    break;
                case k_tex4:
                    for (int t = 0; t < 4; t++) {
                        p_glActiveTexture(GL_TEXTURE0 + t);
                        p_glBindTexture(GL_TEXTURE_2D, tex[(i & 1) * 4 + t]);
                    }
                    break;
                case k_prog:
                    p_glUseProgram(programs[i & 1]);
                    break;
                case k_attr:
                case k_game_attr:
                    p_glVertexAttribI4ui(6, (GLuint)i, 0, 0, 0);
                    break;
                case k_vao:
                    p_glBindVertexArray(vaos[i & 1]);
                    break;
                case k_state:
                    if (i & 1) p_glEnable(GL_BLEND); else p_glDisable(GL_BLEND);
                    p_glDepthMask((i & 2) ? GL_TRUE : GL_FALSE);
                    break;
                default:
                    break;
                }
                if (kase == k_game || kase == k_game_attr || kase == k_game_uniform) {
                    if ((i & 1) == 0) {
                        p_glActiveTexture(GL_TEXTURE0);
                        p_glBindTexture(GL_TEXTURE_2D, tex[(i & 2) * 2]);
                        p_glActiveTexture(GL_TEXTURE1);
                        p_glBindTexture(GL_TEXTURE_2D, tex[(i & 2) * 2 + 1]);
                    }
                    if ((i & 3) == 0) {
                        bound = (i >> 2) & 1;
                        p_glUseProgram(programs[bound]);
                    }
                }
                if (kase == k_game_uniform) {
                    uni[0] = (float)i;
                    p_glUniform4fv(loc_vs[bound], 16, uni);
                    p_glUniform4fv(loc_ps[bound], 16, uni + 64);
                }
                if (kase == k_basevertex)
                    p_glDrawElementsInstancedBaseVertex(GL_TRIANGLES, 300, GL_UNSIGNED_SHORT, indices, 1, (i & 3) * 4);
                else if (kase == k_range)
                    p_glDrawRangeElements(GL_TRIANGLES, (i % 16) * 64, (i % 16) * 64 + 63, 300, GL_UNSIGNED_SHORT, indices);
                else
                    p_glDrawElements(GL_TRIANGLES, 300, GL_UNSIGNED_SHORT, indices);
            }
            const double t1 = now_ms();
            p_glFinish();
            const double t2 = now_ms();
            if (f >= 3) {
                issue += t1 - t0;
                total += t2 - t0;
                if (t1 - t0 > worst)
                    worst = t1 - t0;
            }
        }
        printf("%-38s issue %6.2f us/draw (%6.2f ms a frame, worst %6.2f), with finish %6.2f ms  err %x\n",
               k_names[kase], issue / frames / draws * 1000.0, issue / frames, worst, total / frames, p_glGetError());
        p_glUseProgram(programs[0]);
        p_glBindVertexArray(vaos[0]);
        p_glDisable(GL_BLEND);
        p_glDepthMask(GL_TRUE);
        for (int t = 0; t < 4; t++) {
            p_glActiveTexture(GL_TEXTURE0 + t);
            p_glBindTexture(GL_TEXTURE_2D, tex[t]);
        }
    }
    return 0;
}
