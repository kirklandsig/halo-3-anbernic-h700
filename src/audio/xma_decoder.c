// port/sdk/audio (both hosts): XMA decoder (interface and model: xma_decoder.h).
//
// The frame decode is a C port of FFmpeg 4.4 libavcodec/wmaprodec.c as its XMAFRAMES path uses it (decode flags
// 0x10d6, 16-bit scale, 512 samples a frame, 1-2 channels), with the parts of wma.c (run/level decode, large
// values), mdct_template.c (imdct_half), fft and float_dsp (the sine-window overlap) it needs, rewritten without
// libavcodec's infrastructure: a plain MSB-first bit reader, two-level Huffman lookup tables built from the same
// code/length tables (wmapro_tables.h, verbatim), a radix-2 complex FFT, and table-driven math so neither libm nor
// an allocator is linked. Decisions and their order follow wmaprodec.c function by function (names kept), so it
// can be checked against it line by line.
//
// FFmpeg is free software; you can redistribute it and/or modify it under the terms of the GNU Lesser General Public
// License as published by the Free Software Foundation; either version 2.1 of the License, or (at your option) any
// later version. The original copyright lines of wmaprodec.c:
//   Copyright (c) 2007 Baptiste Coudurier, Benjamin Larsson, Ulion
//   Copyright (c) 2008 - 2009 Sascha Sommer, Benjamin Larsson
// This file is distributed under the same license (LGPL 2.1 or later).
#include "xma_decoder.h"
#include "wmapro_tables.h"

#include <stdint.h>
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif
// No C library headers (the Windows runtime builds without them): the compiler's own memset / memcpy.
#define memset __builtin_memset
#define memcpy __builtin_memcpy

#define MAX_SUBFRAMES 8
#define MAX_BANDS 29
#define XMA_CHANNELS 2
#define BLOCK_MIN_BITS 6
#define BLOCK_SIZES 4 // XMA DECODE_FLAGS 0x10d6: block sizes 512, 256, 128 (and 64 slot)
#define SAMPLES_PER_FRAME 512
#define LOG2_FRAME_SIZE 15 // av_log2(block_align 2048) + 4
#define DECODE_FLAGS 0x10d6
#define BITS_PER_SAMPLE 16
#define CHANNEL_OUT_SIZE 768 // out[]: overlap half (256) + frame (512)

// ---- math without libm --------------------------------------------------------------------------------------------

static const double k_pi = 3.14159265358979323846;

// sin and cos of x in [-pi, pi] (callers reduce): Taylor series to 1e-16, only used to build tables.
static double xma_sin(double x)
{
    while (x > k_pi)
        x -= 2.0 * k_pi;
    while (x < -k_pi)
        x += 2.0 * k_pi;
    double term = x, sum = x, x2 = x * x;
    for (int n = 1; n < 30; n++) {
        term *= -x2 / ((2.0 * n) * (2.0 * n + 1.0));
        sum += term;
    }
    return sum;
}

static double xma_cos(double x) { return xma_sin(x + k_pi / 2.0); }

// 10^(e / 20) for the dequantizer: exact decade powers times a table of 20ths, as ff_exp10(exp / 20.0).
static float g_db_steps[20];
#define DB_LUT_MIN -256
#define DB_LUT_MAX 256
static float g_db_gain_lut[DB_LUT_MAX - DB_LUT_MIN + 1];

static float db_to_gain_compute(int e)
{
    int decade = e >= 0 ? e / 20 : -((-e + 19) / 20);
    int step = e - decade * 20;
    double gain = g_db_steps[step];
    if (decade >= 0) {
        for (int i = 0; i < decade && i < 60; i++)
            gain *= 10.0;
    } else {
        for (int i = 0; i < -decade && i < 60; i++)
            gain *= 0.1;
    }
    return (float)gain;
}

static inline float db_to_gain(int e)
{
    unsigned idx = (unsigned)(e - DB_LUT_MIN);
    if (__builtin_expect(idx <= (unsigned)(DB_LUT_MAX - DB_LUT_MIN), 1))
        return g_db_gain_lut[idx];
    return db_to_gain_compute(e);
}

static uint32_t float_to_int_bits(float f)
{
    uint32_t bits;
    memcpy(&bits, &f, 4);
    return bits;
}

static inline int av_log2(unsigned v)
{
    return v > 1u ? (31 - __builtin_clz(v)) : 0;
}

// ---- bit reader (FFmpeg GetBitContext semantics: MSB first, reads past the end see the zero padding) --------------
// 64-bit MSB-aligned cache refilled to 57..64 bits from byte-aligned 64-bit loads; callers guarantee 16 zero bytes
// past `end_byte`. Current bit position is always `base_pos - avail`.

typedef struct bit_reader {
    uint64_t cache;
    int avail;
    int base_pos;
    const uint8_t *base;
    int end_byte;
    int size_in_bits;
} bit_reader;

static inline void br_seek(bit_reader *b, int pos)
{
    int bo = pos >> 3;
    int bit = pos & 7;
    if (__builtin_expect(bo <= b->end_byte, 1)) {
        uint64_t w;
        memcpy(&w, b->base + bo, 8);
        b->cache = __builtin_bswap64(w) << bit;
    } else {
        b->cache = 0;
    }
    b->avail = 64 - bit;
    b->base_pos = (pos & ~7) + 64;
}

static inline void br_refill(bit_reader *b)
{
    br_seek(b, b->base_pos - b->avail);
}

static void init_get_bits(bit_reader *b, const uint8_t *buffer, int bits, int readable_bytes)
{
    (void)readable_bytes;
    b->base = buffer;
    b->end_byte = (bits + 7) >> 3;
    b->size_in_bits = bits;
    br_seek(b, 0);
}

static inline int get_bits_count(const bit_reader *b)
{
    return b->base_pos - b->avail;
}

static inline int get_bits_left(const bit_reader *b) { return b->size_in_bits - get_bits_count(b); }

static inline void skip_bits(bit_reader *b, int n)
{
    if (__builtin_expect(n < b->avail, 1)) {
        b->cache <<= n;
        b->avail -= n;
        return;
    }
    br_seek(b, b->base_pos - b->avail + n);
}

static inline unsigned get_bits(bit_reader *b, int n)
{
    if (__builtin_expect(b->avail < n, 0))
        br_refill(b);
    unsigned v = (unsigned)(b->cache >> (64 - n));
    b->cache <<= n;
    b->avail -= n;
    return v;
}

static inline unsigned get_bits1(bit_reader *b)
{
    if (__builtin_expect(b->avail == 0, 0))
        br_refill(b);
    unsigned v = (unsigned)(b->cache >> 63);
    b->cache <<= 1;
    b->avail--;
    return v;
}

static inline unsigned get_bitsz(bit_reader *b, int n) { return n ? get_bits(b, n) : 0; }

static inline int get_sbits(bit_reader *b, int n)
{
    int v = (int)get_bits(b, n);
    return (v ^ (1 << (n - 1))) - (1 << (n - 1));
}

// ---- Huffman tables -----------------------------------------------------------------------------------------------
//
// Multi-level flat lookup tables (like FFmpeg INIT_VLC_STATIC): level 0 is 9 bits (10 bits for run-level coefs),
// deeper levels are up to 6 bits each in a shared compact pool (~5 KB total for all 7 tables). Zero binary search.
// Entry encoding (uint16_t):
//   bit 15 == 0: leaf   -> (symbol << 4) | len   (len in 1..10)
//   bit 15 == 1: branch -> 0x8000 | (sub_offset << 4) | sub_bits   (sub_bits in 1..6; 0x8000 = invalid code)

#define VLC_FAST_BITS 9
#define VLC_RL_BITS 10
#define VLC_SUB_MAX_BITS 6
#define VLC_INVALID 0x8000u
#define VLC_SUB_POOL_SIZE 8192

typedef struct vlc_table {
    uint16_t fast[1 << VLC_FAST_BITS];
    uint16_t *sub;
} vlc_table;

typedef struct vlc_table10 {
    uint16_t fast[1 << VLC_RL_BITS];
    uint16_t *sub;
} vlc_table10;

static uint16_t g_vlc_sub_pool[VLC_SUB_POOL_SIZE];
static int g_vlc_sub_used;

static void vlc_fill_level(uint16_t *table, int table_bits, uint16_t *sub_base, uint32_t prefix_code, int prefix_bits,
                           int count, const uint8_t *lengths, const void *codes, int code_size)
{
    int size = 1 << table_bits;
    for (int i = 0; i < size; i++)
        table[i] = VLC_INVALID;

    for (int s = 0; s < count; s++) {
        int length = lengths[s];
        if (length <= prefix_bits)
            continue;
        uint32_t code = code_size == 2 ? ((const uint16_t *)codes)[s] : ((const uint32_t *)codes)[s];
        if (prefix_bits > 0 && (code >> (length - prefix_bits)) != prefix_code)
            continue;
        int rem = length - prefix_bits;
        if (rem <= table_bits) {
            uint32_t suffix = code & ((1u << rem) - 1u);
            uint32_t base = suffix << (table_bits - rem);
            uint16_t packed = (uint16_t)((s << 4) | rem);
            uint32_t span = 1u << (table_bits - rem);
            for (uint32_t fill = 0; fill < span; fill++)
                table[base + fill] = packed;
        }
    }

    int child_bits = prefix_bits + table_bits;
    for (int slot = 0; slot < size; slot++) {
        uint32_t child_prefix = (prefix_code << table_bits) | (uint32_t)slot;
        int max_rem = 0;
        for (int s = 0; s < count; s++) {
            int length = lengths[s];
            if (length <= child_bits)
                continue;
            uint32_t code = code_size == 2 ? ((const uint16_t *)codes)[s] : ((const uint32_t *)codes)[s];
            if ((code >> (length - child_bits)) == child_prefix) {
                int rem = length - child_bits;
                if (rem > max_rem)
                    max_rem = rem;
            }
        }
        if (max_rem == 0)
            continue;
        int sub_bits = max_rem > VLC_SUB_MAX_BITS ? VLC_SUB_MAX_BITS : max_rem;
        int sub_size = 1 << sub_bits;
        uint16_t *child_table = &g_vlc_sub_pool[g_vlc_sub_used];
        int rel_off = (int)(child_table - sub_base);
        g_vlc_sub_used += sub_size;
        table[slot] = (uint16_t)(0x8000u | ((unsigned)rel_off << 4) | (unsigned)sub_bits);
        vlc_fill_level(child_table, sub_bits, sub_base, child_prefix, child_bits, count, lengths, codes, code_size);
    }
}

static void vlc_build(vlc_table *t, int count, const uint8_t *lengths, const void *codes, int code_size)
{
    t->sub = &g_vlc_sub_pool[g_vlc_sub_used];
    vlc_fill_level(t->fast, VLC_FAST_BITS, t->sub, 0u, 0, count, lengths, codes, code_size);
}

static void vlc_build10(vlc_table10 *t, int count, const uint8_t *lengths, const void *codes, int code_size)
{
    t->sub = &g_vlc_sub_pool[g_vlc_sub_used];
    vlc_fill_level(t->fast, VLC_RL_BITS, t->sub, 0u, 0, count, lengths, codes, code_size);
}

static inline int vlc_decode_sub_n(const uint16_t *sub, int root_bits, uint16_t e, uint64_t *pcache, int *pavail)
{
    int sb = e & 15;
    if (__builtin_expect(sb == 0, 0))
        return -1;
    uint64_t c = *pcache << root_bits;
    int b = *pavail - root_bits;
    for (;;) {
        int off = (e >> 4) & 0x7FF;
        e = sub[off + (c >> (64 - sb))];
        if (__builtin_expect((int16_t)e >= 0, 1)) {
            int len = e & 15;
            *pcache = c << len;
            *pavail = b - len;
            return e >> 4;
        }
        int next_sb = e & 15;
        if (__builtin_expect(next_sb == 0, 0))
            return -1;
        c <<= sb;
        b -= sb;
        sb = next_sb;
    }
}

static inline int vlc_decode_sub(const uint16_t *sub, uint16_t e, uint64_t *pcache, int *pavail)
{
    return vlc_decode_sub_n(sub, VLC_FAST_BITS, e, pcache, pavail);
}

// ---- shared tables (built once) -----------------------------------------------------------------------------------

typedef struct xma_rate_table {
    int8_t num_sfb[BLOCK_SIZES];
    int16_t sfb_offsets[BLOCK_SIZES][MAX_BANDS];
    int8_t sf_offsets[BLOCK_SIZES][BLOCK_SIZES][MAX_BANDS];
} xma_rate_table;

static xma_rate_table g_rate_tables[4];
static uint64_t g_vec4_fvals64[HUFF_VEC4_SIZE][2] __attribute__((aligned(16)));
static uint32_t g_vec4_meta[HUFF_VEC4_SIZE];
// Single-lookup 9-bit vec4 fast table (leading 1 bit stripped, metadata merged):
//   bit 31 == 0: leaf -> l1(0..3) | total_bits(4..7) | nz_mask(8..11) | lead(12..14) | trail(15..17) | imax(18..20) | idx(21..27)
//   bit 31 == 1: subtable -> 0x80000000 | (orig_e & 0x7FFF)
static uint32_t g_vec4_fast[1 << VLC_FAST_BITS] __attribute__((aligned(16)));
static uint8_t g_vec4_smask[256];
static uint16_t g_nz4_meta[16];
static uint64_t g_vec2_fvals64[HUFF_VEC2_SIZE];
// Single-lookup 9-bit compact vec2 fast table (2 KB):
//   bit 31 == 0: normal leaf -> a_f32(20..30) | (b_f32>>11)(9..19) | pop2(6..7) | nz2(4..5) | len(0..3)
//   bit 31 == 1, bit 30 == 0: escape   -> 0x80000000 | len(0..3)
//   bit 31 == 1, bit 30 == 1: subtable -> 0xC0000000 | (orig_e & 0x7FFF)
static uint32_t g_vec2_fast[1 << VLC_FAST_BITS] __attribute__((aligned(16)));
static uint32_t g_vec1_f32[HUFF_VEC1_SIZE - 1] __attribute__((aligned(16)));
// Single-lookup 9-bit 2-symbol scale-factor fast table (2 KB; >85% of consecutive sf pairs fit in 9 bits):
//   bit 31 == 0: 2-symbol leaf -> total_len(0..3) | int8 d1(8..15) | int8 d2(16..23)
//   bit 31 == 1, bit 30 == 0: 1-symbol leaf -> 0x80000000 | len(0..3) | int8 d1(8..15)
//   bit 31 == 1, bit 30 == 1: subtable      -> 0xC0000000 | (orig_e & 0x7FFF)
static uint32_t g_sf_fast[1 << VLC_FAST_BITS] __attribute__((aligned(16)));
static uint64_t g_coef_rl[2][HUFF_COEF0_SIZE]; // low 32: float level bits, high 32: run + 1
static const uint32_t k_rl_f32[32] __attribute__((aligned(64))) = {
    0x00000000u, 0x3f800000u, 0x40000000u, 0x40400000u,
    0x40800000u, 0x40a00000u, 0x40c00000u, 0x40e00000u,
    0x41000000u, 0x41100000u, 0x41200000u, 0x41300000u,
    0x41400000u, 0x41500000u, 0x41600000u, 0x41700000u,
    0x80000000u, 0xbf800000u, 0xc0000000u, 0xc0400000u,
    0xc0800000u, 0xc0a00000u, 0xc0c00000u, 0xc0e00000u,
    0xc1000000u, 0xc1100000u, 0xc1200000u, 0xc1300000u,
    0xc1400000u, 0xc1500000u, 0xc1600000u, 0xc1700000u,
};
// Unified branchless 1-or-2-symbol 10-bit run-level fast table (same 4 KB/table, >60% decode 2 symbols/iter):
//   bit 4 == 0: 1-or-2-symbol baked-sign leaf ->
//     total_len(0..3) | run1(5..10) | run2(11..14, 0=1-sym) | sl1(15..19) | sl2(20..24) | len1(25..28)
//   bit 4 == 1:
//     tag(4..6) == 0x10: len == 10 leaf -> unsigned_fbits_hi16(16..31) | run(8..15) | 0x1A
//     tag(4..6) == 0x30: EOB            -> 0x30 | len
//     tag(4..6) == 0x50: Escape         -> 0x50 | len
//     tag(4..6) == 0x70: Subtable       -> ((orig_e & 0x7FFF) << 16) | 0x70
static uint32_t g_coef_rl_fast[2][1 << VLC_RL_BITS] __attribute__((aligned(16)));

static int get_rate_idx(unsigned sample_rate)
{
    if (sample_rate > 44100)
        return 3;
    if (sample_rate > 32000)
        return 2;
    if (sample_rate > 24000)
        return 1;
    return 0;
}

#define MDCT_MIN_BITS 7 // WMAPRO_BLOCK_MIN_BITS + 1: the MDCT of a 64-sample block
#define MDCT_SIZES 4    // XMA blocks are 64 (never: 4 subframes at most) .. 512 samples; 7..10 bits

typedef struct mdct_table {
    int bits;
    float tcos[1024 / 4] __attribute__((aligned(16)));
    float tsin[1024 / 4] __attribute__((aligned(16)));
#if !defined(__aarch64__) && !defined(_M_ARM64)
    float twiddle_re[1024 / 8]; // FFT of n/4 points: exp(+2 pi i k / (n/4)), k < n/8
    float twiddle_im[1024 / 8];
    uint16_t bit_reverse[1024 / 4];
    float stage_re[1024 / 4], stage_im[1024 / 4]; // the FFT stage of half h: its twiddles at [h, 2 h)
#endif
} mdct_table;

static vlc_table g_sf_vlc, g_sf_rl_vlc, g_vec4_vlc, g_vec2_vlc, g_vec1_vlc;
static vlc_table10 g_coef_vlc[2];
static float g_windows_storage[64 + 128 + 256 + 512 + 1024] __attribute__((aligned(16)));
static float g_windows_rev_storage[64 + 128 + 256 + 512 + 1024] __attribute__((aligned(16)));
static const float *g_windows[5];     // sine windows of 2^(i + 6) points (64..1024)
static const float *g_windows_rev[5]; // reversed sine windows for zero-permute NEON overlap-add
static mdct_table g_mdct[MDCT_SIZES];
#if defined(__aarch64__) || defined(_M_ARM64)
// Stockham SoA FFT twiddles exp(+2 pi i p k / (R * m)), packed [re1,im1,re2,im2,re3,im3] for 1-pointer addressing.
static float g_tw_r4_m8[6][8] __attribute__((aligned(16)));
static float g_tw_r8_m8_re[7][8] __attribute__((aligned(16)));
static float g_tw_r8_m8_im[7][8] __attribute__((aligned(16)));
static float g_tw_r4_m32[6][32] __attribute__((aligned(16)));
static float g_tw_r4_m64[6][64] __attribute__((aligned(16)));
#endif
static volatile int g_tables_state; // 0 none, 1 building, 2 ready

#ifdef XMA_DECODER_TEST_COSFAST
// Test only: the parabolic cosine approximation the xenia / rexglue FFmpeg fork builds its MDCT tables with
// (mdct_template.c cosfast, ~1e-3 error), so the A/B test against that fork can compare everything else exactly.
// Builds without it use the exact cosine, as upstream FFmpeg does.
static double floor_d(double x) { long long i = (long long)x; return (double)i > x ? (double)(i - 1) : (double)i; }
static double fabs_d(double x) { return x < 0 ? -x : x; }
static double table_cos(double x)
{
    x *= 1.0 / (2.0 * k_pi);
    x -= 0.25 + floor_d(x + 0.25);
    x *= 16.0 * (fabs_d(x) - 0.5);
    x += 0.225 * x * (fabs_d(x) - 1.0);
    return x;
}
#else
#define table_cos xma_cos
#endif

static void mdct_build(mdct_table *m, int bits, double scale)
{
    int n = 1 << bits, n4 = n >> 2;
    m->bits = bits;
    double theta = 1.0 / 8.0;
    double root = 1.0;
    // sqrt(fabs(scale)) by Newton's method
    for (int i = 0; i < 60; i++)
        root = 0.5 * (root + scale / root);
    for (int i = 0; i < n4; i++) {
        double alpha = 2.0 * k_pi * (i + theta) / n;
        m->tcos[i] = (float)(-table_cos(alpha) * root);
        m->tsin[i] = (float)(-xma_sin(alpha) * root);
    }
#if !defined(__aarch64__) && !defined(_M_ARM64)
    int fft_bits = bits - 2;
    for (int k = 0; k < n4 / 2; k++) {
        double angle = 2.0 * k_pi * k / n4;
        m->twiddle_re[k] = (float)xma_cos(angle);
        m->twiddle_im[k] = (float)xma_sin(angle);
    }
    for (int half = 1; half < n4; half <<= 1)
        for (int k = 0; k < half; k++) {
            m->stage_re[half + k] = m->twiddle_re[k * (n4 / (2 * half))];
            m->stage_im[half + k] = m->twiddle_im[k * (n4 / (2 * half))];
        }
    for (int i = 0; i < n4; i++) {
        unsigned r = 0;
        for (int b = 0; b < fft_bits; b++)
            r |= ((i >> b) & 1u) << (fft_bits - 1 - b);
        m->bit_reverse[i] = (uint16_t)r;
    }
#endif
}

