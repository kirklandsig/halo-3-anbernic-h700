// etc_test: checks src/gles_etc.h against a real ETC2 / EAC decoder (Mesa's, on llvmpipe): test images are encoded,
// uploaded as compressed textures, drawn with texelFetch into an RGBA8 framebuffer and read back; prints PSNR per
// image and format, and the encoder's speed. A wrong block layout shows as a PSNR near 10 dB.
// Build (WSL): clang++ -O2 -I../../src etc_test.cpp ../../src/gles_gl.cpp -ldl -o etc_test
// Run: LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe EGL_PLATFORM=surfaceless ./etc_test
#include "gles_gl.h"
#include "gles_etc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static const int W = 128, H = 128;

static void make_image(int kind, uint8_t *rgba)
{
    srand(1234 + kind);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t *p = rgba + 4 * (y * W + x);
            switch (kind) {
            case 0: // smooth gradients
                p[0] = (uint8_t)(x * 2), p[1] = (uint8_t)(y * 2), p[2] = (uint8_t)((x + y)), p[3] = (uint8_t)(255 - x);
                break;
            case 1: // noise
                p[0] = (uint8_t)rand(), p[1] = (uint8_t)rand(), p[2] = (uint8_t)rand(), p[3] = (uint8_t)rand();
                break;
            case 2: { // a few flat colored tiles with edges, alpha steps
                const int t = (x / 9 + y / 7) % 4;
                static const uint8_t colors[4][4] = { { 200, 40, 30, 255 }, { 20, 160, 60, 0 }, { 30, 40, 220, 128 },
                                                      { 250, 250, 240, 64 } };
                for (int c = 0; c < 4; c++)
                    p[c] = colors[t][c];
                break;
            }
            default: { // "natural": smooth plus mild noise
                const double v = 128 + 90 * sin(x * 0.09) * cos(y * 0.07);
                for (int c = 0; c < 3; c++)
                    p[c] = (uint8_t)fmin(255, fmax(0, v + (c - 1) * 30 + (rand() % 13 - 6)));
                p[3] = (uint8_t)fmin(255, fmax(0, 255 - v + (rand() % 9 - 4)));
                break;
            }
            }
        }
}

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
        exit(1);
    }
    return s;
}

