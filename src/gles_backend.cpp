// port/sdk/d3d/gles_backend.cpp (H700 port): the OpenGL ES 3.2 backend of the GPU seam (gpu_backend.h), for the
// Mali-G31 of the Allwinner H700 (libmali r20p0 has no Vulkan) and, for testing, Mesa. Host C++ (halo3_gpu), Linux.
// Design: the H700 port's documentation/gles-renderer.md.
//
// What it maps the seam onto:
//   - contexts: one EGL context per thread that calls in, all in one share group. Buffers, textures, samplers and
//     programs are shared; framebuffers, vertex arrays and queries are not, so they belong to the recording thread's
//     context (the thread that begins frames). Work another thread submits (uploads) ends with glFinish, so the
//     recording thread sees it;
//   - buffers: immutable storage (EXT_buffer_storage); upload and readback memory persistently mapped and coherent;
//   - images: immutable textures in D3D's orientation (row 0 is the top: the translated vertex shaders flip y, so the
//     backend renders upside down in GL's terms and every texture keeps the guest's row order). Formats the Mali lacks
//     are converted on upload: BC decoded (RGBA8, R8, RG8), BGRA byte order swapped, 16-bit normalized to half floats
//     without EXT_texture_norm16. A view is a texture and a component swizzle, set on the texture when it is bound;
//   - bind groups: CPU tables, read when a draw is recorded (uniform buffer ranges, views, samplers);
//   - pipelines: a linked program (one per vertex / pixel module pair) and fixed-function state, applied at the draw
//     against a shadow of the GL state;
//   - frames: a fence per frame slot; resources retired until the frame that last used them is done;
//   - presentation: an EGL window surface (X11 on the PC, fbdev on the handheld) blitted to with a vertical flip.
// Diagnostics: HALO3_GLES_DEBUG=1 logs KHR_debug errors (synchronous output); HALO3_GLES_SPIRV=1 accepts a SPIR-V
// pack and draws nothing (the backend's plumbing alone, before the GLSL pack).
#if defined(__linux__)

#include "gpu_backend.h"
#include "gpu_crt.h"
#include "gles_gl.h"
#include "gles_bcn.h"
#include "gles_etc.h"
#include "../../shaders/shader_pack.h"
#include "../../shaders/xenos_spirv_abi.h"
#include "../runtime/port_runtime.h"

#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <sys/resource.h>
#include <sys/stat.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef SHADER_PACK_MODULE_FORMAT_GLSL
#define SHADER_PACK_MODULE_FORMAT_GLSL 0x4c534c47u /* "GLSL": GLSL ES 3.2 text and metadata (version 5) */
#endif

// The frontend's CPU copies of the XeSystem [0] and XeVertexFetch [1] blocks it bound for the draw it records next
// (gpu_backend.h; set by vulkan_device.cpp's xe_bind, patch_arm64.py): each block's ring address and its source. The
// backend reads them from the source: the ring is upload memory, uncached for the CPU (each load a trip to DRAM).
const void *g_gles_block_ring[2], *g_gles_block_cpu[2];
uint32_t g_gles_vf_gen;
// HALO3_GLES_BLOOM_EVERY: whether this frame drops the bloom (set at the frame's start), and whether it drops what a
// bloom image of this size takes part in: passes into it, copies out of it (bloom_dropped) and the frontend's resolve
// handoffs of it (vulkan_device.cpp handoff_color_snapshot). Not the exposure's 1x1 images: they run every frame.
uint32_t g_gles_bloom_dropped;
bool gles_bloom_frozen(uint32_t width, uint32_t height)
{
    return g_gles_bloom_dropped != 0 && width <= 128u && height <= 128u && width * height > 1u;
}

namespace {

// ---- sizes ----

const uint32_t k_group_images = XE_BINDING_SAMPLER;               // bindings 0-127 of bind group 1
const uint32_t k_group_samplers = 6u * XE_SAMPLER_VARIANT_STRIDE; // bindings 128-319
const uint32_t k_group_buffers = 8;                               // bind group 0: the six blocks (and room)
const uint32_t k_units = 32;                                      // texture units a program may use
const uint32_t k_attributes = 16;                                 // vertex attributes a program may use
const uint32_t k_fbo_cache = 64;
const uint32_t k_occlusion_records = 1024;                        // per frame slot
const uintptr_t k_layout_constants = 1, k_layout_textures = 2, k_pipeline_layout_xenos = 1;

// ---- log ----

void log_text(const char *format, ...)
{
    char line[1024];
    memcpy(line, "gles: ", 6);
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line + 6, sizeof(line) - 6, format, arguments);
    va_end(arguments);
    port_write_error(line);
}

#define LOG_LIMIT(limit, ...)                                                                                          \
    do {                                                                                                               \
        static uint32_t reported_;                                                                                     \
        if (reported_ < (limit)) {                                                                                     \
            reported_++;                                                                                               \
            log_text(__VA_ARGS__);                                                                                     \
        }                                                                                                              \
    } while (0)
#define LOG_ONCE(...) LOG_LIMIT(1u, __VA_ARGS__)

// ---- formats ----

enum e_conversion : uint8_t {
    k_convert_none = 0,
    k_convert_swap_rb8,   // B8G8R8A8 bytes into R8G8B8A8
    k_convert_a1r5g5b5,   // A1R5G5B5 into GL's R5G5B5A1
    k_convert_bc1,        // BC1..BC5 decoded (gles_bcn.h kinds 1-5)
    k_convert_bc2,
    k_convert_bc3,
    k_convert_bc4,
    k_convert_bc5,
    k_convert_bc5_signed, // BC5 SNORM into RG8_SNORM
    k_convert_bc1_565,    // opaque BC1 into RGB565
    k_convert_etc,        // BC decoded (s_gl_format::bc_kind) and encoded again as ETC2 / EAC (gles_etc.h)
    k_convert_norm16,     // 16-bit unorm components into half floats (no EXT_texture_norm16)
    k_convert_snorm16,
    k_convert_zero,       // a format GL has nothing for: zeros
};

enum e_class : uint8_t {
    k_class_float = 0,    // float or normalized
    k_class_uint,
    k_class_sint,
    k_class_depth,        // depth / stencil
};

struct s_gl_format {
    GLenum internal, format, type;
    uint8_t conversion;   // e_conversion
    uint8_t cls;          // e_class
    uint8_t swap_rb;      // sampled with red and blue exchanged (packed 16-bit formats kept in GL's bit order)
    uint8_t bytes;        // bytes per texel GL receives
    uint8_t components;   // the 16-bit normalized conversions' component count
    uint8_t block_bytes;  // a compressed GL format's bytes per 4x4 block (ETC2 / EAC), else 0
    uint8_t bc_kind;      // k_convert_etc: the gles_bcn.h kind of the source blocks
};

s_gl_format make_format(GLenum internal, GLenum format, GLenum type, uint8_t bytes, uint8_t cls = k_class_float,
                        uint8_t conversion = k_convert_none, uint8_t swap_rb = 0, uint8_t components = 0)
{
    s_gl_format f = { internal, format, type, conversion, cls, swap_rb, bytes, components, 0, 0 };
    return f;
}

// A BC format kept compressed on the Mali: transcoded to `internal` (ETC2 / EAC) of `block_bytes` per block.
s_gl_format etc_format(GLenum internal, uint8_t block_bytes, uint8_t bc_kind)
{
    s_gl_format f = make_format(internal, 0, 0, 0, k_class_float, k_convert_etc);
    f.block_bytes = block_bytes;
    f.bc_kind = bc_kind;
    return f;
}

s_gl_format gl_format(uint32_t format, bool norm16, bool etc2 = false)
{
    if (etc2) {
        switch (format) {
        case k_gpu_format_bc2_unorm: return etc_format(GL_COMPRESSED_RGBA8_ETC2_EAC, 16, 2);
        case k_gpu_format_bc2_srgb: return etc_format(GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC, 16, 2);
        case k_gpu_format_bc3_unorm: return etc_format(GL_COMPRESSED_RGBA8_ETC2_EAC, 16, 3);
        case k_gpu_format_bc3_srgb: return etc_format(GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC, 16, 3);
        case k_gpu_format_bc4_unorm: return etc_format(GL_COMPRESSED_R11_EAC, 8, 4);
        case k_gpu_format_bc5_unorm: return etc_format(GL_COMPRESSED_RG11_EAC, 16, 5);
        default: break;
        }
    }
    switch (format) {
    case k_gpu_format_r8g8b8a8_unorm: return make_format(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    case k_gpu_format_r8g8b8a8_snorm: return make_format(GL_RGBA8_SNORM, GL_RGBA, GL_BYTE, 4);
    case k_gpu_format_r8g8b8a8_uscaled:
    case k_gpu_format_r8g8b8a8_uint: return make_format(GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, 4, k_class_uint);
    case k_gpu_format_r8g8b8a8_sscaled:
    case k_gpu_format_r8g8b8a8_sint: return make_format(GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE, 4, k_class_sint);
    case k_gpu_format_r8g8b8a8_srgb: return make_format(GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4);
    case k_gpu_format_b8g8r8a8_unorm:
        return make_format(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_swap_rb8);
    case k_gpu_format_b8g8r8a8_snorm:
        return make_format(GL_RGBA8_SNORM, GL_RGBA, GL_BYTE, 4, k_class_float, k_convert_swap_rb8);
    case k_gpu_format_b8g8r8a8_uscaled:
    case k_gpu_format_b8g8r8a8_uint:
        return make_format(GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, 4, k_class_uint, k_convert_swap_rb8);
    case k_gpu_format_b8g8r8a8_sscaled:
    case k_gpu_format_b8g8r8a8_sint:
        return make_format(GL_RGBA8I, GL_RGBA_INTEGER, GL_BYTE, 4, k_class_sint, k_convert_swap_rb8);
    case k_gpu_format_b8g8r8a8_srgb:
        return make_format(GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_swap_rb8);
    case k_gpu_format_a2b10g10r10_unorm: return make_format(GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4);
    case k_gpu_format_a2b10g10r10_uscaled:
    case k_gpu_format_a2b10g10r10_uint:
        return make_format(GL_RGB10_A2UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT_2_10_10_10_REV, 4, k_class_uint);
    case k_gpu_format_a2b10g10r10_snorm:
    case k_gpu_format_a2b10g10r10_sscaled:
    case k_gpu_format_a2b10g10r10_sint:
        return make_format(GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4, k_class_float, k_convert_zero);
    case k_gpu_format_r16g16_unorm:
        return norm16 ? make_format(GL_RG16_EXT, GL_RG, GL_UNSIGNED_SHORT, 4)
                      : make_format(GL_RG16F, GL_RG, GL_HALF_FLOAT, 4, k_class_float, k_convert_norm16, 0, 2);
    case k_gpu_format_r16g16_snorm:
        return norm16 ? make_format(GL_RG16_SNORM_EXT, GL_RG, GL_SHORT, 4)
                      : make_format(GL_RG16F, GL_RG, GL_HALF_FLOAT, 4, k_class_float, k_convert_snorm16, 0, 2);
    case k_gpu_format_r16g16_uscaled:
    case k_gpu_format_r16g16_uint: return make_format(GL_RG16UI, GL_RG_INTEGER, GL_UNSIGNED_SHORT, 4, k_class_uint);
    case k_gpu_format_r16g16_sscaled:
    case k_gpu_format_r16g16_sint: return make_format(GL_RG16I, GL_RG_INTEGER, GL_SHORT, 4, k_class_sint);
    case k_gpu_format_r16g16_sfloat: return make_format(GL_RG16F, GL_RG, GL_HALF_FLOAT, 4);
    case k_gpu_format_r16g16b16a16_unorm:
        return norm16 ? make_format(GL_RGBA16_EXT, GL_RGBA, GL_UNSIGNED_SHORT, 8)
                      : make_format(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8, k_class_float, k_convert_norm16, 0, 4);
    case k_gpu_format_r16g16b16a16_snorm:
        return norm16 ? make_format(GL_RGBA16_SNORM_EXT, GL_RGBA, GL_SHORT, 8)
                      : make_format(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8, k_class_float, k_convert_snorm16, 0, 4);
    case k_gpu_format_r16g16b16a16_uscaled:
    case k_gpu_format_r16g16b16a16_uint:
        return make_format(GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, 8, k_class_uint);
    case k_gpu_format_r16g16b16a16_sscaled:
    case k_gpu_format_r16g16b16a16_sint: return make_format(GL_RGBA16I, GL_RGBA_INTEGER, GL_SHORT, 8, k_class_sint);
    case k_gpu_format_r16g16b16a16_sfloat: return make_format(GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8);
    case k_gpu_format_r32_uint: return make_format(GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, 4, k_class_uint);
    case k_gpu_format_r32_sint: return make_format(GL_R32I, GL_RED_INTEGER, GL_INT, 4, k_class_sint);
    case k_gpu_format_r32_sfloat: return make_format(GL_R32F, GL_RED, GL_FLOAT, 4);
    case k_gpu_format_r32g32_uint: return make_format(GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT, 8, k_class_uint);
    case k_gpu_format_r32g32_sint: return make_format(GL_RG32I, GL_RG_INTEGER, GL_INT, 8, k_class_sint);
    case k_gpu_format_r32g32_sfloat: return make_format(GL_RG32F, GL_RG, GL_FLOAT, 8);
    case k_gpu_format_r32g32b32_uint: return make_format(GL_RGB32UI, GL_RGB_INTEGER, GL_UNSIGNED_INT, 12, k_class_uint);
    case k_gpu_format_r32g32b32_sint: return make_format(GL_RGB32I, GL_RGB_INTEGER, GL_INT, 12, k_class_sint);
    case k_gpu_format_r32g32b32_sfloat: return make_format(GL_RGB32F, GL_RGB, GL_FLOAT, 12);
    case k_gpu_format_r32g32b32a32_uint:
        return make_format(GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 16, k_class_uint);
    case k_gpu_format_r32g32b32a32_sint: return make_format(GL_RGBA32I, GL_RGBA_INTEGER, GL_INT, 16, k_class_sint);
    case k_gpu_format_r32g32b32a32_sfloat: return make_format(GL_RGBA32F, GL_RGBA, GL_FLOAT, 16);
    case k_gpu_format_r8_unorm: return make_format(GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1);
    case k_gpu_format_r8_snorm: return make_format(GL_R8_SNORM, GL_RED, GL_BYTE, 1);
    case k_gpu_format_r8g8_unorm: return make_format(GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2);
    case k_gpu_format_r8g8_snorm: return make_format(GL_RG8_SNORM, GL_RG, GL_BYTE, 2);
    case k_gpu_format_r16_unorm:
        return norm16 ? make_format(GL_R16_EXT, GL_RED, GL_UNSIGNED_SHORT, 2)
                      : make_format(GL_R16F, GL_RED, GL_HALF_FLOAT, 2, k_class_float, k_convert_norm16, 0, 1);
    case k_gpu_format_r16_snorm:
        return norm16 ? make_format(GL_R16_SNORM_EXT, GL_RED, GL_SHORT, 2)
                      : make_format(GL_R16F, GL_RED, GL_HALF_FLOAT, 2, k_class_float, k_convert_snorm16, 0, 1);
    case k_gpu_format_r16_sfloat: return make_format(GL_R16F, GL_RED, GL_HALF_FLOAT, 2);
    case k_gpu_format_b4g4r4a4_unorm_pack16:
        return make_format(GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, 2, k_class_float, k_convert_none, 1);
    case k_gpu_format_b5g6r5_unorm_pack16:
        return make_format(GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2, k_class_float, k_convert_none, 1);
    case k_gpu_format_a1r5g5b5_unorm_pack16:
        return make_format(GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2, k_class_float, k_convert_a1r5g5b5);
    case k_gpu_format_bc1_rgba_unorm:
        return make_format(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_bc1);
    case k_gpu_format_bc1_rgba_srgb:
        return make_format(GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_bc1);
    case k_gpu_format_bc2_unorm: return make_format(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_bc2);
    case k_gpu_format_bc2_srgb:
        return make_format(GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_bc2);
    case k_gpu_format_bc3_unorm: return make_format(GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_bc3);
    case k_gpu_format_bc3_srgb:
        return make_format(GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE, 4, k_class_float, k_convert_bc3);
    case k_gpu_format_bc4_unorm: return make_format(GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1, k_class_float, k_convert_bc4);
    case k_gpu_format_bc5_unorm: return make_format(GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2, k_class_float, k_convert_bc5);
    case k_gpu_format_bc5_snorm:
        return make_format(GL_RG8_SNORM, GL_RG, GL_BYTE, 2, k_class_float, k_convert_bc5_signed);
    case k_gpu_format_d24_unorm_s8_uint:
        return make_format(GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, 4, k_class_depth);
    case k_gpu_format_d32_sfloat_s8_uint:
        return make_format(GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 8, k_class_depth);
    default: return make_format(0, 0, 0, 0);
    }
}

bool is_bc(uint8_t conversion) { return conversion >= k_convert_bc1 && conversion <= k_convert_etc; }

// A signed RGTC channel block (BC4 / BC5 SNORM) into channel ch (of `stride` bytes per texel) of px.
void bc_channel_signed(const uint8_t *b, uint8_t *px, uint32_t stride, uint32_t ch)
{
    const int a0 = (int8_t)b[0] < -127 ? -127 : (int8_t)b[0], a1 = (int8_t)b[1] < -127 ? -127 : (int8_t)b[1];
    int v[8] = { a0, a1 };
    if (a0 > a1) {
        for (int i = 1; i < 7; i++)
            v[i + 1] = ((7 - i) * a0 + i * a1) / 7;
    } else {
        for (int i = 1; i < 5; i++)
            v[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        v[6] = -127;
        v[7] = 127;
    }
    uint64_t index = 0;
    for (int i = 0; i < 6; i++)
        index |= (uint64_t)b[2 + i] << (8 * i);
    for (uint32_t i = 0; i < 16; i++)
        px[i * stride + ch] = (uint8_t)(int8_t)v[(index >> (3 * i)) & 7];
}

// IEEE half from float, rounded to nearest (the 16-bit normalized conversions: values in [-1, 1]).
uint16_t half_from_float(float value)
{
    union { float f; uint32_t u; } in;
    in.f = value;
    const uint32_t sign = (in.u >> 16) & 0x8000u;
    const int32_t exponent = (int32_t)((in.u >> 23) & 0xff) - 127 + 15;
    uint32_t mantissa = in.u & 0x7fffffu;
    if (exponent <= 0) {
        if (exponent < -10)
            return (uint16_t)sign;
        mantissa |= 0x800000u;
        const uint32_t shift = (uint32_t)(14 - exponent);
        return (uint16_t)(sign | ((mantissa + (1u << (shift - 1))) >> shift));
    }
    if (exponent >= 31)
        return (uint16_t)(sign | 0x7c00u);
    const uint32_t rounded = ((uint32_t)exponent << 10 | mantissa >> 13) + ((mantissa >> 12) & 1u);
    return (uint16_t)(sign | rounded);
}

// The bytes of a w x h slice in f (blocks for the compressed formats, else tightly packed texels).
size_t converted_size(const s_gl_format &f, uint32_t w, uint32_t h)
{
    return f.block_bytes != 0 ? (size_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * f.block_bytes : (size_t)w * h * f.bytes;
}

// This thread's conversion buffer: kept between uploads up to k_scratch_kept bytes (a larger one is freed once used,
// scratch_done), as most textures are small and each malloc above the mmap threshold maps and zeroes fresh pages.
const size_t k_scratch_kept = 1u << 20;
__thread uint8_t *t_scratch;
__thread size_t t_scratch_size;

uint8_t *scratch(size_t bytes)
{
    if (bytes > t_scratch_size) {
        free(t_scratch);
        t_scratch = (uint8_t *)malloc(bytes);
        t_scratch_size = t_scratch != 0 ? bytes : 0u;
    }
    return t_scratch;
}

void scratch_done()
{
    if (t_scratch_size > k_scratch_kept) {
        free(t_scratch);
        t_scratch = 0;
        t_scratch_size = 0;
    }
}

// ---- parallel conversion ----
// Helper threads for the ETC transcoding of convert_slice, the costliest part of a texture's first upload (a 256x256
// BC3 level takes tens of ms on an A53, and a new area brings dozens): the calling thread hands out rows of blocks
// and converts rows itself until none is left. HALO3_GLES_CONVERT_THREADS helpers (default 3, 0: none).
struct s_convert_job {
    void (*run)(void *context, uint32_t row);
    void *context;
    uint32_t rows;
    uint32_t next; // the next row to claim (atomic)
};

struct s_convert_pool {
    pthread_mutex_t lock;
    pthread_cond_t start, finished;
    s_convert_job *job; // the job helpers may join, 0 between jobs
    uint64_t generation;
    uint32_t active;    // helpers in a job
    uint32_t helpers;
};
s_convert_pool g_convert_pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0,
                                  0, 0 };
pthread_once_t g_convert_once = PTHREAD_ONCE_INIT;
pthread_mutex_t g_convert_caller = PTHREAD_MUTEX_INITIALIZER; // one job at a time (another caller converts alone)

void claim_rows(s_convert_job &job)
{
    for (;;) {
        const uint32_t row = __atomic_fetch_add(&job.next, 1u, __ATOMIC_RELAXED);
        if (row >= job.rows)
            return;
        job.run(job.context, row);
    }
}

void *convert_helper(void *)
{
    s_convert_pool &p = g_convert_pool;
    uint64_t seen = 0;
    pthread_mutex_lock(&p.lock);
    for (;;) {
        while (p.generation == seen)
            pthread_cond_wait(&p.start, &p.lock);
        seen = p.generation;
        s_convert_job *job = p.job;
        if (job == 0)
            continue; // (finished before this helper woke)
        p.active++;
        pthread_mutex_unlock(&p.lock);
        claim_rows(*job);
        pthread_mutex_lock(&p.lock);
        if (--p.active == 0)
            pthread_cond_broadcast(&p.finished);
    }
    return 0;
}

uint32_t env_uint(const char *name, uint32_t fallback);

void start_convert_helpers()
{
    const uint32_t wanted = env_uint("HALO3_GLES_CONVERT_THREADS", 3);
    for (uint32_t i = 0; i < wanted && i < 8; i++) {
        pthread_t thread;
        if (pthread_create(&thread, 0, convert_helper, 0) != 0)
            break;
        pthread_setname_np(thread, "h3-convert");
        pthread_detach(thread);
        g_convert_pool.helpers++;
    }
}

// run(context, row) for every row in 0..rows-1 (blocks: the work in all of them), on this thread and the helpers
// (under 256 blocks, a small mip level, on this thread alone: waking the helpers would cost more).
void parallel_rows(uint32_t rows, uint32_t blocks, void (*run)(void *, uint32_t), void *context)
{
    s_convert_job job = { run, context, rows, 0 };
    pthread_once(&g_convert_once, start_convert_helpers);
    s_convert_pool &p = g_convert_pool;
    if (p.helpers == 0 || rows < 4 || blocks < 256u || pthread_mutex_trylock(&g_convert_caller) != 0) {
        claim_rows(job);
        return;
    }
    pthread_mutex_lock(&p.lock);
    p.job = &job;
    p.generation++;
    pthread_cond_broadcast(&p.start);
    pthread_mutex_unlock(&p.lock);
    claim_rows(job);
    pthread_mutex_lock(&p.lock);
    p.job = 0; // every row is claimed: a helper waking now has nothing to join
    while (p.active != 0)
        pthread_cond_wait(&p.finished, &p.lock);
    pthread_mutex_unlock(&p.lock);
    pthread_mutex_unlock(&g_convert_caller);
}

// convert_slice's ETC transcoding: a row of BC blocks decoded whole (4 texel rows), its 4x4 blocks encoded again;
// shrunk (shrink n): 2^n rows of BC blocks decoded, each texel encoded the mean of 2^n x 2^n source texels.
struct s_etc_rows {
    const s_gl_format *f;
    const uint8_t *source;
    uint32_t row_pitch, columns; // columns: output blocks
    uint8_t *out;
    uint32_t shrink;
};
__thread uint8_t *t_strip;
__thread size_t t_strip_size;

void etc_row(void *context, uint32_t by)
{
    const s_etc_rows &job = *(const s_etc_rows *)context;
    const s_gl_format &f = *job.f;
    const uint32_t columns = job.columns, k = 1u << job.shrink;
    const size_t source_width = (size_t)columns * 4u * k;              // texels of a decoded source row
    const size_t decoded = source_width * 4u * k * 4u, wanted = decoded + (k > 1u ? (size_t)columns * 64u : 0u);
    if (t_strip_size < wanted) {
        free(t_strip);
        t_strip = (uint8_t *)malloc(wanted);
        t_strip_size = t_strip != 0 ? wanted : 0u;
        if (t_strip == 0)
            return;
    }
    uint8_t *strip = t_strip;
    for (uint32_t j = 0; j < k; j++)
        bc_decode(f.bc_kind, 0, job.source + (size_t)(by * k + j) * job.row_pitch, (uint32_t)source_width, 4,
                  strip + (size_t)j * 4u * source_width * 4u);
    if (k > 1u) { // box filter: 4 rows of columns * 4 texels after the decoded ones
        uint8_t *small = strip + decoded;
        const uint32_t half = (k * k) / 2u, bits = 2u * job.shrink;
#if defined(__aarch64__)
        if (k == 2u) { // (the usual 1024 -> 512: 4 texels at a time, the same rounding, (sum + 2) >> 2)
            const size_t out_texels = (size_t)columns * 4u;
            for (uint32_t y = 0; y < 4u; y++) {
                const uint8_t *r0 = strip + (size_t)(2u * y) * source_width * 4u, *r1 = r0 + source_width * 4u;
                uint8_t *o = small + (size_t)y * out_texels * 4u;
                for (size_t x = 0; x < out_texels; x += 4u, r0 += 32, r1 += 32, o += 16) {
                    const uint8x16_t a0 = vld1q_u8(r0), a1 = vld1q_u8(r0 + 16), b0 = vld1q_u8(r1), b1 = vld1q_u8(r1 + 16);
                    const uint16x8_t s01 = vaddl_u8(vget_low_u8(a0), vget_low_u8(b0)), s23 = vaddl_high_u8(a0, b0);
                    const uint16x8_t s45 = vaddl_u8(vget_low_u8(a1), vget_low_u8(b1)), s67 = vaddl_high_u8(a1, b1);
                    const uint16x8_t lo = vcombine_u16(vadd_u16(vget_low_u16(s01), vget_high_u16(s01)),
                                                       vadd_u16(vget_low_u16(s23), vget_high_u16(s23)));
                    const uint16x8_t hi = vcombine_u16(vadd_u16(vget_low_u16(s45), vget_high_u16(s45)),
                                                       vadd_u16(vget_low_u16(s67), vget_high_u16(s67)));
                    vst1q_u8(o, vcombine_u8(vrshrn_n_u16(lo, 2), vrshrn_n_u16(hi, 2)));
                }
            }
        } else
#endif
        for (uint32_t y = 0; y < 4u; y++)
            for (uint32_t x = 0; x < columns * 4u; x++)
                for (uint32_t c = 0; c < 4u; c++) {
                    uint32_t sum = half;
                    for (uint32_t dy = 0; dy < k; dy++) {
                        const uint8_t *row = strip + ((size_t)(y * k + dy) * source_width + (size_t)x * k) * 4u + c;
                        for (uint32_t dx = 0; dx < k; dx++)
                            sum += row[4u * dx];
                    }
                    small[((size_t)y * columns * 4u + x) * 4u + c] = (uint8_t)(sum >> bits);
                }
        strip = small;
    }
    for (uint32_t bx = 0; bx < columns; bx++) {
        uint8_t px[16][4];
        for (uint32_t y = 0; y < 4; y++)
            memcpy(px[4 * y], strip + ((size_t)y * columns * 4u + bx * 4u) * 4u, 16);
        uint8_t *o = job.out + ((size_t)by * columns + bx) * f.block_bytes;
        int values[16];
        switch (f.internal) {
        case GL_COMPRESSED_RGB8_ETC2:
        case GL_COMPRESSED_SRGB8_ETC2:
            etc::encode_etc1(px, o);
            break;
        case GL_COMPRESSED_R11_EAC:
        case GL_COMPRESSED_RG11_EAC:
            for (uint32_t c = 0; c < (f.internal == GL_COMPRESSED_RG11_EAC ? 2u : 1u); c++) {
                for (uint32_t i = 0; i < 16; i++)
                    values[i] = (px[i][c] * 2047 + 127) / 255;
                etc::encode_eac(values, true, o + 8u * c);
            }
            break;
        default: // RGBA8: the EAC alpha block, then the color block
            for (uint32_t i = 0; i < 16; i++)
                values[i] = px[i][3];
            etc::encode_eac(values, false, o);
            etc::encode_etc1(px, o + 8);
            break;
        }
    }
}

// One w x h slice of `source` (rows row_pitch apart; BC: rows of blocks) into tightly packed texels of f.bytes.
// (shrink, ETC only: the slice encoded at (w >> shrink) x (h >> shrink), both multiples of 4: image_shrink)
void convert_slice(const s_gl_format &f, uint32_t source_bytes, const uint8_t *source, uint32_t row_pitch, uint32_t w,
                   uint32_t h, uint8_t *out, uint32_t shrink = 0)
{
    if (f.conversion == k_convert_etc) {
        s_etc_rows job = { &f, source, row_pitch, ((w >> shrink) + 3u) / 4u, out, shrink };
        const uint32_t rows = ((h >> shrink) + 3u) / 4u;
        parallel_rows(rows, rows * job.columns, etc_row, &job);
        return;
    }
    const size_t out_row = (size_t)w * f.bytes;
    if (is_bc(f.conversion)) {
        const int kind = f.conversion == k_convert_bc1_565 ? 1 : f.conversion - k_convert_bc1 + 1;
        uint8_t *strip = (uint8_t *)malloc((size_t)(w + 3u) * 16u);
        if (strip == 0)
            return;
        for (uint32_t by = 0; by * 4u < h; by++) {
            const uint32_t rows = h - by * 4u < 4u ? h - by * 4u : 4u;
            const uint8_t *blocks = source + (size_t)by * row_pitch;
            if (f.conversion == k_convert_bc5_signed) {
                // RG8_SNORM texels straight from the blocks (gles_bcn.h decodes unsigned blocks only)
                for (uint32_t bx = 0; bx * 4u < w; bx++) {
                    uint8_t px[16 * 4];
                    bc_channel_signed(blocks + 16u * bx, px, 4, 0);
                    bc_channel_signed(blocks + 16u * bx + 8u, px, 4, 1);
                    for (uint32_t i = 0; i < 16; i++) {
                        const uint32_t x = bx * 4u + (i & 3u), y = i >> 2;
                        if (x < w && y < rows)
                            memcpy(strip + ((size_t)y * w + x) * 4u, px + 4u * i, 4);
                    }
                }
            } else {
                bc_decode(kind, 0, blocks, w, rows, strip);
            }
            for (uint32_t y = 0; y < rows; y++) {
                const uint8_t *t = strip + (size_t)y * w * 4u;
                uint8_t *o = out + (size_t)(by * 4u + y) * out_row;
                if (f.conversion == k_convert_bc1_565) {
                    for (uint32_t x = 0; x < w; x++) {
                        const uint8_t *c = t + (size_t)x * 4u;
                        const uint16_t v = (uint16_t)((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3);
                        memcpy(o + 2u * x, &v, 2);
                    }
                } else if (f.bytes == 4)
                    memcpy(o, t, out_row);
                else
                    for (uint32_t x = 0; x < w; x++)
                        memcpy(o + (size_t)x * f.bytes, t + (size_t)x * 4u, f.bytes);
            }
        }
        free(strip);
        return;
    }
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = source + (size_t)y * row_pitch;
        uint8_t *o = out + (size_t)y * out_row;
        switch (f.conversion) {
        case k_convert_swap_rb8:
            for (uint32_t x = 0; x < w; x++) {
                o[4 * x + 0] = s[4 * x + 2];
                o[4 * x + 1] = s[4 * x + 1];
                o[4 * x + 2] = s[4 * x + 0];
                o[4 * x + 3] = s[4 * x + 3];
            }
            break;
        case k_convert_a1r5g5b5:
            for (uint32_t x = 0; x < w; x++) {
                uint16_t v;
                memcpy(&v, s + 2 * x, 2);
                v = (uint16_t)(v << 1 | v >> 15);
                memcpy(o + 2 * x, &v, 2);
            }
            break;
        case k_convert_norm16:
        case k_convert_snorm16: {
            uint32_t i = 0;
#if defined(__aarch64__)
            // four at a time: the A53's half conversion (FCVTN), ~10x the scalar loop (a 512x512 RGBA16 HDR
            // texture took ~50 ms to convert on the handheld)
            const bool is_signed = f.conversion == k_convert_snorm16;
            const float32x4_t scale = vdupq_n_f32(is_signed ? 1.0f / 32767.0f : 1.0f / 65535.0f);
            for (; i + 4u <= w * f.components; i += 4u) {
                uint16x4_t v;
                memcpy(&v, s + 2 * i, 8);
                float32x4_t value = is_signed ? vcvtq_f32_s32(vmovl_s16(vreinterpret_s16_u16(v))) : vcvtq_f32_u32(vmovl_u16(v));
                value = vmaxq_f32(vmulq_f32(value, scale), vdupq_n_f32(-1.0f));
                const float16x4_t half = vcvt_f16_f32(value);
                memcpy(o + 2 * i, &half, 8);
            }
#endif
            for (; i < w * f.components; i++) {
                uint16_t v;
                memcpy(&v, s + 2 * i, 2);
                float value = f.conversion == k_convert_norm16 ? (float)v / 65535.0f : (float)(int16_t)v / 32767.0f;
                if (value < -1.0f)
                    value = -1.0f;
                const uint16_t half = half_from_float(value);
                memcpy(o + 2 * i, &half, 2);
            }
            break;
        }
        case k_convert_zero:
            memset(o, 0, out_row);
            break;
        default:
            memcpy(o, s, (size_t)w * source_bytes);
            break;
        }
    }
}

GLenum gl_compare(uint32_t op) { return GL_NEVER + (op & 7u); } // GL_NEVER..GL_ALWAYS are the Xenos order

GLenum gl_stencil_op(uint32_t op)
{
    static const GLenum k[8] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    return k[op & 7u];
}

GLenum gl_blend_factor(uint32_t factor)
{
    static const GLenum k[] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_DST_COLOR,
                                GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA,
                                GL_ONE_MINUS_DST_ALPHA, GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR,
                                GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA, GL_SRC_ALPHA_SATURATE };
    return factor < sizeof(k) / sizeof(k[0]) ? k[factor] : GL_ONE;
}

GLenum gl_blend_op(uint32_t op)
{
    static const GLenum k[] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };
    return op < sizeof(k) / sizeof(k[0]) ? k[op] : GL_FUNC_ADD;
}

GLenum gl_topology(uint32_t topology)
{
    switch (topology) {
    case k_gpu_topology_point_list: return GL_POINTS;
    case k_gpu_topology_line_list: return GL_LINES;
    case k_gpu_topology_line_strip: return GL_LINE_STRIP;
    case k_gpu_topology_triangle_strip: return GL_TRIANGLE_STRIP;
    case k_gpu_topology_triangle_fan: return GL_TRIANGLE_FAN;
    case k_gpu_topology_patch_list: return GL_PATCHES;
    default: return GL_TRIANGLES;
    }
}

GLint gl_address(uint32_t mode)
{
    switch (mode) {
    case k_gpu_address_mirrored_repeat: return GL_MIRRORED_REPEAT;
    case k_gpu_address_clamp_to_edge: return GL_CLAMP_TO_EDGE;
    case k_gpu_address_clamp_to_border: return GL_CLAMP_TO_BORDER;
    case k_gpu_address_mirror_clamp_to_edge: return GL_MIRRORED_REPEAT; // not in GLES (caps say so)
    default: return GL_REPEAT;
    }
}

int32_t round_to_int(float value) { return value < 0.0f ? -(int32_t)(-value + 0.5f) : (int32_t)(value + 0.5f); }
int32_t floor_to_int(float value) { const int32_t i = (int32_t)value; return (float)i > value ? i - 1 : i; }

// ---- small containers ----

template <typename T> struct s_array {
    T *items;
    uint32_t count, capacity;
    T *push()
    {
        if (count == capacity) {
            const uint32_t grown = capacity != 0 ? capacity * 2u : 16u;
            T *more = (T *)realloc(items, grown * sizeof(T));
            if (more == 0)
                return 0;
            items = more;
            capacity = grown;
        }
        memset(&items[count], 0, sizeof(T));
        return &items[count++];
    }
    void release()
    {
        free(items);
        items = 0;
        count = capacity = 0;
    }
};

// ---- objects ----

struct s_gles;

// Objects carry a serial unique for the backend's life: the recording context's shadow of its bindings is keyed by it,
// as GL names are reused once deleted (by any context) while a binding may still hold the old object.
struct s_buffer {
    GLuint name;
    uint32_t size, usage, memory;
    uint64_t serial;
    uint8_t *mapped;      // upload / readback memory: the persistent mapping
    bool flush_explicit;  // HALO3_GLES_EXPERIMENT=noncoherent: an upload buffer mapped without COHERENT
};

// HALO3_GLES_RENAME=1: a copy that replaces all of a one-level 2D image (a resolve) goes to another GL texture of the
// image, one no frame in flight reads: the Mali driver waits on the CPU before it renders into a texture the GPU still
// samples (glInvalidateFramebuffer took 4.4 ms per resolve copy). Up to k_image_renames textures per image; a small
// image (the bloom chain's: copied into up to four times a frame, ~3 frames in flight) up to k_small_image_renames.
const uint32_t k_image_renames = 6, k_small_image_renames = 16, k_small_image_bytes = 256 * 1024;
struct s_rename {
    GLuint name;
    uint64_t serial;     // its framebuffers and texture bindings are keyed by it
    uint32_t frame;      // the last frame (frame_serial) that may read it
};

struct s_image;
struct s_view {
    s_image *image;
    GLenum target;        // the texture's target (what it is sampled as)
    GLint swizzle[4];     // GL_RED .. GL_ALPHA, GL_ZERO, GL_ONE per component
};

struct s_image {
    GLuint name;
    GLenum target;
    s_gpu_image_desc desc;
    s_gl_format format;
    uint32_t source_bytes;   // bytes per texel (per block for BC) of the data the frontend gives
    uint32_t block_size;     // texels per block side: 4 for BC, else 1
    uint32_t allocated;      // its GL storage exists (textures: from their first upload)
    uint32_t needs_clear;    // a render target whose new storage is not cleared yet (clear_new_target)
    uint32_t level_offset;   // the description's level that is GL level 0 (levels above it are not stored)
    uint32_t shrink;         // a single-level ETC texture stored at width >> shrink (HALO3_GLES_SINGLE_LEVEL_MAX)
    uint64_t content_hash;   // a keepable texture's data (HALO3_GLES_KEEP_CONVERTED), 0: none
    struct s_async_convert *pending; // its texels still being encoded (HALO3_GLES_ASYNC_CONVERT; g->lock)
    bool chain_target;       // a bloom / exposure chain pass rendered into it (op_cmd_begin_rendering)
    uint64_t serial;         // (framebuffer cache keys too)
    GLint bound_swizzle[4];  // the texture object's swizzle now (the recording thread sets it)
    s_view own, sampled, array, swizzled;
    uint32_t has_swizzled;
    // memory accounting (HALO3_FRAME_STATS): the GL storage, its level 0, the BC data it was decoded from
    uint64_t bytes, level0_bytes, bc_bytes;
    uint32_t uploaded_levels;  // bit per level the frontend uploaded
    s_rename *renames;         // HALO3_GLES_RENAME: its textures (name / serial are the current one), or NULL
    uint32_t rename_count, rename_current;
    uint32_t written_frame;    // the last frame (frame_serial) a pass rendered into it (HALO3_GLES_RENAME_TARGETS)
    uint32_t read_frame;       // the last frame something read it: sampled, copied or read back (mark_read)
    uint32_t region[2];        // HALO3_GLES_SCENE_SCALE: its picture covers this corner only (0: all of it)
    s_image *prev, *next;      // the backend's live images (lock held)
};

// A destroyed converted texture's GL texture, kept for an image that uploads the same data (HALO3_GLES_KEEP_CONVERTED)
struct s_kept_texture {
    uint64_t hash;           // the data it was converted from (content_hash)
    s_gpu_image_desc desc;
    GLenum internal;
    uint32_t shrink, level_offset;
    GLuint name;
    GLint swizzle[4];        // the texture object's swizzle (s_image::bound_swizzle)
    uint64_t bytes, level0_bytes, bc_bytes;
};

// A sampler and its variants for textures stored from a lower level (s_image::level_offset): LOD clamps shifted.
const uint32_t k_sampler_shifts = 8;
struct s_sampler {
    GLuint name;
    s_gpu_sampler_desc desc;
    GLuint shifted[k_sampler_shifts];
};

struct s_buffer_binding {
    s_buffer *buffer;
    uint32_t offset, range;
};

struct s_group {
    uintptr_t layout;        // k_layout_constants / k_layout_textures
    uint32_t lifetime;
    uint32_t serial;         // retired: freed once this frame is done
    s_group *next;
    s_buffer_binding buffers[k_group_buffers];
    s_view *views[k_group_images];
    const s_sampler *samplers[k_group_samplers];
};

// A program's texture unit: the bind group 1 image and sampler it takes (shader_pack.h version 5 contract).
struct s_unit_binding {
    uint16_t image_binding;   // XE_BINDING_TEX_<kind> + fetch
    uint16_t sampler_binding; // XE_BINDING_SAMPLER + XE_SAMPLER_VARIANT_STRIDE * variant + fetch
    GLenum target;
    uint8_t unit;             // the GL texture unit
    uint8_t albedo;           // a merged program's albedo unit: bound from the captured albedo draw's group
};
// A vertex element read through a buffer: a texture buffer at a unit (vertex stages) or a storage buffer (compute).
struct s_buffer_binding_element {
    uint8_t unit;             // texture unit (GL_TEXTURE_BUFFER) or storage buffer binding
    uint8_t element;          // xe_vertex_fetch.element[k]
    uint8_t storage;          // 1: a storage buffer
};
struct s_attribute_binding {
    uint8_t location;         // XE_ATTR_k's location
    uint8_t element;          // xe_vertex_fetch.element[k]
};

// A pack module (version 5: GLSL ES text, its record and units).
struct s_shader {
    uint32_t module_index;
    s_shader_pack *pack;      // its text is decompressed while it compiles only (NULL: a module this backend cannot
                              // compile, as a SPIR-V pack's)
    s_shader_pack_file_glsl_module record;
    const s_shader_pack_file_glsl_unit *units; // record.unit_count, in the pack (open while modules exist)
    uint32_t handheld_inputs;      // handheld_inputs' mask, once handheld_inputs_known (g->pack_lock)
    uint32_t handheld_sh_mask;     // ... and its sh_ambient interpolant mask (only .x is read by handheld_main)
    bool handheld_inputs_known;
    bool handheld_ok;              // ... and whether handheld_main applies (HALO3_GLES_SINGLE_PASS merges only these)
    bool handheld_probe;           // ... and whether it lights from the probe in constants (sh_constants: XE_HANDHELD_PROBE)
    bool handheld_keep;            // ... and whether it keeps its own lighting (HALO3_GLES_HANDHELD_KEEP_ENV, KEEP_FLAT)
    s_gles_albedo_live handheld_rows; // ... and the constant rows and textures handheld_main's text reads (handheld_ok)
    uint32_t albedo_live_inputs;  // live xe_l<n> feeding oC0/oDepth/discard (no_normal), once albedo_live_known
    bool albedo_live_known;
    bool albedo_live_alpha;       // including oC1.w for mesh_normal
};

// HALO3_GLES_VERTEX_SPEC=1: a program's vertex shader specialized to the draw's vertex declaration. The translated
// vertex shaders decode every element at run time from the XeVertexFetch block (bounds, endian swap, a decoder for
// every format, the declaration's swizzle): with the element's description as constants (XE_VE_ELEMENT and friends,
// patch_gles_shaders.py) the compiler folds that away, about half the vertex shader cycles on the Mali (malioc).
// Per element k of `mask`: its xe_vertex_fetch element, unpack and denominator entries, and its stream's stride and
// endian word. The generic program of such a vertex shader is linked only if a draw needs it (deferred).
const uint32_t k_spec_words = 13;
struct s_vspec {
    uint64_t hash;
    uint32_t mask;
    uint32_t words[32][k_spec_words];
};

const uint32_t k_vs_unit_base = 16;  // vertex-stage texture units follow the fragment stage's 16
const uint32_t k_buffer_elements = 16;

// What program_defines decided for compile() (the defines say the same: they are the program's cache key)
struct s_compile_options {
    bool mediump;              // XE_EXPERIMENT_MEDIUMP: the fragment shader's main at mediump
    bool nan_guard;            // XE_NAN_GUARD: the fragment shader's colour outputs with NaN as 0
    bool varyings;             // XE_MEDIUMP_VARYINGS: the interpolants at mediump, both stages
    bool handheld;             // XE_HANDHELD_LIGHTING: the fragment shader with handheld_main's main
    bool handheld_alpha;       // XE_HANDHELD_ALPHA: ... and the module's main (renamed) first, for its alpha test
    uint32_t handheld_lightmap; // ... its lightmap fetch (0: the probe or ambient light)
    bool no_normal;            // XE_NO_NORMAL_OUTPUT: the fragment shader's colour output 1 a global (k_variant_no_normal)
    bool mesh_normal;          // XE_MESH_NORMAL: pack the interpolated world normal in the albedo pass
    bool normalize_once;       // XE_NORMALIZE_ONCE: normalize after the tangent-frame transform
    bool post_guard;           // XE_POST_GUARD: the colour outputs with NaN as 0 and infinities clamped to +-65000
    bool static_foliage;       // XE_STATIC_FOLIAGE: the foliage vertex shader's wind amplitude (c251.x) zero
    bool leaf_lighting;        // XE_LEAF_LIGHTING: alpha first, then light from the vertex and fog
    bool shared_encode;        // XE_SHARED_ENCODE: one RGB root in translated two-target materials
    bool shared_fog;           // XE_SHARED_FOG: share extinction between height-fog branches
    bool handheld_opt;       // XE_HANDHELD_OPT: guarded degamma in handheld_main + SH .x-only outputs in VS
    bool handheld_fog;         // XE_HANDHELD_FOG: eye-distance fog in handheld_main (drops xe_l16/17 from VS)
    bool handheld_bump;        // XE_HANDHELD_BUMP: G-buffer normal (tf11) L1 SH + directional bump relief in handheld_main
    bool handheld_lm_sh;       // XE_HANDHELD_LM_SH: the lightmap's SH bands and dominant light in handheld_main (bump)
    bool handheld_prt;         // XE_HANDHELD_PRT: the probe light x the module's per-vertex PRT visibility (prt_modules)
    uint32_t sh_x_mask;        // ... VS interpolant mask whose .yzw outputs are zeroed (handheld_opt + sh_ambient)
    bool no_vfetch_bounds;     // XE_NO_VFETCH_BOUNDS: skip per-word bounds checks on bound xe_attr_* fetches
    uint32_t vspec_bound_mask; // ... elements in vspec with a bound stream (stride != 0)
    uint32_t native_attrs;     // XE_NATIVE_ATTRS: GL expands these packed attributes to floats
    bool handheld_water;       // XE_HANDHELD_WATER: simplified water VS (v785) + FS (water_templates)
    bool handheld_particle;    // XE_HANDHELD_PARTICLE: simplified CPU-driven billboard particle VS (v182)
    bool early_alpha;          // XE_EARLY_ALPHA: foliage albedo (f810) tests alpha and discards before base/detail
    bool no_trans_lights;      // XE_NO_TRANS_LIGHTS: zero xe_i[N] dynamic light loop counts in blended materials
    bool no_shader_degamma;    // XE_NO_SHADER_DEGAMMA: textures linearized on upload/HW sRGB; PWL degamma -> identity
    uint32_t pwl_encode;       // XE_PWL_ENCODE: the colour outputs (bit i: xe_color_i) written as PWL gamma codes
    const s_shader *albedo;    // XE_HANDHELD_ALBEDO: the merged program's albedo fragment shader (HALO3_GLES_SINGLE_PASS)
    bool scene_uv;             // XE_SCENE_UV: a full-screen pass that may read the scaled scene (k_scene_fetches)
    bool scene_edge;           // XE_SCENE_EDGE: the water, which reads the scaled scene beside its own pixel
};
// The texture fetches of a full-screen pass that can be the scene (HALO3_GLES_SCENE_SCALE)
const uint32_t k_scene_fetches = 4, k_scene_uniforms = k_scene_fetches + 1; // (the last: XE_SCENE_EDGE)

// HALO3_GLES_ASYNC_COMPILE (on by default): a program the binary cache lacks is compiled on a thread of its own
// ("h3-compile", its own context) instead of by the thread that asked for it, the recording thread at a draw or a
// pipeline's creation: the Mali compiler takes 0.2-2 s for one, a frozen frame each time a new effect, weapon or
// enemy is first seen. Until it is ready its draws use the generic program (a vertex specialization's) or are skipped.
struct s_program;
struct s_text;
struct s_compile_job {
    s_program *program;
    s_text *defines;          // program_defines' (made once: it adds the program's bindings)
    char cache_path[600], fail_path[600];
    s_compile_job *next;
};
struct s_compile_queue {
    pthread_mutex_t lock;
    pthread_cond_t wake, stopped; // (stopped: the thread has exited, stop_compiles)
    s_compile_job *first, *last;
    bool started, stop;
};

struct s_program {
    GLuint name;              // 0: did not link (draws with it are skipped); set by the compile thread (release:
                              // a drawing thread reads it with linked_name) when it compiled there
    s_shader *vertex, *geometry, *fragment, *compute;
    uint32_t unit_count;
    s_unit_binding units[k_units];
    uint32_t buffer_count;
    s_buffer_binding_element buffers[k_buffer_elements];
    uint32_t attribute_count;
    s_attribute_binding attributes[k_attributes];
    uint32_t ubo_mask;        // active UBO binding slots (glGetActiveUniformBlockiv), ~0u if unknown
    uint32_t memexport;       // binds the export buffers at storage bindings 0-3
    uint32_t ready;           // linked (or failed): set once by the thread that links it
    uint32_t variant;         // k_variant_*
    s_vspec *spec;            // its vertex elements as constants (HALO3_GLES_VERTEX_SPEC), or NULL
    s_program *spec_program;  // the specialization of this program for the last draw's vertex declaration
    const uint8_t *spec_fetch; // ... read from this XeVertexFetch block
    uint32_t spec_frame;      // ... in this frame (frame_serial)
    uint32_t spec_vf_gen;     // ... or this frontend vf_gen (when XeVertexFetch ring upload is skipped)
    uint32_t deferred;        // 1: not linked yet (linked at its first draw without a specialization)
    uint32_t compiling;       // 1: queued for the compile thread (cleared when it is done, linked or not)
    s_compile_options options; // program_defines' choices for compile()
    uint32_t connected;       // the interpolants (bit n: xe_l<n>) linked between the stages (program_defines)
    s_shader *albedo;         // a merged program's albedo fragment shader (k_variant_merged)
    s_program *merged[4];     // a handheld program's merged programs (merged_program's cache)
    GLint scene_at[k_scene_uniforms]; // options.scene_uv: the uniforms xe_scene<fetch>, scene_edge: xe_scene_edge (-1: none)
    mutable float scene_set[k_scene_uniforms][4]; // ... and their values now (a linked program's are 0)
    s_program *next;
};
// Program variants (stored in the program list): the emitted text as is; opaque, without the alpha test's discard
// (XE_ALPHA_TEST 0) for the pipelines without an alpha test (a shader that may discard keeps the Mali from killing
// hidden pixels early and from writing depth early: in the jungle's overdraw ~30% of the main passes); the handheld
// lighting's (handheld_eligible, on its own). k_variant_no_normal is a bit beside emitted / opaque: the albedo pass's
// material shader without its normal output (HALO3_GLES_HANDHELD_ALBEDO).
const uint32_t k_variant_emitted = 0, k_variant_opaque = 1, k_variant_handheld = 2, k_variant_no_normal = 4;
const uint32_t k_variant_mesh_normal = 16; // albedo with its normal target but without per-pixel perturbation
// HALO3_GLES_SINGLE_PASS: a handheld lighting program with the paired albedo draw's fragment shader merged in:
// k_variant_merged | albedo module << 3 | opaque (the albedo pipeline's: no alpha test)
const uint32_t k_variant_merged = 1u << 30;
// HALO3_GLES_HANDHELD_ALPHA: the handheld lighting of an alpha-tested pipeline keeps the alpha test (the module's own
// main runs first for its discard; the rest of it is dead code): without it the lighting draw (depth >=, no write)
// repaints the cut-out parts of its triangles, lit with the albedo of whatever is behind them
const uint32_t k_variant_handheld_alpha = k_variant_handheld | 8u;
// HALO3_PWL_SHARE (the frontend's mask in state.fragcoord_offset[1]): colour outputs written as PWL codes, bits 24-27
// (output i: bit 24 + i): their attachment is a gamma target's view that holds the codes (the 8_8_8_8 view's image)
const uint32_t k_variant_pwl_shift = 24;
bool is_merged(uint32_t variant) { return (variant & k_variant_merged) != 0; }
// A handheld lighting program of a lighting draw (not merged).
bool lighting_handheld(uint32_t variant) { return variant == k_variant_handheld || variant == k_variant_handheld_alpha; }
bool handheld_variant(uint32_t variant) { return lighting_handheld(variant) || is_merged(variant); }
uint32_t merged_variant(uint32_t albedo_module, bool opaque)
{
    return k_variant_merged | albedo_module << 3 | (opaque ? k_variant_opaque : 0u);
}
uint32_t merged_albedo_module(uint32_t variant) { return (variant & ~k_variant_merged) >> 3; }

// A program of the program list: its modules (vertex, geometry, fragment, compute; k_no_module: none), variant and
// vertex specialization (mask 0: none).
struct s_listed {
    uint32_t modules[4];
    uint32_t variant;
    s_vspec spec;
};

// What a pipeline's program variant changes in the state it draws with (apply_overrides): the frontend binds most
// pipelines with the draw's own state, so these apply at every bind, not only to the creation-time copy.
const uint32_t k_override_no_color1 = 1;    // k_variant_no_normal: colour 1 masked (the shader leaves output 1)
const uint32_t k_override_depth_write = 2;  // NOALBEDO + handheld: the draw tests and writes depth (equal -> <=)
// HALO3_GLES_HANDHELD_EQUAL + handheld (an experiment, rejected): the lighting draw tests depth equal instead of the
// game's >= (reversed depth), only the pixels its own albedo draw wrote; the albedo and lighting vertex shaders differ
// and their depths are not bit-identical (striped trunks). HANDHELD_ALPHA fixes what it was for: an alpha-tested
// mesh's handheld lighting repainting its cut-outs.
const uint32_t k_override_depth_equal = 4;

struct s_pipeline {
    uint32_t bind_point;
    s_program *program;
    s_gpu_graphics_state state;
    GLenum mode;
    uint32_t overrides;       // k_override_*
};

// HALO3_GLES_SINGLE_PASS: the albedo pass's material draws of meshes the lighting pass drew with the handheld lighting
// in the last frame are captured instead of drawn (their program, bind groups and dynamic offsets: valid through the
// frame); the lighting pass's handheld draw of the same mesh (the same index range: every one matched on the PC trace)
// draws once with a merged program (the albedo shader's code feeding the handheld lighting) and writes depth itself.
struct s_capture {
    uint64_t key;                  // draw_key
    const s_program *program;      // the albedo draw's pipeline program
    const struct s_group *constants, *textures;
    uint32_t offsets[GPU_MAX_DYNAMIC_OFFSETS], offset_count;
    uint32_t depth_compare;        // the albedo draw's (the merged draw tests and writes depth as it did)
    uint16_t next;                 // the key's next capture (index + 1; 0: none)
    bool used;
};
// A mesh (draw_key) in a frame: open addressing, key 0 = empty.
struct s_key_slot {
    uint64_t key;
    const s_program *program; // the albedo program (in `pairable`: the one to capture)
    uint16_t drawn;           // its albedo-pass draws (any)
    uint16_t albedo_draws;    // its eligible albedo draws
    uint16_t gbuffer_reads;   // the draws after the albedo pass that sample a copy of the albedo (samples_albedo)
    uint16_t linked;          // ... handheld ones whose merged program is linked
    bool mixed;               // albedo draws of it with different programs (meshes sharing an index range: the two
                              // passes sort them differently, matching by order would swap their materials)
    uint16_t first_capture;   // its first unused capture this frame (index + 1; 0: none) ...
    uint16_t last_capture;    // ... and its last (the lighting draws take them in the albedo pass's order)
};
const uint32_t k_captures = 1024, k_key_slots = 2048; // (a few hundred meshes a frame: 64 KB tables)
struct s_single_pass {
    s_capture captures[k_captures];
    uint32_t capture_count;
    s_key_slot frame[k_key_slots];    // this frame's meshes
    s_key_slot pairable[k_key_slots]; // the last frame's meshes that merge (single_pass_turn_over)
    bool lit;                         // a lighting draw looked for its capture since the tables last turned over
    bool foreign_reader;              // this frame, a draw not of an albedo-pass mesh read the albedo G-buffer (a light
                                      // volume, a non-indexed draw): the next frame merges nothing
    uint64_t albedo_target;           // the albedo pass's colour 0 (serial)
    uint64_t albedo_images[4];        // the copies of it that still hold the albedo (not rendered to since)
    uint32_t albedo_image_count;
    bool discarding;                  // HALO3_GLES_SINGLE_PASS=2: alpha-tested albedo shaders merge too
    uint32_t only;                    // HALO3_GLES_SINGLE_PASS_ONLY: merge only this albedo module (diagnostics)
    uint32_t merged_draws, captured_draws, lost_draws, vetoed_frames;
};

// The key's slot, or the empty one it would take (NULL: the table is full).
s_key_slot *key_slot(s_key_slot *table, uint64_t key)
{
    for (uint32_t i = (uint32_t)(key ^ key >> 29) & (k_key_slots - 1), n = 0; n < k_key_slots;
         i = (i + 1) & (k_key_slots - 1), n++)
        if (table[i].key == key || table[i].key == 0)
            return &table[i];
    return 0;
}

// The key's entry, made if new (NULL: the table is full).
s_key_slot *key_entry(s_key_slot *table, uint64_t key)
{
    s_key_slot *slot = key_slot(table, key);
    if (slot != 0)
        slot->key = key;
    return slot;
}

const s_program *key_program(s_key_slot *table, uint64_t key)
{
    const s_key_slot *slot = key_slot(table, key);
    return slot != 0 && slot->key == key ? slot->program : 0;
}

// At an albedo pass after a lighting pass (a new frame's): the meshes the next frame captures. A mesh merges when
// each of its albedo draws had exactly one later reader of the albedo G-buffer, a handheld draw whose merged program
// is linked: a second reader (another lighting layer on a vehicle; a dynamic light) would find the G-buffer without it.
void single_pass_turn_over(s_single_pass &sp)
{
    if (!sp.lit)
        return;
    sp.lit = false;
    for (uint32_t i = 0; i < sp.capture_count; i++)
        sp.lost_draws += sp.captures[i].used ? 0u : 1u; // (captured, never merged: not drawn)
    memset(sp.pairable, 0, sizeof(sp.pairable));
    sp.vetoed_frames += sp.foreign_reader ? 1u : 0u;
    for (const s_key_slot &mesh : sp.frame)
        if (!sp.foreign_reader && mesh.albedo_draws != 0 && mesh.albedo_draws == mesh.gbuffer_reads &&
            mesh.gbuffer_reads == mesh.linked && !mesh.mixed)
            if (s_key_slot *pair = key_entry(sp.pairable, mesh.key))
                pair->program = mesh.program;
    memset(sp.frame, 0, sizeof(sp.frame));
    sp.capture_count = 0;
    sp.foreign_reader = false;
}

void apply_overrides(uint32_t overrides, s_gpu_graphics_state &state)
{
    if (overrides & k_override_no_color1)
        state.blend[1].write_mask = 0;
    if (overrides & k_override_depth_write) {
        state.depth_test = 1;
        state.depth_write = 1;
        if (state.depth_compare == k_gpu_compare_equal)
            state.depth_compare = k_gpu_compare_less_equal;
    }
    if ((overrides & k_override_depth_equal) && state.depth_test && !state.depth_write)
        state.depth_compare = k_gpu_compare_equal;
}

struct s_render_target {
    s_image *color;
    s_buffer *readback;
    uint32_t width, height, color_format, depth_format, pitch;
};

struct s_retired {
    uint32_t serial;
    s_buffer *buffer;
    s_image *image;
    s_group *group;
};

struct s_fbo {
    GLuint name;
    uint64_t key[GPU_MAX_COLOR_ATTACHMENTS + 1];
    uint32_t last_use;
    bool complete;            // (checked when made: its attachments' storage is immutable)
};

struct s_frame {
    GLsync fence;
    uint32_t serial;
    s_group *groups;          // frame lifetime
    GLuint queries[k_occlusion_records];
    uint64_t query_results[k_occlusion_records]; // serial << 8 | 0 not known, 1 asked, 2 no samples, 3 some
    uint32_t query_count;
};

// The GL state the recording context has now, to skip what repeats.
struct s_shadow {
    bool valid;               // false: everything below is unknown (a new context, a clear or a copy changed it)
    s_gpu_graphics_state state;
    GLuint program;
    GLuint draw_fbo;
    int32_t viewport[4];
    float depth_range[2];
    int32_t scissor[4];
    bool scissor_on;
    uint64_t ubo[2 * k_group_buffers];      // buffer serials (from k_group_buffers: a merged draw's albedo blocks)
    uint32_t ubo_offset[2 * k_group_buffers], ubo_size[2 * k_group_buffers];
    uint64_t texture[k_units];              // image serials (dummies: k_dummy_serial + target)
    GLenum texture_target[k_units];
    GLuint sampler[k_units];
    uint32_t sampler_epoch;
    uint32_t active_unit;
    uint64_t element_buffer;                // vertex array state: kept across invalidation
    uint32_t attributes_enabled;            // bit per location
    uint32_t attribute_format[k_attributes]; // raw word count or native GL type and component count
    uint32_t attribute_rel_offset[k_attributes];
    uint8_t attribute_binding[k_attributes]; // binding index + 1 (0: unset)
    uint64_t binding_buffer[k_attributes];
    uint32_t binding_offset[k_attributes], binding_stride[k_attributes];
    uint64_t storage[16];                   // storage buffer bindings: buffer serials
    const s_program *last_attr_program;
    uint32_t last_attr_vf_gen;
    int32_t last_attr_voff;
    uint32_t last_attr_stream_mask;
    uint64_t last_attr_streams[k_attributes];
    const s_program *last_tex_program;
    const s_group *last_tex_group;
};
const uint64_t k_dummy_serial = 1ull << 62;
const uint64_t k_buffer_texture_serial = 1ull << 61; // a unit holding its texture buffer (g->buffer_textures)

// ---- the backend ----

const uint32_t k_profile_entries = 128;
struct s_profile_entry {
    char label[72];
    double ms;
    uint32_t count;
    uint64_t vertices;             // draws: their vertex (index) counts
    uint64_t range;                // indexed draws: their index ranges (max - min + 1: the vertices shaded)
    double cpu_ms;                 // draws: in the draw calls themselves (the driver's CPU work)
};
struct s_cpu_split {
    double binds, draws, waits;    // ms in prepare_draw's binds, in the glDraw* calls, waiting on frame fences
    double start;                  // the window's start
    uint32_t draw_count, frames;
    clockid_t thread_clock;        // the recording thread's CPU clock
    double thread_start;
    // indexed draw calls by index buffer memory (0: GPU, 1: upload) and index count (< 64, < 512, < 4096, more)
    double indexed_ms[2][4];
    uint32_t indexed_count[2][4];
    // indexed draws by the GL binds since the previous draw (0 none, 1 uniform blocks only, 2 textures or samplers,
    // 3 the program), and the block rebinds by binding
    double dirty_ms[4];
    double bind_phase_ms[6]; // program, state, blocks, buffers, textures, attributes
    uint32_t dirty_count[4], block_rebinds[8];
};
// HALO3_GLES_SKIP_CYCLE="m,m;m;;m,m": sets of module numbers (vertex or fragment); each profile window (10 frames)
// skips the draws of the next set's modules (an empty set: none), so the report shows what each set costs in the
// pass as it is tiled (a draw's own glFinish timing at level 2 is not). One set (no ';'): skipped all run without the
// profiler, so the frame stats give its real cost.
const uint32_t k_skip_sets = 16, k_skip_modules = 32;
struct s_skip_cycle {
    uint32_t modules[k_skip_sets][k_skip_modules];
    uint32_t counts[k_skip_sets];
    uint32_t set_count, current;
    uint64_t skipped;              // draws skipped in this window
};
struct s_profile {
    uint32_t level;                // HALO3_GLES_PROFILE, 0: off (4: s_cpu_split only, no glFinish)
    s_cpu_split cpu;
    double last;                   // when the current entry's work began
    int current;                   // its entry, -1: none
    s_profile_entry entries[k_profile_entries];
    uint32_t entry_count, frames;
    s_skip_cycle skip;
};

// HALO3_GLES_EXPERIMENT: "discard" and "tiny" (apply_viewport_scissor), "noncoherent" (op_buffer_create), "flatfs"
// and "flatlight" (link_program), "mediump" (HALO3_GLES_MEDIUMP now), "occlusion" (occlusion queries around draws),
// "noalbedo" (HALO3_GLES_NOALBEDO now) and "skipdraws" (prepare_draw)
enum { k_experiment_none, k_experiment_discard, k_experiment_tiny, k_experiment_noncoherent, k_experiment_flatfs,
       k_experiment_mediump, k_experiment_occlusion, k_experiment_noalbedo, k_experiment_flatlight,
       k_experiment_skipdraws };
// HALO3_GLES_EXPERIMENT=occlusion: every draw that tests depth without writing it in a pass 400+ wide (the static
// lighting pass, after the albedo pass laid the depth down) under a GL_ANY_SAMPLES_PASSED query; every 30 frames the
// share of those draws and their indices that drew no pixel: what culling hidden objects could save at most
const uint32_t k_occlusion_queries = 4096;
struct s_occlusion_stats {
    GLuint queries[k_occlusion_queries];
    uint32_t counts[k_occlusion_queries];
    uint32_t used, frames;
    uint64_t draws, hidden_draws, indices, hidden_indices;
};
// HALO3_GLES_ZERO_RULE: exact (the Xenos 0 * anything = 0 on every multiply), min (its cheaper test, exact for
// infinities: 15-25% fewer Mali cycles in the hot shaders) or off (IEEE multiplies: NaN blocks in the picture)
enum { k_zero_rule_exact, k_zero_rule_min, k_zero_rule_off, k_zero_rule_materials };
// Module lists (HALO3_GLES_ZERO_OFF_LIST: tools/zero_rule_materials.py; HALO3_GLES_HIGHP_LIST: tools/highp_modules.py;
// HALO3_GLES_STATIC_FOLIAGE: tools/highp_modules.py ... foliage vs; one module number per line), as bits
const uint32_t k_module_bits = 8192;

bool module_bit(const uint8_t *bits, const s_shader *shader)
{
    return shader != 0 && shader->module_index < k_module_bits &&
           (bits[shader->module_index >> 3] >> (shader->module_index & 7) & 1u) != 0;
}

// Sets the bits of the modules listed in the file switch `name` names (one module number per line); false: unset or
// unreadable (logged).
bool load_module_list(const char *name, uint8_t *bits)
{
    const char *path = getenv(name);
    if (path == 0)
        return false;
    FILE *f = fopen(path, "r");
    if (f == 0) {
        log_text("%s: %s cannot be read\n", name, path);
        return false;
    }
    unsigned module = 0;
    while (fscanf(f, "%u", &module) == 1)
        if (module < k_module_bits)
            bits[module >> 3] |= (uint8_t)(1u << (module & 7));
    fclose(f);
    return true;
}

// A HALO3_GLES_* switch: `fallback` when unset, else on unless it is "0".
bool env_flag(const char *name, bool fallback)
{
    const char *value = getenv(name);
    return value != 0 ? strcmp(value, "0") != 0 : fallback;
}

// A numeric switch: its value, or `fallback` when it is not set.
uint32_t env_uint(const char *name, uint32_t fallback)
{
    const char *value = getenv(name);
    return value != 0 ? (uint32_t)strtoul(value, 0, 10) : fallback;
}

float env_float(const char *name, float fallback)
{
    const char *value = getenv(name);
    return value != 0 ? (float)atof(value) : fallback;
}

// The binds a draw uses (s_gles' "binds for the next draw" and its viewport): a held draw's copy (HALO3_GLES_SORT).
struct s_draw_binds {             // (s_gles's fields of the same names, and the frontend's globals: copy_binds)
    const void *block_ring[2], *block_cpu[2];
    uint32_t vf_gen;
    int32_t viewport[4];
    float depth_range[2];
    int32_t scissor[4];
    const s_pipeline *pipeline;
    s_gpu_graphics_state state;
    s_group *groups[2];
    uint32_t dynamic_offsets[GPU_MAX_DYNAMIC_OFFSETS];
    uint32_t dynamic_offset_count;
    s_buffer *streams[GPU_XENOS_STREAM_VIEWS];
    s_buffer *exports[GPU_XENOS_EXPORT_VIEWS];
    s_buffer *index_buffer;
    uint32_t index_offset;
    GLenum index_type;
    uint32_t index_size;
};

// HALO3_GLES_SORT (bits: 1 the albedo pass, 2 the other passes): a pass's indexed draws whose order cannot show (a
// depth test, no blending, a stencil test reading no bit a held draw writes and writing a fixed value where the depth
// test passes (Halo 3's geometry tests the low 5 bits and marks the high 3); a mesh drawn again by another program,
// an overlay at equal depth, stays after its earlier draws; outside the albedo pass none of an alpha-tested mesh either: its
// handheld lighting repaints the cut-outs over what is behind) are held and drawn grouped by program, each program
// at its first draw's place, the draws of one program in their order (draw_held: at the first draw or operation that
// is not held, or the pass's end). The Mali driver re-emits a program's whole resource table at a switch (~11 us
// more than a draw keeping its program: handoff "Mali per-draw CPU cost").
const uint32_t k_held_draws = 1024, k_held_programs = 128, k_held_vf = 256, k_held_meshes = 2048;
struct s_held_draw {
    s_draw_binds binds;
    uint32_t index_count, instance_count, first_index;
    int32_t vertex_offset;
    uint32_t rank;                 // its program's first place among the held draws
    uint64_t key;                  // draw_key
    int32_t vf;                    // its XeVertexFetch CPU copy (s_held_draws::vf; -1: none) and XeSystem's: the
    xe_system system;              // frontend refills both in place (a vertex fetch template per shader + declaration)
};
struct s_held_draws {
    uint32_t mode;
    uint32_t count, program_count;
    uint32_t stencil_read, stencil_written; // (the held draws' bits)
    const s_program *programs[k_held_programs];
    uint32_t vf_count, vf_gen;     // the copies, and the last one's generation (0: none)
    uint32_t batch;                // the held draws' meshes (draw_key): open addressing, slots of older batches empty
    uint32_t mesh_batch[k_held_meshes], mesh_rank[k_held_meshes];
    uint64_t mesh_key[k_held_meshes];
    xe_vertex_fetch vf[k_held_vf];
    s_held_draw draws[k_held_draws];
    uint16_t order[k_held_draws];
    uint64_t held, switches_before, switches_after; // (report: per 600 frames)
    uint64_t repeats;              // held draws repeating the one before in the sorted order but for its constants
    uint64_t refused[6];           // not held: pass / pipeline, depth, blend, alpha test, programs
};

struct s_gles {
    s_gpu_backend base;
    EGLDisplay display;
    EGLConfig config;
    EGLContext share_context;      // the first context (the creating thread's); every other shares with it
    bool surfaceless;              // EGL_KHR_surfaceless_context: thread contexts need no surface
    bool norm16, buffer_storage, bgra_read, anisotropy;
    float max_anisotropy;
    uint32_t generation;           // tells this backend's thread contexts from an earlier one's
    pthread_mutex_t lock;          // frames, retirement, group pools, program cache, thread contexts
    pthread_mutex_t pack_lock;     // the shader pack's module decompression (its cache is not thread-safe)
    s_array<EGLContext> contexts;
    s_array<EGLSurface> context_surfaces;

    // recording (the thread that begins frames)
    EGLContext cmd_context;
    GLuint vao, read_fbo, draw_fbo_scratch;
    s_fbo fbos[k_fbo_cache];
    uint32_t fbo_clock;
    uint32_t fbos_made;            // framebuffers made (framebuffer_for misses: logged every 600 frames with PROFILE)
    uint32_t unread_copies;        // copies into an image nothing read for 60 frames (logged with PROFILE)
    s_array<uint64_t> dead_images;  // serials whose framebuffers go (any thread adds, the recording thread purges)
    s_array<s_kept_texture> kept;   // HALO3_GLES_KEEP_CONVERTED: oldest first (lock held)
    uint64_t kept_bytes, keep_converted_bytes;
    uint32_t kept_reused;
    bool async_convert;             // HALO3_GLES_ASYNC_CONVERT (async_convert)
    struct s_async_convert *convert_jobs; // (convert_lock)
    pthread_mutex_t convert_lock;
    pthread_cond_t convert_wake, convert_done;
    pthread_t convert_thread;
    bool convert_started, convert_quit;
    bool async_levels;              // HALO3_GLES_ASYNC_LEVELS (convert_levels_later)
    size_t convert_queued_bytes;    // the jobs' source and encoded bytes (recording thread)
    uint32_t async_converted;
    s_shadow shadow;

    uint32_t frames_in_flight;
    uint32_t frame_slot;           // gpu_frame_index
    uint32_t frame_serial;         // frames begun
    uint32_t frame_passes;         // passes begun in this frame (profile labels, HALO3_GLES_SKIP_PASSES' numbers)
    uint32_t pass_skipped;         // HALO3_GLES_SKIP_PASSES: this pass's draws are skipped (prepare_draw)
    uint32_t pass_albedo;          // this pass is the albedo pass (albedo_targets)
    // HALO3_GLES_SCENE_SCALE: the frame's scene is drawn into a corner of its targets (scene_begin_pass)
    uint32_t scene_scale;          // ... its percentage of the width and height now (100: all)
    uint32_t scene_most;           // ... the setting: the most scene_control may raise it to
    uint32_t scene_least;          // ... HALO3_GLES_SCENE_LEAST: the least it may lower it to (as much: never)
    uint32_t scene_late, scene_calm; // ... frames in a row (scene_control): too slow for the GPU, and with time to spare
    uint32_t scene_patience;       // ... the calm frames it takes to raise the scale
    uint32_t scene_raised;         // ... the frame it last did
    uint32_t scene_frame;          // ... the frame whose scene began last
    double scene_time, scene_mean; // ... the last scene's start, and the frames' mean time (ms)
    uint64_t scene_depth;          // ... the scene's depth buffer this frame (serial; 0: no scene yet)
    uint32_t pass_region[2];       // ... this pass's corner (0: the whole target)
    s_single_pass *single_pass;    // HALO3_GLES_SINGLE_PASS=1 (with the handheld lighting), or NULL
    s_held_draws *held;            // HALO3_GLES_SORT, or NULL
    uint32_t skip_passes;          // HALO3_GLES_SKIP_PASSES="1,2": bit n = the frame's pass #n (a pass's real cost)
    uint32_t completed_serial;     // frames known done
    uint32_t recording;
    s_frame frames[GPU_FRAMES_MAX];
    s_array<s_retired> retired;
    s_group *free_groups;
    s_array<s_group *> cached_groups;
    uint64_t object_serial;        // s_buffer / s_image serials (atomic)
    uint32_t sampler_epoch;        // bumped when a sampler is deleted (its name may come back)
    uint32_t view_epoch;
    uint32_t pipelines_created;
    s_image *images;               // live images (memory report)
    uint64_t buffer_bytes;         // live buffers (atomic)
    uint32_t memory_report;        // frames between memory reports (HALO3_FRAME_STATS), 0: none
    uint32_t texture_max;          // HALO3_GLES_TEXTURE_MAX: textures' stored size at most (levels above dropped), 0: all
    uint8_t texture_max_auto;      // HALO3_GLES_TEXTURE_MAX: 1=auto (512/256/128), 2=auto256 (256/128 for 1 GB handhelds)
    uint32_t texture_cap_now, texture_cap_checks; // ... its last answer, and the textures since it looked
    uint32_t texture_auto_mb;      // HALO3_GLES_TEXTURE_AUTO_MB: auto256 keeps 256 while more than this is available
    bool bc1_565;                  // opaque BC1 as RGB565 (HALO3_GLES_BC1_565=0: RGBA8)
    bool etc2;                     // BC1 (opaque) / BC2 / BC3 / BC4 / BC5 transcoded to ETC2 / EAC (HALO3_GLES_ETC2=0: decoded)

    // rendering
    uint32_t rendering, rendering_width, rendering_height;
    uint32_t attachment_count;
    uint8_t attachment_class[GPU_MAX_COLOR_ATTACHMENTS];
    s_image *rendering_depth;
    s_image *attachments[GPU_MAX_COLOR_ATTACHMENTS];
    GLuint pass_fbo;               // the pass's framebuffer (bind_pass_framebuffer)
    int32_t viewport[4];
    float depth_range[2];
    int32_t scissor[4];

    // binds for the next draw
    const s_pipeline *pipeline;
    s_gpu_graphics_state state;
    s_group *groups[2];
    uint32_t dynamic_offsets[GPU_MAX_DYNAMIC_OFFSETS];
    uint32_t dynamic_offset_count;
    s_buffer *streams[GPU_XENOS_STREAM_VIEWS];
    s_buffer *exports[GPU_XENOS_EXPORT_VIEWS];
    s_buffer *index_buffer;
    uint32_t index_offset;
    GLenum index_type;
    uint32_t index_size;
    uint32_t occlusion_active;
    uint32_t draws_skipped, draws;
    uint32_t trace_frame;          // HALO3_GLES_TRACE: the frame whose operations are logged
    uint32_t trace_every;          // HALO3_GLES_TRACE_EVERY: and every this many frames after it (0: that one only)
    uint32_t stall_frame;          // HALO3_GLES_STALL_FRAME: the frame that begins 10 s late (an in-game compile's stall)
    char dump_sources[256];        // HALO3_GLES_DUMP_SOURCES: the directory compile() writes each stage's text to

    // shaders
    s_shader **modules;
    uint32_t module_count;
    s_program *programs;
    uint32_t spirv_test;

    // fallbacks for unbound texture bindings, by target
    GLuint dummy_2d, dummy_3d, dummy_cube, dummy_array;
    GLuint buffer_textures[k_units];   // texture buffers of vertex elements read at other indices, by unit
    uint64_t buffer_texture_serial[k_units]; // the buffer each holds (its serial) and the bytes it shows
    uint32_t buffer_texture_size[k_units];
    GLuint helper_programs[16];        // the helper passes (e_helper), made on first use
    uint8_t helper_failed[16];
    GLuint helper_sampler;             // nearest, clamped: the helper passes' texelFetch
    GLuint present_sampler;            // linear, clamped: HALO3_GLES_FAST_PRESENT
    uint32_t fast_present;             // HALO3_GLES_FAST_PRESENT: 1 textured present draw (no glBlitFramebuffer), 2 + fuse display gamma
    struct {
        s_image *source, *destination;
        s_buffer *ramp;
        uint32_t ramp_offset;
        bool valid;
    } pending_gamma;
    uint32_t intro_progs, intro_units_before, intro_units_after, intro_attrs_before, intro_attrs_after, intro_ubos_active;
    bool intro_logged;
    bool log_links;                    // HALO3_GLES_LOG_LINKS=1: each program link's time and the process's rss
    uint32_t experiment;               // HALO3_GLES_EXPERIMENT (k_experiment_*: measurements, wrong pictures)
    s_occlusion_stats *occlusion;      // HALO3_GLES_EXPERIMENT=occlusion
    uint32_t zero_rule;                // HALO3_GLES_ZERO_RULE (k_zero_rule_*)
    uint8_t zero_off_modules[k_module_bits / 8]; // k_zero_rule_materials: the material modules
    uint8_t highp_modules[k_module_bits / 8];    // HALO3_GLES_HIGHP_LIST: fragment modules mediump leaves alone
    uint8_t static_foliage_modules[k_module_bits / 8]; // HALO3_GLES_STATIC_FOLIAGE: vertex modules without wind
    uint8_t pwl_reader_modules[k_module_bits / 8];     // PWL bloom-source readers kept under NO_SHADER_DEGAMMA=2
    bool mediump;                      // HALO3_GLES_MEDIUMP=1 (or HALO3_GLES_EXPERIMENT=mediump): see compile()
    bool mediump_materials;            // HALO3_GLES_MEDIUMP=materials: only the material templates' (zero_off_modules)
    bool mediump_varyings;             // HALO3_GLES_MEDIUMP_VARYINGS=1: material programs' interpolants (compile())
    bool handheld_albedo;              // HALO3_GLES_HANDHELD_ALBEDO=1: albedo pass without normals (k_variant_no_normal)
    uint32_t mesh_normals;             // HALO3_GLES_MESH_NORMALS bits: 1 terrain, 2 skinned
    bool handheld_equal;               // HALO3_GLES_HANDHELD_EQUAL=1: k_override_depth_equal
    uint8_t compute_modules[k_module_bits / 8];  // HALO3_GLES_COMPUTE_LIST: compute modules made under NO_COMPUTE
    uint8_t equal_vs_modules[k_module_bits / 8]; // HALO3_GLES_HANDHELD_EQUAL_LIST: ... only with these vertex shaders
    uint8_t prt_modules[k_module_bits / 8];      // HALO3_GLES_HANDHELD_PRT_LIST (tools/prt_modules.py): probe-lit
                                                 // modules whose light Halo 3 multiplies by xe_l7.x (PRT visibility)
    bool handheld_alpha;               // HALO3_GLES_HANDHELD_ALPHA=1 (or SINGLE_PASS): k_variant_handheld_alpha
    bool probe_pixel_set;              // HALO3_GLES_PROBE_PIXEL=x,y (diagnostics, with HALO3_GLES_TRACE)
    int probe_pixel[2];
    uint8_t probe_last[2][4];          // ... the pixel's last 8-bit values (and the mirrored row's)
    bool post_guard;                   // HALO3_GLES_POST_GUARD (default on, 0: off): see program_defines
    bool vertex_spec;                 // HALO3_GLES_VERTEX_SPEC=1 (s_vspec)
    bool rename;                       // HALO3_GLES_RENAME=1 (s_rename)
    bool rename_targets;               // HALO3_GLES_RENAME_TARGETS=1: rename_target
    bool no_bloom;                     // HALO3_GLES_NO_BLOOM=1: the bloom / exposure chain's passes draw nothing
    uint32_t bloom_every;              // HALO3_GLES_BLOOM_EVERY: the chain runs every n-th frame (chain_dropped)
    bool chain_dropped;                // this pass is the chain's on a frame it does not run: nothing reaches GL
    bool measure_pass;                 // this pass renders the exposure's 1x1 luminance, the bloom dropped on some
                                       // frames (HALO3_GLES_BLOOM_EVERY > 1: bloom_measure_view)
    struct {
        GLuint name;
        uint32_t width, height;
        GLenum internal;
        uint64_t source;               // the image last copied, and in which frame
        uint32_t frame;
    } measured[k_units];               // ... and what it read from the chain per unit on the last frame with the bloom
    uint32_t copy_texsub;              // HALO3_GLES_COPY_TEXSUB: copies inside a pass by glCopyTexSubImage2D (1: small, 2: all)
    uint32_t skip_helpers;             // HALO3_GLES_SKIP_HELPERS: helper passes not made (a bit per k_helper_*: timing only)
    uint64_t skip_copy_to[8];          // HALO3_GLES_SKIP_COPY_TO=13,16: copies into these images not made (timing only)
    bool skip_normal_copy;             // HALO3_GLES_SKIP_NORMAL_COPY=1: the G-buffer normal's copy is not made (an experiment:
                                       // the handheld lighting binds the copy but never samples it)
    bool skip_depth_copy;              // HALO3_GLES_SKIP_DEPTH_COPY=1: depth resolves not made (unused with handheld water + no particles/blur)
    uint32_t gl_binds; // HALO3_GLES_PROFILE=4: GL binds since the last indexed draw (1 blocks, 2 textures, 4 program)
    bool gl_thread;                    // HALO3_GLES_THREAD (default on): the recording thread's GL calls run on a GL thread (gles_gl.cpp)
    bool fast_binds;                   // HALO3_GLES_FAST_BINDS=1: skip dead UBO binds, memcmp state short-circuit, plain glDrawElements
    bool preserving;                   // rename_target's copy is running (copy_pass renames no destination then)
    bool copy_invalidate;              // HALO3_GLES_COPY_INVALIDATE=0: copy_pass loads its destination's tiles instead of
                                       // invalidating them (the Mali waits on the CPU to invalidate what queued work reads)
    bool bilinear;                     // HALO3_GLES_BILINEAR=1: no blending between mip levels (half the filter cost)
    bool no_compute;                   // HALO3_GLES_NO_COMPUTE=1: memexport compute shaders are not compiled
    bool no_albedo;                    // HALO3_GLES_NOALBEDO=1 (or EXPERIMENT=noalbedo): see prepare_draw
    uint32_t handheld_lighting;        // HALO3_GLES_HANDHELD_LIGHTING: 1 lightmapped materials, 2 all: handheld_main
    uint32_t handheld_lightmap;        // HALO3_GLES_HANDHELD_LM: the lightmap fetch it samples (12 or 13)
    float handheld_sh_scale;           // HALO3_GLES_HANDHELD_SH_SCALE: the probe DC terms' scale (sh_ambient)
    float handheld_ambient;            // HALO3_GLES_HANDHELD_AMBIENT: the light where no probe or lightmap is found
    float handheld_env;                // HALO3_GLES_HANDHELD_ENV: probe-lit objects' environment map strength (0 off)
    float handheld_probe;              // HALO3_GLES_HANDHELD_PROBE: objects' light from their probe constants, x this (0 off)
    bool handheld_keep_env;            // HALO3_GLES_HANDHELD_KEEP_ENV=1: env-mapped probe-lit objects keep their lighting
    uint32_t handheld_keep_flat;       // HALO3_GLES_HANDHELD_KEEP_FLAT (KB, 0 off): see handheld_inputs
    float handheld_relief;             // HALO3_GLES_HANDHELD_RELIEF: the bump term's share of a lightmapped surface's light
    float handheld_floor;              // HALO3_GLES_HANDHELD_FLOOR: a probe-lit object's light at least this x its L0
    float handheld_spec;               // HALO3_GLES_HANDHELD_SPEC: a probe-lit object's highlight strength
    bool handheld_opt;                // HALO3_GLES_HANDHELD_OPT=1: guarded degamma + SH .x-only VS outputs
    bool foliage_material;             // HALO3_GLES_FOLIAGE_MATERIAL: use material math for static foliage lighting
    bool handheld_fog;                 // HALO3_GLES_HANDHELD_FOG=1: eye-distance fog in handheld_main (no VS fog)
    bool handheld_bump;                // HALO3_GLES_HANDHELD_BUMP=1: G-buffer normal (tf11) L1 SH + bump relief in handheld_main
    bool handheld_lm_sh;               // HALO3_GLES_HANDHELD_LM_SH=1: with BUMP, the lightmap decoded as Halo 3 does (its sun, shadows)
    bool no_vfetch_bounds;             // HALO3_GLES_NO_VFETCH_BOUNDS=1: drop bounds checks on bound xe_attr_*
    bool native_attrs;                 // HALO3_GLES_NATIVE_ATTRS: fixed-function byte and short unpacking
    bool handheld_water;               // HALO3_GLES_HANDHELD_WATER=1: simplified water VS + FS
    bool handheld_particle;            // HALO3_GLES_HANDHELD_PARTICLE=1 (or HALO3_PARTICLES=2): CPU-driven particle billboard VS
    bool early_alpha;                  // HALO3_GLES_EARLY_ALPHA=1: foliage albedo early discard before tf0/tf1
    bool early_alpha_mrt;              // HALO3_GLES_EARLY_ALPHA_MRT: also with the packed normal target
    bool no_trans_lights;              // HALO3_GLES_NO_TRANS_LIGHTS=1: drop dynamic light loops in blended materials
    uint32_t no_shader_degamma;        // HALO3_GLES_NO_SHADER_DEGAMMA: 1 materials/handheld/water/early_alpha, 2 + post/HUD (except PWL readers)
    bool albedo_trim_varyings;         // HALO3_GLES_ALBEDO_TRIM_VARYINGS=1: disconnect xe_l* not feeding oC0 in no_normal FS
    uint32_t programs_linked, programs_loaded;
    bool async_compile;                // HALO3_GLES_ASYNC_COMPILE=0: a program the cache lacks compiles where it is asked for
    uint32_t test_recompile;           // HALO3_GLES_TEST_RECOMPILE=N: every Nth program loaded in game is compiled instead
    uint32_t test_recompile_count;
    s_compile_queue compile;           // ... else on the compile thread (queue_compile)
    char driver[256];                 // GL_RENDERER and GL_VERSION (program binary cache keys)
    char cache_dir[512];               // the program binary cache, empty: none
    FILE *program_list;                // <cache_dir>/programs.list, open to add to (0: none)
    s_array<s_listed> listed;          // its programs
    uint32_t compile_min_mb;           // HALO3_GLES_COMPILE_MIN_MB: in game, compile only with this much available
    uint32_t single_level_max;         // HALO3_GLES_SINGLE_LEVEL_MAX (image_shrink)
    bool allocator_reports;            // HALO3_GLES_MEMORY=1
    s_profile profile;                 // HALO3_GLES_PROFILE
    double allocator_report_ms;
    uint64_t upload_bytes;
    uint32_t max_texture_buffer_bytes;

    // presentation
    EGLSurface window_surface;
    EGLContext window_context;     // the context the window surface is current with
    uint32_t window_system;
    uint32_t swap_interval;
    uint32_t swapchain_width, swapchain_height;
    EGLint surface_width, surface_height; // the window surface's size when the swapchain was made (fbdev: the screen)
};

s_gles *self_of(const s_gpu_backend *gpu) { return (s_gles *)gpu; }
s_buffer *buffer_of(const s_gpu_buffer *buffer) { return (s_buffer *)buffer; }
s_image *image_of(const s_gpu_image *image) { return (s_image *)image; }
// HALO3_GLES_TRACE: this frame's operations are logged
bool tracing(const s_gles *g)
{
    if (g->trace_frame == 0 || g->frame_serial < g->trace_frame)
        return false;
    const uint32_t after = g->frame_serial - g->trace_frame;
    return g->trace_every != 0 ? after % g->trace_every == 0 : after == 0;
}

double now_ms()
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

// ---- HALO3_GLES_PROFILE ----
// 1: where the recording thread's frames go: a glFinish at each render pass, helper pass, copy and upload charges the
// time since the previous one (GPU and CPU) to it; 2: each draw too, by its program's modules. Every 10 frames, a
// table of the costliest. The glFinishes make frames slower, the shares stay telling.
int profile_entry(s_profile &p, const char *label)
{
    for (uint32_t i = 0; i < p.entry_count; i++)
        if (strcmp(p.entries[i].label, label) == 0)
            return (int)i;
    if (p.entry_count == k_profile_entries)
        return -1;
    s_profile_entry &e = p.entries[p.entry_count];
    snprintf(e.label, sizeof(e.label), "%s", label);
    e.ms = 0.0;
    e.count = 0;
    e.vertices = 0;
    e.range = 0;
    e.cpu_ms = 0.0;
    return (int)p.entry_count++;
}

// Charges the time since the last mark to the current entry and makes `entry` current. Returns the previous one.
int profile_switch(s_gles *g, int entry, bool counted)
{
    s_profile &p = g->profile;
    if (p.level != 5)
        g_gl.glFinish(); // (5: wall time between the marks as it comes: where the recording thread blocks)
    const double now = now_ms();
    if (p.current >= 0)
        p.entries[p.current].ms += now - p.last;
    const int previous = p.current;
    p.current = entry;
    if (entry >= 0 && counted)
        p.entries[entry].count++;
    p.last = now;
    return previous;
}

// Begins work of `label` (at profile level `level` and above); returns what to give profile_end to resume the work
// it interrupts, -2 when not profiling.
int profile_begin(s_gles *g, uint32_t level, const char *format, ...)
{
    if ((g->profile.level == 5 ? 1u : g->profile.level) < level || g->profile.level == 4)
        return -2;
    char label[sizeof(s_profile_entry::label)];
    va_list args;
    va_start(args, format);
    vsnprintf(label, sizeof(label), format, args);
    va_end(args);
    return profile_switch(g, profile_entry(g->profile, label), true);
}

void profile_end(s_gles *g, int previous)
{
    if (previous != -2)
        profile_switch(g, previous, false);
}

double clock_ms(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

// HALO3_GLES_PROFILE=4: every 10 frames, the recording thread's wall time split (binds, draw calls, fence waits) and
// its CPU time, without glFinish.
void cpu_split_report(s_gles *g)
{
    s_cpu_split &c = g->profile.cpu;
    const double now = now_ms();
    if (c.frames == 0) {
        pthread_getcpuclockid(pthread_self(), &c.thread_clock);
        c.thread_start = clock_ms(c.thread_clock);
        c.start = now;
    }
    if (++c.frames <= 10)
        return;
    const double n = (double)(c.frames - 1u), cpu = clock_ms(c.thread_clock) - c.thread_start;
    log_text("cpu split: %.1f ms/frame wall, recording thread cpu %.1f ms; binds %.1f, draw calls %.1f (%.0f draws, "
             "%.3f ms each), fence waits %.1f ms/frame\n", (now - c.start) / n, cpu / n, c.binds / n, c.draws / n,
             c.draw_count / n, c.draw_count != 0 ? c.draws / c.draw_count : 0.0, c.waits / n);
    const auto us = [](double ms, uint32_t count) { return count != 0 ? 1000.0 * ms / count : 0.0; };
    for (uint32_t m = 0; m < 2; m++)
        log_text("cpu split: indexed draws, indices in %s memory, by count <64 / <512 / <4096 / more: "
                 "%.0f %.0f %.0f %.0f per frame, %.1f %.1f %.1f %.1f us each\n", m == 0 ? "GPU" : "upload",
                 c.indexed_count[m][0] / n, c.indexed_count[m][1] / n, c.indexed_count[m][2] / n,
                 c.indexed_count[m][3] / n, us(c.indexed_ms[m][0], c.indexed_count[m][0]),
                 us(c.indexed_ms[m][1], c.indexed_count[m][1]), us(c.indexed_ms[m][2], c.indexed_count[m][2]),
                 us(c.indexed_ms[m][3], c.indexed_count[m][3]));
    log_text("cpu split: indexed draws by the binds since the previous: none %.0f (%.1f us), blocks only %.0f (%.1f us), "
             "textures %.0f (%.1f us), program %.0f (%.1f us) per frame; block rebinds per frame by binding: "
             "%.0f %.0f %.0f %.0f %.0f %.0f %.0f %.0f\n",
             c.dirty_count[0] / n, us(c.dirty_ms[0], c.dirty_count[0]), c.dirty_count[1] / n,
             us(c.dirty_ms[1], c.dirty_count[1]), c.dirty_count[2] / n, us(c.dirty_ms[2], c.dirty_count[2]),
             c.dirty_count[3] / n, us(c.dirty_ms[3], c.dirty_count[3]),
             c.block_rebinds[0] / n, c.block_rebinds[1] / n, c.block_rebinds[2] / n, c.block_rebinds[3] / n,
             c.block_rebinds[4] / n, c.block_rebinds[5] / n, c.block_rebinds[6] / n, c.block_rebinds[7] / n);
    log_text("cpu split: binds by phase: program %.2f, state %.2f, blocks %.2f, buffers %.2f, textures %.2f, "
             "attributes %.2f ms/frame\n", c.bind_phase_ms[0] / n, c.bind_phase_ms[1] / n, c.bind_phase_ms[2] / n,
             c.bind_phase_ms[3] / n, c.bind_phase_ms[4] / n, c.bind_phase_ms[5] / n);
    const clockid_t clock = c.thread_clock;
    memset(&c, 0, sizeof(c));
    c.thread_clock = clock;
    c.frames = 1;
    c.thread_start = clock_ms(clock);
    c.start = now;
}

void profile_report(s_gles *g)
{
    s_profile &p = g->profile;
    if (p.level == 4) {
        cpu_split_report(g);
        return;
    }
    if (++p.frames < 10)
        return;
    double total = 0.0;
    for (uint32_t i = 0; i < p.entry_count; i++)
        total += p.entries[i].ms;
    if (p.skip.set_count != 0) {
        char text[256];
        size_t used = 0;
        text[0] = 0;
        for (uint32_t i = 0; i < p.skip.counts[p.skip.current] && used + 12 < sizeof(text); i++)
            used += (size_t)snprintf(text + used, sizeof(text) - used, i ? ",%u" : "%u", p.skip.modules[p.skip.current][i]);
        log_text("profile: skip set %u (%s): %.1f draws/frame skipped\n", p.skip.current, used ? text : "none",
                 (double)p.skip.skipped / p.frames);
        p.skip.current = (p.skip.current + 1) % p.skip.set_count;
        p.skip.skipped = 0;
    }
    log_text("profile: %u frames, %.1f ms/frame (glFinish at each boundary)\n", p.frames, total / p.frames);
    for (uint32_t shown = 0; shown < 24; shown++) {
        int best = -1;
        for (uint32_t i = 0; i < p.entry_count; i++)
            if (p.entries[i].ms >= 0.0 && (best < 0 || p.entries[i].ms > p.entries[best].ms))
                best = (int)i;
        if (best < 0 || p.entries[best].ms < 0.05 * p.frames)
            break;
        const s_profile_entry &e = p.entries[best];
        log_text("profile: %7.2f ms/frame %5.1f%% %6.1f/frame %7.0f vertices %8.0f index range, %6.2f ms in draw "
                 "calls  %s\n", e.ms / p.frames, 100.0 * e.ms / total, (double)e.count / p.frames,
                 (double)e.vertices / p.frames, (double)e.range / p.frames, e.cpu_ms / p.frames, e.label);
        p.entries[best].ms = -1.0; // shown
    }
    p.entry_count = 0;
    p.frames = 0;
    p.current = -1;
}

struct s_lock {
    pthread_mutex_t *m;
    explicit s_lock(pthread_mutex_t *mutex) : m(mutex) { pthread_mutex_lock(m); }
    ~s_lock() { pthread_mutex_unlock(m); }
};

// ---- contexts ----

struct s_thread_context {
    const s_gles *gpu;
    uint32_t generation;
    EGLContext context;
    EGLSurface surface;           // its pbuffer (NULL with surfaceless contexts)
};
__thread s_thread_context t_context;
uint32_t g_generation;

EGLContext create_context(s_gles *g, EGLContext share)
{
    const EGLint debug = getenv("HALO3_GLES_DEBUG") != 0 && getenv("HALO3_GLES_DEBUG")[0] == '1';
    const EGLint attributes[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_CONTEXT_FLAGS_KHR,
                                  debug ? EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR : 0, EGL_NONE };
    EGLContext context = g_gl.eglCreateContext(g->display, g->config, share, attributes);
    if (context == EGL_NO_CONTEXT && debug) {
        const EGLint plain[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2, EGL_NONE };
        context = g_gl.eglCreateContext(g->display, g->config, share, plain);
    }
    return context;
}

void debug_callback(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar *message, const void *)
{
    if (type == GL_DEBUG_TYPE_ERROR || severity == GL_DEBUG_SEVERITY_HIGH)
        log_text("GL: %s\n", message);
}

void context_setup(void)
{
    if (g_gl.glDebugMessageCallback != 0 && getenv("HALO3_GLES_DEBUG") != 0) {
        g_gl.glEnable(GL_DEBUG_OUTPUT);
        g_gl.glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        g_gl.glDebugMessageCallback(debug_callback, 0);
    }
    g_gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    g_gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
}

// A context of g's share group for a thread, with a 16x16 pbuffer unless surfaceless (*surface).
EGLContext make_thread_context(s_gles *g, EGLSurface *surface)
{
    *surface = EGL_NO_SURFACE;
    EGLContext context = create_context(g, g->share_context);
    if (context != EGL_NO_CONTEXT && !g->surfaceless) {
        const EGLint size[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
        *surface = g_gl.eglCreatePbufferSurface(g->display, g->config, size);
    }
    return context;
}

// A thread's context and surface, destroyed with g (op_destroy). g->lock held.
void keep_context(s_gles *g, EGLContext context, EGLSurface surface)
{
    if (EGLContext *slot = g->contexts.push())
        *slot = context;
    if (EGLSurface *slot = g->context_surfaces.push())
        *slot = surface;
}

// Makes this thread's context of g current (creating it the first time). false when it cannot be had.
bool gl_enter(s_gles *g)
{
    if (t_context.gpu == g && t_context.generation == g->generation && t_context.context != EGL_NO_CONTEXT)
        return true;
    s_lock lock(&g->lock);
    EGLSurface surface;
    EGLContext context = make_thread_context(g, &surface);
    if (context == EGL_NO_CONTEXT) {
        log_text("eglCreateContext for a thread failed (0x%x)\n", g_gl.eglGetError());
        return false;
    }
    if (!g_gl.eglMakeCurrent(g->display, surface, surface, context)) {
        log_text("eglMakeCurrent for a thread failed (0x%x)\n", g_gl.eglGetError());
        g_gl.eglDestroyContext(g->display, context);
        if (surface != EGL_NO_SURFACE)
            g_gl.eglDestroySurface(g->display, surface);
        return false;
    }
    keep_context(g, context, surface);
    char name[32] = {};
    pthread_getname_np(pthread_self(), name, sizeof(name));
    log_text("context %u for thread %s (%ld)\n", g->contexts.count, name, (long)gettid());
    t_context.gpu = g;
    t_context.generation = g->generation;
    t_context.context = context;
    t_context.surface = surface;
    context_setup();
    return true;
}

bool on_cmd_thread(const s_gles *g) { return t_context.gpu == g && t_context.context == g->cmd_context; }

// HALO3_GLES_PROFILE: an operation's time on the recording thread under its own entry (then what it interrupted
// goes on).
// HALO3_GLES_PROFILE=4: a recording-thread operation that took this long is logged (where the thread blocks).
const double k_slow_call_ms = 1.0;
void report_slow_call(const s_gles *g, const char *what, double ms)
{
    if (g->frame_serial > 900) // (the steady state: not the level's loading and first compiles)
        LOG_LIMIT(80u, "profile: slow %s %.2f ms (frame %u pass %u%s)\n", what, ms, g->frame_serial, g->frame_passes,
                  g->rendering ? ", in it" : ", between passes");
}

struct s_profile_scope {
    s_gles *g;
    int resume;
    const char *label;
    double start;
    s_profile_scope(s_gles *gles, const char *what)
        : g(gles), resume(gles->profile.level != 0 && on_cmd_thread(gles) ? profile_begin(gles, 1, "%s", what) : -2),
          label(what), start(gles->profile.level == 4 ? now_ms() : 0.0)
    {
        if (tracing(gles) && on_cmd_thread(gles))
            log_text("trace %s%s\n", what, gles->rendering ? " (in a pass)" : "");
    }
    ~s_profile_scope()
    {
        profile_end(g, resume);
        if (g->profile.level == 4 && now_ms() - start > k_slow_call_ms)
            report_slow_call(g, label, now_ms() - start);
    }
};

// Work this thread submitted is complete before the recording thread can use it (another context).
void sync_worker(s_gles *g)
{
    if (!on_cmd_thread(g))
        g_gl.glFinish();
}

GLuint make_dummy(GLenum target)
{
    GLuint name = 0;
    g_gl.glGenTextures(1, &name);
    g_gl.glBindTexture(target, name);
    static const uint8_t zero[4 * 6] = {};
    if (target == GL_TEXTURE_2D || target == GL_TEXTURE_CUBE_MAP) {
        g_gl.glTexStorage2D(target, 1, GL_RGBA8, 1, 1);
        if (target == GL_TEXTURE_2D)
            g_gl.glTexSubImage2D(target, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
        else
            for (GLenum face = 0; face < 6; face++)
                g_gl.glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                     zero);
    } else {
        g_gl.glTexStorage3D(target, 1, GL_RGBA8, 1, 1, 1);
        g_gl.glTexSubImage3D(target, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
    }
    g_gl.glBindTexture(target, 0);
    return name;
}

GLuint dummy_for(const s_gles *g, GLenum target)
{
    switch (target) {
    case GL_TEXTURE_3D: return g->dummy_3d;
    case GL_TEXTURE_CUBE_MAP: return g->dummy_cube;
    case GL_TEXTURE_2D_ARRAY: return g->dummy_array;
    default: return g->dummy_2d;
    }
}

void fbo_forget_all(s_gles *g)
{
    for (s_fbo &f : g->fbos)
        f.name = 0;
    g->read_fbo = g->draw_fbo_scratch = 0;
    g->vao = 0;
    g->shadow.valid = false;
    g->shadow.last_attr_program = 0;
    g->shadow.last_tex_group = 0;
}

void draw_held(s_gles *g);

// The recording thread's context (the thread that records frames). Framebuffers and the vertex array are its own:
// if recording moves to another thread they are made again there.
bool cmd_context(s_gles *g)
{
    if (t_context.gpu == g && t_context.context == g->cmd_context && g->cmd_context != EGL_NO_CONTEXT &&
        t_context.generation == g->generation)
        return true;
    if (!gl_enter(g))
        return false;
    if (g->cmd_context != t_context.context) {
        if (g->cmd_context != EGL_NO_CONTEXT)
            log_text("recording moved to another thread: its framebuffers are made again\n");
        g->cmd_context = t_context.context;
        fbo_forget_all(g);
        // HALO3_GLES_THREAD: this context moves to the GL thread, and this thread's GL calls to its queue
        if (g->gl_thread && !gles_thread_deferred()) {
            g_gl.eglMakeCurrent(g->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (gles_thread_defer_this_thread()) {
                log_text("GL thread: started for the recording thread (%ld)\n", (long)gettid());
                // a context of this thread's own for waiting on fences: a frame's wait is then for the GPU only, not
                // for the GL thread to run every call queued before it
                EGLSurface surface;
                EGLContext waiter = make_thread_context(g, &surface);
                if (waiter != EGL_NO_CONTEXT) {
                    s_lock lock(&g->lock);
                    keep_context(g, waiter, surface);
                }
                if (waiter != EGL_NO_CONTEXT && g_gl_direct.eglMakeCurrent(g->display, surface, surface, waiter))
                    gles_thread_set_waiter();
                else
                    log_text("GL thread: no fence-waiting context (0x%x): frames wait for the GL thread\n",
                             g_gl.eglGetError());
            }
            g_gl.eglMakeCurrent(g->display, t_context.surface, t_context.surface, t_context.context);
        }
    }
    if (g->vao == 0) {
        g_gl.glGenVertexArrays(1, &g->vao);
        g_gl.glBindVertexArray(g->vao);
        g_gl.glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
        g_gl.glDisable(GL_DITHER);
        memset(&g->shadow, 0, sizeof(g->shadow));
    }
    return true;
}

// The recording thread's context, and (HALO3_GLES_SORT) every command but a held draw after the held draws
bool cmd_enter(s_gles *g, bool flush = true)
{
    if (!cmd_context(g))
        return false;
    if (flush && g->held != 0)
        draw_held(g);
    return true;
}

// ---- framebuffers ----

void attach(GLenum framebuffer, GLenum attachment, const s_image *image, uint32_t level, uint32_t layer)
{
    if (image == 0) {
        g_gl.glFramebufferTexture2D(framebuffer, attachment, GL_TEXTURE_2D, 0, 0);
        return;
    }
    switch (image->target) {
    case GL_TEXTURE_CUBE_MAP:
        g_gl.glFramebufferTexture2D(framebuffer, attachment, GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer, image->name,
                                    (GLint)level);
        break;
    case GL_TEXTURE_3D:
    case GL_TEXTURE_2D_ARRAY:
        g_gl.glFramebufferTextureLayer(framebuffer, attachment, image->name, (GLint)level, (GLint)layer);
        break;
    default:
        g_gl.glFramebufferTexture2D(framebuffer, attachment, GL_TEXTURE_2D, image->name, (GLint)level);
        break;
    }
}

GLenum depth_attachment(const s_image *image)
{
    return image->format.format == GL_DEPTH_STENCIL ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
}

// HALO3_GLES_THREAD_TIMING's name for the next framebuffer bind (gles_thread_report_passes): a kind, a number (the
// frame's pass, or the attached image's serial) and the size
void label_bind(char kind, uint32_t number, uint32_t width, uint32_t height)
{
    gles_thread_label((uint64_t)(uint8_t)kind << 56 | (uint64_t)(number & 0xFFFFFFu) << 32 | (width & 0xFFFFu) << 16 |
                      (height & 0xFFFFu));
}

// The shadow's draw framebuffer is always exact (everything that binds one records it).
void bind_draw_framebuffer(s_gles *g, GLuint name)
{
    if (g->shadow.draw_fbo != name) {
        g_gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, name);
        g->shadow.draw_fbo = name;
    }
}

void purge_dead_framebuffers(s_gles *g)
{
    if (g->dead_images.count == 0)
        return;
    s_lock lock(&g->lock);
    for (uint32_t d = 0; d < g->dead_images.count; d++)
        for (s_fbo &f : g->fbos) {
            if (f.name == 0)
                continue;
            for (uint64_t key : f.key)
                if (key == g->dead_images.items[d]) {
                    if (g->shadow.draw_fbo == f.name)
                        g->shadow.draw_fbo = 0; // deleting the bound framebuffer binds 0
                    g_gl.glDeleteFramebuffers(1, &f.name);
                    f.name = 0;
                    break;
                }
        }
    g->dead_images.count = 0;
}

GLuint framebuffer_for(s_gles *g, s_image *const *colors, uint32_t count, s_image *depth, bool *complete = 0)
{
    uint64_t key[GPU_MAX_COLOR_ATTACHMENTS + 1] = {};
    for (uint32_t i = 0; i < count; i++)
        key[i] = colors[i] != 0 ? colors[i]->serial : 0;
    key[GPU_MAX_COLOR_ATTACHMENTS] = depth != 0 ? depth->serial : 0;
    s_fbo *victim = &g->fbos[0];
    for (s_fbo &f : g->fbos) {
        if (f.name != 0 && memcmp(f.key, key, sizeof(key)) == 0) {
            f.last_use = ++g->fbo_clock;
            if (complete != 0)
                *complete = f.complete;
            return f.name;
        }
        if (f.name == 0 || (victim->name != 0 && f.last_use < victim->last_use))
            victim = &f;
    }
    if (victim->name != 0) {
        if (g->shadow.draw_fbo == victim->name)
            g->shadow.draw_fbo = 0;
        g_gl.glDeleteFramebuffers(1, &victim->name);
    }
    GLuint name = 0;
    g->fbos_made++;
    g_gl.glGenFramebuffers(1, &name);
    g_gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, name);
    g->shadow.draw_fbo = name;
    GLenum buffers[GPU_MAX_COLOR_ATTACHMENTS] = {};
    for (uint32_t i = 0; i < count; i++) {
        if (colors[i] != 0) {
            attach(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, colors[i], 0, 0);
            buffers[i] = GL_COLOR_ATTACHMENT0 + i;
        }
    }
    g_gl.glDrawBuffers((GLsizei)(count != 0 ? count : 1), buffers);
    if (depth != 0)
        attach(GL_DRAW_FRAMEBUFFER, depth_attachment(depth), depth, 0, 0);
    const GLenum status = g_gl.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE)
        log_text("framebuffer incomplete (0x%x): %u colors (%s ...), depth %s\n", status, count,
                 count != 0 && colors[0] != 0 ? gpu_format_name(colors[0]->desc.format) : "none",
                 depth != 0 ? gpu_format_name(depth->desc.format) : "none");
    victim->name = name;
    victim->complete = status == GL_FRAMEBUFFER_COMPLETE;
    if (complete != 0)
        *complete = victim->complete;
    memcpy(victim->key, key, sizeof(key));
    victim->last_use = ++g->fbo_clock;
    return name;
}

// The scratch read / draw framebuffers of copies, readbacks and the present, with one attachment. Level 0 of a 2D image
// gets its own cached framebuffer (framebuffer_for): attaching another texture to a framebuffer the GPU still renders
// with makes the Mali driver wait for it on the CPU (4.9 ms per resolve copy into one shared scratch framebuffer).
// Binds a framebuffer with `image` (level, layer) as its one attachment. Returns whether it is complete: known for the
// cached ones (2D level 0), else asked (a wait for HALO3_GLES_THREAD's GL thread) when `check`, else assumed.
bool bind_scratch(s_gles *g, GLenum target, const s_image *image, uint32_t level, uint32_t layer, bool check = false)
{
    label_bind(target == GL_READ_FRAMEBUFFER ? 'r' : 's', (uint32_t)image->serial, image->desc.width,
               image->desc.height);
    if (level == 0 && layer == 0 && image->target == GL_TEXTURE_2D) {
        s_image *const attached = (s_image *)image;
        const bool depth_image = image->format.cls == k_class_depth;
        bool complete = false;
        const GLuint cached = depth_image ? framebuffer_for(g, 0, 0, attached, &complete)
                                          : framebuffer_for(g, &attached, 1, 0, &complete);
        if (cached != 0) {
            if (target == GL_READ_FRAMEBUFFER) {
                g_gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, cached);
                if (!depth_image)
                    g_gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
            } else {
                bind_draw_framebuffer(g, cached);
            }
            return complete;
        }
    }
    GLuint *name = target == GL_READ_FRAMEBUFFER ? &g->read_fbo : &g->draw_fbo_scratch;
    if (*name == 0)
        g_gl.glGenFramebuffers(1, name);
    g_gl.glBindFramebuffer(target, *name);
    if (target == GL_DRAW_FRAMEBUFFER)
        g->shadow.draw_fbo = *name;
    const bool depth = image->format.cls == k_class_depth;
    // one attachment at a time: clear the other kind's
    attach(target, GL_COLOR_ATTACHMENT0, depth ? 0 : image, level, layer);
    attach(target, GL_DEPTH_STENCIL_ATTACHMENT, depth ? image : 0, level, layer);
    if (!depth) {
        const GLenum buffer = GL_COLOR_ATTACHMENT0;
        if (target == GL_READ_FRAMEBUFFER)
            g_gl.glReadBuffer(buffer);
        else
            g_gl.glDrawBuffers(1, &buffer);
    }
    return !check || g_gl.glCheckFramebufferStatus(target) == GL_FRAMEBUFFER_COMPLETE;
}

// ---- state ----

void set_unit(s_gles *g, uint32_t unit)
{
    if (g->shadow.active_unit != unit) {
        g_gl.glActiveTexture(GL_TEXTURE0 + unit);
        g->shadow.active_unit = unit;
    }
}

// A texture bound outside a draw (creation, uploads) on the recording thread replaced the active unit's binding.
void forget_active_texture(s_gles *g)
{
    if (on_cmd_thread(g)) {
        g->shadow.texture[g->shadow.active_unit] = 0;
        g->shadow.last_tex_group = 0;
    }
}

// A rectangle (x, y, width, height) of the pass in its corner of the targets (HALO3_GLES_SCENE_SCALE)
void region_rect(const s_gles *g, const int32_t *from, int32_t *to)
{
    memcpy(to, from, 4 * sizeof(*to));
    if (g->pass_region[0] == 0 || g->rendering_width == 0 || g->rendering_height == 0)
        return;
    const int32_t size[2] = { (int32_t)g->rendering_width, (int32_t)g->rendering_height };
    for (uint32_t a = 0; a < 2; a++) {
        const auto scaled = [&](int64_t at) { // (the nearest pixel edge, also left of the target)
            const int64_t v = at * (int64_t)g->pass_region[a] + size[a] / 2;
            return v / size[a] - (v % size[a] < 0 ? 1 : 0);
        };
        const int64_t start = scaled(from[a]), end = scaled((int64_t)from[a] + from[a + 2]);
        to[a] = (int32_t)(start < INT32_MIN ? INT32_MIN : start > INT32_MAX ? INT32_MAX : start);
        to[a + 2] = (int32_t)(end - start > INT32_MAX ? INT32_MAX : end - start);
    }
}

void apply_viewport_scissor(s_gles *g)
{
    s_shadow &s = g->shadow;
    int32_t viewport[4], scissor[4];
    region_rect(g, g->viewport, viewport);
    region_rect(g, g->scissor, scissor);
    if (!s.valid || memcmp(s.viewport, viewport, sizeof(s.viewport)) != 0) {
        g_gl.glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        memcpy(s.viewport, viewport, sizeof(s.viewport));
    }
    if (!s.valid || s.depth_range[0] != g->depth_range[0] || s.depth_range[1] != g->depth_range[1]) {
        g_gl.glDepthRangef(g->depth_range[0], g->depth_range[1]);
        s.depth_range[0] = g->depth_range[0];
        s.depth_range[1] = g->depth_range[1];
    }
    if (!s.valid || !s.scissor_on) {
        g_gl.glEnable(GL_SCISSOR_TEST);
        s.scissor_on = true;
    }
    if (!s.valid || memcmp(s.scissor, scissor, sizeof(s.scissor)) != 0) {
        g_gl.glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
        memcpy(s.scissor, scissor, sizeof(s.scissor));
    }
    // HALO3_GLES_EXPERIMENT (measurements, wrong pictures): in passes 400 wide or more (the screen's and the shadow
    // maps), "discard": no primitive past the vertex stage (the vertex work alone); "tiny": an 8x8 viewport (the
    // vertex and tiler work, few pixels); "flatfs" (link_program): every fragment shader a constant colour
    if (g->experiment == k_experiment_discard || g->experiment == k_experiment_tiny) {
        static bool discarding = false;
        const bool big = g->rendering_width >= 240;
        if (g->experiment == k_experiment_discard && big != discarding) {
            if (big)
                g_gl.glEnable(GL_RASTERIZER_DISCARD);
            else
                g_gl.glDisable(GL_RASTERIZER_DISCARD);
            discarding = big;
        } else if (g->experiment == k_experiment_tiny && big) {
            g_gl.glViewport(0, 0, 8, 8);
            s.viewport[2] = -1; // set again at the next draw
        }
    }
}

void apply_stencil_face(GLenum face, const s_gpu_stencil_face &f)
{
    g_gl.glStencilFuncSeparate(face, gl_compare(f.compare_op), (GLint)f.reference, f.compare_mask);
    g_gl.glStencilOpSeparate(face, gl_stencil_op(f.fail_op), gl_stencil_op(f.depth_fail_op), gl_stencil_op(f.pass_op));
    g_gl.glStencilMaskSeparate(face, f.write_mask);
}

void enable(GLenum cap, bool on)
{
    if (on)
        g_gl.glEnable(cap);
    else
        g_gl.glDisable(cap);
}

// The fixed-function state of the draw, against what the context has.
void apply_state(s_gles *g, const s_gpu_graphics_state &n)
{
    s_shadow &sh = g->shadow;
    const s_gpu_graphics_state &o = sh.state;
    const bool all = !sh.valid;
    if (!all && g->fast_binds && memcmp(&o, &n, sizeof(n)) == 0)
        return;
    if (all || o.cull_mode != n.cull_mode) {
        enable(GL_CULL_FACE, n.cull_mode != k_gpu_cull_none);
        if (n.cull_mode != k_gpu_cull_none)
            g_gl.glCullFace(n.cull_mode == k_gpu_cull_front ? GL_FRONT : GL_BACK);
    }
    // the vertex shaders flip y (D3D's row order in GL's window space), which mirrors the winding: D3D's clockwise
    // front faces are GL's counter-clockwise ones
    if (all || o.front_face != n.front_face)
        g_gl.glFrontFace(n.front_face == k_gpu_front_face_clockwise ? GL_CCW : GL_CW);
    if (all || o.depth_test != n.depth_test || o.depth_write != n.depth_write || o.depth_compare != n.depth_compare) {
        // GL writes depth only with its test on: a write without a test is a test that always passes
        enable(GL_DEPTH_TEST, n.depth_test != 0 || n.depth_write != 0);
        g_gl.glDepthFunc(n.depth_test != 0 ? gl_compare(n.depth_compare) : gl_compare(k_gpu_compare_always));
        g_gl.glDepthMask(n.depth_write != 0 ? GL_TRUE : GL_FALSE);
    }
    if (all || o.depth_bias_enable != n.depth_bias_enable || o.depth_bias_constant != n.depth_bias_constant ||
        o.depth_bias_slope != n.depth_bias_slope) {
        enable(GL_POLYGON_OFFSET_FILL, n.depth_bias_enable != 0);
        if (n.depth_bias_enable)
            g_gl.glPolygonOffset(n.depth_bias_slope, n.depth_bias_constant);
    }
    if (all || o.stencil_test != n.stencil_test || memcmp(&o.stencil_front, &n.stencil_front, sizeof(n.stencil_front)) ||
        memcmp(&o.stencil_back, &n.stencil_back, sizeof(n.stencil_back))) {
        enable(GL_STENCIL_TEST, n.stencil_test != 0);
        apply_stencil_face(GL_FRONT, n.stencil_front);
        apply_stencil_face(GL_BACK, n.stencil_back);
    }
    if (all || o.alpha_to_coverage != n.alpha_to_coverage)
        enable(GL_SAMPLE_ALPHA_TO_COVERAGE, n.alpha_to_coverage != 0);
    for (uint32_t i = 0; i < GPU_MAX_COLOR_ATTACHMENTS; i++) {
        const s_gpu_blend_attachment &b = n.blend[i];
        const s_gpu_blend_attachment &p = o.blend[i];
        if (!all && memcmp(&b, &p, sizeof(b)) == 0)
            continue;
        if (b.enable) {
            g_gl.glEnablei(GL_BLEND, i);
            g_gl.glBlendFuncSeparatei(i, gl_blend_factor(b.src_color), gl_blend_factor(b.dst_color),
                                      gl_blend_factor(b.src_alpha), gl_blend_factor(b.dst_alpha));
            g_gl.glBlendEquationSeparatei(i, gl_blend_op(b.color_op), gl_blend_op(b.alpha_op));
        } else {
            g_gl.glDisablei(GL_BLEND, i);
        }
        g_gl.glColorMaski(i, (b.write_mask & GPU_COLOR_WRITE_R) != 0, (b.write_mask & GPU_COLOR_WRITE_G) != 0,
                          (b.write_mask & GPU_COLOR_WRITE_B) != 0, (b.write_mask & GPU_COLOR_WRITE_A) != 0);
    }
    if (all || memcmp(o.blend_constants, n.blend_constants, sizeof(n.blend_constants)) != 0)
        g_gl.glBlendColor(n.blend_constants[0], n.blend_constants[1], n.blend_constants[2], n.blend_constants[3]);
    sh.state = n;
}

// ---- frames, retirement ----

// Whether frame `serial` (frame_serial) is known done on the GPU (serials wrap).
bool frame_done(const s_gles *g, uint32_t serial)
{
    return (int32_t)(serial - g->completed_serial) <= 0;
}

void wait_fence(s_gles *g, s_frame &frame)
{
    if (frame.fence == 0)
        return;
    const double start = g->profile.level == 4 ? now_ms() : 0.0;
    for (;;) {
        const GLenum result = g_gl.glClientWaitSync(frame.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        if (result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED)
            break;
        if (result == GL_WAIT_FAILED) {
            LOG_ONCE("glClientWaitSync failed (0x%x)\n", g_gl.glGetError());
            break;
        }
    }
    g_gl.glDeleteSync(frame.fence);
    frame.fence = 0;
    if (g->profile.level == 4)
        g->profile.cpu.waits += now_ms() - start;
    if (!frame_done(g, frame.serial))
        g->completed_serial = frame.serial;
}

void free_group(s_gles *g, s_group *group)
{
    group->next = g->free_groups;
    g->free_groups = group;
}

void destroy_buffer_now(s_gles *g, s_buffer *buffer)
{
    if (buffer->name != 0)
        g_gl.glDeleteBuffers(1, &buffer->name);
    __atomic_sub_fetch(&g->buffer_bytes, (uint64_t)buffer->size, __ATOMIC_RELAXED);
    free(buffer);
}

// Lock held.
// HALO3_GLES_ASYNC_CONVERT (default on): a lightmap array's first upload (a keepable BC3 texture no kept texture
// has: a new area's, 0.1-0.4 s of ETC encoding) is not encoded on the recording thread. Its storage gets a placeholder
// at once (each block flat, the mean of its source blocks' endpoints: the light blurred to 8x8 texels), and a worker
// thread below normal priority encodes it whole; the recording thread uploads the result at a frame's end
// (finish_conversions). A job whose image is destroyed first waits for an image with the same data (take_job).
void upload_slice(const s_image *image, uint32_t level, uint32_t slice, uint32_t width, uint32_t height,
                  const void *pixels);

struct s_async_level {
    uint32_t level, first_slice, slices, width, height, row_pitch, slice_pitch; // GL level; source size and pitches
    size_t source_offset, converted_offset, converted_slice;                   // in the job's buffers
};

struct s_async_convert {
    s_image *image;          // 0 once the image is destroyed (g->lock)
    uint64_t hash;           // the source data's content_hash
    s_gpu_image_desc desc;
    s_gl_format format;
    uint8_t *source, *converted; // the frontend's data (copied); the encoded slices back to back
    uint32_t shrink;
    s_async_level levels[16];
    uint32_t level_count;
    uint32_t base_level;     // the image's GL_TEXTURE_BASE_LEVEL until its texels land (convert_levels_later)
    size_t bytes;            // (g->convert_queued_bytes)
    uint32_t state;          // 0 queued, 1 encoding, 2 done (convert_lock)
    s_async_convert *next;
};

// The job's levels encoded (the worker, or the recording thread: complete_job)
void encode_job(s_async_convert *job)
{
    for (uint32_t l = 0; l < job->level_count; l++) {
        const s_async_level &v = job->levels[l];
        const uint32_t w = v.width >> job->shrink, h = v.height >> job->shrink;
        for (uint32_t s = 0; s < v.slices; s++) {
            s_etc_rows rows = { &job->format, job->source + v.source_offset + (size_t)v.slice_pitch * s, v.row_pitch,
                                (w + 3u) / 4u, job->converted + v.converted_offset + v.converted_slice * s,
                                job->shrink };
            for (uint32_t by = 0; by < (h + 3u) / 4u; by++)
                etc_row(&rows, by);
        }
    }
    free(job->source);
    job->source = 0;
}

// A BC3 slice as ETC2 RGBA8 EAC blocks each of one colour: the mean of the 2^shrink x 2^shrink source blocks'
// endpoint midpoints (alpha and colour)
void etc_placeholder(const uint8_t *source, uint32_t row_pitch, uint32_t columns, uint32_t rows, uint32_t shrink,
                     uint8_t *out)
{
    const uint32_t k = 1u << shrink, n = k * k;
    for (uint32_t y = 0; y < rows; y++)
        for (uint32_t x = 0; x < columns; x++) {
            uint32_t sum[4] = {};
            for (uint32_t j = 0; j < k; j++)
                for (uint32_t i = 0; i < k; i++) {
                    const uint8_t *b = source + (size_t)(y * k + j) * row_pitch + (size_t)(x * k + i) * 16u;
                    const uint32_t c0 = b[8] | b[9] << 8, c1 = b[10] | b[11] << 8;
                    const uint32_t r = ((c0 >> 11) & 31u) + ((c1 >> 11) & 31u), gr = ((c0 >> 5) & 63u) + ((c1 >> 5) & 63u),
                                   bl = (c0 & 31u) + (c1 & 31u);
                    sum[0] += r * 255u / 62u;
                    sum[1] += gr * 255u / 126u;
                    sum[2] += bl * 255u / 62u;
                    sum[3] += ((uint32_t)b[0] + b[1]) / 2u;
                }
            uint32_t q5[3];
            for (uint32_t c = 0; c < 3; c++)
                q5[c] = ((sum[c] / n) * 31u + 127u) / 255u;
            uint8_t *o = out + ((size_t)y * columns + x) * 16u;
            // EAC: base the alpha, multiplier 1, table 13, every index 4 (its modifier 0); ETC1 differential, bases
            // equal, table 0, every index 0 (+2)
            etc::store_be64(o, (uint64_t)(sum[3] / n) << 56 | 1ull << 52 | 13ull << 48 | 0x924924924924ull);
            etc::store_be64(o + 8, (uint64_t)(q5[0] << 3) << 56 | (uint64_t)(q5[1] << 3) << 48 |
                                       (uint64_t)(q5[2] << 3) << 40 | 1ull << 33);
        }
}

void free_job(s_async_convert *job)
{
    free(job->source);
    free(job->converted);
    free(job);
}

void *convert_main(void *context)
{
    s_gles *g = (s_gles *)context;
    setpriority(PRIO_PROCESS, (id_t)gettid(), 10);
    pthread_mutex_lock(&g->convert_lock);
    for (;;) {
        s_async_convert *job = g->convert_jobs;
        while (job != 0 && job->state != 0)
            job = job->next;
        if (job == 0) {
            if (g->convert_quit)
                break;
            pthread_cond_wait(&g->convert_wake, &g->convert_lock);
            continue;
        }
        job->state = 1;
        pthread_mutex_unlock(&g->convert_lock);
        encode_job(job);
        pthread_mutex_lock(&g->convert_lock);
        job->state = 2;
        pthread_cond_broadcast(&g->convert_done);
    }
    pthread_mutex_unlock(&g->convert_lock);
    return 0;
}

// Whether the worker runs (started on first use)
bool convert_worker(s_gles *g)
{
    s_lock lock(&g->convert_lock);
    if (!g->convert_started)
        g->convert_started = pthread_create(&g->convert_thread, 0, convert_main, g) == 0;
    return g->convert_started;
}

// job queued for the worker behind the others (the oldest is encoded first), image's from now (image->pending)
void queue_job(s_gles *g, s_image *image, s_async_convert *job)
{
    g->convert_queued_bytes += job->bytes;
    {
        s_lock lock(&g->lock);
        job->image = image;
        image->pending = job;
    }
    s_lock lock(&g->convert_lock);
    s_async_convert **link = &g->convert_jobs;
    while (*link != 0)
        link = &(*link)->next;
    *link = job;
    pthread_cond_signal(&g->convert_wake);
}

// A keepable BC3 upload's placeholder (etc_placeholder) as image's level 0; false: no memory for it
bool upload_placeholder(s_gles *g, s_image *image, const s_gpu_image_region &r, const uint8_t *source,
                        uint32_t row_pitch, uint32_t slice_pitch, uint32_t slices)
{
    const uint32_t w = r.width >> image->shrink, h = r.height >> image->shrink;
    uint8_t *placeholder = scratch(converted_size(image->format, w, h));
    if (placeholder != 0) {
        g_gl.glBindTexture(image->target, image->name);
        for (uint32_t s = 0; s < slices; s++) {
            etc_placeholder(source + (size_t)slice_pitch * s, row_pitch, (w + 3u) / 4u, (h + 3u) / 4u, image->shrink,
                            placeholder);
            upload_slice(image, 0, s, w, h, placeholder);
        }
        g_gl.glBindTexture(image->target, 0);
        forget_active_texture(g);
    }
    scratch_done();
    return placeholder != 0;
}

// image's upload (whole: keepable) as a placeholder now and a job for the worker; false: encode it now
bool convert_later(s_gles *g, s_image *image, const s_gpu_image_region &r, const void *data, uint32_t size)
{
    const s_gl_format &f = image->format;
    if (!g->async_convert || f.bc_kind != 3 || f.block_bytes != 16 || !convert_worker(g))
        return false;
    const uint32_t row_pitch = r.row_pitch != 0 ? r.row_pitch : (r.width + 3u) / 4u * 16u;
    const uint32_t slice_pitch = r.slice_pitch != 0 ? r.slice_pitch : row_pitch * ((r.height + 3u) / 4u);
    const uint32_t slices = image->desc.array_layers;
    const size_t source_bytes = (size_t)slice_pitch * slices;
    const size_t converted_slice = converted_size(f, r.width >> image->shrink, r.height >> image->shrink);
    if ((uint64_t)r.offset + source_bytes > size)
        return false;
    s_async_convert *job = (s_async_convert *)calloc(1, sizeof(s_async_convert));
    if (job == 0)
        return false;
    job->hash = image->content_hash;
    job->desc = image->desc;
    job->format = f;
    job->shrink = image->shrink;
    job->level_count = 1;
    job->levels[0] = { 0, 0, slices, r.width, r.height, row_pitch, slice_pitch, 0, 0, converted_slice };
    job->bytes = source_bytes + converted_slice * slices;
    job->source = (uint8_t *)malloc(source_bytes);
    job->converted = (uint8_t *)malloc(converted_slice * slices);
    if (job->source != 0)
        memcpy(job->source, (const uint8_t *)data + r.offset, source_bytes);
    if (job->source == 0 || job->converted == 0 ||
        !upload_placeholder(g, image, r, job->source, row_pitch, slice_pitch, slices)) {
        free_job(job);
        return false;
    }
    image->uploaded_levels |= 1u;
    image->content_hash = 0; // (keepable once its texels are the encoded ones)
    queue_job(g, image, job);
    return true;
}

// HALO3_GLES_ASYNC_LEVELS (default on, with HALO3_GLES_ASYNC_CONVERT): a new mipmapped ETC texture's levels larger
// than 32x32 are not encoded on the recording thread (when an area or enemy type comes in, a burst of them held one
// frame 0.24 s: device fin_a frame 2724, 88 textures). They go to the worker; the upload encodes the small ones now and
// the texture samples them (GL_TEXTURE_BASE_LEVEL) until the rest lands at a frame's end (finish_conversions). An
// upload into the image before then completes the job first (complete_job). true: the job holds the levels below
// image->pending->base_level (op_image_upload skips them).
bool convert_levels_later(s_gles *g, s_image *image, const s_gpu_image_region *regions, uint32_t region_count,
                          const void *data, uint32_t size)
{
    const s_gl_format &f = image->format;
    const uint32_t k_small = 32u, k_min_blocks = 1024u; // (a 128x128 level: less is not worth a job)
    const size_t k_queued_max = 32u << 20;
    if (!g->async_convert || !g->async_levels || f.conversion != k_convert_etc || image->target == GL_TEXTURE_3D ||
        image->shrink != 0 || region_count < 2 || region_count > 16)
        return false;
    s_async_level big[16];       // (a mip chain shrinks: these are the levels above the small ones)
    const uint8_t *sources[16];
    uint32_t count = 0, base = ~0u, big_blocks = 0;
    size_t source_total = 0, converted_total = 0;
    for (uint32_t i = 0; i < region_count; i++) {
        const s_gpu_image_region &r = regions[i];
        if (r.mip_level < image->level_offset)
            continue;
        const uint32_t level = r.mip_level - image->level_offset;
        if (r.width <= k_small && r.height <= k_small) {
            base = level < base ? level : base;
            continue;
        }
        const uint32_t columns = (r.width + 3u) / 4u, rows = (r.height + 3u) / 4u;
        const uint32_t slices = r.layer_count != 0 ? r.layer_count : 1u;
        const uint32_t row_pitch = r.row_pitch != 0 ? r.row_pitch : columns * image->source_bytes;
        const uint32_t slice_pitch = r.slice_pitch != 0 ? r.slice_pitch : row_pitch * rows;
        const uint64_t span = (uint64_t)slice_pitch * (slices - 1u) + (uint64_t)row_pitch * (rows - 1u) +
                              (uint64_t)columns * image->source_bytes;
        if ((uint64_t)r.offset + span > size)
            return false; // (the upload reports it)
        const size_t converted_slice = converted_size(f, r.width, r.height);
        big[count] = { level, r.base_layer, slices, r.width, r.height, row_pitch, slice_pitch, source_total,
                       converted_total, converted_slice };
        sources[count++] = (const uint8_t *)data + r.offset;
        big_blocks += columns * rows * slices;
        source_total += (size_t)span;
        converted_total += converted_slice * slices;
    }
    if (base == ~0u || count == 0 || big_blocks < k_min_blocks ||
        g->convert_queued_bytes + source_total + converted_total > k_queued_max || !convert_worker(g))
        return false;
    s_async_convert *job = (s_async_convert *)calloc(1, sizeof(s_async_convert));
    if (job == 0)
        return false;
    job->source = (uint8_t *)malloc(source_total);
    job->converted = (uint8_t *)malloc(converted_total);
    if (job->source == 0 || job->converted == 0) {
        free_job(job);
        return false;
    }
    job->desc = image->desc;
    job->format = f;
    job->base_level = base;
    job->bytes = source_total + converted_total;
    job->level_count = count;
    for (uint32_t l = 0; l < count; l++) {
        const s_async_level &v = job->levels[l] = big[l];
        memcpy(job->source + v.source_offset, sources[l],
               (l + 1u < count ? big[l + 1u].source_offset : source_total) - v.source_offset);
        image->uploaded_levels |= 1u << ((v.level + image->level_offset) & 31u);
    }
    queue_job(g, image, job);
    return true;
}

// A job with image's data and description becomes image's (its placeholder uploaded): a destroyed image's, or a
// live one's (Halo 3 creates the new lightmap before it retires the old one: the old keeps its placeholder)
bool take_job(s_gles *g, s_image *image, const s_gpu_image_region &r, const void *data)
{
    s_async_convert *found = 0;
    {
        s_lock lock(&g->lock);
        {
            s_lock jobs(&g->convert_lock);
            for (s_async_convert *job = g->convert_jobs; job != 0 && found == 0; job = job->next)
                if (job->hash == image->content_hash && memcmp(&job->desc, &image->desc, sizeof(job->desc)) == 0 &&
                    job->format.internal == image->format.internal && job->shrink == image->shrink)
                    found = job;
        }
        if (found == 0)
            return false;
        if (found->image != 0)
            found->image->pending = 0;
        found->image = image;
        image->pending = found;
    }
    const s_async_level &v = found->levels[0];
    upload_placeholder(g, image, r, (const uint8_t *)data + r.offset, v.row_pitch, v.slice_pitch, v.slices);
    image->uploaded_levels |= 1u;
    image->content_hash = 0;
    return true;
}

void apply_job(s_gles *g, s_async_convert *job);

// The encoded jobs' texels into their images (at a frame's end, the recording thread), oldest first: up to about 4 MB
// of jobs (source and encoded bytes; at least one) a frame, the rest at the next frames' ends (all at once, a burst of
// them landed in one frame)
void finish_conversions(s_gles *g)
{
    if (__atomic_load_n(&g->convert_jobs, __ATOMIC_RELAXED) == 0)
        return;
    const size_t k_budget = 4u << 20;
    for (size_t landed = 0; landed < k_budget;) {
        s_async_convert *job = 0;
        {
            s_lock lock(&g->convert_lock);
            for (s_async_convert **link = &g->convert_jobs; *link != 0; link = &(*link)->next)
                if ((*link)->state == 2) {
                    job = *link;
                    *link = job->next;
                    break;
                }
        }
        if (job == 0)
            break;
        landed += job->bytes;
        apply_job(g, job);
    }
}

// An encoded job's texels into its image (if it still has one), the job freed
void apply_job(s_gles *g, s_async_convert *job)
{
    {
        s_lock lock(&g->lock);
        if (s_image *image = job->image) {
            g_gl.glBindTexture(image->target, image->name);
            for (uint32_t l = 0; l < job->level_count; l++) {
                const s_async_level &v = job->levels[l];
                for (uint32_t s = 0; s < v.slices; s++)
                    upload_slice(image, v.level, v.first_slice + s, v.width >> job->shrink, v.height >> job->shrink,
                                 job->converted + v.converted_offset + v.converted_slice * s);
            }
            if (job->base_level != 0)
                g_gl.glTexParameteri(image->target, GL_TEXTURE_BASE_LEVEL, 0);
            g_gl.glBindTexture(image->target, 0);
            image->pending = 0;
            image->content_hash = job->hash;
            g->async_converted++;
        }
    }
    forget_active_texture(g);
    g->convert_queued_bytes -= job->bytes;
    free_job(job);
}

// job finished now, on this thread if the worker has not started it (an upload into its image must land after it)
void complete_job(s_gles *g, s_async_convert *job)
{
    bool claim;
    {
        s_lock lock(&g->convert_lock);
        while (job->state == 1)
            pthread_cond_wait(&g->convert_done, &g->convert_lock);
        claim = job->state == 0;
        if (claim)
            job->state = 1;
    }
    if (claim)
        encode_job(job);
    {
        s_lock lock(&g->convert_lock);
        for (s_async_convert **link = &g->convert_jobs; *link != 0; link = &(*link)->next)
            if (*link == job) {
                *link = job->next;
                break;
            }
    }
    apply_job(g, job);
}

void stop_conversions(s_gles *g)
{
    pthread_mutex_lock(&g->convert_lock);
    g->convert_quit = true;
    pthread_cond_broadcast(&g->convert_wake);
    const bool started = g->convert_started;
    pthread_mutex_unlock(&g->convert_lock);
    if (started)
        pthread_join(g->convert_thread, 0);
    for (s_async_convert *job = g->convert_jobs; job != 0;) {
        s_async_convert *next = job->next;
        free_job(job);
        job = next;
    }
    g->convert_jobs = 0;
}

// HALO3_GLES_KEEP_CONVERTED (MB, default 8; 0: off): Halo 3 destroys its BSP lightmap arrays (1024x1024 BC3, 2-8
// layers) and creates them again with the same data whenever a zone set loads (at a level's start and in play): each
// new one cost 0.1-0.4 s of ETC encoding on the recording thread. A destroyed single-level ETC texture's GL texture is
// kept (oldest dropped past the budget), and a new image uploading the same data whole takes it.
uint64_t content_hash(const void *data, size_t size)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t a = 0x9e3779b97f4a7c15ull ^ size, b = 0xc2b2ae3d27d4eb4full;
    size_t i = 0;
    for (; i + 16u <= size; i += 16u) { // (two lanes: the multiplies overlap)
        uint64_t x, y;
        memcpy(&x, p + i, 8);
        memcpy(&y, p + i + 8, 8);
        a = (a ^ x) * 0x100000001b3ull;
        b = (b ^ y) * 0xff51afd7ed558ccdull;
    }
    for (; i < size; i++)
        a = (a ^ p[i]) * 0x100000001b3ull;
    const uint64_t h = a ^ (b * 0x9e3779b97f4a7c15ull) ^ (b >> 29);
    return h != 0 ? h : 1u;
}

// An upload that defines the whole of a single-level ETC texture: its GL texture can be kept and taken
bool keepable(const s_gles *g, const s_image *image, const s_gpu_image_region *regions, uint32_t region_count,
              uint32_t size)
{
    const s_gpu_image_desc &d = image->desc;
    const s_gpu_image_region &r = regions[0];
    return g->keep_converted_bytes != 0 && image->format.conversion == k_convert_etc && d.mip_levels == 1 &&
           image->target != GL_TEXTURE_3D && region_count == 1 && r.mip_level == 0 && r.base_layer == 0 &&
           (r.layer_count != 0 ? r.layer_count : 1u) == d.array_layers && r.width == d.width && r.height == d.height &&
           size >= (256u << 10);
}

// A live image with image's data (content_hash), description and encoded texels: copied on the GPU into image's
// storage (Halo 3 creates the new lightmap before it retires the old one)
bool copy_twin(s_gles *g, s_image *image)
{
    s_lock lock(&g->lock);
    for (const s_image *twin = g->images; twin != 0; twin = twin->next) {
        if (twin == image || twin->content_hash != image->content_hash || twin->pending != 0 || !twin->allocated ||
            memcmp(&twin->desc, &image->desc, sizeof(twin->desc)) != 0 || twin->format.internal != image->format.internal ||
            twin->shrink != image->shrink || twin->level_offset != image->level_offset)
            continue;
        const s_gpu_image_desc &d = image->desc;
        g_gl.glCopyImageSubData(twin->name, twin->target, 0, 0, 0, 0, image->name, image->target, 0, 0, 0, 0,
                                (GLsizei)(d.width >> image->shrink), (GLsizei)(d.height >> image->shrink),
                                (GLsizei)(image->target == GL_TEXTURE_3D ? d.depth : d.array_layers));
        image->uploaded_levels |= 1u;
        g->kept_reused++;
        return true;
    }
    return false;
}

// A kept texture of image's data (content_hash) and description becomes its storage
bool take_kept(s_gles *g, s_image *image, uint32_t offset)
{
    s_lock lock(&g->lock);
    for (uint32_t i = 0; i < g->kept.count; i++) {
        const s_kept_texture k = g->kept.items[i];
        if (k.hash != image->content_hash || memcmp(&k.desc, &image->desc, sizeof(k.desc)) != 0 ||
            k.internal != image->format.internal || k.shrink != image->shrink || k.level_offset != offset)
            continue;
        memmove(&g->kept.items[i], &g->kept.items[i + 1], (g->kept.count - i - 1u) * sizeof(s_kept_texture));
        g->kept.count--;
        g->kept_bytes -= k.bytes;
        g->kept_reused++;
        g_gl.glDeleteTextures(1, &image->name);
        image->name = k.name;
        memcpy(image->bound_swizzle, k.swizzle, sizeof(k.swizzle));
        image->level_offset = k.level_offset;
        image->allocated = 1;
        image->bytes = k.bytes;
        image->level0_bytes = k.level0_bytes;
        image->bc_bytes = k.bc_bytes;
        image->uploaded_levels = 1u;
        return true;
    }
    return false;
}

// image's GL texture kept (lock held): false when it does not fit the budget
bool keep_texture(s_gles *g, const s_image *image)
{
    if (image->bytes > g->keep_converted_bytes)
        return false;
    uint32_t dropped = 0;
    while (dropped < g->kept.count && g->kept_bytes + image->bytes > g->keep_converted_bytes) {
        g_gl.glDeleteTextures(1, &g->kept.items[dropped].name);
        g->kept_bytes -= g->kept.items[dropped].bytes;
        dropped++;
    }
    memmove(g->kept.items, g->kept.items + dropped, (g->kept.count - dropped) * sizeof(s_kept_texture));
    g->kept.count -= dropped;
    s_kept_texture *k = g->kept.push();
    if (k == 0)
        return false;
    k->hash = image->content_hash;
    k->desc = image->desc;
    k->internal = image->format.internal;
    k->shrink = image->shrink;
    k->level_offset = image->level_offset;
    k->name = image->name;
    memcpy(k->swizzle, image->bound_swizzle, sizeof(k->swizzle));
    k->bytes = image->bytes;
    k->level0_bytes = image->level0_bytes;
    k->bc_bytes = image->bc_bytes;
    g->kept_bytes += image->bytes;
    return true;
}

void destroy_image_now(s_gles *g, s_image *image)
{
    if (image->pending != 0)
        image->pending->image = 0; // (the job waits for an image with its data: take_job)
    if (image->renames != 0) {
        for (uint32_t i = 0; i < image->rename_count; i++) {
            s_rename &r = image->renames[i];
            if (i != image->rename_current) {
                g_gl.glDeleteTextures(1, &r.name);
                if (uint64_t *dead = g->dead_images.push())
                    *dead = r.serial;
            }
        }
        free(image->renames);
    }
    if (image->name != 0 && image->content_hash != 0 && image->renames == 0 && keep_texture(g, image))
        image->name = 0;
    if (image->name != 0)
        g_gl.glDeleteTextures(1, &image->name);
    if (image->prev != 0)
        image->prev->next = image->next;
    else if (g->images == image)
        g->images = image->next;
    if (image->next != 0)
        image->next->prev = image->prev;
    if (uint64_t *dead = g->dead_images.push())
        *dead = image->serial;
    free(image);
}

// Retired objects whose frames are done (lock held).
void collect_retired(s_gles *g)
{
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g->retired.count; i++) {
        s_retired &r = g->retired.items[i];
        if (!frame_done(g, r.serial)) {
            g->retired.items[kept++] = r;
            continue;
        }
        if (r.buffer != 0)
            destroy_buffer_now(g, r.buffer);
        if (r.image != 0)
            destroy_image_now(g, r.image);
        if (r.group != 0)
            free_group(g, r.group);
    }
    g->retired.count = kept;
}

void retire(s_gles *g, s_buffer *buffer, s_image *image, s_group *group)
{
    s_lock lock(&g->lock);
    s_retired *r = g->retired.push();
    if (r == 0)
        return;
    r->serial = g->frame_serial + 1u; // the frame recording now, and one more for a record queue behind it
    r->buffer = buffer;
    r->image = image;
    r->group = group;
}

// ---- operations: backend ----

void op_destroy(s_gpu_backend *gpu);

gpu_result op_wait_idle(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (!gl_enter(g))
        return k_gpu_error;
    if (!gles_thread_deferred())
        gles_thread_drain(); // (HALO3_GLES_THREAD: other threads' wait; nothing before it starts)
    if (on_cmd_thread(g)) {
        g_gl.glFinish();
        s_lock lock(&g->lock);
        for (uint32_t i = 0; i < g->frames_in_flight; i++)
            wait_fence(g, g->frames[i]);
        return k_gpu_ok;
    }
    s_lock lock(&g->lock);
    for (uint32_t i = 0; i < g->frames_in_flight; i++)
        if (i != g->frame_slot || !g->recording)
            wait_fence(g, g->frames[i]);
    return k_gpu_ok;
}

gpu_result op_get_pipeline_cache(s_gpu_backend *, void *, size_t *size)
{
    *size = 0;
    return k_gpu_ok;
}

uint32_t op_pipelines_created(const s_gpu_backend *gpu) { return self_of(gpu)->pipelines_created; }
uint32_t op_frame_index(const s_gpu_backend *gpu) { return self_of(gpu)->frame_slot; }
uint32_t op_view_epoch(const s_gpu_backend *gpu) { return self_of(gpu)->view_epoch; }

void op_get_stats(const s_gpu_backend *, s_gpu_stats *out)
{
    memset(out, 0, sizeof(*out));
    out->gpu_frame_ms = -1.0f;
}

int op_rendering(const s_gpu_backend *gpu, uint32_t *out_width, uint32_t *out_height)
{
    const s_gles *g = self_of(gpu);
    if (out_width != 0)
        *out_width = g->rendering_width;
    if (out_height != 0)
        *out_height = g->rendering_height;
    return g->rendering != 0;
}

int op_occlusion_active(const s_gpu_backend *gpu) { return self_of(gpu)->occlusion_active != 0; }
void op_set_checkpoint_describe(s_gpu_backend *, gpu_checkpoint_describe_function, void *) {}

// "Storage" images are the helper passes' destinations, which they render to: any color-renderable format.
uint32_t op_format_storage(s_gpu_backend *gpu, uint32_t format)
{
    const s_gl_format f = gl_format(format, self_of(gpu)->norm16);
    if (f.internal == 0 || f.cls == k_class_depth || is_bc(f.conversion) || f.conversion == k_convert_zero)
        return 0;
    switch (f.internal) {
    case GL_RGBA8_SNORM: case GL_RG8_SNORM: case GL_R8_SNORM: case GL_RGB32F: case GL_RGB32UI: case GL_RGB32I:
    case GL_RGBA16_SNORM_EXT: case GL_RG16_SNORM_EXT: case GL_R16_SNORM_EXT:
        return 0; // not color-renderable in GLES
    default: return 1;
    }
}

uint32_t op_format_blendable_filterable(s_gpu_backend *gpu, uint32_t format)
{
    const s_gl_format f = gl_format(format, self_of(gpu)->norm16);
    if (f.internal == 0 || f.cls != k_class_float)
        return 0;
    return f.type != GL_FLOAT; // 32-bit floats: neither (no OES_texture_float_linear / EXT_float_blend assumed)
}

// ---- operations: buffers ----

void allocator_report(s_gles *g);

void clear_gl_errors()
{
    while (g_gl.glGetError() != GL_NO_ERROR) {
    }
}

// GPU-memory buffer storage for op_buffer_create (run here, or posted to HALO3_GLES_THREAD's GL thread: no wait)
struct s_buffer_call {
    GLuint name, size;
    GLenum error;
    bool posted; // a failure is logged here
};

void run_buffer_storage(void *p)
{
    s_buffer_call &c = *(s_buffer_call *)p;
    g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, c.name);
    clear_gl_errors();
    g_gl.glBufferStorageEXT(GL_COPY_WRITE_BUFFER, c.size, 0, GL_DYNAMIC_STORAGE_BIT_EXT | GL_MAP_READ_BIT);
    c.error = g_gl.glGetError();
    g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    if (c.error != GL_NO_ERROR && c.posted)
        log_text("buffer of %u bytes failed on the GL thread: 0x%x\n", c.size, c.error);
}

s_gpu_buffer *op_buffer_create(s_gpu_backend *gpu, uint32_t size, uint32_t usage, uint32_t memory_usage)
{
    s_gles *g = self_of(gpu);
    if (g->allocator_reports)
        allocator_report(g);
    if (!gl_enter(g))
        return 0;
    s_buffer *b = (s_buffer *)calloc(1, sizeof(s_buffer));
    if (b == 0)
        return 0;
    b->size = size != 0 ? size : 4u;
    b->usage = usage;
    b->memory = memory_usage;
    b->serial = __atomic_add_fetch(&g->object_serial, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->buffer_bytes, (uint64_t)b->size, __ATOMIC_RELAXED);
    g_gl.glGenBuffers(1, &b->name);
    GLenum error = GL_NO_ERROR;
    // GPU memory: no result to wait for (posted to HALO3_GLES_THREAD's GL thread, which logs a failure); mapped memory:
    // one wait for the GL thread, for the mapping
    s_buffer_call call = { b->name, b->size, GL_NO_ERROR, gles_thread_deferred() };
    auto storage = [&] {
        g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, b->name);
        clear_gl_errors();
        if (memory_usage == k_gpu_memory_gpu) {
            g_gl.glBufferData(GL_COPY_WRITE_BUFFER, b->size, 0, GL_DYNAMIC_DRAW);
        } else {
            b->flush_explicit = memory_usage == k_gpu_memory_upload && g->experiment == k_experiment_noncoherent;
            const GLbitfield access = (memory_usage == k_gpu_memory_upload ? GL_MAP_WRITE_BIT : GL_MAP_READ_BIT) |
                                      GL_MAP_PERSISTENT_BIT_EXT | (b->flush_explicit ? 0u : GL_MAP_COHERENT_BIT_EXT);
            g_gl.glBufferStorageEXT(GL_COPY_WRITE_BUFFER, b->size, 0,
                                    access | GL_DYNAMIC_STORAGE_BIT_EXT |
                                        (memory_usage == k_gpu_memory_readback ? GL_CLIENT_STORAGE_BIT_EXT : 0));
            b->mapped = (uint8_t *)g_gl.glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, b->size,
                                                         access | (b->flush_explicit ? GL_MAP_FLUSH_EXPLICIT_BIT : 0u));
        }
        error = g_gl.glGetError();
        g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    };
    if (memory_usage == k_gpu_memory_gpu && g->buffer_storage) {
        gles_thread_post(run_buffer_storage, &call, sizeof(call));
        error = call.error;
    } else {
        gles_thread_run(storage);
    }
    if (error != GL_NO_ERROR || (memory_usage != k_gpu_memory_gpu && b->mapped == 0)) {
        log_text("buffer of %u bytes (memory %u) failed: 0x%x\n", size, memory_usage, error);
        destroy_buffer_now(g, b);
        return 0;
    }
    sync_worker(g);
    return (s_gpu_buffer *)b;
}

void op_buffer_destroy(s_gpu_backend *gpu, s_gpu_buffer *buffer)
{
    if (buffer == 0 || !gl_enter(self_of(gpu)))
        return;
    destroy_buffer_now(self_of(gpu), buffer_of(buffer));
}

void op_buffer_retire(s_gpu_backend *gpu, s_gpu_buffer *buffer)
{
    if (buffer != 0)
        retire(self_of(gpu), buffer_of(buffer), 0, 0);
}

void *op_buffer_mapped(const s_gpu_backend *, const s_gpu_buffer *buffer)
{
    return buffer != 0 ? buffer_of(buffer)->mapped : 0;
}

void op_buffer_invalidate(s_gpu_backend *, s_gpu_buffer *) {} // coherent mappings

gpu_result op_buffer_download(s_gpu_backend *gpu, s_gpu_buffer *buffer, uint32_t offset, void *data, uint32_t size)
{
    s_buffer *b = buffer_of(buffer);
    if (b->mapped != 0) {
        memcpy(data, b->mapped + offset, size);
        return k_gpu_ok;
    }
    if (!gl_enter(self_of(gpu)))
        return k_gpu_error;
    g_gl.glBindBuffer(GL_COPY_READ_BUFFER, b->name);
    const void *mapped = g_gl.glMapBufferRange(GL_COPY_READ_BUFFER, offset, size, GL_MAP_READ_BIT);
    if (mapped != 0) {
        memcpy(data, mapped, size);
        g_gl.glUnmapBuffer(GL_COPY_READ_BUFFER);
    }
    g_gl.glBindBuffer(GL_COPY_READ_BUFFER, 0);
    return mapped != 0 ? k_gpu_ok : k_gpu_error;
}

gpu_result op_buffer_upload(s_gpu_backend *gpu, s_gpu_buffer *buffer, uint32_t offset, const void *data, uint32_t size)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "buffer upload (recording thread)");
    s_buffer *b = buffer_of(buffer);
    if (b->mapped != 0) {
        memcpy(b->mapped + offset, data, size);
        return k_gpu_ok;
    }
    if (!gl_enter(g))
        return k_gpu_error;
    g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, b->name);
    g_gl.glBufferSubData(GL_COPY_WRITE_BUFFER, offset, size, data);
    g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    sync_worker(g);
    return k_gpu_ok;
}

void op_buffer_device_address(const s_gpu_backend *, const s_gpu_buffer *, uint32_t *out_lo, uint32_t *out_hi)
{
    *out_lo = 0;
    *out_hi = 0;
}

// ---- operations: images, samplers ----

void view_swizzle(uint32_t swizzle, bool swap_rb, GLint out[4])
{
    static const GLint k_channel[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
    for (uint32_t c = 0; c < 4; c++) {
        GLint v;
        switch ((swizzle >> (8u * c)) & 0xffu) {
        case k_gpu_swizzle_zero: v = GL_ZERO; break;
        case k_gpu_swizzle_one: v = GL_ONE; break;
        case k_gpu_swizzle_r: v = GL_RED; break;
        case k_gpu_swizzle_g: v = GL_GREEN; break;
        case k_gpu_swizzle_b: v = GL_BLUE; break;
        case k_gpu_swizzle_a: v = GL_ALPHA; break;
        default: v = k_channel[c]; break;
        }
        if (swap_rb && v == GL_RED)
            v = GL_BLUE;
        else if (swap_rb && v == GL_BLUE)
            v = GL_RED;
        out[c] = v;
    }
}

void init_view(s_image *image, s_view *view, uint32_t swizzle)
{
    view->image = image;
    view->target = image->target;
    view_swizzle(swizzle, image->format.swap_rb != 0, view->swizzle);
}

// The memory the kernel could give us now, in MB (MemAvailable), or 0 when it cannot be read.
uint32_t memory_available_mb()
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (f == 0)
        return 0;
    char line[128];
    unsigned long kb = 0;
    while (fgets(line, sizeof(line), f) != 0)
        if (sscanf(line, "MemAvailable: %lu kB", &kb) == 1)
            break;
    fclose(f);
    return (uint32_t)(kb / 1024);
}

// A new texture's size cap (HALO3_GLES_TEXTURE_MAX): fixed, or (=auto) by the memory available when it loads - the
// texture size costs no frame time on the Mali-G31, only memory (512 in the jungle left 218 MB; 256 in The
// Covenant 73 MB, 128 there 90): 512 while more than 450 MB are free, 256 above 250 MB, else 128 (350 / 200 left
// both levels ~60 MB at their low point). Looked up every
// 32 textures (a level loads thousands). auto256 (every 16): 256 while more than HALO3_GLES_TEXTURE_AUTO_MB are free
// (100; at 256 throughout, EmulationStation resident, the jungle's low point was 182 MB and The Covenant's 44), else
// 128 - from a menu launch, 160 had cut the whole jungle to 128 at 146 MB.
extern "C" uint32_t g_texture_cap_hint; // (vulkan_device.cpp: the levels above it are not converted)

uint32_t texture_cap(s_gles *g)
{
    if (!g->texture_max_auto) {
        __atomic_store_n(&g_texture_cap_hint, g->texture_max, __ATOMIC_RELAXED);
        return g->texture_max;
    }
    const uint32_t stride = g->texture_max_auto == 2 ? 16u : 32u;
    if (g->texture_cap_checks++ % stride == 0) {
        const uint32_t available = memory_available_mb();
        uint32_t cap;
        if (g->texture_max_auto == 2)
            cap = available == 0 ? 256u : available > g->texture_auto_mb ? 256u : 128u;
        else
            cap = available == 0 ? 256u : available > 450 ? 512u : available > 250 ? 256u : 128u;
        if (cap != g->texture_cap_now)
            log_text("textures: at most %u texels a side from now (%u MB available)\n", cap, available);
        g->texture_cap_now = cap;
        __atomic_store_n(&g_texture_cap_hint, cap, __ATOMIC_RELAXED);
    }
    return g->texture_cap_now;
}

// glTexStorage for allocate_storage (run here, or posted to HALO3_GLES_THREAD's GL thread: no wait)
struct s_storage_call {
    GLenum target, internal;
    GLuint name;
    GLsizei levels, width, height, depth; // depth: a 3D texture's, or a 2D array's layers
    GLenum error;
    bool posted;                          // a failure is logged here
};

void run_storage(void *p)
{
    s_storage_call &c = *(s_storage_call *)p;
    clear_gl_errors();
    g_gl.glBindTexture(c.target, c.name);
    if (c.target == GL_TEXTURE_3D || c.target == GL_TEXTURE_2D_ARRAY)
        g_gl.glTexStorage3D(c.target, c.levels, c.internal, c.width, c.height, c.depth);
    else
        g_gl.glTexStorage2D(c.target, c.levels, c.internal, c.width, c.height);
    c.error = g_gl.glGetError();
    g_gl.glBindTexture(c.target, 0);
    if (c.error != GL_NO_ERROR && c.posted)
        log_text("image %dx%dx%d (internal format 0x%x, %d levels) failed on the GL thread: 0x%x\n", c.width, c.height,
                 c.depth, c.internal, c.levels, c.error);
}

// The image's GL storage from level `offset` of its description down (the levels above it are never stored: a texture
// whose top level the game did not load, or above HALO3_GLES_TEXTURE_MAX). false when GL refuses it (logged).
bool allocate_storage(s_gles *g, s_image *image, uint32_t offset)
{
    const s_gpu_image_desc &d = image->desc;
    const s_gl_format &f = image->format;
    if (offset >= d.mip_levels)
        offset = d.mip_levels - 1u;
    const uint32_t size_shift = offset + image->shrink;
    const GLsizei w = (GLsizei)(d.width >> size_shift != 0 ? d.width >> size_shift : 1u);
    const GLsizei h = (GLsizei)(d.height >> size_shift != 0 ? d.height >> size_shift : 1u);
    const GLsizei depth = (GLsizei)(d.depth >> offset != 0 ? d.depth >> offset : 1u);
    const GLsizei levels = (GLsizei)(d.mip_levels - offset);
    // (with HALO3_GLES_THREAD, queued: its error is logged by the GL thread, where a wait for it would stall this
    // thread until the GL thread ran everything queued, up to a frame)
    s_storage_call call = { image->target, f.internal, image->name, levels, w, h,
                            image->target == GL_TEXTURE_2D_ARRAY ? (GLsizei)d.array_layers : depth,
                            GL_NO_ERROR, gles_thread_deferred() };
    gles_thread_post(run_storage, &call, sizeof(call));
    const GLenum error = call.error; // (posted: the GL thread logs it)
    forget_active_texture(g);
    if (error != GL_NO_ERROR) {
        log_text("image %ux%ux%u %s (%u levels from %u, %u layers) failed: 0x%x\n", d.width, d.height, d.depth,
                 gpu_format_name(d.format), d.mip_levels, offset, d.array_layers, error);
        return false;
    }
    image->level_offset = offset;
    image->allocated = 1;
    for (uint32_t level = offset; level < d.mip_levels; level++) {
        const uint32_t ls = level + image->shrink;
        const uint64_t lw = d.width >> ls != 0 ? d.width >> ls : 1u, lh = d.height >> ls != 0 ? d.height >> ls : 1u;
        const uint64_t z = image->target == GL_TEXTURE_3D ? (d.depth >> level != 0 ? d.depth >> level : 1u) : d.array_layers;
        const uint64_t bytes = (f.block_bytes != 0 ? (lw + 3u) / 4u * ((lh + 3u) / 4u) * f.block_bytes : lw * lh * f.bytes) * z;
        image->bytes += bytes;
        if (level == 0)
            image->level0_bytes = bytes;
        if (is_bc(f.conversion))
            image->bc_bytes += (lw + 3u) / 4u * ((lh + 3u) / 4u) * z * image->source_bytes;
    }
    return true;
}

// Storage for an image used before anything was uploaded (sampled, copied, rendered to): all its levels.
bool ensure_storage(s_gles *g, s_image *image)
{
    return image->allocated || allocate_storage(g, image, 0);
}

s_gpu_image *op_image_create(s_gpu_backend *gpu, const s_gpu_image_desc *desc)
{
    s_gles *g = self_of(gpu);
    const s_gl_format f = gl_format(desc->format, g->norm16, g->etc2 && desc->view_type != k_gpu_view_3d);
    if (f.internal == 0) {
        log_text("image format %s has no GL format\n", gpu_format_name(desc->format));
        return 0;
    }
    if (!gl_enter(g))
        return 0;
    s_image *image = (s_image *)calloc(1, sizeof(s_image));
    if (image == 0)
        return 0;
    image->desc = *desc;
    if (image->desc.depth == 0)
        image->desc.depth = 1;
    if (image->desc.mip_levels == 0)
        image->desc.mip_levels = 1;
    if (image->desc.array_layers == 0)
        image->desc.array_layers = 1;
    if (image->desc.usage == 0)
        image->desc.usage = k_gpu_image_sampled | k_gpu_image_transfer_dst;
    image->format = f;
    uint32_t bw = 1, bh = 1, bytes = 0;
    gpu_format_block_info(desc->format, &bw, &bh, &bytes);
    image->source_bytes = bytes;
    image->block_size = bw != 0 ? bw : 1u;
    switch (desc->view_type) {
    case k_gpu_view_3d: image->target = GL_TEXTURE_3D; break;
    case k_gpu_view_cube: image->target = GL_TEXTURE_CUBE_MAP; break;
    case k_gpu_view_2d_array: image->target = GL_TEXTURE_2D_ARRAY; break;
    default: image->target = image->desc.array_layers > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D; break;
    }
    image->serial = __atomic_add_fetch(&g->object_serial, 1u, __ATOMIC_RELAXED);
    g_gl.glGenTextures(1, &image->name);
    // a texture (sampled, filled by uploads) gets its storage at its first upload, which says which levels it has
    const bool texture = (image->desc.usage & ~(uint32_t)(k_gpu_image_sampled | k_gpu_image_transfer_dst)) == 0;
    if (!texture && !allocate_storage(g, image, 0)) {
        g_gl.glDeleteTextures(1, &image->name);
        free(image);
        return 0;
    }
    image->needs_clear = !texture; // (the recording thread clears it before its first pass: clear_new_target)
    image->bound_swizzle[0] = GL_RED;
    image->bound_swizzle[1] = GL_GREEN;
    image->bound_swizzle[2] = GL_BLUE;
    image->bound_swizzle[3] = GL_ALPHA;
    init_view(image, &image->own, desc->swizzle);
    init_view(image, &image->sampled, desc->swizzle);
    init_view(image, &image->array, desc->swizzle);
    {
        s_lock lock(&g->lock);
        image->next = g->images;
        if (g->images != 0)
            g->images->prev = image;
        g->images = image;
    }
    sync_worker(g);
    return (s_gpu_image *)image;
}

void op_image_destroy(s_gpu_backend *gpu, s_gpu_image *image)
{
    s_gles *g = self_of(gpu);
    if (image == 0 || !gl_enter(g))
        return;
    if (g->pending_gamma.valid && (g->pending_gamma.source == image_of(image) || g->pending_gamma.destination == image_of(image)))
        g->pending_gamma.valid = false;
    s_lock lock(&g->lock);
    g->view_epoch++;
    destroy_image_now(g, image_of(image));
}

void op_image_retire(s_gpu_backend *gpu, s_gpu_image *image)
{
    s_gles *g = self_of(gpu);
    if (image == 0)
        return;
    if (g->pending_gamma.valid && (g->pending_gamma.source == image_of(image) || g->pending_gamma.destination == image_of(image)))
        g->pending_gamma.valid = false;
    {
        s_lock lock(&g->lock);
        g->view_epoch++;
    }
    retire(g, 0, image_of(image), 0);
}

void op_image_get_desc(const s_gpu_backend *, const s_gpu_image *image, s_gpu_image_desc *out)
{
    *out = image_of(image)->desc;
}

gpu_view op_image_view(const s_gpu_backend *, const s_gpu_image *image)
{
    return (gpu_view)&image_of(image)->own;
}

gpu_view op_image_sampled_view(const s_gpu_backend *, const s_gpu_image *image)
{
    return (gpu_view)&image_of(image)->sampled;
}

gpu_view op_image_array_view(s_gpu_backend *, s_gpu_image *image)
{
    s_image *i = image_of(image);
    if (i->target == GL_TEXTURE_2D)
        LOG_ONCE("a 2D image sampled as a 2D array (tfetch3D of a stacked texture) is not drawn yet\n");
    return (gpu_view)&i->array;
}

gpu_view op_image_swizzled_view(s_gpu_backend *, s_gpu_image *image, uint32_t swizzle)
{
    s_image *i = image_of(image);
    if (!i->has_swizzled) {
        init_view(i, &i->swizzled, swizzle);
        i->has_swizzled = 1;
    }
    return (gpu_view)&i->swizzled;
}

// One w x h slice of the bound texture: a layer (a face of a cube) or a depth slice of a 3D texture.
void upload_slice(const s_image *image, uint32_t level, uint32_t slice, uint32_t width, uint32_t height,
                  const void *pixels)
{
    const s_gl_format &f = image->format;
    const GLsizei w = (GLsizei)width, h = (GLsizei)height;
    if (f.block_bytes != 0) {
        const GLsizei size = (GLsizei)(((width + 3u) / 4u) * ((height + 3u) / 4u) * f.block_bytes);
        if (image->target == GL_TEXTURE_2D || image->target == GL_TEXTURE_CUBE_MAP)
            g_gl.glCompressedTexSubImage2D(image->target == GL_TEXTURE_2D ? GL_TEXTURE_2D : GL_TEXTURE_CUBE_MAP_POSITIVE_X + slice,
                                           (GLint)level, 0, 0, w, h, f.internal, size, pixels);
        else
            g_gl.glCompressedTexSubImage3D(image->target, (GLint)level, 0, 0, (GLint)slice, w, h, 1, f.internal, size,
                                           pixels);
        return;
    }
    switch (image->target) {
    case GL_TEXTURE_2D:
        g_gl.glTexSubImage2D(GL_TEXTURE_2D, (GLint)level, 0, 0, w, h, f.format, f.type, pixels);
        break;
    case GL_TEXTURE_CUBE_MAP:
        g_gl.glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + slice, (GLint)level, 0, 0, w, h, f.format, f.type, pixels);
        break;
    default:
        g_gl.glTexSubImage3D(image->target, (GLint)level, 0, 0, (GLint)slice, w, h, 1, f.format, f.type, pixels);
        break;
    }
}

// Whether any BC1 block of the level uses its transparent texel (c0 <= c1 and index 3).
bool bc1_has_alpha(const uint8_t *blocks, uint32_t row_pitch, uint32_t columns, uint32_t rows)
{
    for (uint32_t y = 0; y < rows; y++)
        for (uint32_t x = 0; x < columns; x++) {
            const uint8_t *b = blocks + (size_t)y * row_pitch + 8u * x;
            if ((b[0] | b[1] << 8) > (b[2] | b[3] << 8))
                continue;
            const uint32_t index = (uint32_t)b[4] | (uint32_t)b[5] << 8 | (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
            for (uint32_t i = 0; i < 16; i++)
                if (((index >> (2 * i)) & 3u) == 3u)
                    return true;
        }
    return false;
}

// HALO3_GLES_SINGLE_LEVEL_MAX (default 512, 0: off): a texture without mips (the size cap drops levels, so it never
// applies) is encoded at most this large, each texel the mean of the source's (a power of two smaller). In Halo 3
// these are mostly the BSP lightmap arrays, 1024x1024 BC3 in 2-8 layers: on the handheld 0.3-1 s of ETC encoding
// at a time on the recording thread (at the level's start, and again after an idle eviction), 4x the memory.
uint32_t image_shrink(const s_gles *g, const s_image *image, const s_gpu_image_region *regions, uint32_t region_count)
{
    const s_gpu_image_desc &d = image->desc;
    if (g->single_level_max == 0 || d.mip_levels != 1 || image->format.conversion != k_convert_etc ||
        image->target == GL_TEXTURE_3D || region_count != 1 || regions[0].width != d.width ||
        regions[0].height != d.height)
        return 0;
    uint32_t shrink = 0;
    while (((d.width >> shrink) > g->single_level_max || (d.height >> shrink) > g->single_level_max) &&
           ((d.width >> (shrink + 1u)) & 3u) == 0 && ((d.height >> (shrink + 1u)) & 3u) == 0 &&
           (d.width >> (shrink + 1u)) != 0 && (d.height >> (shrink + 1u)) != 0)
        shrink++;
    return shrink;
}

gpu_result op_image_upload(s_gpu_backend *gpu, s_gpu_image *image_handle, const s_gpu_image_region *regions,
                           uint32_t region_count, const void *data, uint32_t size)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "texture upload (recording thread)");
    const double upload_start = now_ms();
    if (g->allocator_reports) {
        allocator_report(g);
        __atomic_add_fetch(&g->upload_bytes, (uint64_t)size, __ATOMIC_RELAXED);
    }
    s_image *image = image_of(image_handle);
    if (!gl_enter(g))
        return k_gpu_error;
    if (image->source_bytes == 0) {
        log_text("%s images take no uploads\n", gpu_format_name(image->desc.format));
        return k_gpu_error;
    }
    image->region[0] = image->region[1] = 0;
    const uint32_t block = image->block_size;
    if (!image->allocated) {
        const uint32_t texture_max = texture_cap(g);
        // a texture's first upload: GL level 0 is its finest uploaded level, or the first within the size cap
        uint32_t offset = 31;
        for (uint32_t i = 0; i < region_count; i++)
            if (regions[i].mip_level < offset)
                offset = regions[i].mip_level;
        const s_gpu_image_desc &d = image->desc;
        while (texture_max != 0 && offset + 1u < d.mip_levels &&
               ((d.width >> offset) > texture_max || (d.height >> offset) > texture_max))
            offset++;
        // opaque BC1 (no block uses its transparent texel) as ETC2 (RGB8 / SRGB8) or RGB565 (half of RGBA8)
        const bool bc1_srgb = image->format.internal == GL_SRGB8_ALPHA8;
        if (image->format.conversion == k_convert_bc1 &&
            (image->format.internal == GL_RGBA8 || (bc1_srgb && g->etc2)) &&
            image->target != GL_TEXTURE_3D && (g->bc1_565 || g->etc2)) {
            bool alpha = false;
            for (uint32_t i = 0; i < region_count && !alpha; i++) {
                const s_gpu_image_region &r = regions[i];
                const uint32_t columns = (r.width + 3u) / 4u, rows = (r.height + 3u) / 4u;
                const uint32_t row_pitch = r.row_pitch != 0 ? r.row_pitch : columns * 8u;
                const uint32_t slices = r.layer_count != 0 ? r.layer_count : 1u;
                const uint32_t slice_pitch = r.slice_pitch != 0 ? r.slice_pitch : row_pitch * rows;
                if ((uint64_t)r.offset + (uint64_t)slice_pitch * slices > size)
                    break;
                for (uint32_t z = 0; z < slices && !alpha; z++)
                    alpha = bc1_has_alpha((const uint8_t *)data + r.offset + (size_t)slice_pitch * z, row_pitch, columns,
                                          rows);
            }
            if (!alpha && g->etc2)
                image->format = etc_format(bc1_srgb ? GL_COMPRESSED_SRGB8_ETC2 : GL_COMPRESSED_RGB8_ETC2, 8, 1);
            else if (!alpha && !bc1_srgb)
                image->format = make_format(GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2, k_class_float,
                                            k_convert_bc1_565);
        }
        image->shrink = image_shrink(g, image, regions, region_count);
        const bool keep = keepable(g, image, regions, region_count, size);
        if (keep) {
            image->content_hash = content_hash(data, size);
            if (take_kept(g, image, offset))
                return k_gpu_ok; // (its texels: the kept texture's)
        }
        if (!allocate_storage(g, image, offset))
            return k_gpu_error;
        if (keep && (copy_twin(g, image) || take_job(g, image, regions[0], data) ||
                     convert_later(g, image, regions[0], data, size)))
            return k_gpu_ok;
        if (!keep)
            convert_levels_later(g, image, regions, region_count, data, size); // (its big levels: the worker's)
    } else {
        image->content_hash = 0; // (new texels: not what was hashed)
        if (s_async_convert *job = image->pending) {
            if (job->base_level != 0) {
                complete_job(g, job); // (its levels first: this upload replaces some of them)
            } else { // (nor what is being encoded)
                s_lock lock(&g->lock);
                job->image = 0;
                image->pending = 0;
            }
        }
    }
    const s_gl_format &f = image->format;
    g_gl.glBindTexture(image->target, image->name);
    const uint32_t deferred = image->pending != 0 ? image->pending->base_level : 0u; // (convert_levels_later's)
    if (deferred != 0)
        g_gl.glTexParameteri(image->target, GL_TEXTURE_BASE_LEVEL, (GLint)deferred);
    gpu_result result = k_gpu_ok;
    for (uint32_t i = 0; i < region_count; i++) {
        const s_gpu_image_region &r = regions[i];
        if (r.mip_level < image->level_offset)
            continue; // above the stored levels
        const uint32_t level = r.mip_level - image->level_offset;
        if (level < deferred)
            continue; // (the worker's)
        const uint32_t slices = image->target == GL_TEXTURE_3D ? (r.depth != 0 ? r.depth : 1u)
                                                               : (r.layer_count != 0 ? r.layer_count : 1u);
        const uint32_t first_slice = image->target == GL_TEXTURE_3D ? 0u : r.base_layer;
        const uint32_t block_columns = (r.width + block - 1u) / block;
        const uint32_t block_rows = (r.height + block - 1u) / block;
        const uint32_t row_pitch = r.row_pitch != 0 ? r.row_pitch : block_columns * image->source_bytes;
        const uint32_t slice_pitch = r.slice_pitch != 0 ? r.slice_pitch : row_pitch * block_rows;
        if ((uint64_t)r.offset + (uint64_t)slice_pitch * (slices - 1u) + (uint64_t)row_pitch * (block_rows - 1u) +
                (uint64_t)block_columns * image->source_bytes > size) {
            LOG_ONCE("image upload region %u runs past the data: %s %ux%u level %u, %u slices, offset %u, row pitch %u, "
                     "slice pitch %u, %u bytes\n", i, gpu_format_name(image->desc.format), r.width, r.height,
                     r.mip_level, slices, r.offset, row_pitch, slice_pitch, size);
            result = k_gpu_error;
            continue;
        }
        const uint8_t *source = (const uint8_t *)data + r.offset;
        if (f.conversion == k_convert_none) {
            g_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(row_pitch / image->source_bytes));
            for (uint32_t s = 0; s < slices; s++)
                upload_slice(image, level, first_slice + s, r.width, r.height, source + (size_t)slice_pitch * s);
            g_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            image->uploaded_levels |= 1u << (r.mip_level & 31u);
            continue;
        }
        const uint32_t shrink = image->shrink;
        uint8_t *converted = scratch(converted_size(f, r.width >> shrink, r.height >> shrink));
        if (converted == 0) {
            result = k_gpu_out_of_memory;
            continue;
        }
        for (uint32_t s = 0; s < slices; s++) {
            convert_slice(f, image->source_bytes, source + (size_t)slice_pitch * s, row_pitch, r.width, r.height,
                          converted, shrink);
            upload_slice(image, level, first_slice + s, r.width >> shrink, r.height >> shrink, converted);
        }
        image->uploaded_levels |= 1u << (r.mip_level & 31u);
    }
    scratch_done();
    g_gl.glBindTexture(image->target, 0);
    forget_active_texture(g);
    sync_worker(g);
    // the uploads that hold a frame: what they are (a texture without mips is never capped)
    const double upload_ms = now_ms() - upload_start;
    if (upload_ms > 40.0) {
        const s_gpu_image_desc &d = image->desc;
        uint32_t texels = 0;
        for (uint32_t i = 0; i < region_count; i++)
            if (regions[i].mip_level >= image->level_offset)
                texels += regions[i].width * regions[i].height *
                          (regions[i].layer_count != 0 ? regions[i].layer_count : 1u) * (regions[i].depth != 0 ? regions[i].depth : 1u);
        LOG_LIMIT(300u, "slow texture upload %.1f ms: %s %ux%ux%u, %u levels (stored from %u), %u layers, %u regions, "
                  "%u kilotexels converted (shrink %u), frame %u\n", upload_ms, gpu_format_name(d.format), d.width,
                  d.height, d.depth, d.mip_levels, image->level_offset, d.array_layers, region_count, texels >> 10,
                  image->shrink, g->frame_serial);
    }
    return result;
}

GLuint make_sampler(s_gles *g, const s_gpu_sampler_desc *desc, uint32_t shift)
{
    GLuint s = 0;
    g_gl.glGenSamplers(1, &s);
    const bool linear_min = desc->min_filter == k_gpu_filter_linear;
    const bool linear_mip = desc->mipmap_mode == k_gpu_filter_linear && !g->bilinear;
    const GLint min = linear_min ? (linear_mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST)
                                 : (linear_mip ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
    g_gl.glSamplerParameteri(s, GL_TEXTURE_MIN_FILTER, min);
    g_gl.glSamplerParameteri(s, GL_TEXTURE_MAG_FILTER, desc->mag_filter == k_gpu_filter_linear ? GL_LINEAR : GL_NEAREST);
    g_gl.glSamplerParameteri(s, GL_TEXTURE_WRAP_S, gl_address(desc->address_u));
    g_gl.glSamplerParameteri(s, GL_TEXTURE_WRAP_T, gl_address(desc->address_v));
    g_gl.glSamplerParameteri(s, GL_TEXTURE_WRAP_R, gl_address(desc->address_w));
    const float min_lod = desc->min_lod - (float)shift, max_lod = desc->max_lod - (float)shift;
    g_gl.glSamplerParameterf(s, GL_TEXTURE_MIN_LOD, min_lod > 0.0f ? min_lod : 0.0f);
    g_gl.glSamplerParameterf(s, GL_TEXTURE_MAX_LOD, max_lod > 0.0f ? max_lod : 0.0f);
    if (g->anisotropy && desc->max_anisotropy > 1.0f)
        g_gl.glSamplerParameterf(s, GL_TEXTURE_MAX_ANISOTROPY_EXT,
                                 desc->max_anisotropy < g->max_anisotropy ? desc->max_anisotropy : g->max_anisotropy);
    if (desc->compare_enable) {
        g_gl.glSamplerParameteri(s, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        g_gl.glSamplerParameteri(s, GL_TEXTURE_COMPARE_FUNC, (GLint)gl_compare(desc->compare_op));
    }
    if (desc->border_color != k_gpu_border_transparent_black) {
        const float white = desc->border_color == k_gpu_border_opaque_white ? 1.0f : 0.0f;
        const float color[4] = { white, white, white, 1.0f };
        g_gl.glSamplerParameterfv(s, GL_TEXTURE_BORDER_COLOR, color);
    }
    // mip_lod_bias: GLES has no sampler LOD bias (the shaders apply the fetch constant's bias themselves)
    return s;
}

gpu_sampler op_sampler_create(s_gpu_backend *gpu, const s_gpu_sampler_desc *desc)
{
    s_gles *g = self_of(gpu);
    if (!gl_enter(g))
        return GPU_NULL_HANDLE;
    s_sampler *sampler = (s_sampler *)calloc(1, sizeof(s_sampler));
    if (sampler == 0)
        return GPU_NULL_HANDLE;
    sampler->desc = *desc;
    sampler->name = make_sampler(g, desc, 0);
    sync_worker(g);
    return (gpu_sampler)sampler;
}

// The GL sampler for a texture stored from description level `shift` (recording thread).
GLuint sampler_name(s_gles *g, const s_sampler *sampler, uint32_t shift)
{
    if (sampler == 0)
        return 0;
    if (shift == 0 || shift > k_sampler_shifts)
        return sampler->name;
    GLuint &name = ((s_sampler *)sampler)->shifted[shift - 1u];
    if (name == 0)
        name = make_sampler(g, &sampler->desc, shift);
    return name;
}

void op_sampler_destroy(s_gpu_backend *gpu, gpu_sampler handle)
{
    s_sampler *sampler = (s_sampler *)handle;
    if (sampler == 0 || !gl_enter(self_of(gpu)))
        return;
    g_gl.glDeleteSamplers(1, &sampler->name);
    for (GLuint &name : sampler->shifted)
        if (name != 0)
            g_gl.glDeleteSamplers(1, &name);
    free(sampler);
    __atomic_add_fetch(&self_of(gpu)->sampler_epoch, 1u, __ATOMIC_RELAXED);
}

// ---- shaders and programs ----

// A version 5 module: its GLSL ES text and record (a SPIR-V pack under HALO3_GLES_SPIRV: none, and the draws of its
// pipelines are skipped).
bool parse_module(s_gles *g, s_shader_pack *pack, uint32_t module_index, s_shader *shader)
{
    if (g->spirv_test)
        return true;
    const s_shader_pack_file_glsl_module *record = 0;
    const s_shader_pack_file_glsl_unit *units = 0;
    if (!shader_pack_glsl_module(pack, module_index, &record, &units)) {
        log_text("pack module %u has no GLSL record (not a version 5 pack)\n", module_index);
        return false;
    }
    shader->pack = pack;
    shader->record = *record;
    shader->units = units;
    return true;
}

gpu_shader op_pack_shader_module(s_gpu_backend *, s_shader_pack *, uint32_t, const char **out_entry_point)
{
    LOG_ONCE("version 2 shader packs are not drawn with GLES\n");
    if (out_entry_point != 0)
        *out_entry_point = "main";
    return GPU_NULL_HANDLE;
}

void open_program_list(s_gles *g, s_shader_pack *pack);
void warm_programs(s_gles *g, s_shader_pack *pack);

// Mark pixel shaders that read the PWL-encoded bloom source under HALO3_PWL_SHARE=1 so HALO3_GLES_NO_SHADER_DEGAMMA=2
// leaves their xe_pwl_gamma_to_linear intact while stripping it from all other post-processing and HUD shaders.
void scan_pwl_reader_modules(s_gles *g, const s_shader_pack *pack)
{
    static const uint64_t k_bloom_source_hashes[] = {
        0x83ec0290ab022a49ull, // downsample_4x4_block_bloom
        0xa945c48bb5adbdebull, // downsample_4x4_block_bloom_ldr
        0x0de450ad5af8375eull, // downsample_4x4_block_bloom_new
        0xbf6ee020b145648bull, // downsample_4x4_bloom_dof
        0xdb060fc39e894a91ull, // downsample_4x4_gaussian_bloom
        0xc2e5a82fbc712e50ull, // downsample_4x4_gaussian_bloom_ldr
        0xc839beb76d0d4afcull, // downsize_2x_to_bloom
    };
    memset(g->pwl_reader_modules, 0, sizeof(g->pwl_reader_modules));
    for (uint64_t h : k_bloom_source_hashes) {
        s_shader_pack_xenos x = {};
        if (shader_pack_find_xenos(pack, k_shader_pack_stage_pixel, (uint32_t)h, (uint32_t)(h >> 32), &x) &&
            x.module_index < k_module_bits)
            g->pwl_reader_modules[x.module_index >> 3] |= (uint8_t)(1u << (x.module_index & 7));
    }
}

gpu_shader op_pack_xenos_module(s_gpu_backend *gpu, s_shader_pack *pack, uint32_t module_index)
{
    s_gles *g = self_of(gpu);
    if (g->modules == 0) {
        g->module_count = shader_pack_module_count(pack);
        g->modules = (s_shader **)calloc(g->module_count != 0 ? g->module_count : 1u, sizeof(s_shader *));
        if (g->modules == 0)
            return GPU_NULL_HANDLE;
        scan_pwl_reader_modules(g, pack);
        open_program_list(g, pack);
        warm_programs(g, pack);
    }
    if (module_index >= g->module_count)
        return GPU_NULL_HANDLE;
    if (g->modules[module_index] != 0)
        return (gpu_shader)g->modules[module_index];
    s_shader *shader = (s_shader *)calloc(1, sizeof(s_shader));
    if (shader == 0)
        return GPU_NULL_HANDLE;
    shader->module_index = module_index;
    if (!parse_module(g, pack, module_index, shader)) {
        free(shader);
        return GPU_NULL_HANDLE;
    }
    g->modules[module_index] = shader;
    return (gpu_shader)shader;
}

void free_program(s_program *program)
{
    if (program->name != 0)
        g_gl.glDeleteProgram(program->name);
    free(program->spec);
    free(program);
}

void op_pack_release(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    s_lock lock(&g->lock);
    for (uint32_t i = 0; i < g->module_count; i++)
        free(g->modules[i]);
    free(g->modules);
    g->modules = 0;
    g->module_count = 0;
    // programs stay: pipelines made from them may outlive the pack (their shaders are not read again)
}

s_gpu_pipeline *op_pack_graphics_pipeline(s_gpu_backend *, s_shader_pack *, uint32_t, uint32_t,
                                          const s_xenos_vertex_declaration *, const s_gpu_graphics_state *)
{
    return 0;
}

s_gpu_pipeline *op_pack_compute_pipeline(s_gpu_backend *, s_shader_pack *, uint32_t) { return 0; }

int op_xenos_layout(s_gpu_backend *, s_shader_pack *, s_gpu_xenos_layout *out)
{
    out->layout = (gpu_pipeline_layout)k_pipeline_layout_xenos;
    out->constants = (gpu_bind_layout)k_layout_constants;
    out->textures = (gpu_bind_layout)k_layout_textures;
    return 1;
}

// Text appended to without overflow (the defines a program's shaders are compiled with).
struct s_text {
    char data[16384];
    size_t size;
    void add(const char *format, ...)
    {
        if (size >= sizeof(data) - 1)
            return;
        va_list arguments;
        va_start(arguments, format);
        const int n = vsnprintf(data + size, sizeof(data) - size, format, arguments);
        va_end(arguments);
        if (n > 0)
            size = size + (size_t)n < sizeof(data) - 1 ? size + (size_t)n : sizeof(data) - 1;
    }
};

// A shader of the backend's own text (no compile check: the link reports it).
GLuint compile_text(GLenum type, const char *text)
{
    const GLuint shader = g_gl.glCreateShader(type);
    g_gl.glShaderSource(shader, 1, &text, 0);
    g_gl.glCompileShader(shader);
    return shader;
}

// ---- the handheld renderer's lighting (HALO3_GLES_HANDHELD_LIGHTING) ----
// A lighting-pass material shader (handheld_eligible) is compiled with a small main instead of its own: the albedo from
// the G-buffer at the pixel times the light, then the game's fog, written through the lighting pass's two-target
// encoding (oC0 the colour, oC1 the colour over c0.y; c0.w and c0.z their alphas; PS bools 14 and 15 their square
// roots; then the targets' exponent biases). The light: the world materials' layered lightmap (tf12 or tf13, 3D or
// stacked) at the surface's lightmap coordinate (lightmap_coordinates: each family keeps it elsewhere); the probe-lit
// materials' SH DC terms (sh_ambient); else a neutral ambient. No normal maps, specular or environment maps: the
// simplified look the user chose for 30 fps.
const uint32_t k_handheld_revision = 17; // bump with every change to handheld_main's text (it is in the program keys)
// HALO3_GLES_SINGLE_PASS's merged programs: the albedo shader's texture units and block bindings follow the lighting
// shader's at this offset; the revision re-keys them whenever albedo_text or the merged main change
const uint32_t k_albedo_offset = 8, k_merge_revision = 1;

// Whether `fragment` samples fetch `fetch` as a texture of kind `kind`.
bool has_unit(const s_shader *fragment, uint32_t fetch, uint32_t kind)
{
    for (uint32_t i = 0; fragment != 0 && fragment->units != 0 && i < fragment->record.unit_count; i++)
        if (fragment->units[i].fetch == fetch && fragment->units[i].kind == kind)
            return true;
    return false;
}

// A lighting-pass material shader: it reads the G-buffer's albedo (fetch 10, 2D). Mode 2's test (handheld_eligible);
// EXPERIMENT=flatlight gives these a flat fragment shader (the lighting pass's cost without its pixel shading).
bool reads_gbuffer(const s_shader *fragment) { return has_unit(fragment, 10, k_shader_pack_glsl_unit_2d); }

// A fragment shader with the alpha test (its discard; a pipeline without the test drops it: k_variant_opaque).
bool has_alpha_test(const s_shader *fragment)
{
    return fragment != 0 && (fragment->record.flags & k_shader_pack_glsl_alpha_test) != 0;
}

// A lit world material: the G-buffer's albedo and normal (fetches 10 and 11, 2D) and a layered lightmap (12 or 13).
bool handheld_lightmapped(const s_shader *fragment)
{
    const uint32_t k_3d = k_shader_pack_glsl_unit_3d, k_stacked = k_shader_pack_glsl_unit_stacked;
    return reads_gbuffer(fragment) && has_unit(fragment, 11, k_shader_pack_glsl_unit_2d) &&
           (has_unit(fragment, 12, k_3d) || has_unit(fragment, 12, k_stacked) || has_unit(fragment, 13, k_3d) ||
            has_unit(fragment, 13, k_stacked));
}

// The lightmap fetch handheld_main samples for `fragment` (0: none, the probe or ambient light).
uint32_t handheld_lightmap(const s_gles *g, const s_shader *fragment)
{
    return handheld_lightmapped(fragment) ? g->handheld_lightmap : 0u;
}

// The albedo pass's attachments: colour 1 the a2b10g10r10 normal target, and a depth buffer (the G-buffer pass;
// HALO3_GLES_HANDHELD_ALBEDO and NOALBEDO).
bool albedo_targets(uint32_t color_count, uint32_t color1_format, bool depth)
{
    return color_count > 1 && color1_format == k_gpu_format_a2b10g10r10_unorm && depth;
}

// Whether a pipeline's program of `fragment` takes the handheld lighting (k_variant_handheld): mode 1 the lightmapped
// world materials, mode 2 every material template that reads the G-buffer; the pipeline must not blend either (the
// blended material effects read the G-buffer too, and written opaque they showed as pale boxes)
uint32_t handheld_inputs(s_gles *g, s_shader *fragment);

// HALO3_GLES_HANDHELD_KEEP_ENV=1: a probe-lit object material with an environment map (Covenant metal, Brute armour,
// crates, turrets) keeps its own lighting shader. Its colour is mostly the material's tinted specular and reflection
// (constants that differ per material), and the handheld lighting's albedo x light drew it navy or black where the
// original is maroon or copper.
bool keeps_own_lighting(s_gles *g, s_shader *fragment)
{
    if (!g->handheld_keep_env && g->handheld_keep_flat == 0)
        return false;
    handheld_inputs(g, fragment);
    return fragment->handheld_keep;
}

// The module's part of handheld_eligible (gles_handheld_replaces asks it for the frontend)
bool handheld_module(s_gles *g, s_shader *fragment)
{
    return handheld_lightmapped(fragment) ||
           (g->handheld_lighting >= 2 && reads_gbuffer(fragment) && module_bit(g->zero_off_modules, fragment) &&
            !keeps_own_lighting(g, fragment));
}

bool handheld_eligible(s_gles *g, s_shader *fragment, const s_gpu_graphics_state *state)
{
    if (g->handheld_lighting == 0 || fragment == 0 || state == 0 || state->blend[0].enable || state->fragcoord_offset[1] != 0)
        return false;
    return handheld_module(g, fragment);
}

// The name a module declares after `prefix` (" xe_tf10_2d_s" -> "xe_tf10_2d_s2"), or false.
bool declared_name(const char *body, const char *prefix, char *out, size_t size)
{
    const char *at = strstr(body, prefix);
    if (at == 0)
        return false;
    at++; // (the prefix starts with a space)
    size_t n = 0;
    while (n + 1 < size && ((at[n] >= 'a' && at[n] <= 'z') || (at[n] >= 'A' && at[n] <= 'Z') ||
                            (at[n] >= '0' && at[n] <= '9') || at[n] == '_'))
        out[n] = at[n], n++;
    out[n] = '\0';
    return n != 0;
}

// The module's first environment cubemap sampler ("samplerCube xe_tf1_cube_s5" -> name, fetch 1) and how many cube
// samplers it declares (two: Halo 3's dynamic environment map, its two probes blended), or 0.
uint32_t env_cube(const char *body, char *name, size_t size, uint32_t *fetch)
{
    uint32_t count = 0;
    for (const char *at = strstr(body, "samplerCube xe_tf"); at != 0; at = strstr(at + 17, "samplerCube xe_tf")) {
        if (count++ == 0) {
            if (!declared_name(at + 11, " xe_tf", name, size)) // (at + 11: the space before the name)
                return 0;
            *fetch = (uint32_t)strtoul(name + 5, 0, 10);
        }
    }
    return count;
}

// One line of a module's text (from `line`, its leading newline included, to the next newline) as its own string
// for sscanf: glibc's sscanf measures its whole input first, so per-line calls on the module text took time
// quadratic in its length. A line longer than the buffer is scanned in place.
const char *line_text(const char *line, char *buffer, size_t size)
{
    const char *end = strchr(line + 1, '\n');
    const size_t n = end != 0 ? (size_t)(end - line) : strlen(line);
    if (n >= size)
        return line;
    memcpy(buffer, line, n);
    buffer[n] = '\0';
    return buffer;
}

// The interpolant a module loads register rK from ("\trK = xe_lJ"): J, or false.
bool register_interpolant(const char *body, unsigned reg, unsigned *interpolant)
{
    char load[24];
    snprintf(load, sizeof(load), "\tr%u = xe_l", reg);
    const char *at = reg != ~0u ? strstr(body, load) : 0;
    if (at == 0)
        return false;
    char *end = 0;
    *interpolant = (unsigned)strtoul(at + strlen(load), &end, 10);
    return end != at + strlen(load);
}

// A fetch constant's dword 5 (its dimension in bits 9-10: 2 = 3D) as the translated code reads it: row (6n + 5) / 4,
// component (6n + 5) % 4 of xe_f.
void fetch_dimension(uint32_t fetch, char *out, size_t size)
{
    const uint32_t dword = 6u * fetch + 5u;
    snprintf(out, size, "xe_f[%u].%c", dword / 4u, "xyzw"[dword % 4u]);
}

// The lightmap fetch's coordinates as the module computes them (the families differ: 351's r0 as .z .x .y, the
// terrain's r4 as .x .y .z): before the first test of the fetch constant's dimension ("= <dimension>;"), the last
// register copy ("vec4 tA = rK;") and the three components read from it in order, through rK's interpolant
// ("rK = xe_lJ;"). Writes "vec3(xe_lJ.a, xe_lJ.b, xe_lJ.c)"; false: not found.
bool lightmap_coordinates(const char *body, const char *main_at, const char *dimension, char *out, size_t size)
{
    char test[32];
    snprintf(test, sizeof(test), "= %s;", dimension);
    const char *end = strstr(main_at, test);
    if (end == 0)
        return false;
    unsigned copy = ~0u, reg = ~0u, count = 0;
    char comps[3] = {}, buffer[192];
    for (const char *line = main_at; line != 0 && line < end; line = strchr(line + 1, '\n')) {
        const char *text = line_text(line, buffer, sizeof(buffer));
        unsigned a = 0, k = 0, x = 0, b = 0;
        char c = 0;
        if (sscanf(text, " vec4 t%u = r%u;", &a, &k) == 2) {
            copy = a, reg = k, count = 0;
        } else if (copy != ~0u && count < 3 && sscanf(text, " float t%u = t%u.%c;", &x, &b, &c) == 3 && b == copy) {
            comps[count++] = c;
        }
    }
    unsigned interpolant = 0;
    if (count != 3 || !register_interpolant(body, reg, &interpolant))
        return false;
    const int n = snprintf(out, size, "vec3(xe_l%u.%c, xe_l%u.%c, xe_l%u.%c)", interpolant, comps[0], interpolant,
                           comps[1], interpolant, comps[2]);
    return n > 0 && (size_t)n < size;
}

// The probe-lit materials' ambient: their vertex shaders pass the light probe as three SH vectors, one per colour
// (the pixel shader weighs their .zwy by the Rec.709 luminance, 0.2126 / 0.7152 / 0.0722, for a light direction), so
// their .x are the per-channel DC terms. Finds per module the register whose .zwy meets each weight ("vec4 tA = rK;",
// "vec4 tB = tA.zwyy;", a constant vector, one of its components splatted) and rK's interpolant. Writes
// "vec3(xe_lR.x, xe_lG.x, xe_lB.x)" (and its interpolant bitmask in `sh_mask` if given); false: not found.
bool sh_ambient(const char *body, const char *main_at, char *out, size_t size, uint32_t *sh_mask = 0,
                unsigned sh_idx[3] = 0)
{
    const uint32_t k_weights[3] = { 0x3E59C27Fu, 0x3F371498u, 0x3D93D60Bu }; // R, G, B
    unsigned copy_t = ~0u, copy_r = ~0u, zwy_r = ~0u, const_t = ~0u, vals[4] = {};
    unsigned regs[3] = { ~0u, ~0u, ~0u };
    char buffer[192];
    for (const char *line = main_at; line != 0 && (regs[0] == ~0u || regs[1] == ~0u || regs[2] == ~0u);
         line = strchr(line + 1, '\n')) {
        const char *text = line_text(line, buffer, sizeof(buffer));
        unsigned a = 0, b = 0, v[4] = {};
        char c[4] = {};
        if (sscanf(text, " vec4 t%u = r%u;", &a, &b) == 2) {
            copy_t = a, copy_r = b;
        } else if (sscanf(text, " vec4 t%u = t%u.zwyy;", &a, &b) == 2 && b == copy_t) {
            zwy_r = copy_r;
        } else if (sscanf(text, " vec4 t%u = uintBitsToFloat(uvec4(0x%xu, 0x%xu, 0x%xu, 0x%xu));", &a, &v[0], &v[1],
                          &v[2], &v[3]) == 5) {
            const_t = a;
            memcpy(vals, v, sizeof(vals));
        } else if (zwy_r != ~0u && sscanf(text, " vec4 t%u = t%u.%c%c%c%c;", &a, &b, &c[0], &c[1], &c[2], &c[3]) == 6 &&
                   b == const_t && c[0] == c[1] && c[1] == c[2] && c[2] == c[3] && c[0] >= 'w' && c[0] <= 'z') {
            const unsigned value = vals[c[0] == 'w' ? 3 : c[0] - 'x'];
            for (uint32_t i = 0; i < 3; i++)
                if (value == k_weights[i] && regs[i] == ~0u)
                    regs[i] = zwy_r;
            zwy_r = ~0u;
        }
    }
    unsigned interpolants[3];
    for (uint32_t i = 0; i < 3; i++)
        if (!register_interpolant(body, regs[i], &interpolants[i]))
            return false;
    if (sh_idx != 0)
        memcpy(sh_idx, interpolants, sizeof(interpolants));
    if (sh_mask != 0) {
        uint32_t m = 0;
        for (uint32_t i = 0; i < 3; i++)
            if (interpolants[i] < 32)
                m |= 1u << interpolants[i];
        *sh_mask = m;
    }
    const int n = snprintf(out, size, "vec3(xe_l%u.x, xe_l%u.x, xe_l%u.x)", interpolants[0], interpolants[1],
                           interpolants[2]);
    return n > 0 && (size_t)n < size;
}

// Halo 3's horizontal-ray atmospheric distance fog in the fragment shader, using eye depth (1/gl_FragCoord.w) and the
// draw's own XeFloatVS atmosphere constants (c_vs[7].z camera height, c_vs[233..238] start/max/density/colors).
// Mali hoists the cam_h/rho_r/rho_m/fog_k/fog_c math into draw-level uniform computation, leaving ~4 ops per pixel
// while letting every Pass-2 vertex shader drop its 10-exp2 volumetric fog varying pass.
const char *const k_handheld_fs_fog =
    "\tif (xe_c_vs[234].w >= 0.0) {\n"
    "\t\thighp float cam_h = max(xe_c_vs[7].z - xe_c_vs[236].w, 0.0);\n"
    "\t\thighp float rho_r = exp2(-cam_h * 1.44269504 / max(xe_c_vs[237].w, 1e-4));\n"
    "\t\thighp float rho_m = exp2(-cam_h * 1.44269504 / max(xe_c_vs[238].w, 1e-4));\n"
    "\t\thighp vec3 fog_k = rho_m * xe_c_vs[235].xyz + rho_r * xe_c_vs[236].xyz;\n"
    "\t\tvec3 fog_c = (xe_c_vs[237].xyz + xe_c_vs[238].xyz * 0.25) * xe_c_vs[234].xyz;\n"
    "\t\thighp float fd = clamp((1.0 / gl_FragCoord.w) + xe_c_vs[233].w, 0.0, xe_c_vs[234].w);\n"
    "\t\tvec3 ext = exp2(-vec3(fd) * vec3(fog_k));\n"
    "\t\tlit = lit * ext + (vec3(1.0) - ext) * fog_c;\n"
    "\t}\n";

// Whether a module evaluates Halo 3's object light probe from pixel shader constants (the static_sh entry point:
// p_lighting_constant_0..9 in c1..c10, the order-3 SH ravi_order_3 reads) rather than from interpolants.
bool sh_constants(const char *body)
{
    static const char *const k_rows[] = { "xe_c_ps[1].", "xe_c_ps[2].", "xe_c_ps[3].", "xe_c_ps[4].", "xe_c_ps[10]." };
    for (const char *row : k_rows)
        if (strstr(body, row) == 0)
            return false;
    return true;
}

// A lightmap fetch's samplers in `body` (stacked, 3D; both declared: the fetch constant's dimension chooses), that
// dimension and the surface's coordinates in it; false: neither sampler, or no coordinates.
bool lightmap_samplers(const char *body, const char *main_at, uint32_t fetch, char (&stacked)[64], char (&volume)[64],
                       char (&dimension)[16], char *coordinates, size_t coordinates_size)
{
    char prefix[48];
    stacked[0] = volume[0] = '\0';
    snprintf(prefix, sizeof(prefix), " xe_tf%u_stacked_s", fetch);
    declared_name(body, prefix, stacked, sizeof(stacked));
    snprintf(prefix, sizeof(prefix), " xe_tf%u_3d_s", fetch);
    declared_name(body, prefix, volume, sizeof(volume));
    fetch_dimension(fetch, dimension, sizeof(dimension));
    return (stacked[0] != 0 || volume[0] != 0) &&
           lightmap_coordinates(body, main_at, dimension, coordinates, coordinates_size);
}

// handheld_eligible's replacement main for a module (`body`: its text, declarations first; `o`: the program's options -
// handheld_lightmap the lightmap fetch, 0 for the probe or ambient light; albedo: merged, the albedo from the merged
// albedo shader, xe_albedo_main); false: it lacks main, the fog interpolants, the albedo sampler, or a lightmap sampler
// or coordinate this needs.
bool handheld_main(const char *body, const s_compile_options &o, char *out, size_t size, uint32_t *sh_mask = 0)
{
    const uint32_t lightmap = o.handheld_lightmap;
    const bool merged = o.albedo != 0, alpha = o.handheld_alpha, opt = o.handheld_opt, fog_fs = o.handheld_fog;
    const bool no_degamma = o.no_shader_degamma, bump = o.handheld_bump, lm_sh = o.handheld_lm_sh, prt = o.handheld_prt;
    if (sh_mask != 0)
        *sh_mask = 0;
    // the atmosphere, as the lighting shaders end: colour x extinction (Color0) + inscatter (Color1). A module without
    // both keeps its own shader: drawn without its fog, distant geometry stood out of the sky as pale boxes.
    const char *main_at = strstr(body, "\nvoid main()");
    char albedo[64], normal_buf[64] = "";
    if (main_at == 0 || strstr(body, " xe_l16;") == 0 || strstr(body, " xe_l17;") == 0 ||
        !declared_name(body, " xe_tf10_2d_s", albedo, sizeof(albedo)))
        return false;
    const bool use_bump = bump && !merged && declared_name(body, " xe_tf11_2d_s", normal_buf, sizeof(normal_buf));
    const bool has_tile_offset = strstr(body, "xe_c_ps[108]") != 0;
    const char *const gb_xy = !has_tile_offset ? "ivec2(gl_FragCoord.xy)"
                              : strstr(body, "xe_pixel_scale") != 0
                                    ? "ivec2(floor(gl_FragCoord.xy) + xe_c_ps[108].xy / xe_pixel_scale.xy)"
                                    : "ivec2(floor(gl_FragCoord.xy) + xe_c_ps[108].xy)";
    char read_nrm[320] = "";
    if (use_bump)
        snprintf(read_nrm, sizeof(read_nrm),
                 "\tvec3 nrm = texelFetch(%s, %s, 0).xyz * 2.0 - 1.0;\n"
                 "\tfloat nlen = dot(nrm, nrm);\n"
                 "\tvec3 N = nlen > 1e-4 ? nrm * inversesqrt(nlen) : vec3(0.0, 0.0, 1.0);\n",
                 normal_buf, gb_xy);
    // a sample's fetch-derived gamma decode, as the translated code does it (when the module has the decoder)
    const bool pwl = !no_degamma && strstr(body, "vec4 xe_pwl_gamma_to_linear(") != 0;
    auto degamma = [pwl, opt](char *to, size_t to_size, const char *v, uint32_t fetch) {
        to[0] = '\0';
        if (!pwl)
            return;
        if (opt)
            snprintf(to, to_size,
                     "\tif (xe_fetch_derived[%u].x != 0u) %s = mix(%s, xe_pwl_gamma_to_linear(%s), "
                     "notEqual(uvec4(xe_fetch_derived[%u].x) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n",
                     fetch, v, v, v, fetch);
        else
            snprintf(to, to_size,
                     "\t%s = mix(%s, xe_pwl_gamma_to_linear(%s), notEqual(uvec4(xe_fetch_derived[%u].x) & "
                     "uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n",
                     v, v, v, fetch);
    };
    char gamma_albedo[240];
    degamma(gamma_albedo, sizeof(gamma_albedo), "albedo", 10u);
    // the light: the lightmap at the surface's lightmap coordinates; or (lightmap 0) the probe's SH terms for the
    // probe-lit materials (sh_ambient, x XE_HANDHELD_SH_SCALE), else a neutral XE_HANDHELD_AMBIENT
    char light[2048], probe[96], lm_funcs[1800] = "";
    unsigned sh_idx[3] = { 0, 0, 0 };
    // XE_HANDHELD_LM_SH: Halo 3's lightmap as its lighting shaders decode it (module 351's, traced): fetch 12 holds
    // the SH L0 and L1 bands in 8 slices, fetch 13 the dominant light's intensity in 2; each band (RGB) is
    // scale x (the two slices' alphas multiplied) x ((their colours added) x 2 - 2), the scales c210.x (L0, slices
    // 0-1), c210.y (L1 y, 2-3), c210.z (L1 z, 4-5), c211.x (L1 x, 6-7), c211.y (the dominant light, fetch 13's 0-1),
    // and the fetch's own scale s on every sample (folded into the band's terms: s x s on the alphas, 2s on the sum).
    // The dominant light's direction is the bands' luminance-weighted L1 vector; it comes off the SH (its projection,
    // 0.282 and 0.489) and back as a clamped cosine (x 0.281), the rest as the SH irradiance / pi - the sunlight
    // and the shadows the trees and cliffs cast in it. The single tf13 slice of the plain path held neither.
    auto lm_fetch = [&](uint32_t fetch, char *sampler_out, size_t sampler_size, char *coords, size_t coords_size) {
        char stacked[64], volume[64], dimension[16];
        if (!lightmap_samplers(body, main_at, fetch, stacked, volume, dimension, coords, coords_size))
            return false;
        // xe_lmN(c, k): slice k of fetch N at its center (a 3D texture's z, a stacked one's layer wrapped round its
        // depth as the translated code wraps it), decoded
        char gamma_v[240], from_volume[160] = "", from_stacked[260] = "", sample[600];
        degamma(gamma_v, sizeof(gamma_v), "v", fetch);
        if (volume[0] != 0)
            snprintf(from_volume, sizeof(from_volume),
                     "texture(%s, vec3(c.xy, c.z + (k + 0.5) / float(textureSize(%s, 0).z)))", volume, volume);
        if (stacked[0] != 0)
            snprintf(from_stacked, sizeof(from_stacked),
                     "texture(%s, vec3(c.xy, mod(floor(c.z * float(textureSize(%s, 0).z) + k + 0.5), "
                     "float(textureSize(%s, 0).z))))", stacked, stacked, stacked);
        if (volume[0] != 0 && stacked[0] != 0)
            snprintf(sample, sizeof(sample), "((%s >> 9u) & 3u) == 2u ? %s : %s", dimension, from_volume, from_stacked);
        else
            snprintf(sample, sizeof(sample), "%s", volume[0] != 0 ? from_volume : from_stacked);
        const int n = snprintf(sampler_out, sampler_size, "vec4 xe_lm%u(vec3 c, float k) {\n\tvec4 v = %s;\n%s"
                               "\treturn v;\n}\n", fetch, sample, gamma_v);
        return n > 0 && (size_t)n < sampler_size;
    };
    // (one coordinate for both, the one handheld_inputs found for the lightmap fetch: its interpolant mask holds it)
    // The SH bands L0, LX, LY, LZ and the dominant light Id to the light, as the lighting shaders end (351's lightmap
    // and 1020's per-vertex terms alike): Id x |n|^16 (the G-buffer normal's length as written), its direction the
    // bands' luminance-weighted L1 vector, taken off the SH and added back as a clamped cosine.
    static const char k_sh_dominant[] =
        "\tfloat nk = nlen * nlen; nk *= nk; nk *= nk;\n"
        "\tId *= nk;\n"
        "\tconst vec3 lw = vec3(0.212656, 0.715158, 0.0721856);\n"
        "\tvec3 Dv = vec3(-dot(LX, lw), -dot(LY, lw), dot(LZ, lw));\n"
        "\tvec3 D = Dv * inversesqrt(max(dot(Dv, Dv), 1e-4));\n"
        "\tfloat nd = dot(N, D);\n"
        "\tvec3 irr_pi = 0.282095 * (L0 - 0.282095 * Id) - 0.325736 * (N.x * LX + N.y * LY - N.z * LZ + (0.488602 * nd) * Id);\n"
        "\tvec3 light = max(irr_pi + (0.281 * max(nd, 0.0)) * Id, vec3(0.0));\n"
        "\tfloat spec_k = 0.0;\n";
    char lm12[900], lm13[900], c12[96], c13[96];
    const bool lm_sh_ok = lm_sh && use_bump && lightmap != 0 && lm_fetch(12, lm12, sizeof(lm12), c12, sizeof(c12)) &&
                          lm_fetch(13, lm13, sizeof(lm13), c13, sizeof(c13)) && strcmp(c12, c13) == 0;
    if (lm_sh_ok) {
        snprintf(lm_funcs, sizeof(lm_funcs), "%s%s", lm12, lm13);
        const int n = snprintf(light, sizeof(light),
            "\tvec3 lmc = %s;\n%s"
            "\tfloat s12 = uintBitsToFloat(xe_fetch_derived[12].y), s13 = uintBitsToFloat(xe_fetch_derived[13].y);\n"
            "\tvec4 a0 = xe_lm12(lmc, 0.0), a1 = xe_lm12(lmc, 1.0), a2 = xe_lm12(lmc, 2.0), a3 = xe_lm12(lmc, 3.0);\n"
            "\tvec4 a4 = xe_lm12(lmc, 4.0), a5 = xe_lm12(lmc, 5.0), a6 = xe_lm12(lmc, 6.0), a7 = xe_lm12(lmc, 7.0);\n"
            "\tvec4 b0 = xe_lm13(lmc, 0.0), b1 = xe_lm13(lmc, 1.0);\n"
            "\tvec3 L0 = (xe_c_ps[210].x * s12 * s12) * (a0.w * a1.w) * ((a0.xyz + a1.xyz) * (2.0 * s12) - 2.0);\n"
            "\tvec3 LY = (xe_c_ps[210].y * s12 * s12) * (a2.w * a3.w) * ((a2.xyz + a3.xyz) * (2.0 * s12) - 2.0);\n"
            "\tvec3 LZ = (xe_c_ps[210].z * s12 * s12) * (a4.w * a5.w) * ((a4.xyz + a5.xyz) * (2.0 * s12) - 2.0);\n"
            "\tvec3 LX = (xe_c_ps[211].x * s12 * s12) * (a6.w * a7.w) * ((a6.xyz + a7.xyz) * (2.0 * s12) - 2.0);\n"
            "\tvec3 Id = (xe_c_ps[211].y * s13 * s13) * (b0.w * b1.w) * ((b0.xyz + b1.xyz) * (2.0 * s13) - 2.0);\n%s",
            c12, read_nrm, k_sh_dominant);
        if (n <= 0 || (size_t)n >= sizeof(light))
            return false;
    } else if (lightmap != 0) {
        char stacked[64], volume[64], dimension[16], coordinates[96];
        if (!lightmap_samplers(body, main_at, lightmap, stacked, volume, dimension, coordinates, sizeof(coordinates)))
            return false;
        // a 3D lightmap at lmc, a stacked one's layer round(w x layers); both declared: the fetch constant chooses
        char from_volume[96], from_stacked[200], sample[560], gamma_lm[240];
        snprintf(from_volume, sizeof(from_volume), "texture(%s, lmc)", volume);
        snprintf(from_stacked, sizeof(from_stacked),
                 "texture(%s, vec3(lmc.xy, floor(lmc.z * float(textureSize(%s, 0).z) + 0.5)))", stacked, stacked);
        if (stacked[0] != 0 && volume[0] != 0)
            snprintf(sample, sizeof(sample), "\tvec4 lm;\n\tif (((%s >> 9u) & 3u) == 2u) lm = %s;\n\telse lm = %s;\n",
                     dimension, from_volume, from_stacked);
        else
            snprintf(sample, sizeof(sample), "\tvec4 lm = %s;\n", stacked[0] != 0 ? from_stacked : from_volume);
        degamma(gamma_lm, sizeof(gamma_lm), "lm", lightmap);
        if (use_bump)
            snprintf(light, sizeof(light),
                     "\tvec3 lmc = %s;\n%s%s%s"
                     "\tfloat bk = mix(1.0, 0.28 + 0.26 * clamp(N.z, -0.5, 1.0) + 0.60 * max(dot(N, vec3(0.55, 0.35, 0.76)), "
                     "0.0), XE_HANDHELD_RELIEF);\n"
                     "\tvec3 light = lm.xyz * uintBitsToFloat(xe_fetch_derived[%u].y) * bk;\n"
                     "\tfloat spec_k = 0.0;\n",
                     coordinates, sample, gamma_lm, read_nrm, lightmap);
        else
            snprintf(light, sizeof(light),
                     "\tvec3 lmc = %s;\n%s%s\tvec3 light = lm.xyz * uintBitsToFloat(xe_fetch_derived[%u].y);\n"
                     "\tfloat spec_k = 0.0;\n",
                     coordinates, sample, gamma_lm, lightmap);
    } else if (sh_ambient(body, main_at, probe, sizeof(probe), sh_mask, sh_idx)) {
        // XE_HANDHELD_LM_SH: the per-vertex SH (instanced geometry: trees, rocks) as the module decodes it (1020's,
        // traced): the R, G, B bands' .x L0 and .wyz L1 (x, y, z), the dominant light's colour in the next
        // interpolant (all 18 such modules: SH in xe_l5..7, the light in xe_l8)
        char dominant[24];
        snprintf(dominant, sizeof(dominant), " xe_l%u;", sh_idx[2] + 1u);
        if (use_bump && lm_sh && strstr(main_at, dominant) != 0) {
            const unsigned r = sh_idx[0], g = sh_idx[1], b = sh_idx[2];
            const int n = snprintf(light, sizeof(light),
                "%s\tvec3 L0 = vec3(xe_l%u.x, xe_l%u.x, xe_l%u.x), LX = vec3(xe_l%u.w, xe_l%u.w, xe_l%u.w);\n"
                "\tvec3 LY = vec3(xe_l%u.y, xe_l%u.y, xe_l%u.y), LZ = vec3(xe_l%u.z, xe_l%u.z, xe_l%u.z);\n"
                "\tvec3 Id = xe_l%u.xyz;\n%s",
                read_nrm, r, g, b, r, g, b, r, g, b, r, g, b, b + 1u, k_sh_dominant);
            if (n <= 0 || (size_t)n >= sizeof(light))
                return false;
        } else if (use_bump)
            snprintf(light, sizeof(light),
                     "%s\tvec4 shN = vec4(1.0, -N.y, N.z, -N.x);\n"
                     "\tvec3 sh_dc = max(vec3(xe_l%u.x, xe_l%u.x, xe_l%u.x), vec3(0.0));\n"
                     "\tvec3 sh_l1 = max(vec3(dot(xe_l%u, shN), dot(xe_l%u, shN), dot(xe_l%u, shN)), sh_dc * 0.25);\n"
                     "\tvec3 light = sh_l1 * XE_HANDHELD_SH_SCALE;\n"
                     "\tvec3 sh_v = 0.25 * xe_l%u.yzw + 0.60 * xe_l%u.yzw + 0.15 * xe_l%u.yzw;\n"
                     "\tvec3 Ld = vec3(-sh_v.z, -sh_v.x, sh_v.y);\n"
                     "\tfloat llen = dot(Ld, Ld);\n"
                     "\tvec3 Ldir = llen > 1e-5 ? Ld * inversesqrt(llen) : vec3(0.55, 0.35, 0.76);\n"
                     "\tvec3 Vdir = -xe_c_vs[4].xyz;\n"
                     "\tvec3 H = normalize(Ldir + Vdir);\n"
                     "\tfloat ndh = max(dot(N, H), 0.0); float s2 = ndh * ndh; float s4 = s2 * s2; float s8 = s4 * s4;\n"
                     "\tfloat rim = max(1.0 - abs(dot(N, Vdir)), 0.0);\n"
                     "\tfloat hemi = 0.30 + 0.70 * clamp(N.z * 0.5 + 0.5, 0.0, 1.0);\n"
                     "\tfloat spec_k = (s8 * s8 * s8) * 0.80 + (rim * rim * rim) * 0.16 + hemi * (0.08 + 0.18 * rim * rim);\n",
                     read_nrm, sh_idx[0], sh_idx[1], sh_idx[2], sh_idx[0], sh_idx[1], sh_idx[2],
                     sh_idx[0], sh_idx[1], sh_idx[2]);
        else
            snprintf(light, sizeof(light),
                     "\tvec3 light = max(%s, vec3(0.0)) * XE_HANDHELD_SH_SCALE;\n\tfloat spec_k = 0.0;\n", probe);
    } else {
        // XE_HANDHELD_PROBE (a module with the probe in constants: characters, weapons, vehicles): the probe's
        // irradiance at the normal as the module computes it (88's, traced: the order-3 SH, c1 L0, c2..4 the R, G, B
        // L1 vectors, c5..7 their xy/yz/zx and c8..10 their x2/y2/z2 L2 terms, .w the constant), L0 alone without a
        // normal, at least XE_HANDHELD_FLOOR x the L0 term, x XE_HANDHELD_PROBE (1/pi in the module, before its dynamic
        // lights, which this drops), x the per-vertex PRT visibility xe_l7.x where Halo 3 applies it (`prt`: the static
        // PRT entry points, tools/prt_modules.py; the trunk under a pine's canopy); with a normal, a highlight from the
        // probe's dominant direction (the luminance of the L1 vectors) x XE_HANDHELD_SPEC, through the specular mask
        // (albedo.w); else the neutral ambient
        char probe_light[1200] = "";
        const char *const prt_k = prt && strstr(body, " xe_l7;") != 0 ? "\tlight *= xe_l7.x;\n" : "";
        if (sh_constants(body))
            snprintf(probe_light, sizeof(probe_light), "#ifdef XE_HANDHELD_PROBE\n%s%s%s#else\n",
                     use_bump ?
                     "\tvec3 sh0 = 0.886227 * xe_c_ps[1].xyz;\n"
                     "\tvec3 nn = N * N, nc = N * N.yzx;\n"
                     "\tvec3 irr = sh0 - 1.02333 * vec3(dot(N, xe_c_ps[2].xyz), dot(N, xe_c_ps[3].xyz), "
                     "dot(N, xe_c_ps[4].xyz)) - 0.858086 * vec3(dot(nc, xe_c_ps[5].xyz), dot(nc, xe_c_ps[6].xyz), "
                     "dot(nc, xe_c_ps[7].xyz)) - 0.429043 * (vec3(dot(nn, xe_c_ps[8].xyz), dot(nn, xe_c_ps[9].xyz), "
                     "dot(nn, xe_c_ps[10].xyz)) + 0.333333 * vec3(xe_c_ps[8].w, xe_c_ps[9].w, xe_c_ps[10].w));\n"
                     "\tvec3 light = max(irr, sh0 * XE_HANDHELD_FLOOR) * XE_HANDHELD_PROBE;\n"
                     : "\tvec3 light = 0.886 * xe_c_ps[1].xyz * XE_HANDHELD_PROBE;\n",
                     prt_k,
                     use_bump ?
                     "\tvec3 Ld = -(0.2126 * xe_c_ps[2].xyz + 0.7152 * xe_c_ps[3].xyz + 0.0722 * xe_c_ps[4].xyz);\n"
                     "\tfloat llen = dot(Ld, Ld);\n"
                     "\tvec3 Ldir = llen > 1e-10 ? Ld * inversesqrt(llen) : vec3(0.0, 0.0, 1.0);\n"
                     "\tvec3 Hs = Ldir - xe_c_vs[4].xyz;\n\tvec3 H = Hs * inversesqrt(max(dot(Hs, Hs), 1e-8));\n"
                     "\tfloat ndh = max(dot(N, H), 0.0); float s2 = ndh * ndh; float s4 = s2 * s2; float s8 = s4 * s4;\n"
                     "\tfloat spec_k = s8 * s8 * XE_HANDHELD_SPEC;\n"
                     : "\tfloat spec_k = 0.0;\n");
        const char *const probe_end = probe_light[0] != 0 ? "#endif\n" : "";
        if (use_bump)
            snprintf(light, sizeof(light),
                     "%s%s\tfloat bk = 0.55 + 0.45 * clamp(N.z, -0.5, 1.0) + 0.45 * max(dot(N, vec3(0.55, 0.35, 0.76)), 0.0);\n"
                     "\tvec3 light = vec3(XE_HANDHELD_AMBIENT) * bk;\n"
                     "\tfloat spec_k = 0.0;\n%s",
                     read_nrm, probe_light, probe_end);
        else
            snprintf(light, sizeof(light), "%s\tvec3 light = vec3(XE_HANDHELD_AMBIENT);\n\tfloat spec_k = 0.0;\n%s",
                     probe_light, probe_end);
    }
    // the albedo: the G-buffer's at the pixel; merged (HALO3_GLES_SINGLE_PASS), the albedo shader's colour output as
    // that unorm target would have kept it
    char read[220];
    if (merged)
        snprintf(read, sizeof(read), "%s", "\txe_albedo_main();\n\tvec4 albedo = clamp(xe_color_0_a, 0.0, 1.0);\n");
    else
        snprintf(read, sizeof(read), "\tvec4 albedo = texelFetch(%s, %s, 0);\n", albedo, gb_xy);
    const char *const vs_ubo = (fog_fs || use_bump) && strstr(body, "uniform XeFloatVS") == 0
                                   ? "\nlayout(std140, binding = 1) uniform XeFloatVS { highp vec4 xe_c_vs[256]; };\n"
                                   : "";
    const char *const fog = fog_fs ? k_handheld_fs_fog : "\tlit = lit * xe_l16.xyz + xe_l17.xyz;\n";
    // XE_HANDHELD_ENV (a probe-lit object's material with an environment map: metal armour, weapons, vehicles, whose
    // colour is mostly reflection over a dark albedo, black without it): the module's first cubemap at the camera's
    // forward direction reflected off the G-buffer normal, x the specular mask (albedo.w) x XE_HANDHELD_ENV; a dynamic
    // environment map (two cubemaps) keeps its intensity in alpha (x a x 256, as Halo 3 decodes it)
    char env[640] = "";
    char cube[64];
    uint32_t cube_fetch = 0;
    const uint32_t cubes = lightmap == 0 && use_bump ? env_cube(body, cube, sizeof(cube), &cube_fetch) : 0u;
    if (cubes != 0) {
        char gamma_env[240];
        degamma(gamma_env, sizeof(gamma_env), "env", cube_fetch);
        snprintf(env, sizeof(env),
                 "#ifdef XE_HANDHELD_ENV\n"
                 "\tvec4 env = texture(%s, reflect(xe_c_vs[4].xyz, N));\n%s"
                 "\tlit += env.xyz * (%s uintBitsToFloat(xe_fetch_derived[%u].y) * albedo.w * XE_HANDHELD_ENV);\n"
                 "#endif\n",
                 cube, gamma_env, cubes > 1 ? "env.w * 256.0 *" : "", cube_fetch);
    }
    // The two targets encode the same exposed RGB. Factor the draw-constant divisor out of the
    // second square root so both encodings can use a single RGB root. Keep uniform factors highp.
    const int n = snprintf(out, size,
        "%s%s\nvoid main() {\n"
        "#ifdef XE_USER_CLIP\n"
        "\tif (any(lessThan(xe_clip0, vec4(0.0))) || any(lessThan(xe_clip1, vec2(0.0)))) discard;\n"
        "#endif\n"
        "%s%s%s"
        "\talbedo *= uintBitsToFloat(xe_fetch_derived[10].y);\n%s"
        "\tvec3 lit = (albedo.xyz + vec3(albedo.w * spec_k)) * light;\n"
        "%s%s"
        "\tlit = max(lit * xe_c_ps[0].x, vec3(0.0));\n" // (the exposure, after the fog: as the lighting shaders end)
        "\tbool sr0 = (xe_b[1].x & 0x00004000u) != 0u, sr1 = (xe_b[1].x & 0x00008000u) != 0u;\n"
        "\thighp float inv_y = 1.0 / xe_c_ps[0].y;\n"
        "\thighp float k1 = (sr1 ? sqrt(abs(inv_y)) : inv_y) * xe_color_exp_bias.y;\n"
        "\tvec3 root = (sr0 || sr1) ? sqrt(lit) : lit;\n"
        "\txe_color_0 = vec4(sr0 ? root : lit, xe_c_ps[0].w) * xe_color_exp_bias.x;\n"
        "\txe_color_1 = vec4((sr1 ? root : lit) * k1, xe_c_ps[0].z * xe_color_exp_bias.y);\n"
        "}\n",
        vs_ubo, lm_funcs, alpha ? "\txe_original_main(); // (its alpha test)\n" : "", read, gamma_albedo, light, env,
        fog);
    return n > 0 && (size_t)n < size;
}

// Non-tessellated water detection (HALO3_GLES_HANDHELD_WATER=1): the water VS (v785) reads 11 texture buffers +
// vertex wave displacement maps (tf22 3D/stacked, tf23 2D); water_templates FS (f832/f788/...) reads G-buffer tf10/11,
// tf12 3D/stacked, and a reflection cubemap (tf2..5).
bool is_water_vs(const s_shader *vertex)
{
    const uint32_t k_3d = k_shader_pack_glsl_unit_3d, k_stacked = k_shader_pack_glsl_unit_stacked;
    return vertex != 0 && has_unit(vertex, 23, k_shader_pack_glsl_unit_2d) &&
           (has_unit(vertex, 22, k_3d) || has_unit(vertex, 22, k_stacked));
}

uint32_t first_cube_fetch(const s_shader *fragment)
{
    for (uint32_t i = 0; fragment != 0 && fragment->units != 0 && i < fragment->record.unit_count; i++)
        if (fragment->units[i].kind == k_shader_pack_glsl_unit_cube)
            return fragment->units[i].fetch;
    return ~0u;
}

bool is_water_fs(const s_shader *fragment)
{
    const uint32_t k_3d = k_shader_pack_glsl_unit_3d, k_stacked = k_shader_pack_glsl_unit_stacked;
    return reads_gbuffer(fragment) && has_unit(fragment, 11, k_shader_pack_glsl_unit_2d) &&
           (has_unit(fragment, 12, k_3d) || has_unit(fragment, 12, k_stacked)) &&
           first_cube_fetch(fragment) != ~0u;
}

// Simplified water vertex shader: fetches ONLY the triangle's corner vertex index (Color0/1/2: 1 texelFetch) and
// Position0 (element 3: 3 texelFetches), transforms by WVP (c_vs[0..3]), and passes normalized view dir in xe_l0.
bool handheld_water_vs_main(const char *body, char *out, size_t size)
{
    if (strstr(body, "xe_vertex_buffer_3") == 0 || strstr(body, "xe_l0") == 0 || strstr(body, "xe_l1") == 0)
        return false;
    const int n = snprintf(out, size,
        "\nvoid main() {\n"
        "\tint vtx = gl_VertexID + int(xe_vertex.x);\n"
        "\tint tri = vtx / 3;\n"
        "\tint c = vtx - tri * 3;\n"
        "\tuvec4 el = (c == 0) ? XE_VE_ELEMENT(0) : ((c == 1) ? XE_VE_ELEMENT(1) : XE_VE_ELEMENT(2));\n"
        "\tuvec4 st = xe_stream[el.x & 15u];\n"
        "\tuint sw = (c == 0) ? XE_VE_STREAM_W(0, st.w) : ((c == 1) ? XE_VE_STREAM_W(1, st.w) : XE_VE_STREAM_W(2, st.w));\n"
        "\tuint boff = uint(tri * int(sw & 0xFFFFu)) + el.y;\n"
        "\tint idx = int((st.x >> 2u) + (boff >> 2u));\n"
        "\tuint w0 = (c == 0) ? texelFetch(xe_vertex_buffer_0, idx).x\n"
        "\t        : ((c == 1) ? texelFetch(xe_vertex_buffer_1, idx).x : texelFetch(xe_vertex_buffer_2, idx).x);\n"
        "\tuvec4 cw = xe_endian_swap(uvec4(w0, 0u, 0u, 0u), (sw >> 16u) & 3u);\n"
        "\tvec4 cd = (c == 0) ? xe_vfetch_decode(cw, XE_VE_UNPACK(0), XE_VE_DENOM(0))\n"
        "\t        : ((c == 1) ? xe_vfetch_decode(cw, XE_VE_UNPACK(1), XE_VE_DENOM(1))\n"
        "\t                    : xe_vfetch_decode(cw, XE_VE_UNPACK(2), XE_VE_DENOM(2)));\n"
        "\tint vi = int(floor(cd.x));\n"
        "\tuvec4 pe = XE_VE_ELEMENT(3);\n"
        "\tuvec4 ps = xe_stream[pe.x & 15u];\n"
        "\tuint psw = XE_VE_STREAM_W(3, ps.w);\n"
        "\tuint pboff = uint(vi * int(psw & 0xFFFFu)) + pe.y;\n"
        "\tint pidx = int((ps.x >> 2u) + (pboff >> 2u));\n"
        "\tuvec4 pw = uvec4(texelFetch(xe_vertex_buffer_3, pidx).x,\n"
        "\t                 texelFetch(xe_vertex_buffer_3, pidx + 1).x,\n"
        "\t                 texelFetch(xe_vertex_buffer_3, pidx + 2).x, 0u);\n"
        "\tpw = xe_endian_swap(pw, (psw >> 16u) & 3u);\n"
        "\tvec4 p = xe_vfetch_decode(pw, XE_VE_UNPACK(3), XE_VE_DENOM(3));\n"
        "\tvec4 wp = vec4(p.xyz, 1.0);\n"
        "\tvec4 oPos = vec4(dot(wp, xe_c_vs[0]), dot(wp, xe_c_vs[1]), dot(wp, xe_c_vs[2]), dot(wp, xe_c_vs[3]));\n"
        "\tfloat w = oPos.w;\n"
        "\tprecise vec4 xe_position = (oPos * xe_ndc_scale) + (xe_ndc_offset * w);\n"
        "\txe_position.w = w;\n"
        "#ifdef XE_USER_CLIP\n"
        "\txe_clip0 = vec4(dot(xe_position, xe_clip_planes[0]), dot(xe_position, xe_clip_planes[1]), dot(xe_position, xe_clip_planes[2]), dot(xe_position, xe_clip_planes[3]));\n"
        "\txe_clip1 = vec2(dot(xe_position, xe_clip_planes[4]), dot(xe_position, xe_clip_planes[5]));\n"
        "#endif\n"
        "\tvec3 vd = xe_c_vs[7].xyz - wp.xyz;\n"
        "\tfloat dist = sqrt(max(dot(vd, vd), 1e-8));\n"
        "\txe_l0 = vec4(vd / dist, dist);\n"
        "\txe_l1 = vec4(wp.xyz, 1.0);\n"
        "\tprecise vec4 xe_gl_position = vec4(xe_position.x, -xe_position.y, (xe_position.z * 2.0) - xe_position.w, xe_position.w);\n"
        "\tgl_Position = xe_gl_position;\n"
        "}\n");
    return n > 0 && (size_t)n < size;
}

// Upgraded handheld water fragment shader: animated dual-layer wave normals (Halo 3's tf2 3D/stacked wave map +
// world-space cross-swell), refracted underwater scene (tf10) tinted with per-map underwater_color (c_ps[221]),
// perturbed Fresnel sky cubemap reflection, sparkling sun wave glints, and Halo 3 eye-distance fog.
bool handheld_water_fs_main(const s_shader *shader, const char *body, char *out, size_t size, bool no_degamma = false,
                            bool scene_edge = false)
{
    const uint32_t cube_fetch = first_cube_fetch(shader);
    char prefix[32], cube_name[64], scene_name[64] = "", wave_3d[64] = "", wave_st[64] = "";
    snprintf(prefix, sizeof(prefix), " xe_tf%u_cube_s", cube_fetch);
    if (cube_fetch == ~0u || !declared_name(body, prefix, cube_name, sizeof(cube_name)) || strstr(body, "xe_l1") == 0)
        return false;
    const bool has_scene = declared_name(body, " xe_tf10_2d_s", scene_name, sizeof(scene_name));
    const char *const edge = scene_edge ? "min(vec2(0.998), xe_scene_edge.zw)" : "vec2(0.998)";
    declared_name(body, " xe_tf2_3d_s", wave_3d, sizeof(wave_3d));
    declared_name(body, " xe_tf2_stacked_s", wave_st, sizeof(wave_st));
    char wave_code[2048] = "";
    const char *swell_expr =
        "\thighp float ph = xe_c_ps[11].x * 6.2831853;\n"
        "\thighp vec2 wp = xe_l1.xy;\n"
        "\tvec2 wsum = vec2(cos(wp.x * 1.15 + wp.y * 0.45 + ph) + 0.55 * sin(wp.x * 2.7 - wp.y * 1.9 - ph * 1.3),\n"
        "\t                 sin(wp.y * 1.30 - wp.x * 0.50 - ph * 0.9) + 0.55 * cos(wp.y * 2.5 + wp.x * 2.1 + ph * 1.1)) * 0.085;\n";
    if (wave_3d[0] != 0 || wave_st[0] != 0) {
        char dim[24];
        fetch_dimension(2u, dim, sizeof(dim));
        char b3d[384] = "", bst[512] = "";
        if (wave_3d[0] != 0)
            snprintf(b3d, sizeof(b3d),
                     "#ifndef XE_TF2_STACKED\n"
                     "\tif (is3d) wn = ((texture(%s, vec3(wuv1, xe_c_ps[11].x)).xy + "
                     "texture(%s, vec3(wuv2, fract(xe_c_ps[11].x + 0.5))).xy) - vec2(1.0));\n"
                     "#endif\n",
                     wave_3d, wave_3d);
        if (wave_st[0] != 0)
            snprintf(bst, sizeof(bst),
                     "#ifndef XE_TF2_3D\n"
                     "\tif (!is3d) {\n"
                     "\t\tfloat lyr = float(textureSize(%s, 0).z);\n"
                     "\t\twn = ((texture(%s, vec3(wuv1, floor(xe_c_ps[11].x * lyr))).xy + "
                     "texture(%s, vec3(wuv2, floor(fract(xe_c_ps[11].x + 0.5) * lyr))).xy) - vec2(1.0));\n"
                     "\t}\n"
                     "#endif\n",
                     wave_st, wave_st, wave_st);
        snprintf(wave_code, sizeof(wave_code),
                 "%s\thighp vec2 wuv1 = wp * 0.16 + xe_c_ps[13].zw;\n"
                 "\thighp vec2 wuv2 = wp * 0.34 - xe_c_ps[13].zw * 1.35 + vec2(0.37, 0.71);\n"
                 "\tvec2 wn = vec2(0.0);\n"
                 "\tbool is3d = (((%s >> 9u) & 3u) == 2u);\n"
                 "#ifdef XE_TF2_3D\n\tis3d = true;\n#elif defined(XE_TF2_STACKED)\n\tis3d = false;\n#endif\n"
                 "%s%s"
                 "\twsum += clamp(mix(wn, vec2(0.0), isnan(wn)), vec2(-1.0), vec2(1.0)) * 0.28;\n",
                 swell_expr, dim, b3d, bst);
    } else {
        snprintf(wave_code, sizeof(wave_code), "%s", swell_expr);
    }
    const bool pwl = !no_degamma && strstr(body, "vec4 xe_pwl_gamma_to_linear(") != 0;
    char body_code[1280] = "";
    if (has_scene) {
        const char *under_pwl = pwl
            ? "\tif (xe_fetch_derived[10].x != 0u) under_s = mix(under_s, xe_pwl_gamma_to_linear(under_s), "
              "notEqual(uvec4(xe_fetch_derived[10].x) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n"
            : "";
        snprintf(body_code, sizeof(body_code),
                 "\tvec3 wcol = xe_c_ps[221].xyz;\n"
                 "\twcol = dot(wcol, wcol) > 1e-4 ? clamp(wcol, vec3(0.015, 0.045, 0.055), vec3(0.28, 0.48, 0.54)) : vec3(0.025, 0.095, 0.115);\n"
                 "\tvec2 scr_uv = clamp((gl_FragCoord.xy + N.xy * 6.0) / vec2(textureSize(%s, 0)), vec2(0.002), %s);\n"
                 "\tvec4 under_s = texture(%s, scr_uv);\n"
                 "%s"
                 "\tvec3 under = under_s.xyz * uintBitsToFloat(xe_fetch_derived[10].y);\n"
                 "\tunder = clamp(mix(under, vec3(0.0), isnan(under)), vec3(0.0), vec3(8.0));\n"
                 "\tfloat clarity = clamp(ndv * 0.78, 0.14, 0.68);\n"
                 "\tvec3 water_body = mix(wcol, under * (vec3(0.46, 0.70, 0.74) + wcol * 1.45), clarity);\n",
                 scene_name, edge, scene_name, under_pwl);
    } else {
        snprintf(body_code, sizeof(body_code),
                 "\tvec3 wcol = xe_c_ps[221].xyz;\n"
                 "\tvec3 water_body = dot(wcol, wcol) > 1e-4 ? clamp(wcol, vec3(0.015, 0.045, 0.055), vec3(0.28, 0.48, 0.54)) : vec3(0.025, 0.095, 0.115);\n");
    }
    char gamma_cube[240] = "";
    if (pwl)
        snprintf(gamma_cube, sizeof(gamma_cube),
                 "\tif (xe_fetch_derived[%u].x != 0u) refl = mix(refl, xe_pwl_gamma_to_linear(refl), "
                 "notEqual(uvec4(xe_fetch_derived[%u].x) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n",
                 cube_fetch, cube_fetch);
    const char *const vs_ubo = strstr(body, "uniform XeFloatVS") == 0
                                   ? "\nlayout(std140, binding = 1) uniform XeFloatVS { highp vec4 xe_c_vs[256]; };\n"
                                   : "";
    const int n = snprintf(out, size,
        "%s\nvoid main() {\n"
        "#ifdef XE_USER_CLIP\n"
        "\tif (any(lessThan(xe_clip0, vec4(0.0))) || any(lessThan(xe_clip1, vec2(0.0)))) discard;\n"
        "#endif\n"
        "\tvec3 V = normalize(xe_l0.xyz);\n"
        "%s"
        "\tfloat wfade = clamp(1.0 - xe_l0.w * 0.008, 0.22, 1.0);\n"
        "\tvec3 N = normalize(vec3(wsum * wfade, 1.0));\n"
        "\tvec3 R = reflect(-V, N);\n"
        "\tR.z = max(abs(R.z), 0.04);\n"
        "\tvec4 refl = texture(%s, R);\n"
        "%s"
        "\trefl *= uintBitsToFloat(xe_fetch_derived[%u].y);\n"
        "\tvec3 refl_rgb = clamp(mix(refl.xyz, vec3(0.0), isnan(refl.xyz)), vec3(0.0), vec3(12.0));\n"
        "\tfloat ndv = clamp(abs(dot(N, V)), 0.0, 1.0);\n"
        "\tfloat f = 1.0 - ndv;\n"
        "\tfloat f2 = f * f;\n"
        "\tfloat fres = clamp(0.10 + 0.80 * f2 * f2, 0.10, 0.90);\n"
        "%s"
        "\tfloat sky_lum = clamp(dot(refl_rgb, vec3(0.30, 0.59, 0.11)), 0.12, 2.2);\n"
        "\tfloat sss = f2 * max(dot(N.xy, vec2(0.70, 0.55)), 0.0) * wfade * min(sky_lum, 1.2);\n"
        "\tvec3 H = normalize(V + vec3(0.45, 0.35, 0.82));\n"
        "\tfloat s = max(dot(N, H), 0.0); float s2 = s * s; float s4 = s2 * s2; float s8 = s4 * s4; float s16 = s8 * s8;\n"
        "\tfloat sparkle = (s16 * s8 * 1.85 + s8 * s2 * 0.18) * wfade * sky_lum;\n"
        "\tvec3 glint_col = mix(vec3(1.10, 1.02, 0.88), refl_rgb + vec3(0.30), 0.30);\n"
        "\tvec3 lit = mix(water_body, refl_rgb, fres) + vec3(0.06, 0.24, 0.26) * sss + glint_col * sparkle;\n"
        "%s"
        "\tlit = max(lit, vec3(0.0));\n"
        "\tvec4 c0 = vec4(lit, xe_c_ps[0].w), c1 = vec4(lit / xe_c_ps[0].y, xe_c_ps[0].z);\n"
        "\tif ((xe_b[1].x & 0x00004000u) != 0u) c0.xyz = sqrt(abs(c0.xyz));\n"
        "\tif ((xe_b[1].x & 0x00008000u) != 0u) c1.xyz = sqrt(abs(c1.xyz));\n"
        "\txe_color_0 = c0 * xe_color_exp_bias.x;\n"
        "\txe_color_1 = c1 * xe_color_exp_bias.y;\n"
        "}\n",
        vs_ubo, wave_code, cube_name, gamma_cube, cube_fetch, body_code, k_handheld_fs_fog);
    return n > 0 && (size_t)n < size;
}

bool is_particle_vs(const s_shader *vertex)
{
    if (vertex == 0 || (vertex->record.flags & k_shader_pack_glsl_vertex_id) == 0)
        return false;
    // Billboard particle VS (v182): outputs xe_l0,1,2,16,17 (0x30007) and binds vertex buffers 0..7 (no 8/9 model stream)
    return vertex->record.outputs == 0x30007u && vertex->record.unit_count == 8 &&
           has_unit(vertex, 0, k_shader_pack_glsl_unit_vertex_buffer) &&
           has_unit(vertex, 6, k_shader_pack_glsl_unit_vertex_buffer) &&
           !has_unit(vertex, 8, k_shader_pack_glsl_unit_vertex_buffer);
}

// Halo CE-style CPU-driven particle billboard vertex shader (replaces the 4,727-line v182 switch(xe_pc) shader).
// CPU simulation writes native little-endian 80-byte particle records into g_particle_gpu_vertex_buffer (zero compute
// shaders, zero big-endian byte-swapping):
//   words 0..3   (0x00, float4):   (px, py, pz, half_size)  -- half_size <= 0 clips dead particles
//   words 4..5   (0x10, half4):    (age, 0, 0, aspect)
//   words 6..8   (0x18, float3):   the particle's travel this frame, in its space (xe_c_vs[33..35] turn it to the
//                                  world): a parallel-to-direction sprite streaks back over it (the motion blur the
//                                  GPU path draws: a tracer reaching from the barrel)
//   words 10..11 (0x28, ushort4n): (u0, v0, u1, v1)         -- animated sprite sheet UV rect
//   words 12..13 (0x30, half4):    (cos_rot, sin_rot, hdr_intensity, alpha_black_point)
//   word  14     (0x38, half2):    the definition's center offset (in half sizes)
//   word  15     (0x3C, float):    the definition's billboard style: 0 screen facing, 1 camera facing, 2 parallel
//                                  to direction, 3 perpendicular to direction, 4 vertical, 5 horizontal, 6 / 7 local
//                                  vertical / horizontal (the emitter's axes)
//   word  17     (0x44, unorm4x8): (r, g, b, a)
bool handheld_particle_vs_main(const char *body, char *out, size_t size)
{
    if (strstr(body, "xe_vertex_buffer_0") == 0 || strstr(body, "xe_c_vs[78]") == 0 ||
        strstr(body, "xe_l16") == 0)
        return false;
    static const char k_main[] =
        "\nvoid main() {\n"
        "\tint vtx = gl_VertexID + int(xe_vertex.x);\n"
        "\tint pidx = vtx >> 2;\n"
        "\tint c = vtx & 3;\n"
        "\tuvec4 e0 = XE_VE_ELEMENT(0); uvec4 s0 = xe_stream[e0.x & 15u]; uint sw0 = XE_VE_STREAM_W(0, s0.w);\n"
        "\tint base = int((s0.x >> 2u) + (uint(pidx * int(sw0 & 0xFFFFu)) >> 2u));\n"
        "\tvec4 pos_sz = uintBitsToFloat(uvec4(\n"
        "\t\ttexelFetch(xe_vertex_buffer_0, base + 0).x, texelFetch(xe_vertex_buffer_0, base + 1).x,\n"
        "\t\ttexelFetch(xe_vertex_buffer_0, base + 2).x, texelFetch(xe_vertex_buffer_0, base + 3).x));\n"
        "\tif (!(pos_sz.w > 0.0)) {\n"
        "\t\tgl_Position = vec4(2.0, 2.0, 2.0, 1.0);\n"
        "\t\txe_l0 = vec4(0.0); xe_l1 = vec4(0.0); xe_l2 = vec4(0.0); xe_l16 = vec4(0.0); xe_l17 = vec4(0.0);\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tvec4 vel_asp = vec4(unpackHalf2x16(texelFetch(xe_vertex_buffer_0, base + 4).x),\n"
        "\t                    unpackHalf2x16(texelFetch(xe_vertex_buffer_0, base + 5).x));\n"
        "\tvec4 uv_rect = vec4(unpackUnorm2x16(texelFetch(xe_vertex_buffer_0, base + 10).x),\n"
        "\t                    unpackUnorm2x16(texelFetch(xe_vertex_buffer_0, base + 11).x));\n"
        "\tvec4 rot_hdr = vec4(unpackHalf2x16(texelFetch(xe_vertex_buffer_0, base + 12).x),\n"
        "\t                    unpackHalf2x16(texelFetch(xe_vertex_buffer_0, base + 13).x));\n"
        "\tvec4 col_a = unpackUnorm4x8(texelFetch(xe_vertex_buffer_0, base + 17).x);\n"
        "\tvec3 wp = pos_sz.x * xe_c_vs[33].xyz + pos_sz.y * xe_c_vs[34].xyz + pos_sz.z * xe_c_vs[35].xyz + xe_c_vs[36].xyz;\n"
        "\tfloat sx = (c == 1 || c == 2) ? 1.0 : -1.0;\n"
        "\tfloat sy = (c >= 2) ? 1.0 : -1.0;\n"
        "\tfloat asp = clamp(abs(vel_asp.w), 0.05, 16.0);\n"
        "\tvec2 center = unpackHalf2x16(texelFetch(xe_vertex_buffer_0, base + 14).x);\n"
        "\tint style = int(uintBitsToFloat(texelFetch(xe_vertex_buffer_0, base + 15).x) + 0.5);\n"
        "\tfloat lx = (sx + center.x) * pos_sz.w;\n"
        "\tfloat ly = (sy + center.y) * pos_sz.w * asp;\n"
        "\tvec3 right = -xe_c_vs[5].xyz;\n"
        "\tvec3 up = xe_c_vs[6].xyz;\n"
        "\tbool turn = true;\n"
        "\tif (style >= 2 && style <= 7) {\n"
        "\t\tvec3 trip = uintBitsToFloat(uvec3(texelFetch(xe_vertex_buffer_0, base + 6).x,\n"
        "\t\t\ttexelFetch(xe_vertex_buffer_0, base + 7).x, texelFetch(xe_vertex_buffer_0, base + 8).x));\n"
        "\t\tvec3 wt = trip.x * xe_c_vs[33].xyz + trip.y * xe_c_vs[34].xyz + trip.z * xe_c_vs[35].xyz;\n"
        "\t\tvec3 view = wp - xe_c_vs[7].xyz;\n"
        "\t\tvec3 axis = style == 4 ? vec3(0.0, 0.0, 1.0) : style == 6 ? xe_c_vs[35].xyz : wt;\n"
        "\t\tif (style == 5 || style == 7) {\n"
        "\t\t\tright = style == 5 ? vec3(1.0, 0.0, 0.0) : normalize(xe_c_vs[33].xyz);\n"
        "\t\t\tup = style == 5 ? vec3(0.0, 1.0, 0.0) : normalize(xe_c_vs[34].xyz);\n"
        "\t\t} else if (dot(axis, axis) > 1.0e-10) {\n"
        "\t\t\tfloat travel = length(axis);\n"
        "\t\t\taxis /= travel;\n"
        "\t\t\tvec3 side = cross(axis, view);\n"
        "\t\t\tif (dot(side, side) > 1.0e-12) {\n"
        "\t\t\t\tside = normalize(side);\n"
        "\t\t\t\tturn = false;\n"
        "\t\t\t\tif (style == 3) {\n"
        "\t\t\t\t\tright = side; up = cross(axis, side); turn = true;\n"
        "\t\t\t\t} else if (style == 2) {\n"
        "\t\t\t\t\t// along the travel: the sprite's length (x, size x aspect) plus the frame's travel behind it\n"
        "\t\t\t\t\tfloat hx = pos_sz.w * asp;\n"
        "\t\t\t\t\tlx = (sx > 0.0 ? hx : -hx - travel) + center.x * hx;\n"
        "\t\t\t\t\tly = (sy + center.y) * pos_sz.w;\n"
        "\t\t\t\t\tright = axis; up = side;\n"
        "\t\t\t\t} else {\n"
        "\t\t\t\t\tright = side; up = axis;\n"
        "\t\t\t\t}\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n"
        "\tvec2 rcs = turn ? clamp(rot_hdr.xy, vec2(-1.0), vec2(1.0)) : vec2(1.0, 0.0);\n"
        "\tfloat rx = lx * rcs.x - ly * rcs.y;\n"
        "\tfloat ry = lx * rcs.y + ly * rcs.x;\n"
        "\tvec4 p4 = vec4(wp + right * rx + up * ry, 1.0);\n"
        "\tvec4 oPos = vec4(dot(p4, xe_c_vs[0]), dot(p4, xe_c_vs[1]), dot(p4, xe_c_vs[2]), dot(p4, xe_c_vs[3]));\n"
        "\tfloat w = oPos.w;\n"
        "\tprecise vec4 xe_position = (oPos * xe_ndc_scale) + (xe_ndc_offset * w);\n"
        "\txe_position.w = w;\n"
        "#ifdef XE_USER_CLIP\n"
        "\txe_clip0 = vec4(dot(xe_position, xe_clip_planes[0]), dot(xe_position, xe_clip_planes[1]), dot(xe_position, xe_clip_planes[2]), dot(xe_position, xe_clip_planes[3]));\n"
        "\txe_clip1 = vec2(dot(xe_position, xe_clip_planes[4]), dot(xe_position, xe_clip_planes[5]));\n"
        "#endif\n"
        "\tfloat u = (sx > 0.0) ? uv_rect.z : uv_rect.x;\n"
        "\tfloat v = (sy > 0.0) ? uv_rect.y : uv_rect.w;\n"
        "\txe_l0 = vec4(u, v, u, v);\n"
        "\txe_l1 = vec4(0.0, rot_hdr.w, u, v);\n"
        "\txe_l2 = vec4(0.0, 0.0, 0.0, clamp(vel_asp.x, 0.0, 1.0));\n"
        "\txe_l16 = vec4(col_a.rgb * rot_hdr.z, col_a.a);\n"
        "\txe_l17 = vec4(0.0, 0.0, 0.0, max(w, 0.0));\n"
        "\tprecise vec4 xe_gl_position = vec4(xe_position.x, -xe_position.y, (xe_position.z * 2.0) - xe_position.w, xe_position.w);\n"
        "\tgl_Position = xe_gl_position;\n"
        "}\n";
    if (sizeof(k_main) > size)
        return false;
    memcpy(out, k_main, sizeof(k_main));
    return true;
}

// Leaf cards keep their own lighting. Test the original opacity (including c0.w) before the
// G-buffer load. Preserve both alpha outputs, fog terms and the guard protecting the bloom chain.
static const char k_leaf_lighting[] =
    "\nvoid main() {\n"
    "#ifdef XE_USER_CLIP\n"
    "\tif (any(lessThan(xe_clip0, vec4(0.0))) || any(lessThan(xe_clip1, vec2(0.0)))) discard;\n"
    "#endif\n"
    "\tvec4 st = xe_c_ps[98];\n"
    "\tvec2 uv = xe_l0.xy * st.xy + st.zw;\n"
    "\tvec2 off = uintBitsToFloat(0x3AC00000u) * uintBitsToFloat(xe_fetch_derived[0].zw);\n"
    "\tfloat bias = float(bitfieldExtract(int(xe_f[1].x), 12, 10)) * 0.03125;\n"
    "\tfloat mask = texture(xe_tf0_2d_s0, uv + off, bias).w * uintBitsToFloat(xe_fetch_derived[0].y);\n"
    "\tfloat alpha = mask * xe_c_ps[0].w;\n"
    "#if XE_ALPHA_TEST\n"
    "\tfloat ref = uintBitsToFloat(xe_alpha_test.y);\n"
    "\tuint op = xe_alpha_test.x;\n"
    "\tbool pass = ((alpha < ref) && ((op & 1u) != 0u)) || ((alpha == ref) && ((op & 2u) != 0u)) || "
    "((alpha > ref) && ((op & 4u) != 0u)) || op == 7u;\n"
    "\tif (!pass) discard;\n"
    "#endif\n"
    "\tivec2 p = ivec2(floor(gl_FragCoord.xy) + xe_c_ps[108].xy / xe_pixel_scale.xy);\n"
    "\tvec3 base = texelFetch(xe_tf10_2d_s2, p, 0).xyz * uintBitsToFloat(xe_fetch_derived[10].y);\n"
    "\tvec3 lit = max((base * xe_l1.xyz * xe_l16.xyz + xe_l17.xyz) * xe_c_ps[0].x, vec3(0.0));\n"
    "\tbool sr0 = (xe_b[1].x & 0x4000u) != 0u, sr1 = (xe_b[1].x & 0x8000u) != 0u;\n"
    "\thighp float inv_y = 1.0 / xe_c_ps[0].y;\n"
    "\tvec3 root = (sr0 || sr1) ? sqrt(lit) : lit;\n"
    "\tvec4 a = vec4(sr0 ? root : lit, alpha);\n"
    "\tvec4 b = vec4((sr1 ? root : lit) * (sr1 ? sqrt(abs(inv_y)) : inv_y), mask * xe_c_ps[0].z);\n"
    "\txe_color_0 = a * xe_color_exp_bias.x;\n"
    "\txe_color_1 = b * xe_color_exp_bias.y;\n"
    "}\n";

// Foliage albedo early-discard detection (HALO3_GLES_EARLY_ALPHA=1): f810 (shaders\foliage_templates\_0_1_0) samples
// tf0 (base), tf1 (detail), and tf2 (alpha .w) before discarding. Testing tf2.w first avoids tf0/tf1 on cut-out pixels.
bool is_foliage_albedo_fs(const s_shader *fragment, bool normal)
{
    return fragment != 0 && fragment->record.unit_count == 3 && has_alpha_test(fragment) &&
           has_unit(fragment, 0, k_shader_pack_glsl_unit_2d) && has_unit(fragment, 1, k_shader_pack_glsl_unit_2d) &&
           has_unit(fragment, 2, k_shader_pack_glsl_unit_2d) && (fragment->record.inputs & 3u) == 3u &&
           (normal || (fragment->record.inputs & ~3u) == 0u);
}

bool early_alpha_foliage_main(const char *body, char *out, size_t size, bool no_degamma, bool normal)
{
    if (strstr(body, "xe_tf0_2d_s0") == 0 || strstr(body, "xe_tf1_2d_s0") == 0 ||
        strstr(body, "xe_tf2_2d_s0") == 0 || strstr(body, "xe_c_ps[235]") == 0 ||
        strstr(body, "xe_c_ps[234]") == 0 || strstr(body, "xe_c_ps[99]") == 0 ||
        strstr(body, "xe_c_ps[98]") == 0 || strstr(body, "0x40930885u") == 0)
        return false;
    // Both the two-input and tangent-frame versions use the unperturbed normal. Require the same
    // translated UV, alpha and normal writes before substituting the two-target path. Other templates
    // with these three samplers keep their entire interface and original main.
    if (normal && (strstr(body, "vec4 t15 = xe_c_ps[235].xxxy;") == 0 ||
                   strstr(body, "vec4 t23 = xe_c_ps[234].xyyy;") == 0 ||
                   strstr(body, "vec4 t31 = xe_c_ps[99].xyyy;") == 0 ||
                   strstr(body, "vec4 t90 = vec4(0.0, 0.0, 0.0, t89.w);") == 0 ||
                   strstr(body, "vec4 t91 = r1;") == 0 || strstr(body, "0x3F000000u") == 0 ||
                   strstr(body, "oC1 = t106;") == 0 || strstr(body, "oC0.w = t123;") == 0 ||
                   strstr(body, "xe_color_1 = oC1 * xe_color_exp_bias.y;") == 0))
        return false;
    const char *dg2 = no_degamma ? "" : "\tif (xe_fetch_derived[2].x != 0u) s2 = mix(s2, xe_pwl_gamma_to_linear(s2), notEqual(uvec4(xe_fetch_derived[2].x) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n";
    const char *dg0 = no_degamma ? "" : "\tif (xe_fetch_derived[0].x != 0u) s0 = mix(s0, xe_pwl_gamma_to_linear(s0), notEqual(uvec4(xe_fetch_derived[0].x) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n";
    const char *dg1 = no_degamma ? "" : "\tif (xe_fetch_derived[1].x != 0u) s1 = mix(s1, xe_pwl_gamma_to_linear(s1), notEqual(uvec4(xe_fetch_derived[1].x) & uvec4(1u, 2u, 4u, 8u), uvec4(0u)));\n";
    const int n = snprintf(out, size,
        "\nvoid main() {\n"
        "#ifdef XE_USER_CLIP\n"
        "\tif (any(lessThan(xe_clip0, vec4(0.0))) || any(lessThan(xe_clip1, vec2(0.0)))) discard;\n"
        "#endif\n"
        "\tvec2 uv = xe_l0.xy;\n"
        "\tvec4 st2 = xe_c_ps[235];\n"
        "\tvec2 uv2 = uv * st2.xy + st2.zw;\n"
        "\tvec2 off2 = uintBitsToFloat(0x3AC00000u) * vec2(uintBitsToFloat(xe_fetch_derived[2].z), uintBitsToFloat(xe_fetch_derived[2].w));\n"
        "\tfloat lod2 = float(bitfieldExtract(int(xe_f[4].x), 12, 10)) * 0.03125;\n"
        "\tvec4 s2 = texture(xe_tf2_2d_s0, uv2 + off2, lod2);\n"
        "%s"
        "\tfloat alpha = s2.w * uintBitsToFloat(xe_fetch_derived[2].y);\n"
        "#if XE_ALPHA_TEST\n"
        "\tuint op = xe_alpha_test.x;\n"
        "\tfloat ref = uintBitsToFloat(xe_alpha_test.y);\n"
        "\tbool pass = ((alpha < ref) && ((op & 1u) != 0u)) || ((alpha == ref) && ((op & 2u) != 0u)) || ((alpha > ref) && ((op & 4u) != 0u)) || (op == 7u);\n"
        "\tif (!pass) discard;\n"
        "#endif\n"
        "\tvec2 uv0 = uv * xe_c_ps[99].xy + xe_c_ps[99].zw;\n"
        "\tvec2 off0 = uintBitsToFloat(0x3AC00000u) * vec2(uintBitsToFloat(xe_fetch_derived[0].z), uintBitsToFloat(xe_fetch_derived[0].w));\n"
        "\tfloat lod0 = float(bitfieldExtract(int(xe_f[1].x), 12, 10)) * 0.03125;\n"
        "\tvec4 s0 = texture(xe_tf0_2d_s0, uv0 + off0, lod0);\n"
        "%s"
        "\ts0.xyz *= uintBitsToFloat(xe_fetch_derived[0].y);\n"
        "\tvec2 uv1 = uv * xe_c_ps[234].xy + xe_c_ps[234].zw;\n"
        "\tvec2 off1 = uintBitsToFloat(0x3AC00000u) * vec2(uintBitsToFloat(xe_fetch_derived[1].z), uintBitsToFloat(xe_fetch_derived[1].w));\n"
        "\tfloat lod1 = float(bitfieldExtract(int(xe_f[2].z), 12, 10)) * 0.03125;\n"
        "\tvec4 s1 = texture(xe_tf1_2d_s0, uv1 + off1, lod1);\n"
        "%s"
        "\ts1.xyz *= uintBitsToFloat(xe_fetch_derived[1].y);\n"
        "\tvec3 rgb = s0.xyz * (s1.xyz * uintBitsToFloat(0x40930885u)) * xe_c_ps[98].xyz;\n"
        "\txe_color_0 = vec4(rgb, alpha) * xe_color_exp_bias.x;\n"
        "\txe_color_0 = mix(xe_color_0, vec4(0.0), isnan(xe_color_0));\n"
        "%s}\n", dg2, dg0, dg1, normal ?
        "\tvec4 packed_n = vec4(xe_l1.xyz * 0.5 + 0.5, alpha);\n"
        "\txe_color_1 = packed_n * xe_color_exp_bias.y;\n"
        "\txe_color_1 = mix(xe_color_1, vec4(0.0), isnan(xe_color_1));\n" : "");
    return n > 0 && (size_t)n < size;
}

bool identifier_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

// The number `s`..`e` spells (decimal digits only)
bool parse_digits(const char *s, const char *e, uint32_t *out)
{
    if (s >= e)
        return false;
    uint32_t v = 0;
    for (const char *q = s; q < e; q++) {
        if (*q < '0' || *q > '9')
            return false;
        v = v * 10u + (uint32_t)(*q - '0');
    }
    *out = v;
    return true;
}

// The literal index of "[n]" at `at` (before `end`)
bool parse_index(const char *at, const char *end, uint32_t *out)
{
    if (at >= end || *at != '[')
        return false;
    const char *close = (const char *)memchr(at + 1, ']', (size_t)(end - (at + 1)));
    return close != 0 && parse_digits(at + 1, close, out);
}

// The constant row or texture fetch an identifier reads (`id`, `n` characters; `after`..`end`: the text after it, its
// index), into `rows` (gles_albedo_live_rows' layout: the float rows by number; the fetch block's 48 constant rows,
// then the 32 derived ones; XeBoolLoop's uvec4 xe_b[2] in bool rows 0..1, xe_i[8] in 2..9). Without a literal index,
// every row it may read. False: neither.
bool note_row_read(const char *id, size_t n, const char *after, const char *end, s_gles_albedo_live *rows)
{
    uint32_t num = 0;
    if (n >= 7 && memcmp(id, "xe_tf", 5) == 0) {
        const char *u = (const char *)memchr(id + 5, '_', n - 5);
        if (u != 0 && parse_digits(id + 5, u, &num) && num < 32)
            rows->tf_mask |= 1u << num;
    } else if (n == 7 && (memcmp(id, "xe_c_ps", 7) == 0 || memcmp(id, "xe_c_vs", 7) == 0)) {
        uint64_t *const to = id[5] == 'p' ? rows->ps_rows : rows->vs_rows;
        if (parse_index(after, end, &num) && num < 256)
            to[num >> 6] |= 1ull << (num & 63u);
        else
            for (uint32_t k = 0; k < 4; k++)
                to[k] = ~0ull;
    } else if (n == 4 && memcmp(id, "xe_f", 4) == 0) {
        if (parse_index(after, end, &num) && num < 48)
            rows->fetch_rows[0] |= 1ull << num;
        else
            rows->fetch_rows[0] |= 0xffffffffffffull;
    } else if (n == 16 && memcmp(id, "xe_fetch_derived", 16) == 0) {
        if (parse_index(after, end, &num) && num < 32) {
            const uint32_t bit = 48u + num;
            rows->fetch_rows[bit >> 6] |= 1ull << (bit & 63u);
        } else {
            rows->fetch_rows[0] |= 0xffff000000000000ull;
            rows->fetch_rows[1] |= 0xffffull;
        }
    } else if (n == 4 && memcmp(id, "xe_b", 4) == 0) {
        if (parse_index(after, end, &num) && num < 2)
            rows->bool_rows |= 1ull << num;
        else
            rows->bool_rows |= 3ull;
    } else if (n == 4 && memcmp(id, "xe_i", 4) == 0) {
        if (parse_index(after, end, &num) && num < 8)
            rows->bool_rows |= 1ull << (2u + num);
        else
            rows->bool_rows |= 0xffull << 2;
    } else {
        return false;
    }
    return true;
}

// The XE_HANDHELD_* switches program_defines sets for a module's handheld programs whose blocks of handheld_main's text
// they keep: 1 XE_HANDHELD_PROBE (the probe in constants; fragment->handheld_probe, handheld_inputs'), 2
// XE_HANDHELD_ENV (the environment map)
uint32_t handheld_switches(const s_gles *g, const s_shader *fragment, uint32_t lightmap)
{
    if (lightmap != 0)
        return 0u;
    return (g->handheld_probe > 0.0f && fragment->handheld_probe ? 1u : 0u) |
           (g->handheld_bump && g->handheld_env > 0.0f && first_cube_fetch(fragment) != ~0u ? 2u : 0u);
}

// What handheld_main's text reads, in the #ifdef blocks a program keeps (`switches`: handheld_switches'; another
// switch's block counts as kept): the constant rows and textures (`rows`) and the interpolants (bit n: xe_l<n>).
void handheld_reads(const char *text, uint32_t switches, s_gles_albedo_live *rows, uint32_t *inputs)
{
    bool kept[8] = { true }, taken[8] = { true }; // (per #ifdef depth)
    uint32_t depth = 0;
    for (const char *line = text; *line != 0;) {
        const char *end = strchr(line, '\n');
        if (end == 0)
            end = line + strlen(line);
        if (strncmp(line, "#ifdef ", 7) == 0 && depth < 7) {
            const bool off = (strncmp(line + 7, "XE_HANDHELD_PROBE", 17) == 0 && (switches & 1u) == 0) ||
                             (strncmp(line + 7, "XE_HANDHELD_ENV", 15) == 0 && (switches & 2u) == 0);
            depth++;
            taken[depth] = !off;
            kept[depth] = kept[depth - 1] && taken[depth];
        } else if (strncmp(line, "#else", 5) == 0 && depth > 0) {
            taken[depth] = !taken[depth];
            kept[depth] = kept[depth - 1] && taken[depth];
        } else if (strncmp(line, "#endif", 6) == 0 && depth > 0) {
            depth--;
        } else if (kept[depth]) {
            for (const char *q = line; q < end;) {
                if (!identifier_char(*q)) {
                    q++;
                    continue;
                }
                const char *id = q;
                while (q < end && identifier_char(*q))
                    q++;
                uint32_t n = 0;
                if (q - id > 4 && memcmp(id, "xe_l", 4) == 0 && parse_digits(id + 4, q, &n) && n < 32)
                    *inputs |= 1u << n;
                else
                    note_row_read(id, (size_t)(q - id), q, end, rows);
            }
        }
        line = *end != 0 ? end + 1 : end;
    }
}

// The interpolants (bit n: xe_l<n>) handheld_main's main for `fragment` reads: the lightmap coordinate or the probe
// terms, and the fog. program_defines connects only these, so the vertex shader's other outputs become its globals
// and its compiler drops their work (the lighting vertex shaders compute normals, view vectors and more for the
// original lighting). The module's own inputs where handheld_main does not apply. Computed once per module, with the
// rows and textures the text reads (fragment->handheld_rows: the frontend uploads only these, gles_handheld_live_rows),
// from the text of the options that change them.
uint32_t handheld_inputs(s_gles *g, s_shader *fragment)
{
    if (__atomic_load_n(&fragment->handheld_inputs_known, __ATOMIC_ACQUIRE))
        return fragment->handheld_inputs;
    s_lock lock(&g->pack_lock);
    if (!fragment->handheld_inputs_known) {
        uint32_t mask = fragment->record.inputs;
        uint32_t sh_mask = 0;
        const char *text =
            fragment->pack != 0 ? (const char *)shader_pack_module_code(fragment->pack, fragment->module_index, 0) : 0;
        const char *body = text != 0 ? strchr(text, '\n') : 0;
        s_compile_options o = {};
        o.handheld_lightmap = handheld_lightmap(g, fragment);
        o.handheld_fog = g->handheld_fog;
        o.handheld_bump = g->handheld_bump;
        o.handheld_lm_sh = g->handheld_lm_sh;
        o.handheld_prt = module_bit(g->prt_modules, fragment);
        static char main_text[8192]; // (g->pack_lock held; compile()'s size)
        fragment->handheld_ok = body != 0 && handheld_main(body + 1, o, main_text, sizeof(main_text), &sh_mask);
        fragment->handheld_probe = fragment->handheld_ok && sh_mask == 0 && sh_constants(body + 1);
        char cube[64];
        uint32_t cube_fetch = 0;
        fragment->handheld_keep = g->handheld_keep_env && fragment->handheld_probe &&
                                  env_cube(body + 1, cube, sizeof(cube), &cube_fetch) != 0;
        // HALO3_GLES_HANDHELD_KEEP_FLAT (KB): a small module handheld_main would light with the flat ambient (no
        // lightmap, probe or SH terms found) keeps its own shader - the foliage template (811: albedo x its vertex
        // light, ~15 instructions) lost its light to the flat 0.5 and its exposure, while the decorators beside it kept
        // theirs: the jungle's leaves flat and dark, the ferns bright
        const size_t text_kb = text != 0 ? strlen(text) / 1024u : ~(size_t)0;
        if (fragment->handheld_ok && !fragment->handheld_keep && o.handheld_lightmap == 0 && sh_mask == 0 &&
            !fragment->handheld_probe && text_kb < g->handheld_keep_flat) {
            fragment->handheld_keep = true;
            log_text("handheld: module %u (%u KB, flat ambient) keeps its own lighting\n", fragment->module_index,
                     (unsigned)text_kb);
        }
        if (fragment->handheld_keep) {
            fragment->handheld_ok = false; // (nor merged: HALO3_GLES_SINGLE_PASS)
            fragment->handheld_probe = false;
        }
        if (fragment->handheld_ok) {
            mask = 0;
            handheld_reads(main_text, handheld_switches(g, fragment, o.handheld_lightmap), &fragment->handheld_rows,
                           &mask);
            fragment->handheld_rows.valid = 1u;
            mask &= fragment->record.inputs;
        }
        if (text != 0)
            shader_pack_module_release(fragment->pack, fragment->module_index);
        fragment->handheld_inputs = mask;
        fragment->handheld_sh_mask = sh_mask;
        __atomic_store_n(&fragment->handheld_inputs_known, true, __ATOMIC_RELEASE);
    }
    return fragment->handheld_inputs;
}

// Shared backward-liveness analyzer from oC0 / oDepth / discard on a no_normal albedo fragment shader.
// Computes the live xe_l<n> interpolant mask (out_live_l) and optionally the live texture fetch & UBO row masks
// (out_rows, for HALO3_GLSL_ROWS=2). Conservatively returns false on loops or unrecognized structure.
bool analyze_albedo_live(const char *text, uint32_t *out_live_l, s_gles_albedo_live *out_rows, bool normal_alpha = false)
{
    const char *main_at = text != 0 ? strstr(text, "\nvoid main()") : 0;
    if (main_at == 0)
        return false;
    struct s_line { const char *s; uint32_t len; int16_t cond_parent; int16_t else_if; };
    const uint32_t k_max_lines = 4096, k_max_t = 4096;
    s_line *lines = (s_line *)malloc(k_max_lines * sizeof(s_line));
    uint8_t *live_t = (uint8_t *)calloc(k_max_t, 1);
    uint8_t *live_cond = (uint8_t *)calloc(k_max_lines, 1);
    uint32_t nlines = 0;
    bool ok = lines != 0 && live_t != 0 && live_cond != 0;
    int16_t cstack[64];
    int ctop = 0, depth = 0;
    const char *p = main_at + 1;
    while (ok && *p != 0) {
        const char *nl = strchr(p, '\n');
        const char *e = nl != 0 ? nl : p + strlen(p);
        const char *ts = p;
        while (ts < e && (*ts == ' ' || *ts == '\t' || *ts == '\r'))
            ts++;
        const uint32_t tlen = (uint32_t)(e - ts);
        int open_b = 0, close_b = 0;
        for (const char *q = ts; q < e; q++) {
            if (*q == '{') open_b++;
            else if (*q == '}') close_b++;
        }
        const bool is_else = tlen >= 6 && strncmp(ts, "} else", 6) == 0;
        int16_t else_if = -1;
        if (is_else) {
            if (ctop > 0) {
                const int16_t prev = cstack[--ctop];
                if (prev >= 0)
                    else_if = prev;
            }
        } else if (close_b > 0 && open_b == 0) {
            if (ctop > 0)
                ctop--;
        }
        int16_t parent = -1;
        for (int k = ctop - 1; k >= 0; k--)
            if (cstack[k] >= 0) { parent = cstack[k]; break; }
        if (nlines >= k_max_lines) {
            ok = false;
            break;
        }
        lines[nlines] = { ts, tlen, parent, else_if };
        if (is_else) {
            if (ctop < 64)
                cstack[ctop++] = (int16_t)nlines;
        } else if (open_b > 0) {
            const bool is_if = (tlen >= 3 && strncmp(ts, "if ", 3) == 0) || (tlen >= 3 && strncmp(ts, "if(", 3) == 0);
            const bool is_loop = (tlen >= 6 && (strncmp(ts, "while ", 6) == 0 || strncmp(ts, "while(", 6) == 0)) ||
                                 (tlen >= 4 && (strncmp(ts, "for ", 4) == 0 || strncmp(ts, "for(", 4) == 0));
            if (is_loop)
                ok = false;
            else if (ctop < 64)
                cstack[ctop++] = is_if ? (int16_t)nlines : (int16_t)-1;
        }
        nlines++;
        depth += open_b - close_b;
        if (depth == 0 && nlines > 1)
            break;
        p = nl != 0 ? nl + 1 : e;
    }
    auto swiz_mask = [](const char *s, size_t n) -> uint8_t {
        if (n == 0) return 0xfu;
        uint8_t m = 0;
        for (size_t i = 0; i < n; i++) {
            if (s[i] == 'x') m |= 1u;
            else if (s[i] == 'y') m |= 2u;
            else if (s[i] == 'z') m |= 4u;
            else if (s[i] == 'w') m |= 8u;
        }
        return m != 0 ? m : 0xfu;
    };
    auto spec_bit = [](const char *s, size_t n) -> uint32_t {
        static const char *const k_names[] = { "xe_ps", "xe_p0", "xe_a0", "xe_aL", "xe_lc", "xe_lod", "xe_grad_h", "xe_grad_v" };
        for (uint32_t i = 0; i < 8; i++)
            if (strlen(k_names[i]) == n && memcmp(s, k_names[i], n) == 0)
                return 1u << i;
        return 0u;
    };
    uint8_t live_r[32] = {};
    uint32_t live_spec = 0, live_l = 0;
    bool saw_oc0 = false;
    auto mark_expr = [&](const char *s, uint32_t len, uint8_t need_r) {
        const char *q = s, *end = s + len;
        while (q < end && ok) {
            if (!identifier_char(*q)) { q++; continue; }
            const char *id_s = q;
            while (q < end && identifier_char(*q)) q++;
            const size_t id_n = (size_t)(q - id_s);
            const char *sw_s = 0;
            size_t sw_n = 0;
            if (q < end && *q == '.') {
                const char *r = q + 1;
                while (r < end && (*r == 'x' || *r == 'y' || *r == 'z' || *r == 'w')) r++;
                if (r > q + 1 && (r == end || !identifier_char(*r))) {
                    sw_s = q + 1;
                    sw_n = (size_t)(r - sw_s);
                }
            }
            uint32_t num = 0;
            if (id_n >= 2 && id_s[0] == 't' && parse_digits(id_s + 1, q, &num)) {
                if (num >= k_max_t) ok = false;
                else live_t[num] |= swiz_mask(sw_s, sw_n);
            } else if (id_n >= 2 && id_s[0] == 'r' && parse_digits(id_s + 1, q, &num) && num < 32) {
                live_r[num] |= sw_n != 0 ? swiz_mask(sw_s, sw_n) : need_r;
            } else if (id_n >= 5 && memcmp(id_s, "xe_l", 4) == 0 && parse_digits(id_s + 4, q, &num) && num < 32) {
                live_l |= 1u << num;
            } else if (out_rows != 0 && note_row_read(id_s, id_n, q, end, out_rows)) {
            } else {
                live_spec |= spec_bit(id_s, id_n);
            }
        }
    };
    auto mark_conds = [&](int16_t c) {
        while (c >= 0) {
            live_cond[c] = 1;
            c = lines[c].cond_parent;
        }
    };
    for (int i = (int)nlines - 1; i >= 0 && ok; i--) {
        const char *s = lines[i].s;
        const uint32_t len = lines[i].len;
        if (len == 0 || s[0] == '#' || (len >= 2 && s[0] == '/' && s[1] == '/'))
            continue;
        if (live_cond[i]) {
            mark_expr(s, len, 0xfu);
            if (lines[i].else_if >= 0)
                live_cond[lines[i].else_if] = 1;
            continue;
        }
        if (len >= 7 && memmem(s, len, "discard", 7) != 0 &&
            memmem(s, len, "xe_clip", 7) == 0 && memmem(s, len, "xe_alpha_test", 13) == 0) {
            mark_expr(s, len, 0xfu);
            mark_conds(lines[i].cond_parent);
            continue;
        }
        if ((len >= 3 && (strncmp(s, "if ", 3) == 0 || strncmp(s, "if(", 3) == 0)) ||
            (len >= 6 && strncmp(s, "} else", 6) == 0))
            continue;
        const char *eq = (const char *)memmem(s, len, " = ", 3);
        if (eq == 0)
            continue;
        const char *le = eq;
        while (le > s && (le[-1] == ' ' || le[-1] == '\t')) le--;
        const char *rs = eq + 3;
        const uint32_t rlen = (uint32_t)((s + len) - rs);
        const char *sw_s = 0;
        size_t sw_n = 0;
        const char *tok_e = le;
        for (const char *q = le; q > s; q--) {
            if (q[-1] == '.') {
                sw_s = q;
                sw_n = (size_t)(le - q);
                tok_e = q - 1;
                break;
            }
            if (!identifier_char(q[-1]))
                break;
        }
        const char *tok_s = tok_e;
        while (tok_s > s && identifier_char(tok_s[-1])) tok_s--;
        const size_t tok_n = (size_t)(tok_e - tok_s);
        uint32_t num = 0;
        if ((tok_n == 3 && memcmp(tok_s, "oC0", 3) == 0) || (tok_n == 6 && memcmp(tok_s, "oDepth", 6) == 0)) {
            saw_oc0 = true;
            mark_expr(rs, rlen, 0xfu);
            mark_conds(lines[i].cond_parent);
        } else if (normal_alpha && tok_n == 3 && memcmp(tok_s, "oC1", 3) == 0 && (swiz_mask(sw_s, sw_n) & 8u)) {
            // Mesh normals replace RGB only. Conservatively follow the whole RHS of a vector write.
            mark_expr(rs, rlen, 0xfu);
            mark_conds(lines[i].cond_parent);
        } else if (tok_n >= 2 && tok_s[0] == 't' && parse_digits(tok_s + 1, tok_e, &num)) {
            if (num >= k_max_t) { ok = false; break; }
            const uint8_t wm = swiz_mask(sw_s, sw_n);
            const uint8_t need = (uint8_t)(live_t[num] & wm);
            if (need != 0) {
                mark_expr(rs, rlen, sw_n == 0 ? need : 0xfu);
                mark_conds(lines[i].cond_parent);
            }
        } else if (tok_n >= 2 && tok_s[0] == 'r' && parse_digits(tok_s + 1, tok_e, &num) && num < 32 && tok_s == s) {
            const uint8_t wm = swiz_mask(sw_s, sw_n);
            if ((live_r[num] & wm) != 0) {
                if (lines[i].cond_parent < 0)
                    live_r[num] &= (uint8_t)~wm;
                mark_expr(rs, rlen, 0xfu);
                mark_conds(lines[i].cond_parent);
            }
        } else {
            const uint32_t sb = spec_bit(tok_s, tok_n);
            if (sb != 0 && (live_spec & sb) != 0) {
                mark_expr(rs, rlen, 0xfu);
                mark_conds(lines[i].cond_parent);
            }
        }
    }
    const bool good = ok && saw_oc0;
    if (good && out_live_l != 0)
        *out_live_l = live_l;
    free(lines);
    free(live_t);
    free(live_cond);
    return good;
}

// HALO3_GLES_ALBEDO_TRIM_VARYINGS: backward liveness from oC0 / oDepth / discard on a no_normal albedo fragment shader,
// returning the mask of xe_l<n> inputs actually needed (so the paired vertex shader drops dead tangent/normal outputs).
// Conservatively falls back to fragment->record.inputs on loops, memexport, or unrecognized structure.
uint32_t albedo_live_inputs(s_gles *g, s_shader *fragment, bool normal_alpha = false)
{
    s_lock lock(&g->pack_lock);
    if (fragment->albedo_live_known && fragment->albedo_live_alpha == normal_alpha)
        return fragment->albedo_live_inputs;
    uint32_t result = fragment->record.inputs;
    if ((fragment->record.flags & k_shader_pack_glsl_memexport) == 0 && fragment->pack != 0) {
        const char *text = (const char *)shader_pack_module_code(fragment->pack, fragment->module_index, 0);
        uint32_t live_l = 0;
        if (text != 0 && (!normal_alpha || strstr(text, "\txe_color_1 = oC1 * xe_color_exp_bias.y;")) &&
            analyze_albedo_live(text, &live_l, 0, normal_alpha))
            result = live_l & fragment->record.inputs;
        if (text != 0)
            shader_pack_module_release(fragment->pack, fragment->module_index);
    }
    fragment->albedo_live_inputs = result;
    fragment->albedo_live_alpha = normal_alpha;
    fragment->albedo_live_known = true;
    return result;
}

// HALO3_GLES_SINGLE_PASS: an albedo fragment shader's text (`body`: after its #version line) as part of a merged
// program, after the lighting shader's declarations: its identifiers xe_* (but the interpolants xe_l<n> and the clip
// distances, which the merged shader declares once) and Xe* (its blocks) renamed with "_a", main as xe_albedo_main
// (mediump: preceded by the precision statement), its texture units and block bindings + k_albedo_offset, its
// inputs' declarations and fallback constants dropped, its colour outputs plain globals. malloc'd; NULL: out of memory.
char *albedo_text(const char *body, bool mediump)
{
    const size_t length = strlen(body);
    char *out = (char *)malloc(length * 2 + 256);
    if (out == 0)
        return 0;
    size_t n = 0;
    auto emit = [&](const char *s, size_t count) {
        memcpy(out + n, s, count);
        n += count;
    };
    for (const char *line = body; *line != 0;) {
        const char *next = strchr(line, '\n');
        const size_t line_length = next != 0 ? (size_t)(next - line) + 1 : strlen(line);
        char text[512];
        const size_t copied = line_length < sizeof(text) ? line_length : sizeof(text) - 1;
        memcpy(text, line, copied);
        text[copied] = '\0';
        // the inputs (interpolants, clip distances) and their fallback constants: the merged shader's own
        if (strstr(text, ") in highp vec") != 0 || strstr(text, "const highp vec4 xe_l") != 0) {
            line += line_length;
            continue;
        }
        if (mediump && strncmp(text, "void main()", 11) == 0)
            emit("precision mediump float;\n", 25);
        size_t i = 0;
        // a colour output ("layout(location = N) out highp vec4 xe_color_N;"): a plain global
        if (strncmp(text, "layout(location = ", 18) == 0 && strstr(text, ") out ") != 0)
            i = (size_t)(strstr(line, ") out ") - line) + strlen(") out ");
        while (i < line_length) {
            const char c = line[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
                size_t j = i;
                while (j < line_length && identifier_char(line[j]))
                    j++;
                const char *token = line + i;
                const size_t token_length = j - i;
                emit(token, token_length);
                bool interpolant = token_length > 4 && strncmp(token, "xe_l", 4) == 0;
                for (size_t k = 4; interpolant && k < token_length; k++)
                    interpolant = token[k] >= '0' && token[k] <= '9';
                const bool clip = token_length == 8 && strncmp(token, "xe_clip", 7) == 0;
                if (token_length == 4 && strncmp(token, "main", 4) == 0) {
                    n -= 4;
                    emit("xe_albedo_main", 14);
                } else if (token_length == 7 && strncmp(token, "binding", 7) == 0) {
                    // "binding = N": N + k_albedo_offset
                    size_t k = j;
                    while (k < line_length && (line[k] == ' ' || line[k] == '='))
                        k++;
                    if (k < line_length && line[k] >= '0' && line[k] <= '9') {
                        emit(line + j, k - j);
                        char *end = 0;
                        const unsigned long binding = strtoul(line + k, &end, 10);
                        char number[16];
                        const int written = snprintf(number, sizeof(number), "%lu", binding + k_albedo_offset);
                        emit(number, (size_t)written);
                        j = (size_t)(end - line);
                    }
                } else if (!interpolant && !clip &&
                           ((token_length > 3 && strncmp(token, "xe_", 3) == 0) ||
                            (token_length > 2 && token[0] == 'X' && token[1] == 'e'))) {
                    emit("_a", 2);
                }
                i = j;
            } else if (c >= '0' && c <= '9') { // (a number: 0x3F800000u, 1.5e-3, ...: copied as it is)
                size_t j = i;
                while (j < line_length && (identifier_char(line[j]) || line[j] == '.'))
                    j++;
                emit(line + i, j - i);
                i = j;
            } else {
                emit(line + i, 1);
                i++;
            }
        }
        line += line_length;
    }
    out[n] = '\0';
    return out;
}

uint64_t fnv64(uint64_t hash, const void *data, size_t size);
const uint64_t k_fnv_basis = 0xcbf29ce484222325ull; // FNV-1a's offset basis

// Match a translated block across materials. Ignore indentation and the starting number of
// the SSA temporaries, but include every reference relative to the first, and all swizzles.
uint64_t translated_block_key(const char *s, const char *end)
{
    uint64_t key = k_fnv_basis;
    uint32_t base = ~0u;
    while (s < end) {
        const char c = *s++;
        if (c != '\t')
            key = fnv64(key, &c, 1);
        if (c != 't' || s == end || *s < '0' || *s > '9')
            continue;
        uint32_t t = 0;
        while (s < end && *s >= '0' && *s <= '9')
            t = 10 * t + (*s++ - '0');
        if (base == ~0u)
            base = t;
        const uint32_t relative = t - base;
        key = fnv64(key, &relative, sizeof(relative));
    }
    return key;
}

// As in handheld_main, target 1 is the same RGB divided by c0.y. Check the entire sequence
// from "xe_c_ps[0].y;" through both flag tests, then replace only the tests. This leaves the
// independent alpha calculations and the non-sqrt path in the original translated code.
bool shared_material_encode(const char *from, const char **start, const char **end, char *out, size_t size)
{
    const char *a = strstr(from, "if (((xe_b[1].x & 0x00004000u)");
    const char *b = a ? strstr(a, "if (((xe_b[1].x & 0x00008000u)") : 0;
    const char *stop = b ? strchr(b, '}') : 0;
    if (!stop)
        return false;
    const char *at = strstr(from, "xe_c_ps[0].y;");
    if (!at || at >= a || stop - at > 2700)
        return false;
    const char *first, *second;
    switch (translated_block_key(at, stop + 1)) {
    case 0x291b3801405305b1ull: first = "r1.xyz"; second = "r0.yzw"; break;
    case 0xc758a5a4a8ec819full: first = "r3.yzw"; second = "r4.xyz"; break;
    case 0x70a1a73010f8549full: first = "r0.xyz"; second = "r1.xyz"; break;
    case 0xd0fcadb805316209ull: first = "r1.xyz"; second = "r0.xyz"; break;
    default: return false;
    }
    *start = a;
    *end = stop + 1;
    int n = snprintf(out, size,
        "{\n\t\tbool sr0 = (xe_b[1].x & 0x4000u) != 0u, sr1 = (xe_b[1].x & 0x8000u) != 0u;\n"
        "\t\tvec3 root = (sr0 || sr1) ? sqrt(abs(%s)) : %s;\n"
        "\t\tif (sr0) %s = root;\n"
        "\t\tif (sr1) %s = root * sqrt(abs(1.0 / xe_c_ps[0].y));\n\t}",
        first, first, first, second);
    return n > 0 && (size_t)n < size;
}

// The translator emits two copies of the three-channel extinction code, each behind several
// predicates. Only the two integrated densities differ. Match the entire block (including the
// register assignments) so another translation or another fog model stays on the original path.
// The key covers xe_c_vs[233].w through the last inscatter write, excluding the closing newline.
bool shared_vertex_fog(const char *from, const char **start, const char **end, char *out, size_t size)
{
    const char *at = strstr(from, "xe_c_vs[233].w;");
    const char *last = at ? strstr(at, "xe_c_vs[234].xyzz;") : 0;
    const char *stop = last ? strstr(last, "\n\t}") : 0;
    if (!stop)
        return false;
    struct s_layout {
        uint64_t key;
        const char *ray, *extinction, *scatter, *channels;
    };
    static const s_layout layouts[] = {
        { 0x416f8dd1bf6927f6ull, "r12", "r3.xyz", "r0.xyz", "xyz" },
        { 0x8180cbab4ee16577ull, "r3",  "r1.xyz", "r0.xyz", "xyz" },
        { 0x7648e7f425d10208ull, "r9",  "r5.xyz", "r0.xyz", "xyz" },
        { 0x48cdc5f873a8a893ull, "r8",  "r3.xyz", "r0.xyz", "xyz" },
        { 0xb6876651bc9f9332ull, "r8",  "r2.xyz", "r0.xyz", "xyz" },
        { 0x4bfd0284428cd3a9ull, "r2",  "r0.yzw", "r1.xyz", "yzx" },
    };
    const uint64_t key = fnv64(k_fnv_basis, at, (size_t)(stop - at));
    for (const s_layout &layout : layouts) {
        if (key != layout.key)
            continue;
        // At this point r0.yz are vertex and camera heights relative to the fog base, r0.w the
        // biased distance. Keep the near-horizontal limit, the two scale heights and the phase
        // function. Only density varies across the branch. None of these registers feed position.
        const char *distance = strstr(at, "\tr0.w = ");
        if (!distance || !(*start = strchr(distance, '\n')) || *start >= stop)
            return false;
        *end = stop;
        int n = snprintf(out, size,
            "\n\t\thighp vec2 h = max(r0.zy, vec2(0.0));\n"
            "\t\thighp float d = min(max(r0.w, 0.0), xe_c_vs[234].w);\n"
            "\t\thighp vec2 scale = vec2(xe_c_vs[237].w, xe_c_vs[238].w);\n"
            "\t\thighp vec2 inv_scale = 1.0 / scale;\n"
            "\t\thighp vec2 eye = exp2((-h.x * uintBitsToFloat(0x3FB8AA3Bu)) * inv_scale);\n"
            "\t\thighp float dh = h.x - h.y;\n"
            "\t\thighp vec2 density = eye * d;\n"
            "\t\tif (dh * dh > uintBitsToFloat(0x3A83126Fu)) {\n"
            "\t\t\thighp vec2 surface = exp2((-h.y * uintBitsToFloat(0x3FB8AA3Bu)) * inv_scale);\n"
            "\t\t\tdensity = (scale * ((surface - eye) * d)) * (1.0 / dh);\n"
            "\t\t}\n"
            "\t\thighp vec3 ext = exp2(-(density.x * xe_c_vs[236].%s + density.y * xe_c_vs[235].xyz));\n"
            "\t\thighp vec3 terms = %s.zxy * xe_c_vs[233].zxy;\n"
            "\t\thighp float mu = (terms.x + terms.y) + terms.z;\n"
            "\t\thighp float phase = exp2(-1.5 * log2(abs(mu * xe_c_vs[15].x + xe_c_vs[235].w)));\n"
            "\t\t%s = ext;\n"
            "\t\t%s = (((1.0 + mu * mu) * xe_c_vs[237].xyz + phase * xe_c_vs[238].xyz) * xe_c_vs[234].xyz) * (1.0 - ext);",
            layout.channels, layout.ray, layout.extinction, layout.scatter);
        return n > 0 && (size_t)n < size;
    }
    return false;
}

// One stage of program `options`' program: the module's text with `defines` after its #version line, rewritten as the
// options say. The module's text is decompressed for the call and freed again (the pack's cache of it would hold
// 144 MB).
GLuint compile(s_gles *g, GLenum type, const s_shader *shader, const char *defines, const s_compile_options &options)
{
    pthread_mutex_lock(&g->pack_lock);
    const char *text = (const char *)shader_pack_module_code(shader->pack, shader->module_index, 0);
    const char *body = text != 0 ? strchr(text, '\n') : 0;
    if (text == 0 || strncmp(text, "#version", 8) != 0 || body == 0) {
        log_text("module %u: %s\n", shader->module_index, text == 0 ? shader_pack_last_error() : "no #version line");
        if (text != 0)
            shader_pack_module_release(shader->pack, shader->module_index);
        pthread_mutex_unlock(&g->pack_lock);
        return 0;
    }
    body++;
    // XE_EXPERIMENT_MEDIUMP (program_defines: HALO3_GLES_MEDIUMP, less the HALO3_GLES_HIGHP_LIST modules, which
    // overflowed it: the Covenant's water drew white on the Mali): main's temporaries at mediump (blocks, inputs and
    // helpers stay highp: blocks shared with the vertex stage must match); the Mali's register pressure (half the
    // fragment shaders spill) drops; texture coordinates lose precision.
    // XE_NAN_GUARD (programs without the zero rule): main becomes a function, the new main writes its color outputs
    // with NaN as 0. Without the zero rule 0 * inf is NaN, and at mediump small values flush to 0 (a 1/x of one is
    // inf): on the Mali a fixed band of NaN pixels at the top and left reached the bloom chain and covered the screen
    // edges with garbage.
    // XE_HANDHELD_LIGHTING: the module's declarations with handheld_main's main.
    // XE_MEDIUMP_VARYINGS (HALO3_GLES_MEDIUMP_VARYINGS, material programs): the interpolants at mediump in both
    // stages; the Mali stores a vertex's outputs at their precision (half the bytes to write and read back) and
    // interpolates fp16 faster. The textures are small enough (HALO3_GLES_TEXTURE_MAX) for fp16 coordinates.
    const bool fragment = type == GL_FRAGMENT_SHADER, vertex_stage = type == GL_VERTEX_SHADER;
    const bool mediump = fragment && options.mediump, handheld = fragment && options.handheld;
    const bool nan_guard = fragment && options.nan_guard, varyings = options.varyings;
    const bool no_normal = fragment && options.no_normal, post_guard = fragment && options.post_guard;
    const bool static_foliage = vertex_stage && options.static_foliage;
    const char *main_at = strstr(body, "\nvoid main()");
    static char handheld_text[8192]; // (g->pack_lock held)
    bool replaced = false;
    if (main_at != 0) {
        if (handheld)
            replaced = handheld_main(body, options, handheld_text, sizeof(handheld_text));
        else if (fragment && options.handheld_water)
            replaced = handheld_water_fs_main(shader, body, handheld_text, sizeof(handheld_text),
                                              options.no_shader_degamma, options.scene_edge);
        else if (vertex_stage && options.handheld_water)
            replaced = handheld_water_vs_main(body, handheld_text, sizeof(handheld_text));
        else if (vertex_stage && options.handheld_particle)
            replaced = handheld_particle_vs_main(body, handheld_text, sizeof(handheld_text));
        else if (fragment && options.early_alpha)
            replaced = early_alpha_foliage_main(body, handheld_text, sizeof(handheld_text), options.no_shader_degamma,
                                                 !no_normal);
    }
    // HALO3_GLES_SINGLE_PASS: the albedo shader merged in (albedo_text), after the lighting shader's declarations, with
    // the interpolants only it reads declared here
    const s_shader *const albedo = fragment && replaced && handheld ? options.albedo : 0;
    const char *albedo_module = 0;
    char *albedo_part = 0;
    s_text *albedo_inputs = 0;
    if (albedo != 0) {
        albedo_module = (const char *)shader_pack_module_code(albedo->pack, albedo->module_index, 0);
        const char *albedo_body = albedo_module != 0 ? strchr(albedo_module, '\n') : 0;
        albedo_part = albedo_body != 0 ? albedo_text(albedo_body + 1, mediump) : 0;
        albedo_inputs = (s_text *)calloc(1, sizeof(s_text));
        if (albedo_part == 0 || albedo_inputs == 0) {
            log_text("module %u: the merged albedo module %u is not available\n", shader->module_index,
                     albedo->module_index);
            free(albedo_part);
            free(albedo_inputs);
            if (albedo_module != 0)
                shader_pack_module_release(albedo->pack, albedo->module_index);
            shader_pack_module_release(shader->pack, shader->module_index);
            pthread_mutex_unlock(&g->pack_lock);
            return 0;
        }
        for (uint32_t n = 0; n < 32; n++)
            if ((albedo->record.inputs & ~shader->record.inputs) & (1u << n))
                albedo_inputs->add("#ifdef XE_LOC_L%u\nlayout(location = XE_LOC_L%u) in highp vec4 xe_l%u;\n#else\n"
                                   "const highp vec4 xe_l%u = vec4(0.0);\n#endif\n", n, n, n, n);
        albedo_inputs->data[albedo_inputs->size] = '\0';
    }
    const uint32_t pwl_encode = fragment && !replaced ? options.pwl_encode : 0u;
    const bool guard = fragment && (((nan_guard || post_guard) && !replaced) || pwl_encode != 0);
    const bool leaf = fragment && options.leaf_lighting && main_at && !replaced &&
                      strstr(body, " xe_tf0_2d_s0;") && strstr(body, " xe_tf10_2d_s2;") &&
                      strstr(body, "xe_c_ps[108].xyyy") && strstr(body, "xe_c_ps[98].xyyy") &&
                      strstr(body, "xe_pixel_scale.xy") && strstr(body, "r2 = xe_l16;") &&
                      strstr(body, "r3 = xe_l17;") && strstr(body, "oC1 = t133;");
    // The stage's text as parts (GL joins them; nothing is copied): the #version line, the defines, then the
    // module's text with the options' rewrites spliced in.
    const GLsizei k_parts = 320; // (up to ~160 with vfetch bounds + varyings + SH/wind/loop splices, plus attributes)
    GLint lengths[k_parts];
    const char *parts[k_parts];
    char epilogue[1536]; // (a part: it must live until glShaderSource)
    char encode_text[384];
    char fog_text[1280];
    char sh_splices[3][48];
    uint32_t sh_splice_count = 0;
    GLsizei count = 0;
    auto part = [&](const char *s, GLint n) {
        if (count < k_parts) {
            parts[count] = s;
            lengths[count] = n;
            count++;
        }
    };
    part(text, (GLint)(body - text));
    part(defines, -1);
    if (main_at == 0) {
        part(body, -1);
    } else {
        // a rewrite: the text up to `at`, then `with` in place of the `cut` bytes there
        const char *from = body;
        auto splice = [&](const char *at, size_t cut, const char *with) {
            if (at >= from && count + 3 < k_parts) {
                part(from, (GLint)(at - from));
                part(with, -1);
                from = at + cut;
            }
        };
        // Native attributes enter as floats. add_vertex_spec supplies the old raw-word names to the
        // translated fetches, which retain their swizzles and the very same position expressions.
        if (vertex_stage && options.native_attrs != 0) {
            const char *const decl = " in highp uvec4 xe_attr_";
            for (const char *at = strstr(from, decl); at != 0 && at < main_at;
                 at = strstr(at + 1, decl)) {
                const uint32_t k = (uint32_t)strtoul(at + strlen(decl), 0, 10);
                if (k < 32 && (options.native_attrs & (1u << k)))
                    splice(at, strlen(decl), " in highp vec4 xe_native_");
            }
        }
        // the declarations (XE_MEDIUMP_VARYINGS: "...) out highp vec4 xe_l" with mediump for highp)
        if (varyings) {
            const char *const keep = vertex_stage ? ") out " : ") in ";
            char pattern[32];
            snprintf(pattern, sizeof(pattern), "%shighp vec4 xe_l", keep);
            for (const char *at = strstr(from, pattern); at != 0 && at < main_at; at = strstr(from, pattern))
                splice(at + strlen(keep), strlen("highp"), "mediump");
        }
        // XE_NO_NORMAL_OUTPUT: colour output 1 (the albedo pass's normal) a global: its bump sampling and maths and the
        // vertex shader's tangent frame are dead code (the outputs follow the inputs in the text)
        const char *const normal = "layout(location = 1) out highp vec4 xe_color_1;";
        const char *normal_at = no_normal ? strstr(from, normal) : 0;
        if (normal_at != 0 && normal_at < main_at)
            splice(normal_at, strlen(normal), "highp vec4 xe_color_1;");
        // XE_NO_SHADER_DEGAMMA: textures with GPUSIGN_GAMMA are linearized on upload / by hardware sRGB
        // (HALO3_HW_SRGB_TEX=1), so the shader's PWL degamma becomes an identity and Mali DCE drops its branch.
        if (fragment && options.no_shader_degamma) {
            const char *pwl_at = strstr(from, "vec4 xe_pwl_gamma_to_linear(");
            const char *pwl_end = pwl_at != 0 && pwl_at < main_at ? strchr(pwl_at, '}') : 0;
            if (pwl_end != 0 && pwl_end < main_at)
                splice(pwl_at, (size_t)(pwl_end + 1 - pwl_at), "vec4 xe_pwl_gamma_to_linear(vec4 g) { return g; }");
        }
        part(from, (GLint)(main_at - from));
        from = main_at;
        if (albedo != 0) {
            part("\n", -1);
            part(albedo_inputs->data, -1);
            part(albedo_part, -1);
        }
        if (replaced && handheld && options.handheld_alpha) { // (the module's main as xe_original_main: handheld_main calls it)
            part("\n#define main xe_original_main", -1);
            part(from, -1);
            part("\n#undef main\n", -1);
        }
        if (mediump)
            part("\nprecision mediump float;", -1);
        if (fragment && options.scene_edge) // (x, y: the scene's share of its targets)
            part("\nuniform highp vec4 xe_scene_edge;", -1); // (z, w: the last texel centre inside the scene)
        const bool scene_uv = fragment && options.scene_uv && !replaced;
        if (scene_uv) // (x, y: the scene's share of the texture, z, w: the last coordinates inside it)
            part("\nuniform highp vec4 xe_scene0, xe_scene1, xe_scene2, xe_scene3;\n"
                 "highp vec2 xe_scene_uv(highp vec4 s, highp float u, highp float v) "
                 "{ return min(vec2(u, v) * s.xy, s.zw); }", -1);
        if (guard)
            part("\n#define main xe_main_body", -1);
        if (!replaced) {
            // XE_NO_VFETCH_BOUNDS (vertex): drop per-word bounds checks inside bound xe_attr_* vfetch blocks
            if (vertex_stage && options.no_vfetch_bounds && options.vspec_bound_mask != 0) {
                bool in_attr = false;
                char buf[192];
                for (const char *line = from; line != 0;) {
                    const char *next = strchr(line + 1, '\n');
                    const char *lt = line_text(line, buf, sizeof(buf));
                    unsigned k = 0, a = 0, b = 0, c = 0, d = 0;
                    if (sscanf(lt, " // vfetch: vertex element %u", &k) == 1) {
                        in_attr = false;
                        if (k < 32 && (options.vspec_bound_mask & (1u << k)) != 0) {
                            char attr_pat[24];
                            snprintf(attr_pat, sizeof(attr_pat), "xe_attr_%u.", k);
                            const char *next_vf = next != 0 ? strstr(next, "// vfetch:") : 0;
                            const char *attr_at = next != 0 ? strstr(next, attr_pat) : 0;
                            in_attr = attr_at != 0 && (next_vf == 0 || attr_at < next_vf);
                        }
                    } else if (in_attr && sscanf(lt, " bool t%u = t%u && (t%u <= t%u);", &a, &b, &c, &d) == 4) {
                        const char *eq = strstr(line, " = ");
                        const char *semi = eq != 0 ? strchr(eq, ';') : 0;
                        if (eq != 0 && semi != 0 && (next == 0 || semi < next))
                            splice(eq + 3, (size_t)(semi - (eq + 3)), "true");
                    }
                    line = next;
                }
            }
            // XE_STATIC_FOLIAGE: the wind amplitude read ("xe_c_vs[251].xxxx", once in every foliage vertex shader) zero
            const char *const wind = "xe_c_vs[251].xxxx";
            const char *wind_at = static_foliage ? strstr(from, wind) : 0;
            if (wind_at != 0) {
                // The position's homogeneous one is encoded as abs(sin(phase)) >= 0. Setting
                // amplitude to zero alone can keep the phase alive through that comparison.
                // At zero amplitude any finite phase gives the same displacement and w.
                const char *a = strstr(from, " = sin(");
                const char *b = a ? strstr(a + 1, " = sin(") : 0;
                const char *ae = a ? strchr(a, ';') : 0;
                const char *be = b ? strchr(b, ';') : 0;
                if (ae && be && ae < b && be < wind_at && !strstr(be, " = sin(") && count + 8 < k_parts) {
                    splice(a + 3, (size_t)(ae - (a + 3)), "0.0");
                    splice(b + 3, (size_t)(be - (b + 3)), "0.0");
                }
                splice(wind_at, strlen(wind), "vec4(0.0)");
            }
            if (vertex_stage && options.shared_fog) {
                const char *start, *stop;
                if (shared_vertex_fog(from, &start, &stop, fog_text, sizeof(fog_text)))
                    splice(start, (size_t)(stop - start), fog_text);
            }
            // XE_HANDHELD_OPT (vertex): SH interpolants only read .x in handheld_main; zero .yzw so directional SH dies
            if (vertex_stage && options.sh_x_mask != 0) {
                for (uint32_t n = 0; n < 32 && sh_splice_count < 3; n++) {
                    if ((options.sh_x_mask & (1u << n)) == 0)
                        continue;
                    char pat[24];
                    snprintf(pat, sizeof(pat), "\txe_l%u = o", n);
                    const char *at = strstr(from, pat);
                    if (at == 0)
                        continue;
                    const char *rhs = at + strlen(pat) - 1; // points to 'o'
                    const char *semi = strchr(rhs, ';');
                    unsigned out_reg = 0;
                    if (semi != 0 && sscanf(rhs, "o%u;", &out_reg) == 1) {
                        snprintf(sh_splices[sh_splice_count], sizeof(sh_splices[0]),
                                 "vec4(o%u.x, 0.0, 0.0, 0.0)", out_reg);
                        splice(rhs, (size_t)(semi - rhs), sh_splices[sh_splice_count++]);
                    }
                }
            }
            // XE_NO_TRANS_LIGHTS (fragment): zero dynamic point-light loop counts (xe_i[N] & 0xFFu) in Pass-3 materials
            if (fragment && options.no_trans_lights) {
                for (const char *scan = from; (scan = strstr(scan, " = xe_i[")) != 0; scan++) {
                    const char *nl = strchr(scan, '\n');
                    if (nl == 0)
                        break;
                    const char *nl2 = strchr(nl + 1, '\n');
                    char buf[192];
                    const char *lt = line_text(nl, buf, sizeof(buf));
                    unsigned a = 0, b = 0;
                    if (sscanf(lt, " uint t%u = t%u & 0xFFu;", &a, &b) == 2) {
                        const char *eq = strstr(nl, " = ");
                        const char *semi = eq != 0 ? strchr(eq, ';') : 0;
                        if (eq != 0 && semi != 0 && (nl2 == 0 || semi < nl2)) {
                            splice(eq + 3, (size_t)(semi - (eq + 3)), "0u");
                            scan = from;
                        }
                    }
                }
            }
        }
        // normalize(M * normalize(n)) = normalize(M * n) for a nonzero normal and linear M.
        // Match from the tangent-space inverse length through the world-space unit vector.
        // Keep both normal textures and the reconstructed Z, dropping only the first scale.
        if (fragment && !replaced && options.normalize_once) {
            const char *packed = strstr(from, "\toC1.xyz = ");
            const char *a = 0, *b = 0;
            for (const char *p = from; packed && (p = strstr(p, " = inversesqrt(")) && p < packed; p++) {
                a = b;
                b = p;
            }
            const char *world = a ? strstr(b, "\tr0.xyz = ") : 0;
            const char *stop = world ? strchr(world, ';') : 0;
            if (stop && stop < packed && stop - a < 2400) {
                const uint64_t key = translated_block_key(a, stop + 1);
                if (key == 0xf523295d86ea37f3ull || key == 0x9e01903ec54afb35ull)
                    splice(a, (size_t)(strchr(a, ';') - a), " = 1.0");
            }
        }
        // These templates use xe_l1 for the world-space mesh normal and xe_l2/3 for the rest of
        // the tangent frame. Keep the original alpha, exponent bias, colour and discard. Lighting
        // normalizes after unpacking. The linker can now remove normal-only textures and tangents.
        if (fragment && !replaced && options.mesh_normal) {
            const char *at = strstr(from, "\txe_color_1 = oC1 * xe_color_exp_bias.y;");
            if (at && strstr(body, " xe_l1;"))
                splice(at + strlen("\txe_color_1 = "), 3, "vec4(xe_l1.xyz * 0.5 + 0.5, oC1.w)");
        }
        if (fragment && options.shared_encode && !replaced) {
            const char *start, *stop;
            if (shared_material_encode(from, &start, &stop, encode_text, sizeof(encode_text)))
                splice(start, (size_t)(stop - start), encode_text);
        }
        if (scene_uv) {
            static const char *const k_call[k_scene_fetches] = { "xe_scene_uv(xe_scene0, ", "xe_scene_uv(xe_scene1, ",
                                                                 "xe_scene_uv(xe_scene2, ", "xe_scene_uv(xe_scene3, " };
            for (const char *at = from; (at = strstr(at, "texture(xe_tf")) != 0; at++) {
                unsigned fetch = 0, variant = 0;
                int length = 0;
                if (sscanf(at, "texture(xe_tf%u_2d_s%u, vec2(%n", &fetch, &variant, &length) == 2 && length != 0 &&
                    fetch < k_scene_fetches)
                    splice(at + length - 5, 5, k_call[fetch]);
            }
        }
        part(leaf ? k_leaf_lighting : (replaced ? handheld_text : from), -1);
        // XE_NAN_GUARD / XE_POST_GUARD: main is xe_main_body; the new main writes the colour outputs with NaN as 0
        // (and, the post guard, infinities clamped)
        if (guard) {
            // XE_PWL_ENCODE: the four lines meet at 64, 128, 512 in ten-bit linear units. Their slopes
            // decrease, so taking the minimum selects the segment without three step/scale computations.
            // The offsets are integers: include them before the common truncation and UNORM conversion.
            size_t n = (size_t)snprintf(epilogue, sizeof(epilogue), "\n#undef main\n%svoid main() {\n\txe_main_body();\n",
                                        pwl_encode == 0 ? "" :
                                        "highp vec3 xe_pwl_encode(highp vec3 v) {\n"
                                        "\thighp vec3 x = clamp(v, 0.0, 1.0) * 1023.0;\n"
                                        "\thighp vec3 code = min(min(x, x * 0.5 + 32.0), "
                                        "min(x * 0.25 + 64.0, x * 0.125 + 128.0));\n"
                                        "\treturn trunc(code + 1.0 / 64.0) * (1.0 / 255.0);\n}\n");
            for (uint32_t c = 0; c < 4 && n < sizeof(epilogue); c++) {
                char declared[48];
                snprintf(declared, sizeof(declared), " vec4 xe_color_%u;", c);
                if (strstr(body, declared) == 0)
                    continue;
                if (nan_guard || post_guard)
                    n += (size_t)snprintf(epilogue + n, sizeof(epilogue) - n,
                                          "\txe_color_%u = %smix(xe_color_%u, vec4(0.0), isnan(xe_color_%u))%s;\n", c,
                                          post_guard ? "clamp(" : "", c, c,
                                          post_guard ? ", vec4(-65000.0), vec4(65000.0))" : "");
                if ((pwl_encode >> c) & 1u)
                    n += (size_t)snprintf(epilogue + n, sizeof(epilogue) - n,
                                          "\txe_color_%u = vec4(xe_pwl_encode(xe_color_%u.rgb), xe_color_%u.a);\n", c, c, c);
            }
            if (n < sizeof(epilogue))
                snprintf(epilogue + n, sizeof(epilogue) - n, "}\n");
            part(epilogue, -1);
        }
    }
    const GLuint s = g_gl.glCreateShader(type);
    g_gl.glShaderSource(s, count, parts, lengths); // GL copies the text
    if (g->dump_sources[0] != 0) { // HALO3_GLES_DUMP_SOURCES: each stage's text as compiled (diff two builds' output)
        char path[600];
        const char stage = type == GL_VERTEX_SHADER ? 'v' : type == GL_COMPUTE_SHADER ? 'c' : 'f';
        snprintf(path, sizeof(path), "%s/%c%u_%016llx.glsl", g->dump_sources, stage, shader->module_index,
                 (unsigned long long)fnv64(k_fnv_basis, defines, strlen(defines)));
        if (FILE *f = fopen(path, "wb")) {
            for (GLsizei i = 0; i < count; i++)
                fwrite(parts[i], 1, lengths[i] >= 0 ? (size_t)lengths[i] : strlen(parts[i]), f);
            fclose(f);
        }
    }
    if (albedo != 0) {
        free(albedo_part);
        free(albedo_inputs);
        shader_pack_module_release(albedo->pack, albedo->module_index);
    }
    shader_pack_module_release(shader->pack, shader->module_index);
    pthread_mutex_unlock(&g->pack_lock);
    g_gl.glCompileShader(s);
    GLint ok = 0;
    g_gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        g_gl.glGetShaderInfoLog(s, sizeof(log) - 1, 0, log);
        log_text("module %u does not compile: %s\n", shader->module_index, log);
        g_gl.glDeleteShader(s);
        return 0;
    }
    return s;
}

GLenum unit_target(uint32_t kind)
{
    switch (kind) {
    case k_shader_pack_glsl_unit_3d: return GL_TEXTURE_3D;
    case k_shader_pack_glsl_unit_cube: return GL_TEXTURE_CUBE_MAP;
    case k_shader_pack_glsl_unit_stacked: return GL_TEXTURE_2D_ARRAY;
    default: return GL_TEXTURE_2D;
    }
}

// A module's units into the program's tables; vertex stages' texture units go after the fragment stage's.
// (`unit_base` / `albedo`: a merged program's albedo fragment shader, its units after the lighting shader's and bound
// from the captured albedo draw's group)
void add_units(s_program *p, const s_shader *shader, bool vertex_stage, s_text *defines, uint32_t unit_base = 0,
               bool albedo = false)
{
    static const uint16_t k_image_base[4] = { XE_BINDING_TEX_2D, XE_BINDING_TEX_3D, XE_BINDING_TEX_CUBE,
                                              XE_BINDING_TEX_STACKED };
    for (uint32_t i = 0; i < shader->record.unit_count; i++) {
        const s_shader_pack_file_glsl_unit &u = shader->units[i];
        const uint32_t unit = vertex_stage && u.kind != k_shader_pack_glsl_unit_storage_vertex_buffer
                                  ? k_vs_unit_base + u.unit : unit_base + u.unit;
        if (vertex_stage && u.kind != k_shader_pack_glsl_unit_storage_vertex_buffer)
            defines->add("#define XE_VS_UNIT_%u %u\n", u.unit, unit);
        if (u.kind <= k_shader_pack_glsl_unit_stacked) {
            if (p->unit_count < k_units) {
                s_unit_binding &b = p->units[p->unit_count++];
                b.image_binding = (uint16_t)(k_image_base[u.kind] + u.fetch);
                b.sampler_binding = (uint16_t)(XE_BINDING_SAMPLER + XE_SAMPLER_VARIANT_STRIDE * u.variant + u.fetch);
                b.target = unit_target(u.kind);
                b.unit = (uint8_t)unit;
                b.albedo = albedo;
            }
        } else if (p->buffer_count < k_buffer_elements) {
            s_buffer_binding_element &b = p->buffers[p->buffer_count++];
            b.unit = (uint8_t)unit;
            b.element = u.fetch;
            b.storage = u.kind == k_shader_pack_glsl_unit_storage_vertex_buffer;
        }
    }
}

// The rectangle-list geometry shader, made here for the interface slots `connected` (with the program's defines): the
// Xenos rectangle is three corners of a parallelogram, the fourth is a - c + b with c the corner opposite the longest
// edge. The pack's own (one per vertex shader output set) indexes gl_in[] with that corner's computed index, and Mesa
// (llvmpipe) miscompiles any index computed from the edges, into gl_in[] or into local arrays alike: nothing is drawn.
// This one picks the corners with selects.
GLuint rect_list_gs(const char *defines, uint32_t connected)
{
    s_text *text = (s_text *)calloc(1, sizeof(s_text));
    if (text == 0)
        return 0;
    text->add("#version 320 es\n%sprecision highp float;\nprecision highp int;\n"
              "layout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n", defines);
    for (uint32_t n = 0; n < 32; n++)
        if (connected & (1u << n))
            text->add("layout(location = XE_LOC_L%u) in highp vec4 xe_in_l%u[];\n"
                      "layout(location = XE_LOC_L%u) out highp vec4 xe_l%u;\n", n, n, n, n);
    // the corner (c) and the two after it (a, b) picked by selects, never by a computed index
    text->add("void main() {\n"
              "    vec4 p0 = gl_in[0].gl_Position, p1 = gl_in[1].gl_Position, p2 = gl_in[2].gl_Position;\n"
              "    vec2 d0 = p2.xy - p1.xy, d1 = p0.xy - p2.xy, d2 = p1.xy - p0.xy;\n"
              "    float e0 = dot(d0, d0), e1 = dot(d1, d1), e2 = dot(d2, d2);\n"
              "    bool s0 = e0 > e1 && e0 > e2, s1 = !s0 && e1 > e2;\n"
              "    vec4 pc = s0 ? p0 : (s1 ? p1 : p2), pa = s0 ? p1 : (s1 ? p2 : p0), pb = s0 ? p2 : (s1 ? p0 : p1);\n");
    for (uint32_t n = 0; n < 32; n++)
        if (connected & (1u << n))
            text->add("    vec4 c%u = s0 ? xe_in_l%u[0] : (s1 ? xe_in_l%u[1] : xe_in_l%u[2]);\n"
                      "    vec4 a%u = s0 ? xe_in_l%u[1] : (s1 ? xe_in_l%u[2] : xe_in_l%u[0]);\n"
                      "    vec4 b%u = s0 ? xe_in_l%u[2] : (s1 ? xe_in_l%u[0] : xe_in_l%u[1]);\n",
                      n, n, n, n, n, n, n, n, n, n, n, n);
    static const char *const k_corner[4] = { "c", "a", "b", 0 };
    for (uint32_t v = 0; v < 4; v++) {
        if (v < 3)
            text->add("    gl_Position = p%s;\n", k_corner[v]);
        else
            text->add("    gl_Position = pa - pc + pb;\n");
        for (uint32_t n = 0; n < 32; n++)
            if (connected & (1u << n)) {
                if (v < 3)
                    text->add("    xe_l%u = %s%u;\n", n, k_corner[v], n);
                else
                    text->add("    xe_l%u = a%u - c%u + b%u;\n", n, n, n, n);
            }
        text->add("    EmitVertex();\n");
    }
    text->add("}\n");
    text->data[text->size] = '\0';
    const char *source = text->data;
    const GLuint shader = g_gl.glCreateShader(GL_GEOMETRY_SHADER);
    g_gl.glShaderSource(shader, 1, &source, 0);
    g_gl.glCompileShader(shader);
    GLint ok = 0;
    g_gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        g_gl.glGetShaderInfoLog(shader, sizeof(log) - 1, 0, log);
        log_text("the rectangle-list geometry shader does not compile: %s\n", log);
        g_gl.glDeleteShader(shader);
        free(text);
        return 0;
    }
    free(text);
    return shader;
}

// The process's resident memory (MB), from /proc/self/statm.
uint32_t rss_mb()
{
    FILE *f = fopen("/proc/self/statm", "r");
    unsigned long size = 0, resident = 0;
    if (f != 0) {
        if (fscanf(f, "%lu %lu", &size, &resident) != 2)
            resident = 0;
        fclose(f);
    }
    return (uint32_t)(resident * 4096ul >> 20);
}

// ---- the program binary cache ----
// Linked programs are saved as the driver's binaries (OES_get_program_binary) in HALO3_GLES_PROGRAM_CACHE, else
// <HALO3_DATA>/gles_programs, one file per program named by a hash of everything that makes it (the driver, the pack's
// tables, the modules, the defines, this backend's shader choices); a later run loads the binary instead of compiling,
// which on the Mali takes seconds for the larger shaders. A binary the driver refuses is compiled again.
const uint32_t k_binary_magic = 0x42504c47u; // "GLPB"

uint64_t fnv64(uint64_t hash, const void *data, size_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < size; i++)
        hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    return hash;
}

uint64_t program_key(const s_gles *g, const s_program *p, const char *defines)
{
    uint64_t h = fnv64(k_fnv_basis, "gles-program-1", 14);
    h = fnv64(h, g->driver, strlen(g->driver));
    const s_shader *const stages[4] = { p->vertex, p->geometry, p->fragment, p->compute };
    for (const s_shader *s : stages) {
        const uint32_t words[2] = { s != 0 ? s->module_index : 0xffffffffu,
                                    s != 0 && s->pack != 0 ? shader_pack_table_crc(s->pack) : 0u };
        h = fnv64(h, words, sizeof(words));
    }
    static const uint8_t k_reserved[2] = {}; // (two shader-choice bytes the first caches were keyed with)
    h = fnv64(h, k_reserved, sizeof(k_reserved));
    return fnv64(h, defines, strlen(defines));
}

bool is_sampler_type(GLenum type)
{
    switch (type) {
    case GL_SAMPLER_2D: case GL_SAMPLER_3D: case GL_SAMPLER_CUBE: case GL_SAMPLER_2D_SHADOW:
    case GL_SAMPLER_2D_ARRAY: case GL_SAMPLER_BUFFER: case GL_SAMPLER_2D_ARRAY_SHADOW: case GL_SAMPLER_CUBE_SHADOW:
    case GL_INT_SAMPLER_2D: case GL_INT_SAMPLER_3D: case GL_INT_SAMPLER_CUBE: case GL_INT_SAMPLER_2D_ARRAY:
    case GL_INT_SAMPLER_BUFFER: case GL_UNSIGNED_INT_SAMPLER_2D: case GL_UNSIGNED_INT_SAMPLER_3D:
    case GL_UNSIGNED_INT_SAMPLER_CUBE: case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY: case GL_UNSIGNED_INT_SAMPLER_BUFFER:
        return true;
    default: return false;
    }
}

uint32_t program_ubo_mask(GLuint program)
{
    GLint count = 0;
    g_gl.glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &count);
    uint32_t mask = 0;
    for (GLint i = 0; i < count; i++) {
        GLint binding = -1;
        g_gl.glGetActiveUniformBlockiv(program, (GLuint)i, GL_UNIFORM_BLOCK_BINDING, &binding);
        if (binding >= 0 && binding < 32)
            mask |= 1u << (uint32_t)binding;
    }
    return mask != 0 ? mask : ~0u;
}

// Introspect a linked/loaded GL program: query active UBO bindings, and (with HALO3_GLES_FAST_BINDS=1) compact
// p->units[], p->buffers[] (non-storage) and p->attributes[] down to what the linked shaders actually read.
void program_introspect(s_gles *g, s_program *p, GLuint program)
{
    p->ubo_mask = program_ubo_mask(program);
    static const char *const k_scene_names[k_scene_uniforms] = { "xe_scene0", "xe_scene1", "xe_scene2", "xe_scene3",
                                                                 "xe_scene_edge" };
    for (uint32_t i = 0; i < k_scene_uniforms; i++)
        p->scene_at[i] = (i < k_scene_fetches ? p->options.scene_uv : p->options.scene_edge)
                             ? g_gl.glGetUniformLocation(program, k_scene_names[i]) : -1;
    if (!g->fast_binds)
        return;
    const uint32_t units_before = p->unit_count, attrs_before = p->attribute_count;
    GLint ucount = 0;
    g_gl.glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &ucount);
    if (ucount > 0 && (p->unit_count > 0 || p->buffer_count > 0)) {
        uint32_t active_units = 0;
        bool saw_sampler = false;
        for (GLint i = 0; i < ucount; i++) {
            GLchar name[128];
            GLsizei len = 0;
            GLint size = 0;
            GLenum type = 0;
            g_gl.glGetActiveUniform(program, (GLuint)i, sizeof(name), &len, &size, &type, name);
            if (!is_sampler_type(type))
                continue;
            saw_sampler = true;
            const GLint loc = g_gl.glGetUniformLocation(program, name);
            if (loc >= 0) {
                GLint unit = -1;
                g_gl.glGetUniformiv(program, loc, &unit);
                if (unit >= 0 && unit < 32)
                    active_units |= 1u << (uint32_t)unit;
            }
        }
        if (saw_sampler && active_units != 0) {
            uint32_t kept_u = 0;
            for (uint32_t i = 0; i < p->unit_count; i++)
                if (p->units[i].unit < 32 && (active_units & (1u << p->units[i].unit)) != 0)
                    p->units[kept_u++] = p->units[i];
            p->unit_count = kept_u;
            uint32_t kept_b = 0;
            for (uint32_t i = 0; i < p->buffer_count; i++)
                if (p->buffers[i].storage || (p->buffers[i].unit < 32 && (active_units & (1u << p->buffers[i].unit)) != 0))
                    p->buffers[kept_b++] = p->buffers[i];
            p->buffer_count = kept_b;
        }
    }
    GLint acount = 0;
    g_gl.glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &acount);
    if (acount > 0 && p->attribute_count > 0) {
        uint32_t active_locs = 0;
        for (GLint i = 0; i < acount; i++) {
            GLchar name[128];
            GLsizei len = 0;
            GLint size = 0;
            GLenum type = 0;
            g_gl.glGetActiveAttrib(program, (GLuint)i, sizeof(name), &len, &size, &type, name);
            const GLint loc = g_gl.glGetAttribLocation(program, name);
            if (loc >= 0 && loc < 32)
                active_locs |= 1u << (uint32_t)loc;
        }
        if (active_locs != 0) {
            uint32_t kept_a = 0;
            for (uint32_t i = 0; i < p->attribute_count; i++)
                if ((active_locs & (1u << p->attributes[i].location)) != 0)
                    p->attributes[kept_a++] = p->attributes[i];
            p->attribute_count = kept_a;
        }
    }
    __atomic_add_fetch(&g->intro_progs, 1u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->intro_units_before, units_before, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->intro_units_after, p->unit_count, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->intro_attrs_before, attrs_before, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->intro_attrs_after, p->attribute_count, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g->intro_ubos_active, (uint32_t)__builtin_popcount(p->ubo_mask & 0x3fu), __ATOMIC_RELAXED);
}

bool load_binary(GLuint program, const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == 0)
        return false;
    uint32_t header[3] = {};
    void *data = 0;
    bool ok = fread(header, sizeof(header), 1, f) == 1 && header[0] == k_binary_magic && header[2] != 0 &&
              header[2] < (64u << 20) && (data = malloc(header[2])) != 0 && fread(data, header[2], 1, f) == 1;
    fclose(f);
    if (ok) {
        g_gl.glProgramBinary(program, header[1], data, (GLsizei)header[2]);
        GLint linked = 0;
        g_gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
        ok = linked != 0;
    }
    free(data);
    return ok;
}

void save_binary(GLuint program, const char *path)
{
    GLint length = 0;
    g_gl.glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
    if (length <= 0)
        return;
    void *data = malloc((size_t)length);
    if (data == 0)
        return;
    GLsizei got = 0;
    GLenum format = 0;
    g_gl.glGetProgramBinary(program, length, &got, &format, data);
    char temporary[600];
    snprintf(temporary, sizeof(temporary), "%s.%ld", path, (long)gettid());
    FILE *f = got > 0 ? fopen(temporary, "wb") : 0;
    if (f != 0) {
        const uint32_t header[3] = { k_binary_magic, format, (uint32_t)got };
        const bool written = fwrite(header, sizeof(header), 1, f) == 1 && fwrite(data, (size_t)got, 1, f) == 1;
        fclose(f);
        if (!written || rename(temporary, path) != 0)
            remove(temporary);
    }
    free(data);
}

// Little-endian, contiguous fixed-point elements only. Keep the shader's own denominators, clamping
// and exponent scale, including for positions and skin weights. No change to texture-buffer fetches.
bool native_attribute(const uint32_t *w)
{
    if ((w[12] & 0x30000u) || (w[6] & ~3u) != 0x10u)
        return false;
    return (w[2] == 6 && w[4] == 0x18100800u && w[5] == 0x08080808u) ||
           (w[2] == 25 && w[4] == 0x1000u && w[5] == 0x1010u) ||
           (w[2] == 26 && w[4] == 0x30201000u && w[5] == 0x10101010u);
}

// The vertex elements' description as constants (s_vspec; the macros of patch_gles_shaders.py's vertex fetch block)
void add_vertex_spec(s_text *defines, const s_vspec &spec, uint32_t native)
{
    defines->add("#define XE_VE_ELEMENT(k) xe_ve_element[k]\n#define XE_VE_UNPACK(k) xe_ve_unpack[k]\n"
                 "#define XE_VE_DENOM(k) xe_ve_denom[k]\n#define XE_VE_STREAM_W(k, w) xe_ve_stream_w[k]\n");
    static const char *const k_names[3] = { "const highp uvec4 xe_ve_element[32] = uvec4[32](",
                                            "const highp uvec4 xe_ve_unpack[32] = uvec4[32](",
                                            "const highp vec4 xe_ve_denom[32] = vec4[32](" };
    for (uint32_t part = 0; part < 3; part++) {
        defines->add("%s", k_names[part]);
        for (uint32_t k = 0; k < 32; k++) {
            const uint32_t *w = spec.words[k] + 4 * part;
            const char *const comma = k < 31 ? ", " : ");\n";
            if ((spec.mask & (1u << k)) == 0)
                defines->add(part == 2 ? "vec4(0.0)%s" : "uvec4(0u)%s", comma);
            else if (part == 1 && (native & (1u << k)))
                // A vec4 from glVertexAttribFormat is four full float words. A two-lane format must
                // still read (x, y, 0, 0), even though GL supplies 1 for a missing fourth component.
                defines->add("uvec4(0x60402000u, 0x%xu, 0x30u, 0x%xu)%s",
                             spec.words[k][2] == 25 ? 0x2020u : 0x20202020u, w[3], comma);
            else if (part == 2)
                defines->add("uintBitsToFloat(uvec4(0x%xu, 0x%xu, 0x%xu, 0x%xu))%s", w[0], w[1], w[2], w[3], comma);
            else
                defines->add("uvec4(0x%xu, 0x%xu, 0x%xu, 0x%xu)%s", w[0], w[1], w[2], w[3], comma);
        }
    }
    defines->add("const highp uint xe_ve_stream_w[32] = uint[32](");
    for (uint32_t k = 0; k < 32; k++)
        defines->add("0x%xu%s", (spec.mask & (1u << k)) != 0 ? spec.words[k][12] : 0u, k < 31 ? ", " : ");\n");
    if (native)
        defines->add("#define XE_NATIVE_ATTRS 1\n");
    for (uint32_t k = 0; k < 32; k++) {
        if (!(native & (1u << k)))
            continue;
        const uint32_t flags = spec.words[k][6];
        if (flags & 2u)
            defines->add("#define xe_attr_%u floatBitsToUint(xe_native_%u)\n", k, k);
        else if (flags & 1u)
            defines->add("#define xe_attr_%u floatBitsToUint(max(xe_native_%u / XE_VE_DENOM(%u), vec4(-1.0)))\n", k, k, k);
        else
            defines->add("#define xe_attr_%u floatBitsToUint(xe_native_%u / XE_VE_DENOM(%u))\n", k, k, k);
    }
}

// The defines that link p's stages (and so p's unit, buffer and attribute bindings). NULL: out of memory.
s_text *program_defines(s_gles *g, s_program *p)
{
    s_shader *const vertex = p->vertex, *const fragment = p->fragment, *const compute = p->compute;
    s_text *defines = (s_text *)calloc(1, sizeof(s_text));
    if (defines == 0)
        return 0;
    // (each choice compile() acts on goes into p->options beside its define)
    s_compile_options &options = p->options;
    options = s_compile_options();
    defines->add("#define XE_LINKED 1\n");
    if (p->variant & k_variant_opaque) // (the handheld variant is 2: never with these bits; a merged one's: its albedo's)
        defines->add("#define XE_ALPHA_TEST 0\n");
    if ((p->variant & k_variant_no_normal) && !is_merged(p->variant) && fragment != 0) {
        defines->add("#define XE_NO_NORMAL_OUTPUT 1\n");
        options.no_normal = true;
    }
    if ((p->variant & k_variant_mesh_normal) && !is_merged(p->variant)) {
        defines->add("#define XE_MESH_NORMAL 1\n");
        options.mesh_normal = true;
    }
    // materials: IEEE multiplies for programs whose fragment shader is a material template's (zero_off_modules), the
    // min form for the rest (post-processing, where a NaN spreads). A material keeping its own lighting
    // (keeps_own_lighting) is not one: its original shader relies on the zero rule, and under IEEE multiplies its
    // infinities reached the exposure chain and blew the whole picture out (PC hlke1)
    const bool material = module_bit(g->zero_off_modules, p->fragment) &&
                          !(p->fragment != 0 && keeps_own_lighting(g, p->fragment));
    // An exception among the materials that keep their own lighting: the static leaf cards read just albedo
    // and opacity. Their light and both fog terms come from the VS. Use the same multiply rule as their albedo
    // pass (including the position transform) and allow the material precision settings on the colour path.
    const bool foliage = g->foliage_material && module_bit(g->static_foliage_modules, vertex) &&
                         !handheld_variant(p->variant) && reads_gbuffer(fragment) && has_alpha_test(fragment) &&
                         fragment->record.unit_count == 2 && has_unit(fragment, 0, k_shader_pack_glsl_unit_2d) &&
                         fragment->record.inputs == ((3u << 16) | 3u);
    if (foliage)
        defines->add("#define XE_FOLIAGE_MATERIAL 1\n");
    if (g->zero_rule == k_zero_rule_off || (g->zero_rule == k_zero_rule_materials && (material || foliage))) {
        defines->add("#define XE_ZERO_RULE_OFF 1\n");
        if (fragment != 0) {
            defines->add("#define XE_NAN_GUARD 1\n"); // compile(): the color outputs' NaNs become 0
            options.nan_guard = true;
        }
    } else if (g->zero_rule == k_zero_rule_min || g->zero_rule == k_zero_rule_materials)
        defines->add("#define XE_ZERO_RULE_MIN 1\n");
    // HALO3_GLES_POST_GUARD: the other fragment shaders (post-processing, effects, the HUD) write no NaN or infinity.
    // The bloom and exposure chain feeds itself frame to frame: on the Mali a few bad scene pixels from a run's
    // in-game compiles (NaN, inf, ~65000) reached it and kept the whole run's picture blown out (the 1x1 luminance
    // went negative); guarded, such a glitch fades in a frame or two.
    if (g->post_guard && fragment != 0 && (!options.nan_guard || foliage) && !handheld_variant(p->variant)) {
        defines->add("#define XE_POST_GUARD 1\n");
        options.post_guard = true;
    }
    // HALO3_GLES_SCENE_SCALE: a full-screen pass (its vertices only a position and texture coordinate 0) reads the
    // scene by coordinates over the whole texture, the scene's passes by the pixel's own position
    if (g->scene_least < 100 && fragment != 0 && vertex != 0 && !handheld_variant(p->variant) &&
        vertex->record.outputs == 1u && vertex->record.unit_count <= 2 && fragment->record.unit_count != 0) {
        defines->add("#define XE_SCENE_UV 1\n");
        options.scene_uv = true;
    }
    // HALO3_GLES_STATIC_FOLIAGE=<list>: the foliage vertex shaders (tools/highp_modules.py ... foliage vs) without
    // their wind: compile() zeroes its amplitude, so the sway's two sines and phases die (the position path cost
    // ~13 cycles a vertex against ~5.5 for a static mesh, in both geometry passes)
    if (module_bit(g->static_foliage_modules, p->vertex)) {
        defines->add("#define XE_STATIC_FOLIAGE 2\n");
        options.static_foliage = true;
    }
    // HALO3_PWL_SHARE: the outputs whose attachment holds PWL codes are encoded after the module's main (compile())
    if (fragment != 0 && !handheld_variant(p->variant) && ((p->variant >> k_variant_pwl_shift) & 15u) != 0) {
        options.pwl_encode = (p->variant >> k_variant_pwl_shift) & 15u;
        defines->add("#define XE_PWL_ENCODE %u\n#define XE_PWL_ENCODE_REVISION 2\n", options.pwl_encode);
        if (g->handheld_opt && material && options.nan_guard) {
            options.shared_encode = true;
            defines->add("#define XE_SHARED_ENCODE 2\n");
        }
    }
    // (the experiments that change programs get their own cache entries)
    if (g->experiment == k_experiment_flatfs)
        defines->add("#define XE_EXPERIMENT_FLATFS 1\n");
    if (g->experiment == k_experiment_flatlight && reads_gbuffer(p->fragment))
        defines->add("#define XE_EXPERIMENT_FLATLIGHT 1\n");
    // mediump: everywhere, or (materials) only the material templates': post-processing carries HDR values past
    // mediump's 65504 (the Covenant's bloom chain filled with NaN / inf: screen-sized boxes)
    if (g->mediump && (!g->mediump_materials || material || foliage) && !module_bit(g->highp_modules, p->fragment)) {
        defines->add("#define XE_EXPERIMENT_MEDIUMP 1\n");
        options.mediump = true;
    }
    // HALO3_GLES_HANDHELD_WATER: animated rippled + refracted + specular water VS (v785) + FS (water_templates)
    const bool water = g->handheld_water && is_water_vs(vertex) && is_water_fs(fragment);
    if (water) {
        options.handheld_water = true;
        defines->add("#define XE_HANDHELD_WATER 4\n");
        if (g->scene_least < 100) {
            options.scene_edge = true;
            defines->add("#define XE_SCENE_EDGE 1\n");
        }
    }
    // HALO3_GLES_HANDHELD_PARTICLE (or HALO3_PARTICLES=2): CPU-driven billboard particle VS (v182)
    const bool particle = !water && g->handheld_particle && is_particle_vs(vertex);
    if (particle) {
        options.handheld_particle = true;
        defines->add("#define XE_HANDHELD_PARTICLE 8\n"); // (the revision: bump with handheld_particle_vs_main)
    }
    if (g->mediump_varyings && (material || foliage) && !water && !particle) {
        defines->add("#define XE_MEDIUMP_VARYINGS 1\n");
        options.varyings = true;
    }
    // the handheld lighting: its value the lightmap fetch (0: the probe or neutral ambient of mode 2's other G-buffer
    // readers); the revision re-keys the programs whenever handheld_main changes (the pipeline chose the variant:
    // handheld_eligible)
    if (!water && handheld_variant(p->variant)) {
        options.handheld = true;
        if (p->variant == k_variant_handheld_alpha) {
            options.handheld_alpha = true;
            defines->add("#define XE_HANDHELD_ALPHA 1\n");
        }
        options.handheld_lightmap = handheld_lightmap(g, p->fragment);
        handheld_inputs(g, p->fragment); // (its handheld_probe and handheld_sh_mask)
        // (the switches only where handheld_main can use them: other programs keep their keys and cached binaries)
        const uint32_t switches = handheld_switches(g, p->fragment, options.handheld_lightmap);
        if ((switches & 1u) != 0) {
            defines->add("#define XE_HANDHELD_PROBE %.4f\n#define XE_HANDHELD_FLOOR %.4f\n"
                         "#define XE_HANDHELD_SPEC %.4f\n",
                         g->handheld_probe, g->handheld_floor, g->handheld_spec);
            if (module_bit(g->prt_modules, p->fragment)) {
                options.handheld_prt = true;
                defines->add("#define XE_HANDHELD_PRT 1\n");
            }
        }
        defines->add("#define XE_HANDHELD_LIGHTING %u\n#define XE_HANDHELD_REVISION %u\n"
                     "#define XE_HANDHELD_SH_SCALE %.4f\n#define XE_HANDHELD_AMBIENT %.4f\n",
                     options.handheld_lightmap, k_handheld_revision, g->handheld_sh_scale, g->handheld_ambient);
        if (options.handheld_lightmap != 0)
            defines->add("#define XE_HANDHELD_RELIEF %.4f\n", g->handheld_relief);
        if (g->handheld_opt) {
            options.handheld_opt = true;
            defines->add("#define XE_HANDHELD_OPT 1\n");
        }
        if (g->handheld_fog) {
            options.handheld_fog = true;
            defines->add("#define XE_HANDHELD_FOG 1\n");
        }
        if (g->handheld_bump) {
            options.handheld_bump = true;
            defines->add("#define XE_HANDHELD_BUMP 4\n");
            if ((switches & 2u) != 0)
                defines->add("#define XE_HANDHELD_ENV %.4f\n", g->handheld_env);
            if (g->handheld_lm_sh && (options.handheld_lightmap != 0 || p->fragment->handheld_sh_mask != 0)) {
                options.handheld_lm_sh = true;
                defines->add("#define XE_HANDHELD_LM_SH 1\n");
            }
        }
        // HALO3_GLES_SINGLE_PASS: the paired albedo draw's fragment shader merged in (compile(): albedo_text)
        if (is_merged(p->variant) && p->albedo != 0) {
            options.albedo = p->albedo;
            defines->add("#define XE_HANDHELD_ALBEDO %u\n#define XE_MERGE_REVISION %u\n", p->albedo->module_index,
                         k_merge_revision);
        }
    }
    if (g->handheld_opt && material && options.nan_guard && !options.handheld && !options.no_normal &&
        !options.mesh_normal && !options.pwl_encode && (fragment->record.inputs & 14u) == 14u) {
        options.normalize_once = true;
        defines->add("#define XE_NORMALIZE_ONCE 1\n");
    }
    if ((options.no_normal ? g->early_alpha : (g->early_alpha_mrt && material && options.nan_guard)) &&
        !options.handheld && !options.pwl_encode && !(p->variant & k_variant_opaque) &&
        is_foliage_albedo_fs(fragment, !options.no_normal)) {
        options.early_alpha = true;
        defines->add("#define XE_EARLY_ALPHA 2\n");
    }
    if (g->no_trans_lights && fragment != 0 && material && !options.handheld && !options.no_normal && !water) {
        options.no_trans_lights = true;
        defines->add("#define XE_NO_TRANS_LIGHTS 1\n");
    }
    if (fragment != 0 &&
        ((g->no_shader_degamma >= 1u && (material || options.handheld || water || options.early_alpha)) ||
         (g->no_shader_degamma >= 2u && !module_bit(g->pwl_reader_modules, fragment)))) {
        options.no_shader_degamma = true;
        defines->add("#define XE_NO_SHADER_DEGAMMA 1\n");
    }
    if (foliage && options.no_shader_degamma && options.nan_guard && !options.pwl_encode) {
        options.leaf_lighting = true;
        defines->add("#define XE_LEAF_LIGHTING 1\n");
    }
    if (g->handheld_opt && options.nan_guard && (options.handheld || foliage)) {
        options.shared_fog = true;
        defines->add("#define XE_SHARED_FOG 1\n");
    }
    if (p->spec != 0) {
        if (g->no_vfetch_bounds && vertex != 0 && !water && !particle) {
            uint32_t bound = 0;
            for (uint32_t k = 0; k < 32; k++)
                if ((p->spec->mask & (1u << k)) != 0 && (p->spec->words[k][12] & 0xFFFFu) != 0)
                    bound |= 1u << k;
            if (bound != 0) {
                options.no_vfetch_bounds = true;
                options.vspec_bound_mask = bound;
                if (g->native_attrs && (material || foliage) && vertex->record.buffer_elements == 0) {
                    uint32_t attrs = bound & vertex->record.attributes;
                    for (; attrs != 0; attrs &= attrs - 1u) {
                        const uint32_t k = (uint32_t)__builtin_ctz(attrs);
                        if (native_attribute(p->spec->words[k]))
                            options.native_attrs |= 1u << k;
                    }
                }
            }
        }
        add_vertex_spec(defines, *p->spec, options.native_attrs);
        if (options.no_vfetch_bounds)
            defines->add("#define XE_NO_VFETCH_BOUNDS 1\n");
    }
    if (compute != 0) {
        add_units(p, compute, false, defines);
        p->memexport = (compute->record.flags & k_shader_pack_glsl_memexport) != 0;
    } else {
        // the interface: the slots the vertex shader writes and the fragment shader reads, packed densely
        uint32_t wanted = fragment != 0 ? fragment->record.inputs : 0u;
        if (water) {
            wanted = (1u << 0) | (1u << 1);
        } else if (options.early_alpha && options.no_normal) {
            wanted = 1u << 0;
        } else if (options.mesh_normal && fragment != 0) {
            wanted = albedo_live_inputs(g, fragment, true) | (1u << 1); // world-space mesh normal
        } else if (options.no_normal && g->albedo_trim_varyings && fragment != 0) {
            wanted = albedo_live_inputs(g, fragment);
        } else if (options.handheld && fragment != 0) {
            wanted = handheld_inputs(g, fragment) | (options.albedo != 0 ? options.albedo->record.inputs : 0u) |
                     (options.handheld_alpha ? fragment->record.inputs : 0u); // (what its alpha test may read)
            if (options.handheld_opt && !options.handheld_bump && fragment->handheld_ok && !options.handheld_alpha &&
                options.albedo == 0)
                options.sh_x_mask = fragment->handheld_sh_mask;
        }
        const uint32_t connected = vertex->record.outputs & wanted;
        p->connected = connected; // (link_program's rectangle-list geometry shader passes the same on)
        uint32_t location = 0;
        for (uint32_t n = 0; n < 32; n++)
            if (connected & (1u << n))
                defines->add("#define XE_LOC_L%u %u\n", n, location++);
        uint32_t attribute = 0;
        for (uint32_t k = 0; k < 32; k++)
            if (vertex->record.attributes & (1u << k)) {
                defines->add("#define XE_ATTR_%u %u\n", k, attribute);
                if (p->attribute_count < k_attributes) {
                    p->attributes[p->attribute_count].location = (uint8_t)attribute;
                    p->attributes[p->attribute_count].element = (uint8_t)k;
                    p->attribute_count++;
                }
                attribute++;
            }
        if (fragment != 0) {
            add_units(p, fragment, false, defines);
            p->memexport = (fragment->record.flags & k_shader_pack_glsl_memexport) != 0;
        }
        if (options.albedo != 0)
            add_units(p, options.albedo, false, defines, k_albedo_offset, true);
        add_units(p, vertex, true, defines);
    }
    defines->data[defines->size] = '\0';
    return defines;
}

// The program's binary in the cache ("<key>.bin"; with "fail": the marker of a program that does not compile), or
// false without a cache.
bool program_cache_path(const s_gles *g, const s_program *p, const s_text *defines, const char *suffix, char *path,
                        size_t size)
{
    if (g->cache_dir[0] == 0)
        return false;
    snprintf(path, size, "%s/%016llx.%s", g->cache_dir, (unsigned long long)program_key(g, p, defines->data), suffix);
    return true;
}

bool file_exists(const char *path) { return access(path, F_OK) == 0; }

// MemAvailable (MB) from /proc/meminfo; UINT32_MAX when unknown.
uint32_t available_mb()
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (f == 0)
        return 0xffffffffu;
    char line[128];
    unsigned long kb = 0;
    bool found = false;
    while (!found && fgets(line, sizeof(line), f) != 0)
        found = sscanf(line, "MemAvailable: %lu", &kb) == 1;
    fclose(f);
    return found ? (uint32_t)(kb >> 10) : 0xffffffffu;
}

__thread bool t_compile_thread;

// Compiles and links p into `program` (link_program's cache lacked it), caches it, and publishes p->name; takes
// `defines`. (warming: the start's compiles of the listed programs, whatever the memory.)
void compile_program(s_gles *g, s_program *p, GLuint program, s_text *defines, const char *cache_path,
                     const char *fail_path, bool warming, double start)
{
    s_shader *const vertex = p->vertex, *const geometry = p->geometry, *const fragment = p->fragment;
    s_shader *const compute = p->compute;
    const uint32_t first_module = (compute != 0 ? compute : vertex)->module_index;
    const uint32_t fragment_module = fragment != 0 ? fragment->module_index : 0u;
    const char *skip = fail_path[0] != 0 && file_exists(fail_path) ? "it did not compile before" : 0;
    uint32_t available = 0;
    if (skip == 0 && !warming && g->program_list != 0 && g->compile_min_mb != 0 &&
        (available = available_mb()) < g->compile_min_mb)
        skip = "too little memory to compile it now: the next start compiles it";
    if (skip != 0) {
        if (g->log_links || available != 0)
            log_text("program (modules %u / %u) skipped, its draws too: %s (%u MB available)\n", first_module,
                     fragment_module, skip, available);
        free(defines);
        g_gl.glDeleteProgram(program);
        return;
    }
    g_gl.glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    struct { s_shader *shader; GLenum type; } stages[3] = {
        { compute != 0 ? compute : vertex, (GLenum)(compute != 0 ? GL_COMPUTE_SHADER : GL_VERTEX_SHADER) },
        { compute != 0 ? 0 : geometry, GL_GEOMETRY_SHADER },
        { compute != 0 ? 0 : fragment, GL_FRAGMENT_SHADER },
    };
    GLuint shaders[4] = {};
    uint32_t wanted = 0, made = 0;
    for (const auto &stage : stages) {
        if (stage.shader == 0)
            continue;
        wanted++;
        GLuint shader;
        if (stage.type == GL_GEOMETRY_SHADER) {
            // the backend's own rectangle-list GS, not the pack's (rect_list_gs)
            shader = rect_list_gs(defines->data, p->connected);
        } else if (stage.type == GL_FRAGMENT_SHADER &&
                   (g->experiment == k_experiment_flatfs ||
                    (g->experiment == k_experiment_flatlight && reads_gbuffer(fragment)))) {
            shader = compile_text(GL_FRAGMENT_SHADER, "#version 320 es\nprecision mediump float;\n"
                                                      "layout(location = 0) out vec4 c0;\nlayout(location = 1) out vec4 c1;\n"
                                                      "layout(location = 2) out vec4 c2;\nlayout(location = 3) out vec4 c3;\n"
                                                      "void main() { c0 = vec4(0.5); c1 = c0; c2 = c0; c3 = c0; }\n");
        } else {
            shader = compile(g, stage.type, stage.shader, defines->data, p->options);
        }
        if (shader == 0)
            break;
        g_gl.glAttachShader(program, shader);
        shaders[made++] = shader;
    }
    if (compute == 0 && fragment == 0 && made == wanted) {
        // depth only: GLES programs need a fragment shader
        const GLuint shader = compile_text(GL_FRAGMENT_SHADER, "#version 320 es\nvoid main() {}\n");
        g_gl.glAttachShader(program, shader);
        shaders[made++] = shader;
        wanted++;
    }
    GLint linked = 0;
    if (made == wanted) {
        g_gl.glLinkProgram(program);
        g_gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            char log[2048] = {};
            g_gl.glGetProgramInfoLog(program, sizeof(log) - 1, 0, log);
            log_text("modules %u / %u do not link: %s\n", first_module, fragment_module, log);
        }
    }
    for (uint32_t i = 0; i < made; i++) {
        g_gl.glDetachShader(program, shaders[i]);
        g_gl.glDeleteShader(shaders[i]);
    }
    free(defines);
    if (!t_compile_thread) // (the compile thread trims once its queue drains: a trim locks every arena)
        malloc_trim(0); // the compiler's 100+ MB, freed but kept by the allocator: back to the system
    if (!linked) {
        g_gl.glDeleteProgram(program);
        if (fail_path[0] != 0)
            if (FILE *f = fopen(fail_path, "w")) // later runs skip it (a new driver or pack: new keys)
                fclose(f);
        return;
    }
    program_introspect(g, p, program);
    if (cache_path[0] != 0)
        save_binary(program, cache_path);
    __atomic_store_n(&p->name, program, __ATOMIC_RELEASE); // (after its bindings: linked_name)
    if (g->log_links) {
        const uint32_t n = __atomic_add_fetch(&g->programs_linked, 1u, __ATOMIC_RELAXED);
        log_text("linked program %u (modules %u / %u) in %.1f ms, rss %u MB\n", n, first_module, fragment_module,
                 now_ms() - start, rss_mb());
    }
}

// A program's GL name for a draw: 0 while the compile thread has it (or it did not link).
GLuint linked_name(const s_program *p) { return __atomic_load_n(&p->name, __ATOMIC_ACQUIRE); }

void *compile_thread(void *context)
{
    s_gles *g = (s_gles *)context;
    s_compile_queue &q = g->compile;
    t_compile_thread = true;
    pthread_mutex_lock(&q.lock);
    for (;;) {
        while (q.first == 0 && !q.stop)
            pthread_cond_wait(&q.wake, &q.lock);
        if (q.stop)
            break;
        s_compile_job *job = q.first;
        q.first = job->next;
        if (q.first == 0)
            q.last = 0;
        pthread_mutex_unlock(&q.lock);
        if (gl_enter(g)) {
            const double start = now_ms();
            compile_program(g, job->program, g_gl.glCreateProgram(), job->defines, job->cache_path, job->fail_path,
                            false, start);
            log_text("background compile of a program: %s in %.0f ms\n",
                     linked_name(job->program) != 0 ? "linked" : "not linked", now_ms() - start);
        } else {
            free(job->defines);
        }
        __atomic_store_n(&job->program->compiling, 0u, __ATOMIC_RELEASE);
        free(job);
        pthread_mutex_lock(&q.lock);
        if (q.first == 0) {
            pthread_mutex_unlock(&q.lock);
            malloc_trim(0); // the compiles' freed memory back to the system, once the queue drains
            pthread_mutex_lock(&q.lock);
        }
    }
    q.started = false;
    pthread_cond_broadcast(&q.stopped);
    pthread_mutex_unlock(&q.lock);
    g_gl.eglMakeCurrent(g->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return 0;
}

// Hands p's compile to the compile thread (started the first time); false: compile it now.
bool queue_compile(s_gles *g, s_program *p, s_text *defines, const char *cache_path, const char *fail_path)
{
    s_compile_queue &q = g->compile;
    s_compile_job *job = (s_compile_job *)calloc(1, sizeof(s_compile_job));
    if (job == 0)
        return false;
    job->program = p;
    job->defines = defines;
    snprintf(job->cache_path, sizeof(job->cache_path), "%s", cache_path);
    snprintf(job->fail_path, sizeof(job->fail_path), "%s", fail_path);
    s_lock lock(&q.lock);
    if (q.stop) {
        free(job);
        return false;
    }
    if (!q.started) {
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        q.started = pthread_create(&thread, &attributes, compile_thread, g) == 0;
        pthread_attr_destroy(&attributes);
        if (!q.started) {
            free(job);
            return false;
        }
        pthread_setname_np(thread, "h3-compile");
    }
    if (q.last != 0)
        q.last->next = job;
    else
        q.first = job;
    q.last = job;
    pthread_cond_signal(&q.wake);
    return true;
}

// Stops the compile thread (its queued compiles dropped) and waits for it: before the programs are freed.
void stop_compiles(s_gles *g)
{
    s_compile_queue &q = g->compile;
    pthread_mutex_lock(&q.lock);
    q.stop = true;
    while (q.first != 0) {
        s_compile_job *job = q.first;
        q.first = job->next;
        free(job->defines);
        free(job);
    }
    q.last = 0;
    pthread_cond_broadcast(&q.wake);
    while (q.started)
        pthread_cond_wait(&q.stopped, &q.lock);
    pthread_mutex_unlock(&q.lock);
}

// Links p from the cache or compiles it (warming: the start's compiles of the listed programs, whatever the memory;
// else, with HALO3_GLES_ASYNC_COMPILE, on the compile thread).
void link_program(s_gles *g, s_program *p, bool warming)
{
    s_shader *const vertex = p->vertex, *const fragment = p->fragment, *const compute = p->compute;
    const double start = g->log_links ? now_ms() : 0.0;
    s_text *defines = program_defines(g, p);
    if (defines == 0)
        return;
    const GLuint program = g_gl.glCreateProgram();
    char cache_path[600] = {}, fail_path[600] = {};
    const bool recompile = !warming && g->test_recompile != 0 &&
                           __atomic_add_fetch(&g->test_recompile_count, 1u, __ATOMIC_RELAXED) % g->test_recompile == 0;
    if (program_cache_path(g, p, defines, "bin", cache_path, sizeof(cache_path))) {
        if (!recompile && load_binary(program, cache_path)) {
            free(defines);
            program_introspect(g, p, program);
            p->name = program;
            __atomic_add_fetch(&g->programs_loaded, 1u, __ATOMIC_RELAXED);
            if (g->log_links)
                log_text("loaded program (modules %u / %u) in %.1f ms\n",
                         (compute != 0 ? compute : vertex)->module_index, fragment != 0 ? fragment->module_index : 0u,
                         now_ms() - start);
            return;
        }
        program_cache_path(g, p, defines, "fail", fail_path, sizeof(fail_path));
    }
    if (!warming && g->async_compile && compute == 0 && !file_exists(fail_path)) {
        __atomic_store_n(&p->compiling, 1u, __ATOMIC_RELEASE);
        if (queue_compile(g, p, defines, cache_path, fail_path)) {
            g_gl.glDeleteProgram(program);
            return;
        }
        __atomic_store_n(&p->compiling, 0u, __ATOMIC_RELEASE);
    }
    compile_program(g, p, program, defines, cache_path, fail_path, warming, start);
}

// ---- the program list ----
// The Mali compiler takes seconds and 150-300 MB for the larger programs: with a level loaded the handheld has no room
// for that. So every program a run asks for is listed in <cache>/programs.list ("pack <table crc>", then a line per
// program: the module indices vertex geometry fragment compute (- for none), then its variant if it is not 0 or it has
// a vertex specialization, then " s<mask>" and the 13 words of each element of the mask (s_vspec)), and the first
// Xenos module request (the pack opening, before the game loads anything) compiles the listed programs the cache lacks. A program missing later
// compiles only while the system has HALO3_GLES_COMPILE_MIN_MB available (default 320, 0: always); else its draws
// are skipped for the run and the next start compiles it.
const uint32_t k_no_module = 0xffffffffu;

uint32_t module_of(const s_shader *s) { return s != 0 ? s->module_index : k_no_module; }

bool same_spec(const s_vspec *a, const s_vspec *b)
{
    const bool none_a = a == 0 || a->mask == 0, none_b = b == 0 || b->mask == 0;
    return none_a || none_b ? none_a == none_b : a->hash == b->hash && memcmp(a, b, sizeof(*a)) == 0;
}

bool is_listed(const s_gles *g, const s_listed &entry)
{
    for (uint32_t i = 0; i < g->listed.count; i++)
        if (memcmp(g->listed.items[i].modules, entry.modules, sizeof(entry.modules)) == 0 &&
            g->listed.items[i].variant == entry.variant && same_spec(&g->listed.items[i].spec, &entry.spec))
            return true;
    return false;
}

// Adds a program to the list (g->lock held).
void list_program(s_gles *g, const s_program *p)
{
    static s_listed entry; // (g->lock held; s_vspec is large)
    memset(&entry, 0, sizeof(entry));
    const uint32_t modules[4] = { module_of(p->vertex), module_of(p->geometry), module_of(p->fragment),
                                  module_of(p->compute) };
    memcpy(entry.modules, modules, sizeof(modules));
    entry.variant = p->variant;
    if (p->spec != 0)
        entry.spec = *p->spec;
    if (g->program_list == 0 || is_listed(g, entry))
        return;
    if (s_listed *slot = g->listed.push())
        *slot = entry;
    char text[4][16] = { "-", "-", "-", "-" };
    for (uint32_t i = 0; i < 4; i++)
        if (entry.modules[i] != k_no_module)
            snprintf(text[i], sizeof(text[i]), "%u", entry.modules[i]);
    if (entry.variant != k_variant_emitted || entry.spec.mask != 0)
        fprintf(g->program_list, "%s %s %s %s %u", text[0], text[1], text[2], text[3], entry.variant);
    else
        fprintf(g->program_list, "%s %s %s %s", text[0], text[1], text[2], text[3]);
    if (entry.spec.mask != 0) {
        fprintf(g->program_list, " s%x", entry.spec.mask);
        for (uint32_t k = 0; k < 32; k++)
            if (entry.spec.mask & (1u << k))
                for (uint32_t w = 0; w < k_spec_words; w++)
                    fprintf(g->program_list, " %x", entry.spec.words[k][w]);
    }
    fprintf(g->program_list, "\n");
    fflush(g->program_list);
}

uint64_t spec_hash(const s_vspec &spec)
{
    uint64_t h = fnv64(k_fnv_basis, &spec.mask, sizeof(spec.mask));
    for (uint32_t k = 0; k < 32; k++)
        if (spec.mask & (1u << k))
            h = fnv64(h, spec.words[k], sizeof(spec.words[k]));
    return h;
}

// p's copy of a vertex specialization (none for NULL or an empty one).
void copy_spec(s_program *p, const s_vspec *spec)
{
    if (spec != 0 && spec->mask != 0 && (p->spec = (s_vspec *)malloc(sizeof(s_vspec))) != 0)
        *p->spec = *spec;
}

// Reads the list (another pack's starts over) and opens it to add to.
void open_program_list(s_gles *g, s_shader_pack *pack)
{
    if (g->cache_dir[0] == 0 || g->spirv_test)
        return;
    char path[600];
    snprintf(path, sizeof(path), "%s/programs.list", g->cache_dir);
    const uint32_t crc = shader_pack_table_crc(pack);
    bool same_pack = false;
    if (FILE *f = fopen(path, "r")) {
        static char line[8192];
        static s_listed entry;
        unsigned long value = 0;
        same_pack = fgets(line, sizeof(line), f) != 0 && sscanf(line, "pack %lx", &value) == 1 && value == crc;
        while (same_pack && fgets(line, sizeof(line), f) != 0) {
            char text[4][16];
            unsigned variant = k_variant_emitted;
            if (sscanf(line, "%15s %15s %15s %15s %u", text[0], text[1], text[2], text[3], &variant) < 4)
                continue;
            memset(&entry, 0, sizeof(entry));
            for (uint32_t i = 0; i < 4; i++)
                entry.modules[i] = text[i][0] == '-' ? k_no_module : (uint32_t)strtoul(text[i], 0, 10);
            entry.variant = variant;
            if (const char *spec = strstr(line, " s")) {
                char *end = 0;
                entry.spec.mask = (uint32_t)strtoul(spec + 2, &end, 16);
                for (uint32_t k = 0; k < 32; k++)
                    if (entry.spec.mask & (1u << k))
                        for (uint32_t w = 0; w < k_spec_words; w++)
                            entry.spec.words[k][w] = (uint32_t)strtoul(end, &end, 16);
                entry.spec.hash = spec_hash(entry.spec);
            }
            if (s_listed *slot = g->listed.push()) // (list_program only adds lines that are not listed)
                *slot = entry;
        }
        fclose(f);
    }
    g->program_list = fopen(path, same_pack ? "a" : "w");
    if (g->program_list != 0 && !same_pack) {
        fprintf(g->program_list, "pack %08x\n", crc);
        fflush(g->program_list);
    }
}

// Compiles the listed programs the cache lacks (into the cache only: the game loads them when it asks for them).
void warm_programs(s_gles *g, s_shader_pack *pack)
{
    s_listed *entries = 0;
    uint32_t count = 0;
    {
        s_lock lock(&g->lock);
        count = g->listed.count;
        entries = count != 0 ? (s_listed *)malloc(count * sizeof(s_listed)) : 0;
        if (entries != 0)
            memcpy(entries, g->listed.items, count * sizeof(s_listed));
    }
    if (entries == 0 || !gl_enter(g)) {
        free(entries);
        return;
    }
    const double start = now_ms();
    uint32_t compiled = 0, failed = 0;
    for (uint32_t i = 0; i < count; i++) {
        s_program *p = (s_program *)calloc(1, sizeof(s_program));
        if (p == 0)
            break;
        s_shader **const stages[4] = { &p->vertex, &p->geometry, &p->fragment, &p->compute };
        p->variant = entries[i].variant;
        copy_spec(p, &entries[i].spec);
        bool modules = true;
        for (uint32_t s = 0; s < 4; s++)
            if (entries[i].modules[s] != k_no_module) {
                *stages[s] = (s_shader *)op_pack_xenos_module(&g->base, pack, entries[i].modules[s]);
                modules = modules && *stages[s] != 0;
            }
        if (is_merged(p->variant)) { // (a merged program's albedo module: in its variant)
            p->albedo = (s_shader *)op_pack_xenos_module(&g->base, pack, merged_albedo_module(p->variant));
            modules = modules && p->albedo != 0;
        }
        s_program scratch = *p; // (program_defines adds to the bindings: link_program makes p's; spec shared)
        s_text *defines = modules ? program_defines(g, &scratch) : 0;
        char bin[600], fail[600];
        const bool missing = defines != 0 && program_cache_path(g, p, defines, "bin", bin, sizeof(bin)) &&
                             program_cache_path(g, p, defines, "fail", fail, sizeof(fail)) && !file_exists(bin) &&
                             !file_exists(fail);
        free(defines);
        if (missing) {
            link_program(g, p, true);
            (p->name != 0 ? compiled : failed)++;
        }
        free_program(p);
    }
    free(entries);
    if (compiled + failed != 0) {
        log_text("compiled %u listed programs the cache lacked (%u did not compile) in %.1f s, rss %u MB\n", compiled,
                 failed, (now_ms() - start) / 1000.0, rss_mb());
    }
}

// The vertex elements a vertex shader can be specialized to (0: none, or specialization off).
uint32_t vertex_spec_mask(const s_gles *g, const s_shader *vertex)
{
    return g->vertex_spec && vertex != 0 ? vertex->record.attributes | vertex->record.buffer_elements : 0u;
}

// Lists p and links it (outside g->lock); a SPIR-V pack has nothing to compile (draws with p are skipped).
void list_and_link(s_gles *g, s_program *p)
{
    {
        s_lock lock(&g->lock);
        list_program(g, p);
    }
    const bool sources = p->compute != 0 ? p->compute->pack != 0
                                         : p->vertex->pack != 0 && (p->geometry == 0 || p->geometry->pack != 0) &&
                                               (p->fragment == 0 || p->fragment->pack != 0);
    if (sources)
        link_program(g, p, false);
}

// The program of a stage set, linked once: the first caller links it, others wait for it. A generic program whose
// vertex shader is specialized per draw (vertex_spec_mask) is only made: specialized() links it if a draw needs it.
s_program *program_for(s_gles *g, s_shader *vertex, s_shader *geometry, s_shader *fragment, s_shader *compute,
                       uint32_t variant = k_variant_emitted, const s_vspec *spec = 0, s_shader *albedo = 0)
{
    const bool link_now = spec != 0 || vertex_spec_mask(g, vertex) == 0;
    s_program *p = 0;
    bool link = false;
    {
        s_lock lock(&g->lock);
        for (s_program *q = g->programs; q != 0; q = q->next)
            if (q->vertex == vertex && q->geometry == geometry && q->fragment == fragment && q->compute == compute &&
                q->variant == variant && same_spec(q->spec, spec)) {
                p = q;
                break;
            }
        if (p == 0) {
            p = (s_program *)calloc(1, sizeof(s_program));
            if (p == 0)
                return 0;
            p->vertex = vertex;
            p->geometry = geometry;
            p->fragment = fragment;
            p->compute = compute;
            p->variant = variant;
            p->albedo = albedo; // (a merged program's: the variant names it, program_defines needs it)
            copy_spec(p, spec);
            p->next = g->programs;
            g->programs = p;
            link = link_now;
            p->deferred = !link_now;
            p->ready = !link_now;
        }
    }
    if (link) {
        list_and_link(g, p);
        __atomic_store_n(&p->ready, 1u, __ATOMIC_RELEASE);
    } else {
        while (!__atomic_load_n(&p->ready, __ATOMIC_ACQUIRE))
            sched_yield();
    }
    return p;
}

// Links a deferred program (its first draw without a specialization).
void ensure_linked(s_gles *g, s_program *p)
{
    if (__atomic_load_n(&p->deferred, __ATOMIC_ACQUIRE) && __atomic_exchange_n(&p->deferred, 0u, __ATOMIC_ACQ_REL))
        list_and_link(g, p);
}

// Links the specializations the program list has for `base` (a start's earlier runs drew with them): loaded now, at
// the pipeline's creation, not at their first draw (a binary load is 2-25 ms on the handheld).
void link_listed_specializations(s_gles *g, s_program *base)
{
    const uint32_t modules[4] = { module_of(base->vertex), module_of(base->geometry), module_of(base->fragment),
                                  k_no_module };
    s_vspec *found = 0;
    uint32_t count = 0;
    {
        s_lock lock(&g->lock);
        for (uint32_t i = 0; i < g->listed.count; i++) {
            const s_listed &entry = g->listed.items[i];
            if (entry.spec.mask == 0 || entry.variant != base->variant ||
                memcmp(entry.modules, modules, sizeof(modules)) != 0)
                continue;
            s_vspec *grown = (s_vspec *)realloc(found, (count + 1u) * sizeof(s_vspec));
            if (grown == 0)
                break;
            found = grown;
            found[count++] = entry.spec;
        }
    }
    for (uint32_t i = 0; i < count; i++)
        if (s_program *special = program_for(g, base->vertex, base->geometry, base->fragment, 0, base->variant,
                                             &found[i], base->albedo))
            if (base->spec_program == 0)
                base->spec_program = special;
    free(found);
}

s_pipeline *make_pipeline(s_gles *g, s_program *program, uint32_t bind_point, const s_gpu_graphics_state *state)
{
    s_pipeline *pipeline = (s_pipeline *)calloc(1, sizeof(s_pipeline));
    if (pipeline == 0)
        return 0;
    pipeline->bind_point = bind_point;
    pipeline->program = program;
    if (state != 0) {
        pipeline->state = *state;
        pipeline->mode = gl_topology(state->topology);
    }
    __atomic_add_fetch(&g->pipelines_created, 1u, __ATOMIC_RELAXED);
    return pipeline;
}

s_gpu_pipeline *op_graphics_pipeline_create_stages(s_gpu_backend *gpu, const s_gpu_shader_stage *stages,
                                                   uint32_t stage_count, gpu_pipeline_layout,
                                                   const s_gpu_graphics_state *state, uint32_t)
{
    s_gles *g = self_of(gpu);
    if (!gl_enter(g))
        return 0;
    s_shader *vertex = 0, *geometry = 0, *fragment = 0;
    for (uint32_t i = 0; i < stage_count; i++) {
        if (stages[i].stage == k_gpu_stage_vertex)
            vertex = (s_shader *)stages[i].module;
        else if (stages[i].stage == k_gpu_stage_geometry)
            geometry = (s_shader *)stages[i].module;
        else if (stages[i].stage == k_gpu_stage_fragment)
            fragment = (s_shader *)stages[i].module;
        else {
            LOG_ONCE("tessellation stages are not drawn with GLES yet\n");
            return 0;
        }
    }
    if (vertex == 0)
        return 0;
    // Without an alpha test (the frontend keys it: xe_state's fragcoord_offset[0]) the program drops its discard
    // (k_variant_opaque), if the fragment shader has one; with one, the handheld lighting keeps it (HANDHELD_ALPHA).
    const bool shader_alpha = has_alpha_test(fragment) && state != 0;
    const bool opaque = shader_alpha && state->fragcoord_offset[0] == 0;
    const bool alpha_tested = shader_alpha && state->fragcoord_offset[0] != 0;
    // HALO3_GLES_HANDHELD_ALBEDO: the albedo pass's material shaders (colour 1 the a2b10g10r10 normal, a depth buffer)
    // without their normal output (k_variant_no_normal): the handheld lighting never reads the normals
    const bool no_normal = g->handheld_albedo && fragment != 0 && state != 0 &&
                           albedo_targets(state->color_attachment_count, state->color_formats[1],
                                          state->depth_format != k_gpu_format_undefined) &&
                           module_bit(g->zero_off_modules, fragment) && !reads_gbuffer(fragment);
    // Restrict the shortcut to the known tangent-frame layouts, and only while using the simple
    // handheld response. Rigid meshes (notably bark), full SH and reflections keep their maps.
    const uint32_t family = vertex->module_index == 762 ? 1u : vertex->module_index == 56 ? 2u : 0u;
    const bool mesh_normal = (g->mesh_normals & family) && g->handheld_lighting == 2 && g->handheld_bump &&
                             !g->handheld_lm_sh && !g->single_pass && g->handheld_spec == 0.0f &&
                             g->handheld_probe == 0.0f && !g->no_albedo &&
                             g->handheld_env == 0.0f && fragment && state && (fragment->record.inputs & 14u) == 14u &&
                             albedo_targets(state->color_attachment_count, state->color_formats[1],
                                            state->depth_format != k_gpu_format_undefined) &&
                             !state->blend[0].enable && !reads_gbuffer(fragment) &&
                             module_bit(g->zero_off_modules, fragment);
    const uint32_t variant = handheld_eligible(g, fragment, state)
                                 ? (g->handheld_alpha && alpha_tested ? k_variant_handheld_alpha : k_variant_handheld)
                                 : (opaque ? k_variant_opaque : k_variant_emitted) | (no_normal ? k_variant_no_normal : 0u) |
                                       (mesh_normal ? k_variant_mesh_normal : 0u) |
                                       (fragment != 0 && state != 0 ? ((uint32_t)state->fragcoord_offset[1] & 15u) << k_variant_pwl_shift
                                                                    : 0u);
    s_program *program = program_for(g, vertex, geometry, fragment, 0, variant);
    if (program == 0)
        return 0;
    if (program->deferred)
        link_listed_specializations(g, program);
    sync_worker(g);
    s_pipeline *pipeline = make_pipeline(g, program, k_gpu_bind_graphics, state);
    if (pipeline != 0) {
        // the normal target keeps its clear (the shader leaves output 1); NOALBEDO with the handheld lighting: its
        // draws test and write depth themselves, the cost of a single geometry pass whose material shader would also
        // compute the albedo
        pipeline->overrides = ((variant & k_variant_no_normal) ? k_override_no_color1 : 0u) |
                              (g->no_albedo && lighting_handheld(variant) ? k_override_depth_write : 0u) |
                              ((g->handheld_equal || module_bit(g->equal_vs_modules, vertex)) &&
                                       lighting_handheld(variant)
                                   ? k_override_depth_equal
                                   : 0u);
        apply_overrides(pipeline->overrides, pipeline->state);
    }
    return (s_gpu_pipeline *)pipeline;
}

gpu_pipeline_handle op_compute_pipeline_create_handle(s_gpu_backend *gpu, gpu_shader module, const char *,
                                                      gpu_pipeline_layout)
{
    s_gles *g = self_of(gpu);
    if (module == GPU_NULL_HANDLE || !gl_enter(g))
        return GPU_NULL_HANDLE;
    if (g->no_compute && !module_bit(g->compute_modules, (const s_shader *)module)) {
        LOG_ONCE("HALO3_GLES_NO_COMPUTE: memexport compute shaders (GPU particles) are not compiled\n");
        return GPU_NULL_HANDLE;
    }
    s_program *program = program_for(g, 0, 0, 0, (s_shader *)module);
    sync_worker(g);
    return (gpu_pipeline_handle)program;
}

s_gpu_pipeline *op_pipeline_adopt(s_gpu_backend *gpu, gpu_pipeline_handle handle, gpu_pipeline_layout,
                                  uint32_t bind_point)
{
    if (handle == GPU_NULL_HANDLE)
        return 0;
    return (s_gpu_pipeline *)make_pipeline(self_of(gpu), (s_program *)handle, bind_point, 0);
}

void op_pipeline_destroy(s_gpu_backend *gpu, s_gpu_pipeline *pipeline)
{
    s_gles *g = self_of(gpu);
    if (g->pipeline == (const s_pipeline *)pipeline)
        g->pipeline = 0;
    free(pipeline); // its program stays with the shader pair
}

gpu_bind_layout op_pipeline_bind_layout(const s_gpu_backend *, const s_gpu_pipeline *, uint32_t set)
{
    return set == XE_SET_CONSTANTS   ? (gpu_bind_layout)k_layout_constants
           : set == XE_SET_TEXTURES ? (gpu_bind_layout)k_layout_textures
                                    : GPU_NULL_HANDLE;
}

uint32_t op_pipeline_vertex_streams(const s_gpu_backend *, const s_gpu_pipeline *) { return 0; }

gpu_pipeline_handle op_pipeline_library_vertex_input(s_gpu_backend *, const s_gpu_graphics_state *, uint32_t)
{
    return GPU_NULL_HANDLE;
}
gpu_pipeline_handle op_pipeline_library_pre_rasterization(s_gpu_backend *, const s_gpu_shader_stage *, uint32_t,
                                                          gpu_pipeline_layout, const s_gpu_graphics_state *, uint32_t)
{
    return GPU_NULL_HANDLE;
}
gpu_pipeline_handle op_pipeline_library_fragment_shader(s_gpu_backend *, gpu_shader, gpu_pipeline_layout, uint32_t)
{
    return GPU_NULL_HANDLE;
}
gpu_pipeline_handle op_pipeline_library_fragment_output(s_gpu_backend *, const s_gpu_graphics_state *)
{
    return GPU_NULL_HANDLE;
}
void op_pipeline_library_destroy(s_gpu_backend *, gpu_pipeline_handle) {}
s_gpu_pipeline *op_pipeline_link(s_gpu_backend *, const gpu_pipeline_handle *, gpu_pipeline_layout,
                                 const s_gpu_graphics_state *, uint32_t)
{
    return 0;
}
gpu_pipeline_handle op_pipeline_link_handle(s_gpu_backend *, const gpu_pipeline_handle *, gpu_pipeline_layout, uint32_t)
{
    return GPU_NULL_HANDLE;
}
void op_pipeline_replace(s_gpu_backend *, s_gpu_pipeline *, gpu_pipeline_handle) {}

void op_graphics_state_static_key(const s_gpu_backend *, const s_gpu_graphics_state *state, s_gpu_graphics_state *out)
{
    *out = *state;
}

// ---- operations: bind groups ----

gpu_bind_group op_bind_group_allocate(s_gpu_backend *gpu, gpu_bind_layout layout, uint32_t lifetime)
{
    s_gles *g = self_of(gpu);
    s_lock lock(&g->lock);
    s_group *group = g->free_groups;
    if (group != 0)
        g->free_groups = group->next;
    else if ((group = (s_group *)malloc(sizeof(s_group))) == 0)
        return GPU_NULL_HANDLE;
    memset(group, 0, sizeof(*group));
    group->layout = (uintptr_t)layout;
    group->lifetime = lifetime;
    if (lifetime == k_gpu_bind_frame || lifetime == k_gpu_bind_frame_textures) {
        s_frame &frame = g->frames[g->frame_slot];
        group->next = frame.groups;
        frame.groups = group;
    } else if (lifetime == k_gpu_bind_cached_textures) {
        if (s_group **slot = g->cached_groups.push())
            *slot = group;
    }
    return (gpu_bind_group)group;
}

void op_bind_group_free(s_gpu_backend *gpu, gpu_bind_group group)
{
    if (group != GPU_NULL_HANDLE)
        retire(self_of(gpu), 0, 0, (s_group *)group);
}

void op_bind_groups_reset_cached(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    s_lock lock(&g->lock);
    for (uint32_t i = 0; i < g->cached_groups.count; i++) {
        if (s_retired *r = g->retired.push()) {
            r->serial = g->frame_serial + 1u;
            r->group = g->cached_groups.items[i];
        }
    }
    g->cached_groups.count = 0;
}

void op_bind_write_buffer(s_gpu_backend *, gpu_bind_group group, uint32_t binding, uint32_t, uint32_t,
                          s_gpu_buffer *buffer, uint32_t offset, uint32_t range)
{
    s_group *g = (s_group *)group;
    if (binding >= k_group_buffers)
        return;
    s_buffer *b = buffer_of(buffer);
    g->buffers[binding].buffer = b;
    g->buffers[binding].offset = offset;
    g->buffers[binding].range = range != 0 ? range : (b != 0 ? b->size - offset : 0);
}

void op_bind_write_image(s_gpu_backend *, gpu_bind_group group, uint32_t binding, uint32_t, uint32_t, gpu_view view)
{
    if (binding < k_group_images)
        ((s_group *)group)->views[binding] = (s_view *)view;
}

void op_bind_write_sampler(s_gpu_backend *, gpu_bind_group group, uint32_t binding, uint32_t, gpu_sampler sampler)
{
    if (binding >= XE_BINDING_SAMPLER && binding < XE_BINDING_SAMPLER + k_group_samplers)
        ((s_group *)group)->samplers[binding - XE_BINDING_SAMPLER] = (const s_sampler *)sampler;
}

void op_bind_write_textures(s_gpu_backend *, gpu_bind_group group, uint32_t count, const uint32_t *binding,
                            const uint64_t *handle, uint32_t first_sampler)
{
    s_group *g = (s_group *)group;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t b = binding[i];
        if (b < first_sampler) {
            if (b < k_group_images)
                g->views[b] = (s_view *)(uintptr_t)handle[i];
        } else if (b >= XE_BINDING_SAMPLER && b < XE_BINDING_SAMPLER + k_group_samplers) {
            g->samplers[b - XE_BINDING_SAMPLER] = (const s_sampler *)(uintptr_t)handle[i];
        }
    }
}

// ---- operations: frames ----

// HALO3_FRAME_STATS: where the GPU memory is (lock held).
// HALO3_GLES_MEMORY=1: every 2 s (loading included), the process's resident memory and what malloc holds.
void allocator_report(s_gles *g)
{
    const double t = now_ms();
    if (t - g->allocator_report_ms < 2000.0)
        return;
    g->allocator_report_ms = t;
    const struct mallinfo m = mallinfo(); // glibc 2.31 on the handheld: no mallinfo2 (int fields: fine below 2 GB)
    log_text("allocator: rss %u MB, malloc in use %.1f MB (arenas %.1f MB, mmapped %.1f MB in %d), free in arenas %.1f "
             "MB, frame %u, objects %llu, uploaded %.1f MB\n", rss_mb(), (double)(m.uordblks + m.hblkhd) / 1048576.0,
             (double)m.arena / 1048576.0, (double)m.hblkhd / 1048576.0, m.hblks, (double)m.fordblks / 1048576.0,
             g->frame_serial, (unsigned long long)g->object_serial, (double)g->upload_bytes / 1048576.0);
}

void memory_report(s_gles *g)
{
    uint64_t total = 0, sampled = 0, unused_level0 = 0, decoded = 0, bc = 0, targets = 0;
    uint64_t by_format[k_gpu_format_count] = {}, rgb565 = 0;
    uint32_t count = 0;
    for (const s_image *i = g->images; i != 0; i = i->next) {
        count++;
        total += i->bytes;
        const bool target = (i->desc.usage & (k_gpu_image_color_attachment | k_gpu_image_depth_stencil_attachment |
                                              k_gpu_image_storage)) != 0;
        if (target) {
            targets += i->bytes;
            continue;
        }
        sampled += i->bytes;
        if (i->desc.format < k_gpu_format_count)
            by_format[i->desc.format] += i->bytes;
        if (i->format.conversion == k_convert_bc1_565)
            rgb565 += i->bytes;
        if (i->uploaded_levels != 0 && (i->uploaded_levels & 1u) == 0)
            unused_level0 += i->level0_bytes;
        if (i->bc_bytes != 0) {
            decoded += i->bytes;
            bc += i->bc_bytes;
        }
    }
    const double mb = 1.0 / (1024.0 * 1024.0);
    log_text("memory: %u images %.1f MB (render targets %.1f, textures %.1f: never-loaded level 0 %.1f, BC decoded "
             "%.1f from %.1f), buffers %.1f MB; kept converted %.1f MB (%u reused); encoded by the worker %u "
             "(%.1f MB queued); %u MB available\n", count, total * mb, targets * mb, sampled * mb, unused_level0 * mb,
             decoded * mb, bc * mb, __atomic_load_n(&g->buffer_bytes, __ATOMIC_RELAXED) * mb, g->kept_bytes * mb,
             g->kept_reused, g->async_converted, g->convert_queued_bytes * mb, memory_available_mb());
    log_text("draws: %u issued, %u skipped\n", g->draws, g->draws_skipped);
    char line[512];
    int n = snprintf(line, sizeof(line), "memory: textures by format (MB):");
    for (uint32_t f = 0; f < k_gpu_format_count && n > 0 && (size_t)n < sizeof(line) - 48; f++)
        if (by_format[f] >= (1u << 20))
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %.1f", gpu_format_name(f), by_format[f] * mb);
    log_text("%s; opaque BC1 as RGB565 %.1f\n", line, rgb565 * mb);
}

void harvest_queries(s_gles *, s_frame &frame) { frame.query_count = 0; } // results are read on demand

gpu_result op_frame_begin(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g))
        return k_gpu_error;
    if (g->stall_frame != 0 && g->frame_serial + 1u == g->stall_frame) // HALO3_GLES_STALL_FRAME: a compile-sized stall
        usleep(10u * 1000u * 1000u);
    s_lock lock(&g->lock);
    const uint32_t serial = g->frame_serial + 1u;
    const uint32_t slot = serial % g->frames_in_flight;
    s_frame &frame = g->frames[slot];
    wait_fence(g, frame);
    harvest_queries(g, frame);
    for (s_group *group = frame.groups; group != 0;) {
        s_group *next = group->next;
        free_group(g, group);
        group = next;
    }
    frame.groups = 0;
    collect_retired(g);
    frame.serial = serial;
    g->frame_serial = serial;
    g_gles_bloom_dropped = g->bloom_every > 1 && serial % g->bloom_every != 0; // (bloom_dropped)
    g->frame_passes = 0;
    g->scene_depth = 0;
    g->frame_slot = slot;
    g->recording = 1;
    g->pending_gamma.valid = false;
    if (g->fast_binds && !g->intro_logged && serial >= 120u && (g->profile.level >= 4 || getenv("HALO3_GLES_FAST_BINDS_LOG") != 0)) {
        g->intro_logged = true;
        const uint32_t np = g->intro_progs != 0 ? g->intro_progs : 1u;
        log_text("fast_binds introspect (%u progs): units %u->%u (avg %.2f->%.2f), attrs %u->%u (avg %.2f->%.2f), avg active UBOs %.2f/6\n",
                 g->intro_progs, g->intro_units_before, g->intro_units_after, (double)g->intro_units_before / np,
                 (double)g->intro_units_after / np, g->intro_attrs_before, g->intro_attrs_after,
                 (double)g->intro_attrs_before / np, (double)g->intro_attrs_after / np, (double)g->intro_ubos_active / np);
    }
    if (g->profile.level != 0) {
        profile_report(g);
        profile_begin(g, 1, "frame start (before a pass)");
    }
    if (g->memory_report != 0 && serial % g->memory_report == 0)
        memory_report(g);
    if (g->profile.level != 0 && serial % 600 == 0) {
        log_text("profile: %u framebuffers made, %u copies into unread images in 600 frames\n", g->fbos_made,
                 g->unread_copies);
        g->fbos_made = g->unread_copies = 0;
    }
    if (g->single_pass != 0 && serial % 600 == 0) {
        s_single_pass &sp = *g->single_pass;
        log_text("single pass: %.1f albedo draws captured, %.1f lighting draws merged, %.2f captures lost per frame; "
                 "%u of 600 frames vetoed (a G-buffer reader of no mesh)\n",
                 sp.captured_draws / 600.0, sp.merged_draws / 600.0, sp.lost_draws / 600.0, sp.vetoed_frames);
        sp.captured_draws = sp.merged_draws = sp.lost_draws = sp.vetoed_frames = 0;
    }
    if (g->held != 0 && serial % 600 == 0) {
        s_held_draws &h = *g->held;
        log_text("sort: %.1f draws held, program runs %.1f -> %.1f per frame, %.1f repeat a mesh; not held: %.1f pass, "
                 "%.1f depth, %.1f stencil, %.1f blend, %.1f alpha test, %.1f programs\n", h.held / 600.0,
                 h.switches_before / 600.0, h.switches_after / 600.0, h.repeats / 600.0, h.refused[0] / 600.0,
                 h.refused[1] / 600.0, h.refused[2] / 600.0, h.refused[3] / 600.0, h.refused[4] / 600.0,
                 h.refused[5] / 600.0);
        h.held = h.switches_before = h.switches_after = h.repeats = 0;
        memset(h.refused, 0, sizeof(h.refused));
    }
    if (g->allocator_reports)
        allocator_report(g);
    return k_gpu_ok;
}

gpu_result op_frame_end(s_gpu_backend *gpu, uint32_t wait)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g))
        return k_gpu_error;
    if (g->rendering)
        g->rendering = 0;
    if (tracing(g))
        log_text("trace frame end: %u draws issued, %u skipped so far\n", g->draws, g->draws_skipped);
    if (g->gl_thread && g->frame_serial % 180u == 0) {
        char line[2048];
        gles_thread_report(line, sizeof(line));
        log_text("%s (180 frames)\n", line);
        gles_thread_report_passes(line, sizeof(line));
        if (line[0] != 0) {
            log_text("%s\n", line);
            // HALO3_GLES_TIMELINE=FILE: once FILE.now exists (a batch makes it), the GL thread's recent binds, copies
            // and swaps go to FILE
            const char *timeline = getenv("HALO3_GLES_TIMELINE");
            char trigger[256];
            if (timeline != 0 && snprintf(trigger, sizeof(trigger), "%s.now", timeline) > 0 && unlink(trigger) == 0)
                gles_thread_timeline(timeline);
        }
    }
    finish_conversions(g);
    profile_begin(g, 1, "between frames (the game, CPU)");
    s_lock lock(&g->lock);
    s_frame &frame = g->frames[g->frame_slot];
    frame.fence = g_gl.glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (g->scene_least < g->scene_most)
        gles_thread_mark();
    g_gl.glFlush();
    g->recording = 0;
    if (s_occlusion_stats *const o = g->occlusion) {
        for (uint32_t i = 0; i < o->used; i++) {
            GLuint passed = 1;
            g_gl.glGetQueryObjectuiv(o->queries[i], GL_QUERY_RESULT, &passed); // (waits: a measurement)
            o->draws++;
            o->indices += o->counts[i];
            if (!passed) {
                o->hidden_draws++;
                o->hidden_indices += o->counts[i];
            }
        }
        o->used = 0;
        if (++o->frames == 30) {
            log_text("occlusion: %.0f depth-tested redraws/frame, %.1f%% of them hidden (%.1f%% of their %.0f indices)\n",
                     o->draws / 30.0, o->draws ? 100.0 * o->hidden_draws / o->draws : 0.0,
                     o->indices ? 100.0 * o->hidden_indices / o->indices : 0.0, o->indices / 30.0);
            o->used = o->frames = 0;
            o->draws = o->hidden_draws = o->indices = o->hidden_indices = 0;
        }
    }
    if (wait)
        wait_fence(g, frame);
    return k_gpu_ok;
}

gpu_result op_frame_wait(s_gpu_backend *gpu, uint32_t slot)
{
    s_gles *g = self_of(gpu);
    if (slot >= g->frames_in_flight)
        return k_gpu_error;
    if (g->recording && slot == g->frame_slot)
        return k_gpu_not_ready;
    if (!gl_enter(g))
        return k_gpu_error;
    // (the frontend waits for a frame to read back what it resolved: a CPU / GPU serialization when it is the last)
    s_profile_scope scope(g, slot == (g->frame_slot + g->frames_in_flight - 1u) % g->frames_in_flight
                                 ? "frame wait: the previous frame (a CPU readback)"
                                 : "frame wait: an older frame (a CPU readback)");
    s_lock lock(&g->lock);
    wait_fence(g, g->frames[slot]);
    return k_gpu_ok;
}

// ---- operations: render targets ----

void op_render_target_destroy(s_gpu_backend *gpu, s_gpu_render_target *target);

s_gpu_render_target *op_render_target_create(s_gpu_backend *gpu, uint32_t width, uint32_t height, uint32_t color_format,
                                             uint32_t flags)
{
    s_render_target *t = (s_render_target *)calloc(1, sizeof(s_render_target));
    if (t == 0)
        return 0;
    t->width = width;
    t->height = height;
    t->color_format = color_format;
    t->depth_format = (flags & k_gpu_render_target_depth) != 0 ? gpu->caps.depth_stencil_format : k_gpu_format_undefined;
    t->pitch = width * 4u;
    s_gpu_image_desc desc = {};
    desc.view_type = k_gpu_view_2d;
    desc.format = color_format;
    desc.width = width;
    desc.height = height;
    desc.depth = desc.mip_levels = desc.array_layers = 1;
    desc.usage = k_gpu_image_sampled | k_gpu_image_color_attachment | k_gpu_image_transfer_src | k_gpu_image_transfer_dst;
    t->color = image_of(op_image_create(gpu, &desc));
    t->readback = buffer_of(op_buffer_create(gpu, t->pitch * height, k_gpu_buffer_transfer_dst, k_gpu_memory_readback));
    if (t->color == 0 || t->readback == 0) {
        op_render_target_destroy(gpu, (s_gpu_render_target *)t);
        return 0;
    }
    return (s_gpu_render_target *)t;
}

void op_render_target_destroy(s_gpu_backend *gpu, s_gpu_render_target *target)
{
    s_render_target *t = (s_render_target *)target;
    if (t == 0)
        return;
    if (t->color != 0)
        op_image_destroy(gpu, (s_gpu_image *)t->color);
    if (t->readback != 0)
        op_buffer_destroy(gpu, (s_gpu_buffer *)t->readback);
    free(t);
}

void op_render_target_get_info(const s_gpu_backend *, const s_gpu_render_target *target, s_gpu_render_target_info *out)
{
    const s_render_target *t = (const s_render_target *)target;
    out->width = t->width;
    out->height = t->height;
    out->color_format = t->color_format;
    out->depth_format = t->depth_format;
    out->readback_row_pitch = t->pitch;
}

s_gpu_image *op_render_target_color_image(s_gpu_backend *, s_gpu_render_target *target)
{
    return (s_gpu_image *)((s_render_target *)target)->color;
}

const void *op_render_target_read(s_gpu_backend *, s_gpu_render_target *target)
{
    return ((s_render_target *)target)->readback->mapped;
}

// ---- operations: rendering, clears ----

// Clears colour attachment `i` of the bound draw framebuffer (`cls`: its class, the glClearBuffer kind) to `color`.
void clear_color_buffer(GLint i, uint8_t cls, const GLfloat color[4])
{
    g_gl.glColorMaski((GLuint)i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (cls == k_class_uint) {
        const GLuint v[4] = { (GLuint)color[0], (GLuint)color[1], (GLuint)color[2], (GLuint)color[3] };
        g_gl.glClearBufferuiv(GL_COLOR, i, v);
    } else if (cls == k_class_sint) {
        const GLint v[4] = { (GLint)color[0], (GLint)color[1], (GLint)color[2], (GLint)color[3] };
        g_gl.glClearBufferiv(GL_COLOR, i, v);
    } else {
        g_gl.glClearBufferfv(GL_COLOR, i, color);
    }
}

// Clears the bound draw framebuffer's depth and / or stencil (their write masks opened first).
void clear_depth_stencil(bool depth, bool stencil, GLfloat depth_value, GLint stencil_value)
{
    if (depth)
        g_gl.glDepthMask(GL_TRUE);
    if (stencil)
        g_gl.glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xffu);
    if (depth && stencil)
        g_gl.glClearBufferfi(GL_DEPTH_STENCIL, 0, depth_value, stencil_value);
    else if (depth)
        g_gl.glClearBufferfv(GL_DEPTH, 0, &depth_value);
    else if (stencil)
        g_gl.glClearBufferiv(GL_STENCIL, 0, &stencil_value);
}

// The pass's framebuffer again before its draws and clears: a copy, helper or readback inside a pass (the bloom
// chain copies its target after each draw) binds its own, and the pass's next draw rendered into the copy's
// destination - the texture it samples (the blur's second half lost, and a feedback loop for the driver).
void bind_pass_framebuffer(s_gles *g)
{
    if (!g->rendering || g->shadow.draw_fbo == g->pass_fbo)
        return;
    // (looked up again: the framebuffer cache may have dropped it since)
    label_bind('R', g->frame_passes - 1, g->rendering_width, g->rendering_height);
    g->pass_fbo = framebuffer_for(g, g->attachments, g->attachment_count, g->rendering_depth);
    bind_draw_framebuffer(g, g->pass_fbo);
}

void clear_attachments(s_gles *g, const s_gpu_clear &clear, const int32_t *rect)
{
    bind_pass_framebuffer(g);
    int32_t region[4];
    if (rect != 0 && g->pass_region[0] != 0) {
        const int32_t sized[4] = { rect[0], rect[1], rect[2] - rect[0], rect[3] - rect[1] };
        region_rect(g, sized, region);
        region[2] += region[0];
        region[3] += region[1];
        rect = region;
    }
    s_shadow &sh = g->shadow;
    if (g->fast_binds && sh.valid) {
        if (rect != 0) {
            if (!sh.scissor_on) {
                g_gl.glEnable(GL_SCISSOR_TEST);
                sh.scissor_on = true;
            }
            const int32_t sc[4] = { rect[0], rect[1], rect[2] - rect[0], rect[3] - rect[1] };
            if (memcmp(sh.scissor, sc, sizeof(sc)) != 0) {
                g_gl.glScissor(sc[0], sc[1], sc[2], sc[3]);
                memcpy(sh.scissor, sc, sizeof(sc));
            }
        } else if (sh.scissor_on) {
            g_gl.glDisable(GL_SCISSOR_TEST);
            sh.scissor_on = false;
        }
        if (clear.flags & k_gpu_clear_color)
            for (uint32_t i = 0; i < g->attachment_count; i++)
                if ((clear.color_mask & (1u << i)) != 0 && g->attachment_class[i] != 0xff) {
                    clear_color_buffer((GLint)i, g->attachment_class[i], clear.color);
                    sh.state.blend[i].write_mask = 15u;
                }
        const bool cd = (clear.flags & k_gpu_clear_depth) != 0 && g->rendering_depth != 0;
        const bool cs = (clear.flags & k_gpu_clear_stencil) != 0 && g->rendering_depth != 0 &&
                        g->rendering_depth->format.format == GL_DEPTH_STENCIL;
        clear_depth_stencil(cd, cs, clear.depth, (GLint)clear.stencil);
        if (cd)
            sh.state.depth_write = 2; // sentinel: glDepthMask(TRUE) was set without touching GL_DEPTH_TEST
        if (cs)
            sh.state.stencil_front.write_mask = sh.state.stencil_back.write_mask = 0xffu;
        return;
    }
    if (rect != 0) {
        g_gl.glEnable(GL_SCISSOR_TEST);
        g_gl.glScissor(rect[0], rect[1], rect[2] - rect[0], rect[3] - rect[1]);
    } else {
        g_gl.glDisable(GL_SCISSOR_TEST);
    }
    if (clear.flags & k_gpu_clear_color)
        for (uint32_t i = 0; i < g->attachment_count; i++)
            if ((clear.color_mask & (1u << i)) != 0 && g->attachment_class[i] != 0xff)
                clear_color_buffer((GLint)i, g->attachment_class[i], clear.color);
    clear_depth_stencil((clear.flags & k_gpu_clear_depth) != 0 && g->rendering_depth != 0,
                        (clear.flags & k_gpu_clear_stencil) != 0 && g->rendering_depth != 0 &&
                            g->rendering_depth->format.format == GL_DEPTH_STENCIL,
                        clear.depth, (GLint)clear.stencil);
    // masks and scissor: set again at the next draw
    const GLuint fbo = sh.draw_fbo;
    sh.valid = false;
    sh.draw_fbo = fbo;
}

// A render target's first contents: zero (depth 1, stencil 0), on the recording thread before its first pass. GL
// leaves new storage undefined; on the Mali, after a run's in-game compiles had freed the compiler's memory, new
// targets held another allocation's bytes, and the parts of a target no pass ever draws (the bloom chain's borders)
// kept that garbage (NaN, ~65000) on screen at the edges for the whole run.
void clear_new_target(s_gles *g, s_image *image)
{
    image->needs_clear = 0;
    if (image->target != GL_TEXTURE_2D)
        return;
    if (!bind_scratch(g, GL_DRAW_FRAMEBUFFER, image, 0, 0, true))
        return;
    g_gl.glDisable(GL_SCISSOR_TEST);
    static const GLfloat zero[4] = {};
    if (image->format.cls == k_class_depth)
        clear_depth_stencil(true, image->format.format == GL_DEPTH_STENCIL, 1.0f, 0);
    else
        clear_color_buffer(0, image->format.cls, zero);
    g->shadow.valid = false; // (scissor, masks, the framebuffer: the next pass and draw set them again)
}

// Before a copy into `image` on the recording thread: a whole-image copy defines a new render target's contents, a
// partial one first needs the clear (clear_new_target).
void define_copy_target(s_gles *g, s_image *image, bool whole)
{
    if (!image->needs_clear)
        return;
    if (whole)
        image->needs_clear = 0;
    else
        clear_new_target(g, image);
}

// Something reads `image` this frame (s_image::read_frame: copies into images nothing reads are wasted work).
void mark_read(const s_gles *g, const s_image *image)
{
    if (image != 0)
        ((s_image *)image)->read_frame = g->frame_serial;
}

void rename_image(s_gles *g, s_image *image, bool force = false);
bool copy_pass(s_gles *g, s_image *source, int32_t sx, int32_t sy, uint32_t width, uint32_t height, s_image *destination,
               uint32_t level, uint32_t layer, int32_t dx, int32_t dy);

// HALO3_GLES_RENAME_TARGETS: a small colour target a pass renders into again in a frame (the bloom chain: 120x68 /
// 30x17 / 8x4 written going down and again coming up, copied from in between) takes another of its textures first,
// its contents carried over by a copy: the Mali waits on the CPU before a pass renders into a target whose earlier
// pass is still queued and read since (cvci1: 19 ms in begin_rendering, the GPU then idle - ~9 ms a frame).
void rename_target(s_gles *g, s_image *image)
{
    if (image->target != GL_TEXTURE_2D || image->desc.mip_levels != 1 || image->level_offset != 0 ||
        image->level0_bytes > k_small_image_bytes || image->format.cls != k_class_float)
        return;
    s_image old = *image; // (the texture the earlier pass wrote: copied into the new one, which the pass may load)
    rename_image(g, image, true);
    if (image->name == old.name)
        return; // (every texture in flight: the driver waits, as without renaming)
    g->preserving = true;
    copy_pass(g, &old, 0, 0, image->desc.width, image->desc.height, image, 0, 0, 0, 0);
    g->preserving = false;
}

// The bloom / exposure chain's images: small float targets (120x68 down to 1x1 and back, no depth) and their copies
bool bloom_image(const s_image *image)
{
    return image->desc.format == k_gpu_format_r16g16b16a16_sfloat && image->desc.width <= 128 &&
           image->desc.height <= 128;
}

// HALO3_GLES_BLOOM_EVERY=n (default 1): the bloom runs on every n-th frame. On the others the chain's passes into
// images larger than 1x1 are dropped whole (no framebuffer bound, no clear, no draw), and so are copies out of them and
// (g_gles_bloom_dropped) the frontend's resolve handoffs of them, which swap a target's and its texture's images:
// swapped without a render, the textures held images two runs old. Their textures keep the last run's bloom, which
// the composite reads. The exposure's 1x1 passes, copies and readbacks run every frame (on the last run's 6x6): Halo 3
// rotates its luminance through several 1x1 textures, and any skipped one left the game reading 0 on some frames (the
// exposure sank, shaders that apply it went black: PC rb2-rb4, logged with a temporary write_back print).
bool bloom_dropped(const s_image *image)
{
    return image->chain_target && gles_bloom_frozen(image->desc.width, image->desc.height);
}

// The texture the exposure's 1x1 pass reads at `unit` (HALO3_GLES_BLOOM_EVERY). That pass runs every frame, but what
// it measures (the 6x6 downsample) is overwritten later in a frame by the bloom's blur, and on a frame without the
// bloom the frontend's handoffs leave its texture on the other image of the pair, holding the blur (the exposure came
// out 1.4-2x too dark: PC rb5). A frame with the bloom copies what the pass reads from a chain target into the unit's
// copy (once a frame); a frame without it reads the copy. (Identity swizzles only: the copy's texture object has its
// own.) Called in measure passes only (g->measure_pass).
GLuint bloom_measure_view(s_gles *g, uint32_t unit, const s_view *view, uint64_t *serial)
{
    s_image *image = view->image;
    static const GLint k_identity[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
    if (!image->chain_target || image->desc.width * image->desc.height <= 1u ||
        memcmp(view->swizzle, k_identity, sizeof(k_identity)) != 0)
        return image->name;
    auto &copy = g->measured[unit];
    const bool fits = copy.name != 0 && copy.width == image->desc.width && copy.height == image->desc.height &&
                      copy.internal == image->format.internal;
    if (g_gles_bloom_dropped != 0) {
        if (!fits)
            return image->name;
        *serial = k_dummy_serial - 1u - unit; // (no image's)
        return copy.name;
    }
    if (!fits) {
        if (copy.name != 0)
            g_gl.glDeleteTextures(1, &copy.name);
        g_gl.glGenTextures(1, &copy.name);
        set_unit(g, unit);
        g_gl.glBindTexture(GL_TEXTURE_2D, copy.name);
        g_gl.glTexStorage2D(GL_TEXTURE_2D, 1, image->format.internal, (GLsizei)image->desc.width,
                            (GLsizei)image->desc.height);
        g->shadow.texture[unit] = ~0ull; // (rebound by the caller)
        copy.width = image->desc.width;
        copy.height = image->desc.height;
        copy.internal = image->format.internal;
    } else if (copy.source == image->serial && copy.frame == g->frame_serial) {
        return image->name; // (copied for an earlier draw)
    }
    g_gl.glCopyImageSubData(image->name, image->target, 0, 0, 0, 0, copy.name, GL_TEXTURE_2D, 0, 0, 0, 0,
                            (GLsizei)image->desc.width, (GLsizei)image->desc.height, 1);
    copy.source = image->serial;
    copy.frame = g->frame_serial;
    return image->name;
}

// HALO3_GLES_SCENE_LEAST: the scene's scale follows the load, a tenth at a time. It falls when frames take over 34.5 ms
// and the GPU is what is late: still at the frame before when this one's scene reaches it. (A smaller picture does
// nothing for frames that wait for the game.) It rises again after a second or so of frames under 28 ms (the GPU is
// never idle at 30 fps: one frame overlaps the next); a rise that had to be taken back makes the next one wait twice as
// long, up to 16 s.
void scene_control(s_gles *g)
{
    const double t = now_ms(), took = t - g->scene_time;
    const uint32_t seen = gles_thread_mark_busy(); // (at the last scene's start)
    g->scene_time = t;
    gles_thread_mark_look();
    if (took > 250.0) // (a load, a pause)
        return;
    g->scene_mean += (took - g->scene_mean) * 0.2;
    if (seen == ~0u)
        return;
    const bool busy = seen != 0, slow = g->scene_mean > 34.5;
    g->scene_late = slow && busy ? g->scene_late + 1u : g->scene_late / 2u;
    g->scene_calm = g->scene_mean < 28.0 ? g->scene_calm + 1u : g->scene_calm / 2u;
    if (g->scene_late >= 5u && g->scene_scale > g->scene_least) {
        const bool taken_back = g->scene_raised != 0 && g->frame_serial - g->scene_raised < 90u;
        g->scene_patience = !taken_back ? 30u : g->scene_patience < 480u ? g->scene_patience * 2u : 480u;
        g->scene_scale = g->scene_scale - g->scene_least > 10u ? g->scene_scale - 10u : g->scene_least;
        g->scene_late = g->scene_calm = 0;
    } else if (g->scene_calm >= g->scene_patience && g->scene_scale < g->scene_most) {
        g->scene_scale = g->scene_most - g->scene_scale > 10u ? g->scene_scale + 10u : g->scene_most;
        g->scene_raised = g->frame_serial;
        g->scene_calm = 0;
    }
    if (g->frame_serial % 180u == 0)
        log_text("scene scale: %u%% (mean frame %.1f ms, GPU %s)\n", g->scene_scale, g->scene_mean, busy ? "late" : "in time");
}

// HALO3_GLES_SCENE_SCALE: whether the pass draws into a corner of its targets (g->pass_region). The frame's scene starts
// with the albedo pass that clears its depth; every pass on that depth buffer belongs to it, and so does one that draws
// on over a scaled picture. Those passes read each other's results by the pixel's own position, so they need nothing
// else; the full-screen passes after them scale their coordinates (XE_SCENE_UV).
void scene_begin_pass(s_gles *g, s_image **c, uint32_t count, s_image *d, const s_gpu_clear *clear)
{
    g->pass_region[0] = g->pass_region[1] = 0;
    const s_image *const first = count != 0 && c[0] != 0 ? c[0] : d;
    const uint32_t cleared = clear != 0 ? clear->flags : 0u;
    if (g->scene_least < 100 && g->pass_albedo && (cleared & k_gpu_clear_depth) != 0 && first->desc.width >= 240) {
        if (g->scene_least < g->scene_most && g->scene_frame != g->frame_serial) // (once, also for a split screen's views)
            scene_control(g);
        g->scene_frame = g->frame_serial;
        g->scene_depth = d->serial; // (at 100 % too: the last frame's corner ends here)
        for (uint32_t a = 0; a < 2; a++) {
            const uint32_t size = a == 0 ? first->desc.width : first->desc.height, part = (size * g->scene_scale + 50u) / 100u;
            d->region[a] = g->scene_scale < 100 && size != 0 ? (part != 0 ? part : 1u) : 0u;
        }
    }
    if (d != 0 && d->serial == g->scene_depth) {
        memcpy(g->pass_region, d->region, sizeof(g->pass_region));
    } else {
        for (uint32_t i = 0; i < count && g->pass_region[0] == 0; i++)
            if (c[i] != 0 && ((cleared & (k_gpu_clear_color | k_gpu_discard_color)) == 0 ||
                              (clear->color_mask & (1u << i)) == 0)) // (one cleared or discarded is new)
                memcpy(g->pass_region, c[i]->region, sizeof(g->pass_region));
    }
    for (uint32_t i = 0; i < count; i++)
        if (c[i] != 0)
            memcpy(c[i]->region, g->pass_region, sizeof(c[i]->region));
}

void op_cmd_begin_rendering(s_gpu_backend *gpu, s_gpu_image *const *colors, uint32_t color_count, s_gpu_image *depth,
                            const s_gpu_clear *clear)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g))
        return;
    struct s_timer { // (PROFILE=4: a pass begin that blocks; not a profile scope, which would nest the pass's entry)
        s_gles *g;
        double start;
        ~s_timer()
        {
            if (g->profile.level == 4 && now_ms() - start > k_slow_call_ms)
                report_slow_call(g, "begin rendering", now_ms() - start);
        }
    } timer = { g, g->profile.level == 4 ? now_ms() : 0.0 };
    purge_dead_framebuffers(g);
    s_image *c[GPU_MAX_COLOR_ATTACHMENTS] = {};
    const uint32_t count = color_count < GPU_MAX_COLOR_ATTACHMENTS ? color_count : GPU_MAX_COLOR_ATTACHMENTS;
    s_image *d = image_of(depth);
    // the bloom / exposure chain's passes (every target a small RGBA16F image, no depth: 90x90 down to 1x1 and back);
    // HALO3_GLES_BLOOM_EVERY: on a frame without the bloom its passes into images larger than 1x1 reach nothing below
    // (no storage, rename, clear or draw: bloom_dropped)
    bool bloom_chain = d == 0 && count != 0;
    for (uint32_t i = 0; i < count; i++) {
        c[i] = image_of(colors[i]);
        bloom_chain = bloom_chain && c[i] != 0 && bloom_image(c[i]);
    }
    for (uint32_t i = 0; bloom_chain && i < count; i++)
        c[i]->chain_target = true;
    bool dropped = bloom_chain;
    for (uint32_t i = 0; dropped && i < count; i++)
        dropped = bloom_dropped(c[i]);
    g->chain_dropped = dropped;
    g->measure_pass = g->bloom_every > 1 && bloom_chain && count == 1 && c[0]->desc.width * c[0]->desc.height == 1u;
    if (dropped) {
        g->frame_passes++;
        g->pass_skipped = 1;
        g->rendering = 1;
        g->rendering_depth = 0;
        return;
    }
    const s_image *first = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (c[i] != 0 && !ensure_storage(g, c[i]))
            c[i] = 0;
        if (c[i] != 0 && c[i]->needs_clear)
            clear_new_target(g, c[i]);
        if (c[i] != 0 && g->rename_targets) {
            if (c[i]->written_frame == g->frame_serial)
                rename_target(g, c[i]);
            c[i]->written_frame = g->frame_serial;
        }
        g->attachment_class[i] = c[i] != 0 ? c[i]->format.cls : 0xff;
        if (first == 0)
            first = c[i];
    }
    if (d != 0 && d->needs_clear) // (needs_clear: its storage exists)
        clear_new_target(g, d);
    if (first == 0)
        first = d;
    if (first == 0)
        return;
    // the pass's draws skipped (prepare_draw): HALO3_GLES_SKIP_PASSES (numbered in the frame: the albedo and lighting
    // passes share their attachments), HALO3_GLES_NOALBEDO (the albedo pass)
    g->pass_albedo = albedo_targets(count, c[1] != 0 ? c[1]->desc.format : 0u, d != 0);
    scene_begin_pass(g, c, count, d, clear);
    // HALO3_GLES_NO_BLOOM: the bloom / exposure chain's passes draw nothing. The chain renders, copies and renders
    // again the same few small textures, and the Mali waits on the CPU at each reuse while earlier passes are queued,
    // the GPU draining meanwhile: ~9 ms a frame (q75-q83; renaming only moved the wait). No bloom, and the exposure
    // stays at the game's default.
    bloom_chain = bloom_chain && g->no_bloom;
    g->pass_skipped = (g->frame_passes < 32 && (g->skip_passes & (1u << g->frame_passes)) != 0) ||
                      (g->no_albedo && g->pass_albedo) || bloom_chain;
    if (g->single_pass != 0) {
        s_single_pass &sp = *g->single_pass;
        if (g->pass_albedo) {
            single_pass_turn_over(sp);
            sp.albedo_target = c[0] != 0 ? c[0]->serial : 0;
            sp.albedo_image_count = 0;
        }
        for (uint32_t i = 0; i < sp.albedo_image_count;) { // (an albedo copy rendered to holds something else now)
            bool target = d != 0 && d->serial == sp.albedo_images[i];
            for (uint32_t a = 0; a < count; a++)
                target = target || (c[a] != 0 && c[a]->serial == sp.albedo_images[i]);
            if (target)
                sp.albedo_images[i] = sp.albedo_images[--sp.albedo_image_count];
            else
                i++;
        }
    }
    profile_begin(g, 1, "pass #%u %ux%u %s%s%s %s", g->frame_passes++, first->desc.width, first->desc.height,
                  c[0] != 0 ? gpu_format_name(c[0]->desc.format) : "-", count > 1 ? " +" : "",
                  count > 1 ? (count > 2 ? "2-3 more" : "1 more") : "", d != 0 ? gpu_format_name(d->desc.format) : "");
    label_bind('p', g->frame_passes - 1, first->desc.width, first->desc.height);
    g->pass_fbo = framebuffer_for(g, c, count, d);
    bind_draw_framebuffer(g, g->pass_fbo);
    if (tracing(g))
        log_text("trace begin_rendering %ux%u: c0 %s c1 %s c2 %s c3 %s depth %s, clear %x mask %x color %.2f %.2f %.2f "
                 "%.2f depth %.2f\n", first->desc.width, first->desc.height,
                 c[0] ? gpu_format_name(c[0]->desc.format) : "-", count > 1 && c[1] ? gpu_format_name(c[1]->desc.format) : "-",
                 count > 2 && c[2] ? gpu_format_name(c[2]->desc.format) : "-",
                 count > 3 && c[3] ? gpu_format_name(c[3]->desc.format) : "-", d ? gpu_format_name(d->desc.format) : "-",
                 clear ? clear->flags : 0u, clear ? clear->color_mask : 0u, clear ? clear->color[0] : 0.0f,
                 clear ? clear->color[1] : 0.0f, clear ? clear->color[2] : 0.0f, clear ? clear->color[3] : 0.0f,
                 clear ? clear->depth : 0.0f);
    if (tracing(g))
        log_text("trace   targets: #%llu #%llu #%llu #%llu depth #%llu\n",
                 (unsigned long long)(c[0] ? c[0]->serial : 0), (unsigned long long)(count > 1 && c[1] ? c[1]->serial : 0),
                 (unsigned long long)(count > 2 && c[2] ? c[2]->serial : 0),
                 (unsigned long long)(count > 3 && c[3] ? c[3]->serial : 0), (unsigned long long)(d ? d->serial : 0));
    g->attachment_count = count;
    memcpy(g->attachments, c, sizeof(g->attachments));
    g->rendering_depth = d;
    g->rendering = 1;
    g->rendering_width = first->desc.width;
    g->rendering_height = first->desc.height;
    g->viewport[0] = g->viewport[1] = 0;
    g->viewport[2] = (int32_t)first->desc.width;
    g->viewport[3] = (int32_t)first->desc.height;
    g->depth_range[0] = 0.0f;
    g->depth_range[1] = 1.0f;
    memcpy(g->scissor, g->viewport, sizeof(g->scissor));
    if (clear == 0)
        return;
    if (clear->flags & k_gpu_discard_color) {
        GLenum discard[GPU_MAX_COLOR_ATTACHMENTS];
        GLsizei n = 0;
        for (uint32_t i = 0; i < count; i++)
            if (c[i] != 0 && (clear->color_mask & (1u << i)) != 0 && (clear->flags & k_gpu_clear_color) == 0)
                discard[n++] = GL_COLOR_ATTACHMENT0 + i;
        if (n != 0)
            g_gl.glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, n, discard);
    }
    if (clear->flags & (k_gpu_clear_color | k_gpu_clear_depth | k_gpu_clear_stencil))
        clear_attachments(g, *clear, 0);
}

void op_cmd_end_rendering(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (g->held != 0) // (no cmd_enter here)
        draw_held(g);
    if (g->rendering)
        profile_begin(g, 1, "outside passes");
    g->rendering = 0;
    g->rendering_depth = 0;
}

void op_cmd_clear_attachments(s_gpu_backend *gpu, const s_gpu_clear *clear, const int32_t *rects, uint32_t rect_count)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g) || !g->rendering || g->chain_dropped)
        return;
    if (rects == 0) {
        clear_attachments(g, *clear, 0);
        return;
    }
    for (uint32_t i = 0; i < rect_count; i++)
        clear_attachments(g, *clear, rects + 4 * i);
}

// ---- operations: copies ----

// The scaled scene's corner goes along with a copy of the whole picture (the scene's copies are)
void copy_region(const s_image *source, int32_t x, int32_t y, uint32_t width, uint32_t height, s_image *destination, bool whole)
{
    if (!whole) // (a part of the destination: its picture stays where it was)
        return;
    const bool all = x == 0 && y == 0 && width == source->desc.width && height == source->desc.height &&
                     source->desc.width != 0 && source->desc.height != 0;
    for (uint32_t a = 0; a < 2; a++) {
        const uint32_t from = a == 0 ? source->desc.width : source->desc.height;
        const uint32_t to = a == 0 ? destination->desc.width : destination->desc.height;
        const uint32_t part = all && source->region[a] != 0 ? (uint32_t)((uint64_t)source->region[a] * to / from) : 0u;
        destination->region[a] = part != 0 ? part : all && source->region[a] != 0 ? 1u : 0u;
    }
}

// A blit between two images (any thread state: it leaves the shadow's framebuffer binding unknown).
void blit(s_gles *g, s_image *source, uint32_t source_level, uint32_t source_layer, int32_t sx0, int32_t sy0,
          int32_t sx1, int32_t sy1, s_image *destination, uint32_t level, uint32_t layer, int32_t dx0, int32_t dy0,
          int32_t dx1, int32_t dy1, GLbitfield mask, GLenum filter)
{
    bind_scratch(g, GL_READ_FRAMEBUFFER, source, source_level, source_layer);
    bind_scratch(g, GL_DRAW_FRAMEBUFFER, destination, level, layer);
    if (g->shadow.scissor_on || !g->shadow.valid) {
        g_gl.glDisable(GL_SCISSOR_TEST);
        g->shadow.scissor_on = false;
    }
    if (mask & GL_COLOR_BUFFER_BIT)
        g_gl.glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (mask & GL_DEPTH_BUFFER_BIT)
        g_gl.glDepthMask(GL_TRUE);
    if (mask & GL_STENCIL_BUFFER_BIT)
        g_gl.glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xffu);
    g_gl.glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
    g->shadow.valid = false;
}

bool copy_pass(s_gles *g, s_image *source, int32_t sx, int32_t sy, uint32_t width, uint32_t height, s_image *destination,
               uint32_t level, uint32_t layer, int32_t dx, int32_t dy);

void op_cmd_copy_image(s_gpu_backend *gpu, s_gpu_image *source_handle, int32_t source_x, int32_t source_y,
                       uint32_t width, uint32_t height, s_gpu_image *destination_handle, uint32_t destination_level,
                       uint32_t destination_layer, int32_t destination_x, int32_t destination_y,
                       uint32_t destination_width, uint32_t destination_height)
{
    s_gles *g = self_of(gpu);
    const double entered = now_ms();
    s_profile_scope profile(g, "copy image");
    const double profiled = now_ms();
    s_image *source = image_of(source_handle), *destination = image_of(destination_handle);
    if (!cmd_enter(g) || source == 0 || destination == 0 || !ensure_storage(g, source) ||
        !ensure_storage(g, destination))
        return;
    if (bloom_dropped(source))
        return;
    if (source->level_offset != 0 || destination_level < destination->level_offset) {
        LOG_ONCE("a copy with a texture whose top levels are not stored is not done\n");
        return;
    }
    destination_level -= destination->level_offset;
    // HALO3_GLES_SKIP_NORMAL_COPY: the albedo pass's colour 1 (the a2b10g10r10 normal) is not copied out
    for (uint32_t i = 0; i < 8 && g->skip_copy_to[i] != 0; i++)
        if (destination->serial == g->skip_copy_to[i])
            return;
    if (g->skip_depth_copy && source->format.cls == k_class_depth)
        return;
    if (g->skip_normal_copy && source->desc.format == k_gpu_format_a2b10g10r10_unorm &&
        g->handheld_lighting != 0 && source->desc.width >= 240)
        return;
    mark_read(g, source);
    if (g->profile.level != 0 && destination->read_frame + 60 < g->frame_serial) {
        g->unread_copies++;
        LOG_LIMIT(12u, "profile: a copy into #%llu (%s %ux%u) nothing has read for 60 frames (from #%llu, %s)\n",
                  (unsigned long long)destination->serial, gpu_format_name(destination->desc.format),
                  destination->desc.width, destination->desc.height, (unsigned long long)source->serial,
                  g->rendering ? "in a pass" : "between passes");
    }
    // HALO3_GLES_SINGLE_PASS: the G-buffer's albedo as lighting reads it (a copy past the four tracked: its readers
    // would go unseen, so no merges next frame)
    if (g->single_pass != 0 && source->serial == g->single_pass->albedo_target) {
        s_single_pass &sp = *g->single_pass;
        const uint32_t tracked = sizeof(sp.albedo_images) / sizeof(sp.albedo_images[0]);
        if (sp.albedo_image_count < tracked)
            sp.albedo_images[sp.albedo_image_count++] = destination->serial;
        else
            sp.foreign_reader = true;
    }
    define_copy_target(g, destination,
                       destination_level == 0 && destination_layer == 0 && destination_x == 0 && destination_y == 0 &&
                           destination_width >= destination->desc.width && destination_height >= destination->desc.height);
    if (tracing(g))
        log_text("trace copy_image #%llu %s %d,%d %ux%u -> #%llu %s level %u layer %u %d,%d %ux%u (profile mark "
                 "%.2f ms, storage %.2f ms)\n",
                 (unsigned long long)source->serial, gpu_format_name(source->desc.format), source_x, source_y, width,
                 height, (unsigned long long)destination->serial, gpu_format_name(destination->desc.format),
                 destination_level, destination_layer, destination_x,
                 destination_y, destination_width, destination_height, profiled - entered, now_ms() - profiled);
    const bool same_size = width == destination_width && height == destination_height;
    copy_region(source, source_x, source_y, width, height, destination,
                destination_level == 0 && destination_layer == 0 && destination_x == 0 && destination_y == 0 &&
                    destination_width >= destination->desc.width && destination_height >= destination->desc.height);
    // Same-format copies of uncompressed float-class images (the resolves of render targets) as a pass (copy_pass),
    // else a framebuffer blit: the Mali driver's glCopyImageSubData and glBlitFramebuffer wait on the CPU for the GPU
    // to finish the source (~5.6 ms per resolve at 480x270, 18 a frame: over half the recording thread's wall time).
    const bool blittable = source->format.cls == k_class_float && source->format.block_bytes == 0 &&
                           destination->format.block_bytes == 0;
    // HALO3_GLES_COPY_TEXSUB=1 (an experiment): a copy inside a pass as glCopyTexSubImage2D from a read framebuffer,
    // the pass's draw framebuffer left bound (copy_pass's switch away from it blocked ~1.1 ms a copy in the bloom chain)
    if (g->copy_texsub != 0 && g->rendering && same_size && blittable && (g->copy_texsub >= 2 || width * height <= 128u * 128u) && source->target == GL_TEXTURE_2D &&
        destination->target == GL_TEXTURE_2D && destination_layer == 0 && source->format.internal == destination->format.internal) {
        bind_scratch(g, GL_READ_FRAMEBUFFER, source, 0, 0);
        set_unit(g, 0);
        g_gl.glBindTexture(GL_TEXTURE_2D, destination->name);
        g_gl.glCopyTexSubImage2D(GL_TEXTURE_2D, (GLint)destination_level, destination_x, destination_y, source_x, source_y,
                                 (GLsizei)width, (GLsizei)height);
        g->shadow.texture[0] = 0; // (unit 0's binding changed)
        g->shadow.last_tex_group = 0;
        return;
    }
    if (same_size && blittable &&
        copy_pass(g, source, source_x, source_y, width, height, destination, destination_level, destination_layer,
                  destination_x, destination_y))
        return;
    if (same_size && source->format.internal == destination->format.internal && !blittable) {
        g_gl.glCopyImageSubData(source->name, source->target, 0, source_x, source_y, 0, destination->name,
                                destination->target, (GLint)destination_level, destination_x, destination_y,
                                (GLint)destination_layer, (GLsizei)width, (GLsizei)height, 1);
        return;
    }
    const uint8_t sc = source->format.cls, dc = destination->format.cls;
    if (sc != dc) {
        LOG_ONCE("copy between %s and %s images is not done (no GL blit between their kinds)\n",
                 gpu_format_name(source->desc.format), gpu_format_name(destination->desc.format));
        return;
    }
    const GLbitfield mask = sc == k_class_depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT;
    const GLenum filter = sc == k_class_float && !same_size ? GL_LINEAR : GL_NEAREST;
    blit(g, source, 0, 0, source_x, source_y, source_x + (int32_t)width, source_y + (int32_t)height, destination,
         destination_level, destination_layer, destination_x, destination_y, destination_x + (int32_t)destination_width,
         destination_y + (int32_t)destination_height, mask, filter);
}

void op_cmd_copy_depth(s_gpu_backend *gpu, s_gpu_image *source, int32_t source_x, int32_t source_y, uint32_t width,
                       uint32_t height, s_gpu_image *destination, int32_t destination_x, int32_t destination_y)
{
    s_gles *g = self_of(gpu);
    if (g->skip_depth_copy)
        return;
    s_profile_scope profile(g, "copy depth");
    if (!cmd_enter(g) || source == 0 || destination == 0 || !ensure_storage(g, image_of(source)) ||
        !ensure_storage(g, image_of(destination)))
        return;
    s_image *const target = image_of(destination);
    const bool whole = destination_x == 0 && destination_y == 0 && width >= target->desc.width && height >= target->desc.height;
    copy_region(image_of(source), source_x, source_y, width, height, target, whole);
    mark_read(g, image_of(source));
    define_copy_target(g, target, whole);
    blit(g, image_of(source), 0, 0, source_x, source_y, source_x + (int32_t)width, source_y + (int32_t)height,
         image_of(destination), 0, 0, destination_x, destination_y, destination_x + (int32_t)width,
         destination_y + (int32_t)height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
}

void op_cmd_copy_rects(s_gpu_backend *gpu, s_gpu_image *source_handle, s_gpu_image *destination_handle,
                       const s_gpu_copy_rect *rects, uint32_t count)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "copy rectangles");
    s_image *source = image_of(source_handle), *destination = image_of(destination_handle);
    if (!cmd_enter(g) || source == 0 || destination == 0 || !ensure_storage(g, source) ||
        !ensure_storage(g, destination))
        return;
    mark_read(g, source);
    define_copy_target(g, destination, false);
    for (uint32_t i = 0; i < count; i++) {
        const s_gpu_copy_rect &r = rects[i];
        g_gl.glCopyImageSubData(source->name, source->target, 0, r.source_x, r.source_y, 0, destination->name,
                                destination->target, 0, r.destination_x, r.destination_y, 0, (GLsizei)r.width,
                                (GLsizei)r.height, 1);
    }
}

void op_cmd_set_viewport(s_gpu_backend *gpu, float x, float y, float width, float height, float min_depth,
                         float max_depth)
{
    s_gles *g = self_of(gpu);
    // D3D's top-left origin is GL's window origin here: the shaders flip y, so row 0 of every target is the top.
    // glViewport takes integer origins only; vulkan_device.cpp folds the fractional subpixel offset (x - floorf(x),
    // y - floorf(y), typically D3D9's +0.5 pixel_center_offset) into xe_system.ndc_offset so row/col 0 are never clipped.
    g->viewport[0] = floor_to_int(x);
    g->viewport[1] = floor_to_int(y);
    g->viewport[2] = round_to_int(width);
    g->viewport[3] = round_to_int(height);
    g->depth_range[0] = min_depth;
    g->depth_range[1] = max_depth;
}

void op_cmd_set_scissor(s_gpu_backend *gpu, int32_t x, int32_t y, uint32_t width, uint32_t height)
{
    s_gles *g = self_of(gpu);
    g->scissor[0] = x;
    g->scissor[1] = y;
    g->scissor[2] = (int32_t)width;
    g->scissor[3] = (int32_t)height;
}

void op_cmd_bind_pipeline(s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, const s_gpu_graphics_state *state)
{
    s_gles *g = self_of(gpu);
    const s_pipeline *p = (const s_pipeline *)pipeline;
    g->pipeline = p;
    if (p != 0 && p->bind_point == k_gpu_bind_graphics) {
        g->state = state != 0 ? *state : p->state;
        apply_overrides(p->overrides, g->state);
    }
}

void op_cmd_bind_group(s_gpu_backend *gpu, const s_gpu_pipeline *, uint32_t set, gpu_bind_group group,
                       uint32_t offset_count, const uint32_t *offsets)
{
    s_gles *g = self_of(gpu);
    if (set > 1)
        return;
    g->groups[set] = (s_group *)group;
    if (set == XE_SET_CONSTANTS) {
        g->dynamic_offset_count = offset_count < GPU_MAX_DYNAMIC_OFFSETS ? offset_count : GPU_MAX_DYNAMIC_OFFSETS;
        memcpy(g->dynamic_offsets, offsets, g->dynamic_offset_count * sizeof(uint32_t));
    }
}

void op_cmd_bind_group_pair(s_gpu_backend *gpu, const s_gpu_pipeline *pipeline, gpu_bind_group group0,
                            uint32_t offset_count0, const uint32_t *offsets0, gpu_bind_group group1)
{
    op_cmd_bind_group(gpu, pipeline, XE_SET_CONSTANTS, group0, offset_count0, offsets0);
    op_cmd_bind_group(gpu, pipeline, XE_SET_TEXTURES, group1, 0, 0);
}

void op_cmd_bind_vertex_buffer(s_gpu_backend *, uint32_t, const s_gpu_buffer *, uint32_t, uint32_t) {}

void op_cmd_bind_index_buffer(s_gpu_backend *gpu, const s_gpu_buffer *buffer, uint32_t offset, uint32_t index_type)
{
    s_gles *g = self_of(gpu);
    g->index_buffer = buffer_of(buffer);
    g->index_offset = offset;
    g->index_type = index_type == k_gpu_index_uint32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    g->index_size = index_type == k_gpu_index_uint32 ? 4u : 2u;
}

void op_cmd_xenos_bind_memory(s_gpu_backend *gpu, const s_gpu_pipeline *, s_gpu_buffer *const *streams,
                              s_gpu_buffer *const *exports)
{
    s_gles *g = self_of(gpu);
    for (uint32_t s = 0; s < GPU_XENOS_STREAM_VIEWS; s++)
        g->streams[s] = buffer_of(streams[s]);
    for (uint32_t e = 0; e < GPU_XENOS_EXPORT_VIEWS; e++)
        g->exports[e] = buffer_of(exports[e]);
}

// A constants bind group's uniform blocks at bindings `base` + b, with its dynamic offsets (the draw's group 0 at 0;
// a merged draw's albedo blocks: the captured draw's, at k_albedo_offset).
void bind_blocks(s_gles *g, const s_group *group, const uint32_t *offsets, uint32_t offset_count, uint32_t base,
                 uint32_t ubo_mask = ~0u)
{
    if (group == 0)
        return;
    uint32_t dynamic = 0;
    s_shadow &sh = g->shadow;
    const uint32_t limit = g->fast_binds && base == 0 ? 6u : k_group_buffers;
    const bool noncoherent = g->experiment == k_experiment_noncoherent;
    for (uint32_t b = 0; b < limit; b++) {
        const s_buffer_binding &binding = group->buffers[b];
        if (binding.buffer == 0)
            continue;
        const uint32_t offset = binding.offset + (dynamic < offset_count ? offsets[dynamic] : 0u);
        dynamic++;
        const uint32_t at = base + b;
        if (g->fast_binds && (ubo_mask & (1u << at)) == 0)
            continue;
        if (noncoherent && binding.buffer->flush_explicit) {
            // (the experiment: what the CPU wrote, made visible to this draw)
            g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, binding.buffer->name);
            g_gl.glFlushMappedBufferRange(GL_COPY_WRITE_BUFFER, offset, binding.range);
            g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        }
        if (sh.ubo[at] == binding.buffer->serial && sh.ubo_offset[at] == offset && sh.ubo_size[at] == binding.range)
            continue;
        g_gl.glBindBufferRange(GL_UNIFORM_BUFFER, at, binding.buffer->name, offset, binding.range);
        g->gl_binds |= 1u;
        if (at < 8u && g->profile.level == 4)
            g->profile.cpu.block_rebinds[at]++;
        sh.ubo[at] = binding.buffer->serial;
        sh.ubo_offset[at] = offset;
        sh.ubo_size[at] = binding.range;
    }
}

// A bind group's view at an image binding, or NULL.
const s_view *group_view(const s_group *group, uint32_t binding)
{
    return group != 0 && binding < k_group_images ? group->views[binding] : 0;
}

// The program's texture units from bind group 1 (a view of another kind than the unit's, or none: a zero texture);
// a merged program's albedo units from the captured albedo draw's group (HALO3_GLES_SINGLE_PASS).
void bind_units(s_gles *g, const s_program *program, const s_capture *merge = 0)
{
    const s_group *const draw_group = g->groups[XE_SET_TEXTURES];
    s_shadow &sh = g->shadow;
    if (sh.sampler_epoch != g->sampler_epoch) {
        sh.sampler_epoch = g->sampler_epoch;
        memset(sh.sampler, 0xff, sizeof(sh.sampler));
        sh.last_tex_group = 0;
    }
    if (g->fast_binds && merge == 0 && g->profile.level == 0 && draw_group != 0 &&
        draw_group == sh.last_tex_group && program == sh.last_tex_program && !g->measure_pass)
        return; // (bloom_measure_view decides per draw)
    static const GLenum k_swizzle[4] = { GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B,
                                         GL_TEXTURE_SWIZZLE_A };
    for (uint32_t i = 0; i < program->unit_count; i++) {
        const s_unit_binding &unit = program->units[i];
        const uint32_t u = unit.unit;
        const s_group *const group = unit.albedo ? (merge != 0 ? merge->textures : 0) : draw_group;
        const s_view *view = group_view(group, unit.image_binding);
        if (view != 0 && (view->target != unit.target || !ensure_storage(g, view->image)))
            view = 0;
        if (view != 0)
            mark_read(g, view->image);
        GLuint sampler = 0;
        if (group != 0 && unit.sampler_binding >= XE_BINDING_SAMPLER &&
            unit.sampler_binding < XE_BINDING_SAMPLER + k_group_samplers)
            sampler = sampler_name(g, group->samplers[unit.sampler_binding - XE_BINDING_SAMPLER],
                                   view != 0 ? view->image->level_offset : 0u);
        uint64_t serial = view != 0 ? view->image->serial : k_dummy_serial + unit.target;
        const GLuint name = view == 0         ? dummy_for(g, unit.target)
                            : g->measure_pass ? bloom_measure_view(g, u, view, &serial)
                                              : view->image->name;
        if (sh.texture[u] != serial || sh.texture_target[u] != unit.target) {
            set_unit(g, u);
            g_gl.glBindTexture(unit.target, name);
            g->gl_binds |= 2u;
            sh.texture[u] = serial;
            sh.texture_target[u] = unit.target;
        }
        if (view != 0 && memcmp(view->image->bound_swizzle, view->swizzle, sizeof(view->swizzle)) != 0) {
            set_unit(g, u);
            for (uint32_t c = 0; c < 4; c++)
                if (view->image->bound_swizzle[c] != view->swizzle[c])
                    g_gl.glTexParameteri(unit.target, k_swizzle[c], view->swizzle[c]);
            g->gl_binds |= 2u;
            memcpy(view->image->bound_swizzle, view->swizzle, sizeof(view->swizzle));
        }
        if (sh.sampler[u] != sampler) {
            g_gl.glBindSampler(u, sampler);
            g->gl_binds |= 2u;
            sh.sampler[u] = sampler;
        }
    }
    sh.last_tex_group = merge == 0 ? draw_group : 0;
    sh.last_tex_program = program;
}

// What the draw's constant block `binding` holds (the frontend's ring, mapped), or NULL.
const uint8_t *block_data(const s_gles *g, uint32_t binding)
{
    const s_group *group = g->groups[XE_SET_CONSTANTS];
    if (group == 0 || binding >= k_group_buffers)
        return 0;
    const s_buffer_binding &block = group->buffers[binding];
    if (block.buffer == 0 || block.buffer->mapped == 0)
        return 0;
    uint32_t dynamic = 0;
    for (uint32_t b = 0; b < binding; b++)
        dynamic += group->buffers[b].buffer != 0;
    return block.buffer->mapped + block.offset + (dynamic < g->dynamic_offset_count ? g->dynamic_offsets[dynamic] : 0u);
}

// The bytes to read of constant block `binding` at `ring` (block_data's): the frontend's CPU copy when it named that
// block (g_gles_block_ring: XeSystem and XeVertexFetch), else the ring itself.
const uint8_t *block_cpu(uint32_t binding, const uint8_t *ring)
{
    const uint32_t slot = binding == XE_BINDING_VERTEX_FETCH ? 1u : 0u;
    const bool named = binding == XE_BINDING_VERTEX_FETCH || binding == XE_BINDING_SYSTEM;
    if (named && g_gles_block_cpu[slot] != 0 &&
        ((ring != 0 && ring == g_gles_block_ring[slot]) || (slot == 1u && g_gles_block_ring[1] == 0)))
        return (const uint8_t *)g_gles_block_cpu[slot];
    return ring;
}

// What the draw's constant block `binding` holds, to read (block_data through block_cpu).
const uint8_t *block_bytes(const s_gles *g, uint32_t binding)
{
    return block_cpu(binding, block_data(g, binding));
}

xe_vertex_element fetch_element(const uint8_t *fetch, uint32_t k)
{
    xe_vertex_element element;
    memcpy(&element, fetch + offsetof(xe_vertex_fetch, element) + sizeof(xe_vertex_element) * k, sizeof(element));
    return element;
}

xe_vertex_stream fetch_stream(const uint8_t *fetch, uint32_t s)
{
    xe_vertex_stream stream;
    memcpy(&stream, fetch + offsetof(xe_vertex_fetch, stream) + sizeof(xe_vertex_stream) * s, sizeof(stream));
    return stream;
}

void bind_storage(s_gles *g, uint32_t binding, const s_buffer *buffer)
{
    uint64_t &bound = g->shadow.storage[binding & 15u];
    if (bound != buffer->serial) {
        g_gl.glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, buffer->name);
        bound = buffer->serial;
    }
}

// The program's vertex elements read through buffers (texture buffers in the vertex stages, storage buffers in compute:
// the whole stream, XeVertexFetch.stream[s].x the byte offset of vertex 0 in it) and its memexport buffers.
void bind_buffers(s_gles *g, const s_program *program)
{
    s_shadow &sh = g->shadow;
    const uint8_t *fetch = program->buffer_count != 0 ? block_bytes(g, XE_BINDING_VERTEX_FETCH) : 0;
    for (uint32_t i = 0; i < program->buffer_count && fetch != 0; i++) {
        const s_buffer_binding_element &b = program->buffers[i];
        const xe_vertex_element element = fetch_element(fetch, b.element);
        const s_buffer *buffer = element.stream < GPU_XENOS_STREAM_VIEWS ? g->streams[element.stream] : 0;
        if (buffer == 0)
            continue;
        if (b.storage) {
            bind_storage(g, b.unit, buffer);
            continue;
        }
        if (b.unit >= k_units)
            continue;
        GLuint &texture = g->buffer_textures[b.unit];
        if (texture == 0)
            g_gl.glGenTextures(1, &texture);
        uint32_t size = buffer->size & ~3u;
        if (size > g->max_texture_buffer_bytes) {
            LOG_ONCE("a vertex stream of %u bytes is read through a texture buffer of %u bytes at most: its end is not "
                     "seen\n", size, g->max_texture_buffer_bytes);
            size = g->max_texture_buffer_bytes;
        }
        if (sh.texture[b.unit] != k_buffer_texture_serial || sh.texture_target[b.unit] != GL_TEXTURE_BUFFER) {
            set_unit(g, b.unit);
            g_gl.glBindTexture(GL_TEXTURE_BUFFER, texture);
            sh.texture[b.unit] = k_buffer_texture_serial;
            sh.texture_target[b.unit] = GL_TEXTURE_BUFFER;
            sh.last_tex_group = 0;
        }
        if (g->buffer_texture_serial[b.unit] != buffer->serial || g->buffer_texture_size[b.unit] != size) {
            set_unit(g, b.unit);
            g_gl.glTexBufferRange(GL_TEXTURE_BUFFER, GL_R32UI, buffer->name, 0, size);
            g->buffer_texture_serial[b.unit] = buffer->serial;
            g->buffer_texture_size[b.unit] = size;
        }
    }
    if (program->memexport)
        for (uint32_t e = 0; e < GPU_XENOS_EXPORT_VIEWS; e++)
            if (g->exports[e] != 0)
                bind_storage(g, e, g->exports[e]);
}

// The program's vertex attributes: element k's raw words from its stream (xe_vertex_fetch in the draw's block 5), at
// the vertex index the shaders use: gl_VertexID (with the base vertex) + XeSystem.vertex.x.
void bind_attributes(s_gles *g, const s_program *program)
{
    s_shadow &sh = g->shadow;
    const uint8_t *system = program->attribute_count != 0 ? block_bytes(g, XE_BINDING_SYSTEM) : 0;
    int32_t vertex_offset = 0;
    if (system != 0)
        memcpy(&vertex_offset, system + offsetof(xe_system, vertex), sizeof(vertex_offset));
    const bool direct_vf = g->fast_binds && g_gles_vf_gen != 0 && g_gles_block_ring[1] == 0;
    if (direct_vf && program == sh.last_attr_program && g_gles_vf_gen == sh.last_attr_vf_gen &&
        vertex_offset == sh.last_attr_voff) {
        bool same_streams = true;
        for (uint32_t sm = sh.last_attr_stream_mask; sm != 0; sm &= sm - 1u) {
            const uint32_t s = (uint32_t)__builtin_ctz(sm);
            const uint64_t ser = g->streams[s] != 0 ? g->streams[s]->serial : 0ull;
            if (ser != sh.last_attr_streams[s]) {
                same_streams = false;
                break;
            }
        }
        if (same_streams)
            return;
    }
    const uint8_t *fetch = program->attribute_count != 0 ? block_bytes(g, XE_BINDING_VERTEX_FETCH) : 0;
    uint32_t wanted = 0, used_streams = 0;
    for (uint32_t a = 0; a < program->attribute_count && fetch != 0; a++) {
        const s_attribute_binding &attribute = program->attributes[a];
        const xe_vertex_element element = fetch_element(fetch, attribute.element);
        if (element.stream >= GPU_XENOS_STREAM_VIEWS || g->streams[element.stream] == 0)
            continue;
        if (element.stream < k_attributes)
            used_streams |= 1u << element.stream;
        const xe_vertex_stream stream = fetch_stream(fetch, element.stream);
        uint32_t words;
        switch (element.format) {
        case 25: case 31: case 33: case 36: words = 1; break; // 16_16 and 32 formats: one word (16_16: two halves)
        case 26: case 32: case 34: case 37: words = 2; break;
        case 57: words = 3; break;
        case 35: case 38: words = 4; break;
        default: words = 1; break;
        }
        // one vertex buffer binding per attribute (binding = location): vertex array state, which clears and copies
        // leave alone
        const GLuint location = attribute.location;
        if (location >= k_attributes)
            continue;
        wanted |= 1u << location;
        if (!(sh.attributes_enabled & (1u << location))) {
            g_gl.glEnableVertexAttribArray(location);
            sh.attributes_enabled |= 1u << location;
        }
        const s_buffer *buffer = g->streams[element.stream];
        const uint32_t stride = stream.stride_endian & 0xffffu;
        const bool shared_stream = g->fast_binds && element.offset_bytes <= 2047u && element.stream < k_attributes;
        const uint32_t rel = shared_stream ? element.offset_bytes : 0u;
        const GLuint slot = shared_stream ? element.stream : location;
        const bool native = (program->options.native_attrs & (1u << attribute.element)) != 0;
        GLenum type = GL_UNSIGNED_INT;
        if (native) {
            const bool sign = (program->spec->words[attribute.element][6] & 1u) != 0;
            type = element.format == 6 ? (sign ? GL_BYTE : GL_UNSIGNED_BYTE) : (sign ? GL_SHORT : GL_UNSIGNED_SHORT);
            words = element.format == 25 ? 2u : 4u;
        }
        const uint32_t format = native ? (uint32_t(type) << 8) | words : words;
        if (sh.attribute_format[location] != format || sh.attribute_rel_offset[location] != rel) {
            if (native)
                g_gl.glVertexAttribFormat(location, (GLint)words, type, GL_FALSE, rel);
            else
                g_gl.glVertexAttribIFormat(location, (GLint)words, type, rel);
            sh.attribute_format[location] = format;
            sh.attribute_rel_offset[location] = rel;
        }
        if (sh.attribute_binding[location] != (uint8_t)(slot + 1u)) {
            g_gl.glVertexAttribBinding(location, slot);
            sh.attribute_binding[location] = (uint8_t)(slot + 1u);
        }
        const int64_t start = (int64_t)stream.address_lo + (shared_stream ? 0 : (int64_t)element.offset_bytes) +
                              (int64_t)vertex_offset * stride;
        if (start < 0)
            continue;
        const uint32_t offset = (uint32_t)start;
        if (sh.binding_buffer[slot] != buffer->serial || sh.binding_offset[slot] != offset ||
            sh.binding_stride[slot] != stride) {
            g_gl.glBindVertexBuffer(slot, buffer->name, offset, (GLsizei)stride);
            sh.binding_buffer[slot] = buffer->serial;
            sh.binding_offset[slot] = offset;
            sh.binding_stride[slot] = stride;
        }
    }
    uint32_t stale = sh.attributes_enabled & ~wanted;
    while (stale != 0) {
        const uint32_t location = (uint32_t)__builtin_ctz(stale);
        stale &= stale - 1u;
        g_gl.glDisableVertexAttribArray(location);
        if (!g->fast_binds)
            g_gl.glVertexAttribI4ui(location, 0, 0, 0, 0);
    }
    sh.attributes_enabled &= wanted;
    if (direct_vf && fetch != 0) {
        sh.last_attr_program = program;
        sh.last_attr_vf_gen = g_gles_vf_gen;
        sh.last_attr_voff = vertex_offset;
        sh.last_attr_stream_mask = used_streams;
        for (uint32_t sm = used_streams; sm != 0; sm &= sm - 1u) {
            const uint32_t s = (uint32_t)__builtin_ctz(sm);
            sh.last_attr_streams[s] = g->streams[s] != 0 ? g->streams[s]->serial : 0ull;
        }
    } else {
        sh.last_attr_program = 0;
    }
}

// HALO3_GLES_TRACE: one draw of the traced frame (after its binds).
void trace_draw(s_gles *g, const char *kind, uint32_t count, int32_t base)
{
    const s_pipeline *p = g->pipeline;
    const s_program *program = p != 0 ? p->program : 0;
    const s_gpu_graphics_state &s = g->state;
    char units[512];
    int n = 0;
    units[0] = '\0';
    const s_group *group = g->groups[XE_SET_TEXTURES];
    for (uint32_t i = 0; program != 0 && i < program->unit_count && n < (int)sizeof(units) - 64; i++) {
        const s_unit_binding &u = program->units[i];
        const s_view *view = group_view(group, u.image_binding);
        bool attached = view != 0 && view->image == g->rendering_depth;
        for (uint32_t a = 0; view != 0 && a < g->attachment_count; a++)
            attached = attached || view->image == g->attachments[a];
        n += snprintf(units + n, sizeof(units) - (size_t)n, " u%u:%s%s", u.unit,
                      view == 0 ? "none" : view->target != u.target ? "kind!" : gpu_format_name(view->image->desc.format),
                      attached ? "(ATTACHED)" : "");
        if (view != 0 && view->target == u.target)
            n += snprintf(units + n, sizeof(units) - (size_t)n, "/%ux%u#%llu", view->image->desc.width,
                          view->image->desc.height, (unsigned long long)view->image->serial);
    }
    // (a program not linked yet has no units: the draw's bind group 1 images instead, by binding)
    for (uint32_t b = 0; (program == 0 || program->unit_count == 0) && group != 0 && b < k_group_images &&
                         n < (int)sizeof(units) - 64; b++)
        if (const s_view *view = group->views[b])
            n += snprintf(units + n, sizeof(units) - (size_t)n, " b%u:%s/%ux%u#%llu", b,
                          gpu_format_name(view->image->desc.format), view->image->desc.width,
                          view->image->desc.height, (unsigned long long)view->image->serial);
    log_text("trace %s %u base %d: vs %d gs %d fs %d prog %u, mode 0x%x, vp %d,%d %dx%d z %.2f-%.2f, sc %d,%d %dx%d, "
             "depth t%u w%u c%u, stencil %u, cull %u front %u, blend0 %u mask0 %x, blend1 %u mask1 %x, attr %u buf %u%s\n",
             kind, count, base,
             program && program->vertex ? (int)program->vertex->module_index : -1,
             program && program->geometry ? (int)program->geometry->module_index : -1,
             program && program->fragment ? (int)program->fragment->module_index : -1, program ? program->name : 0u,
             gl_topology(s.topology), g->viewport[0], g->viewport[1], g->viewport[2], g->viewport[3], g->depth_range[0],
             g->depth_range[1], g->scissor[0], g->scissor[1], g->scissor[2], g->scissor[3], s.depth_test, s.depth_write,
             s.depth_compare, s.stencil_test, s.cull_mode, s.front_face, s.blend[0].enable, s.blend[0].write_mask,
             s.blend[1].enable, s.blend[1].write_mask, program ? program->attribute_count : 0u, program ? program->buffer_count : 0u, units);
    if (s.stencil_test)
        log_text("trace   stencil front: compare %u ref %u mask %x write %x ops fail %u pass %u depth-fail %u\n",
                 s.stencil_front.compare_op, s.stencil_front.reference, s.stencil_front.compare_mask,
                 s.stencil_front.write_mask, s.stencil_front.fail_op, s.stencil_front.pass_op,
                 s.stencil_front.depth_fail_op);
    // the alpha test and exponent bias the fragment shader reads, and the fetch constants of the textures it samples
    // with their derived words (the degamma mask, the scale)
    if (const uint8_t *sys = block_bytes(g, XE_BINDING_SYSTEM)) {
        uint32_t at[4];
        float bias[4], ref;
        memcpy(at, sys + offsetof(xe_system, alpha_test), sizeof(at));
        memcpy(bias, sys + offsetof(xe_system, color_exp_bias), sizeof(bias));
        memcpy(&ref, &at[1], 4);
        char fetches[640] = "";
        int k = 0;
        const s_shader *fs = program != 0 ? program->fragment : 0;
        const uint8_t *fb = block_bytes(g, XE_BINDING_FETCH);
        for (uint32_t i = 0; fb != 0 && fs != 0 && fs->units != 0 && i < fs->record.unit_count &&
                             k < (int)sizeof(fetches) - 112; i++) {
            const uint32_t f = fs->units[i].fetch;
            if (f >= 32)
                continue;
            uint32_t c[6], d[4];
            float scale;
            memcpy(c, fb + offsetof(xe_fetch, constants) + f * sizeof(c), sizeof(c));
            memcpy(d, fb + offsetof(xe_fetch, derived) + f * sizeof(d), sizeof(d));
            memcpy(&scale, &d[1], 4);
            k += snprintf(fetches + k, sizeof(fetches) - (size_t)k,
                          ", fetch %u: %08x %08x %08x %08x %08x %08x derived %x %g", f, c[0], c[1], c[2], c[3], c[4],
                          c[5], d[0], scale);
        }
        log_text("trace   alpha test op %u ref %g flags %u, exp bias %g %g%s\n", at[0], ref, at[2], bias[0], bias[1],
                 fetches);
    }
    // the attributes' streams and the first vertex's words as stored (big-endian guest data before the shader's swap)
    const uint8_t *fetch = block_data(g, XE_BINDING_VERTEX_FETCH), *system = block_data(g, XE_BINDING_SYSTEM);
    int32_t vertex_x = 0;
    if (system != 0)
        memcpy(&vertex_x, system + offsetof(xe_system, vertex), 4);
    for (uint32_t a = 0; program != 0 && fetch != 0 && a < program->attribute_count; a++) {
        const xe_vertex_element e = fetch_element(fetch, program->attributes[a].element);
        const xe_vertex_stream st = fetch_stream(fetch, e.stream < 16 ? e.stream : 0);
        const s_buffer *b = e.stream < GPU_XENOS_STREAM_VIEWS ? g->streams[e.stream] : 0;
        uint32_t words[4] = {};
        const uint64_t at = (uint64_t)st.address_lo + e.offset_bytes + (int64_t)vertex_x * (st.stride_endian & 0xffffu);
        if (b != 0 && b->mapped != 0 && at + 16 <= b->size)
            memcpy(words, b->mapped + at, 16);
        log_text("trace   attr loc %u element %u: stream %u (%s, %u bytes%s) at %u size %u stride %u endian %u, offset %u "
                 "format %u, vertex.x %d, first %08x %08x %08x %08x\n", program->attributes[a].location,
                 program->attributes[a].element, e.stream, b != 0 ? "bound" : "unbound", b != 0 ? b->size : 0u,
                 b != 0 && b->mapped ? ", mapped" : "", st.address_lo, st.size_bytes, st.stride_endian & 0xffffu,
                 st.stride_endian >> 16, e.offset_bytes, e.format, vertex_x, words[0], words[1], words[2], words[3]);
    }
}

// The draw's vertex declaration as constants for `base` (s_vspec), from its XeVertexFetch block.
void make_vspec(const uint8_t *fetch, uint32_t mask, s_vspec *out)
{
    memset(out, 0, sizeof(*out));
    out->mask = mask;
    for (uint32_t k = 0; k < 32; k++)
        if (mask & (1u << k)) {
            const xe_vertex_element element = fetch_element(fetch, k);
            memcpy(out->words[k], &element, 16);
            memcpy(out->words[k] + 4, fetch + offsetof(xe_vertex_fetch, unpack) + 16u * k, 16);
            memcpy(out->words[k] + 8, fetch + offsetof(xe_vertex_fetch, denominator) + 16u * k, 16);
            out->words[k][12] = fetch_stream(fetch, element.stream & 15u).stride_endian;
        }
    out->hash = spec_hash(*out);
}

// Whether `spec` is the declaration `fetch` holds for `mask` (make_vspec's words, compared in place: most draws keep
// their program's last declaration, and building and hashing an s_vspec costs about a microsecond).
bool spec_matches(const uint8_t *fetch, uint32_t mask, const s_vspec &spec)
{
    if (spec.mask != mask)
        return false;
    for (uint32_t m = mask; m != 0; m &= m - 1u) {
        const uint32_t k = (uint32_t)__builtin_ctz(m);
        const xe_vertex_element element = fetch_element(fetch, k);
        if (memcmp(spec.words[k], &element, 16) != 0 ||
            memcmp(spec.words[k] + 4, fetch + offsetof(xe_vertex_fetch, unpack) + 16u * k, 16) != 0 ||
            memcmp(spec.words[k] + 8, fetch + offsetof(xe_vertex_fetch, denominator) + 16u * k, 16) != 0 ||
            spec.words[k][12] != fetch_stream(fetch, element.stream & 15u).stride_endian)
            return false;
    }
    return true;
}

// The program to draw with: `base` specialized to the draw's vertex declaration when that is on and links, else
// `base` itself (linked now if it was deferred). The recording thread's only. Within a frame the frontend's ring only
// grows, so the same XeVertexFetch block address there is the same declaration: the last one's program, unread.
const s_program *specialized(s_gles *g, s_program *base)
{
    const uint32_t mask = base->spec == 0 ? vertex_spec_mask(g, base->vertex) : 0u;
    const bool direct_cpu = mask != 0 && g_gles_block_ring[1] == 0 && g_gles_block_cpu[1] != 0;
    const uint8_t *fetch = mask != 0 ? (direct_cpu ? (const uint8_t *)g_gles_block_cpu[1] : block_data(g, XE_BINDING_VERTEX_FETCH)) : 0;
    if (fetch != 0) {
        s_program *special = base->spec_program;
        const bool fast_hit = special != 0 && g->frame_serial == base->spec_frame &&
                              (direct_cpu ? (g_gles_vf_gen != 0 && g_gles_vf_gen == base->spec_vf_gen)
                                          : (fetch == base->spec_fetch));
        if (!fast_hit) {
            const uint8_t *bytes = direct_cpu ? fetch : block_cpu(XE_BINDING_VERTEX_FETCH, fetch);
            if (special == 0 || special->spec == 0 || !spec_matches(bytes, mask, *special->spec)) {
                static s_vspec spec;
                make_vspec(bytes, mask, &spec);
                special = base->spec_program = program_for(g, base->vertex, base->geometry, base->fragment, 0,
                                                           base->variant, &spec, base->albedo);
            }
            base->spec_fetch = direct_cpu ? 0 : fetch;
            base->spec_vf_gen = direct_cpu ? g_gles_vf_gen : 0u;
            base->spec_frame = g->frame_serial;
        }
        if (special != 0 && linked_name(special) != 0)
            return special;
        // still compiling in the background: the base stands in only if it is linked already (linking it now would
        // queue it behind the specialization, and the base's draws would wait for it: prepare_draw)
        if (special != 0 && __atomic_load_n(&special->compiling, __ATOMIC_ACQUIRE))
            return base;
    }
    ensure_linked(g, base);
    return base;
}

// ---- HALO3_GLES_SINGLE_PASS (s_single_pass) ----

// A fragment shader's texture units: one past the highest (a merged program's albedo units start at k_albedo_offset).
uint32_t units_end(const s_shader *fragment)
{
    uint32_t end = 0;
    for (uint32_t i = 0; fragment != 0 && fragment->units != 0 && i < fragment->record.unit_count; i++)
        if (fragment->units[i].unit + 1u > end)
            end = fragment->units[i].unit + 1u;
    return end;
}

// The mesh a draw draws: its index range (the albedo and lighting draws of a mesh share it). Never 0. (A word-wise
// mix: the key never leaves the process.)
uint64_t draw_key(const s_gles *g, uint32_t index_count, uint32_t first_index, int32_t vertex_offset,
                  uint32_t instance_count)
{
    const uint64_t words[5] = { g->index_buffer->serial, g->index_offset + (uint64_t)first_index * g->index_size,
                                index_count, (uint64_t)(int64_t)vertex_offset, instance_count };
    uint64_t hash = k_fnv_basis;
    for (uint64_t word : words) {
        hash = (hash ^ word) * 0x9e3779b97f4a7c15ull;
        hash ^= hash >> 31;
    }
    return hash | 1u;
}

// Whether the draw's program samples a copy of the albedo pass's colour 0 (the G-buffer's albedo).
bool samples_albedo(const s_gles *g, const s_program *program)
{
    const s_single_pass &sp = *g->single_pass;
    const s_group *group = g->groups[XE_SET_TEXTURES];
    for (uint32_t i = 0; program != 0 && sp.albedo_image_count != 0 && i < program->unit_count; i++) {
        const s_view *view = group_view(group, program->units[i].image_binding);
        for (uint32_t a = 0; view != 0 && a < sp.albedo_image_count; a++)
            if (view->image->serial == sp.albedo_images[a])
                return true;
    }
    return false;
}

// A lighting-side draw that reads the G-buffer's albedo but is no mesh's own handheld lighting (another lighting
// layer, a light volume, a transparent, a non-indexed draw): a merged mesh's albedo is not there, so the next frame
// merges nothing.
void single_pass_veto(s_gles *g, const s_program *program, const char *what)
{
    LOG_LIMIT(12u, "single pass: G-buffer reader vs %u fs %u (%s, pass %u): no merges next frame\n",
              program->vertex != 0 ? program->vertex->module_index : 0u,
              program->fragment != 0 ? program->fragment->module_index : 0u, what, g->frame_passes);
    g->single_pass->foreign_reader = true;
    g->single_pass->lit = true; // (a lighting pass ran: the tables turn over at the next albedo pass)
}

// The merged program of a handheld program `base` and an albedo draw's program (cached on base), or NULL when the
// albedo shader reads interpolants the lighting vertex shader lacks (the fallback 0: a normalize(0) NaN, black after
// the NaN guard - the Covenant's tree bark).
s_program *merged_program(s_gles *g, s_program *base, const s_program *albedo_program)
{
    s_shader *albedo = albedo_program->fragment;
    const uint32_t missing = base->vertex != 0 ? albedo->record.inputs & ~base->vertex->record.outputs : 0u;
    if (missing != 0) {
        LOG_LIMIT(8u, "single pass: albedo fs %u reads interpolants 0x%x the lighting vs %u lacks: not merged\n",
                  albedo->module_index, missing, base->vertex->module_index);
        return 0;
    }
    const uint32_t variant = merged_variant(albedo->module_index, (albedo_program->variant & k_variant_opaque) != 0);
    const uint32_t ways = sizeof(base->merged) / sizeof(base->merged[0]);
    uint32_t way = 0;
    for (; way < ways && base->merged[way] != 0; way++)
        if (base->merged[way]->variant == variant)
            return base->merged[way];
    s_program *merged = program_for(g, base->vertex, base->geometry, base->fragment, 0, variant, 0, albedo);
    if (merged == 0)
        return 0;
    log_text("single pass: merged program: albedo fs %u + lighting fs %u, vs %u%s\n", albedo->module_index,
             base->fragment->module_index, base->vertex != 0 ? base->vertex->module_index : 0u,
             (variant & k_variant_opaque) != 0 ? " (opaque)" : "");
    if (way == ways) { // (full: the oldest goes)
        memmove(base->merged, base->merged + 1, sizeof(base->merged) - sizeof(base->merged[0]));
        way = ways - 1;
    }
    return base->merged[way] = merged;
}

// An albedo-pass draw of `mesh` (its this-frame entry; NULL: the table is full): true when it is captured (not
// drawn). Material shaders that write the albedo only; captured when the last frame paired the mesh with this program
// (single_pass_match: its merged program linked).
bool single_pass_capture(s_gles *g, s_key_slot *mesh)
{
    s_single_pass &sp = *g->single_pass;
    const s_program *program = g->pipeline->program;
    const s_shader *fragment = program->fragment;
    if (mesh == 0 || fragment == 0 || g->state.blend[0].enable || handheld_variant(program->variant) ||
        !module_bit(g->zero_off_modules, fragment) || reads_gbuffer(fragment) || units_end(fragment) > k_albedo_offset)
        return false;
    const bool discards = has_alpha_test(fragment) && (program->variant & k_variant_opaque) == 0;
    if (discards && !sp.discarding)
        return false;
    mesh->mixed = mesh->mixed || (mesh->program != 0 && mesh->program != program);
    mesh->program = program;
    mesh->albedo_draws++;
    if (key_program(sp.pairable, mesh->key) != program || sp.capture_count == k_captures ||
        (sp.only != 0 && fragment->module_index != sp.only)) // (diagnostics: the pairing as without it)
        return false;
    const uint16_t index = (uint16_t)sp.capture_count++;
    s_capture &capture = sp.captures[index];
    capture.key = mesh->key;
    capture.program = program;
    capture.constants = g->groups[XE_SET_CONSTANTS];
    capture.textures = g->groups[XE_SET_TEXTURES];
    capture.offset_count = g->dynamic_offset_count;
    capture.depth_compare = g->state.depth_compare;
    memcpy(capture.offsets, g->dynamic_offsets, sizeof(capture.offsets));
    capture.next = 0;
    capture.used = false;
    if (mesh->last_capture != 0) // (the key's captures in order: the lighting draws take them so)
        sp.captures[mesh->last_capture - 1].next = (uint16_t)(index + 1);
    else
        mesh->first_capture = (uint16_t)(index + 1);
    mesh->last_capture = (uint16_t)(index + 1);
    sp.captured_draws++;
    return true;
}

// A handheld lighting draw of `mesh` (its this-frame entry): its next capture (instances of a mesh draw in the same
// order in both passes), or NULL. Counts the draw `linked` when this frame's albedo pass drew the mesh and their merged
// program is linked (made here the first time: compiled now, or listed for the next start).
const s_capture *single_pass_match(s_gles *g, s_key_slot *mesh)
{
    s_single_pass &sp = *g->single_pass;
    sp.lit = true;
    s_program *const base = g->pipeline->program;
    const s_shader *fragment = base->fragment;
    if (fragment == 0 || !fragment->handheld_inputs_known || !fragment->handheld_ok ||
        units_end(fragment) > k_albedo_offset)
        return 0;
    if (mesh->program != 0) {
        s_program *merged = merged_program(g, base, mesh->program);
        const s_program *linked = merged != 0 ? specialized(g, merged) : 0;
        if (linked != 0 && linked_name(linked) != 0)
            mesh->linked++;
    }
    if (mesh->first_capture == 0)
        return 0;
    s_capture &capture = sp.captures[mesh->first_capture - 1];
    mesh->first_capture = capture.next;
    capture.used = true;
    return &capture;
}

// XE_SCENE_UV: where the scene is in each texture the full-screen program reads
void set_scene_uniforms(s_gles *g, const s_program *program)
{
    for (uint32_t i = 0; i < k_scene_uniforms; i++) {
        if (program->scene_at[i] < 0)
            continue;
        float v[4] = { 1.0f, 1.0f, 65536.0f, 65536.0f };
        const s_view *const view = i < k_scene_fetches ? group_view(g->groups[XE_SET_TEXTURES], XE_BINDING_TEX_2D + i) : 0;
        if (i == k_scene_fetches && g->pass_region[0] != 0 && g->rendering_width != 0 && g->rendering_height != 0)
            for (uint32_t a = 0; a < 2; a++) {
                const float size = (float)(a == 0 ? g->rendering_width : g->rendering_height);
                v[a] = (float)g->pass_region[a] / size;
                v[a + 2] = ((float)g->pass_region[a] - 0.5f) / size;
            }
        if (view != 0 && view->image->region[0] != 0 && g->pass_region[0] == 0)
            for (uint32_t a = 0; a < 2; a++) {
                const float size = (float)(a == 0 ? view->image->desc.width : view->image->desc.height);
                v[a] = (float)view->image->region[a] / size;
                v[a + 2] = ((float)view->image->region[a] - 0.5f) / size;
            }
        for (uint32_t u = 0; view != 0 && v[0] < 1.0f && u < program->unit_count; u++) { // (stretched: never by nearest texels)
            const uint32_t unit = program->units[u].unit;
            if (program->units[u].image_binding != XE_BINDING_TEX_2D + i || g->shadow.sampler[unit] == g->present_sampler)
                continue;
            g_gl.glBindSampler(unit, g->present_sampler);
            g->shadow.sampler[unit] = g->present_sampler;
            g->shadow.last_tex_group = 0;
        }
        if (memcmp(v, program->scene_set[i], sizeof(v)) != 0) {
            g_gl.glUniform4fv(program->scene_at[i], 1, v);
            memcpy(program->scene_set[i], v, sizeof(v));
        }
    }
}

// Everything a draw needs bound; false: the draw is skipped (no program).
bool prepare_draw(s_gles *g, const s_capture *merge = 0)
{
    const s_pipeline *p = g->pipeline;
    // (a deferred program links at its first draw: specialized)
    const bool no_program = p == 0 || p->program == 0 || (linked_name(p->program) == 0 && !p->program->deferred);
    if (no_program || !g->rendering) {
        if (tracing(g))
            log_text("trace draw skipped: %s\n", p == 0 ? "no pipeline" : no_program ? "no program" : "not rendering");
        g->draws_skipped++;
        return false;
    }
    // EXPERIMENT=skipdraws: no draw reaches GL (the game, the front end and the passes still run): the CPU floor.
    // pass_skipped (op_cmd_begin_rendering): HALO3_GLES_SKIP_PASSES, and HALO3_GLES_NOALBEDO, the albedo pass's draws
    // skipped: what a single geometry pass could save at most (the lighting pass reads stale buffers; with the handheld
    // lighting its draws test and write depth themselves, k_override_depth_write)
    if (g->experiment == k_experiment_skipdraws || g->pass_skipped) {
        g->draws_skipped++;
        return false;
    }
    bind_pass_framebuffer(g);
    s_skip_cycle &skip = g->profile.skip;
    if (skip.set_count != 0) {
        const uint32_t vertex = module_of(p->program->vertex), fragment = module_of(p->program->fragment);
        for (uint32_t i = 0; i < skip.counts[skip.current]; i++)
            if (skip.modules[skip.current][i] == vertex || skip.modules[skip.current][i] == fragment) {
                skip.skipped++;
                return false;
            }
    }
    g->draws++;
    const double binds = g->profile.level == 4 ? now_ms() : 0.0;
    double bind_mark = binds;
    const auto bind_phase = [&](int i) {
        if (g->profile.level == 4) {
            const double t = now_ms();
            g->profile.cpu.bind_phase_ms[i] += t - bind_mark;
            bind_mark = t;
        }
    };
    // HALO3_GLES_SINGLE_PASS: a lighting draw with its mesh's captured albedo draw: the merged program, writing depth
    s_program *const base = merge != 0 ? merged_program(g, p->program, merge->program) : p->program;
    const s_program *program = base != 0 ? specialized(g, base) : 0;
    if (program == 0 || linked_name(program) == 0) {
        g->draws_skipped++;
        return false;
    }
    s_shadow &sh = g->shadow;
    const bool valid = sh.valid;
    if (!valid || sh.program != program->name) {
        g_gl.glUseProgram(program->name);
        g->gl_binds |= 4u;
        sh.program = program->name;
    }
    bind_phase(0);
    if (merge != 0) {
        // A merged mesh's albedo is not in the G-buffer: its depth goes a hair nearer, so that another mesh's lighting
        // draw coplanar with it (depth equal) cannot light its pixels from that G-buffer (the Covenant's trunk overlay
        // fs 1558 painted a merged trunk black)
        s_gpu_graphics_state state = g->state;
        state.depth_test = 1;
        state.depth_write = 1;
        state.depth_compare = merge->depth_compare;
        const bool reversed = state.depth_compare == k_gpu_compare_greater ||
                              state.depth_compare == k_gpu_compare_greater_equal; // (Halo 3's: nearer is larger)
        state.depth_bias_enable = 1;
        state.depth_bias_constant = reversed ? 2.0f : -2.0f;
        state.depth_bias_slope = 0.0f;
        apply_state(g, state);
        g->single_pass->merged_draws++;
    } else {
        apply_state(g, g->state);
    }
    apply_viewport_scissor(g);
    bind_phase(1);
    bind_blocks(g, g->groups[XE_SET_CONSTANTS], g->dynamic_offsets, g->dynamic_offset_count, 0, program->ubo_mask);
    if (merge != 0)
        bind_blocks(g, merge->constants, merge->offsets, merge->offset_count, k_albedo_offset, program->ubo_mask);
    bind_phase(2);
    bind_buffers(g, program);
    bind_phase(3);
    bind_units(g, program, merge);
    if (program->options.scene_uv || program->options.scene_edge)
        set_scene_uniforms(g, program);
    bind_phase(4);
    bind_attributes(g, program);
    bind_phase(5);
    sh.valid = true;
    if (g->profile.level == 4)
        g->profile.cpu.binds += now_ms() - binds;
    return true;
}

// HALO3_GLES_PROFILE=2: a draw's time, by its program and pass size (its pass gets it at level 1)
void profile_draw(s_gles *g, uint32_t vertices)
{
    if (g->profile.level < 2)
        return;
    const s_program *p = g->pipeline->program;
    profile_begin(g, 2, "draw %ux%u modules %u%s / %u", g->rendering_width, g->rendering_height,
                  p->vertex->module_index, p->geometry != 0 ? " (rectangles)" : "",
                  p->fragment != 0 ? p->fragment->module_index : 0u);
    if (g->profile.current >= 0)
        g->profile.entries[g->profile.current].vertices += vertices;
}

void profile_draw_call(s_gles *g, double start)
{
    if (g->profile.level == 4) {
        const double ms = now_ms() - start;
        g->profile.cpu.draws += ms;
        g->profile.cpu.draw_count++;
        if (ms > k_slow_call_ms)
            report_slow_call(g, "draw call", ms);
    } else if (g->profile.level >= 2 && g->profile.current >= 0) {
        g->profile.entries[g->profile.current].cpu_ms += now_ms() - start;
    }
}

// The vertices an indexed draw makes the GPU shade: its indices' range (the restart index aside), read back.
void profile_index_range(s_gles *g, uintptr_t offset, uint32_t count)
{
    if (g->profile.current < 0 || count == 0)
        return;
    const uint32_t bytes = count * g->index_size;
    const void *data = g_gl.glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)offset, bytes, GL_MAP_READ_BIT);
    if (data == 0)
        return;
    uint32_t low = 0xffffffffu, high = 0;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t index = g->index_size == 2 ? ((const uint16_t *)data)[i] : ((const uint32_t *)data)[i];
        if (index == (g->index_size == 2 ? 0xffffu : 0xffffffffu))
            continue;
        low = index < low ? index : low;
        high = index > high ? index : high;
    }
    g_gl.glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
    if (high >= low)
        g->profile.entries[g->profile.current].range += high - low + 1u;
}

template <class To, class From> void copy_binds(To &to, const From &from)
{
    memcpy(to.viewport, from.viewport, sizeof(to.viewport));
    memcpy(to.depth_range, from.depth_range, sizeof(to.depth_range));
    memcpy(to.scissor, from.scissor, sizeof(to.scissor));
    to.pipeline = from.pipeline;
    to.state = from.state;
    memcpy(to.groups, from.groups, sizeof(to.groups));
    to.dynamic_offset_count = from.dynamic_offset_count;
    memcpy(to.dynamic_offsets, from.dynamic_offsets, from.dynamic_offset_count * sizeof(uint32_t));
    memcpy(to.streams, from.streams, sizeof(to.streams));
    memcpy(to.exports, from.exports, sizeof(to.exports));
    to.index_buffer = from.index_buffer;
    to.index_offset = from.index_offset;
    to.index_type = from.index_type;
    to.index_size = from.index_size;
}

void save_binds(const s_gles *g, s_draw_binds &b)
{
    copy_binds(b, *g);
    memcpy(b.block_ring, g_gles_block_ring, sizeof(b.block_ring));
    memcpy(b.block_cpu, g_gles_block_cpu, sizeof(b.block_cpu));
    b.vf_gen = g_gles_vf_gen;
}

void load_binds(s_gles *g, const s_draw_binds &b)
{
    copy_binds(*g, b);
    memcpy(g_gles_block_ring, b.block_ring, sizeof(b.block_ring));
    memcpy(g_gles_block_cpu, b.block_cpu, sizeof(b.block_cpu));
    g_gles_vf_gen = b.vf_gen;
}

// A stencil face whose writes are the nearest surface's, as the depth's are: a fixed value, only where both tests pass
bool stencil_orderless(const s_gpu_stencil_face &f)
{
    return f.write_mask == 0 ||
           (f.depth_fail_op == k_gpu_stencil_keep &&
            (f.fail_op == k_gpu_stencil_keep || f.compare_op == k_gpu_compare_always) &&
            (f.pass_op == k_gpu_stencil_keep || f.pass_op == k_gpu_stencil_replace || f.pass_op == k_gpu_stencil_zero));
}

uint32_t stencil_reads(const s_gpu_stencil_face &f)
{
    return f.compare_op == k_gpu_compare_always || f.compare_op == k_gpu_compare_never ? 0u : f.compare_mask;
}

// A program's place among the held draws' (program_count: none yet)
uint32_t held_rank(const s_held_draws &h, const s_program *program)
{
    uint32_t rank = 0;
    while (rank < h.program_count && h.programs[rank] != program)
        rank++;
    return rank;
}

// HALO3_GLES_SORT: true if the draw is held (s_held_draws)
bool hold_draw(s_gles *g, uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t vertex_offset)
{
    s_held_draws &h = *g->held;
    const s_pipeline *p = g->pipeline;
    if ((h.mode & (g->pass_albedo ? 1u : 2u)) == 0 || !g->rendering || g->pass_skipped || g->occlusion_active ||
        p == 0 || p->program == 0) {
        h.refused[0]++;
        return false;
    }
    const s_gpu_graphics_state &state = g->state;
    const uint32_t compare = state.depth_compare;
    if (!state.depth_test || compare == k_gpu_compare_always || compare == k_gpu_compare_never ||
        compare == k_gpu_compare_not_equal) {
        h.refused[1]++;
        return false;
    }
    uint32_t read = 0, written = 0;
    if (state.stencil_test) {
        const s_gpu_stencil_face &f = state.stencil_front, &b = state.stencil_back;
        read = stencil_reads(f) | stencil_reads(b);
        written = f.write_mask | b.write_mask;
        if (!stencil_orderless(f) || !stencil_orderless(b) || (read & written) != 0) {
            h.refused[2]++;
            return false;
        }
        if (((h.stencil_read | read) & (h.stencil_written | written)) != 0)
            draw_held(g); // (a new batch: these bits are tested after the held draws wrote them)
    }
    bool blends = state.alpha_to_coverage != 0;
    for (uint32_t i = 0; i < state.color_attachment_count && i < GPU_MAX_COLOR_ATTACHMENTS; i++)
        blends = blends || state.blend[i].enable;
    if (blends) {
        h.refused[3]++;
        return false;
    }
    if (!g->pass_albedo && has_alpha_test(p->program->fragment) && state.fragcoord_offset[0] != 0) {
        h.refused[4]++;
        return false;
    }
    // The mesh drawn earlier by a program replayed after this one: those first (a flush empties the batch: rank 0)
    uint32_t rank = held_rank(h, p->program);
    const uint64_t key = draw_key(g, index_count, first_index, vertex_offset, instance_count);
    uint32_t slot = (uint32_t)(key >> 24) & (k_held_meshes - 1u);
    while (h.mesh_batch[slot] == h.batch && h.mesh_key[slot] != key)
        slot = (slot + 1u) & (k_held_meshes - 1u);
    if (h.mesh_batch[slot] == h.batch && h.mesh_rank[slot] > rank) {
        draw_held(g); // (the slot is free now)
        rank = 0;
    }
    // (generation 0: a vertex fetch without one, copied every time)
    const bool new_vf = g_gles_block_cpu[1] != 0 && (g_gles_vf_gen == 0 || g_gles_vf_gen != h.vf_gen);
    if (new_vf && h.vf_count == k_held_vf) {
        draw_held(g);
        rank = 0;
    }
    if (rank == h.program_count) {
        if (h.program_count == k_held_programs) {
            h.refused[5]++;
            return false;
        }
        h.programs[h.program_count++] = p->program;
    }
    h.stencil_read |= read;
    h.stencil_written |= written;
    if (h.mesh_batch[slot] != h.batch || h.mesh_rank[slot] < rank) {
        h.mesh_batch[slot] = h.batch;
        h.mesh_key[slot] = key;
        h.mesh_rank[slot] = rank;
    }
    if (new_vf) {
        memcpy(&h.vf[h.vf_count++], g_gles_block_cpu[1], sizeof(xe_vertex_fetch));
        h.vf_gen = g_gles_vf_gen;
    }
    s_held_draw &d = h.draws[h.count++];
    save_binds(g, d.binds);
    d.vf = g_gles_block_cpu[1] != 0 ? (int32_t)h.vf_count - 1 : -1;
    if (g_gles_block_ring[0] != 0 && g_gles_block_cpu[0] != 0) // (read only at that ring address: block_cpu)
        memcpy(&d.system, g_gles_block_cpu[0], sizeof(d.system));
    d.index_count = index_count;
    d.instance_count = instance_count;
    d.first_index = first_index;
    d.vertex_offset = vertex_offset;
    d.rank = rank;
    d.key = key;
    h.switches_before += h.count == 1 || h.draws[h.count - 2].rank != rank;
    h.held++;
    if (h.count == k_held_draws)
        draw_held(g);
    return true;
}

void draw_indexed(s_gles *g, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                  int32_t vertex_offset);

// The held draws, by program (stable), then the binds as they were
void draw_held(s_gles *g)
{
    s_held_draws &h = *g->held;
    const uint32_t count = h.count;
    if (count == 0)
        return;
    h.count = 0;
    uint32_t start[k_held_programs + 1] = {};
    for (uint32_t i = 0; i < count; i++)
        start[h.draws[i].rank + 1]++;
    for (uint32_t r = 0; r < h.program_count; r++)
        start[r + 1] += start[r];
    for (uint32_t i = 0; i < count; i++)
        h.order[start[h.draws[i].rank]++] = (uint16_t)i;
    s_draw_binds live;
    save_binds(g, live);
    for (uint32_t i = 0; i < count; i++) {
        const s_held_draw &d = h.draws[h.order[i]];
        if (i != 0) { // (diagnostics: what instancing could merge)
            const s_held_draw &e = h.draws[h.order[i - 1]];
            h.repeats += e.key == d.key && e.binds.pipeline == d.binds.pipeline &&
                         e.binds.groups[XE_SET_TEXTURES] == d.binds.groups[XE_SET_TEXTURES] &&
                         memcmp(e.binds.streams, d.binds.streams, sizeof(d.binds.streams)) == 0;
        }
        load_binds(g, d.binds);
        g_gles_block_cpu[0] = &d.system; // (the copies: block_cpu reads them only where the draw read its own)
        g_gles_block_cpu[1] = d.vf >= 0 ? &h.vf[d.vf] : 0;
        draw_indexed(g, d.index_count, d.instance_count, d.first_index, d.vertex_offset);
    }
    h.switches_after += h.program_count;
    h.program_count = h.vf_count = h.vf_gen = 0;
    if (++h.batch == 0) { // (the meshes' batches wrapped: none current)
        memset(h.mesh_batch, 0, sizeof(h.mesh_batch));
        h.batch = 1;
    }
    h.stencil_read = h.stencil_written = 0;
    load_binds(g, live);
}

void op_cmd_draw(s_gpu_backend *gpu, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g))
        return;
    // HALO3_GLES_SINGLE_PASS: a non-indexed draw reading the G-buffer's albedo belongs to no mesh
    if (g->single_pass != 0 && g->single_pass->albedo_image_count != 0 && g->rendering && !g->pass_albedo &&
        !g->pass_skipped && g->pipeline != 0 && g->pipeline->program != 0 &&
        samples_albedo(g, specialized(g, g->pipeline->program)))
        single_pass_veto(g, g->pipeline->program, "non-indexed");
    if (!prepare_draw(g))
        return;
    profile_draw(g, vertex_count * (instance_count != 0 ? instance_count : 1u));
    const bool probe = tracing(g) && g->pipeline->program->geometry != 0 && g->attachment_class[0] == k_class_float;
    float before[4] = {}, after[4] = {};
    if (tracing(g))
        trace_draw(g, "draw", vertex_count, (int32_t)first_vertex);
    if (probe) {
        // HALO3_GLES_TRACE: what a geometry-shader draw does to the target's center texel
        g_gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g->shadow.draw_fbo);
        g_gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
        g_gl.glReadPixels((GLint)g->rendering_width / 4, (GLint)g->rendering_height / 4, 1, 1, GL_RGBA, GL_FLOAT, before);
    }
    const double call = g->profile.level >= 2 ? now_ms() : 0.0;
    g_gl.glDrawArraysInstanced(gl_topology(g->state.topology), (GLint)first_vertex, (GLsizei)vertex_count,
                               (GLsizei)(instance_count != 0 ? instance_count : 1u));
    profile_draw_call(g, call);
    if (probe) {
        g_gl.glReadPixels((GLint)g->rendering_width / 4, (GLint)g->rendering_height / 4, 1, 1, GL_RGBA, GL_FLOAT, after);
        log_text("trace   center texel %.4f %.4f %.4f %.4f -> %.4f %.4f %.4f %.4f (GL error 0x%x)\n", before[0], before[1],
                 before[2], before[3], after[0], after[1], after[2], after[3], g_gl.glGetError());
    }
}

void op_cmd_draw_indexed(s_gpu_backend *gpu, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                         int32_t vertex_offset, uint32_t)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g, false) || g->index_buffer == 0)
        return;
    if (g->held != 0) {
        if (hold_draw(g, index_count, instance_count, first_index, vertex_offset))
            return;
        draw_held(g); // (a draw not held keeps its place after them)
    }
    draw_indexed(g, index_count, instance_count, first_index, vertex_offset);
}

void draw_indexed(s_gles *g, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                  int32_t vertex_offset)
{
    // HALO3_GLES_SINGLE_PASS: the albedo pass's draw captured instead of drawn, or the lighting pass's draw with its
    // mesh's capture (prepare_draw merges)
    const s_capture *merge = 0;
    if (g->single_pass != 0) {
        s_single_pass &sp = *g->single_pass;
        const s_pipeline *p = g->pipeline;
        if (p != 0 && p->program != 0 && g->rendering && !g->pass_skipped) {
            if (g->pass_albedo) {
                s_key_slot *mesh = key_entry(sp.frame, draw_key(g, index_count, first_index, vertex_offset, instance_count));
                if (mesh != 0)
                    mesh->drawn++;
                if (single_pass_capture(g, mesh)) {
                    g->draws_skipped++;
                    return;
                }
            } else if (sp.albedo_image_count != 0 && samples_albedo(g, specialized(g, p->program))) {
                // Only a mesh's own handheld lighting draws may read the G-buffer's albedo (a merged mesh's is not in
                // it): any other reader vetoes the next frame's merges (single_pass_veto)
                s_key_slot *mesh = lighting_handheld(p->program->variant)
                                       ? key_slot(sp.frame, draw_key(g, index_count, first_index, vertex_offset,
                                                                     instance_count))
                                       : 0;
                if (mesh != 0 && mesh->drawn != 0) { // (an empty slot: drawn 0)
                    mesh->gbuffer_reads++;
                    if (p->program->variant == k_variant_handheld)
                        merge = single_pass_match(g, mesh);
                } else {
                    single_pass_veto(g, p->program, "indexed");
                }
            }
        }
    }
    if (!prepare_draw(g, merge))
        return;
    if (merge != 0 && tracing(g))
        log_text("trace   merged with albedo fs %u\n", merge->program->fragment->module_index);
    if (g->shadow.element_buffer != g->index_buffer->serial) {
        g_gl.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g->index_buffer->name);
        g->shadow.element_buffer = g->index_buffer->serial;
    }
    const uintptr_t offset = g->index_offset + (uintptr_t)first_index * g->index_size;
    profile_draw(g, index_count * (instance_count != 0 ? instance_count : 1u));
    if (tracing(g)) {
        trace_draw(g, "indexed", index_count, vertex_offset);
        log_text("trace   indices: buffer %llu at %llu\n", (unsigned long long)g->index_buffer->serial,
                 (unsigned long long)offset);
    }
    if (g->profile.level == 2 || g->profile.level == 3)
        profile_index_range(g, offset, index_count);
    const double call = g->profile.level >= 2 ? now_ms() : 0.0;
    s_occlusion_stats *const occlusion = g->occlusion;
    const bool counted = occlusion != 0 && g->state.depth_test && !g->state.depth_write && g->rendering_width >= 240 &&
                         occlusion->used < k_occlusion_queries;
    if (counted)
        g_gl.glBeginQuery(GL_ANY_SAMPLES_PASSED, occlusion->queries[occlusion->used]);
    if (g->fast_binds && instance_count <= 1u && vertex_offset == 0)
        g_gl.glDrawElements(gl_topology(g->state.topology), (GLsizei)index_count, g->index_type, (const void *)offset);
    else
        g_gl.glDrawElementsInstancedBaseVertex(gl_topology(g->state.topology), (GLsizei)index_count, g->index_type,
                                               (const void *)offset, (GLsizei)(instance_count != 0 ? instance_count : 1u),
                                               vertex_offset);
    if (counted) {
        g_gl.glEndQuery(GL_ANY_SAMPLES_PASSED);
        occlusion->counts[occlusion->used++] = index_count * (instance_count != 0 ? instance_count : 1u);
    }
    if (g->profile.level == 4) {
        const uint32_t m = g->index_buffer->memory == k_gpu_memory_upload ? 1u : 0u;
        const uint32_t k = index_count < 64u ? 0u : index_count < 512u ? 1u : index_count < 4096u ? 2u : 3u;
        const double spent = now_ms() - call;
        g->profile.cpu.indexed_ms[m][k] += spent;
        g->profile.cpu.indexed_count[m][k]++;
        const uint32_t b = g->gl_binds, d = b & 4u ? 3u : b & 2u ? 2u : b; // (the costliest kind)
        g->profile.cpu.dirty_ms[d] += spent;
        g->profile.cpu.dirty_count[d]++;
        g->gl_binds = 0;
    }
    profile_draw_call(g, call);
    // HALO3_GLES_PROBE_PIXEL=x,y (with HALO3_GLES_TRACE): the draws that change colour 0's pixel there (and at the
    // row mirrored), as 8-bit values
    const int *const probe = g->probe_pixel;
    if (g->probe_pixel_set && tracing(g) && g->attachment_count != 0 && g->attachments[0] != 0 && probe[0] >= 0 &&
        probe[1] >= 0 && g->rendering_width > (uint32_t)probe[0] && g->rendering_height > (uint32_t)probe[1]) {
        g_gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g->shadow.draw_fbo);
        g_gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
        for (int r = 0; r < 2; r++) {
            const int y = r == 0 ? probe[1] : (int)g->rendering_height - 1 - probe[1];
            uint8_t now[4] = {};
            uint8_t *const last = g->probe_last[r];
            g_gl.glReadPixels(probe[0], y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, now);
            if (memcmp(now, last, 4) != 0)
                log_text("trace   probe %d,%d: %u %u %u %u -> %u %u %u %u\n", probe[0], y, last[0], last[1], last[2],
                         last[3], now[0], now[1], now[2], now[3]);
            memcpy(last, now, 4);
        }
        g->shadow.valid = false;
    }
}

void op_cmd_dispatch(s_gpu_backend *gpu, uint32_t groups_x, uint32_t groups_y, uint32_t groups_z)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "compute dispatch");
    const s_pipeline *p = g->pipeline;
    if (!cmd_enter(g) || p == 0 || p->program == 0 || p->program->name == 0)
        return;
    if (g->shadow.program != p->program->name || !g->shadow.valid) {
        g_gl.glUseProgram(p->program->name);
        g->gl_binds |= 4u;
        g->shadow.program = p->program->name;
    }
    bind_blocks(g, g->groups[XE_SET_CONSTANTS], g->dynamic_offsets, g->dynamic_offset_count, 0);
    bind_buffers(g, p->program);
    bind_units(g, p->program);
    g_gl.glDispatchCompute(groups_x, groups_y, groups_z);
}

void op_cmd_memory_barrier(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (cmd_enter(g))
        g_gl.glMemoryBarrier(GL_ALL_BARRIER_BITS);
}

void op_cmd_copy_buffer(s_gpu_backend *gpu, s_gpu_buffer *source, uint32_t source_offset, s_gpu_buffer *destination,
                        uint32_t destination_offset, uint32_t size)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "copy buffer");
    if (!cmd_enter(g))
        return;
    g_gl.glBindBuffer(GL_COPY_READ_BUFFER, buffer_of(source)->name);
    g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, buffer_of(destination)->name);
    g_gl.glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, source_offset, destination_offset, size);
    g_gl.glBindBuffer(GL_COPY_READ_BUFFER, 0);
    g_gl.glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
}

void op_cmd_copy_buffer_to_image(s_gpu_backend *gpu, s_gpu_buffer *buffer_handle, uint32_t offset, uint32_t row_length,
                                 s_gpu_image *image_handle, uint32_t width, uint32_t height)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "copy buffer to image");
    s_buffer *buffer = buffer_of(buffer_handle);
    s_image *image = image_of(image_handle);
    if (!cmd_enter(g) || !ensure_storage(g, image))
        return;
    if (image->level_offset != 0) {
        LOG_ONCE("a buffer copy into a texture whose top levels are not stored is not done\n");
        return;
    }
    image->region[0] = image->region[1] = 0;
    const s_gl_format &f = image->format;
    const uint32_t columns = row_length != 0 ? row_length : width;
    const uint32_t row_pitch = (columns + image->block_size - 1u) / image->block_size * image->source_bytes;
    set_unit(g, 0);
    g_gl.glBindTexture(image->target, image->name);
    g->shadow.texture[0] = 0;
    g->shadow.last_tex_group = 0;
    if (f.conversion == k_convert_none) {
        g_gl.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer->name);
        g_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)columns);
        upload_slice(image, 0, 0, width, height, (const void *)(uintptr_t)offset);
        g_gl.glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        g_gl.glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    } else if (buffer->mapped != 0) {
        // conversions read the texels on the CPU: the frontend wrote them before recording this
        if (uint8_t *converted = scratch(converted_size(f, width, height))) {
            convert_slice(f, image->source_bytes, buffer->mapped + offset, row_pitch, width, height, converted);
            upload_slice(image, 0, 0, width, height, converted);
            scratch_done();
        }
    } else {
        LOG_ONCE("a %s copy from GPU memory needs a conversion: not done\n", gpu_format_name(image->desc.format));
    }
    g_gl.glBindTexture(image->target, 0);
}

// glReadPixels' format and type for an image's texels as the frontend lays them out; false when GL cannot read them.
bool read_format(const s_gles *g, const s_image *image, GLenum *format, GLenum *type)
{
    const s_gl_format &f = image->format;
    if (f.cls == k_class_depth || is_bc(f.conversion) || f.conversion == k_convert_zero ||
        f.conversion == k_convert_a1r5g5b5 || f.conversion == k_convert_norm16 || f.conversion == k_convert_snorm16)
        return false;
    if (f.conversion == k_convert_swap_rb8) {
        if (!g->bgra_read || f.cls != k_class_float)
            return false;
        *format = GL_BGRA_EXT;
        *type = GL_UNSIGNED_BYTE;
        return true;
    }
    *format = f.format;
    *type = f.type;
    return true;
}

void read_pixels(s_gles *g, s_image *image, uint32_t level, uint32_t layer, int32_t x, int32_t y, uint32_t width,
                 uint32_t height, s_buffer *buffer, uint32_t offset)
{
    GLenum format = 0, type = 0;
    if (!ensure_storage(g, image) || image->level_offset != 0)
        return;
    mark_read(g, image);
    if (!read_format(g, image, &format, &type)) {
        LOG_ONCE("%s images are not read back yet\n", gpu_format_name(image->desc.format));
        return;
    }
    bind_scratch(g, GL_READ_FRAMEBUFFER, image, level, layer);
    g_gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer->name);
    g_gl.glPixelStorei(GL_PACK_ROW_LENGTH, (GLint)width);
    g_gl.glReadPixels(x, y, (GLsizei)width, (GLsizei)height, format, type, (void *)(uintptr_t)offset);
    g_gl.glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    g_gl.glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

void op_cmd_copy_image_to_buffer(s_gpu_backend *gpu, s_gpu_image *image, uint32_t level, uint32_t layer, int32_t x,
                                 int32_t y, uint32_t width, uint32_t height, s_gpu_buffer *buffer, uint32_t offset)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "copy image to buffer");
    if (!cmd_enter(g))
        return;
    read_pixels(g, image_of(image), level, layer, x, y, width, height, buffer_of(buffer), offset);
}

void flush_pending_gamma(s_gles *g);

void op_cmd_readback(s_gpu_backend *gpu, s_gpu_render_target *target)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "readback");
    s_render_target *t = (s_render_target *)target;
    if (!cmd_enter(g))
        return;
    if (g->pending_gamma.valid && g->pending_gamma.destination == t->color)
        flush_pending_gamma(g);
    read_pixels(g, t->color, 0, 0, 0, 0, t->width, t->height, t->readback, 0);
}

void op_cmd_checkpoint(s_gpu_backend *, const void *) {}

// ---- operations: the helper passes ----
// The frontend's compute helpers (helper_binding.hlsli's edram_7e3, pwl_convert, depth_pack, display_gamma,
// resolve_scale, resolve_downscale) as fragment passes: a full-screen triangle into the destination (a color target),
// the source read with texelFetch at the fragment's position. A tile-based GPU prefers this to compute, and GLES image
// stores lack formats the destinations have (RGB10_A2).

enum e_helper {
    k_helper_7e3,
    k_helper_pwl_decode,
    k_helper_pwl_encode,
    k_helper_depth_unorm24,
    k_helper_depth_20e4,
    k_helper_stencil,
    k_helper_gamma,
    k_helper_scale,
    k_helper_downscale,
    k_helper_copy,
    k_helper_present,
    k_helper_gamma_present,
    k_helper_count,
};

const char *const k_helper_vertex =
    "#version 320 es\n"
    "void main() { gl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0); }\n";

const char *const k_helper_present_vertex =
    "#version 320 es\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    v_uv = vec2(float((gl_VertexID & 1) << 1), 1.0 - float(gl_VertexID & 2));\n"
    "    gl_Position = vec4(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0, 0.0, 1.0);\n"
    "}\n";

const char *const k_helper_prefix =
    "#version 320 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "layout(location = 0) out highp vec4 o_color;\n";

const char *const k_helper_7e3_function =
    "uint float_to_7e3(float value) {\n"
    "    uint bits = floatBitsToUint(min(max(value, 0.0), 31.875));\n"
    "    if (bits < 0x3e800000u) bits = ((bits & 0x7fffffu) | 0x800000u) >> min(125u - (bits >> 23), 24u);\n"
    "    else bits -= 124u << 23;\n"
    "    return ((bits + 0x7fffu + ((bits >> 16) & 1u)) >> 16) & 0x3ffu;\n"
    "}\n";

const char *const k_helper_bodies[k_helper_count] = {
    // 7e3: a float image standing for a 2_10_10_10_FLOAT target, as 2_10_10_10 bits
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "void main() {\n"
    "    vec4 c = texelFetch(u_source, ivec2(gl_FragCoord.xy), 0);\n"
    "    o_color = vec4(vec3(uvec3(float_to_7e3(c.r), float_to_7e3(c.g), float_to_7e3(c.b))) / 1023.0, clamp(c.a, 0.0, 1.0));\n"
    "}\n",
    // PWL degamma, the three channels at once and without branches (the Mali-G31 runs these full-screen passes on its
    // one core: the per-channel branches cost more than the fetch). The segment of each gamma code is counted by
    // steps (codes 64, 96, 192: scale 1, 2, 4, 8 / 1024, offset 0, -64, -256, -1024): the values the branches gave.
    // helper_pass scissors the texels outside the source.
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "void main() {\n"
    "    vec4 c = texelFetch(u_source, ivec2(gl_FragCoord.xy), 0);\n"
    "    vec3 gamma = clamp(c.rgb, 0.0, 1.0);\n"
    "    vec3 s1 = step(vec3(64.0 / 255.0), gamma), s2 = step(vec3(96.0 / 255.0), gamma), s3 = step(vec3(192.0 / 255.0), gamma);\n"
    "    vec3 scale = (1.0 + s1) * (1.0 + s2) * (1.0 + s3) * (1.0 / 1024.0);\n"
    "    vec3 value = gamma * ((255.0 * 1024.0) * scale) - (64.0 * s1 + 192.0 * s2 + 768.0 * s3);\n"
    "    value += trunc(value * scale);\n"
    "    o_color = vec4(value * (1.0 / 1023.0), c.a);\n"
    "}\n",
    // PWL encode, likewise (linear 64, 128, 512 / 1023: scale 1023 / 1, 2, 4, 8, offset 0, 32, 64, 128 / 255)
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "void main() {\n"
    "    vec4 c = texelFetch(u_source, ivec2(gl_FragCoord.xy), 0);\n"
    "    vec3 value = clamp(c.rgb, 0.0, 1.0);\n"
    "    vec3 s1 = step(vec3(64.0 / 1023.0), value), s2 = step(vec3(128.0 / 1023.0), value), s3 = step(vec3(512.0 / 1023.0), value);\n"
    "    vec3 scale = 1023.0 * (1.0 - 0.5 * s1) * (1.0 - 0.5 * s2) * (1.0 - 0.5 * s3);\n"
    "    vec3 offset = (32.0 * s1 + 32.0 * s2 + 64.0 * s3) * (1.0 / 255.0);\n"
    "    o_color = vec4(trunc(value * scale + 1.0 / 64.0) * (1.0 / 255.0) + offset, c.a);\n"
    "}\n",
    // depth as unorm24 into the 24_8 word's depth bytes (G, B, A)
    "layout(binding = 0) uniform highp sampler2D u_depth;\n"
    "void main() {\n"
    "    float z = texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r;\n"
    "    uint word = uint(clamp(z, 0.0, 1.0) * 16777215.0 + 0.5) << 8;\n"
    "    o_color = vec4((uvec4(word) >> uvec4(0u, 8u, 16u, 24u)) & 0xffu) / 255.0;\n"
    "}\n",
    // depth as 20e4
    "layout(binding = 0) uniform highp sampler2D u_depth;\n"
    "uint float32_to_20e4(uint f) {\n"
    "    f = min(f <= 0x7fffffffu ? f : 0u, 0x3ffffff8u);\n"
    "    uint denormalized = ((f & 0x7fffffu) | 0x800000u) >> min(113u - (f >> 23u), 24u);\n"
    "    uint f24 = f < 0x38800000u ? denormalized : f + 0xc8000000u;\n"
    "    f24 += 3u + ((f24 >> 3u) & 1u);\n"
    "    return (f24 >> 3u) & 0xffffffu;\n"
    "}\n"
    "void main() {\n"
    "    float z = texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r;\n"
    "    uint word = float32_to_20e4(floatBitsToUint(z)) << 8;\n"
    "    o_color = vec4((uvec4(word) >> uvec4(0u, 8u, 16u, 24u)) & 0xffu) / 255.0;\n"
    "}\n",
    // stencil into the word's low byte (R)
    "layout(binding = 0) uniform highp usampler2D u_stencil;\n"
    "void main() {\n"
    "    uint s = texelFetch(u_stencil, ivec2(gl_FragCoord.xy), 0).r;\n"
    "    o_color = vec4(float(s & 0xffu) / 255.0, 0.0, 0.0, 0.0);\n"
    "}\n",
    // display gamma (display_gamma.hlsl)
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "layout(std140, binding = 0) uniform ramp { uvec4 header; uvec4 table[256]; };\n"
    "float apply_pwl(uint value, uint segment) {\n"
    "    uint base = (segment & 0xffffu) >> 6, delta = segment >> 22;\n"
    "    return clamp((float(base) + float((value & 7u) * delta) * (1.0 / 8.0)) * (1.0 / 1023.0), 0.0, 1.0);\n"
    "}\n"
    "float apply_table(uint word) { return float(word >> 6) * (1.0 / 1023.0); }\n"
    "void main() {\n"
    "    vec3 raw = texelFetch(u_source, ivec2(gl_FragCoord.xy), 0).rgb;\n"
    "    vec3 o;\n"
    "    uvec3 v;\n"
    "    if (header.y != 0u) {\n"
    "        v = uvec3(float_to_7e3(raw.r), float_to_7e3(raw.g), float_to_7e3(raw.b));\n"
    "        if (header.x == 1u) v = uvec3(vec3(v) * (255.0 / 1023.0) + 0.5);\n"
    "        else if (header.x != 2u) { o_color = vec4(vec3(v) / 1023.0, 1.0); return; }\n"
    "    } else {\n"
    "        vec3 c = clamp(raw, 0.0, 1.0);\n"
    "        if (header.x == 2u) v = uvec3(c * 1023.0 + 0.5);\n"
    "        else if (header.x == 1u) v = uvec3(c * 255.0 + 0.5);\n"
    "        else { o_color = vec4(c, 1.0); return; }\n"
    "    }\n"
    "    if (header.x == 2u) o = vec3(apply_pwl(v.r, table[v.r >> 3].x), apply_pwl(v.g, table[v.g >> 3].y), apply_pwl(v.b, table[v.b >> 3].z));\n"
    "    else o = vec3(apply_table(table[v.r].x), apply_table(table[v.g].y), apply_table(table[v.b].z));\n"
    "    o_color = vec4(o, 1.0);\n"
    "}\n",
    // a resolve's exponent bias over a rectangle (resolve_scale.hlsl)
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "layout(std140, binding = 0) uniform parameters { ivec4 rect; vec4 scale; };\n"
    "void main() {\n"
    "    ivec2 at = ivec2(gl_FragCoord.xy);\n"
    "    if (any(lessThan(at, rect.xy)) || any(greaterThanEqual(at, rect.xy + rect.zw))) discard;\n"
    "    vec4 v = texelFetch(u_source, at, 0) * scale.x;\n"
    "    o_color = scale.y != 0.0 ? clamp(v, scale.z, scale.w) : v;\n"
    "}\n",
    // N x N box downscale (resolve_downscale.hlsl): u_params.xy the destination's size
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "layout(location = 0) uniform highp uvec4 u_params;\n"
    "void main() {\n"
    "    ivec2 n = textureSize(u_source, 0) / ivec2(u_params.xy);\n"
    "    ivec2 first = ivec2(gl_FragCoord.xy) * n;\n"
    "    vec4 sum = vec4(0.0);\n"
    "    for (int y = 0; y < n.y; y++)\n"
    "        for (int x = 0; x < n.x; x++)\n"
    "            sum += texelFetch(u_source, first + ivec2(x, y), 0);\n"
    "    o_color = sum / float(max(n.x * n.y, 1));\n"
    "}\n",
    // copy (copy_pass): the source texel at the fragment's position + u_params.xy (an int offset, as uint bits)
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "layout(location = 0) uniform highp uvec4 u_params;\n"
    "void main() { o_color = texelFetch(u_source, ivec2(gl_FragCoord.xy) + ivec2(u_params.xy), 0); }\n",
    // present (HALO3_GLES_FAST_PRESENT=1): textured fullscreen triangle with Y flip (replaces stalling glBlitFramebuffer)
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "in vec2 v_uv;\n"
    "void main() { o_color = vec4(texture(u_source, v_uv).rgb, 1.0); }\n",
    // fused display gamma + present (HALO3_GLES_FAST_PRESENT=2): avoids 480x270 offscreen gamma pass + glBlitFramebuffer
    "layout(binding = 0) uniform highp sampler2D u_source;\n"
    "layout(std140, binding = 0) uniform ramp { uvec4 header; uvec4 table[256]; };\n"
    "in vec2 v_uv;\n"
    "float apply_pwl(uint value, uint segment) {\n"
    "    uint base = (segment & 0xffffu) >> 6, delta = segment >> 22;\n"
    "    return clamp((float(base) + float((value & 7u) * delta) * (1.0 / 8.0)) * (1.0 / 1023.0), 0.0, 1.0);\n"
    "}\n"
    "float apply_table(uint word) { return float(word >> 6) * (1.0 / 1023.0); }\n"
    "void main() {\n"
    "    vec3 raw = texture(u_source, v_uv).rgb;\n"
    "    vec3 o;\n"
    "    uvec3 v;\n"
    "    if (header.y != 0u) {\n"
    "        v = uvec3(float_to_7e3(raw.r), float_to_7e3(raw.g), float_to_7e3(raw.b));\n"
    "        if (header.x == 1u) v = uvec3(vec3(v) * (255.0 / 1023.0) + 0.5);\n"
    "        else if (header.x != 2u) { o_color = vec4(vec3(v) / 1023.0, 1.0); return; }\n"
    "    } else {\n"
    "        vec3 c = clamp(raw, 0.0, 1.0);\n"
    "        if (header.x == 2u) v = uvec3(c * 1023.0 + 0.5);\n"
    "        else if (header.x == 1u) v = uvec3(c * 255.0 + 0.5);\n"
    "        else { o_color = vec4(c, 1.0); return; }\n"
    "    }\n"
    "    if (header.x == 2u) o = vec3(apply_pwl(v.r, table[v.r >> 3].x), apply_pwl(v.g, table[v.g >> 3].y), apply_pwl(v.b, table[v.b >> 3].z));\n"
    "    else o = vec3(apply_table(table[v.r].x), apply_table(table[v.g].y), apply_table(table[v.b].z));\n"
    "    o_color = vec4(o, 1.0);\n"
    "}\n",
};

// A helper's program, made on first use (the recording thread). 0 when it does not compile (logged once).
GLuint helper_program(s_gles *g, uint32_t helper)
{
    if (g->helper_programs[helper] != 0 || g->helper_failed[helper])
        return g->helper_programs[helper];
    const GLuint vs = g_gl.glCreateShader(GL_VERTEX_SHADER), fs = g_gl.glCreateShader(GL_FRAGMENT_SHADER);
    const char *const vsrc = (helper == k_helper_present || helper == k_helper_gamma_present)
                                 ? k_helper_present_vertex : k_helper_vertex;
    g_gl.glShaderSource(vs, 1, &vsrc, 0);
    const bool seven = helper == k_helper_7e3 || helper == k_helper_gamma || helper == k_helper_gamma_present;
    const char *parts[3] = { k_helper_prefix, seven ? k_helper_7e3_function : "", k_helper_bodies[helper] };
    g_gl.glShaderSource(fs, 3, parts, 0);
    g_gl.glCompileShader(vs);
    g_gl.glCompileShader(fs);
    const GLuint program = g_gl.glCreateProgram();
    g_gl.glAttachShader(program, vs);
    g_gl.glAttachShader(program, fs);
    g_gl.glLinkProgram(program);
    GLint linked = 0;
    g_gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024] = {};
        g_gl.glGetShaderInfoLog(fs, sizeof(log) - 1, 0, log);
        log_text("helper pass %u does not compile: %s\n", helper, log);
        g_gl.glDeleteProgram(program);
        g->helper_failed[helper] = 1;
    } else {
        g->helper_programs[helper] = program;
    }
    g_gl.glDeleteShader(vs);
    g_gl.glDeleteShader(fs);
    return g->helper_programs[helper];
}

// The source's texels as stored (helpers read raw values): its texture's swizzle back to identity.
void identity_swizzle(s_image *image)
{
    static const GLint k_identity[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
    static const GLenum k_swizzle[4] = { GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B,
                                         GL_TEXTURE_SWIZZLE_A };
    for (uint32_t c = 0; c < 4; c++)
        if (image->bound_swizzle[c] != k_identity[c]) {
            g_gl.glTexParameteri(image->target, k_swizzle[c], k_identity[c]);
            image->bound_swizzle[c] = k_identity[c];
        }
}

// Set minimal fullscreen helper/copy/present raster state, preserving g->shadow.valid under HALO3_GLES_FAST_BINDS=1
// so the next draw does not have to re-issue all 20+ fixed-function GL state calls.
void apply_fullscreen_state(s_gles *g, int32_t vx, int32_t vy, GLsizei vw, GLsizei vh, bool scissor, int32_t sx,
                            int32_t sy, GLsizei sw, GLsizei sh_h, uint32_t mask)
{
    s_shadow &sh = g->shadow;
    if (g->fast_binds && sh.valid) {
        const int32_t vp[4] = { vx, vy, (int32_t)vw, (int32_t)vh };
        if (memcmp(sh.viewport, vp, sizeof(vp)) != 0) {
            g_gl.glViewport(vx, vy, vw, vh);
            memcpy(sh.viewport, vp, sizeof(vp));
        }
        if (scissor) {
            if (!sh.scissor_on) {
                g_gl.glEnable(GL_SCISSOR_TEST);
                sh.scissor_on = true;
            }
            const int32_t sc[4] = { sx, sy, (int32_t)sw, (int32_t)sh_h };
            if (memcmp(sh.scissor, sc, sizeof(sc)) != 0) {
                g_gl.glScissor(sx, sy, sw, sh_h);
                memcpy(sh.scissor, sc, sizeof(sc));
            }
        } else if (sh.scissor_on) {
            g_gl.glDisable(GL_SCISSOR_TEST);
            sh.scissor_on = false;
        }
        if (sh.state.depth_test != 0 || sh.state.depth_write != 0) {
            g_gl.glDisable(GL_DEPTH_TEST);
            sh.state.depth_test = 0;
            sh.state.depth_write = 0;
        }
        if (sh.state.stencil_test != 0) {
            g_gl.glDisable(GL_STENCIL_TEST);
            sh.state.stencil_test = 0;
        }
        if (sh.state.cull_mode != k_gpu_cull_none) {
            g_gl.glDisable(GL_CULL_FACE);
            sh.state.cull_mode = k_gpu_cull_none;
        }
        if (sh.state.depth_bias_enable != 0) {
            g_gl.glDisable(GL_POLYGON_OFFSET_FILL);
            sh.state.depth_bias_enable = 0;
        }
        if (sh.state.alpha_to_coverage != 0) {
            g_gl.glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            sh.state.alpha_to_coverage = 0;
        }
        if (sh.state.blend[0].enable != 0) {
            g_gl.glDisablei(GL_BLEND, 0);
            sh.state.blend[0].enable = 0;
        }
        if (sh.state.blend[0].write_mask != mask) {
            g_gl.glColorMaski(0, (mask & 1u) != 0, (mask & 2u) != 0, (mask & 4u) != 0, (mask & 8u) != 0);
            sh.state.blend[0].write_mask = (uint8_t)mask;
        }
        return;
    }
    g_gl.glViewport(vx, vy, vw, vh);
    if (scissor) {
        g_gl.glEnable(GL_SCISSOR_TEST);
        g_gl.glScissor(sx, sy, sw, sh_h);
    } else {
        g_gl.glDisable(GL_SCISSOR_TEST);
    }
    g_gl.glDisable(GL_DEPTH_TEST);
    g_gl.glDisable(GL_STENCIL_TEST);
    g_gl.glDisable(GL_CULL_FACE);
    g_gl.glDisable(GL_POLYGON_OFFSET_FILL);
    g_gl.glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    g_gl.glDisablei(GL_BLEND, 0);
    g_gl.glColorMaski(0, (mask & 1u) != 0, (mask & 2u) != 0, (mask & 4u) != 0, (mask & 8u) != 0);
}

// One helper pass: `source` (level 0) read at each fragment of `destination` (level 0); `mask` the color channels
// written; `ubo` (binding 0) or `params` (uniform location 0) when the helper takes them. false: nothing was drawn.
bool helper_pass(s_gles *g, uint32_t helper, s_image *source, s_image *destination, uint32_t mask, s_buffer *ubo,
                 uint32_t ubo_offset, uint32_t ubo_size, const uint32_t *params)
{
    if (!cmd_enter(g) || source == 0 || destination == 0 || !ensure_storage(g, source) ||
        !ensure_storage(g, destination) || source->level_offset != 0 || destination->level_offset != 0)
        return false;
    if ((g->skip_helpers >> helper) & 1u)
        return true;
    mark_read(g, source);
    const GLuint program = helper_program(g, helper);
    if (program == 0)
        return false;
    static const char *const k_names[k_helper_count] = { "7e3", "pwl decode", "pwl encode", "depth unorm24",
                                                         "depth 20e4", "stencil", "gamma", "scale", "downscale",
                                                         "copy" };
    const int resume = profile_begin(g, 1, "helper %s %ux%u", helper < k_helper_count ? k_names[helper] : "?",
                                     destination->desc.width, destination->desc.height);
    s_shadow &sh = g->shadow;
    if (!bind_scratch(g, GL_DRAW_FRAMEBUFFER, destination, 0, 0, true)) {
        LOG_ONCE("helper pass %u: %s cannot be rendered to\n", helper, gpu_format_name(destination->desc.format));
        profile_end(g, resume);
        return false;
    }
    if ((mask & 15u) == 15u) {
        // every texel is written: the tiler need not load the old ones first
        const GLenum color = GL_COLOR_ATTACHMENT0;
        g_gl.glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &color);
    }
    const bool need_scissor = (helper == k_helper_pwl_decode || helper == k_helper_pwl_encode) &&
                              (source->desc.width < destination->desc.width || source->desc.height < destination->desc.height);
    apply_fullscreen_state(g, 0, 0, (GLsizei)destination->desc.width, (GLsizei)destination->desc.height, need_scissor,
                           0, 0, (GLsizei)source->desc.width, (GLsizei)source->desc.height, mask);
    if (!sh.valid || sh.program != program) {
        g_gl.glUseProgram(program);
        sh.program = program;
    }
    set_unit(g, 0);
    g_gl.glBindTexture(source->target, source->name);
    identity_swizzle(source);
    if (sh.sampler[0] != g->helper_sampler) {
        g_gl.glBindSampler(0, g->helper_sampler);
        sh.sampler[0] = g->helper_sampler;
    }
    sh.texture[0] = 0;
    sh.last_tex_group = 0;
    if (ubo != 0) {
        g_gl.glBindBufferRange(GL_UNIFORM_BUFFER, 0, ubo->name, ubo_offset, ubo_size);
        sh.ubo[0] = 0;
    }
    if (params != 0)
        g_gl.glUniform4uiv(0, 1, params);
    g_gl.glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    if (!g->fast_binds)
        sh.valid = false;
    if (tracing(g))
        log_text("trace helper %u: #%llu %s %ux%u -> #%llu %s %ux%u\n", helper, (unsigned long long)source->serial,
                 gpu_format_name(source->desc.format), source->desc.width, source->desc.height,
                 (unsigned long long)destination->serial, gpu_format_name(destination->desc.format),
                 destination->desc.width, destination->desc.height);
    profile_end(g, resume);
    return true;
}

// HALO3_GLES_RENAME: before a copy replaces all of `image`, make another of its textures current, one whose last
// reader is a finished frame (a new one while there are fewer than k_image_renames). One-level 2D images only.
void rename_image(s_gles *g, s_image *image, bool force)
{
    if ((!g->rename && !force) || (g->preserving && !force) || image->target != GL_TEXTURE_2D ||
        image->desc.mip_levels != 1 || image->level_offset != 0)
        return;
    if (image->renames == 0) {
        image->renames = (s_rename *)calloc(k_small_image_renames, sizeof(s_rename));
        if (image->renames == 0)
            return;
        image->renames[0].name = image->name;
        image->renames[0].serial = image->serial;
        image->rename_count = 1;
        image->rename_current = 0;
    }
    s_rename *const r = image->renames;
    r[image->rename_current].frame = g->frame_serial; // read up to this copy, in this frame at the latest
    uint32_t pick = image->rename_count;
    for (uint32_t i = 0; i < image->rename_count; i++)
        if (i != image->rename_current && frame_done(g, r[i].frame)) {
            pick = i;
            break;
        }
    if (pick == image->rename_count) {
        if (image->rename_count == (image->level0_bytes <= k_small_image_bytes ? k_small_image_renames : k_image_renames))
            return; // all in flight: the driver waits, as without renaming
        const GLuint current = image->name;
        g_gl.glGenTextures(1, &image->name);
        if (!allocate_storage(g, image, 0)) { // (its one level's bytes go to image->bytes)
            g_gl.glDeleteTextures(1, &image->name);
            image->name = current;
            return;
        }
        r[pick].name = image->name;
        r[pick].serial = __atomic_add_fetch(&g->object_serial, 1u, __ATOMIC_RELAXED);
        image->rename_count++;
    }
    image->rename_current = pick;
    image->name = r[pick].name;
    image->serial = r[pick].serial;
    memset(image->bound_swizzle, 0xff, sizeof(image->bound_swizzle)); // unknown: the next bind sets it
    g->shadow.last_tex_group = 0;
}

// A same-size rectangle copy of a 2D color image as a pass (k_helper_copy): glCopyImageSubData and glBlitFramebuffer
// both wait on the CPU for the GPU to finish the source on the Mali (~5.6 ms per resolve at 480x270, 18 a frame, the
// recording thread blocked), a pass that samples it is a render-to-texture dependency the GPU orders by itself.
// false: not done (the caller copies otherwise).
bool copy_pass(s_gles *g, s_image *source, int32_t sx, int32_t sy, uint32_t width, uint32_t height, s_image *destination,
               uint32_t level, uint32_t layer, int32_t dx, int32_t dy)
{
    if (source->target != GL_TEXTURE_2D || source->format.cls != k_class_float || source->level_offset != 0)
        return false;
    const GLuint program = helper_program(g, k_helper_copy);
    if (program == 0)
        return false;
    s_shadow &sh = g->shadow;
    // (where a copy blocks, at profile levels 4 and 5: each step's time summed over 540 copies, about 30 frames)
    const bool timed = g->profile.level >= 4;
    const double t0 = timed ? now_ms() : 0.0;
    const uint32_t level_w = destination->desc.width >> level != 0 ? destination->desc.width >> level : 1u;
    const uint32_t level_h = destination->desc.height >> level != 0 ? destination->desc.height >> level : 1u;
    const bool whole = dx == 0 && dy == 0 && width >= level_w && height >= level_h;
    if (whole && level == 0 && layer == 0 && destination != source)
        rename_image(g, destination);
    const bool complete = bind_scratch(g, GL_DRAW_FRAMEBUFFER, destination, level, layer, true);
    const double t1 = timed ? now_ms() : 0.0;
    if (!complete)
        return false;
    const double t2 = timed ? now_ms() : 0.0;
    struct s_copy_timer {
        bool on;
        double t0, t1, t2, t3, t4;
        ~s_copy_timer()
        {
            static double sums[5];
            static uint32_t copies;
            if (!on)
                return;
            const double t5 = now_ms();
            sums[0] += t1 - t0;
            sums[1] += t2 - t1;
            sums[2] += t3 - t2;
            sums[3] += t4 - t3;
            sums[4] += t5 - t4;
            if (++copies == 540) {
                log_text("copy_pass ms per copy: bind %.3f, check %.3f, invalidate+state %.3f, texture %.3f, draw %.3f\n",
                         sums[0] / copies, sums[1] / copies, sums[2] / copies, sums[3] / copies, sums[4] / copies);
                memset(sums, 0, sizeof(sums));
                copies = 0;
            }
        }
    } timer = { timed, t0, t1, t2, 0.0, 0.0 };
    if (whole && g->copy_invalidate) {
        const GLenum color = GL_COLOR_ATTACHMENT0; // every texel written: nothing to load first
        g_gl.glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &color);
    }
    apply_fullscreen_state(g, dx, dy, (GLsizei)width, (GLsizei)height, false, 0, 0, 0, 0, 15u);
    if (!sh.valid || sh.program != program) {
        g_gl.glUseProgram(program);
        sh.program = program;
    }
    timer.t3 = timed ? now_ms() : 0.0;
    set_unit(g, 0);
    g_gl.glBindTexture(GL_TEXTURE_2D, source->name);
    identity_swizzle(source);
    if (sh.sampler[0] != g->helper_sampler) {
        g_gl.glBindSampler(0, g->helper_sampler);
        sh.sampler[0] = g->helper_sampler;
    }
    sh.texture[0] = 0;
    sh.last_tex_group = 0;
    const uint32_t params[4] = { (uint32_t)(sx - dx), (uint32_t)(sy - dy), 0u, 0u };
    g_gl.glUniform4uiv(0, 1, params);
    timer.t4 = timed ? now_ms() : 0.0;
    g_gl.glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    if (!g->fast_binds)
        sh.valid = false;
    return true;
}

void op_cmd_reinterpret_7e3(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination)
{
    helper_pass(self_of(gpu), k_helper_7e3, image_of(source), image_of(destination), 15u, 0, 0, 0, 0);
}

uint32_t op_cmd_convert_pwl(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination, uint32_t encode)
{
    return helper_pass(self_of(gpu), encode ? k_helper_pwl_encode : k_helper_pwl_decode, image_of(source),
                       image_of(destination), 15u, 0, 0, 0, 0);
}

uint32_t op_cmd_downscale_image(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination)
{
    const s_image *d = image_of(destination);
    const uint32_t params[4] = { d != 0 ? d->desc.width : 1u, d != 0 ? d->desc.height : 1u, 0, 0 };
    return helper_pass(self_of(gpu), k_helper_downscale, image_of(source), image_of(destination), 15u, 0, 0, 0, params);
}

uint32_t op_cmd_pack_depth_stencil(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination,
                                   uint32_t float_depth)
{
    s_gles *g = self_of(gpu);
    s_image *depth = image_of(source);
    if (!helper_pass(g, float_depth ? k_helper_depth_20e4 : k_helper_depth_unorm24, depth, image_of(destination),
                     14u, 0, 0, 0, 0))
        return 0;
    if (depth->format.format != GL_DEPTH_STENCIL)
        return 1;
    // the stencil byte: the same texture read as its stencil (the unit's texture is the depth image now)
    g_gl.glTexParameteri(depth->target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
    helper_pass(g, k_helper_stencil, depth, image_of(destination), 1u, 0, 0, 0, 0);
    set_unit(g, 0);
    g_gl.glBindTexture(depth->target, depth->name);
    g_gl.glTexParameteri(depth->target, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
    return 1;
}

void flush_pending_gamma(s_gles *g)
{
    if (!g->pending_gamma.valid)
        return;
    g->pending_gamma.valid = false;
    helper_pass(g, k_helper_gamma, g->pending_gamma.source, g->pending_gamma.destination, 15u,
                g->pending_gamma.ramp, g->pending_gamma.ramp_offset, GPU_DISPLAY_GAMMA_RAMP_SIZE, 0);
}

void op_cmd_apply_display_gamma(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination, s_gpu_buffer *ramp,
                                uint32_t ramp_offset)
{
    s_gles *g = self_of(gpu);
    if (g->fast_present >= 2u && g->window_surface != EGL_NO_SURFACE) {
        g->pending_gamma.source = image_of(source);
        g->pending_gamma.destination = image_of(destination);
        g->pending_gamma.ramp = buffer_of(ramp);
        g->pending_gamma.ramp_offset = ramp_offset;
        g->pending_gamma.valid = true;
        return;
    }
    helper_pass(g, k_helper_gamma, image_of(source), image_of(destination), 15u, buffer_of(ramp),
                ramp_offset, GPU_DISPLAY_GAMMA_RAMP_SIZE, 0);
}

uint32_t op_cmd_scale_image_rect(s_gpu_backend *gpu, s_gpu_image *source, s_gpu_image *destination,
                                 s_gpu_buffer *parameters, uint32_t parameters_offset, uint32_t, uint32_t)
{
    return helper_pass(self_of(gpu), k_helper_scale, image_of(source), image_of(destination), 15u,
                       buffer_of(parameters), parameters_offset, GPU_SCALE_IMAGE_PARAMETERS_SIZE, 0);
}

// ---- operations: occlusion queries ----
// GLES counts no samples: a query says whether any passed (GL_ANY_SAMPLES_PASSED_CONSERVATIVE), reported as one.

int op_occlusion_begin(s_gpu_backend *gpu, uint32_t *out_serial, uint32_t *out_record)
{
    s_gles *g = self_of(gpu);
    if (!cmd_enter(g) || !g->recording || g->occlusion_active)
        return 0;
    s_frame &frame = g->frames[g->frame_slot];
    if (frame.query_count >= k_occlusion_records)
        return 0;
    GLuint &query = frame.queries[frame.query_count];
    if (query == 0)
        g_gl.glGenQueries(1, &query);
    g_gl.glBeginQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE, query);
    if (tracing(g))
        log_text("trace occlusion query %u begins\n", frame.query_count);
    g->occlusion_active = 1;
    *out_serial = frame.serial;
    *out_record = frame.query_count++;
    return 1;
}

void op_occlusion_end(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (!g->occlusion_active || !cmd_enter(g))
        return;
    g_gl.glEndQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE);
    g->occlusion_active = 0;
}

// An occlusion query's result into its slot (op_occlusion_result). Not ready: no flush, its frame was flushed when it
// ended (a flush now would split this frame's pass).
struct s_query_read {
    GLuint query;
    uint64_t *slot;
    uint64_t tag;
};

void run_query_read(void *p)
{
    const s_query_read &r = *(const s_query_read *)p;
    GLuint available = 0, passed = 0;
    g_gl.glGetQueryObjectuiv(r.query, GL_QUERY_RESULT_AVAILABLE, &available);
    if (available)
        g_gl.glGetQueryObjectuiv(r.query, GL_QUERY_RESULT, &passed);
    __atomic_store_n(r.slot, r.tag | (available ? (passed ? 3u : 2u) : 0u), __ATOMIC_RELEASE);
}

int op_occlusion_result(s_gpu_backend *gpu, uint32_t serial, uint32_t record, uint64_t *out_samples)
{
    s_gles *g = self_of(gpu);
    *out_samples = 0;
    s_frame &frame = g->frames[serial % g->frames_in_flight];
    if (frame.serial != serial || record >= frame.query_count || frame.queries[record] == 0)
        return 1; // too old to know
    if (!on_cmd_thread(g))
        return 0; // queries are the recording context's
    if (g->recording && serial == g->frame_serial)
        return 0;
    // read where the context is (HALO3_GLES_THREAD: by the GL thread, known at a later call; else here, now)
    uint64_t *const slot = &frame.query_results[record];
    const uint64_t tag = (uint64_t)serial << 8;
    uint64_t value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    const auto known = [&] { return (value & ~(uint64_t)0xff) == tag && (value & 0xff) >= 2u; };
    if (!known() && value != (tag | 1u)) {
        __atomic_store_n(slot, tag | 1u, __ATOMIC_RELAXED);
        const s_query_read read = { frame.queries[record], slot, tag };
        gles_thread_post(run_query_read, &read, sizeof(read));
        value = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    }
    if (!known())
        return 0;
    *out_samples = (value & 0xff) == 3u ? 1u : 0u;
    return 1;
}

// ---- operations: presentation ----

gpu_result op_surface_create(s_gpu_backend *gpu, uint32_t window_system, void *, uintptr_t window)
{
    s_gles *g = self_of(gpu);
    if (window_system == k_gpu_window_system_none || window_system == k_gpu_window_system_headless || window == 0)
        return k_gpu_unsupported;
    if (g->window_surface != EGL_NO_SURFACE)
        return k_gpu_ok;
    g->window_surface = g_gl.eglCreateWindowSurface(g->display, g->config, (EGLNativeWindowType)window, 0);
    if (g->window_surface == EGL_NO_SURFACE) {
        log_text("eglCreateWindowSurface failed (0x%x)\n", g_gl.eglGetError());
        return k_gpu_surface_lost;
    }
    g->window_system = window_system;
    return k_gpu_ok;
}

void op_surface_destroy(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (g->window_surface == EGL_NO_SURFACE)
        return;
    if (g->window_context != EGL_NO_CONTEXT && t_context.context == g->window_context)
        g_gl.eglMakeCurrent(g->display, t_context.surface, t_context.surface, t_context.context);
    g_gl.eglDestroySurface(g->display, g->window_surface);
    g->window_surface = EGL_NO_SURFACE;
    g->window_context = EGL_NO_CONTEXT;
}

gpu_result op_swapchain_create(s_gpu_backend *gpu, uint32_t width, uint32_t height, uint32_t vsync)
{
    s_gles *g = self_of(gpu);
    if (g->window_surface == EGL_NO_SURFACE)
        return k_gpu_surface_lost;
    g->swapchain_width = width;
    g->swapchain_height = height;
    // (asked once here: the swapchain follows the back buffer, not the window, and under the GL thread a query in the
    // present would wait for it every frame)
    if (!g_gl.eglQuerySurface(g->display, g->window_surface, EGL_WIDTH, &g->surface_width) ||
        !g_gl.eglQuerySurface(g->display, g->window_surface, EGL_HEIGHT, &g->surface_height) || g->surface_width <= 0 ||
        g->surface_height <= 0) {
        g->surface_width = (EGLint)width;
        g->surface_height = (EGLint)height;
    }
    g->swap_interval = vsync ? 1u : 0u;
    g->window_context = EGL_NO_CONTEXT; // made current (and its interval set) by the next blit
    return k_gpu_ok;
}

void op_swapchain_destroy(s_gpu_backend *) {}

gpu_result op_swapchain_acquire(s_gpu_backend *gpu, uint32_t *out_image_index)
{
    if (out_image_index != 0)
        *out_image_index = 0;
    return self_of(gpu)->window_surface != EGL_NO_SURFACE ? k_gpu_ok : k_gpu_surface_lost;
}

void op_cmd_blit_to_swapchain(s_gpu_backend *gpu, s_gpu_render_target *target)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "present: blit to the window");
    s_render_target *t = (s_render_target *)target;
    if (!cmd_enter(g) || g->window_surface == EGL_NO_SURFACE || t == 0)
        return;
    if (g->window_context != t_context.context) {
        if (!g_gl.eglMakeCurrent(g->display, g->window_surface, g->window_surface, t_context.context)) {
            LOG_ONCE("the window surface cannot be made current on the recording thread (0x%x)\n", g_gl.eglGetError());
            return;
        }
        g_gl.eglSwapInterval(g->display, (EGLint)g->swap_interval);
        g->window_context = t_context.context;
    }
    EGLint sw = g->surface_width, sh = g->surface_height;
    if (!gles_thread_deferred()) { // (queued: the size asked at the swapchain's creation; a query would wait)
        g_gl.eglQuerySurface(g->display, g->window_surface, EGL_WIDTH, &sw);
        g_gl.eglQuerySurface(g->display, g->window_surface, EGL_HEIGHT, &sh);
    }
    label_bind('P', 0, (uint32_t)sw, (uint32_t)sh);
    bind_draw_framebuffer(g, 0);
    g->shadow.valid = false;
    g_gl.glDisable(GL_SCISSOR_TEST);
    g_gl.glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    g_gl.glViewport(0, 0, sw, sh);
    const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    g_gl.glClearBufferfv(GL_COLOR, 0, black);
    // letterboxed, aspect kept; the image's row 0 (its top) goes to the window's top, GL's last row
    int32_t w = sw, h = (int32_t)((int64_t)sw * t->height / (t->width != 0 ? t->width : 1u));
    if (h > sh) {
        h = sh;
        w = (int32_t)((int64_t)sh * t->width / (t->height != 0 ? t->height : 1u));
    }
    const int32_t x0 = (sw - w) / 2, y0 = (sh - h) / 2;
    if (g->fast_present != 0) {
        const bool fused = g->fast_present >= 2u && g->pending_gamma.valid && g->pending_gamma.destination == t->color;
        s_image *src = fused ? g->pending_gamma.source : t->color;
        const GLuint program = helper_program(g, fused ? k_helper_gamma_present : k_helper_present);
        if (program != 0 && src != 0 && ensure_storage(g, src)) {
            mark_read(g, src);
            g_gl.glViewport(x0, y0, w, h);
            g_gl.glDisable(GL_DEPTH_TEST);
            g_gl.glDisable(GL_STENCIL_TEST);
            g_gl.glDisable(GL_CULL_FACE);
            g_gl.glDisable(GL_POLYGON_OFFSET_FILL);
            g_gl.glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
            g_gl.glDisablei(GL_BLEND, 0);
            g_gl.glUseProgram(program);
            g->shadow.program = program;
            set_unit(g, 0);
            g_gl.glBindTexture(src->target, src->name);
            identity_swizzle(src);
            g_gl.glBindSampler(0, g->present_sampler);
            g->shadow.texture[0] = 0;
            g->shadow.last_tex_group = 0;
            g->shadow.sampler[0] = g->present_sampler;
            if (fused && g->pending_gamma.ramp != 0) {
                g_gl.glBindBufferRange(GL_UNIFORM_BUFFER, 0, g->pending_gamma.ramp->name,
                                       g->pending_gamma.ramp_offset, GPU_DISPLAY_GAMMA_RAMP_SIZE);
                g->shadow.ubo[0] = 0;
            }
            g_gl.glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
            return;
        }
        if (fused)
            flush_pending_gamma(g);
    }
    bind_scratch(g, GL_READ_FRAMEBUFFER, t->color, 0, 0);
    g_gl.glBlitFramebuffer(0, 0, (GLint)t->width, (GLint)t->height, x0, y0 + h, x0 + w, y0, GL_COLOR_BUFFER_BIT,
                           GL_LINEAR);
}

gpu_result op_swapchain_present(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    s_profile_scope profile(g, "present: swap");
    if (g->window_surface == EGL_NO_SURFACE)
        return k_gpu_surface_lost;
    if (g->window_context != t_context.context || t_context.gpu != g)
        return k_gpu_ok; // nothing was blitted on this thread
    if (!g_gl.eglSwapBuffers(g->display, g->window_surface)) {
        LOG_ONCE("eglSwapBuffers failed (0x%x)\n", g_gl.eglGetError());
        return k_gpu_surface_lost;
    }
    return k_gpu_ok;
}

const s_gpu_backend_ops k_ops = {
    op_destroy,
    op_wait_idle,
    op_get_pipeline_cache,
    op_pipelines_created,
    op_frame_index,
    op_view_epoch,
    op_get_stats,
    op_rendering,
    op_occlusion_active,
    op_set_checkpoint_describe,
    op_format_storage,
    op_format_blendable_filterable,
    op_buffer_create,
    op_buffer_destroy,
    op_buffer_retire,
    op_buffer_mapped,
    op_buffer_invalidate,
    op_buffer_download,
    op_buffer_upload,
    op_buffer_device_address,
    op_image_create,
    op_image_destroy,
    op_image_retire,
    op_image_get_desc,
    op_image_view,
    op_image_sampled_view,
    op_image_array_view,
    op_image_swizzled_view,
    op_image_upload,
    op_sampler_create,
    op_sampler_destroy,
    op_pack_shader_module,
    op_pack_xenos_module,
    op_pack_release,
    op_pack_graphics_pipeline,
    op_pack_compute_pipeline,
    op_xenos_layout,
    op_graphics_pipeline_create_stages,
    op_compute_pipeline_create_handle,
    op_pipeline_adopt,
    op_pipeline_destroy,
    op_pipeline_bind_layout,
    op_pipeline_vertex_streams,
    op_pipeline_library_vertex_input,
    op_pipeline_library_pre_rasterization,
    op_pipeline_library_fragment_shader,
    op_pipeline_library_fragment_output,
    op_pipeline_library_destroy,
    op_pipeline_link,
    op_pipeline_link_handle,
    op_pipeline_replace,
    op_graphics_state_static_key,
    op_bind_group_allocate,
    op_bind_group_free,
    op_bind_groups_reset_cached,
    op_bind_write_buffer,
    op_bind_write_image,
    op_bind_write_sampler,
    op_bind_write_textures,
    op_frame_begin,
    op_frame_end,
    op_frame_wait,
    op_render_target_create,
    op_render_target_destroy,
    op_render_target_get_info,
    op_render_target_color_image,
    op_render_target_read,
    op_cmd_begin_rendering,
    op_cmd_end_rendering,
    op_cmd_clear_attachments,
    op_cmd_copy_image,
    op_cmd_copy_depth,
    op_cmd_copy_rects,
    op_cmd_set_viewport,
    op_cmd_set_scissor,
    op_cmd_bind_pipeline,
    op_cmd_bind_group,
    op_cmd_bind_group_pair,
    op_cmd_bind_vertex_buffer,
    op_cmd_bind_index_buffer,
    op_cmd_xenos_bind_memory,
    op_cmd_draw,
    op_cmd_draw_indexed,
    op_cmd_dispatch,
    op_cmd_memory_barrier,
    op_cmd_copy_buffer,
    op_cmd_copy_buffer_to_image,
    op_cmd_copy_image_to_buffer,
    op_cmd_readback,
    op_cmd_checkpoint,
    op_cmd_reinterpret_7e3,
    op_cmd_convert_pwl,
    op_cmd_downscale_image,
    op_cmd_pack_depth_stencil,
    op_cmd_apply_display_gamma,
    op_cmd_scale_image_rect,
    op_occlusion_begin,
    op_occlusion_end,
    op_occlusion_result,
    op_surface_create,
    op_surface_destroy,
    op_swapchain_create,
    op_swapchain_destroy,
    op_swapchain_acquire,
    op_cmd_blit_to_swapchain,
    op_swapchain_present,
};
static_assert(sizeof(k_ops) == 106 * sizeof(void *), "every operation of s_gpu_backend_ops");

void op_destroy(s_gpu_backend *gpu)
{
    s_gles *g = self_of(gpu);
    if (gl_enter(g)) {
        g_gl.glFinish();
        for (uint32_t i = 0; i < g->frames_in_flight; i++) {
            wait_fence(g, g->frames[i]);
            for (s_group *group = g->frames[i].groups; group != 0;) {
                s_group *next = group->next;
                free(group);
                group = next;
            }
        }
        g->completed_serial = g->frame_serial + 2u;
        stop_conversions(g);
        collect_retired(g);
        stop_compiles(g);
        for (s_program *p = g->programs; p != 0;) {
            s_program *next = p->next;
            free_program(p);
            p = next;
        }
        for (uint32_t i = 0; i < k_units; i++)
            if (g->measured[i].name != 0)
                g_gl.glDeleteTextures(1, &g->measured[i].name);
        if (g->helper_sampler != 0)
            g_gl.glDeleteSamplers(1, &g->helper_sampler);
        if (g->present_sampler != 0)
            g_gl.glDeleteSamplers(1, &g->present_sampler);
    }
    op_surface_destroy(gpu);
    for (s_group *group = g->free_groups; group != 0;) {
        s_group *next = group->next;
        free(group);
        group = next;
    }
    for (uint32_t i = 0; i < g->cached_groups.count; i++)
        free(g->cached_groups.items[i]);
    g->cached_groups.release();
    g->retired.release();
    g->dead_images.release();
    for (uint32_t i = 0; i < g->kept.count; i++)
        g_gl.glDeleteTextures(1, &g->kept.items[i].name);
    g->kept.release();
    g_gl.eglMakeCurrent(g->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    t_context.gpu = 0;
    t_context.context = EGL_NO_CONTEXT;
    for (uint32_t i = 0; i < g->contexts.count; i++)
        g_gl.eglDestroyContext(g->display, g->contexts.items[i]);
    for (uint32_t i = 0; i < g->context_surfaces.count; i++)
        if (g->context_surfaces.items[i] != EGL_NO_SURFACE)
            g_gl.eglDestroySurface(g->display, g->context_surfaces.items[i]);
    g->contexts.release();
    g->context_surfaces.release();
    free(g->modules);
    free(g->single_pass);
    free(g->held);
    if (g->program_list != 0)
        fclose(g->program_list);
    g->listed.release();
    pthread_mutex_destroy(&g->lock);
    free(g);
}

// ---- creation ----

bool has_extension(const char *list, const char *name)
{
    if (list == 0)
        return false;
    const size_t n = strlen(name);
    for (const char *p = strstr(list, name); p != 0; p = strstr(p + 1, name))
        if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
            return true;
    return false;
}

bool gl_has_extension(const char *name)
{
    GLint count = 0;
    g_gl.glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; i++) {
        const char *e = (const char *)g_gl.glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (e != 0 && strcmp(e, name) == 0)
            return true;
    }
    return false;
}

EGLDisplay open_display(uint32_t window_system)
{
    const char *client = g_gl.eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    const bool headless = window_system == k_gpu_window_system_none || window_system == k_gpu_window_system_headless;
    if (headless && g_gl.eglGetPlatformDisplayEXT != 0 && has_extension(client, "EGL_MESA_platform_surfaceless")) {
        EGLDisplay d = g_gl.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, 0);
        if (d != EGL_NO_DISPLAY)
            return d;
    }
    return g_gl.eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

bool choose_config(s_gles *g, bool window)
{
    const EGLint types[] = { window ? EGL_WINDOW_BIT | EGL_PBUFFER_BIT : EGL_PBUFFER_BIT, window ? EGL_WINDOW_BIT : 0,
                             0 };
    for (EGLint type : types) {
        const EGLint with_type[] = { EGL_SURFACE_TYPE, type, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8,
                                     EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
        const EGLint without_type[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                        EGL_BLUE_SIZE, 8, EGL_NONE };
        EGLint n = 0;
        if (g_gl.eglChooseConfig(g->display, type != 0 ? with_type : without_type, &g->config, 1, &n) && n > 0)
            return true;
    }
    return false;
}

// HALO3_GLES_DRIVER_NICE (nice value; 0: leave it): libmali's job-submission thread (mali-cmar-backe: it resolves the
// dependencies between queued passes and submits their jobs to the kernel) at a higher priority. In combat all four
// cores are ~88% busy and it waited for a core as long as it ran, while the GPU idled with passes queued (batch77-78).
// Its threads exist once a context is current. Needs root (or CAP_SYS_NICE) for a negative value.
void renice_driver_threads()
{
    const char *value = getenv("HALO3_GLES_DRIVER_NICE");
    const int nice = value != 0 ? (int)strtol(value, 0, 10) : 0;
    if (nice == 0)
        return;
    DIR *dir = opendir("/proc/self/task");
    if (dir == 0)
        return;
    uint32_t done = 0;
    while (const struct dirent *entry = readdir(dir)) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
            continue;
        char path[64], name[32] = {};
        snprintf(path, sizeof(path), "/proc/self/task/%s/comm", entry->d_name);
        FILE *file = fopen(path, "r");
        if (file == 0)
            continue;
        const bool driver = fgets(name, sizeof(name), file) != 0 && strncmp(name, "mali-cmar-backe", 15) == 0;
        fclose(file);
        if (driver && setpriority(PRIO_PROCESS, (id_t)strtoul(entry->d_name, 0, 10), nice) == 0)
            done++;
    }
    closedir(dir);
    log_text("HALO3_GLES_DRIVER_NICE: %u driver thread(s) at nice %d\n", done, nice);
}

} // namespace

extern "C" gpu_result gles_gpu_backend_create(const s_gpu_backend_create_info *info, s_gpu_backend **out_backend)
{
    *out_backend = 0;
    const char *missing = 0;
    if (!gles_load(&missing)) {
        port_write_error("gles: OpenGL ES is not available (");
        port_write_error(missing != 0 ? missing : "?");
        port_write_error(")\n");
        return k_gpu_unsupported;
    }
    s_gles *g = (s_gles *)calloc(1, sizeof(s_gles));
    if (g == 0)
        return k_gpu_out_of_memory;
    // HALO3_GLES_THREAD (default 1; 0: off): combat frames 57-60 -> ~50 ms median, frames under 15 fps 16-19% -> 5%
    if (env_flag("HALO3_GLES_THREAD", true)) {
        g->gl_thread = gles_thread_enable(env_flag("HALO3_GLES_THREAD_TIMING", false));
        log_text(g->gl_thread ? "GL thread: the recording thread's GL calls are queued\n"
                              : "GL thread: cannot start (no memory for its queue)\n");
    }
    pthread_mutex_init(&g->lock, 0);
    pthread_mutex_init(&g->pack_lock, 0);
    pthread_mutex_init(&g->compile.lock, 0);
    pthread_cond_init(&g->compile.wake, 0);
    pthread_cond_init(&g->compile.stopped, 0);
    // A level load converts hundreds of MB of textures through short-lived buffers (the frontend's and the BC / ETC
    // conversions here). glibc raises its mmap threshold after each large free, so later buffers of that size come
    // from the arenas and stay there once freed: 350 MB of free arena memory killed the handheld's load. A fixed
    // threshold (which also stops the raising) gives large buffers back at once. HALO3_GLES_MALLOC=0: glibc's default.
    if (env_flag("HALO3_GLES_MALLOC", true)) {
        mallopt(M_MMAP_THRESHOLD, 128 * 1024);
        mallopt(M_TRIM_THRESHOLD, 512 * 1024);
    }
    g->generation = ++g_generation;
    const bool window = info->window_system != k_gpu_window_system_none &&
                        info->window_system != k_gpu_window_system_headless;
    g->display = open_display(info->window_system);
    EGLint major = 0, minor = 0;
    if (g->display == EGL_NO_DISPLAY || !g_gl.eglInitialize(g->display, &major, &minor)) {
        log_text("no EGL display (0x%x)\n", g_gl.eglGetError());
        free(g);
        return k_gpu_unsupported;
    }
    g_gl.eglBindAPI(EGL_OPENGL_ES_API);
    if (!choose_config(g, window)) {
        log_text("no OpenGL ES 3 EGL config (0x%x)\n", g_gl.eglGetError());
        free(g);
        return k_gpu_unsupported;
    }
    g->surfaceless = has_extension(g_gl.eglQueryString(g->display, EGL_EXTENSIONS), "EGL_KHR_surfaceless_context");
    g->share_context = create_context(g, EGL_NO_CONTEXT);
    if (g->share_context == EGL_NO_CONTEXT) {
        log_text("no OpenGL ES 3.2 context (0x%x)\n", g_gl.eglGetError());
        free(g);
        return k_gpu_unsupported;
    }
    EGLSurface surface = EGL_NO_SURFACE;
    if (!g->surfaceless) {
        const EGLint size[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
        surface = g_gl.eglCreatePbufferSurface(g->display, g->config, size);
    }
    if (!g_gl.eglMakeCurrent(g->display, surface, surface, g->share_context)) {
        log_text("eglMakeCurrent failed (0x%x)\n", g_gl.eglGetError());
        g_gl.eglDestroyContext(g->display, g->share_context);
        free(g);
        return k_gpu_unsupported;
    }
    *g->contexts.push() = g->share_context;
    *g->context_surfaces.push() = surface;
    t_context.gpu = g;
    t_context.generation = g->generation;
    t_context.context = g->share_context;
    t_context.surface = surface;
    context_setup();
    renice_driver_threads();

    g->norm16 = gl_has_extension("GL_EXT_texture_norm16") && getenv("HALO3_GLES_NO_NORM16") == 0;
    g->buffer_storage = g_gl.glBufferStorageEXT != 0;
    g->bgra_read = gl_has_extension("GL_EXT_read_format_bgra");
    g->anisotropy = gl_has_extension("GL_EXT_texture_filter_anisotropic");
    if (g->anisotropy)
        g_gl.glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &g->max_anisotropy);
    if (!g->buffer_storage) {
        log_text("GL_EXT_buffer_storage is missing (persistent mappings)\n");
        op_destroy(&g->base);
        return k_gpu_unsupported;
    }
    g->spirv_test = getenv("HALO3_GLES_SPIRV") != 0 && getenv("HALO3_GLES_SPIRV")[0] == '1';
    if (const char *trace = getenv("HALO3_GLES_TRACE"))
        g->trace_frame = (uint32_t)strtoul(trace, 0, 10);
    g->trace_every = env_uint("HALO3_GLES_TRACE_EVERY", 0);
    g->stall_frame = env_uint("HALO3_GLES_STALL_FRAME", 0);
    for (const char *c = getenv("HALO3_GLES_SKIP_PASSES"); c != 0 && *c != 0;) { // "1,2": the passes' draws skipped
        char *end = 0;
        const unsigned long pass = strtoul(c, &end, 10);
        if (end == c) {
            c++;
            continue;
        }
        if (pass < 32)
            g->skip_passes |= 1u << pass;
        c = end;
    }
    if (const char *dump = getenv("HALO3_GLES_DUMP_SOURCES"))
        snprintf(g->dump_sources, sizeof(g->dump_sources), "%s", dump);
    if (const char *max = getenv("HALO3_GLES_TEXTURE_MAX")) {
        if (strcmp(max, "auto256") == 0)
            g->texture_max_auto = 2;
        else if (strcmp(max, "auto") == 0)
            g->texture_max_auto = 1;
        else
            g->texture_max = (uint32_t)strtoul(max, 0, 10);
    }
    g->texture_auto_mb = env_uint("HALO3_GLES_TEXTURE_AUTO_MB", 100);
    g->bc1_565 = env_flag("HALO3_GLES_BC1_565", true);
    g->etc2 = env_flag("HALO3_GLES_ETC2", true);
    if (const char *stats = getenv("HALO3_FRAME_STATS"))
        g->memory_report = (uint32_t)strtoul(stats, 0, 10) * 5u;

    s_gpu_caps &caps = g->base.caps;
    caps.kind = k_gpu_backend_gles;
    caps.name = "gles";
    caps.api_name = "OpenGL ES";
    caps.api_major = 3;
    caps.api_minor = 2;
    snprintf(caps.device_name, sizeof(caps.device_name), "%s", (const char *)g_gl.glGetString(GL_RENDERER));
    caps.shader_module_format = g->spirv_test ? SHADER_PACK_MODULE_FORMAT_SPIRV : SHADER_PACK_MODULE_FORMAT_GLSL;
    caps.pipeline_cache_file = "program_cache_gles.bin";
    g->frames_in_flight = info->frames_in_flight != 0 ? info->frames_in_flight : 2u;
    // HALO3_FRAMES_IN_FLIGHT (2..4, as the Vulkan backend's): frames recorded ahead of the GPU. The bloom chain makes
    // the Mali wait on the CPU once a frame; a frame more queued keeps the GPU fed meanwhile (the 16% idle).
    if (const uint32_t frames = env_uint("HALO3_FRAMES_IN_FLIGHT", 0); frames >= 2 && frames <= GPU_FRAMES_MAX)
        g->frames_in_flight = frames;
    if (g->frames_in_flight > GPU_FRAMES_MAX)
        g->frames_in_flight = GPU_FRAMES_MAX;
    caps.frames_in_flight = g->frames_in_flight;
    GLint alignment = 16;
    g_gl.glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &alignment);
    caps.uniform_offset_alignment = alignment > 16 ? (uint32_t)alignment : 16u;
    caps.depth_stencil_format = k_gpu_format_d32_sfloat_s8_uint;
    if (env_flag("HALO3_GLES_DEPTH24", false))
        caps.depth_stencil_format = k_gpu_format_d24_unorm_s8_uint;
    caps.buffer_device_address = 0;
    caps.vertex_id_excludes_base_vertex = 0; // gl_VertexID includes the base vertex, as Vulkan's VertexIndex
    caps.point_sprites = 1;                  // GL_POINTS with gl_PointSize
    caps.triangle_fans = 1;
    caps.clip_distance = 1;                  // the GLSL emitter's own: an interpolated distance and a discard
    caps.geometry = 1;                       // GLES 3.2: the pack's rectangle-list geometry shaders
    caps.tessellation = 0;
    caps.full_draw_index = 1;
    caps.sampler_mirror_clamp_to_edge = 0;
    caps.pipeline_library = 0;
    caps.max_stage_samplers = k_group_samplers;
    caps.max_stage_sampled_images = k_group_images;
    caps.max_stage_uniform_buffers = XE_BINDING_VERTEX_FETCH + 1;
    caps.max_dynamic_uniform_buffers = XE_BINDING_VERTEX_FETCH + 1;
    caps.max_bind_groups = 2;
    g->base.ops = &k_ops;
    g->base.frame_index_ptr = &g->frame_slot;
    g->base.rendering_ptr = &g->rendering;
    g->base.rendering_width_ptr = &g->rendering_width;
    g->base.rendering_height_ptr = &g->rendering_height;

    GLint texels = 65536;
    g_gl.glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &texels);
    g->max_texture_buffer_bytes = (uint32_t)(texels > 0 && texels < (1 << 28) ? texels : 1 << 28) * 4u;
    g->log_links = env_flag("HALO3_GLES_LOG_LINKS", false);
    g->async_compile = env_flag("HALO3_GLES_ASYNC_COMPILE", true);
    g->single_level_max = env_uint("HALO3_GLES_SINGLE_LEVEL_MAX", 512);
    g->keep_converted_bytes = (uint64_t)env_uint("HALO3_GLES_KEEP_CONVERTED", 8) << 20;
    g->async_convert = env_flag("HALO3_GLES_ASYNC_CONVERT", true);
    pthread_mutex_init(&g->convert_lock, 0);
    pthread_cond_init(&g->convert_wake, 0);
    pthread_cond_init(&g->convert_done, 0);
    g->async_levels = env_flag("HALO3_GLES_ASYNC_LEVELS", true);
    g->test_recompile = env_uint("HALO3_GLES_TEST_RECOMPILE", 0);
    if (const char *experiment = getenv("HALO3_GLES_EXPERIMENT")) {
        static const char *const k_names[] = { "", "discard", "tiny", "noncoherent", "flatfs", "mediump", "occlusion",
                                               "noalbedo", "flatlight", "skipdraws" };
        for (uint32_t i = 1; i < sizeof(k_names) / sizeof(k_names[0]); i++)
            if (strcmp(experiment, k_names[i]) == 0)
                g->experiment = i;
    }
    if (const char *rule = getenv("HALO3_GLES_ZERO_RULE"))
        g->zero_rule = strcmp(rule, "off") == 0         ? k_zero_rule_off
                       : strcmp(rule, "min") == 0       ? k_zero_rule_min
                       : strcmp(rule, "materials") == 0 ? k_zero_rule_materials
                                                        : 0u;
    g->mediump = env_flag("HALO3_GLES_MEDIUMP", g->experiment == k_experiment_mediump);
    const char *mediump = getenv("HALO3_GLES_MEDIUMP");
    g->mediump_materials = mediump != 0 && strcmp(mediump, "materials") == 0;
    g->mediump_varyings = env_flag("HALO3_GLES_MEDIUMP_VARYINGS", false);
    g->handheld_albedo = env_flag("HALO3_GLES_HANDHELD_ALBEDO", false); // (needs the material list, as mode 2)
    g->handheld_equal = env_flag("HALO3_GLES_HANDHELD_EQUAL", false);
    // (the foliage: if its albedo and lighting vertex shaders give identical depths, its lighting shades only the
    // needles the albedo pass wrote, not whole cards, and repaints no cut-out)
    load_module_list("HALO3_GLES_HANDHELD_EQUAL_LIST", g->equal_vs_modules);
    load_module_list("HALO3_GLES_HANDHELD_PRT_LIST", g->prt_modules);
    // (light volumes 702, beams 726: their memexport updates, small enough to compile alone; the particles' are not)
    load_module_list("HALO3_GLES_COMPUTE_LIST", g->compute_modules);
    g->handheld_alpha = env_flag("HALO3_GLES_HANDHELD_ALPHA", false);
    g->post_guard = env_flag("HALO3_GLES_POST_GUARD", true);
    g->scene_most = env_uint("HALO3_GLES_SCENE_SCALE", 100);
    if (g->scene_most < 40 || g->scene_most > 100)
        g->scene_most = 100;
    g->scene_least = env_uint("HALO3_GLES_SCENE_LEAST", g->scene_most);
    if (g->scene_least < 40 || g->scene_least > g->scene_most)
        g->scene_least = g->scene_most;
    g->scene_scale = g->scene_most;
    g->scene_patience = 30;
    // the material templates' modules: the zero rule's and both mediump settings, and the handheld lighting's mode 2
    // (handheld_eligible); loaded whenever given
    const bool materials_listed = load_module_list("HALO3_GLES_ZERO_OFF_LIST", g->zero_off_modules);
    if ((g->zero_rule == k_zero_rule_materials || g->mediump_materials || g->mediump_varyings) && !materials_listed) {
        log_text("materials settings need HALO3_GLES_ZERO_OFF_LIST (a module list): zero rule min, mediump off\n");
        if (g->zero_rule == k_zero_rule_materials)
            g->zero_rule = k_zero_rule_min;
        if (g->mediump_materials)
            g->mediump = false;
        g->mediump_varyings = false;
    }
    load_module_list("HALO3_GLES_HIGHP_LIST", g->highp_modules);
    load_module_list("HALO3_GLES_STATIC_FOLIAGE", g->static_foliage_modules);
    g->vertex_spec = env_flag("HALO3_GLES_VERTEX_SPEC", false);
    g->rename = env_flag("HALO3_GLES_RENAME", false);
    g->rename_targets = env_flag("HALO3_GLES_RENAME_TARGETS", false);
    g->no_bloom = env_flag("HALO3_GLES_NO_BLOOM", false);
    g->bloom_every = env_uint("HALO3_GLES_BLOOM_EVERY", 1);
    g->copy_texsub = env_uint("HALO3_GLES_COPY_TEXSUB", 0);
    g->skip_normal_copy = env_flag("HALO3_GLES_SKIP_NORMAL_COPY", false);
    g->skip_depth_copy = env_flag("HALO3_GLES_SKIP_DEPTH_COPY", false);
    g->fast_binds = env_flag("HALO3_GLES_FAST_BINDS", false);
    g->fast_present = env_uint("HALO3_GLES_FAST_PRESENT", 0);
    g->skip_helpers = env_uint("HALO3_GLES_SKIP_HELPERS", 0);
    if (const char *list = getenv("HALO3_GLES_SKIP_COPY_TO")) {
        for (uint32_t i = 0; i < 8 && *list != 0; i++) {
            char *end = 0;
            g->skip_copy_to[i] = strtoull(list, &end, 10);
            list = *end == ',' ? end + 1 : end;
        }
    }
    g->copy_invalidate = env_flag("HALO3_GLES_COPY_INVALIDATE", true);
    g->bilinear = env_flag("HALO3_GLES_BILINEAR", false);
    g->no_compute = env_flag("HALO3_GLES_NO_COMPUTE", false);
    g->no_albedo = env_flag("HALO3_GLES_NOALBEDO", g->experiment == k_experiment_noalbedo); // (combines with others)
    const uint32_t handheld = env_uint("HALO3_GLES_HANDHELD_LIGHTING", 0);
    g->handheld_lighting = handheld < 2 ? handheld : 2u;
    g->handheld_lightmap = env_uint("HALO3_GLES_HANDHELD_LM", 13) == 12 ? 12u : 13u;
    // (x the exposure since revision 11, as the lighting shaders end: at the jungle's 2.9, 0.17 is the flat 0.5 it
    // had before; 0.28 ~ Y00 = 1 / (2 sqrt(pi)))
    g->handheld_sh_scale = env_float("HALO3_GLES_HANDHELD_SH_SCALE", 0.28f);
    g->handheld_ambient = env_float("HALO3_GLES_HANDHELD_AMBIENT", 0.17f);
    g->handheld_env = env_float("HALO3_GLES_HANDHELD_ENV", 0.0f);
    g->handheld_probe = env_float("HALO3_GLES_HANDHELD_PROBE", 0.0f);
    g->handheld_keep_env = env_flag("HALO3_GLES_HANDHELD_KEEP_ENV", false);
    g->handheld_keep_flat = env_uint("HALO3_GLES_HANDHELD_KEEP_FLAT", 16);
    g->handheld_relief = env_float("HALO3_GLES_HANDHELD_RELIEF", 0.5f);
    g->handheld_floor = env_float("HALO3_GLES_HANDHELD_FLOOR", 0.0f);
    g->handheld_spec = env_float("HALO3_GLES_HANDHELD_SPEC", 0.0f);
    g->handheld_opt =env_flag("HALO3_GLES_HANDHELD_OPT", false);
    g->mesh_normals = env_uint("HALO3_GLES_MESH_NORMALS", g->handheld_opt ? 3u : 0u);
    g->foliage_material = env_flag("HALO3_GLES_FOLIAGE_MATERIAL", g->handheld_opt);
    g->handheld_fog = env_flag("HALO3_GLES_HANDHELD_FOG", false);
    g->handheld_bump = env_flag("HALO3_GLES_HANDHELD_BUMP", false);
    g->handheld_lm_sh = env_flag("HALO3_GLES_HANDHELD_LM_SH", false);
    if (g->handheld_bump) {
        g->handheld_albedo = false;
        g->skip_normal_copy = false;
    }
    g->no_vfetch_bounds = env_flag("HALO3_GLES_NO_VFETCH_BOUNDS", false);
    g->native_attrs = env_flag("HALO3_GLES_NATIVE_ATTRS", g->handheld_opt);
    g->handheld_water = env_flag("HALO3_GLES_HANDHELD_WATER", false);
    g->handheld_particle = env_flag("HALO3_GLES_HANDHELD_PARTICLE", env_uint("HALO3_PARTICLES", 0) == 2u);
    g->early_alpha = env_flag("HALO3_GLES_EARLY_ALPHA", false);
    g->early_alpha_mrt = env_flag("HALO3_GLES_EARLY_ALPHA_MRT", g->handheld_opt);
    g->no_trans_lights = env_flag("HALO3_GLES_NO_TRANS_LIGHTS", false);
    g->no_shader_degamma = env_uint("HALO3_GLES_NO_SHADER_DEGAMMA", 0);
    g->albedo_trim_varyings = env_flag("HALO3_GLES_ALBEDO_TRIM_VARYINGS", false);
    // HALO3_GLES_SINGLE_PASS 1: the albedo shaders without a discard (merged, an alpha-tested one shades every layer
    // of foliage with late depth: slower in The Covenant); 2: all. It needs HANDHELD_ALPHA (else an alpha-tested
    // mesh's lighting repaints its cut-outs over merged meshes, with no albedo there: black), so turns it on.
    const uint32_t single_pass = env_uint("HALO3_GLES_SINGLE_PASS", 0);
    if (single_pass != 0 && g->handheld_lighting != 0 &&
        (g->single_pass = (s_single_pass *)calloc(1, sizeof(s_single_pass))) != 0) {
        g->single_pass->discarding = single_pass >= 2;
        g->single_pass->only = env_uint("HALO3_GLES_SINGLE_PASS_ONLY", 0);
        g->handheld_alpha = true;
    }
    const uint32_t sort = env_uint("HALO3_GLES_SORT", 0);
    if (sort != 0 && g->single_pass == 0 && (g->held = (s_held_draws *)calloc(1, sizeof(s_held_draws))) != 0) {
        g->held->mode = sort;
        g->held->batch = 1;
    }
    if (const char *probe = getenv("HALO3_GLES_PROBE_PIXEL")) // (with HALO3_GLES_TRACE: op_cmd_draw_indexed)
        g->probe_pixel_set = sscanf(probe, "%d,%d", &g->probe_pixel[0], &g->probe_pixel[1]) == 2;
    if (g->experiment == k_experiment_occlusion && (g->occlusion = (s_occlusion_stats *)calloc(1, sizeof(s_occlusion_stats))) != 0)
        g_gl.glGenQueries((GLsizei)k_occlusion_queries, g->occlusion->queries);
    snprintf(g->driver, sizeof(g->driver), "%s %s", (const char *)g_gl.glGetString(GL_RENDERER),
             (const char *)g_gl.glGetString(GL_VERSION));
    if (const char *dir = getenv("HALO3_GLES_PROGRAM_CACHE"))
        snprintf(g->cache_dir, sizeof(g->cache_dir), "%s", dir);
    else if (const char *data = getenv("HALO3_DATA"))
        snprintf(g->cache_dir, sizeof(g->cache_dir), "%s/gles_programs", data);
    if (g->cache_dir[0] != 0 && mkdir(g->cache_dir, 0755) != 0 && errno != EEXIST)
        g->cache_dir[0] = '\0';
    g->compile_min_mb = g->no_compute ? 128u : 320u;
    if (const char *mb = getenv("HALO3_GLES_COMPILE_MIN_MB"))
        g->compile_min_mb = (uint32_t)strtoul(mb, 0, 10);
    g->allocator_reports = env_flag("HALO3_GLES_MEMORY", false);
    if (const char *level = getenv("HALO3_GLES_PROFILE"))
        g->profile.level = (uint32_t)strtoul(level, 0, 10);
    if (const char *cycle = getenv("HALO3_GLES_SKIP_CYCLE")) {
        s_skip_cycle &skip = g->profile.skip;
        skip.set_count = 1;
        for (const char *c = cycle; *c != 0;) {
            if (*c == ';') {
                if (skip.set_count == k_skip_sets)
                    break;
                skip.set_count++;
                c++;
            } else if (*c >= '0' && *c <= '9') {
                char *end;
                const uint32_t module = (uint32_t)strtoul(c, &end, 10);
                uint32_t &count = skip.counts[skip.set_count - 1];
                if (count < k_skip_modules)
                    skip.modules[skip.set_count - 1][count++] = module;
                c = end;
            } else {
                c++;
            }
        }
        if (skip.set_count > 1)
            g->profile.level = 1; // (its report rotates the sets; one set is skipped all run, timed by frame stats)
    }
    g->profile.current = -1;
    g_gl.glGenSamplers(1, &g->helper_sampler);
    g_gl.glSamplerParameteri(g->helper_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    g_gl.glSamplerParameteri(g->helper_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g_gl.glSamplerParameteri(g->helper_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g_gl.glSamplerParameteri(g->helper_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g_gl.glGenSamplers(1, &g->present_sampler);
    g_gl.glSamplerParameteri(g->present_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    g_gl.glSamplerParameteri(g->present_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    g_gl.glSamplerParameteri(g->present_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    g_gl.glSamplerParameteri(g->present_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g->dummy_2d = make_dummy(GL_TEXTURE_2D);
    g->dummy_3d = make_dummy(GL_TEXTURE_3D);
    g->dummy_cube = make_dummy(GL_TEXTURE_CUBE_MAP);
    g->dummy_array = make_dummy(GL_TEXTURE_2D_ARRAY);

    log_text("%s, GL %s, EGL %d.%d%s%s%s\n", caps.device_name, (const char *)g_gl.glGetString(GL_VERSION), major, minor,
             g->norm16 ? ", norm16" : "", g->surfaceless ? ", surfaceless" : "",
             g->spirv_test ? " (HALO3_GLES_SPIRV: nothing is drawn)" : "");
    *out_backend = &g->base;
    return k_gpu_ok;
}

extern "C" int gles_albedo_live_rows(s_gpu_backend *gpu, uint32_t module_index, const char *code, size_t,
                                     s_gles_albedo_live *out)
{
    if (gpu == 0 || gpu->caps.kind != k_gpu_backend_gles || code == 0 || out == 0)
        return 0;
    s_gles *g = self_of(gpu);
    if (!g->handheld_albedo || module_index >= k_module_bits ||
        (g->zero_off_modules[module_index >> 3] & (1u << (module_index & 7))) == 0)
        return 0;
    const char *main_at = strstr(code, "\nvoid main()");
    if (main_at == 0)
        return 0;
    const char *tf10 = strstr(code, " xe_tf10_2d_s");
    if (tf10 != 0 && tf10 < main_at)
        return 0;
    memset(out, 0, sizeof(*out));
    if (!analyze_albedo_live(code, 0, out))
        return 0;
    out->valid = 1u;
    return 1;
}

// patch_arm64.py xe_module_rows: whether handheld_main replaces `module`'s shader in the draws handheld_eligible takes
// (the frontend tests their blending and PWL targets itself), and then the constant rows and textures its text reads
// (handheld_inputs: the frontend uploads and binds only these). Not where the module's own main still runs: it keeps
// its own shader (KEEP_ENV, KEEP_FLAT, off the zero-off list, handheld_main does not apply) - the foliage's lighting
// shader (811, KEEP_FLAT) read a stale base-map fetch, failed its alpha test everywhere and left the needles unlit -
// or runs it for the alpha test (HANDHELD_ALPHA), merges the albedo shader's (SINGLE_PASS), or is the water's.
extern "C" int gles_handheld_live_rows(s_gpu_backend *gpu, gpu_shader module, s_gles_albedo_live *out)
{
    if (gpu == 0 || gpu->caps.kind != k_gpu_backend_gles || module == GPU_NULL_HANDLE || out == 0)
        return 0;
    s_gles *g = self_of(gpu);
    s_shader *fragment = (s_shader *)module;
    if (g->handheld_lighting == 0 || g->handheld_alpha || g->single_pass != 0 || fragment->pack == 0 ||
        is_water_fs(fragment) || !handheld_module(g, fragment))
        return 0;
    handheld_inputs(g, fragment);
    if (!fragment->handheld_ok)
        return 0;
    *out = fragment->handheld_rows;
    return 1;
}

#endif /* __linux__ */