static void build_tables(void)
{
    static const uint32_t fval_tab[16] = {
        0x00000000, 0x3f800000, 0x40000000, 0x40400000, 0x40800000, 0x40a00000, 0x40c00000, 0x40e00000,
        0x41000000, 0x41100000, 0x41200000, 0x41300000, 0x41400000, 0x41500000, 0x41600000, 0x41700000,
    };
    static const int k_rates[4] = {24000, 32000, 44100, 48000};
    g_vlc_sub_used = 0;
    vlc_build(&g_sf_vlc, HUFF_SCALE_SIZE, scale_huffbits, scale_huffcodes, 2);
    for (unsigned slot = 0; slot < (1u << VLC_FAST_BITS); slot++) {
        uint16_t e1 = g_sf_vlc.fast[slot];
        if ((int16_t)e1 >= 0) {
            unsigned l1 = (unsigned)(e1 & 15u);
            uint32_t d1 = (uint32_t)(uint8_t)(int8_t)((int)(e1 >> 4) - 60);
            unsigned slot2 = (slot << l1) & ((1u << VLC_FAST_BITS) - 1u);
            uint16_t e2 = g_sf_vlc.fast[slot2];
            if ((int16_t)e2 >= 0) {
                unsigned l2 = (unsigned)(e2 & 15u);
                if (l1 + l2 <= (unsigned)VLC_FAST_BITS) {
                    uint32_t d2 = (uint32_t)(uint8_t)(int8_t)((int)(e2 >> 4) - 60);
                    g_sf_fast[slot] = (l1 + l2) | (d1 << 8) | (d2 << 16);
                    continue;
                }
            }
            g_sf_fast[slot] = 0x80000000u | l1 | (d1 << 8);
        } else {
            g_sf_fast[slot] = 0xC0000000u | (uint32_t)(e1 & 0x7FFFu);
        }
    }
    vlc_build(&g_sf_rl_vlc, HUFF_SCALE_RL_SIZE, scale_rl_huffbits, scale_rl_huffcodes, 4);
    vlc_build10(&g_coef_vlc[0], HUFF_COEF0_SIZE, coef0_huffbits, coef0_huffcodes, 4);
    vlc_build10(&g_coef_vlc[1], HUFF_COEF1_SIZE, coef1_huffbits, coef1_huffcodes, 4);
    // vec4 escape (symbol 126) is the 1-bit code 0; every other code starts with 1. Strip that leading 1 so
    // g_vec4_vlc gives an effective 10-bit single lookup while escape takes zero table lookups.
    {
        uint16_t vec4_sub_codes[HUFF_VEC4_SIZE - 1];
        uint8_t vec4_sub_bits[HUFF_VEC4_SIZE - 1];
        for (int i = 0; i < HUFF_VEC4_SIZE - 1; i++) {
            int len = vec4_huffbits[i] - 1;
            vec4_sub_bits[i] = (uint8_t)len;
            vec4_sub_codes[i] = (uint16_t)(vec4_huffcodes[i] & ((1u << len) - 1u));
        }
        vlc_build(&g_vec4_vlc, HUFF_VEC4_SIZE - 1, vec4_sub_bits, vec4_sub_codes, 2);
    }
    vlc_build(&g_vec2_vlc, HUFF_VEC2_SIZE, vec2_huffbits, vec2_huffcodes, 2);
    vlc_build(&g_vec1_vlc, HUFF_VEC1_SIZE, vec1_huffbits, vec1_huffcodes, 2);
    // Precompute (nz_mask, s4) -> 4-bit lane negation mask (bit 0 = negative) for branchless GP sign XOR.
    for (unsigned mask = 0; mask < 16u; mask++) {
        for (unsigned s4 = 0; s4 < 16u; s4++) {
            unsigned sm = 0u, bit = 8u;
            for (int i = 0; i < 4; i++) {
                if (mask & (1u << i)) {
                    if (!(s4 & bit))
                        sm |= (1u << i);
                    bit >>= 1;
                }
            }
            g_vec4_smask[(mask << 4) | s4] = (uint8_t)sm;
        }
        int lead = 0, seen_nz = 0, cur_z = 0, max_mid = 0;
        for (int i = 0; i < 4; i++) {
            if (mask & (1u << i)) {
                if (seen_nz && cur_z > max_mid)
                    max_mid = cur_z;
                seen_nz = 1;
                cur_z = 0;
            } else {
                if (!seen_nz)
                    lead++;
                cur_z++;
            }
        }
        int trail = seen_nz ? cur_z : 4;
        int imax = max_mid > trail ? max_mid : trail;
        g_nz4_meta[mask] = (uint16_t)((unsigned)lead | ((unsigned)trail << 3) | ((unsigned)imax << 6));
    }
    for (int idx = 0; idx < HUFF_VEC4_SIZE; idx++) {
        uint16_t sym = symbol_to_vec4[idx];
        uint32_t v[4] = {
            fval_tab[sym >> 12],
            fval_tab[(sym >> 8) & 0xF],
            fval_tab[(sym >> 4) & 0xF],
            fval_tab[sym & 0xF],
        };
        g_vec4_fvals64[idx][0] = (uint64_t)v[0] | ((uint64_t)v[1] << 32);
        g_vec4_fvals64[idx][1] = (uint64_t)v[2] | ((uint64_t)v[3] << 32);
        uint32_t nz_mask = 0, pop = 0;
        int lead = 0, seen_nz = 0, cur_z = 0, max_mid = 0;
        for (int i = 0; i < 4; i++) {
            if (v[i] != 0u) {
                nz_mask |= 1u << i;
                pop++;
                if (seen_nz && cur_z > max_mid)
                    max_mid = cur_z;
                seen_nz = 1;
                cur_z = 0;
            } else {
                if (!seen_nz)
                    lead++;
                cur_z++;
            }
        }
        int trail = seen_nz ? cur_z : 4;
        int imax = max_mid > trail ? max_mid : trail;
        g_vec4_meta[idx] =
            nz_mask | (pop << 4) | ((uint32_t)lead << 8) | ((uint32_t)trail << 12) | ((uint32_t)imax << 16);
    }
    for (int slot = 0; slot < (1 << VLC_FAST_BITS); slot++) {
        uint16_t e = g_vec4_vlc.fast[slot];
        if ((int16_t)e >= 0) {
            uint32_t idx = (uint32_t)(e >> 4);
            uint32_t l1 = (uint32_t)(e & 15) + 1u;
            uint32_t meta = g_vec4_meta[idx];
            uint32_t nz_mask = meta & 15u;
            uint32_t pop = (meta >> 4) & 15u;
            uint32_t total = l1 + pop;
            uint32_t lead = (meta >> 8) & 7u;
            uint32_t trail = (meta >> 12) & 7u;
            uint32_t imax = (meta >> 16) & 7u;
            g_vec4_fast[slot] =
                l1 | (total << 4) | (nz_mask << 8) | (lead << 12) | (trail << 15) | (imax << 18) | (idx << 21);
        } else {
            g_vec4_fast[slot] = 0x80000000u | (uint32_t)(e & 0x7FFFu);
        }
    }
    for (int idx = 0; idx < HUFF_VEC2_SIZE; idx++) {
        uint8_t s2 = symbol_to_vec2[idx];
        g_vec2_fvals64[idx] = (uint64_t)fval_tab[s2 >> 4] | ((uint64_t)fval_tab[s2 & 0xF] << 32);
    }
    for (int slot = 0; slot < (1 << VLC_FAST_BITS); slot++) {
        uint16_t e = g_vec2_vlc.fast[slot];
        if ((int16_t)e >= 0) {
            int idx = e >> 4;
            uint32_t len = (uint32_t)(e & 15);
            if (idx != HUFF_VEC2_SIZE - 1) {
                uint8_t s2 = symbol_to_vec2[idx];
                uint32_t a = fval_tab[s2 >> 4];
                uint32_t b = fval_tab[s2 & 0xF];
                uint32_t nz2 = (a != 0u ? 1u : 0u) | (b != 0u ? 2u : 0u);
                uint32_t pop2 = (a != 0u ? 1u : 0u) + (b != 0u ? 1u : 0u);
                g_vec2_fast[slot] = a | (b >> 11) | len | (nz2 << 4) | (pop2 << 6);
            } else {
                g_vec2_fast[slot] = 0x80000000u | len;
            }
        } else {
            g_vec2_fast[slot] = 0xC0000000u | (uint32_t)(e & 0x7FFFu);
        }
    }
    for (int i = 0; i < HUFF_VEC1_SIZE - 1; i++)
        g_vec1_f32[i] = float_to_int_bits((float)i);
    for (int i = 0; i < HUFF_COEF0_SIZE; i++)
        g_coef_rl[0][i] = (uint64_t)float_to_int_bits(coef0_level[i]) | ((uint64_t)(coef0_run[i] + 1u) << 32);
    for (int i = 0; i < HUFF_COEF1_SIZE; i++)
        g_coef_rl[1][i] = (uint64_t)float_to_int_bits(coef1_level[i]) | ((uint64_t)(coef1_run[i] + 1u) << 32);
    for (int t = 0; t < 2; t++) {
        const uint16_t *fast = g_coef_vlc[t].fast;
        const uint64_t *rl = g_coef_rl[t];
        const float *levels = (t == 0) ? coef0_level : coef1_level;
        for (unsigned slot = 0; slot < (1u << VLC_RL_BITS); slot++) {
            uint16_t e = fast[slot];
            if ((int16_t)e >= 0) {
                int len = e & 15;
                int sym = e >> 4;
                if (sym > 1) {
                    uint32_t fbits = (uint32_t)rl[sym];
                    uint32_t run1 = (uint32_t)(rl[sym] >> 32);
                    uint32_t lvl1 = (uint32_t)(int)levels[sym];
                    if (len < VLC_RL_BITS && run1 <= 63u && lvl1 >= 1u && lvl1 <= 15u) {
                        uint32_t neg1 = ((slot >> (VLC_RL_BITS - 1 - len)) & 1u) ^ 1u;
                        uint32_t sl1 = (neg1 << 4) | lvl1;
                        uint32_t l1 = (uint32_t)(len + 1);
                        uint32_t packed = l1 | (run1 << 5) | (sl1 << 15) | (sl1 << 20) | (l1 << 25);
                        // Pack a second signed symbol when both fit inside the 10-bit window (branchless 2-sym decode).
                        if (l1 <= VLC_RL_BITS - 3u) {
                            unsigned slot2 = (slot << l1) & ((1u << VLC_RL_BITS) - 1u);
                            uint16_t e2 = fast[slot2];
                            if ((int16_t)e2 >= 0) {
                                int len2 = e2 & 15;
                                int sym2 = e2 >> 4;
                                uint32_t l2 = (uint32_t)(len2 + 1);
                                if (sym2 > 1 && l1 + l2 <= (uint32_t)VLC_RL_BITS) {
                                    uint32_t run2 = (uint32_t)(rl[sym2] >> 32);
                                    uint32_t lvl2 = (uint32_t)(int)levels[sym2];
                                    if (run2 <= 15u && lvl2 >= 1u && lvl2 <= 15u) {
                                        uint32_t neg2 = ((slot2 >> (VLC_RL_BITS - 1 - len2)) & 1u) ^ 1u;
                                        uint32_t sl2 = (neg2 << 4) | lvl2;
                                        packed = (l1 + l2) | (run1 << 5) | (run2 << 11) |
                                                 (sl1 << 15) | (sl2 << 20) | (l1 << 25);
                                    }
                                }
                            }
                        }
                        g_coef_rl_fast[t][slot] = packed;
                    } else {
                        g_coef_rl_fast[t][slot] = fbits | (run1 << 8) | 0x10u | (uint32_t)len;
                    }
                } else if (sym == 1) {
                    g_coef_rl_fast[t][slot] = 0x30u | (uint32_t)len;
                } else {
                    g_coef_rl_fast[t][slot] = 0x50u | (uint32_t)len;
                }
            } else {
                g_coef_rl_fast[t][slot] = ((uint32_t)(e & 0x7FFFu) << 16) | 0x70u;
            }
        }
    }
    // Shared scale-factor band offset tables per quantized sample rate (all 44.1 kHz decoders share one L1-hot table).
    const int num_block_sizes = ((DECODE_FLAGS & 0x38) >> 3) + 1;
    for (int r = 0; r < 4; r++) {
        xma_rate_table *rt = &g_rate_tables[r];
        int rate = k_rates[r];
        for (int i = 0; i < num_block_sizes; i++) {
            int subframe_len = SAMPLES_PER_FRAME >> i;
            int band = 1;
            rt->sfb_offsets[i][0] = 0;
            for (int x = 0; x < MAX_BANDS - 1 && rt->sfb_offsets[i][band - 1] < subframe_len; x++) {
                int offset = (subframe_len * 2 * critical_freq[x]) / rate + 2;
                offset &= ~3;
                if (offset > rt->sfb_offsets[i][band - 1])
                    rt->sfb_offsets[i][band++] = (int16_t)offset;
                if (offset >= subframe_len)
                    break;
            }
            rt->sfb_offsets[i][band - 1] = (int16_t)subframe_len;
            rt->num_sfb[i] = (int8_t)(band - 1);
        }
        for (int i = 0; i < num_block_sizes; i++) {
            for (int b = 0; b < rt->num_sfb[i]; b++) {
                int offset = ((rt->sfb_offsets[i][b] + rt->sfb_offsets[i][b + 1] - 1) << i) >> 1;
                for (int x = 0; x < num_block_sizes; x++) {
                    int v = 0;
                    while (rt->sfb_offsets[x][v + 1] << x < offset)
                        v++;
                    rt->sf_offsets[i][x][b] = (int8_t)v;
                }
            }
        }
    }
    // ff_init_ff_sine_windows: window[i] = sin((i + 0.5) * pi / (2 n)) for a window of n points
    float *storage = g_windows_storage;
    float *rstorage = g_windows_rev_storage;
    for (int i = 0; i < 5; i++) {
        int n = 64 << i;
        for (int k = 0; k < n; k++) {
            float w = (float)xma_sin((k + 0.5) * (k_pi / (2.0 * n)));
            storage[k] = w;
            rstorage[n - 1 - k] = w;
        }
        g_windows[i] = storage;
        g_windows_rev[i] = rstorage;
        storage += n;
        rstorage += n;
    }
    // ff_mdct_init(&mdct_ctx[i], WMAPRO_BLOCK_MIN_BITS + 1 + i, 1, 1.0 / (1 << (WMAPRO_BLOCK_MIN_BITS + i - 1)) /
    // (1ll << (bits_per_sample - 1)))
    for (int i = 0; i < MDCT_SIZES; i++)
        mdct_build(&g_mdct[i], MDCT_MIN_BITS + i,
            1.0 / (double)(1 << (BLOCK_MIN_BITS + i - 1)) / (double)(1ll << (BITS_PER_SAMPLE - 1)));
    double step = 1.0, tenth_root = 1.0;
    // 10^(1/20): Newton on x^20 = 10
    for (int i = 0; i < 200; i++) {
        double p = 1.0;
        for (int k = 0; k < 19; k++)
            p *= tenth_root;
        tenth_root -= (p * tenth_root - 10.0) / (20.0 * p);
    }
    for (int i = 0; i < 20; i++) {
        g_db_steps[i] = (float)step;
        step *= tenth_root;
    }
    for (int e = DB_LUT_MIN; e <= DB_LUT_MAX; e++)
        g_db_gain_lut[e - DB_LUT_MIN] = db_to_gain_compute(e);
#if defined(__aarch64__) || defined(_M_ARM64)
    for (int p = 1; p < 4; p++) {
        int ri = 2 * (p - 1);
        for (int k = 0; k < 8; k++) {
            double a = 2.0 * k_pi * (double)(p * k) / 32.0;
            g_tw_r4_m8[ri][k] = (float)xma_cos(a);
            g_tw_r4_m8[ri + 1][k] = (float)xma_sin(a);
        }
        for (int k = 0; k < 32; k++) {
            double a = 2.0 * k_pi * (double)(p * k) / 128.0;
            g_tw_r4_m32[ri][k] = (float)xma_cos(a);
            g_tw_r4_m32[ri + 1][k] = (float)xma_sin(a);
        }
        for (int k = 0; k < 64; k++) {
            double a = 2.0 * k_pi * (double)(p * k) / 256.0;
            g_tw_r4_m64[ri][k] = (float)xma_cos(a);
            g_tw_r4_m64[ri + 1][k] = (float)xma_sin(a);
        }
    }
    for (int p = 1; p < 8; p++) {
        for (int k = 0; k < 8; k++) {
            double a = 2.0 * k_pi * (double)(p * k) / 64.0;
            g_tw_r8_m8_re[p - 1][k] = (float)xma_cos(a);
            g_tw_r8_m8_im[p - 1][k] = (float)xma_sin(a);
        }
    }
#endif
}

static void ensure_tables(void)
{
    if (__atomic_load_n(&g_tables_state, __ATOMIC_ACQUIRE) == 2)
        return;
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_tables_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        build_tables();
        __atomic_store_n(&g_tables_state, 2, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&g_tables_state, __ATOMIC_ACQUIRE) != 2)
        ;
}

// ---- transforms ---------------------------------------------------------------------------------------------------

#if defined(__aarch64__) || defined(_M_ARM64)

static inline float32x4_t neon_rev4(float32x4_t v)
{
    v = vrev64q_f32(v);
    return vextq_f32(v, v, 2);
}

#define NEON_CMUL(dr, di, ar, ai, br, bi) \
    do { \
        (dr) = vfmsq_f32(vmulq_f32((ar), (br)), (ai), (bi)); \
        (di) = vfmaq_f32(vmulq_f32((ar), (bi)), (ai), (br)); \
    } while (0)

#define NEON_RADIX4(y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i, x0r, x0i, x1r, x1i, x2r, x2i, x3r, x3i) \
    do { \
        float32x4_t _t0r = vaddq_f32((x0r), (x2r)), _t0i = vaddq_f32((x0i), (x2i)); \
        float32x4_t _t1r = vsubq_f32((x0r), (x2r)), _t1i = vsubq_f32((x0i), (x2i)); \
        float32x4_t _t2r = vaddq_f32((x1r), (x3r)), _t2i = vaddq_f32((x1i), (x3i)); \
        float32x4_t _t3r = vsubq_f32((x1r), (x3r)), _t3i = vsubq_f32((x1i), (x3i)); \
        (y0r) = vaddq_f32(_t0r, _t2r); (y0i) = vaddq_f32(_t0i, _t2i); \
        (y2r) = vsubq_f32(_t0r, _t2r); (y2i) = vsubq_f32(_t0i, _t2i); \
        (y1r) = vsubq_f32(_t1r, _t3i); (y1i) = vaddq_f32(_t1i, _t3r); \
        (y3r) = vaddq_f32(_t1r, _t3i); (y3i) = vsubq_f32(_t1i, _t3r); \
    } while (0)

static inline void neon_store_4x4_stride8(float *dst, float32x4_t a, float32x4_t b, float32x4_t c, float32x4_t d)
{
    float32x4_t t0 = vtrn1q_f32(a, b);
    float32x4_t t1 = vtrn2q_f32(a, b);
    float32x4_t t2 = vtrn1q_f32(c, d);
    float32x4_t t3 = vtrn2q_f32(c, d);
    float64x2_t d0 = vreinterpretq_f64_f32(t0), d1 = vreinterpretq_f64_f32(t1);
    float64x2_t d2 = vreinterpretq_f64_f32(t2), d3 = vreinterpretq_f64_f32(t3);
    vst1q_f32(dst + 0,  vreinterpretq_f32_f64(vtrn1q_f64(d0, d2)));
    vst1q_f32(dst + 8,  vreinterpretq_f32_f64(vtrn1q_f64(d1, d3)));
    vst1q_f32(dst + 16, vreinterpretq_f32_f64(vtrn2q_f64(d0, d2)));
    vst1q_f32(dst + 24, vreinterpretq_f32_f64(vtrn2q_f64(d1, d3)));
}

#define PREROT_LOAD(xr, xi, k) \
    do { \
        int _k = (k); \
        float32x4_t _aim = vld1q_f32(in_even + _k); \
        float32x4_t _are = vld1q_f32(in_odd_rev + _k); \
        float32x4_t _tc = vld1q_f32(tcos + _k); \
        float32x4_t _ts = vld1q_f32(tsin + _k); \
        NEON_CMUL((xr), (xi), _are, _aim, _tc, _ts); \
    } while (0)