int main()
{
    const char *missing = 0;
    if (!gles_load(&missing)) {
        printf("no GLES: %s\n", missing);
        return 1;
    }
    EGLDisplay d = g_gl.eglGetPlatformDisplayEXT ? g_gl.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, 0, 0)
                                                 : g_gl.eglGetDisplay(EGL_DEFAULT_DISPLAY);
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
        printf("no context\n");
        return 1;
    }
    printf("%s\n", (const char *)g_gl.glGetString(GL_RENDERER));
    const char *vs = "#version 320 es\nvoid main() { vec2 p = vec2(float((gl_VertexID & 1) << 2) - 1.0, "
                     "float((gl_VertexID & 2) << 1) - 1.0); gl_Position = vec4(p, 0.0, 1.0); }\n";
    const char *fs = "#version 320 es\nprecision highp float;\nlayout(binding = 0) uniform highp sampler2D t;\n"
                     "layout(location = 0) out vec4 o;\nvoid main() { o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }\n";
    GLuint program = g_gl.glCreateProgram();
    g_gl.glAttachShader(program, compile(GL_VERTEX_SHADER, vs));
    g_gl.glAttachShader(program, compile(GL_FRAGMENT_SHADER, fs));
    g_gl.glLinkProgram(program);
    g_gl.glUseProgram(program);
    GLuint vao, fbo, target;
    g_gl.glGenVertexArrays(1, &vao);
    g_gl.glBindVertexArray(vao);
    g_gl.glGenTextures(1, &target);
    g_gl.glBindTexture(GL_TEXTURE_2D, target);
    g_gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
    g_gl.glGenFramebuffers(1, &fbo);
    g_gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    g_gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    g_gl.glViewport(0, 0, W, H);
    g_gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    struct { GLenum format; const char *name; int bytes; } formats[] = {
        { GL_COMPRESSED_RGB8_ETC2, "RGB8_ETC2", 8 }, { GL_COMPRESSED_RGBA8_ETC2_EAC, "RGBA8_ETC2_EAC", 16 },
        { GL_COMPRESSED_R11_EAC, "R11_EAC", 8 }, { GL_COMPRESSED_RG11_EAC, "RG11_EAC", 16 },
    };
    const char *images[] = { "gradient", "noise", "tiles", "natural" };
    static uint8_t source[W * H * 4], result[W * H * 4];
    static uint8_t blocks[(W / 4) * (H / 4) * 16];
    int worst = 1000;
    for (int image = 0; image < 4; image++) {
        make_image(image, source);
        for (const auto &f : formats) {
            const clock_t start = clock();
            for (int by = 0; by < H / 4; by++)
                for (int bx = 0; bx < W / 4; bx++) {
                    uint8_t px[16][4];
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++)
                            memcpy(px[x + 4 * y], source + 4 * ((by * 4 + y) * W + bx * 4 + x), 4);
                    uint8_t *o = blocks + (by * (W / 4) + bx) * f.bytes;
                    int values[16];
                    if (f.format == GL_COMPRESSED_RGB8_ETC2) {
                        etc::encode_etc1(px, o);
                    } else if (f.format == GL_COMPRESSED_RGBA8_ETC2_EAC) {
                        for (int i = 0; i < 16; i++)
                            values[i] = px[i][3];
                        etc::encode_eac(values, false, o);
                        etc::encode_etc1(px, o + 8);
                    } else {
                        for (int ch = 0; ch < (f.format == GL_COMPRESSED_RG11_EAC ? 2 : 1); ch++) {
                            for (int i = 0; i < 16; i++)
                                values[i] = (px[i][ch] * 2047 + 127) / 255;
                            etc::encode_eac(values, true, o + 8 * ch);
                        }
                    }
                }
            const double seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
            GLuint t;
            g_gl.glGenTextures(1, &t);
            g_gl.glBindTexture(GL_TEXTURE_2D, t);
            g_gl.glTexStorage2D(GL_TEXTURE_2D, 1, f.format, W, H);
            g_gl.glCompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, f.format, (W / 4) * (H / 4) * f.bytes, blocks);
            g_gl.glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
            g_gl.glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, result);
            g_gl.glDeleteTextures(1, &t);
            const GLenum error = g_gl.glGetError();
            // compared channels: RGB for ETC2 RGB, RGBA for RGBA8, R / RG for EAC
            const int first = 0, count = f.format == GL_COMPRESSED_RGB8_ETC2 ? 3
                                             : f.format == GL_COMPRESSED_RGBA8_ETC2_EAC ? 4
                                             : f.format == GL_COMPRESSED_R11_EAC ? 1 : 2;
            double se = 0, se_alpha = 0;
            for (int i = 0; i < W * H; i++)
                for (int ch = first; ch < count; ch++) {
                    const double e = (double)source[4 * i + ch] - result[4 * i + ch];
                    (ch == 3 ? se_alpha : se) += e * e;
                }
            const int rgb_channels = count > 3 ? 3 : count;
            const double mse = se / (W * H * rgb_channels), mse_a = se_alpha / (W * H);
            const double psnr = mse > 0 ? 10 * log10(255.0 * 255.0 / mse) : 99;
            const double psnr_a = count == 4 ? (mse_a > 0 ? 10 * log10(255.0 * 255.0 / mse_a) : 99) : 0;
            printf("%-9s %-15s PSNR %5.1f dB%s", images[image], f.name, psnr, count == 4 ? "" : "\n");
            if (count == 4)
                printf(", alpha %5.1f dB\n", psnr_a);
            if (error != GL_NO_ERROR)
                printf("  GL error 0x%x\n", error);
            // pass: smooth and natural images (hard multi-color edges are ETC1-mode's known weakness: no T / H modes)
            if ((image == 0 || image == 3) && (int)psnr < worst)
                worst = (int)psnr;
            if (image == 3)
                printf("  encode %.1f Mpixel/s\n", seconds > 0 ? W * H / seconds / 1e6 : 0.0);
        }
    }
    printf("worst PSNR (gradient, natural): %d dB\n", worst);
    return worst >= 33 ? 0 : 1;
}
