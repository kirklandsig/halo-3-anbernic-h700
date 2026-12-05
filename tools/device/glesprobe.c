// glesprobe: the CubeXX Mali's OpenGL ES 3.2 limits and extensions that decide the Halo 3 GLES backend's design
// (vertex fetch from storage or texture buffers, uniform blocks, texture units, compute, program binaries, formats).
// Build (WSL): clang --target=aarch64-linux-gnu --sysroot=$HALO3_SYSROOT -I ~/h700/deps/glinc -O1 glesprobe.c -ldl -o glesprobe
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <EGL/egl.h>
#include <GLES3/gl32.h>

#define FN(lib, name) typeof(&name) p_##name = (typeof(&name))dlsym(lib, #name)

int main(void)
{
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!egl) egl = dlopen("libEGL.so", RTLD_NOW);
    if (!egl) egl = dlopen("libmali.so", RTLD_NOW);
    void *gles = dlopen("libGLESv2.so.2", RTLD_NOW);
    if (!gles) gles = dlopen("libGLESv2.so", RTLD_NOW);
    if (!gles) gles = egl;
    if (!egl || !gles) { printf("no EGL/GLES: %s\n", dlerror()); return 1; }
    FN(egl, eglGetDisplay); FN(egl, eglInitialize); FN(egl, eglQueryString); FN(egl, eglChooseConfig);
    FN(egl, eglCreatePbufferSurface); FN(egl, eglBindAPI); FN(egl, eglCreateContext); FN(egl, eglMakeCurrent);
    FN(egl, eglGetError);
    FN(gles, glGetString); FN(gles, glGetIntegerv); FN(gles, glGetStringi); FN(gles, glGetInternalformativ);
    EGLDisplay d = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (!p_eglInitialize(d, &major, &minor)) { printf("eglInitialize failed 0x%x\n", p_eglGetError()); return 1; }
    printf("EGL %d.%d vendor %s\nEGL extensions: %s\n", major, minor, p_eglQueryString(d, EGL_VENDOR),
           p_eglQueryString(d, EGL_EXTENSIONS));
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0x40 /* EGL_OPENGL_ES3_BIT */,
                            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLConfig config;
    EGLint n = 0;
    if (!p_eglChooseConfig(d, attrs, &config, 1, &n) || n < 1) { printf("no pbuffer config 0x%x\n", p_eglGetError()); return 1; }
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLSurface s = p_eglCreatePbufferSurface(d, config, pb);
    p_eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctx_attrs[] = {0x3098 /* EGL_CONTEXT_MAJOR_VERSION */, 3, 0x30FB /* EGL_CONTEXT_MINOR_VERSION */, 2, EGL_NONE};
    EGLContext c = p_eglCreateContext(d, config, EGL_NO_CONTEXT, ctx_attrs);
    if (c == EGL_NO_CONTEXT || !p_eglMakeCurrent(d, s, s, c)) { printf("context failed 0x%x\n", p_eglGetError()); return 1; }
    printf("GL_VERSION %s\nGL_RENDERER %s\nGLSL %s\n", p_glGetString(GL_VERSION), p_glGetString(GL_RENDERER),
           p_glGetString(GL_SHADING_LANGUAGE_VERSION));
    struct { GLenum e; const char *name; } limits[] = {
#define L(x) {x, #x}
        L(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS), L(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS), L(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS),
        L(GL_MAX_COMBINED_SHADER_STORAGE_BLOCKS), L(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS), L(GL_MAX_SHADER_STORAGE_BLOCK_SIZE),
        L(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT), L(GL_MAX_TEXTURE_BUFFER_SIZE), L(GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT),
        L(GL_MAX_UNIFORM_BLOCK_SIZE), L(GL_MAX_VERTEX_UNIFORM_BLOCKS), L(GL_MAX_FRAGMENT_UNIFORM_BLOCKS),
        L(GL_MAX_COMBINED_UNIFORM_BLOCKS), L(GL_MAX_UNIFORM_BUFFER_BINDINGS), L(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT),
        L(GL_MAX_VERTEX_UNIFORM_VECTORS), L(GL_MAX_FRAGMENT_UNIFORM_VECTORS), L(GL_MAX_TEXTURE_IMAGE_UNITS),
        L(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS), L(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS), L(GL_MAX_IMAGE_UNITS),
        L(GL_MAX_VERTEX_IMAGE_UNIFORMS), L(GL_MAX_FRAGMENT_IMAGE_UNIFORMS), L(GL_MAX_COLOR_ATTACHMENTS), L(GL_MAX_DRAW_BUFFERS),
        L(GL_MAX_SAMPLES), L(GL_MAX_VERTEX_ATTRIBS), L(GL_MAX_VERTEX_OUTPUT_COMPONENTS), L(GL_MAX_FRAGMENT_INPUT_COMPONENTS),
        L(GL_MAX_TEXTURE_SIZE), L(GL_MAX_ARRAY_TEXTURE_LAYERS), L(GL_MAX_3D_TEXTURE_SIZE), L(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS),
        L(GL_MAX_COMPUTE_SHARED_MEMORY_SIZE), L(GL_NUM_PROGRAM_BINARY_FORMATS), L(GL_NUM_SHADER_BINARY_FORMATS),
        L(GL_MAX_ELEMENT_INDEX), L(GL_MAX_ELEMENTS_INDICES), L(GL_MAX_ELEMENTS_VERTICES),
        L(GL_MAX_GEOMETRY_OUTPUT_VERTICES), L(GL_MAX_TESS_GEN_LEVEL), L(GL_MAX_FRAMEBUFFER_WIDTH),
#undef L
    };
    for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
        GLint v = -1;
        p_glGetIntegerv(limits[i].e, &v);
        printf("%-44s %d\n", limits[i].name, v);
    }
    GLint next = 0;
    p_glGetIntegerv(GL_NUM_EXTENSIONS, &next);
    printf("extensions (%d):", next);
    for (GLint i = 0; i < next; i++)
        printf(" %s", (const char *)p_glGetStringi(GL_EXTENSIONS, (GLuint)i));
    printf("\nrenderable (color): ");
    GLenum fmts[] = {GL_RGBA16F, GL_R11F_G11F_B10F, GL_RGB10_A2, GL_RG16F, GL_R32F, GL_RGBA32F, GL_RGBA8, GL_RGB565};
    const char *names[] = {"RGBA16F", "R11G11B10F", "RGB10A2", "RG16F", "R32F", "RGBA32F", "RGBA8", "RGB565"};
    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
        GLint samples = -1;
        p_glGetInternalformativ(GL_RENDERBUFFER, fmts[i], GL_NUM_SAMPLE_COUNTS, 1, &samples);
        printf("%s:%d ", names[i], samples);
    }
    printf("\n");
    return 0;
}