#define PREROT_EVEN(xr, xi, k) \
    do { \
        int _k = (k); \
        float32x4_t _aim = vld1q_f32(in_even + _k); \
        (xr) = vnegq_f32(vmulq_f32(_aim, vld1q_f32(tsin + _k))); \
        (xi) = vmulq_f32(_aim, vld1q_f32(tcos + _k)); \
    } while (0)

#define PREROT_ODD(xr, xi, k) \
    do { \
        int _k = (k); \
        float32x4_t _are = vld1q_f32(in_odd_rev + _k); \
        (xr) = vmulq_f32(_are, vld1q_f32(tcos + _k)); \
        (xi) = vmulq_f32(_are, vld1q_f32(tsin + _k)); \
    } while (0)

// Fused IMDCT pre-rotation + Stockham DIT stage 1 (radix-8, m=1, s in {4, 8, 16, 32}).
// Reads pre-split planar even and reversed-odd arrays via plain vld1q_f32 (zero vld2q/rev4 overhead).
// Splits even/odd radix-4 halves and uses FMA radix-8 recombination to keep peak NEON registers <= 22 (zero spills).
static void fft_stage_r8_m1_prerot(float *dst_re, float *dst_im, const float *in_even, const float *in_odd_rev,
                                   const float *tcos, const float *tsin, int s)
{
    const float32x4_t vc = vdupq_n_f32(0.70710678118654752440f);
    for (int j = 0; j < s; j += 4) {
        float32x4_t x0r, x0i, x2r, x2i, x4r, x4i, x6r, x6i;
        PREROT_LOAD(x0r, x0i, j + 0 * s);
        PREROT_LOAD(x2r, x2i, j + 2 * s);
        PREROT_LOAD(x4r, x4i, j + 4 * s);
        PREROT_LOAD(x6r, x6i, j + 6 * s);
        float32x4_t e0r, e0i, e1r, e1i, e2r, e2i, e3r, e3i;
        NEON_RADIX4(e0r, e0i, e1r, e1i, e2r, e2i, e3r, e3i,
                    x0r, x0i, x2r, x2i, x4r, x4i, x6r, x6i);
        float32x4_t x1r, x1i, x3r, x3i, x5r, x5i, x7r, x7i;
        PREROT_LOAD(x1r, x1i, j + 1 * s);
        PREROT_LOAD(x3r, x3i, j + 3 * s);
        PREROT_LOAD(x5r, x5i, j + 5 * s);
        PREROT_LOAD(x7r, x7i, j + 7 * s);
        float32x4_t o0r, o0i, o1r, o1i, o2r, o2i, o3r, o3i;
        NEON_RADIX4(o0r, o0i, o1r, o1i, o2r, o2i, o3r, o3i,
                    x1r, x1i, x3r, x3i, x5r, x5i, x7r, x7i);
        float32x4_t d1 = vsubq_f32(o1r, o1i), s1 = vaddq_f32(o1r, o1i);
        float32x4_t s3 = vaddq_f32(o3r, o3i), d3 = vsubq_f32(o3r, o3i);
        neon_store_4x4_stride8(dst_re + 8 * j + 0,
                               vaddq_f32(e0r, o0r),
                               vfmaq_f32(e1r, vc, d1),
                               vsubq_f32(e2r, o2i),
                               vfmsq_f32(e3r, vc, s3));
        neon_store_4x4_stride8(dst_re + 8 * j + 4,
                               vsubq_f32(e0r, o0r),
                               vfmsq_f32(e1r, vc, d1),
                               vaddq_f32(e2r, o2i),
                               vfmaq_f32(e3r, vc, s3));
        neon_store_4x4_stride8(dst_im + 8 * j + 0,
                               vaddq_f32(e0i, o0i),
                               vfmaq_f32(e1i, vc, s1),
                               vaddq_f32(e2i, o2r),
                               vfmaq_f32(e3i, vc, d3));
        neon_store_4x4_stride8(dst_im + 8 * j + 4,
                               vsubq_f32(e0i, o0i),
                               vfmsq_f32(e1i, vc, s1),
                               vsubq_f32(e2i, o2r),
                               vfmsq_f32(e3i, vc, d3));
    }
}

// Stage 1 when nz2 <= 4*s (top half of MDCT spectrum is zero): chunks 0..3 only read in_even, chunks 4..7 only in_odd_rev.
static void fft_stage_r8_m1_prerot_half(float *dst_re, float *dst_im, const float *in_even, const float *in_odd_rev,
                                        const float *tcos, const float *tsin, int s)
{
    const float32x4_t vc = vdupq_n_f32(0.70710678118654752440f);
    for (int j = 0; j < s; j += 4) {
        float32x4_t x0r, x0i, x2r, x2i, x4r, x4i, x6r, x6i;
        PREROT_EVEN(x0r, x0i, j + 0 * s);
        PREROT_EVEN(x2r, x2i, j + 2 * s);
        PREROT_ODD(x4r, x4i, j + 4 * s);
        PREROT_ODD(x6r, x6i, j + 6 * s);
        float32x4_t e0r, e0i, e1r, e1i, e2r, e2i, e3r, e3i;
        NEON_RADIX4(e0r, e0i, e1r, e1i, e2r, e2i, e3r, e3i,
                    x0r, x0i, x2r, x2i, x4r, x4i, x6r, x6i);
        float32x4_t x1r, x1i, x3r, x3i, x5r, x5i, x7r, x7i;
        PREROT_EVEN(x1r, x1i, j + 1 * s);
        PREROT_EVEN(x3r, x3i, j + 3 * s);
        PREROT_ODD(x5r, x5i, j + 5 * s);
        PREROT_ODD(x7r, x7i, j + 7 * s);
        float32x4_t o0r, o0i, o1r, o1i, o2r, o2i, o3r, o3i;
        NEON_RADIX4(o0r, o0i, o1r, o1i, o2r, o2i, o3r, o3i,
                    x1r, x1i, x3r, x3i, x5r, x5i, x7r, x7i);
        float32x4_t d1 = vsubq_f32(o1r, o1i), s1 = vaddq_f32(o1r, o1i);
        float32x4_t s3 = vaddq_f32(o3r, o3i), d3 = vsubq_f32(o3r, o3i);
        neon_store_4x4_stride8(dst_re + 8 * j + 0,
                               vaddq_f32(e0r, o0r),
                               vfmaq_f32(e1r, vc, d1),
                               vsubq_f32(e2r, o2i),
                               vfmsq_f32(e3r, vc, s3));
        neon_store_4x4_stride8(dst_re + 8 * j + 4,
                               vsubq_f32(e0r, o0r),
                               vfmsq_f32(e1r, vc, d1),
                               vaddq_f32(e2r, o2i),
                               vfmaq_f32(e3r, vc, s3));
        neon_store_4x4_stride8(dst_im + 8 * j + 0,
                               vaddq_f32(e0i, o0i),
                               vfmaq_f32(e1i, vc, s1),
                               vaddq_f32(e2i, o2r),
                               vfmaq_f32(e3i, vc, d3));
        neon_store_4x4_stride8(dst_im + 8 * j + 4,
                               vsubq_f32(e0i, o0i),
                               vfmsq_f32(e1i, vc, s1),
                               vsubq_f32(e2i, o2r),
                               vfmsq_f32(e3i, vc, d3));
    }
}

// Stage 1 when nz2 <= 2*s (top 3/4 of MDCT spectrum is zero): chunks 2..5 are identically zero.
static void fft_stage_r8_m1_prerot_q1(float *dst_re, float *dst_im, const float *in_even, const float *in_odd_rev,
                                      const float *tcos, const float *tsin, int s)
{
    const float32x4_t vc = vdupq_n_f32(0.70710678118654752440f);
    for (int j = 0; j < s; j += 4) {
        float32x4_t x0r, x0i, x6r, x6i, x1r, x1i, x7r, x7i;
        PREROT_EVEN(x0r, x0i, j + 0 * s);
        PREROT_ODD(x6r, x6i, j + 6 * s);
        float32x4_t e0r = vaddq_f32(x0r, x6r), e0i = vaddq_f32(x0i, x6i);
        float32x4_t e2r = vsubq_f32(x0r, x6r), e2i = vsubq_f32(x0i, x6i);
        float32x4_t e1r = vaddq_f32(x0r, x6i), e1i = vsubq_f32(x0i, x6r);
        float32x4_t e3r = vsubq_f32(x0r, x6i), e3i = vaddq_f32(x0i, x6r);

        PREROT_EVEN(x1r, x1i, j + 1 * s);
        PREROT_ODD(x7r, x7i, j + 7 * s);
        float32x4_t o0r = vaddq_f32(x1r, x7r), o0i = vaddq_f32(x1i, x7i);
        float32x4_t o2r = vsubq_f32(x1r, x7r), o2i = vsubq_f32(x1i, x7i);
        float32x4_t o1r = vaddq_f32(x1r, x7i), o1i = vsubq_f32(x1i, x7r);
        float32x4_t o3r = vsubq_f32(x1r, x7i), o3i = vaddq_f32(x1i, x7r);

        float32x4_t d1 = vsubq_f32(o1r, o1i), s1 = vaddq_f32(o1r, o1i);
        float32x4_t s3 = vaddq_f32(o3r, o3i), d3 = vsubq_f32(o3r, o3i);
        neon_store_4x4_stride8(dst_re + 8 * j + 0,
                               vaddq_f32(e0r, o0r),
                               vfmaq_f32(e1r, vc, d1),
                               vsubq_f32(e2r, o2i),
                               vfmsq_f32(e3r, vc, s3));
        neon_store_4x4_stride8(dst_re + 8 * j + 4,
                               vsubq_f32(e0r, o0r),
                               vfmsq_f32(e1r, vc, d1),
                               vaddq_f32(e2r, o2i),
                               vfmaq_f32(e3r, vc, s3));
        neon_store_4x4_stride8(dst_im + 8 * j + 0,
                               vaddq_f32(e0i, o0i),
                               vfmaq_f32(e1i, vc, s1),
                               vaddq_f32(e2i, o2r),
                               vfmaq_f32(e3i, vc, d3));
        neon_store_4x4_stride8(dst_im + 8 * j + 4,
                               vsubq_f32(e0i, o0i),
                               vfmsq_f32(e1i, vc, s1),
                               vsubq_f32(e2i, o2r),
                               vfmsq_f32(e3i, vc, d3));
    }
}

// Stage 1 when nz2 <= s (top 7/8 of MDCT spectrum is zero): only chunks 0 (even) and 7 (odd_rev) are non-zero.
static void fft_stage_r8_m1_prerot_q0(float *dst_re, float *dst_im, const float *in_even, const float *in_odd_rev,
                                      const float *tcos, const float *tsin, int s)
{
    const float32x4_t vc = vdupq_n_f32(0.70710678118654752440f);
    for (int j = 0; j < s; j += 4) {
        float32x4_t x0r, x0i, x7r, x7i;
        PREROT_EVEN(x0r, x0i, j + 0 * s);
        PREROT_ODD(x7r, x7i, j + 7 * s);
        float32x4_t cp = vmulq_f32(vc, vaddq_f32(x7r, x7i));
        float32x4_t cq = vmulq_f32(vc, vsubq_f32(x7i, x7r));
        neon_store_4x4_stride8(dst_re + 8 * j + 0,
                               vaddq_f32(x0r, x7r),
                               vaddq_f32(x0r, cp),
                               vaddq_f32(x0r, x7i),
                               vaddq_f32(x0r, cq));
        neon_store_4x4_stride8(dst_re + 8 * j + 4,
                               vsubq_f32(x0r, x7r),
                               vsubq_f32(x0r, cp),
                               vsubq_f32(x0r, x7i),
                               vsubq_f32(x0r, cq));
        neon_store_4x4_stride8(dst_im + 8 * j + 0,
                               vaddq_f32(x0i, x7i),
                               vaddq_f32(x0i, cq),
                               vsubq_f32(x0i, x7r),
                               vsubq_f32(x0i, cp));
        neon_store_4x4_stride8(dst_im + 8 * j + 4,
                               vsubq_f32(x0i, x7i),
                               vsubq_f32(x0i, cq),
                               vaddq_f32(x0i, x7r),
                               vaddq_f32(x0i, cp));
    }
}

#undef PREROT_ODD
#undef PREROT_EVEN
#undef PREROT_LOAD

// Stockham DIT radix-4 stage for m in {8, 32, 64}; tw points to packed [6][m] twiddle arrays.
static void fft_stage_r4(float *dst_re, float *dst_im, const float *src_re, const float *src_im,
                         const float *tw, int m, int s)
{
    const int ms = m * s;
    const float *tw1_re = tw + 0 * m, *tw1_im = tw + 1 * m;
    const float *tw2_re = tw + 2 * m, *tw2_im = tw + 3 * m;
    const float *tw3_re = tw + 4 * m, *tw3_im = tw + 5 * m;
    for (int j = 0; j < s; j++) {
        const float *sr0 = src_re + m * j, *si0 = src_im + m * j;
        float *dr0 = dst_re + 4 * m * j, *di0 = dst_im + 4 * m * j;
        for (int k = 0; k < m; k += 4) {
            float32x4_t x0r = vld1q_f32(sr0 + k),          x0i = vld1q_f32(si0 + k);
            float32x4_t a1r, a1i, a2r, a2i, a3r, a3i;
            NEON_CMUL(a1r, a1i, vld1q_f32(sr0 + ms + k),     vld1q_f32(si0 + ms + k),
                      vld1q_f32(tw1_re + k), vld1q_f32(tw1_im + k));
            NEON_CMUL(a2r, a2i, vld1q_f32(sr0 + 2 * ms + k), vld1q_f32(si0 + 2 * ms + k),
                      vld1q_f32(tw2_re + k), vld1q_f32(tw2_im + k));
            NEON_CMUL(a3r, a3i, vld1q_f32(sr0 + 3 * ms + k), vld1q_f32(si0 + 3 * ms + k),
                      vld1q_f32(tw3_re + k), vld1q_f32(tw3_im + k));
            float32x4_t y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i;
            NEON_RADIX4(y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i, x0r, x0i, a1r, a1i, a2r, a2i, a3r, a3i);
            vst1q_f32(dr0 + k,         y0r); vst1q_f32(di0 + k,         y0i);
            vst1q_f32(dr0 + m + k,     y1r); vst1q_f32(di0 + m + k,     y1i);
            vst1q_f32(dr0 + 2 * m + k, y2r); vst1q_f32(di0 + 2 * m + k, y2i);
            vst1q_f32(dr0 + 3 * m + k, y3r); vst1q_f32(di0 + 3 * m + k, y3i);
        }
    }
}

// Stockham DIT radix-8 stage for m=8 (used for N=64 with s=1 and N=256 with s=4).
// Splits even/odd radix-4 halves and stores pairs immediately to avoid NEON register spills.
// When pf_ov != 0 (s==4, 512-sample fused window path), paces 2 cache-line write prefetches per half-iter.
static void fft_stage_r8_m8(float *dst_re, float *dst_im, const float *src_re, const float *src_im, int s,
                            float *pf_ov)
{
    const int ms = 8 * s;
    const float32x4_t vc = vdupq_n_f32(0.70710678118654752440f);
    for (int j = 0; j < s; j++) {
        const float *sr0 = src_re + 8 * j, *si0 = src_im + 8 * j;
        float *dr0 = dst_re + 64 * j, *di0 = dst_im + 64 * j;
        for (int k = 0; k < 8; k += 4) {
            if (pf_ov != 0) {
                __builtin_prefetch(pf_ov + 64 * j + 8 * k + 0, 1, 1);
                __builtin_prefetch(pf_ov + 64 * j + 8 * k + 16, 1, 1);
            }
            float32x4_t a0r = vld1q_f32(sr0 + k), a0i = vld1q_f32(si0 + k);
            float32x4_t a2r, a2i, a4r, a4i, a6r, a6i;
            NEON_CMUL(a2r, a2i, vld1q_f32(sr0 + 2 * ms + k), vld1q_f32(si0 + 2 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[1] + k), vld1q_f32(g_tw_r8_m8_im[1] + k));
            NEON_CMUL(a4r, a4i, vld1q_f32(sr0 + 4 * ms + k), vld1q_f32(si0 + 4 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[3] + k), vld1q_f32(g_tw_r8_m8_im[3] + k));
            NEON_CMUL(a6r, a6i, vld1q_f32(sr0 + 6 * ms + k), vld1q_f32(si0 + 6 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[5] + k), vld1q_f32(g_tw_r8_m8_im[5] + k));
            float32x4_t e0r, e0i, e1r, e1i, e2r, e2i, e3r, e3i;
            NEON_RADIX4(e0r, e0i, e1r, e1i, e2r, e2i, e3r, e3i,
                        a0r, a0i, a2r, a2i, a4r, a4i, a6r, a6i);

            float32x4_t a1r, a1i, a3r, a3i, a5r, a5i, a7r, a7i;
            NEON_CMUL(a1r, a1i, vld1q_f32(sr0 + 1 * ms + k), vld1q_f32(si0 + 1 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[0] + k), vld1q_f32(g_tw_r8_m8_im[0] + k));
            NEON_CMUL(a3r, a3i, vld1q_f32(sr0 + 3 * ms + k), vld1q_f32(si0 + 3 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[2] + k), vld1q_f32(g_tw_r8_m8_im[2] + k));
            NEON_CMUL(a5r, a5i, vld1q_f32(sr0 + 5 * ms + k), vld1q_f32(si0 + 5 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[4] + k), vld1q_f32(g_tw_r8_m8_im[4] + k));
            NEON_CMUL(a7r, a7i, vld1q_f32(sr0 + 7 * ms + k), vld1q_f32(si0 + 7 * ms + k),
                      vld1q_f32(g_tw_r8_m8_re[6] + k), vld1q_f32(g_tw_r8_m8_im[6] + k));
            float32x4_t o0r, o0i, o1r, o1i, o2r, o2i, o3r, o3i;
            NEON_RADIX4(o0r, o0i, o1r, o1i, o2r, o2i, o3r, o3i,
                        a1r, a1i, a3r, a3i, a5r, a5i, a7r, a7i);

            vst1q_f32(dr0 +  0 + k, vaddq_f32(e0r, o0r)); vst1q_f32(di0 +  0 + k, vaddq_f32(e0i, o0i));
            vst1q_f32(dr0 + 32 + k, vsubq_f32(e0r, o0r)); vst1q_f32(di0 + 32 + k, vsubq_f32(e0i, o0i));
            float32x4_t d1 = vsubq_f32(o1r, o1i), s1 = vaddq_f32(o1r, o1i);
            vst1q_f32(dr0 +  8 + k, vfmaq_f32(e1r, vc, d1)); vst1q_f32(di0 +  8 + k, vfmaq_f32(e1i, vc, s1));
            vst1q_f32(dr0 + 40 + k, vfmsq_f32(e1r, vc, d1)); vst1q_f32(di0 + 40 + k, vfmsq_f32(e1i, vc, s1));
            vst1q_f32(dr0 + 16 + k, vsubq_f32(e2r, o2i)); vst1q_f32(di0 + 16 + k, vaddq_f32(e2i, o2r));
            vst1q_f32(dr0 + 48 + k, vaddq_f32(e2r, o2i)); vst1q_f32(di0 + 48 + k, vsubq_f32(e2i, o2r));
            float32x4_t s3 = vaddq_f32(o3r, o3i), d3 = vsubq_f32(o3r, o3i);
            vst1q_f32(dr0 + 24 + k, vfmsq_f32(e3r, vc, s3)); vst1q_f32(di0 + 24 + k, vfmaq_f32(e3i, vc, d3));
            vst1q_f32(dr0 + 56 + k, vfmaq_f32(e3r, vc, s3)); vst1q_f32(di0 + 56 + k, vfmsq_f32(e3i, vc, d3));
        }
    }
}

