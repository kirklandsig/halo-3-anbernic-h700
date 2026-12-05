// gs_test: which rectangle-list geometry shader forms Mesa (llvmpipe) draws. One rectangle as three corners
// (-1,1), (1,1), (-1,-1) through a pass-through vertex shader and each GS variant into a 64x64 target; prints the
// covered texel count (4096 = the whole rectangle).
// Build/run: tools/tests/run_gs_test.sh
#include "gles_gl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GLuint compile(GLenum type, const char *text)
{
    GLuint s = g_gl.glCreateShader(type);
    g_gl.glShaderSource(s, 1, &text, 0);
    g_gl.glCompileShader(s);
    GLint ok = 0;
    g_gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        g_gl.glGetShaderInfoLog(s, sizeof(log), 0, log);
        printf("compile: %s\n", log);
    }
    return s;
}

static const char *k_vs = "#version 320 es\n"
                          "layout(location = 0) in highp vec2 position;\n"
                          "layout(location = 0) out highp vec4 xe_l0;\n"
                          "invariant gl_Position;\n"
                          "void main() { xe_l0 = vec4(position, 0.0, 1.0); gl_Position = vec4(position, 0.5, 1.0); }\n";
static const char *k_fs = "#version 320 es\n"
                          "layout(location = 0) in highp vec4 xe_l0;\n"
                          "layout(location = 0) out highp vec4 color;\n"
                          "void main() { color = vec4(1.0, xe_l0.xy * 0.5 + 0.5, 1.0); }\n";

static const char *k_gs_head = "#version 320 es\nprecision highp float;\nprecision highp int;\n"
                               "layout(triangles) in;\nlayout(triangle_strip, max_vertices = %d) out;\n"
                               "layout(location = 0) in highp vec4 xe_in_l0[];\nlayout(location = 0) out highp vec4 xe_l0;\n";

struct s_variant {
    const char *name;
    int max_vertices;
    const char *body;
};

static const s_variant k_variants[] = {
    { "pass-through 3", 3,
      "void main() { for (int i = 0; i < 3; i++) { gl_Position = gl_in[i].gl_Position; xe_l0 = xe_in_l0[i]; "
      "EmitVertex(); } }\n" },
    { "pass-through 3, max 4", 4,
      "void main() { for (int i = 0; i < 3; i++) { gl_Position = gl_in[i].gl_Position; xe_l0 = xe_in_l0[i]; "
      "EmitVertex(); } }\n" },
    { "fourth corner, fixed order", 4,
      "void main() { for (int i = 0; i < 3; i++) { gl_Position = gl_in[i].gl_Position; xe_l0 = xe_in_l0[i]; "
      "EmitVertex(); }\n gl_Position = gl_in[1].gl_Position - gl_in[0].gl_Position + gl_in[2].gl_Position; "
      "xe_l0 = xe_in_l0[1] - xe_in_l0[0] + xe_in_l0[2]; EmitVertex(); }\n" },
    { "locals, corner chosen", 4,
      "void main() {\n vec4 p[3] = vec4[3](gl_in[0].gl_Position, gl_in[1].gl_Position, gl_in[2].gl_Position);\n"
      " vec4 l0[3] = vec4[3](xe_in_l0[0], xe_in_l0[1], xe_in_l0[2]);\n"
      " vec2 d0 = p[2].xy - p[1].xy, d1 = p[0].xy - p[2].xy, d2 = p[1].xy - p[0].xy;\n"
      " float e0 = dot(d0, d0), e1 = dot(d1, d1), e2 = dot(d2, d2);\n"
      " int c = (e0 > e1 && e0 > e2) ? 0 : (e1 > e2 ? 1 : 2);\n"
      " int a = c == 2 ? 0 : c + 1, b = c == 0 ? 2 : c - 1;\n"
      " int corner[3] = int[3](c, a, b);\n"
      " for (int i = 0; i < 3; i++) { gl_Position = p[corner[i]]; xe_l0 = l0[corner[i]]; EmitVertex(); }\n"
      " gl_Position = p[a] - p[c] + p[b]; xe_l0 = l0[a] - l0[c] + l0[b]; EmitVertex();\n}\n" },
    { "locals, corner chosen, unrolled", 4,
      "void main() {\n vec4 p[3] = vec4[3](gl_in[0].gl_Position, gl_in[1].gl_Position, gl_in[2].gl_Position);\n"
      " vec4 l0[3] = vec4[3](xe_in_l0[0], xe_in_l0[1], xe_in_l0[2]);\n"
      " vec2 d0 = p[2].xy - p[1].xy, d1 = p[0].xy - p[2].xy, d2 = p[1].xy - p[0].xy;\n"
      " float e0 = dot(d0, d0), e1 = dot(d1, d1), e2 = dot(d2, d2);\n"
      " int c = (e0 > e1 && e0 > e2) ? 0 : (e1 > e2 ? 1 : 2);\n"
      " int a = c == 2 ? 0 : c + 1, b = c == 0 ? 2 : c - 1;\n"
      " gl_Position = p[c]; xe_l0 = l0[c]; EmitVertex();\n"
      " gl_Position = p[a]; xe_l0 = l0[a]; EmitVertex();\n"
      " gl_Position = p[b]; xe_l0 = l0[b]; EmitVertex();\n"
      " gl_Position = p[a] - p[c] + p[b]; xe_l0 = l0[a] - l0[c] + l0[b]; EmitVertex();\n}\n" },
};

