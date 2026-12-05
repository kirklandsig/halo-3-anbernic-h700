// port/sdk/d3d/gles_gl.cpp (H700 port): run-time loading of EGL and OpenGL ES 3.2 (gles_gl.h). GL entry points come from
// eglGetProcAddress, then libGLESv2's own symbols (Mali's eglGetProcAddress returns core GL functions too; Mesa's only
// extensions). Host code (halo3_gpu).
#include "gles_gl.h"

#include <dlfcn.h>

s_gles_funcs g_gl;

extern "C" int gles_load(const char **missing)
{
    static void *egl, *gles;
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