// Fused final Stockham DIT radix-4 stage (s == 1, m in {8, 32, 64}) + IMDCT post-rotation directly into output.
// Splits mirror butterfly kr into (t0, t2) -> (y0, y2) and (t1, t3) -> (y1, y3) to stay below 24 live NEON regs.
static void fft_stage_r4_postrot(float *output, const float *src_re, const float *src_im,
                                 const float *tw, const mdct_table *md, int m)
{
    const float *tw1_re = tw + 0 * m, *tw1_im = tw + 1 * m;
    const float *tw2_re = tw + 2 * m, *tw2_im = tw + 3 * m;
    const float *tw3_re = tw + 4 * m, *tw3_im = tw + 5 * m;
    const float *tcos = md->tcos, *tsin = md->tsin;
    for (int k = 0; k < m / 2; k += 4) {
        // Butterfly k: indices k, m+k, 2m+k, 3m+k
        float32x4_t x0r = vld1q_f32(src_re + k), x0i = vld1q_f32(src_im + k);
        float32x4_t a1r, a1i, a2r, a2i, a3r, a3i;
        NEON_CMUL(a1r, a1i, vld1q_f32(src_re + m + k), vld1q_f32(src_im + m + k),
                  vld1q_f32(tw1_re + k), vld1q_f32(tw1_im + k));
        NEON_CMUL(a2r, a2i, vld1q_f32(src_re + 2 * m + k), vld1q_f32(src_im + 2 * m + k),
                  vld1q_f32(tw2_re + k), vld1q_f32(tw2_im + k));
        NEON_CMUL(a3r, a3i, vld1q_f32(src_re + 3 * m + k), vld1q_f32(src_im + 3 * m + k),
                  vld1q_f32(tw3_re + k), vld1q_f32(tw3_im + k));
        float32x4_t y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i;
        NEON_RADIX4(y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i, x0r, x0i, a1r, a1i, a2r, a2i, a3r, a3i);

        float32x4_t rp0, ip0, rp1, ip1, rp2, ip2, rp3, ip3;
        NEON_CMUL(rp0, ip0, y0i, y0r, vld1q_f32(tsin + k), vld1q_f32(tcos + k));
        NEON_CMUL(rp1, ip1, y1i, y1r, vld1q_f32(tsin + m + k), vld1q_f32(tcos + m + k));
        NEON_CMUL(rp2, ip2, y2i, y2r, vld1q_f32(tsin + 2 * m + k), vld1q_f32(tcos + 2 * m + k));
        NEON_CMUL(rp3, ip3, y3i, y3r, vld1q_f32(tsin + 3 * m + k), vld1q_f32(tcos + 3 * m + k));

        // Mirror butterfly kr = m - 4 - k: split into (t0, t2) and (t1, t3) halves to avoid register spills.
        const int kr = m - 4 - k;
        x0r = vld1q_f32(src_re + kr);
        x0i = vld1q_f32(src_im + kr);
        NEON_CMUL(a2r, a2i, vld1q_f32(src_re + 2 * m + kr), vld1q_f32(src_im + 2 * m + kr),
                  vld1q_f32(tw2_re + kr), vld1q_f32(tw2_im + kr));
        float32x4_t t0r = vaddq_f32(x0r, a2r), t0i = vaddq_f32(x0i, a2i);
        float32x4_t t1r = vsubq_f32(x0r, a2r), t1i = vsubq_f32(x0i, a2i);
        NEON_CMUL(a1r, a1i, vld1q_f32(src_re + m + kr), vld1q_f32(src_im + m + kr),
                  vld1q_f32(tw1_re + kr), vld1q_f32(tw1_im + kr));
        NEON_CMUL(a3r, a3i, vld1q_f32(src_re + 3 * m + kr), vld1q_f32(src_im + 3 * m + kr),
                  vld1q_f32(tw3_re + kr), vld1q_f32(tw3_im + kr));
        float32x4_t t2r = vaddq_f32(a1r, a3r), t2i = vaddq_f32(a1i, a3i);
        float32x4_t t3r = vsubq_f32(a1r, a3r), t3i = vsubq_f32(a1i, a3i);

        float32x4_t rq, iq;
        // Pair (kr, 3m + k) from y0 = t0 + t2
        NEON_CMUL(rq, iq, vaddq_f32(t0i, t2i), vaddq_f32(t0r, t2r), vld1q_f32(tsin + kr), vld1q_f32(tcos + kr));
        {
            float32x4x2_t oa = {{rq, neon_rev4(ip3)}};
            float32x4x2_t ob = {{rp3, neon_rev4(iq)}};
            vst2q_f32(output + 2 * kr, oa);
            vst2q_f32(output + 2 * (3 * m + k), ob);
        }
        // Pair (m + k, 2m + kr) from y2 = t0 - t2 (frees t0, t2, rp1, ip1)
        NEON_CMUL(rq, iq, vsubq_f32(t0i, t2i), vsubq_f32(t0r, t2r), vld1q_f32(tsin + 2 * m + kr), vld1q_f32(tcos + 2 * m + kr));
        {
            float32x4x2_t oa = {{rp1, neon_rev4(iq)}};
            float32x4x2_t ob = {{rq, neon_rev4(ip1)}};
            vst2q_f32(output + 2 * (m + k), oa);
            vst2q_f32(output + 2 * (2 * m + kr), ob);
        }
        // Pair (m + kr, 2m + k) from y1 = (t1r - t3i, t1i + t3r)
        NEON_CMUL(rq, iq, vaddq_f32(t1i, t3r), vsubq_f32(t1r, t3i), vld1q_f32(tsin + m + kr), vld1q_f32(tcos + m + kr));
        {
            float32x4x2_t oa = {{rq, neon_rev4(ip2)}};
            float32x4x2_t ob = {{rp2, neon_rev4(iq)}};
            vst2q_f32(output + 2 * (m + kr), oa);
            vst2q_f32(output + 2 * (2 * m + k), ob);
        }
        // Pair (k, 3m + kr) from y3 = (t1r + t3i, t1i - t3r)
        NEON_CMUL(rq, iq, vsubq_f32(t1i, t3r), vaddq_f32(t1r, t3i), vld1q_f32(tsin + 3 * m + kr), vld1q_f32(tcos + 3 * m + kr));
        {
            float32x4x2_t oa = {{rp0, neon_rev4(iq)}};
            float32x4x2_t ob = {{rq, neon_rev4(ip0)}};
            vst2q_f32(output + 2 * k, oa);
            vst2q_f32(output + 2 * (3 * m + kr), ob);
        }
    }
}

// Fused final radix-4 (m=64, N=256) + IMDCT post-rotation + 256-sample sine-window overlap-add directly into
// dst[0..511] and in-place ov[0..255] update (eliminates cf[0..511] roundtrip and overlap memcpy for 512-sample frames).
static inline void window_8_fused(float *dst, float *ov, const float *win, const float *win_rev,
                                  int cf_off, int ov_off, float32x4_t cf_e, float32x4_t cf_o_unrev,
                                  float32x4_t ov_e, float32x4_t ov_o_unrev)
{
    float32x4_t s0a = vld1q_f32(ov + ov_off + 0);
    float32x4_t s0b = vld1q_f32(ov + ov_off + 4);
    float32x4_t wia = vld1q_f32(win + ov_off + 0);
    float32x4_t wib = vld1q_f32(win + ov_off + 4);
    float32x4_t wja = vld1q_f32(win_rev + ov_off + 0);
    float32x4_t wjb = vld1q_f32(win_rev + ov_off + 4);
    // Reversing interleaved (cf_e, rev4(cf_o_unrev)) yields zip1/zip2 of (cf_o_unrev, rev4(cf_e)).
    float32x4_t rev_e = neon_rev4(cf_e);
    float32x4_t s1a = vzip1q_f32(cf_o_unrev, rev_e);
    float32x4_t s1b = vzip2q_f32(cf_o_unrev, rev_e);
    float32x4_t dia = vfmsq_f32(vmulq_f32(s0a, wja), s1a, wia);
    float32x4_t dib = vfmsq_f32(vmulq_f32(s0b, wjb), s1b, wib);
    float32x4_t dja = vfmaq_f32(vmulq_f32(s0a, wia), s1a, wja);
    float32x4_t djb = vfmaq_f32(vmulq_f32(s0b, wib), s1b, wjb);
    vst1q_f32(dst + ov_off + 0, dia);
    vst1q_f32(dst + ov_off + 4, dib);
    vst1q_f32(dst + 256 + cf_off + 4, neon_rev4(dja));
    vst1q_f32(dst + 256 + cf_off + 0, neon_rev4(djb));
    float32x4x2_t ob = {{ov_e, neon_rev4(ov_o_unrev)}};
    vst2q_f32(ov + ov_off, ob);
}

static void fft_stage_r4_postrot_window512(float *dst, float *ov, const float *src_re, const float *src_im,
                                           const mdct_table *md)
{
    const int m = 64;
    const float *tw1_re = g_tw_r4_m64[0], *tw1_im = g_tw_r4_m64[1];
    const float *tw2_re = g_tw_r4_m64[2], *tw2_im = g_tw_r4_m64[3];
    const float *tw3_re = g_tw_r4_m64[4], *tw3_im = g_tw_r4_m64[5];
    const float *tcos = md->tcos, *tsin = md->tsin;
    const float *win = g_windows[3], *win_rev = g_windows_rev[3];
    // Warm up the 4 cold lower-half cache lines of dst (stream.samples) for k=0,4; hardware write-streaming
    // does not trigger on 4 interleaved 32-byte streams, so paced write-intent prefetches avoid RFO stalls.
    __builtin_prefetch(dst + 0, 1, 1);
    __builtin_prefetch(dst + 112, 1, 1);
    __builtin_prefetch(dst + 128, 1, 1);
    __builtin_prefetch(dst + 240, 1, 1);
    for (int k = 0; k < 32; k += 4) {
        const int kr = m - 4 - k;
        if ((k & 4) == 0) {
            __builtin_prefetch(dst + 256 + 2 * k, 1, 1);
            __builtin_prefetch(dst + 256 + 2 * kr - 8, 1, 1);
            __builtin_prefetch(dst + 256 + 128 + 2 * k, 1, 1);
            __builtin_prefetch(dst + 256 + 128 + 2 * kr - 8, 1, 1);
        } else if (k + 4 < 32) {
            int kn = k + 4;
            int krn = m - 4 - kn;
            __builtin_prefetch(dst + 2 * kn, 1, 1);
            __builtin_prefetch(dst + 2 * krn - 8, 1, 1);
            __builtin_prefetch(dst + 128 + 2 * kn, 1, 1);
            __builtin_prefetch(dst + 128 + 2 * krn - 8, 1, 1);
        }
        float32x4_t x0r = vld1q_f32(src_re + k), x0i = vld1q_f32(src_im + k);
        float32x4_t a1r, a1i, a2r, a2i, a3r, a3i;
        NEON_CMUL(a1r, a1i, vld1q_f32(src_re + m + k), vld1q_f32(src_im + m + k),
                  vld1q_f32(tw1_re + k), vld1q_f32(tw1_im + k));
        NEON_CMUL(a2r, a2i, vld1q_f32(src_re + 2 * m + k), vld1q_f32(src_im + 2 * m + k),
                  vld1q_f32(tw2_re + k), vld1q_f32(tw2_im + k));
        NEON_CMUL(a3r, a3i, vld1q_f32(src_re + 3 * m + k), vld1q_f32(src_im + 3 * m + k),
                  vld1q_f32(tw3_re + k), vld1q_f32(tw3_im + k));
        float32x4_t y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i;
        NEON_RADIX4(y0r, y0i, y1r, y1i, y2r, y2i, y3r, y3i, x0r, x0i, a1r, a1i, a2r, a2i, a3r, a3i);

        float32x4_t rp0, ip0, rp1, ip1, rp2, ip2, rp3, ip3;
        NEON_CMUL(rp0, ip0, y0i, y0r, vld1q_f32(tsin + k), vld1q_f32(tcos + k));
        NEON_CMUL(rp1, ip1, y1i, y1r, vld1q_f32(tsin + m + k), vld1q_f32(tcos + m + k));
        NEON_CMUL(rp2, ip2, y2i, y2r, vld1q_f32(tsin + 2 * m + k), vld1q_f32(tcos + 2 * m + k));
        NEON_CMUL(rp3, ip3, y3i, y3r, vld1q_f32(tsin + 3 * m + k), vld1q_f32(tcos + 3 * m + k));

        // Split mirror butterfly kr into (t0, t2) -> (y0, y2) and (t1, t3) -> (y1, y3) to stay below 24 NEON regs.
        x0r = vld1q_f32(src_re + kr);
        x0i = vld1q_f32(src_im + kr);
        NEON_CMUL(a2r, a2i, vld1q_f32(src_re + 2 * m + kr), vld1q_f32(src_im + 2 * m + kr),
                  vld1q_f32(tw2_re + kr), vld1q_f32(tw2_im + kr));
        float32x4_t t0r = vaddq_f32(x0r, a2r), t0i = vaddq_f32(x0i, a2i);
        float32x4_t t1r = vsubq_f32(x0r, a2r), t1i = vsubq_f32(x0i, a2i);
        NEON_CMUL(a1r, a1i, vld1q_f32(src_re + m + kr), vld1q_f32(src_im + m + kr),
                  vld1q_f32(tw1_re + kr), vld1q_f32(tw1_im + kr));
        NEON_CMUL(a3r, a3i, vld1q_f32(src_re + 3 * m + kr), vld1q_f32(src_im + 3 * m + kr),
                  vld1q_f32(tw3_re + kr), vld1q_f32(tw3_im + kr));
        float32x4_t t2r = vaddq_f32(a1r, a3r), t2i = vaddq_f32(a1i, a3i);
        float32x4_t t3r = vsubq_f32(a1r, a3r), t3i = vsubq_f32(a1i, a3i);

        float32x4_t rq, iq;
        // Pair 1 (y0 = t0 + t2): cf_off = 2*kr, ov_off = 128 + 2*k (frees rp3, ip3)
        NEON_CMUL(rq, iq, vaddq_f32(t0i, t2i), vaddq_f32(t0r, t2r), vld1q_f32(tsin + kr), vld1q_f32(tcos + kr));
        window_8_fused(dst, ov, win, win_rev, 2 * kr, 128 + 2 * k, rq, ip3, rp3, iq);
        // Pair 3 (y2 = t0 - t2): cf_off = 2*(m + k), ov_off = 2*kr (frees t0, t2, rp1, ip1)
        NEON_CMUL(rq, iq, vsubq_f32(t0i, t2i), vsubq_f32(t0r, t2r), vld1q_f32(tsin + 2 * m + kr), vld1q_f32(tcos + 2 * m + kr));
        window_8_fused(dst, ov, win, win_rev, 2 * (m + k), 2 * kr, rp1, iq, rq, ip1);
        // Pair 2 (y1 = (t1r - t3i, t1i + t3r)): cf_off = 2*(m + kr), ov_off = 2*k (frees rp2, ip2)
        NEON_CMUL(rq, iq, vaddq_f32(t1i, t3r), vsubq_f32(t1r, t3i), vld1q_f32(tsin + m + kr), vld1q_f32(tcos + m + kr));
        window_8_fused(dst, ov, win, win_rev, 2 * (m + kr), 2 * k, rq, ip2, rp2, iq);
        // Pair 4 (y3 = (t1r + t3i, t1i - t3r)): cf_off = 2*k, ov_off = 2*(m + kr)
        NEON_CMUL(rq, iq, vsubq_f32(t1i, t3r), vaddq_f32(t1r, t3i), vld1q_f32(tsin + 3 * m + kr), vld1q_f32(tcos + 3 * m + kr));
        window_8_fused(dst, ov, win, win_rev, 2 * k, 2 * (m + kr), rp0, iq, rq, ip0);
    }
}

static void imdct_half_split_window512(const mdct_table *m, float *dst, float *ov,
                                       float *in_even, float *in_odd_rev, float *scratch, int nz2)
{
    const int s = 32;
    float *const b_re = scratch;
    float *const b_im = scratch + 256;

    if (nz2 <= s)
        fft_stage_r8_m1_prerot_q0(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);
    else if (nz2 <= 2 * s)
        fft_stage_r8_m1_prerot_q1(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);
    else if (nz2 <= 4 * s)
        fft_stage_r8_m1_prerot_half(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);
    else
        fft_stage_r8_m1_prerot(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);

    fft_stage_r8_m8(in_even, in_odd_rev, b_re, b_im, 4, ov);
    fft_stage_r4_postrot_window512(dst, ov, in_even, in_odd_rev, m);
}

// Fast direct windowing for a silent 512-sample subframe (cf == 0): windows ov into dst and zeroes ov.
static void vector_fmul_window_zero512(float *dst, float *ov)
{
    const float *win = g_windows[3], *win_rev = g_windows_rev[3];
    const float32x4_t vzero = vdupq_n_f32(0.0f);
    float *dst_hi = dst + 256;
    for (int k = 0; k < 256; k += 8) {
        int j0 = 252 - k;
        int j1 = 248 - k;
        float32x4_t s0a = vld1q_f32(ov + k + 0);
        float32x4_t s0b = vld1q_f32(ov + k + 4);
        vst1q_f32(ov + k + 0, vzero);
        vst1q_f32(ov + k + 4, vzero);
        float32x4_t wia = vld1q_f32(win + k + 0);
        float32x4_t wib = vld1q_f32(win + k + 4);
        float32x4_t wja = vld1q_f32(win_rev + k + 0);
        float32x4_t wjb = vld1q_f32(win_rev + k + 4);
        vst1q_f32(dst + k + 0, vmulq_f32(s0a, wja));
        vst1q_f32(dst + k + 4, vmulq_f32(s0b, wjb));
        vst1q_f32(dst_hi + j0, neon_rev4(vmulq_f32(s0a, wia)));
        vst1q_f32(dst_hi + j1, neon_rev4(vmulq_f32(s0b, wib)));
    }
}

// ff_imdct_half: fused pre-rotation + Stockham radix-8/4 FFT + fused final post-rotation.
// Reuses hot output (2*n4 floats) as Stage 1 scratch for n4 >= 64 and in_even/in_odd_rev for Stage 2 (zero stack alloc).
static void imdct_half_split(const mdct_table *m, float *output, float *in_even, float *in_odd_rev, int nz2)
{
    const int n4 = 1 << (m->bits - 2);
    const int s = n4 >> 3;
    float b32[64] __attribute__((aligned(16)));
    float *const b_re = (n4 >= 64) ? output : b32;
    float *const b_im = b_re + n4;

    if (nz2 <= s)
        fft_stage_r8_m1_prerot_q0(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);
    else if (nz2 <= 2 * s)
        fft_stage_r8_m1_prerot_q1(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);
    else if (nz2 <= 4 * s)
        fft_stage_r8_m1_prerot_half(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);
    else
        fft_stage_r8_m1_prerot(b_re, b_im, in_even, in_odd_rev, m->tcos, m->tsin, s);

    switch (n4) {
    case 256:
        fft_stage_r8_m8(in_even, in_odd_rev, b_re, b_im, 4, 0);
        fft_stage_r4_postrot(output, in_even, in_odd_rev, &g_tw_r4_m64[0][0], m, 64);
        break;
    case 128:
        fft_stage_r4(in_even, in_odd_rev, b_re, b_im, &g_tw_r4_m8[0][0], 8, 4);
        fft_stage_r4_postrot(output, in_even, in_odd_rev, &g_tw_r4_m32[0][0], m, 32);
        break;
    case 64:
        fft_stage_r8_m8(in_even, in_odd_rev, b_re, b_im, 1, 0);
        for (int k = 0; k < 32; k += 4) {
            int ia = 32 - k - 4, ib = 32 + k;
            float32x4_t ar = vld1q_f32(in_even + ia), ai = vld1q_f32(in_odd_rev + ia);
            float32x4_t ac = vld1q_f32(m->tcos + ia), as = vld1q_f32(m->tsin + ia);
            float32x4_t r0, i1;
            NEON_CMUL(r0, i1, ai, ar, as, ac);
            float32x4_t br = vld1q_f32(in_even + ib), bi = vld1q_f32(in_odd_rev + ib);
            float32x4_t bc = vld1q_f32(m->tcos + ib), bs = vld1q_f32(m->tsin + ib);
            float32x4_t r1, i0;
            NEON_CMUL(r1, i0, bi, br, bs, bc);
            float32x4x2_t oa = {{r0, neon_rev4(i0)}};
            float32x4x2_t ob = {{r1, neon_rev4(i1)}};
            vst2q_f32(output + 2 * ia, oa);
            vst2q_f32(output + 2 * ib, ob);
        }
        break;
    default: // 32
        fft_stage_r4_postrot(output, b_re, b_im, &g_tw_r4_m8[0][0], m, 8);
        break;
    }
}

static inline void neon_zero_f32_aligned(float *dst, int count)
{
    const float32x4_t vzero = vdupq_n_f32(0.0f);
    int i = 0;
    for (; i + 16 <= count; i += 16) {
        vst1q_f32(dst + i + 0, vzero);
        vst1q_f32(dst + i + 4, vzero);
        vst1q_f32(dst + i + 8, vzero);
        vst1q_f32(dst + i + 12, vzero);
    }
    for (; i + 4 <= count; i += 4)
        vst1q_f32(dst + i, vzero);
}