int main()
{
    setvbuf(stdout, 0, _IONBF, 0);
    const char *missing = 0;
    if (!gles_load(&missing)) {
        printf("no GLES: %s\n", missing);
        return 1;
    }
    EGLDisplay d = g_gl.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, 0, 0);
    EGLint major, minor;
    g_gl.eglInitialize(d, &major, &minor);
    g_gl.eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint attrs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
    EGLConfig config;
    EGLint n = 0;
    g_gl.eglChooseConfig(d, attrs, &config, 1, &n);
    const EGLint ctx_attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE };
    EGLContext c = g_gl.eglCreateContext(d, config, EGL_NO_CONTEXT, ctx_attrs);
    if (!g_gl.eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
        printf("eglMakeCurrent failed 0x%x (configs %d, context %p)\n", g_gl.eglGetError(), n, c);
        return 1;
    }
    printf("%s\n", (const char *)g_gl.glGetString(GL_RENDERER));
    GLuint vao, buffer, fbo, target;
    g_gl.glGenVertexArrays(1, &vao);
    g_gl.glBindVertexArray(vao);
    const float corners[6] = { -1, 1, 1, 1, -1, -1 };
    g_gl.glGenBuffers(1, &buffer);
    g_gl.glBindBuffer(GL_ARRAY_BUFFER, buffer);
    g_gl.glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
    g_gl.glVertexAttribFormat(0, 2, GL_FLOAT, GL_FALSE, 0);
    g_gl.glVertexAttribBinding(0, 0);
    g_gl.glBindVertexBuffer(0, buffer, 0, 8);
    g_gl.glEnableVertexAttribArray(0);
    g_gl.glGenTextures(1, &target);
    g_gl.glBindTexture(GL_TEXTURE_2D, target);
    g_gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 64, 64);
    g_gl.glGenFramebuffers(1, &fbo);
    g_gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    g_gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    g_gl.glViewport(0, 0, 64, 64);
    static uint8_t pixels[64 * 64 * 4];
    for (const s_variant &v : k_variants) {
        char gs[4096];
        int len = snprintf(gs, sizeof(gs), k_gs_head, v.max_vertices);
        snprintf(gs + len, sizeof(gs) - len, "%s", v.body);
        GLuint program = g_gl.glCreateProgram();
        g_gl.glAttachShader(program, compile(GL_VERTEX_SHADER, k_vs));
        g_gl.glAttachShader(program, compile(GL_GEOMETRY_SHADER, gs));
        g_gl.glAttachShader(program, compile(GL_FRAGMENT_SHADER, k_fs));
        g_gl.glLinkProgram(program);
        GLint linked = 0;
        g_gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
        g_gl.glUseProgram(program);
        const float zero[4] = {};
        g_gl.glClearBufferfv(GL_COLOR, 0, zero);
        g_gl.glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
        g_gl.glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        int covered = 0;
        for (int i = 0; i < 64 * 64; i++)
            covered += pixels[4 * i] != 0;
        printf("%-34s linked %d, covered %4d, GL error 0x%x\n", v.name, linked, covered, g_gl.glGetError());
        g_gl.glDeleteProgram(program);
    }
    return 0;
}