// float_dsp vector_fmul_window_c (NEON 2x unrolled with pre-reversed windows: len is always 32..256)
static void vector_fmul_window(float *dst, const float *src0, const float *src1, const float *win,
                               const float *win_rev, int len)
{
    float *dst_lo = dst;
    float *dst_hi = dst + len;
    for (int k = 0; k < len; k += 8) {
        int j0 = len - 4 - k;
        int j1 = len - 8 - k;
        float32x4_t s0a = vld1q_f32(src0 + k + 0);
        float32x4_t s0b = vld1q_f32(src0 + k + 4);
        float32x4_t s1a = neon_rev4(vld1q_f32(src1 + j0));
        float32x4_t s1b = neon_rev4(vld1q_f32(src1 + j1));
        float32x4_t wia = vld1q_f32(win + k + 0);
        float32x4_t wib = vld1q_f32(win + k + 4);
        float32x4_t wja = vld1q_f32(win_rev + k + 0);
        float32x4_t wjb = vld1q_f32(win_rev + k + 4);
        float32x4_t dia = vfmsq_f32(vmulq_f32(s0a, wja), s1a, wia);
        float32x4_t dib = vfmsq_f32(vmulq_f32(s0b, wjb), s1b, wib);
        float32x4_t dja = vfmaq_f32(vmulq_f32(s0a, wia), s1a, wja);
        float32x4_t djb = vfmaq_f32(vmulq_f32(s0b, wib), s1b, wjb);
        vst1q_f32(dst_lo + k + 0, dia);
        vst1q_f32(dst_lo + k + 4, dib);
        vst1q_f32(dst_hi + j0, neon_rev4(dja));
        vst1q_f32(dst_hi + j1, neon_rev4(djb));
    }
}

#else

// In-place complex FFT of 2^bits points with exp(+2 pi i n k / N) (FFmpeg's inverse transform), unscaled.
static void fft_inverse(const mdct_table *m, float *z, int bits)
{
    int n = 1 << bits;
    for (int i = 0; i < n; i++) {
        int j = m->bit_reverse[i];
        if (j > i) {
            float re = z[2 * i], im = z[2 * i + 1];
            z[2 * i] = z[2 * j];
            z[2 * i + 1] = z[2 * j + 1];
            z[2 * j] = re;
            z[2 * j + 1] = im;
        }
    }
    for (int size = 2; size <= n; size <<= 1) {
        int half = size >> 1, stride = n / size;
        for (int start = 0; start < n; start += size) {
            for (int k = 0; k < half; k++) {
                float wr = m->twiddle_re[k * stride], wi = m->twiddle_im[k * stride];
                float *a = z + 2 * (start + k), *b = z + 2 * (start + k + half);
                float br = b[0] * wr - b[1] * wi;
                float bi = b[0] * wi + b[1] * wr;
                b[0] = a[0] - br;
                b[1] = a[1] - bi;
                a[0] += br;
                a[1] += bi;
            }
        }
    }
}

#define CMUL(dre, dim, are, aim, bre, bim) \
    do { \
        (dre) = (are) * (bre) - (aim) * (bim); \
        (dim) = (are) * (bim) + (aim) * (bre); \
    } while (0)

// ff_imdct_half_c: the middle half (n/2 samples) of the IMDCT of n/2 coefficients.
static void imdct_half(const mdct_table *m, float *output, const float *input)
{
    int n = 1 << m->bits, n2 = n >> 1, n4 = n >> 2, n8 = n >> 3;
    float *z = output; // n4 complex values
    const float *in1 = input, *in2 = input + n2 - 1;
    for (int k = 0; k < n4; k++) {
        CMUL(z[2 * k], z[2 * k + 1], *in2, *in1, m->tcos[k], m->tsin[k]);
        in1 += 2;
        in2 -= 2;
    }
    fft_inverse(m, z, m->bits - 2);
    for (int k = 0; k < n8; k++) {
        float r0, i0, r1, i1;
        float *a = z + 2 * (n8 - k - 1), *b = z + 2 * (n8 + k);
        CMUL(r0, i1, a[1], a[0], m->tsin[n8 - k - 1], m->tcos[n8 - k - 1]);
        CMUL(r1, i0, b[1], b[0], m->tsin[n8 + k], m->tcos[n8 + k]);
        a[0] = r0;
        a[1] = i0;
        b[0] = r1;
        b[1] = i1;
    }
}

// float_dsp vector_fmul_window_c
static void vector_fmul_window(float *dst, const float *src0, const float *src1, const float *win,
                               const float *win_rev, int len)
{
    (void)win_rev;
    dst += len;
    win += len;
    src0 += len;
    for (int i = -len, j = len - 1; i < 0; i++, j--) {
        float s0 = src0[i], s1 = src1[j], wi = win[i], wj = win[j];
        dst[i] = s0 * wj - s1 * wi;
        dst[j] = s0 * wi + s1 * wj;
    }
}

#endif

// ---- decoder state ------------------------------------------------------------------------------------------------
// Persistent xma_decoder holds only inter-frame overlap history (~2 KB total; ~1 KB touched for mono streams),
// keeping per-frame working state on the stack (permanently L1D-hot across all active voices).

#define XMA_MAX_NUM_SUBFRAMES 4
#define XMA_MIN_SUBFRAME_LEN 128
#define XMA_SUBFRAME_LEN_BITS 2

struct xma_decoder {
    unsigned sample_rate;
    int8_t nb_channels;
    uint8_t rate_idx;
    int16_t prev_block_len[XMA_CHANNELS];
    float overlap[XMA_CHANNELS][SAMPLES_PER_FRAME / 2] __attribute__((aligned(16)));
};

typedef struct channel_ctx {
    int16_t prev_block_len;
    uint8_t transmit_coefs;
    uint8_t num_subframes;
    uint16_t subframe_len[MAX_SUBFRAMES];
    uint16_t subframe_offset[MAX_SUBFRAMES];
    uint8_t cur_subframe;
    uint16_t decoded_samples;
    uint8_t grouped;
    int quant_step;
    int8_t reuse_sf;
    int8_t scale_factor_step;
    int max_scale_factor;
    int saved_max_sf;
    int16_t saved_scale_factors[2][MAX_BANDS];
    int8_t scale_factor_idx;
    int16_t *scale_factors;
    uint8_t table_idx;
    float *coeffs;
    uint16_t num_vec_coeffs;
    float out[CHANNEL_OUT_SIZE] __attribute__((aligned(16)));
} channel_ctx;

typedef struct channel_group {
    uint8_t num_channels;
    int8_t transform;
    int8_t transform_band[MAX_BANDS];
    float decorrelation_matrix[XMA_CHANNELS * XMA_CHANNELS];
    float *channel_data[XMA_CHANNELS];
} channel_group;

typedef struct xma_frame_ctx {
    int8_t nb_channels;
    const xma_rate_table *rt;
    bit_reader gb;
    int num_saved_bits;
    int subframe_offset;
    uint8_t drc_gain;
    int8_t parsed_all_subframes;
    int16_t subframe_len;
    int8_t channels_for_cur_subframe;
    int8_t channel_indexes_for_cur_subframe[XMA_CHANNELS];
    int8_t num_bands;
    int8_t transmit_num_vec_coeffs;
    const int16_t *cur_sfb_offsets;
    uint8_t table_idx;
    int8_t esc_len;
    uint8_t num_chgroups;
    channel_group chgroup[XMA_CHANNELS];
    channel_ctx channel[XMA_CHANNELS];
} xma_frame_ctx;

unsigned PORT_MS_ABI xma_decoder_size(void) { return (unsigned)sizeof(xma_decoder); }

void PORT_MS_ABI xma_decoder_reset(xma_decoder *s)
{
    for (int i = 0; i < s->nb_channels; i++) {
        memset(s->overlap[i], 0, sizeof(s->overlap[i]));
        s->prev_block_len[i] = SAMPLES_PER_FRAME;
    }
}

// decode_init for an XMA stream
int PORT_MS_ABI xma_decoder_init(xma_decoder *s, unsigned sample_rate, unsigned channels)
{
    if (s == 0 || sample_rate == 0 || channels < 1 || channels > XMA_CHANNELS)
        return 0;
    ensure_tables();
    s->sample_rate = sample_rate;
    s->nb_channels = (int8_t)channels;
    s->rate_idx = (uint8_t)get_rate_idx(sample_rate);
    xma_decoder_reset(s);
    return 1;
}

static int decode_subframe_length(xma_frame_ctx *s, int offset)
{
    int frame_len_shift = 0;
    if (offset == SAMPLES_PER_FRAME - XMA_MIN_SUBFRAME_LEN)
        return XMA_MIN_SUBFRAME_LEN;
    if (get_bits_left(&s->gb) < 1)
        return -1;
    if (get_bits1(&s->gb))
        frame_len_shift = 1 + (int)get_bits(&s->gb, XMA_SUBFRAME_LEN_BITS - 1);
    int subframe_len = SAMPLES_PER_FRAME >> frame_len_shift;
    if (subframe_len < XMA_MIN_SUBFRAME_LEN || subframe_len > SAMPLES_PER_FRAME)
        return -1;
    return subframe_len;
}

static int decode_tilehdr(xma_frame_ctx *s)
{
    uint16_t num_samples[XMA_CHANNELS] = {0};
    uint8_t contains_subframe[XMA_CHANNELS];
    int channels_for_cur_subframe = s->nb_channels;
    int fixed_channel_layout = 0;
    int min_channel_len = 0;

    for (int c = 0; c < s->nb_channels; c++)
        s->channel[c].num_subframes = 0;
    if (get_bits1(&s->gb))
        fixed_channel_layout = 1;
    do {
        for (int c = 0; c < s->nb_channels; c++) {
            if (num_samples[c] == min_channel_len) {
                if (fixed_channel_layout || channels_for_cur_subframe == 1 ||
                    (min_channel_len == SAMPLES_PER_FRAME - XMA_MIN_SUBFRAME_LEN))
                    contains_subframe[c] = 1;
                else
                    contains_subframe[c] = (uint8_t)get_bits1(&s->gb);
            } else {
                contains_subframe[c] = 0;
            }
        }
        int subframe_len = decode_subframe_length(s, min_channel_len);
        if (subframe_len <= 0)
            return -1;
        min_channel_len += subframe_len;
        for (int c = 0; c < s->nb_channels; c++) {
            channel_ctx *chan = &s->channel[c];
            if (contains_subframe[c]) {
                if (chan->num_subframes >= MAX_SUBFRAMES)
                    return -1;
                chan->subframe_len[chan->num_subframes] = (uint16_t)subframe_len;
                num_samples[c] += (uint16_t)subframe_len;
                ++chan->num_subframes;
                if (num_samples[c] > SAMPLES_PER_FRAME)
                    return -1;
            } else if (num_samples[c] <= min_channel_len) {
                if (num_samples[c] < min_channel_len) {
                    channels_for_cur_subframe = 0;
                    min_channel_len = num_samples[c];
                }
                ++channels_for_cur_subframe;
            }
        }
    } while (min_channel_len < SAMPLES_PER_FRAME);
    for (int c = 0; c < s->nb_channels; c++) {
        int offset = 0;
        for (int i = 0; i < s->channel[c].num_subframes; i++) {
            s->channel[c].subframe_offset[i] = (uint16_t)offset;
            offset += s->channel[c].subframe_len[i];
        }
    }
    return 0;
}

// decode_decorrelation_matrix is only reached for groups of more than two channels; an XMA stream has two at most.

static int decode_channel_transform(xma_frame_ctx *s)
{
    s->num_chgroups = 0;
    if (s->nb_channels > 1) {
        int remaining_channels = s->channels_for_cur_subframe;
        if (get_bits1(&s->gb))
            return -1; // "Channel transform bit": unsupported, as in FFmpeg
        for (s->num_chgroups = 0; remaining_channels && s->num_chgroups < s->channels_for_cur_subframe;
             s->num_chgroups++) {
            channel_group *chgroup = &s->chgroup[s->num_chgroups];
            float **channel_data = chgroup->channel_data;
            chgroup->num_channels = 0;
            chgroup->transform = 0;
            if (remaining_channels > 2) {
                return -1; // unreachable for two channels
            } else {
                chgroup->num_channels = (uint8_t)remaining_channels;
                for (int i = 0; i < s->channels_for_cur_subframe; i++) {
                    int channel_idx = s->channel_indexes_for_cur_subframe[i];
                    if (!s->channel[channel_idx].grouped)
                        *channel_data++ = s->channel[channel_idx].coeffs;
                    s->channel[channel_idx].grouped = 1;
                }
            }
            if (chgroup->num_channels == 2) {
                if (get_bits1(&s->gb)) {
                    if (get_bits1(&s->gb))
                        return -1; // "Unknown channel transform type"
                } else {
                    chgroup->transform = 1;
                    if (s->nb_channels == 2) {
                        chgroup->decorrelation_matrix[0] = 1.0f;
                        chgroup->decorrelation_matrix[1] = -1.0f;
                        chgroup->decorrelation_matrix[2] = 1.0f;
                        chgroup->decorrelation_matrix[3] = 1.0f;
                    } else {
                        chgroup->decorrelation_matrix[0] = 0.70703125f;
                        chgroup->decorrelation_matrix[1] = -0.70703125f;
                        chgroup->decorrelation_matrix[2] = 0.70703125f;
                        chgroup->decorrelation_matrix[3] = 0.70703125f;
                    }
                }
            }
            if (chgroup->transform) {
                if (!get_bits1(&s->gb)) {
                    for (int i = 0; i < s->num_bands; i++)
                        chgroup->transform_band[i] = (int8_t)get_bits1(&s->gb);
                } else {
                    memset(chgroup->transform_band, 1, (size_t)s->num_bands);
                }
            }
            remaining_channels -= chgroup->num_channels;
        }
    }
    return 0;
}

static unsigned get_large_val(bit_reader *gb)
{
    int n_bits = 8;
    if (get_bits1(gb)) {
        n_bits += 8;
        if (get_bits1(gb)) {
            n_bits += 8;
            if (get_bits1(gb))
                n_bits += 7;
        }
    }
    return get_bits(gb, n_bits);
}

#define REFILL64_REG() \
    do { \
        int _pos = base_pos - avail; \
        int _bo = _pos >> 3; \
        int _bit = _pos & 7; \
        if (__builtin_expect(_bo <= end_byte, 1)) { \
            uint64_t _w; \
            memcpy(&_w, base + _bo, 8); \
            cache = __builtin_bswap64(_w) << _bit; \
        } else { \
            cache = 0; \
        } \
        avail = 64 - _bit; \
        base_pos = (_pos & ~7) + 64; \
    } while (0)

// ff_wma_run_level_decode, version 1 (WMA Pro), on float coefficients.
// Caller zeroes ptr[offset .. block_len - 1] upfront; 10-bit baked-sign g_coef_rl_fast + 64-bit refill keeps
// the inner loop minimal with zero per-iteration zeroing branches.
static int run_level_decode(bit_reader *gb, int vlctable, float *ptr, int offset, int num_coefs,
                            int block_len, int frame_len_bits, int *written_end)
{
    const unsigned coef_mask = (unsigned)block_len - 1;
    const uint32_t *const fast_rl = g_coef_rl_fast[vlctable];
    const uint16_t *const sub = g_coef_vlc[vlctable].sub;
    const uint64_t *const rl_tab = g_coef_rl[vlctable];
    uint32_t *const uptr = (uint32_t *)ptr;
    const uint8_t *const base = gb->base;
    const int end_byte = gb->end_byte;
    uint64_t cache = gb->cache;
    int avail = gb->avail;
    int base_pos = gb->base_pos;
    const int start_offset = offset;
    const int limit = num_coefs - 1;
    int ret = 0;
    offset--; // pre-decremented so baked (run + 1) advances directly to write index in one add

    while (offset < limit) {
        if (__builtin_expect(avail < 11, 0))
            REFILL64_REG();
        uint32_t e = fast_rl[cache >> (64 - VLC_RL_BITS)];
        if (__builtin_expect((e & 0x10u) == 0u, 1)) {
            int off1 = offset + (int)((e >> 5) & 63u);
            uint32_t v1 = k_rl_f32[(e >> 15) & 31u];
            if (__builtin_expect(off1 < limit, 1)) {
                int total = (int)(e & 15u);
                offset = off1 + (int)((e >> 11) & 15u);
                cache <<= total;
                avail -= total;
                uptr[off1] = v1;
                uptr[offset & coef_mask] = k_rl_f32[(e >> 20) & 31u];
                continue;
            }
            int l1 = (int)((e >> 25) & 15u);
            offset = off1;
            cache <<= l1;
            avail -= l1;
            uptr[off1 & coef_mask] = v1;
            break;
        }
        uint32_t tag = e & 0x70u;
        if (tag == 0x70u) {
            if (__builtin_expect(avail < 24, 0))
                REFILL64_REG();
            int code = vlc_decode_sub_n(sub, VLC_RL_BITS, (uint16_t)(0x8000u | (e >> 16)), &cache, &avail);
            if (__builtin_expect(code > 1, 1)) {
                uint64_t rl = rl_tab[code];
                offset += (int)(rl >> 32);
                uint32_t sign = (uint32_t)((~cache) >> 32) & 0x80000000u;
                cache <<= 1;
                avail--;
                uptr[offset & coef_mask] = (uint32_t)rl ^ sign;
                continue;
            } else if (code == 1) {
                break; // EOB
            } else if (code < 0) {
                ret = -1;
                goto done;
            }
            // code == 0 falls through to escape below
        } else if (tag == 0x10u) {
            offset += (int)((e >> 8) & 0xFFu);
            cache <<= VLC_RL_BITS;
            uint32_t sign = (uint32_t)((~cache) >> 32) & 0x80000000u;
            cache <<= 1;
            avail -= VLC_RL_BITS + 1;
            uptr[offset & coef_mask] = (e & 0xFFFF0000u) | sign;
            continue;
        } else if (tag == 0x30u) {
            int len = (int)(e & 15u);
            cache <<= len;
            avail -= len;
            break; // EOB
        } else {
            int len = (int)(e & 15u);
            cache <<= len;
            avail -= len;
        }
        // Escape (code == 0)
        offset++;
        gb->cache = cache;
        gb->avail = avail;
        gb->base_pos = base_pos;
        int level = (int)get_large_val(gb);
        if (get_bits1(gb)) {
            if (get_bits1(gb)) {
                if (get_bits1(gb)) {
                    // Preserve gb state after the consumed escape bits (do not rewind via done:).
                    *written_end = block_len;
                    return -1;
                }
                offset += (int)get_bits(gb, frame_len_bits) + 4;
            } else {
                offset += (int)get_bits(gb, 2) + 1;
            }
        }
        int sign = (int)get_bits1(gb) - 1;
        ptr[offset & coef_mask] = (float)((level ^ sign) - sign);
        cache = gb->cache;
        avail = gb->avail;
        base_pos = gb->base_pos;
    }
    offset++;
    if (offset > num_coefs)
        ret = -1;
done:
    gb->cache = cache;
    gb->avail = avail;
    gb->base_pos = base_pos;
    if (ret == 0) {
        if (offset > start_offset)
            *written_end = offset;
    } else {
        *written_end = block_len;
    }
    return ret;
}

#define FAST_VLC_REG(dst_sym, vlc_tab) \
    do { \
        if (__builtin_expect(avail < 12, 0)) \
            REFILL64_REG(); \
        uint16_t _e = (vlc_tab).fast[cache >> (64 - VLC_FAST_BITS)]; \
        if (__builtin_expect((int16_t)_e >= 0, 1)) { \
            int _l = _e & 15; \
            (dst_sym) = _e >> 4; \
            cache <<= _l; \
            avail -= _l; \
        } else { \
            (dst_sym) = vlc_decode_sub((vlc_tab).sub, _e, &cache, &avail); \
        } \
    } while (0)

// Returns 4-aligned upper bound on non-zero coefficients in [0, subframe_len] (returns subframe_len on any error).
// skip_zero_mode: 0 = always zero full tail; 1 = skip dead tail on immediate EOB if non-silent; 2 = also skip if silent.
static int decode_coeffs(xma_frame_ctx *s, int c, int skip_zero_mode)
{
    channel_ctx *ci = &s->channel[c];
    bit_reader *gb = &s->gb;
    float *const coeffs = ci->coeffs;
    uint32_t *const ucoeffs = (uint32_t *)coeffs;
    const int subframe_len = s->subframe_len;
    const int zero_thresh = subframe_len >> 8;
    const int num_vec = ci->num_vec_coeffs;
    const int transmit_num_vec = s->transmit_num_vec_coeffs;
    int rl_mode = 0, cur_coeff = 0, num_zeros = 0, last_nz = 0;
    int vlctable = (int)get_bits1(gb);

    const uint8_t *const base = gb->base;
    const int end_byte = gb->end_byte;
    uint64_t cache = gb->cache;
    int avail = gb->avail;
    int base_pos = gb->base_pos;

    while ((transmit_num_vec || !rl_mode) && (cur_coeff + 3 < num_vec)) {
        // One refill check covers vec4 leaf (<=14), vec4 subtable (<=18), and vec4 escape fast path (1+9+9+4=23).
        if (__builtin_expect(avail < 23, 0))
            REFILL64_REG();
        // Leading bit 0 is always vec4 escape (symbol 126, 1 bit); leading bit 1 indexes merged 9-bit vec4 table.
        if ((int64_t)cache < 0) {
            uint32_t ve = g_vec4_fast[(cache >> (64 - 1 - VLC_FAST_BITS)) & ((1u << VLC_FAST_BITS) - 1u)];
            if (__builtin_expect((int32_t)ve >= 0, 1)) {
                // Branchless for all symbols including (0,0,0,0): imax == 4 > zero_thresh (<= 2) guarantees rl_mode = 1.
                int l1 = (int)(ve & 15u);
                int total = (int)((ve >> 4) & 15u);
                int idx = (int)((ve >> 21) & 127u);
                uint32_t s4 = (uint32_t)((cache << l1) >> 60);
                cache <<= total;
                avail -= total;
                uint64_t f01 = g_vec4_fvals64[idx][0], f23 = g_vec4_fvals64[idx][1];
                uint64_t sm = g_vec4_smask[((ve >> 4) & 0xF0u) | s4];
                uint64_t t01 = sm << 31, t23 = sm << 29;
                uint64_t s01 = (t01 | (t01 << 31)) & 0x8000000080000000ull;
                uint64_t s23 = (t23 | (t23 << 31)) & 0x8000000080000000ull;
                uint64_t o01 = f01 ^ s01;
                uint64_t o23 = f23 ^ s23;
                memcpy(coeffs + cur_coeff + 0, &o01, 8);
                memcpy(coeffs + cur_coeff + 2, &o23, 8);
                int lead = (int)((ve >> 12) & 7u);
                int trail = (int)((ve >> 15) & 7u);
                int imax = (int)((ve >> 18) & 7u);
                rl_mode |= ((num_zeros + lead > zero_thresh) | (imax > zero_thresh));
                num_zeros = trail;
                cur_coeff += 4;
                if ((ve & 0xF00u) != 0u)
                    last_nz = cur_coeff;
            } else {
                uint64_t sub_c = cache << 1;
                int sub_a = avail - 1;
                int idx = vlc_decode_sub(g_vec4_vlc.sub, (uint16_t)(0x8000u | (ve & 0x7FFFu)), &sub_c, &sub_a);
                if (__builtin_expect(idx < 0, 0)) {
                    memset(coeffs + cur_coeff, 0, sizeof(*coeffs) * (size_t)(subframe_len - cur_coeff));
                    gb->cache = cache;
                    gb->avail = avail;
                    gb->base_pos = base_pos;
                    return subframe_len;
                }
                cache = sub_c;
                avail = sub_a;
                uint32_t meta = g_vec4_meta[idx];
                int pop = (int)((meta >> 4) & 15u);
                int lead = (int)((meta >> 8) & 15u);
                int trail = (int)((meta >> 12) & 15u);
                int imax = (int)((meta >> 16) & 15u);
                uint32_t s4 = (uint32_t)(cache >> 60);
                uint64_t f01 = g_vec4_fvals64[idx][0], f23 = g_vec4_fvals64[idx][1];
                uint64_t sm = g_vec4_smask[((meta & 15u) << 4) | s4];
                uint64_t t01 = sm << 31, t23 = sm << 29;
                uint64_t s01 = (t01 | (t01 << 31)) & 0x8000000080000000ull;
                uint64_t s23 = (t23 | (t23 << 31)) & 0x8000000080000000ull;
                uint64_t o01 = f01 ^ s01;
                uint64_t o23 = f23 ^ s23;
                memcpy(coeffs + cur_coeff + 0, &o01, 8);
                memcpy(coeffs + cur_coeff + 2, &o23, 8);
                cache <<= pop;
                avail -= pop;
                rl_mode |= ((num_zeros + lead > zero_thresh) | (imax > zero_thresh));
                num_zeros = trail;
                cur_coeff += 4;
                last_nz = cur_coeff;
            }
        } else {
            // vec4 escape (symbol 126): consume leading 0 bit and decode two vec2 pairs (avail >= 22 left).
            cache <<= 1;
            avail--;
            uint32_t e0 = g_vec2_fast[cache >> (64 - VLC_FAST_BITS)];
            uint32_t vals[4];
            int start_i = 0;
            uint32_t cur_e = e0;
            if (__builtin_expect((int32_t)e0 >= 0, 1)) {
                int l0 = (int)(e0 & 15u);
                cache <<= l0;
                avail -= l0;
                uint32_t e1 = g_vec2_fast[cache >> (64 - VLC_FAST_BITS)];
                if (__builtin_expect((int32_t)e1 >= 0, 1)) {
                    int l1 = (int)(e1 & 15u);
                    cache <<= l1;
                    avail -= l1;
                    uint32_t nz_mask = ((e0 >> 4) & 3u) | (((e1 >> 4) & 3u) << 2);
                    if (__builtin_expect(nz_mask == 0xFu, 1)) {
                        // All 4 values non-zero: extract 4 sign bits directly from ~cache (skips g_vec4_smask load).
                        uint64_t ns = ~cache;
                        cache <<= 4;
                        avail -= 4;
                        uint32_t c0 = (e0 & 0x7FF00000u) | ((uint32_t)(ns >> 32) & 0x80000000u);
                        uint32_t c1 = ((e0 << 11) & 0x7FF00000u) | ((uint32_t)(ns >> 31) & 0x80000000u);
                        uint32_t c2 = (e1 & 0x7FF00000u) | ((uint32_t)(ns >> 30) & 0x80000000u);
                        uint32_t c3 = ((e1 << 11) & 0x7FF00000u) | ((uint32_t)(ns >> 29) & 0x80000000u);
                        uint64_t o01 = (uint64_t)c0 | ((uint64_t)c1 << 32);
                        uint64_t o23 = (uint64_t)c2 | ((uint64_t)c3 << 32);
                        memcpy(coeffs + cur_coeff + 0, &o01, 8);
                        memcpy(coeffs + cur_coeff + 2, &o23, 8);
                        num_zeros = 0;
                        cur_coeff += 4;
                        last_nz = cur_coeff;
                        continue;
                    }
                    int pop = (int)((e0 >> 6) & 3u) + (int)((e1 >> 6) & 3u);
                    uint32_t s4 = (uint32_t)(cache >> 60);
                    cache <<= pop;
                    avail -= pop;
                    uint32_t sm = g_vec4_smask[(nz_mask << 4) | s4];
                    uint32_t c0 = (e0 & 0x7FF00000u) | (sm << 31);
                    uint32_t c1 = ((e0 << 11) & 0x7FF00000u) | ((sm << 30) & 0x80000000u);
                    uint32_t c2 = (e1 & 0x7FF00000u) | ((sm << 29) & 0x80000000u);
                    uint32_t c3 = ((e1 << 11) & 0x7FF00000u) | ((sm << 28) & 0x80000000u);
                    uint64_t o01 = (uint64_t)c0 | ((uint64_t)c1 << 32);
                    uint64_t o23 = (uint64_t)c2 | ((uint64_t)c3 << 32);
                    memcpy(coeffs + cur_coeff + 0, &o01, 8);
                    memcpy(coeffs + cur_coeff + 2, &o23, 8);
                    uint16_t m = g_nz4_meta[nz_mask];
                    int lead = m & 7;
                    int trail = (m >> 3) & 7;
                    int imax = (m >> 6) & 7;
                    rl_mode |= ((num_zeros + lead > zero_thresh) | (imax > zero_thresh));
                    num_zeros = trail;
                    cur_coeff += 4;
                    if (nz_mask != 0u)
                        last_nz = cur_coeff;
                    continue;
                }
                vals[0] = e0 & 0x7FF00000u;
                vals[1] = (e0 << 11) & 0x7FF00000u;
                start_i = 2;
                cur_e = e1;
            }
            for (int i = start_i; i < 4; i += 2) {
                if (i > start_i) {
                    if (__builtin_expect(avail < 12, 0))
                        REFILL64_REG();
                    cur_e = g_vec2_fast[cache >> (64 - VLC_FAST_BITS)];
                }
                if ((int32_t)cur_e >= 0) {
                    int l = (int)(cur_e & 15u);
                    cache <<= l;
                    avail -= l;
                    vals[i] = cur_e & 0x7FF00000u;
                    vals[i + 1] = (cur_e << 11) & 0x7FF00000u;
                } else if ((cur_e & 0x40000000u) == 0u) {
                    // vec2 escape (3-bit code): consume len directly and decode two vec1 symbols.
                    int l = (int)(cur_e & 15u);
                    cache <<= l;
                    avail -= l;
                    int v0, v1;
                    FAST_VLC_REG(v0, g_vec1_vlc);
                    if (__builtin_expect(v0 < 0, 0)) {
                        memset(coeffs + cur_coeff, 0, sizeof(*coeffs) * (size_t)(subframe_len - cur_coeff));
                        gb->cache = cache;
                        gb->avail = avail;
                        gb->base_pos = base_pos;
                        return subframe_len;
                    }
                    if (__builtin_expect(v0 < HUFF_VEC1_SIZE - 1, 1)) {
                        vals[i] = g_vec1_f32[v0];
                    } else {
                        gb->cache = cache;
                        gb->avail = avail;
                        gb->base_pos = base_pos;
                        uint32_t u0 = (uint32_t)v0 + get_large_val(gb);
                        cache = gb->cache;
                        avail = gb->avail;
                        base_pos = gb->base_pos;
                        vals[i] = float_to_int_bits((float)u0);
                    }
                    FAST_VLC_REG(v1, g_vec1_vlc);
                    if (__builtin_expect(v1 < 0, 0)) {
                        memset(coeffs + cur_coeff, 0, sizeof(*coeffs) * (size_t)(subframe_len - cur_coeff));
                        gb->cache = cache;
                        gb->avail = avail;
                        gb->base_pos = base_pos;
                        return subframe_len;
                    }
                    if (__builtin_expect(v1 < HUFF_VEC1_SIZE - 1, 1)) {
                        vals[i + 1] = g_vec1_f32[v1];
                    } else {
                        gb->cache = cache;
                        gb->avail = avail;
                        gb->base_pos = base_pos;
                        uint32_t u1 = (uint32_t)v1 + get_large_val(gb);
                        cache = gb->cache;
                        avail = gb->avail;
                        base_pos = gb->base_pos;
                        vals[i + 1] = float_to_int_bits((float)u1);
                    }
                } else {
                    if (__builtin_expect(avail < 12, 0))
                        REFILL64_REG();
                    int idx2 = vlc_decode_sub(g_vec2_vlc.sub, (uint16_t)(0x8000u | (cur_e & 0x7FFFu)), &cache, &avail);
                    if (__builtin_expect(idx2 < 0, 0)) {
                        memset(coeffs + cur_coeff, 0, sizeof(*coeffs) * (size_t)(subframe_len - cur_coeff));
                        gb->cache = cache;
                        gb->avail = avail;
                        gb->base_pos = base_pos;
                        return subframe_len;
                    }
                    uint64_t fv = g_vec2_fvals64[idx2];
                    vals[i] = (uint32_t)fv;
                    vals[i + 1] = (uint32_t)(fv >> 32);
                }
            }
            if (__builtin_expect(avail < 4, 0))
                REFILL64_REG();
            for (int i = 0; i < 4; i++) {
                uint32_t v = vals[i];
                uint32_t nz = (v != 0u);
                uint32_t sbit = (uint32_t)((~cache) >> 32) & 0x80000000u;
                ucoeffs[cur_coeff++] = v ^ (sbit & (0u - nz));
                cache <<= nz;
                avail -= (int)nz;
                num_zeros = nz ? 0 : (num_zeros + 1);
                rl_mode |= (num_zeros > zero_thresh);
            }
            last_nz = cur_coeff;
        }
    }
    if (cur_coeff < subframe_len) {
        if (__builtin_expect(avail < VLC_RL_BITS, 0))
            REFILL64_REG();
        uint32_t e0 = g_coef_rl_fast[vlctable][cache >> (64 - VLC_RL_BITS)];
        if ((e0 & 0x70u) == 0x30u) {
            int len = (int)(e0 & 15u);
            cache <<= len;
            avail -= len;
            gb->cache = cache;
            gb->avail = avail;
            gb->base_pos = base_pos;
            int nz8 = (last_nz + 7) & ~7;
            if (nz8 > subframe_len)
                nz8 = subframe_len;
#if defined(__aarch64__) || defined(_M_ARM64)
            int need_zero = (skip_zero_mode == 0 || (nz8 == 0 && skip_zero_mode == 1)) ? subframe_len : nz8;
            if (cur_coeff < need_zero)
                neon_zero_f32_aligned(coeffs + cur_coeff, need_zero - cur_coeff);
#else
            (void)skip_zero_mode;
            memset(&coeffs[cur_coeff], 0, sizeof(*coeffs) * (size_t)(subframe_len - cur_coeff));
#endif
            return nz8;
        }
        gb->cache = cache;
        gb->avail = avail;
        gb->base_pos = base_pos;
#if defined(__aarch64__) || defined(_M_ARM64)
        neon_zero_f32_aligned(coeffs + cur_coeff, subframe_len - cur_coeff);
#else
        memset(&coeffs[cur_coeff], 0, sizeof(*coeffs) * (size_t)(subframe_len - cur_coeff));
#endif
        int written_end = last_nz;
        run_level_decode(gb, vlctable, coeffs, cur_coeff, subframe_len, subframe_len, s->esc_len, &written_end);
        int nz8 = (written_end + 7) & ~7;
        return nz8 < subframe_len ? nz8 : subframe_len;
    }
    gb->cache = cache;
    gb->avail = avail;
    gb->base_pos = base_pos;
    int nz8 = (last_nz + 7) & ~7;
    return nz8 < subframe_len ? nz8 : subframe_len;
}

static int decode_scale_factors(xma_frame_ctx *s)
{
    static const int8_t k_sf_init[5] = {0, 45, 22, 15, 11};
    bit_reader *gb = &s->gb;
    const uint8_t *const base = gb->base;
    const int end_byte = gb->end_byte;
    uint64_t cache = gb->cache;
    int avail = gb->avail;
    int base_pos = gb->base_pos;
    int ret = 0;

    for (int i = 0; i < s->channels_for_cur_subframe; i++) {
        int c = s->channel_indexes_for_cur_subframe[i];
        channel_ctx *ch = &s->channel[c];
        int do_decode = !ch->cur_subframe;
        if (!do_decode) {
            if (__builtin_expect(avail < 1, 0))
                REFILL64_REG();
            do_decode = (int)(cache >> 63);
            cache <<= 1;
            avail--;
        }
        if (!do_decode && ch->reuse_sf && ch->table_idx == s->table_idx) {
            // Same block size with no delta update: reuse saved scale factors & max in place.
            ch->scale_factors = ch->saved_scale_factors[ch->scale_factor_idx];
            ch->max_scale_factor = ch->saved_max_sf;
            continue;
        }
        ch->scale_factors = ch->saved_scale_factors[!ch->scale_factor_idx];
        int16_t *sf_end = ch->scale_factors + s->num_bands;
        if (ch->reuse_sf) {
            const int8_t *sf_offsets = s->rt->sf_offsets[s->table_idx][ch->table_idx];
            const int16_t *prev_sf = ch->saved_scale_factors[ch->scale_factor_idx];
            for (int b = 0; b < s->num_bands; b++)
                ch->scale_factors[b] = prev_sf[*sf_offsets++];
        }
        if (do_decode) {
            if (!ch->reuse_sf) {
                if (__builtin_expect(avail < 2, 0))
                    REFILL64_REG();
                int step = (int)(cache >> 62) + 1;
                cache <<= 2;
                avail -= 2;
                ch->scale_factor_step = (int8_t)step;
                int val = k_sf_init[step];
                int max_sf = -32768;
                int16_t *sf = ch->scale_factors;
                while (sf + 2 <= sf_end) {
                    if (__builtin_expect(avail < 9, 0))
                        REFILL64_REG();
                    uint32_t e = g_sf_fast[cache >> (64 - VLC_FAST_BITS)];
                    if (__builtin_expect((int32_t)e >= 0, 1)) {
                        int tot = (int)(e & 15u);
                        cache <<= tot;
                        avail -= tot;
                        val += (int)(int8_t)(e >> 8);
                        sf[0] = (int16_t)val;
                        if (val > max_sf)
                            max_sf = val;
                        val += (int)(int8_t)(e >> 16);
                        sf[1] = (int16_t)val;
                        if (val > max_sf)
                            max_sf = val;
                        sf += 2;
                        continue;
                    }
                    if ((e & 0x40000000u) == 0u) {
                        int l = (int)(e & 15u);
                        cache <<= l;
                        avail -= l;
                        val += (int)(int8_t)(e >> 8);
                    } else {
                        if (__builtin_expect(avail < 22, 0))
                            REFILL64_REG();
                        int code = vlc_decode_sub(g_sf_vlc.sub, (uint16_t)(0x8000u | (e & 0x7FFFu)), &cache, &avail);
                        if (code < 0) {
                            ret = -1;
                            goto done;
                        }
                        val += code - 60;
                    }
                    *sf++ = (int16_t)val;
                    if (val > max_sf)
                        max_sf = val;
                }
                if (sf < sf_end) {
                    if (__builtin_expect(avail < 9, 0))
                        REFILL64_REG();
                    int code;
                    uint16_t e = g_sf_vlc.fast[cache >> (64 - VLC_FAST_BITS)];
                    if (__builtin_expect((int16_t)e >= 0, 1)) {
                        int l = e & 15;
                        code = e >> 4;
                        cache <<= l;
                        avail -= l;
                    } else {
                        if (__builtin_expect(avail < 22, 0))
                            REFILL64_REG();
                        code = vlc_decode_sub(g_sf_vlc.sub, e, &cache, &avail);
                        if (code < 0) {
                            ret = -1;
                            goto done;
                        }
                    }
                    val += code - 60;
                    *sf = (int16_t)val;
                    if (val > max_sf)
                        max_sf = val;
                }
                ch->max_scale_factor = max_sf;
                ch->saved_max_sf = max_sf;
                ch->scale_factor_idx = (int8_t)!ch->scale_factor_idx;
                ch->table_idx = s->table_idx;
                ch->reuse_sf = 1;
                continue;
            } else {
                for (int b = 0; b < s->num_bands; b++) {
                    if (__builtin_expect(avail < 9, 0))
                        REFILL64_REG();
                    int idx;
                    uint16_t e = g_sf_rl_vlc.fast[cache >> (64 - VLC_FAST_BITS)];
                    if (__builtin_expect((int16_t)e >= 0, 1)) {
                        int l = e & 15;
                        idx = e >> 4;
                        cache <<= l;
                        avail -= l;
                    } else {
                        if (__builtin_expect(avail < 22, 0))
                            REFILL64_REG();
                        idx = vlc_decode_sub(g_sf_rl_vlc.sub, e, &cache, &avail);
                        if (idx < 0) {
                            ret = -1;
                            goto done;
                        }
                    }
                    int skip, val, sign;
                    if (!idx) {
                        if (__builtin_expect(avail < 14, 0))
                            REFILL64_REG();
                        uint32_t code = (uint32_t)(cache >> 50);
                        cache <<= 14;
                        avail -= 14;
                        val = (int)(code >> 6);
                        sign = (int)(code & 1) - 1;
                        skip = (int)(code & 0x3f) >> 1;
                    } else if (idx == 1) {
                        break;
                    } else {
                        skip = scale_rl_run[idx];
                        val = scale_rl_level[idx];
                        if (__builtin_expect(avail < 1, 0))
                            REFILL64_REG();
                        sign = (int)(cache >> 63) - 1;
                        cache <<= 1;
                        avail--;
                    }
                    b += skip;
                    if (b >= s->num_bands) {
                        ret = -1;
                        goto done;
                    }
                    ch->scale_factors[b] = (int16_t)(ch->scale_factors[b] + ((val ^ sign) - sign));
                }
            }
            ch->scale_factor_idx = (int8_t)!ch->scale_factor_idx;
            ch->table_idx = s->table_idx;
            ch->reuse_sf = 1;
        }
        int max_sf = ch->scale_factors[0];
        for (int16_t *sf = ch->scale_factors + 1; sf < sf_end; sf++)
            if (*sf > max_sf)
                max_sf = *sf;
        ch->max_scale_factor = max_sf;
        if (do_decode)
            ch->saved_max_sf = max_sf;
    }
done:
    gb->cache = cache;
    gb->avail = avail;
    gb->base_pos = base_pos;
    return ret;
}

#undef FAST_VLC_REG
#undef REFILL64_REG

static void inverse_channel_transform(xma_frame_ctx *s)
{
    for (int i = 0; i < s->num_chgroups; i++) {
        if (!s->chgroup[i].transform)
            continue;
        const int num_channels = s->chgroup[i].num_channels;
        float **ch_data = s->chgroup[i].channel_data;
        const int8_t *tb = s->chgroup[i].transform_band;
        if (s->nb_channels == 2 && num_channels == 2) {
            // Stereo XMA always uses decorrelation matrix [1, -1; 1, 1] and 4-aligned band bounds.
            float *c0 = ch_data[0], *c1 = ch_data[1];
            const float k_scale = 181.0f / 128.0f;
#if defined(__aarch64__) || defined(_M_ARM64)
            const float32x4_t vscale = vdupq_n_f32(k_scale);
#endif
            for (const int16_t *sfb = s->cur_sfb_offsets; sfb < s->cur_sfb_offsets + s->num_bands; sfb++) {
                int y = sfb[0];
                int end = sfb[1] < s->subframe_len ? sfb[1] : s->subframe_len;
                if (*tb++ == 1) {
#if defined(__aarch64__) || defined(_M_ARM64)
                    for (; y + 4 <= end; y += 4) {
                        float32x4_t a = vld1q_f32(c0 + y), b = vld1q_f32(c1 + y);
                        vst1q_f32(c0 + y, vsubq_f32(a, b));
                        vst1q_f32(c1 + y, vaddq_f32(a, b));
                    }
#endif
                    for (; y < end; y++) {
                        float a = c0[y], b = c1[y];
                        c0[y] = a - b;
                        c1[y] = a + b;
                    }
                } else {
#if defined(__aarch64__) || defined(_M_ARM64)
                    for (; y + 4 <= end; y += 4) {
                        vst1q_f32(c0 + y, vmulq_f32(vld1q_f32(c0 + y), vscale));
                        vst1q_f32(c1 + y, vmulq_f32(vld1q_f32(c1 + y), vscale));
                    }
#endif
                    for (; y < end; y++) {
                        c0[y] *= k_scale;
                        c1[y] *= k_scale;
                    }
                }
            }
            continue;
        }
        float data[XMA_CHANNELS];
        float **ch_end = ch_data + num_channels;
        for (const int16_t *sfb = s->cur_sfb_offsets; sfb < s->cur_sfb_offsets + s->num_bands; sfb++) {
            if (*tb++ == 1) {
                int end = sfb[1] < s->subframe_len ? sfb[1] : s->subframe_len;
                for (int y = sfb[0]; y < end; y++) {
                    const float *mat = s->chgroup[i].decorrelation_matrix;
                    const float *data_end = data + num_channels;
                    float *data_ptr = data;
                    for (float **ch = ch_data; ch < ch_end; ch++)
                        *data_ptr++ = (*ch)[y];
                    for (float **ch = ch_data; ch < ch_end; ch++) {
                        float sum = 0;
                        data_ptr = data;
                        while (data_ptr < data_end)
                            sum += *data_ptr++ * *mat++;
                        (*ch)[y] = sum;
                    }
                }
            } else if (s->nb_channels == 2) {
                int end = sfb[1] < s->subframe_len ? sfb[1] : s->subframe_len;
                int len = end - sfb[0];
                for (int k = 0; k < len; k++) {
                    ch_data[0][sfb[0] + k] *= 181.0f / 128;
                    ch_data[1][sfb[0] + k] *= 181.0f / 128;
                }
            }
        }
    }
}

static void wmapro_window(xma_frame_ctx *s)
{
    for (int i = 0; i < s->channels_for_cur_subframe; i++) {
        int c = s->channel_indexes_for_cur_subframe[i];
        int winlen = s->channel[c].prev_block_len;
        float *start = s->channel[c].coeffs - (winlen >> 1);
        if (s->subframe_len < winlen) {
            start += (winlen - s->subframe_len) >> 1;
            winlen = s->subframe_len;
        }
        int widx = av_log2((unsigned)winlen) - BLOCK_MIN_BITS;
        winlen >>= 1;
        vector_fmul_window(start, start, start + winlen, g_windows[widx], g_windows_rev[widx], winlen);
        s->channel[c].prev_block_len = s->subframe_len;
    }
}

static int decode_subframe(xma_frame_ctx *s, xma_decoder *direct_dec, float *direct_out)
{
    int offset = SAMPLES_PER_FRAME;
    int subframe_len = SAMPLES_PER_FRAME;
    int total_samples = SAMPLES_PER_FRAME * s->nb_channels;
    int transmit_coeffs = 0;

    s->subframe_offset = get_bits_count(&s->gb);
    for (int i = 0; i < s->nb_channels; i++) {
        s->channel[i].grouped = 0;
        if (offset > s->channel[i].decoded_samples) {
            offset = s->channel[i].decoded_samples;
            subframe_len = s->channel[i].subframe_len[s->channel[i].cur_subframe];
        }
    }
    s->channels_for_cur_subframe = 0;
    for (int i = 0; i < s->nb_channels; i++) {
        const int cur_subframe = s->channel[i].cur_subframe;
        total_samples -= s->channel[i].decoded_samples;
        if (offset == s->channel[i].decoded_samples && subframe_len == s->channel[i].subframe_len[cur_subframe]) {
            total_samples -= s->channel[i].subframe_len[cur_subframe];
            s->channel[i].decoded_samples += s->channel[i].subframe_len[cur_subframe];
            s->channel_indexes_for_cur_subframe[s->channels_for_cur_subframe] = (int8_t)i;
            ++s->channels_for_cur_subframe;
        }
    }
    if (!total_samples)
        s->parsed_all_subframes = 1;
    if (subframe_len < 64 || subframe_len > SAMPLES_PER_FRAME)
        return -1;

    s->table_idx = (uint8_t)av_log2((unsigned)(SAMPLES_PER_FRAME / subframe_len));
    s->num_bands = s->rt->num_sfb[s->table_idx];
    s->cur_sfb_offsets = s->rt->sfb_offsets[s->table_idx];

    offset += SAMPLES_PER_FRAME >> 1;
    for (int i = 0; i < s->channels_for_cur_subframe; i++) {
        int c = s->channel_indexes_for_cur_subframe[i];
        s->channel[c].coeffs = &s->channel[c].out[offset];
    }
    s->subframe_len = (int16_t)subframe_len;
    s->esc_len = (int8_t)(av_log2((unsigned)(s->subframe_len - 1)) + 1);

    if (get_bits1(&s->gb)) {
        int num_fill_bits = (int)get_bits(&s->gb, 2);
        if (!num_fill_bits) {
            int len = (int)get_bits(&s->gb, 4);
            num_fill_bits = (int)get_bitsz(&s->gb, len) + 1;
        }
        if (num_fill_bits >= 0) {
            if (get_bits_count(&s->gb) + num_fill_bits > s->num_saved_bits)
                return -1;
            skip_bits(&s->gb, num_fill_bits);
        }
    }
    if (get_bits1(&s->gb))
        return -1; // reserved bit
    if (decode_channel_transform(s) < 0)
        return -1;
    for (int i = 0; i < s->channels_for_cur_subframe; i++) {
        int c = s->channel_indexes_for_cur_subframe[i];
        if ((s->channel[c].transmit_coefs = (uint8_t)get_bits1(&s->gb)))
            transmit_coeffs = 1;
    }
    if (transmit_coeffs) {
        int quant_step = 90 * BITS_PER_SAMPLE >> 4;
        if ((s->transmit_num_vec_coeffs = (int8_t)get_bits1(&s->gb))) {
            int num_bits = av_log2((unsigned)((s->subframe_len + 3) / 4)) + 1;
            for (int i = 0; i < s->channels_for_cur_subframe; i++) {
                int c = s->channel_indexes_for_cur_subframe[i];
                int num_vec_coeffs = (int)get_bits(&s->gb, num_bits) << 2;
                if (num_vec_coeffs > s->subframe_len)
                    return -1;
                s->channel[c].num_vec_coeffs = (uint16_t)num_vec_coeffs;
            }
        } else {
            for (int i = 0; i < s->channels_for_cur_subframe; i++) {
                int c = s->channel_indexes_for_cur_subframe[i];
                s->channel[c].num_vec_coeffs = (uint16_t)s->subframe_len;
            }
        }
        int step = get_sbits(&s->gb, 6);
        quant_step += step;
        if (step == -32 || step == 31) {
            const int sign = (step == 31) - 1;
            int quant = 0;
            while (get_bits_count(&s->gb) + 5 < s->num_saved_bits && (step = (int)get_bits(&s->gb, 5)) == 31)
                quant += 31;
            quant_step += ((quant + step) ^ sign) - sign;
        }
        if (s->channels_for_cur_subframe == 1) {
            s->channel[s->channel_indexes_for_cur_subframe[0]].quant_step = quant_step;
        } else {
            int modifier_len = (int)get_bits(&s->gb, 3);
            for (int i = 0; i < s->channels_for_cur_subframe; i++) {
                int c = s->channel_indexes_for_cur_subframe[i];
                s->channel[c].quant_step = quant_step;
                if (get_bits1(&s->gb)) {
                    if (modifier_len)
                        s->channel[c].quant_step += (int)get_bits(&s->gb, modifier_len) + 1;
                    else
                        ++s->channel[c].quant_step;
                }
            }
        }
        if (decode_scale_factors(s) < 0)
            return -1;
    }

    const int has_ms = (s->num_chgroups > 0 && s->chgroup[0].transform != 0);
    const int fast_ms2 = (has_ms && s->nb_channels == 2 && s->channels_for_cur_subframe == 2 &&
                          s->num_chgroups == 1 && s->chgroup[0].num_channels == 2);
    int max_nz[XMA_CHANNELS] = {0, 0};
    for (int i = 0; i < s->channels_for_cur_subframe; i++) {
        int c = s->channel_indexes_for_cur_subframe[i];
        if (s->channel[c].transmit_coefs && get_bits_count(&s->gb) < s->num_saved_bits) {
            int skip_mode = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
            if (!has_ms || fast_ms2)
                skip_mode = (direct_out != 0 && s->channel[c].prev_block_len == SAMPLES_PER_FRAME) ? 2 : 1;
#endif
            max_nz[c] = decode_coeffs(s, c, skip_mode); // FFmpeg ignores error: a bad run leaves what was decoded
        } else {
#if defined(__aarch64__) || defined(_M_ARM64)
            if (transmit_coeffs || direct_out == 0 || s->channel[c].prev_block_len != SAMPLES_PER_FRAME)
                memset(s->channel[c].coeffs, 0, sizeof(*s->channel[c].coeffs) * (size_t)subframe_len);
#else
            memset(s->channel[c].coeffs, 0, sizeof(*s->channel[c].coeffs) * (size_t)subframe_len);
#endif
            max_nz[c] = 0;
        }
    }

    int direct_done[XMA_CHANNELS] = {0, 0};
    int ch_is_zero[XMA_CHANNELS] = {1, 1};

    if (transmit_coeffs) {
        // mdct_ctx[av_log2(subframe_len) - WMAPRO_BLOCK_MIN_BITS]: g_mdct[i] is the MDCT of 2^(7 + i) points
        const mdct_table *mdct = &g_mdct[av_log2((unsigned)subframe_len) - BLOCK_MIN_BITS];
#if defined(__aarch64__) || defined(_M_ARM64)
        const int n4 = subframe_len >> 1;
        const int s_r8 = n4 >> 3;
        if (fast_ms2) {
            // Fused stereo MS channel transform + dequantization + even/odd split directly for IMDCT.
            int nz = max_nz[0] > max_nz[1] ? max_nz[0] : max_nz[1];
            if (nz > 0) {
                ch_is_zero[0] = ch_is_zero[1] = 0;
                float even0[256] __attribute__((aligned(16)));
                float odd0[256] __attribute__((aligned(16)));
                float even1[256] __attribute__((aligned(16)));
                float odd1[256] __attribute__((aligned(16)));
                float *const c0 = s->channel[0].coeffs;
                float *const c1 = s->channel[1].coeffs;
                if (s->channel[0].transmit_coefs && max_nz[0] < nz)
                    neon_zero_f32_aligned(c0 + max_nz[0], nz - max_nz[0]);
                if (s->channel[1].transmit_coefs && max_nz[1] < nz)
                    neon_zero_f32_aligned(c1 + max_nz[1], nz - max_nz[1]);
                const int16_t *sf0 = s->channel[0].scale_factors;
                const int16_t *sf1 = s->channel[1].scale_factors;
                const int sfs0 = s->channel[0].scale_factor_step;
                const int base_e0 = s->channel[0].quant_step - s->channel[0].max_scale_factor * sfs0;
                const int sfs1 = s->channel[1].scale_factor_step;
                const int base_e1 = s->channel[1].quant_step - s->channel[1].max_scale_factor * sfs1;
                const int8_t *tb = s->chgroup[0].transform_band;
                const float k_scale = 181.0f / 128.0f;

                for (int b = 0; b < s->num_bands; b++) {
                    int k = s->cur_sfb_offsets[b];
                    if (k >= nz)
                        break;
                    int end = s->cur_sfb_offsets[b + 1] < subframe_len ? s->cur_sfb_offsets[b + 1] : subframe_len;
                    if (end > nz)
                        end = nz;
                    const float q0 = db_to_gain(base_e0 + (int)sf0[b] * sfs0);
                    const float q1 = db_to_gain(base_e1 + (int)sf1[b] * sfs1);
                    if (tb[b] == 1) {
                        const float32x4_t vq0 = vdupq_n_f32(q0), vq1 = vdupq_n_f32(q1);
                        for (; k + 8 <= end; k += 8) {
                            float32x4x2_t a = vld2q_f32(c0 + k);
                            float32x4x2_t bv = vld2q_f32(c1 + k);
                            int p = k >> 1;
                            float32x4_t e0 = vsubq_f32(a.val[0], bv.val[0]);
                            float32x4_t e1 = vaddq_f32(a.val[0], bv.val[0]);
                            float32x4_t o0 = vsubq_f32(a.val[1], bv.val[1]);
                            float32x4_t o1 = vaddq_f32(a.val[1], bv.val[1]);
                            float32x4_t me0 = vmulq_f32(e0, vq0);
                            float32x4_t me1 = vmulq_f32(e1, vq1);
                            float32x4_t mo0 = vmulq_f32(o0, vq0);
                            float32x4_t mo1 = vmulq_f32(o1, vq1);
                            vst1q_f32(even0 + p, me0);
                            vst1q_f32(even1 + p, me1);
                            vst1q_f32(odd0 + n4 - 4 - p, neon_rev4(mo0));
                            vst1q_f32(odd1 + n4 - 4 - p, neon_rev4(mo1));
                        }
                        if (k < end) {
                            float32x2x2_t a = vld2_f32(c0 + k);
                            float32x2x2_t bv = vld2_f32(c1 + k);
                            float32x2_t vq0l = vget_low_f32(vq0), vq1l = vget_low_f32(vq1);
                            int p = k >> 1;
                            vst1_f32(even0 + p, vmul_f32(vsub_f32(a.val[0], bv.val[0]), vq0l));
                            vst1_f32(even1 + p, vmul_f32(vadd_f32(a.val[0], bv.val[0]), vq1l));
                            vst1_f32(odd0 + n4 - 2 - p, vrev64_f32(vmul_f32(vsub_f32(a.val[1], bv.val[1]), vq0l)));
                            vst1_f32(odd1 + n4 - 2 - p, vrev64_f32(vmul_f32(vadd_f32(a.val[1], bv.val[1]), vq1l)));
                        }
                    } else {
                        const float32x4_t vq0 = vdupq_n_f32(q0 * k_scale), vq1 = vdupq_n_f32(q1 * k_scale);
                        for (; k + 8 <= end; k += 8) {
                            float32x4x2_t a = vld2q_f32(c0 + k);
                            float32x4x2_t bv = vld2q_f32(c1 + k);
                            int p = k >> 1;
                            vst1q_f32(even0 + p, vmulq_f32(a.val[0], vq0));
                            vst1q_f32(even1 + p, vmulq_f32(bv.val[0], vq1));
                            vst1q_f32(odd0 + n4 - 4 - p, neon_rev4(vmulq_f32(a.val[1], vq0)));
                            vst1q_f32(odd1 + n4 - 4 - p, neon_rev4(vmulq_f32(bv.val[1], vq1)));
                        }
                        if (k < end) {
                            float32x2x2_t a = vld2_f32(c0 + k);
                            float32x2x2_t bv = vld2_f32(c1 + k);
                            float32x2_t vq0l = vget_low_f32(vq0), vq1l = vget_low_f32(vq1);
                            int p = k >> 1;
                            vst1_f32(even0 + p, vmul_f32(a.val[0], vq0l));
                            vst1_f32(even1 + p, vmul_f32(bv.val[0], vq1l));
                            vst1_f32(odd0 + n4 - 2 - p, vrev64_f32(vmul_f32(a.val[1], vq0l)));
                            vst1_f32(odd1 + n4 - 2 - p, vrev64_f32(vmul_f32(bv.val[1], vq1l)));
                        }
                    }
                }
                const int nz2 = nz >> 1;
                const int lim = (nz2 <= s_r8) ? s_r8 : (nz2 <= 2 * s_r8) ? (2 * s_r8) : (nz2 <= 4 * s_r8) ? (4 * s_r8) : n4;
                if (nz2 < lim) {
                    const int zcnt = lim - nz2;
                    neon_zero_f32_aligned(even0 + nz2, zcnt);
                    neon_zero_f32_aligned(even1 + nz2, zcnt);
                    neon_zero_f32_aligned(odd0 + n4 - lim, zcnt);
                    neon_zero_f32_aligned(odd1 + n4 - lim, zcnt);
                }
                if (direct_out != 0 && s->channel[0].prev_block_len == SAMPLES_PER_FRAME) {
                    imdct_half_split_window512(mdct, direct_out, direct_dec->overlap[0], even0, odd0, c0, nz2);
                    direct_done[0] = 1;
                } else {
                    imdct_half_split(mdct, c0, even0, odd0, nz2);
                }
                if (direct_out != 0 && s->channel[1].prev_block_len == SAMPLES_PER_FRAME) {
                    // Reuse L1D-hot c0 as Stage 1 scratch when ch0 already finished direct windowing.
                    imdct_half_split_window512(mdct, direct_out + SAMPLES_PER_FRAME, direct_dec->overlap[1],
                                               even1, odd1, direct_done[0] ? c0 : c1, nz2);
                    direct_done[1] = 1;
                } else {
                    imdct_half_split(mdct, c1, even1, odd1, nz2);
                }
            }
        } else {
            if (has_ms)
                inverse_channel_transform(s);
            float even[256] __attribute__((aligned(16)));
            float odd[256] __attribute__((aligned(16)));
            for (int i = 0; i < s->channels_for_cur_subframe; i++) {
                int c = s->channel_indexes_for_cur_subframe[i];
                if (!s->channel[c].transmit_coefs && !has_ms)
                    continue;
                int nz = has_ms ? subframe_len : max_nz[c];
                if (nz == 0)
                    continue;
                ch_is_zero[c] = 0;
                const int16_t *sf = s->channel[c].scale_factors;
                const float *coeffs = s->channel[c].coeffs;
                const int sfs = s->channel[c].scale_factor_step;
                const int base_e = s->channel[c].quant_step - s->channel[c].max_scale_factor * sfs;
                for (int b = 0; b < s->num_bands; b++) {
                    int k = s->cur_sfb_offsets[b];
                    if (k >= nz)
                        break;
                    int end = s->cur_sfb_offsets[b + 1] < subframe_len ? s->cur_sfb_offsets[b + 1] : subframe_len;
                    if (end > nz)
                        end = nz;
                    const float quant = db_to_gain(base_e + (int)sf[b] * sfs);
                    const float32x4_t vq = vdupq_n_f32(quant);
                    for (; k + 8 <= end; k += 8) {
                        float32x4x2_t a = vld2q_f32(coeffs + k);
                        int p = k >> 1;
                        vst1q_f32(even + p, vmulq_f32(a.val[0], vq));
                        vst1q_f32(odd + n4 - 4 - p, neon_rev4(vmulq_f32(a.val[1], vq)));
                    }
                    if (k < end) {
                        float32x2x2_t a = vld2_f32(coeffs + k);
                        float32x2_t vql = vget_low_f32(vq);
                        int p = k >> 1;
                        vst1_f32(even + p, vmul_f32(a.val[0], vql));
                        vst1_f32(odd + n4 - 2 - p, vrev64_f32(vmul_f32(a.val[1], vql)));
                    }
                }
                const int nz2 = nz >> 1;
                const int lim = (nz2 <= s_r8) ? s_r8 : (nz2 <= 2 * s_r8) ? (2 * s_r8) : (nz2 <= 4 * s_r8) ? (4 * s_r8) : n4;
                if (nz2 < lim) {
                    const int zcnt = lim - nz2;
                    neon_zero_f32_aligned(even + nz2, zcnt);
                    neon_zero_f32_aligned(odd + n4 - lim, zcnt);
                }
                if (direct_out != 0 && s->channel[c].prev_block_len == SAMPLES_PER_FRAME) {
                    imdct_half_split_window512(mdct, direct_out + c * SAMPLES_PER_FRAME, direct_dec->overlap[c],
                                               even, odd, s->channel[c].coeffs, nz2);
                    direct_done[c] = 1;
                } else {
                    imdct_half_split(mdct, s->channel[c].coeffs, even, odd, nz2);
                }
            }
        }
#else
        (void)fast_ms2;
        (void)max_nz;
        (void)ch_is_zero;
        float tmp[SAMPLES_PER_FRAME] __attribute__((aligned(16)));
        inverse_channel_transform(s);
        for (int i = 0; i < s->channels_for_cur_subframe; i++) {
            int c = s->channel_indexes_for_cur_subframe[i];
            if (!s->channel[c].transmit_coefs && !has_ms)
                continue;
            const int16_t *sf = s->channel[c].scale_factors;
            const float *coeffs = s->channel[c].coeffs;
            for (int b = 0; b < s->num_bands; b++) {
                const int end = s->cur_sfb_offsets[b + 1] < s->subframe_len ? s->cur_sfb_offsets[b + 1] : s->subframe_len;
                const int exp = s->channel[c].quant_step - (s->channel[c].max_scale_factor - (int)*sf++) *
                                                              s->channel[c].scale_factor_step;
                const float quant = db_to_gain(exp);
                for (int k = s->cur_sfb_offsets[b]; k < end; k++)
                    tmp[k] = coeffs[k] * quant;
            }
            imdct_half(mdct, s->channel[c].coeffs, tmp);
        }
#endif
    }

    if (direct_out != 0) {
        // Single 512-sample subframe: window directly from dec->overlap into out[], skipping 3 KB/ch of copies.
        for (int i = 0; i < s->channels_for_cur_subframe; i++) {
            int c = s->channel_indexes_for_cur_subframe[i];
            if (direct_done[c]) {
                direct_dec->prev_block_len[c] = SAMPLES_PER_FRAME;
                continue;
            }
            int winlen = s->channel[c].prev_block_len;
            int widx = av_log2((unsigned)winlen) - BLOCK_MIN_BITS;
            int half = winlen >> 1;
            int pad = (SAMPLES_PER_FRAME >> 1) - half;
            float *dst = direct_out + c * SAMPLES_PER_FRAME;
            float *ov = direct_dec->overlap[c];
            const float *cf = s->channel[c].coeffs;
            if (pad == 0) {
#if defined(__aarch64__) || defined(_M_ARM64)
                if (ch_is_zero[c]) {
                    vector_fmul_window_zero512(dst, ov);
                    direct_dec->prev_block_len[c] = SAMPLES_PER_FRAME;
                    continue;
                }
#endif
                vector_fmul_window(dst, ov, cf, g_windows[widx], g_windows_rev[widx], half);
            } else {
                memcpy(dst, ov, (size_t)pad * sizeof(float));
                vector_fmul_window(dst + pad, ov + pad, cf, g_windows[widx], g_windows_rev[widx], half);
                memcpy(dst + (SAMPLES_PER_FRAME >> 1) + half, cf + half, (size_t)pad * sizeof(float));
            }
            memcpy(ov, cf + (SAMPLES_PER_FRAME >> 1), (SAMPLES_PER_FRAME >> 1) * sizeof(float));
            direct_dec->prev_block_len[c] = SAMPLES_PER_FRAME;
        }
        return 0;
    }

    wmapro_window(s);

    for (int i = 0; i < s->channels_for_cur_subframe; i++) {
        int c = s->channel_indexes_for_cur_subframe[i];
        if (s->channel[c].cur_subframe >= s->channel[c].num_subframes)
            return -1;
        ++s->channel[c].cur_subframe;
    }
    return 0;
}

// decode_frame: returns 1 with the frame's samples in out, 0 on a bitstream error before any output.
static int decode_frame(xma_decoder *dec, const unsigned char *frame, unsigned frame_bits, float *out)
{
    xma_frame_ctx ctx;
    xma_frame_ctx *s = &ctx;
    s->nb_channels = dec->nb_channels;
    s->rt = &g_rate_tables[dec->rate_idx];
    s->num_saved_bits = (int)frame_bits;
    init_get_bits(&s->gb, frame, (int)frame_bits, XMA_FRAME_BUFFER_BYTES);

    bit_reader *gb = &s->gb;
    int len = (int)get_bits(gb, LOG2_FRAME_SIZE); // DECODE_FLAGS & 0x40: len_prefix == 1
    if (decode_tilehdr(s))
        return 0;
    if (s->nb_channels > 1 && get_bits1(gb)) {
        if (get_bits1(gb)) {
            for (int i = 0; i < s->nb_channels * s->nb_channels; i++)
                skip_bits(gb, 4);
        }
    }
    s->drc_gain = (uint8_t)get_bits(gb, 8); // DECODE_FLAGS & 0x80: dynamic_range_compression == 1
    if (get_bits1(gb)) {
        if (get_bits1(gb))
            skip_bits(gb, 10); // av_log2(SAMPLES_PER_FRAME * 2) == 10
        if (get_bits1(gb))
            skip_bits(gb, 10);
    }
    const int single_subframe =
        (s->channel[0].num_subframes == 1 && (s->nb_channels == 1 || s->channel[1].num_subframes == 1));
    s->parsed_all_subframes = 0;
    for (int i = 0; i < s->nb_channels; i++) {
        if (!single_subframe)
            memcpy(s->channel[i].out, dec->overlap[i], (SAMPLES_PER_FRAME / 2) * sizeof(float));
        s->channel[i].prev_block_len = dec->prev_block_len[i];
        s->channel[i].decoded_samples = 0;
        s->channel[i].cur_subframe = 0;
        s->channel[i].reuse_sf = 0;
        s->channel[i].scale_factor_idx = 0;
    }
    if (single_subframe) {
        if (decode_subframe(s, dec, out) < 0)
            return 0;
        (void)len;
        return 1;
    }
    while (!s->parsed_all_subframes) {
        if (decode_subframe(s, 0, 0) < 0)
            return 0;
    }
    for (int i = 0; i < s->nb_channels; i++) {
        memcpy(out + i * SAMPLES_PER_FRAME, s->channel[i].out, SAMPLES_PER_FRAME * sizeof(float));
        memcpy(dec->overlap[i], s->channel[i].out + SAMPLES_PER_FRAME, (SAMPLES_PER_FRAME / 2) * sizeof(float));
        dec->prev_block_len[i] = s->channel[i].prev_block_len;
    }
    (void)len;
    return 1;
}

int PORT_MS_ABI xma_decoder_decode_frame(xma_decoder *s, const unsigned char *frame, unsigned frame_bits, float *out)
{
    if (frame_bits < LOG2_FRAME_SIZE + 1 || frame_bits > XMA_MAX_FRAME_BITS ||
        !decode_frame(s, frame, frame_bits, out)) {
        memset(out, 0, sizeof(float) * SAMPLES_PER_FRAME * (size_t)s->nb_channels);
        xma_decoder_reset(s);
        return 0;
    }
    return 1;
}

void PORT_MS_ABI xma_decoder_flush(xma_decoder *s, float *out)
{
    for (int i = 0; i < s->nb_channels; i++) {
        memcpy(out + i * SAMPLES_PER_FRAME, s->overlap[i], (SAMPLES_PER_FRAME / 2) * sizeof(float));
        memset(out + i * SAMPLES_PER_FRAME + (SAMPLES_PER_FRAME / 2), 0, (SAMPLES_PER_FRAME / 2) * sizeof(float));
    }
    xma_decoder_reset(s);
}

// ---- packet cursor ------------------------------------------------------------------------------------------------

static const unsigned char *packet_at(const xma_cursor *c, unsigned packet) { return c->data + packet * XMA_PACKET_BYTES; }

// Bit offset in the packet of the first frame that starts in it (past the 32-bit header), or 0 if none does.
static unsigned packet_first_frame(const xma_cursor *c, unsigned packet)
{
    const unsigned char *p = packet_at(c, packet);
    unsigned offset = ((p[0] & 3u) << 13) | ((unsigned)p[1] << 5) | (p[2] >> 3);
    offset += XMA_PACKET_HEADER_BITS;
    return offset < XMA_PACKET_BITS ? offset : 0;
}

static unsigned next_stream_packet(const xma_cursor *c, unsigned packet)
{
    unsigned skip = packet_at(c, packet)[3];
    return skip == 0xff ? c->packet_count : packet + 1 + skip;
}

// Moves to the first frame start at or after `packet`. Returns 0 when there is none.
static int cursor_enter_packet(xma_cursor *c, unsigned packet)
{
    while (packet < c->packet_count) {
        unsigned first = packet_first_frame(c, packet);
        if (first != 0) {
            c->packet = packet;
            c->bit = first;
            return 1;
        }
        packet = next_stream_packet(c, packet);
    }
    c->done = 1;
    return 0;
}

void PORT_MS_ABI xma_cursor_init(xma_cursor *c, const void *data, unsigned bytes, unsigned stream)
{
    memset(c, 0, sizeof(*c));
    c->data = (const unsigned char *)data;
    c->packet_count = data != 0 ? bytes / XMA_PACKET_BYTES : 0;
    cursor_enter_packet(c, stream);
}

int PORT_MS_ABI xma_cursor_seek_bits(xma_cursor *c, unsigned bit_offset)
{
    unsigned packet = bit_offset / XMA_PACKET_BITS, bit = bit_offset % XMA_PACKET_BITS;
    if (packet >= c->packet_count || bit < XMA_PACKET_HEADER_BITS)
        return 0;
    c->packet = packet;
    c->bit = bit;
    c->done = 0;
    return 1;
}

unsigned PORT_MS_ABI xma_cursor_tell_bits(const xma_cursor *c) { return c->packet * XMA_PACKET_BITS + c->bit; }

// Reads `count` (<= 32) bits from a stream position, crossing into the stream's next packets. Returns 0 if the
// buffer ends first.
static int stream_read(const xma_cursor *c, unsigned *packet, unsigned *bit, unsigned count, unsigned *value)
{
    unsigned v = 0;
    while (count != 0) {
        if (*bit >= XMA_PACKET_BITS) {
            *packet = next_stream_packet(c, *packet);
            *bit = XMA_PACKET_HEADER_BITS;
        }
        if (*packet >= c->packet_count)
            return 0;
        const unsigned char *p = packet_at(c, *packet);
        unsigned take = XMA_PACKET_BITS - *bit;
        if (take > count)
            take = count;
        if (take > 8 - (*bit & 7))
            take = 8 - (*bit & 7);
        unsigned byte = p[*bit >> 3];
        unsigned bits = (byte >> (8 - (*bit & 7) - take)) & ((1u << take) - 1);
        v = (v << take) | bits;
        *bit += take;
        count -= take;
    }
    *value = v;
    return 1;
}

// Moves a stream position on by `count` bits, crossing into the stream's next packets. Returns 0 past the buffer.
static int stream_advance(const xma_cursor *c, unsigned *packet, unsigned *bit, unsigned count)
{
    while (count != 0) {
        if (*bit >= XMA_PACKET_BITS) {
            *packet = next_stream_packet(c, *packet);
            *bit = XMA_PACKET_HEADER_BITS;
        }
        if (*packet >= c->packet_count)
            return 0;
        unsigned take = XMA_PACKET_BITS - *bit;
        if (take > count)
            take = count;
        *bit += take;
        count -= take;
    }
    return 1;
}

// The next frame: its length, and (with `frame`) its bits copied to frame[]. Walks without copying when frame is 0.
static unsigned cursor_frame(xma_cursor *c, unsigned char *frame)
{
    for (int guard = 0; guard < 4096 && !c->done; guard++) {
        if (c->packet >= c->packet_count) {
            c->done = 1;
            break;
        }
        if (c->bit >= XMA_PACKET_BITS) {
            if (!cursor_enter_packet(c, next_stream_packet(c, c->packet)))
                break;
            continue;
        }
        unsigned packet = c->packet, bit = c->bit, length = 0;
        if (__builtin_expect((bit >> 3) <= XMA_PACKET_BYTES - 4u, 1)) {
            uint32_t w;
            memcpy(&w, packet_at(c, packet) + (bit >> 3), 4);
            length = (__builtin_bswap32(w) >> (32u - LOG2_FRAME_SIZE - (bit & 7u))) & ((1u << LOG2_FRAME_SIZE) - 1u);
            bit += LOG2_FRAME_SIZE;
        } else if (!stream_read(c, &packet, &bit, LOG2_FRAME_SIZE, &length)) {
            c->done = 1;
            break;
        }
        if (length == XMA_MAX_FRAME_BITS || length <= LOG2_FRAME_SIZE) {
            // no further frame in this packet (padding to its end)
            if (!cursor_enter_packet(c, next_stream_packet(c, c->packet)))
                break;
            continue;
        }
        unsigned start_packet = c->packet, trailer = 0;
        packet = c->packet;
        bit = c->bit;
        if (frame != 0) {
            unsigned nbytes = (length + 7u) >> 3;
            if (__builtin_expect(bit + length <= XMA_PACKET_BITS, 1)) {
                // Fast path (most frames): contiguous copy within a single packet, zero only the 16-byte tail.
                const unsigned char *p = packet_at(c, packet);
                unsigned byte_off = bit >> 3, shift = bit & 7u;
                if (shift == 0u) {
                    memcpy(frame, p + byte_off, nbytes);
                } else {
                    unsigned i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
                    unsigned vec_lim = XMA_PACKET_BYTES >= byte_off + 32u ? XMA_PACKET_BYTES - byte_off - 16u : 0u;
                    if (vec_lim > nbytes)
                        vec_lim = nbytes;
                    if (vec_lim >= 16u) {
                        const int8x16_t vshl = vdupq_n_s8((int8_t)shift);
                        const int8x16_t vshr = vdupq_n_s8((int8_t)((int)shift - 8));
                        uint8x16_t cur = vld1q_u8(p + byte_off);
                        for (; i + 16u <= vec_lim; i += 16u) {
                            uint8x16_t nxt = vld1q_u8(p + byte_off + i + 16u);
                            uint8x16_t b = vextq_u8(cur, nxt, 1);
                            vst1q_u8(frame + i, vorrq_u8(vshlq_u8(cur, vshl), vshlq_u8(b, vshr)));
                            cur = nxt;
                        }
                    }
                    for (; i + 8u <= nbytes && byte_off + i + 9u <= XMA_PACKET_BYTES; i += 8u) {
                        uint64_t w;
                        memcpy(&w, p + byte_off + i, 8);
                        uint64_t b1 = (uint64_t)p[byte_off + i + 8u];
                        uint64_t out64 = __builtin_bswap64((__builtin_bswap64(w) << shift) | (b1 >> (8u - shift)));
                        memcpy(frame + i, &out64, 8);
                    }
#else
                    if (nbytes >= 8u && byte_off + 16u <= XMA_PACKET_BYTES) {
                        uint64_t cur;
                        memcpy(&cur, p + byte_off, 8);
                        cur = __builtin_bswap64(cur);
                        for (; i + 8u <= nbytes && byte_off + i + 16u <= XMA_PACKET_BYTES; i += 8u) {
                            uint64_t nxt;
                            memcpy(&nxt, p + byte_off + i + 8u, 8);
                            nxt = __builtin_bswap64(nxt);
                            uint64_t out64 = __builtin_bswap64((cur << shift) | (nxt >> (64u - shift)));
                            memcpy(frame + i, &out64, 8);
                            cur = nxt;
                        }
                    }
#endif
                    for (; i < nbytes; i++) {
                        unsigned b0 = p[byte_off + i];
                        unsigned b1 = (byte_off + i + 1u < XMA_PACKET_BYTES) ? p[byte_off + i + 1u] : 0u;
                        frame[i] = (unsigned char)((b0 << shift) | (b1 >> (8u - shift)));
                    }
                }
                if (length & 7u)
                    frame[nbytes - 1u] &= (unsigned char)(0xffu << (8u - (length & 7u)));
                memset(frame + nbytes, 0, 16);
                bit += length;
            } else {
                // Cross-packet frame: pack 64-bit chunks directly across packet boundaries into frame[].
                uint64_t acc = 0;
                unsigned acc_bits = 0;
                unsigned out_bytes = 0;
                unsigned rem = length;
                int complete = 1;
                while (rem > 0u) {
                    if (bit >= XMA_PACKET_BITS) {
                        packet = next_stream_packet(c, packet);
                        bit = XMA_PACKET_HEADER_BITS;
                    }
                    if (packet >= c->packet_count) {
                        complete = 0;
                        break;
                    }
                    const unsigned char *p = packet_at(c, packet);
                    unsigned take = XMA_PACKET_BITS - bit;
                    if (take > rem)
                        take = rem;
                    unsigned sb = bit;
                    unsigned seg_rem = take;
                    while (seg_rem > 0u) {
                        unsigned byte_off = sb >> 3;
                        unsigned bit_off = sb & 7u;
                        unsigned max_chunk = 64u - acc_bits;
                        if (max_chunk > seg_rem)
                            max_chunk = seg_rem;
                        uint64_t chunk_val;
                        if (byte_off + 8u <= XMA_PACKET_BYTES) {
                            unsigned avail_b = 64u - bit_off;
                            if (max_chunk > avail_b)
                                max_chunk = avail_b;
                            uint64_t w;
                            memcpy(&w, p + byte_off, 8);
                            chunk_val = (__builtin_bswap64(w) << bit_off) >> (64u - max_chunk);
                        } else {
                            unsigned avail_b = 8u - bit_off;
                            if (max_chunk > avail_b)
                                max_chunk = avail_b;
                            chunk_val = (uint64_t)((p[byte_off] >> (avail_b - max_chunk)) & ((1u << max_chunk) - 1u));
                        }
                        acc |= chunk_val << (64u - acc_bits - max_chunk);
                        acc_bits += max_chunk;
                        sb += max_chunk;
                        seg_rem -= max_chunk;
                        if (acc_bits == 64u) {
                            uint64_t out64 = __builtin_bswap64(acc);
                            memcpy(frame + out_bytes, &out64, 8);
                            out_bytes += 8u;
                            acc = 0;
                            acc_bits = 0;
                        }
                    }
                    bit += take;
                    rem -= take;
                }
                if (!complete) {
                    c->done = 1; // the frame runs past the buffer: the stream ends with the last whole frame
                    break;
                }
                if (acc_bits > 0u) {
                    unsigned tail_bytes = (acc_bits + 7u) >> 3;
                    uint64_t out64 = __builtin_bswap64(acc);
                    memcpy(frame + out_bytes, &out64, tail_bytes);
                    out_bytes += tail_bytes;
                }
                memset(frame + out_bytes, 0, 16);
            }
            trailer = (frame[(length - 1) >> 3] >> (7 - ((length - 1) & 7))) & 1;
        } else {
            if (__builtin_expect(bit + length <= XMA_PACKET_BITS, 1)) {
                bit += length;
                const unsigned char *p = packet_at(c, packet);
                unsigned tbit = bit - 1u;
                trailer = (p[tbit >> 3] >> (7u - (tbit & 7u))) & 1u;
            } else if (!stream_advance(c, &packet, &bit, length - 1) || !stream_read(c, &packet, &bit, 1, &trailer)) {
                c->done = 1;
                break;
            }
        }
        if (packet != start_packet) {
            // a frame that crosses into another packet is the last to start in its first one; the next starts where
            // that packet's header says (right after this frame)
            unsigned first = packet < c->packet_count ? packet_first_frame(c, packet) : 0;
            c->packet = packet;
            c->bit = first != 0 ? first : bit;
            if (first == 0)
                cursor_enter_packet(c, next_stream_packet(c, packet)); // sets done at the buffer's end
        } else if (trailer == 0 || bit + LOG2_FRAME_SIZE > XMA_PACKET_BITS) {
            // the last frame in its packet
            if (!cursor_enter_packet(c, next_stream_packet(c, packet)))
                c->done = 1;
        } else {
            c->bit = bit;
        }
        c->frame_index++;
        return length;
    }
    c->done = 1;
    return 0;
}

unsigned PORT_MS_ABI xma_cursor_next_frame(xma_cursor *c, unsigned char *frame) { return frame != 0 ? cursor_frame(c, frame) : 0; }

unsigned PORT_MS_ABI xma_cursor_skip_frame(xma_cursor *c) { return cursor_frame(c, 0); }
