// AArch64 NEON DSP kernels for xaudio_engine.cpp (reverb, resampler, batched mixer, interleave).
#include "xaudio_dsp.h"

#include <stdint.h>
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#define memset __builtin_memset
#define memcpy __builtin_memcpy

static const float k_reverb_tap_gains[4] = {0.62f, 0.50f, 0.37f, 0.28f};

// ---- FPCR flush-to-zero -------------------------------------------------------------------------------------------

unsigned long long PORT_MS_ABI xaudio_fpcr_enter_ftz(void)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (!(fpcr & (1ull << 24))) {
        uint64_t ftz = fpcr | (1ull << 24);
        __asm__ volatile("msr fpcr, %0" : : "r"(ftz));
    }
    return (unsigned long long)fpcr;
#else
    return 0ull;
#endif
}

void PORT_MS_ABI xaudio_fpcr_leave(unsigned long long saved)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    if (!(saved & (1ull << 24))) {
        uint64_t fpcr;
        __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
        if (fpcr & (1ull << 24)) {
            fpcr &= ~(1ull << 24);
            __asm__ volatile("msr fpcr, %0" : : "r"(fpcr));
        }
    }
#else
    (void)saved;
#endif
}

// ---- zero check ---------------------------------------------------------------------------------------------------

int PORT_MS_ABI xaudio_buffer_is_zero(const float *buf, unsigned int count)
{
    unsigned int i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    uint32x4_t acc = vdupq_n_u32(0u);
    const uint32x4_t mask = vdupq_n_u32(0x7fffffffu);
    for (; i + 16u <= count; i += 16u) {
        uint32x4_t a = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 0)), mask);
        uint32x4_t b = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 4)), mask);
        uint32x4_t c = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 8)), mask);
        uint32x4_t d = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 12)), mask);
        acc = vorrq_u32(acc, vorrq_u32(vorrq_u32(a, b), vorrq_u32(c, d)));
    }
    for (; i + 4u <= count; i += 4u)
        acc = vorrq_u32(acc, vandq_u32(vld1q_u32((const uint32_t *)(buf + i)), mask));
    if (vmaxvq_u32(acc) != 0u)
        return 0;
#endif
    for (; i < count; i++) {
        uint32_t bits;
        memcpy(&bits, buf + i, 4);
        if ((bits & 0x7fffffffu) != 0u)
            return 0;
    }
    return 1;
}

// ---- block-based NEON reverb --------------------------------------------------------------------------------------

#if defined(__aarch64__) || defined(_M_ARM64)
static inline void transpose_4x4(float32x4_t r0, float32x4_t r1, float32x4_t r2, float32x4_t r3,
                                 float32x4_t *c0, float32x4_t *c1, float32x4_t *c2, float32x4_t *c3)
{
    float32x4_t a0 = vtrn1q_f32(r0, r1);
    float32x4_t a1 = vtrn2q_f32(r0, r1);
    float32x4_t a2 = vtrn1q_f32(r2, r3);
    float32x4_t a3 = vtrn2q_f32(r2, r3);
    *c0 = vreinterpretq_f32_f64(vtrn1q_f64(vreinterpretq_f64_f32(a0), vreinterpretq_f64_f32(a2)));
    *c1 = vreinterpretq_f32_f64(vtrn1q_f64(vreinterpretq_f64_f32(a1), vreinterpretq_f64_f32(a3)));
    *c2 = vreinterpretq_f32_f64(vtrn2q_f64(vreinterpretq_f64_f32(a0), vreinterpretq_f64_f32(a2)));
    *c3 = vreinterpretq_f32_f64(vtrn2q_f64(vreinterpretq_f64_f32(a1), vreinterpretq_f64_f32(a3)));
}
#endif

static inline unsigned int predelay_sub(unsigned int base, unsigned int delay)
{
    return base >= delay ? base - delay : base + XAUDIO_REVERB_PREDELAY - delay;
}

static inline unsigned int predelay_next(unsigned int base)
{
    unsigned int next = base + XAUDIO_DSP_FRAME_SAMPLES;
    return next >= XAUDIO_REVERB_PREDELAY ? 0u : next;
}

static inline const float *read_predelay_256(const float *pd, unsigned int start, float *tmp)
{
    if (__builtin_expect(start + XAUDIO_DSP_FRAME_SAMPLES <= XAUDIO_REVERB_PREDELAY, 1))
        return pd + start;
    unsigned int n1 = XAUDIO_REVERB_PREDELAY - start;
    memcpy(tmp, pd + start, n1 * sizeof(float));
    memcpy(tmp + n1, pd, (XAUDIO_DSP_FRAME_SAMPLES - n1) * sizeof(float));
    return tmp;
}

void PORT_MS_ABI xaudio_reverb_process(xaudio_reverb_state *st, float *samples, unsigned int channels)
{
    // If all delay lines are still at initial zero and input is silent, output is exact silence.
    // Still advance the ring cursors so later density/length changes wrap at the exact same phase as scalar.
    if (st->silent) {
        if (xaudio_buffer_is_zero(samples, XAUDIO_DSP_FRAME_SAMPLES)) {
            st->predelay_at = predelay_next(st->predelay_at);
            for (unsigned int c = 0; c < XAUDIO_REVERB_COMBS; c++) {
                unsigned int len = st->comb_length[c];
                unsigned int at = st->comb_at[c];
                unsigned int rem = XAUDIO_DSP_FRAME_SAMPLES;
                if (at >= len) {
                    at = 0u;
                    rem--;
                }
                st->comb_at[c] = (at + rem) % len;
            }
            for (unsigned int a = 0; a < XAUDIO_REVERB_ALLPASSES; a++) {
                unsigned int len = st->allpass_length[a];
                unsigned int at = st->allpass_at[a];
                unsigned int rem = XAUDIO_DSP_FRAME_SAMPLES;
                if (at >= len) {
                    at = 0u;
                    rem--;
                }
                st->allpass_at[a] = (at + rem) % len;
            }
            for (unsigned int c = 1; c < channels; c++)
                memset(samples + c * XAUDIO_DSP_FRAME_SAMPLES, 0, XAUDIO_DSP_FRAME_SAMPLES * sizeof(float));
            return;
        }
        st->silent = 0u;
    }

    const unsigned int base = st->predelay_at;
    float *const pd_dst = st->predelay + base;

    // Stage 1: input one-pole lowpass into predelay[base .. base + 255] (base is always 256-aligned).
    {
        const float coeff = st->input_coeff;
        if (coeff == 0.0f) {
            memcpy(pd_dst, samples, XAUDIO_DSP_FRAME_SAMPLES * sizeof(float));
            st->input_filter = samples[XAUDIO_DSP_FRAME_SAMPLES - 1u];
        } else {
#if defined(__aarch64__) || defined(_M_ARM64)
            const float omc = 1.0f - coeff;
            const float c2 = coeff * coeff, c3 = c2 * coeff, c4 = c2 * c2;
            const float32x4_t vzero = vdupq_n_f32(0.0f);
            const float32x4_t vomc = vdupq_n_f32(omc);
            const float32x4_t vc = vdupq_n_f32(coeff);
            const float32x4_t vc2 = vdupq_n_f32(c2);
            const float cpow_arr[4] = {coeff, c2, c3, c4};
            const float32x4_t vcpow = vld1q_f32(cpow_arr);
            float32x4_t vf = vdupq_n_f32(st->input_filter);
            __builtin_prefetch(pd_dst, 1, 1);
            __builtin_prefetch(pd_dst + 16u, 1, 1);
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                if ((i & 8u) == 0u && i + 32u < XAUDIO_DSP_FRAME_SAMPLES)
                    __builtin_prefetch(pd_dst + i + 32u, 1, 1);
                float32x4_t x0 = vld1q_f32(samples + i + 0u);
                float32x4_t x1 = vld1q_f32(samples + i + 4u);
                float32x4_t u0 = vmulq_f32(x0, vomc);
                float32x4_t u1 = vmulq_f32(x1, vomc);
                u0 = vfmaq_f32(u0, vc, vextq_f32(vzero, u0, 3));
                u1 = vfmaq_f32(u1, vc, vextq_f32(vzero, u1, 3));
                u0 = vfmaq_f32(u0, vc2, vextq_f32(vzero, u0, 2));
                u1 = vfmaq_f32(u1, vc2, vextq_f32(vzero, u1, 2));
                float32x4_t vf0 = vfmaq_laneq_f32(u0, vcpow, vf, 3);
                vst1q_f32(pd_dst + i + 0u, vf0);
                vf = vfmaq_laneq_f32(u1, vcpow, vf0, 3);
                vst1q_f32(pd_dst + i + 4u, vf);
            }
            st->input_filter = vgetq_lane_f32(vf, 3);
#else
            float f = st->input_filter;
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i++) {
                float x = samples[i];
                f = x + coeff * (f - x);
                pd_dst[i] = f;
            }
            st->input_filter = f;
#endif
        }
    }

    // Stage 2: early reflection taps (written directly into samples[], which is dead after Stage 1) and late feed.
    float late_in_tmp[XAUDIO_DSP_FRAME_SAMPLES] __attribute__((aligned(16)));
    const float g_early = st->room * st->reflections;
    const float g_late = st->room * st->reverb;

    if (g_early != 0.0f) {
        float tap_tmp0[XAUDIO_DSP_FRAME_SAMPLES] __attribute__((aligned(16)));
        float tap_tmp1[XAUDIO_DSP_FRAME_SAMPLES] __attribute__((aligned(16)));
        float tap_tmp2[XAUDIO_DSP_FRAME_SAMPLES] __attribute__((aligned(16)));
        float tap_tmp3[XAUDIO_DSP_FRAME_SAMPLES] __attribute__((aligned(16)));
        const float *p0 = read_predelay_256(st->predelay, predelay_sub(base, st->tap_delay[0]), tap_tmp0);
        const float *p1 = read_predelay_256(st->predelay, predelay_sub(base, st->tap_delay[1]), tap_tmp1);
        const float *p2 = read_predelay_256(st->predelay, predelay_sub(base, st->tap_delay[2]), tap_tmp2);
        const float *p3 = read_predelay_256(st->predelay, predelay_sub(base, st->tap_delay[3]), tap_tmp3);
#if defined(__aarch64__) || defined(_M_ARM64)
        // Bake g_early directly into tap gains; 2x unrolled (8 floats/iter) hides 4-cycle A53 FMLA latency.
        const float32x4_t vg0 = vdupq_n_f32(g_early * k_reverb_tap_gains[0]);
        const float32x4_t vg1 = vdupq_n_f32(g_early * k_reverb_tap_gains[1]);
        const float32x4_t vg2 = vdupq_n_f32(g_early * k_reverb_tap_gains[2]);
        const float32x4_t vg3 = vdupq_n_f32(g_early * k_reverb_tap_gains[3]);
        __builtin_prefetch(p0, 0, 0);
        __builtin_prefetch(p1, 0, 0);
        __builtin_prefetch(p2, 0, 0);
        __builtin_prefetch(p3, 0, 0);
        __builtin_prefetch(p0 + 16u, 0, 0);
        __builtin_prefetch(p1 + 16u, 0, 0);
        __builtin_prefetch(p2 + 16u, 0, 0);
        __builtin_prefetch(p3 + 16u, 0, 0);
        for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 16u) {
            if (i + 32u < XAUDIO_DSP_FRAME_SAMPLES) {
                __builtin_prefetch(p0 + i + 32u, 0, 0);
                __builtin_prefetch(p1 + i + 32u, 0, 0);
                __builtin_prefetch(p2 + i + 32u, 0, 0);
                __builtin_prefetch(p3 + i + 32u, 0, 0);
            }
            for (unsigned int u = 0u; u < 16u; u += 8u) {
                float32x4_t e0 = vmulq_f32(vld1q_f32(p0 + i + u + 0u), vg0);
                float32x4_t e1 = vmulq_f32(vld1q_f32(p0 + i + u + 4u), vg0);
                e0 = vfmaq_f32(e0, vld1q_f32(p1 + i + u + 0u), vg1);
                e1 = vfmaq_f32(e1, vld1q_f32(p1 + i + u + 4u), vg1);
                e0 = vfmaq_f32(e0, vld1q_f32(p2 + i + u + 0u), vg2);
                e1 = vfmaq_f32(e1, vld1q_f32(p2 + i + u + 4u), vg2);
                e0 = vfmaq_f32(e0, vld1q_f32(p3 + i + u + 0u), vg3);
                e1 = vfmaq_f32(e1, vld1q_f32(p3 + i + u + 4u), vg3);
                vst1q_f32(samples + i + u + 0u, e0);
                vst1q_f32(samples + i + u + 4u, e1);
            }
        }
#else
        for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i++) {
            samples[i] = g_early * (k_reverb_tap_gains[0] * p0[i] + k_reverb_tap_gains[1] * p1[i] +
                                    k_reverb_tap_gains[2] * p2[i] + k_reverb_tap_gains[3] * p3[i]);
        }
#endif
    }

    const float *const late_in =
        read_predelay_256(st->predelay, predelay_sub(base, st->late_delay), late_in_tmp);
    st->predelay_at = predelay_next(base);
#if defined(__aarch64__) || defined(_M_ARM64)
    __builtin_prefetch(late_in, 0, 1);
    __builtin_prefetch(late_in + 16u, 0, 1);
#endif

    // Stage 3: eight damped comb filters, processed 2 at a time with 4-wide NEON block-IIR.
    // Rescaling state F = f / (1 - d) turns f = (1-d)*y + d*f into F = y + d*F (zero transposes, zero (1-d) muls,
    // only 2 comb buffers active at once to eliminate 4-way L1D set conflicts, interleaved pair hides FMA latency).
    float late[XAUDIO_DSP_FRAME_SAMPLES] __attribute__((aligned(16)));
    {
#if defined(__aarch64__) || defined(_M_ARM64)
        const float32x4_t vzero = vdupq_n_f32(0.0f);
        for (unsigned int pair = 0u; pair < XAUDIO_REVERB_COMBS; pair += 2u) {
            const unsigned int cA = pair, cB = pair + 1u;
            float *const lA = st->combs[cA], *const lB = st->combs[cB];
            const unsigned int lenA = st->comb_length[cA], lenB = st->comb_length[cB];
            unsigned int atA = st->comb_at[cA], atB = st->comb_at[cB];

            const float dA = st->comb_damping[cA], dB = st->comb_damping[cB];
            const float omdA = 1.0f - dA, omdB = 1.0f - dB;
            const float fbA_s = st->comb_feedback[cA] * omdA;
            const float fbB_s = st->comb_feedback[cB] * omdB;
            const float igA = st->comb_input[cA], igB = st->comb_input[cB];

            const float dA2 = dA * dA, dA3 = dA2 * dA, dA4 = dA2 * dA2;
            const float dB2 = dB * dB, dB3 = dB2 * dB, dB4 = dB2 * dB2;
            const float dpA_arr[4] = {dA, dA2, dA3, dA4};
            const float dpB_arr[4] = {dB, dB2, dB3, dB4};
            const float32x4_t vdA = vdupq_n_f32(dA), vdB = vdupq_n_f32(dB);
            const float32x4_t vd2A = vdupq_n_f32(dA2), vd2B = vdupq_n_f32(dB2);
            const float32x4_t vdpA = vld1q_f32(dpA_arr), vdpB = vld1q_f32(dpB_arr);
            const float32x4_t vfbA = vdupq_n_f32(fbA_s), vfbB = vdupq_n_f32(fbB_s);
            const float32x4_t vigA = vdupq_n_f32(igA), vigB = vdupq_n_f32(igB);
            float32x4_t vFA = vdupq_n_f32(st->comb_filter[cA] / omdA);
            float32x4_t vFB = vdupq_n_f32(st->comb_filter[cB] / omdB);

            unsigned int pos = 0u;
            while (pos < XAUDIO_DSP_FRAME_SAMPLES) {
                unsigned int chunk = XAUDIO_DSP_FRAME_SAMPLES - pos;
                if (__builtin_expect(atA >= lenA || atB >= lenB, 0)) {
                    chunk = 1u;
                } else {
                    unsigned int remA = lenA - atA, remB = lenB - atB;
                    if (remA < chunk) chunk = remA;
                    if (remB < chunk) chunk = remB;
                }
                unsigned int k = 0u;
                if (chunk >= 16u) {
                    __builtin_prefetch(lA + atA, 1, 1);
                    __builtin_prefetch(lB + atB, 1, 1);
                    if (chunk >= 32u) {
                        __builtin_prefetch(lA + atA + 16u, 1, 1);
                        __builtin_prefetch(lB + atB + 16u, 1, 1);
                    }
                }
#define COMB_PAIR_STEP_FIRST(off) \
                do { \
                    const unsigned int _k = k + (off); \
                    float32x4_t yA = vld1q_f32(lA + atA + _k); \
                    float32x4_t yB = vld1q_f32(lB + atB + _k); \
                    float32x4_t li = vld1q_f32(late_in + pos + _k); \
                    float32x4_t uA = vfmaq_f32(yA, vdA, vextq_f32(vzero, yA, 3)); \
                    float32x4_t uB = vfmaq_f32(yB, vdB, vextq_f32(vzero, yB, 3)); \
                    float32x4_t sAB = vaddq_f32(yA, yB); \
                    float32x4_t liA = vmulq_f32(li, vigA); \
                    float32x4_t liB = vmulq_f32(li, vigB); \
                    uA = vfmaq_f32(uA, vd2A, vextq_f32(vzero, uA, 2)); \
                    uB = vfmaq_f32(uB, vd2B, vextq_f32(vzero, uB, 2)); \
                    vst1q_f32(late + pos + _k, sAB); \
                    vFA = vfmaq_laneq_f32(uA, vdpA, vFA, 3); \
                    vFB = vfmaq_laneq_f32(uB, vdpB, vFB, 3); \
                    vst1q_f32(lA + atA + _k, vfmaq_f32(liA, vFA, vfbA)); \
                    vst1q_f32(lB + atB + _k, vfmaq_f32(liB, vFB, vfbB)); \
                } while (0)

#define COMB_PAIR_STEP_ACCUM(off) \
                do { \
                    const unsigned int _k = k + (off); \
                    float32x4_t yA = vld1q_f32(lA + atA + _k); \
                    float32x4_t yB = vld1q_f32(lB + atB + _k); \
                    float32x4_t li = vld1q_f32(late_in + pos + _k); \
                    float32x4_t prev_l = vld1q_f32(late + pos + _k); \
                    float32x4_t uA = vfmaq_f32(yA, vdA, vextq_f32(vzero, yA, 3)); \
                    float32x4_t uB = vfmaq_f32(yB, vdB, vextq_f32(vzero, yB, 3)); \
                    float32x4_t sAB = vaddq_f32(yA, yB); \
                    float32x4_t liA = vmulq_f32(li, vigA); \
                    float32x4_t liB = vmulq_f32(li, vigB); \
                    uA = vfmaq_f32(uA, vd2A, vextq_f32(vzero, uA, 2)); \
                    uB = vfmaq_f32(uB, vd2B, vextq_f32(vzero, uB, 2)); \
                    vst1q_f32(late + pos + _k, vaddq_f32(prev_l, sAB)); \
                    vFA = vfmaq_laneq_f32(uA, vdpA, vFA, 3); \
                    vFB = vfmaq_laneq_f32(uB, vdpB, vFB, 3); \
                    vst1q_f32(lA + atA + _k, vfmaq_f32(liA, vFA, vfbA)); \
                    vst1q_f32(lB + atB + _k, vfmaq_f32(liB, vFB, vfbB)); \
                } while (0)

                if (pair == 0u) {
                    for (; k + 16u <= chunk; k += 16u) {
                        if (k + 32u < chunk) {
                            __builtin_prefetch(lA + atA + k + 32u, 1, 1);
                            __builtin_prefetch(lB + atB + k + 32u, 1, 1);
                            __builtin_prefetch(late_in + pos + k + 32u, 0, 1);
                        }
                        COMB_PAIR_STEP_FIRST(0u);
                        COMB_PAIR_STEP_FIRST(4u);
                        COMB_PAIR_STEP_FIRST(8u);
                        COMB_PAIR_STEP_FIRST(12u);
                    }
                    for (; k + 4u <= chunk; k += 4u)
                        COMB_PAIR_STEP_FIRST(0u);
                } else {
                    for (; k + 16u <= chunk; k += 16u) {
                        if (k + 32u < chunk) {
                            __builtin_prefetch(lA + atA + k + 32u, 1, 1);
                            __builtin_prefetch(lB + atB + k + 32u, 1, 1);
                        }
                        COMB_PAIR_STEP_ACCUM(0u);
                        COMB_PAIR_STEP_ACCUM(4u);
                        COMB_PAIR_STEP_ACCUM(8u);
                        COMB_PAIR_STEP_ACCUM(12u);
                    }
                    for (; k + 4u <= chunk; k += 4u)
                        COMB_PAIR_STEP_ACCUM(0u);
                }
#undef COMB_PAIR_STEP_ACCUM
#undef COMB_PAIR_STEP_FIRST
                if (k < chunk) {
                    float FA = vgetq_lane_f32(vFA, 3);
                    float FB = vgetq_lane_f32(vFB, 3);
                    for (; k < chunk; k++) {
                        float yA = lA[atA + k], yB = lB[atB + k];
                        float sAB = yA + yB;
                        late[pos + k] = (pair == 0u) ? sAB : (late[pos + k] + sAB);
                        FA = yA + dA * FA;
                        FB = yB + dB * FB;
                        float lin = late_in[pos + k];
                        lA[atA + k] = lin * igA + FA * fbA_s;
                        lB[atB + k] = lin * igB + FB * fbB_s;
                    }
                    vFA = vdupq_n_f32(FA);
                    vFB = vdupq_n_f32(FB);
                }
                atA += chunk;
                if (atA >= lenA) atA = 0u;
                atB += chunk;
                if (atB >= lenB) atB = 0u;
                pos += chunk;
            }
            st->comb_filter[cA] = vgetq_lane_f32(vFA, 3) * omdA;
            st->comb_filter[cB] = vgetq_lane_f32(vFB, 3) * omdB;
            st->comb_at[cA] = atA;
            st->comb_at[cB] = atB;
        }
        __builtin_prefetch(st->allpasses[0] + st->allpass_at[0], 1, 1);
        __builtin_prefetch(st->allpasses[0] + st->allpass_at[0] + 16u, 1, 1);
#else
        unsigned int at[XAUDIO_REVERB_COMBS];
        const unsigned int *const len = st->comb_length;
        for (unsigned int c = 0; c < XAUDIO_REVERB_COMBS; c++)
            at[c] = st->comb_at[c];
        for (unsigned int pos = 0u; pos < XAUDIO_DSP_FRAME_SAMPLES; pos++) {
            float sum = 0.0f;
            float lin = late_in[pos];
            for (unsigned int c = 0; c < XAUDIO_REVERB_COMBS; c++) {
                float y = st->combs[c][at[c]];
                sum += y;
                st->comb_filter[c] = y + st->comb_damping[c] * (st->comb_filter[c] - y);
                st->combs[c][at[c]] = lin * st->comb_input[c] + st->comb_filter[c] * st->comb_feedback[c];
                if (++at[c] >= len[c])
                    at[c] = 0u;
            }
            late[pos] = sum;
        }
        for (unsigned int c = 0; c < XAUDIO_REVERB_COMBS; c++)
            st->comb_at[c] = at[c];
#endif
    }

    // Stage 4 + 5: first 3 series allpasses in-place on late[], then 4th allpass fused with early+late combine & NaN guard.
    {
        const float g = st->allpass_feedback;
#if defined(__aarch64__) || defined(_M_ARM64)
        const float32x4_t vg = vdupq_n_f32(g);
#endif
        for (unsigned int a = 0; a < XAUDIO_REVERB_ALLPASSES - 1u; a++) {
            float *const line = st->allpasses[a];
            const unsigned int len = st->allpass_length[a];
            unsigned int at = st->allpass_at[a];
            unsigned int pos = 0u;

            if (__builtin_expect(at >= len, 0)) {
                float delayed = line[at];
                float v = late[0] + g * delayed;
                line[at] = v;
                late[0] = delayed - g * v;
                at = 0u;
                pos = 1u;
            }

            while (pos < XAUDIO_DSP_FRAME_SAMPLES) {
                unsigned int chunk = len - at;
                if (chunk > XAUDIO_DSP_FRAME_SAMPLES - pos)
                    chunk = XAUDIO_DSP_FRAME_SAMPLES - pos;
                unsigned int k = 0u;
#if defined(__aarch64__) || defined(_M_ARM64)
                if (chunk >= 16u) {
                    __builtin_prefetch(line + at, 1, 1);
                    if (chunk >= 32u)
                        __builtin_prefetch(line + at + 16u, 1, 1);
                }
                for (; k + 16u <= chunk; k += 16u) {
                    if (k + 32u < chunk)
                        __builtin_prefetch(line + at + k + 32u, 1, 1);
                    // 4x unrolled (16 floats = 1 cache line) hides 4-cycle A53 FMLA latency with <= 13 NEON regs.
                    float32x4_t d0 = vld1q_f32(line + at + k + 0u);
                    float32x4_t d1 = vld1q_f32(line + at + k + 4u);
                    float32x4_t d2 = vld1q_f32(line + at + k + 8u);
                    float32x4_t d3 = vld1q_f32(line + at + k + 12u);
                    float32x4_t v0 = vfmaq_f32(vld1q_f32(late + pos + k + 0u), vg, d0);
                    float32x4_t v1 = vfmaq_f32(vld1q_f32(late + pos + k + 4u), vg, d1);
                    float32x4_t v2 = vfmaq_f32(vld1q_f32(late + pos + k + 8u), vg, d2);
                    float32x4_t v3 = vfmaq_f32(vld1q_f32(late + pos + k + 12u), vg, d3);
                    vst1q_f32(line + at + k + 0u, v0);
                    vst1q_f32(line + at + k + 4u, v1);
                    vst1q_f32(line + at + k + 8u, v2);
                    vst1q_f32(line + at + k + 12u, v3);
                    vst1q_f32(late + pos + k + 0u, vfmsq_f32(d0, vg, v0));
                    vst1q_f32(late + pos + k + 4u, vfmsq_f32(d1, vg, v1));
                    vst1q_f32(late + pos + k + 8u, vfmsq_f32(d2, vg, v2));
                    vst1q_f32(late + pos + k + 12u, vfmsq_f32(d3, vg, v3));
                }
                for (; k + 4u <= chunk; k += 4u) {
                    float32x4_t delayed = vld1q_f32(line + at + k);
                    float32x4_t x = vld1q_f32(late + pos + k);
                    float32x4_t v = vfmaq_f32(x, vg, delayed);
                    vst1q_f32(line + at + k, v);
                    vst1q_f32(late + pos + k, vfmsq_f32(delayed, vg, v));
                }
#endif
                for (; k < chunk; k++) {
                    float delayed = line[at + k];
                    float v = late[pos + k] + g * delayed;
                    line[at + k] = v;
                    late[pos + k] = delayed - g * v;
                }
                at += chunk;
                if (at >= len)
                    at = 0u;
                pos += chunk;
            }
            st->allpass_at[a] = at;
        }

        // Final allpass (a == 3) fused with Stage 5 output combine + NaN guard into samples[0..255].
        {
            float *const line = st->allpasses[XAUDIO_REVERB_ALLPASSES - 1u];
            const unsigned int len = st->allpass_length[XAUDIO_REVERB_ALLPASSES - 1u];
            unsigned int at = st->allpass_at[XAUDIO_REVERB_ALLPASSES - 1u];
            unsigned int pos = 0u;
            const int silent_out = (g_early == 0.0f && g_late == 0.0f);
            const int has_early = (g_early != 0.0f);

            if (__builtin_expect(at >= len, 0)) {
                float delayed = line[at];
                float v = late[0] + g * delayed;
                line[at] = v;
                if (!silent_out) {
                    float y = (has_early ? samples[0] : 0.0f) + g_late * (delayed - g * v);
                    samples[0] = y == y ? y : 0.0f;
                }
                at = 0u;
                pos = 1u;
            }

            while (pos < XAUDIO_DSP_FRAME_SAMPLES) {
                unsigned int chunk = len - at;
                if (chunk > XAUDIO_DSP_FRAME_SAMPLES - pos)
                    chunk = XAUDIO_DSP_FRAME_SAMPLES - pos;
                unsigned int k = 0u;
#if defined(__aarch64__) || defined(_M_ARM64)
                if (chunk >= 16u) {
                    __builtin_prefetch(line + at, 1, 1);
                    if (chunk >= 32u)
                        __builtin_prefetch(line + at + 16u, 1, 1);
                }
                if (silent_out) {
                    for (; k + 8u <= chunk; k += 8u) {
                        float32x4_t d0 = vld1q_f32(line + at + k + 0u);
                        float32x4_t d1 = vld1q_f32(line + at + k + 4u);
                        vst1q_f32(line + at + k + 0u, vfmaq_f32(vld1q_f32(late + pos + k + 0u), vg, d0));
                        vst1q_f32(line + at + k + 4u, vfmaq_f32(vld1q_f32(late + pos + k + 4u), vg, d1));
                    }
                    for (; k + 4u <= chunk; k += 4u) {
                        float32x4_t d0 = vld1q_f32(line + at + k);
                        vst1q_f32(line + at + k, vfmaq_f32(vld1q_f32(late + pos + k), vg, d0));
                    }
                } else {
                    const float32x4_t vgl = vdupq_n_f32(g_late);
                    if (has_early) {
                        for (; k + 16u <= chunk; k += 16u) {
                            if (k + 32u < chunk)
                                __builtin_prefetch(line + at + k + 32u, 1, 1);
                            float32x4_t d0 = vld1q_f32(line + at + k + 0u);
                            float32x4_t d1 = vld1q_f32(line + at + k + 4u);
                            float32x4_t d2 = vld1q_f32(line + at + k + 8u);
                            float32x4_t d3 = vld1q_f32(line + at + k + 12u);
                            float32x4_t v0 = vfmaq_f32(vld1q_f32(late + pos + k + 0u), vg, d0);
                            float32x4_t v1 = vfmaq_f32(vld1q_f32(late + pos + k + 4u), vg, d1);
                            float32x4_t v2 = vfmaq_f32(vld1q_f32(late + pos + k + 8u), vg, d2);
                            float32x4_t v3 = vfmaq_f32(vld1q_f32(late + pos + k + 12u), vg, d3);
                            vst1q_f32(line + at + k + 0u, v0);
                            vst1q_f32(line + at + k + 4u, v1);
                            vst1q_f32(line + at + k + 8u, v2);
                            vst1q_f32(line + at + k + 12u, v3);
                            float32x4_t ap0 = vfmsq_f32(d0, vg, v0);
                            float32x4_t ap1 = vfmsq_f32(d1, vg, v1);
                            float32x4_t ap2 = vfmsq_f32(d2, vg, v2);
                            float32x4_t ap3 = vfmsq_f32(d3, vg, v3);
                            float32x4_t y0 = vfmaq_f32(vld1q_f32(samples + pos + k + 0u), ap0, vgl);
                            float32x4_t y1 = vfmaq_f32(vld1q_f32(samples + pos + k + 4u), ap1, vgl);
                            float32x4_t y2 = vfmaq_f32(vld1q_f32(samples + pos + k + 8u), ap2, vgl);
                            float32x4_t y3 = vfmaq_f32(vld1q_f32(samples + pos + k + 12u), ap3, vgl);
                            uint32x4_t m0 = vceqq_f32(y0, y0), m1 = vceqq_f32(y1, y1);
                            uint32x4_t m2 = vceqq_f32(y2, y2), m3 = vceqq_f32(y3, y3);
                            vst1q_f32(samples + pos + k + 0u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y0), m0)));
                            vst1q_f32(samples + pos + k + 4u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y1), m1)));
                            vst1q_f32(samples + pos + k + 8u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y2), m2)));
                            vst1q_f32(samples + pos + k + 12u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y3), m3)));
                        }
                        for (; k + 4u <= chunk; k += 4u) {
                            float32x4_t d0 = vld1q_f32(line + at + k);
                            float32x4_t v0 = vfmaq_f32(vld1q_f32(late + pos + k), vg, d0);
                            vst1q_f32(line + at + k, v0);
                            float32x4_t y0 = vfmaq_f32(vld1q_f32(samples + pos + k), vfmsq_f32(d0, vg, v0), vgl);
                            y0 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y0), vceqq_f32(y0, y0)));
                            vst1q_f32(samples + pos + k, y0);
                        }
                    } else {
                        for (; k + 16u <= chunk; k += 16u) {
                            if (k + 32u < chunk)
                                __builtin_prefetch(line + at + k + 32u, 1, 1);
                            float32x4_t d0 = vld1q_f32(line + at + k + 0u);
                            float32x4_t d1 = vld1q_f32(line + at + k + 4u);
                            float32x4_t d2 = vld1q_f32(line + at + k + 8u);
                            float32x4_t d3 = vld1q_f32(line + at + k + 12u);
                            float32x4_t v0 = vfmaq_f32(vld1q_f32(late + pos + k + 0u), vg, d0);
                            float32x4_t v1 = vfmaq_f32(vld1q_f32(late + pos + k + 4u), vg, d1);
                            float32x4_t v2 = vfmaq_f32(vld1q_f32(late + pos + k + 8u), vg, d2);
                            float32x4_t v3 = vfmaq_f32(vld1q_f32(late + pos + k + 12u), vg, d3);
                            vst1q_f32(line + at + k + 0u, v0);
                            vst1q_f32(line + at + k + 4u, v1);
                            vst1q_f32(line + at + k + 8u, v2);
                            vst1q_f32(line + at + k + 12u, v3);
                            float32x4_t ap0 = vfmsq_f32(d0, vg, v0);
                            float32x4_t ap1 = vfmsq_f32(d1, vg, v1);
                            float32x4_t ap2 = vfmsq_f32(d2, vg, v2);
                            float32x4_t ap3 = vfmsq_f32(d3, vg, v3);
                            float32x4_t y0 = vmulq_f32(ap0, vgl);
                            float32x4_t y1 = vmulq_f32(ap1, vgl);
                            float32x4_t y2 = vmulq_f32(ap2, vgl);
                            float32x4_t y3 = vmulq_f32(ap3, vgl);
                            uint32x4_t m0 = vceqq_f32(y0, y0), m1 = vceqq_f32(y1, y1);
                            uint32x4_t m2 = vceqq_f32(y2, y2), m3 = vceqq_f32(y3, y3);
                            vst1q_f32(samples + pos + k + 0u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y0), m0)));
                            vst1q_f32(samples + pos + k + 4u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y1), m1)));
                            vst1q_f32(samples + pos + k + 8u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y2), m2)));
                            vst1q_f32(samples + pos + k + 12u, vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y3), m3)));
                        }
                        for (; k + 4u <= chunk; k += 4u) {
                            float32x4_t d0 = vld1q_f32(line + at + k);
                            float32x4_t v0 = vfmaq_f32(vld1q_f32(late + pos + k), vg, d0);
                            vst1q_f32(line + at + k, v0);
                            float32x4_t y0 = vmulq_f32(vfmsq_f32(d0, vg, v0), vgl);
                            y0 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(y0), vceqq_f32(y0, y0)));
                            vst1q_f32(samples + pos + k, y0);
                        }
                    }
                }
#endif
                for (; k < chunk; k++) {
                    float delayed = line[at + k];
                    float v = late[pos + k] + g * delayed;
                    line[at + k] = v;
                    if (!silent_out) {
                        float y = (has_early ? samples[pos + k] : 0.0f) + g_late * (delayed - g * v);
                        samples[pos + k] = y == y ? y : 0.0f;
                    }
                }
                at += chunk;
                if (at >= len)
                    at = 0u;
                pos += chunk;
            }
            st->allpass_at[XAUDIO_REVERB_ALLPASSES - 1u] = at;
            if (silent_out) {
                memset(samples, 0, XAUDIO_DSP_FRAME_SAMPLES * channels * sizeof(float));
                return;
            }
        }
    }

    for (unsigned int c = 1; c < channels; c++)
        memcpy(samples + c * XAUDIO_DSP_FRAME_SAMPLES, samples, XAUDIO_DSP_FRAME_SAMPLES * sizeof(float));
}

// ---- planar cubic Hermite resampler -------------------------------------------------------------------------------

#if defined(__aarch64__) || defined(_M_ARM64)

static void resample_step1_exact(const float *fifo, unsigned int fifo_stride, unsigned int channels,
                                 unsigned int i0, float volume_from, float volume_to, float fade, float *mix)
{
    const int const_gain = (volume_from == volume_to) && (fade < 0.0f);
    if (const_gain) {
        if (volume_to == 1.0f) {
            for (unsigned int c = 0; c < channels; c++)
                memcpy(mix + c * XAUDIO_DSP_FRAME_SAMPLES, fifo + c * fifo_stride + i0,
                       XAUDIO_DSP_FRAME_SAMPLES * sizeof(float));
            return;
        }
        const float32x4_t vg = vdupq_n_f32(volume_to);
        for (unsigned int c = 0; c < channels; c++) {
            const float *src = fifo + c * fifo_stride + i0;
            float *dst = mix + c * XAUDIO_DSP_FRAME_SAMPLES;
            for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 8u) {
                vst1q_f32(dst + j + 0, vmulq_f32(vld1q_f32(src + j + 0), vg));
                vst1q_f32(dst + j + 4, vmulq_f32(vld1q_f32(src + j + 4), vg));
            }
        }
        return;
    }

    const float inv256 = 1.0f / 256.0f;
    const float vstep = (volume_to - volume_from) * inv256;
    const float32x4_t vvfrom = vdupq_n_f32(volume_from);
    const float32x4_t vvstep = vdupq_n_f32(vstep);
    const float32x4_t vfour = vdupq_n_f32(4.0f);
    const float32x4_t vone = vdupq_n_f32(1.0f);
    const float32x4_t vinv256 = vdupq_n_f32(inv256);
    const float32x4_t vfade = vdupq_n_f32(fade);
    const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
    const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float32x4_t vidx0 = vld1q_f32(idx0_arr);
    float32x4_t vidx1 = vld1q_f32(idx1_arr);
    for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
        float32x4_t vg = vfmaq_f32(vvfrom, vvstep, vidx1);
        if (fade >= 0.0f)
            vg = vmulq_f32(vg, vmulq_f32(vfade, vfmsq_f32(vone, vinv256, vidx0)));
        vidx0 = vaddq_f32(vidx0, vfour);
        vidx1 = vaddq_f32(vidx1, vfour);
        for (unsigned int c = 0; c < channels; c++) {
            const float *src = fifo + c * fifo_stride + i0 + j;
            vst1q_f32(mix + c * XAUDIO_DSP_FRAME_SAMPLES + j, vmulq_f32(vld1q_f32(src), vg));
        }
    }
}

static void resample_step1_frac(const float *fifo, unsigned int fifo_stride, unsigned int channels,
                                unsigned int i0, float t, float volume_from, float volume_to, float fade, float *mix)
{
    const float t2 = t * t, t3 = t2 * t;
    const float w0 = -0.5f * t + t2 - 0.5f * t3;
    const float w1 = 1.0f - 2.5f * t2 + 1.5f * t3;
    const float w2 = 0.5f * t + 2.0f * t2 - 1.5f * t3;
    const float w3 = -0.5f * t2 + 0.5f * t3;
    const int const_gain = (volume_from == volume_to) && (fade < 0.0f);

    if (const_gain) {
        const float32x4_t vw0 = vdupq_n_f32(w0 * volume_to);
        const float32x4_t vw1 = vdupq_n_f32(w1 * volume_to);
        const float32x4_t vw2 = vdupq_n_f32(w2 * volume_to);
        const float32x4_t vw3 = vdupq_n_f32(w3 * volume_to);
        for (unsigned int c = 0; c < channels; c++) {
            const float *src = fifo + c * fifo_stride + i0 - 1u;
            float *dst = mix + c * XAUDIO_DSP_FRAME_SAMPLES;
            float32x4_t cur = vld1q_f32(src);
            for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
                float32x4_t nxt = vld1q_f32(src + j + 4u);
                float32x4_t x0 = vextq_f32(cur, nxt, 1);
                float32x4_t x1 = vextq_f32(cur, nxt, 2);
                float32x4_t x2 = vextq_f32(cur, nxt, 3);
                float32x4_t out = vmulq_f32(cur, vw0);
                out = vfmaq_f32(out, x0, vw1);
                out = vfmaq_f32(out, x1, vw2);
                out = vfmaq_f32(out, x2, vw3);
                vst1q_f32(dst + j, out);
                cur = nxt;
            }
        }
        return;
    }

    const float32x4_t vw0 = vdupq_n_f32(w0), vw1 = vdupq_n_f32(w1), vw2 = vdupq_n_f32(w2), vw3 = vdupq_n_f32(w3);
    const float inv256 = 1.0f / 256.0f;
    const float vstep = (volume_to - volume_from) * inv256;
    const float32x4_t vvfrom = vdupq_n_f32(volume_from), vvstep = vdupq_n_f32(vstep);
    const float32x4_t vfour = vdupq_n_f32(4.0f), vone = vdupq_n_f32(1.0f);
    const float32x4_t vinv256 = vdupq_n_f32(inv256), vfade = vdupq_n_f32(fade);
    const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
    const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float32x4_t vidx0 = vld1q_f32(idx0_arr), vidx1 = vld1q_f32(idx1_arr);
    for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
        float32x4_t vg = vfmaq_f32(vvfrom, vvstep, vidx1);
        if (fade >= 0.0f)
            vg = vmulq_f32(vg, vmulq_f32(vfade, vfmsq_f32(vone, vinv256, vidx0)));
        vidx0 = vaddq_f32(vidx0, vfour);
        vidx1 = vaddq_f32(vidx1, vfour);
        for (unsigned int c = 0; c < channels; c++) {
            const float *s = fifo + c * fifo_stride + i0 - 1u + j;
            float32x4_t cur = vld1q_f32(s), nxt = vld1q_f32(s + 4u);
            float32x4_t out = vmulq_f32(cur, vw0);
            out = vfmaq_f32(out, vextq_f32(cur, nxt, 1), vw1);
            out = vfmaq_f32(out, vextq_f32(cur, nxt, 2), vw2);
            out = vfmaq_f32(out, vextq_f32(cur, nxt, 3), vw3);
            vst1q_f32(mix + c * XAUDIO_DSP_FRAME_SAMPLES + j, vmulq_f32(out, vg));
        }
    }
}

// Branchless 4-lane gather of (xm1, x0, x1, x2) from two contiguous 4-float loads [p..p+7].
// For 2/3 <= step < 1.0: vmask = (vfrac <= vfrac[0]) is all-1 before the single repeat and all-0 at/after it.
static inline void load_4_lt1_ptr(const float *p, uint32x4_t vmask,
                                  float32x4_t *xm1, float32x4_t *x0, float32x4_t *x1, float32x4_t *x2)
{
    float32x4_t v0 = vld1q_f32(p);
    float32x4_t v1 = vld1q_f32(p + 4u);
    float32x4_t wm1 = vextq_f32(v0, v0, 3);
    float32x4_t w1 = vextq_f32(v0, v1, 1);
    float32x4_t w2 = vextq_f32(v0, v1, 2);
    float32x4_t w3 = vextq_f32(v0, v1, 3);
    *xm1 = vbslq_f32(vmask, v0, wm1);
    *x0 = vbslq_f32(vmask, w1, v0);
    *x1 = vbslq_f32(vmask, w2, w1);
    *x2 = vbslq_f32(vmask, w3, w2);
}

static inline void load_4_lt1_branchless(const float *src, uint32_t i0, uint32x4_t vmask,
                                         float32x4_t *xm1, float32x4_t *x0, float32x4_t *x1, float32x4_t *x2)
{
    load_4_lt1_ptr(src + (i0 - 1u), vmask, xm1, x0, x1, x2);
}

// For 1.0 <= step <= 4/3: vmask = (vfrac >= vfrac[0]) is all-1 before the single skip and all-0 at/after it.
static inline void load_4_gt1_branchless(const float *src, uint32_t i0, uint32x4_t vmask,
                                         float32x4_t *xm1, float32x4_t *x0, float32x4_t *x1, float32x4_t *x2)
{
    const float *p = src + (i0 - 1u);
    float32x4_t v0 = vld1q_f32(p);
    float32x4_t v1 = vld1q_f32(p + 4u);
    float32x4_t w1 = vextq_f32(v0, v1, 1);
    float32x4_t w2 = vextq_f32(v0, v1, 2);
    float32x4_t w3 = vextq_f32(v0, v1, 3);
    *xm1 = vbslq_f32(vmask, v0, w1);
    *x0 = vbslq_f32(vmask, w1, w2);
    *x1 = vbslq_f32(vmask, w2, w3);
    *x2 = vbslq_f32(vmask, w3, v1);
}

// Precomputed 40-group (160-sample period) cubic Hermite table for 44100/48000 = 147/160 pitch-0 voices.
// Weights are 64B-aligned (40 exact cache lines = 2.56 KB, zero cache-line splits); masks share 1 cache line.
static float g_resamp_44k_w[40][16] __attribute__((aligned(64)));
static uint8_t g_resamp_44k_meta[40] __attribute__((aligned(64))); // (adv << 2) | mask_idx
static const uint32_t k_resamp_lt1_masks[4][4] __attribute__((aligned(64))) = {
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
    {0xFFFFFFFFu, 0u,          0u,          0u},
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0u,          0u},
    {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u},
};
static volatile int g_resamp_44k_state;

static void ensure_resamp_44k_table(void)
{
    if (__builtin_expect(__atomic_load_n(&g_resamp_44k_state, __ATOMIC_ACQUIRE) == 2, 1))
        return;
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_resamp_44k_state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (unsigned int g = 0u; g < 40u; g++) {
            unsigned int base_i = (4u * g * 147u) / 160u;
            unsigned int next_i = (4u * (g + 1u) * 147u) / 160u;
            unsigned int adv = next_i - base_i;
            unsigned int m_idx = 0u;
            for (unsigned int l = 0u; l < 4u; l++) {
                unsigned int num = (4u * g + l) * 147u;
                unsigned int idx = num / 160u;
                unsigned int rem = num % 160u;
                double t = (double)rem / 160.0;
                double t2 = t * t, t3 = t2 * t;
                g_resamp_44k_w[g][0u + l] = (float)(-0.5 * t + t2 - 0.5 * t3);
                g_resamp_44k_w[g][4u + l] = (float)(1.0 - 2.5 * t2 + 1.5 * t3);
                g_resamp_44k_w[g][8u + l] = (float)(0.5 * t + 2.0 * t2 - 1.5 * t3);
                g_resamp_44k_w[g][12u + l] = (float)(-0.5 * t2 + 0.5 * t3);
                if (m_idx == 0u && idx != base_i + l)
                    m_idx = l;
            }
            g_resamp_44k_meta[g] = (uint8_t)((adv << 2) | m_idx);
        }
        __atomic_store_n(&g_resamp_44k_state, 2, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&g_resamp_44k_state, __ATOMIC_ACQUIRE) != 2)
        ;
}

static void resample_44k_pitch0(const float *fifo, unsigned int fifo_stride, unsigned int channels,
                                unsigned int i0, unsigned int g0,
                                float volume_from, float volume_to, float fade, float *mix)
{
    ensure_resamp_44k_table();
    const int const_gain = (volume_from == volume_to) && (fade < 0.0f);
    const int unit_gain = const_gain && (volume_to == 1.0f);

    if (channels == 1u) {
        const float *p = fifo + (i0 - 1u);
        float *dst = mix;
        __builtin_prefetch(p, 0, 0);
        __builtin_prefetch(p + 16u, 0, 0);
        __builtin_prefetch(p + 32u, 0, 0);
        if (const_gain) {
            const float32x4_t vg = vdupq_n_f32(volume_to);
            unsigned int g = g0, rem = 64u, j = 0u;
            while (rem > 0u) {
                unsigned int cnt = 40u - g;
                if (cnt > rem)
                    cnt = rem;
                const uint8_t *meta = &g_resamp_44k_meta[g];
                unsigned int k = 0u;
                if (unit_gain) {
                    for (; k + 2u <= cnt; k += 2u, j += 8u) {
                        if ((j & 8u) == 0u)
                            __builtin_prefetch(p + 48u, 0, 0);
                        unsigned int mA = meta[k], mB = meta[k + 1u];
                        const float *pA = p;
                        const float *pB = p + (mA >> 2);
                        p = pB + (mB >> 2);
                        const float *wA = g_resamp_44k_w[g + k];
                        const float *wB = g_resamp_44k_w[g + k + 1u];
                        float32x4_t xm1A, x0A, x1A, x2A, xm1B, x0B, x1B, x2B;
                        load_4_lt1_ptr(pA, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                        float32x4_t a0 = vmulq_f32(vld1q_f32(wA + 0u), xm1A);
                        float32x4_t a2 = vmulq_f32(vld1q_f32(wA + 8u), x1A);
                        float32x4_t w1A = vld1q_f32(wA + 4u);
                        float32x4_t w3A = vld1q_f32(wA + 12u);
                        // Interleave pB gather while a0/a2 multiplies complete (hides 4-cycle A53 FP latency).
                        load_4_lt1_ptr(pB, vld1q_u32(k_resamp_lt1_masks[mB & 3u]), &xm1B, &x0B, &x1B, &x2B);
                        a0 = vfmaq_f32(a0, w1A, x0A);
                        a2 = vfmaq_f32(a2, w3A, x2A);
                        float32x4_t b0 = vmulq_f32(vld1q_f32(wB + 0u), xm1B);
                        float32x4_t b2 = vmulq_f32(vld1q_f32(wB + 8u), x1B);
                        float32x4_t w1B = vld1q_f32(wB + 4u);
                        float32x4_t w3B = vld1q_f32(wB + 12u);
                        vst1q_f32(dst + j + 0u, vaddq_f32(a0, a2));
                        b0 = vfmaq_f32(b0, w1B, x0B);
                        b2 = vfmaq_f32(b2, w3B, x2B);
                        vst1q_f32(dst + j + 4u, vaddq_f32(b0, b2));
                    }
                    if (k < cnt) {
                        unsigned int mA = meta[k];
                        const float *wA = g_resamp_44k_w[g + k];
                        float32x4_t xm1A, x0A, x1A, x2A;
                        load_4_lt1_ptr(p, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                        p += (mA >> 2);
                        float32x4_t a0 = vfmaq_f32(vmulq_f32(vld1q_f32(wA + 0u), xm1A), vld1q_f32(wA + 4u), x0A);
                        float32x4_t a2 = vfmaq_f32(vmulq_f32(vld1q_f32(wA + 8u), x1A), vld1q_f32(wA + 12u), x2A);
                        vst1q_f32(dst + j, vaddq_f32(a0, a2));
                        j += 4u;
                    }
                } else {
                    for (; k + 2u <= cnt; k += 2u, j += 8u) {
                        if ((j & 8u) == 0u)
                            __builtin_prefetch(p + 48u, 0, 0);
                        unsigned int mA = meta[k], mB = meta[k + 1u];
                        const float *pA = p;
                        const float *pB = p + (mA >> 2);
                        p = pB + (mB >> 2);
                        const float *wA = g_resamp_44k_w[g + k];
                        const float *wB = g_resamp_44k_w[g + k + 1u];
                        float32x4_t xm1A, x0A, x1A, x2A, xm1B, x0B, x1B, x2B;
                        load_4_lt1_ptr(pA, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                        float32x4_t a0 = vmulq_f32(vld1q_f32(wA + 0u), xm1A);
                        float32x4_t a2 = vmulq_f32(vld1q_f32(wA + 8u), x1A);
                        float32x4_t w1A = vld1q_f32(wA + 4u);
                        float32x4_t w3A = vld1q_f32(wA + 12u);
                        load_4_lt1_ptr(pB, vld1q_u32(k_resamp_lt1_masks[mB & 3u]), &xm1B, &x0B, &x1B, &x2B);
                        a0 = vfmaq_f32(a0, w1A, x0A);
                        a2 = vfmaq_f32(a2, w3A, x2A);
                        float32x4_t b0 = vmulq_f32(vld1q_f32(wB + 0u), xm1B);
                        float32x4_t b2 = vmulq_f32(vld1q_f32(wB + 8u), x1B);
                        float32x4_t w1B = vld1q_f32(wB + 4u);
                        float32x4_t w3B = vld1q_f32(wB + 12u);
                        float32x4_t sumA = vaddq_f32(a0, a2);
                        b0 = vfmaq_f32(b0, w1B, x0B);
                        b2 = vfmaq_f32(b2, w3B, x2B);
                        vst1q_f32(dst + j + 0u, vmulq_f32(sumA, vg));
                        vst1q_f32(dst + j + 4u, vmulq_f32(vaddq_f32(b0, b2), vg));
                    }
                    if (k < cnt) {
                        unsigned int mA = meta[k];
                        const float *wA = g_resamp_44k_w[g + k];
                        float32x4_t xm1A, x0A, x1A, x2A;
                        load_4_lt1_ptr(p, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                        p += (mA >> 2);
                        float32x4_t a0 = vfmaq_f32(vmulq_f32(vld1q_f32(wA + 0u), xm1A), vld1q_f32(wA + 4u), x0A);
                        float32x4_t a2 = vfmaq_f32(vmulq_f32(vld1q_f32(wA + 8u), x1A), vld1q_f32(wA + 12u), x2A);
                        vst1q_f32(dst + j, vmulq_f32(vaddq_f32(a0, a2), vg));
                        j += 4u;
                    }
                }
                g += cnt;
                if (g == 40u) g = 0u;
                rem -= cnt;
            }
            return;
        }
        const float inv256 = 1.0f / 256.0f;
        const float vstep = (volume_to - volume_from) * inv256;
        const float32x4_t vvfrom = vdupq_n_f32(volume_from);
        const float32x4_t vvstep = vdupq_n_f32(vstep);
        const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
        float32x4_t vg_cur = vfmaq_f32(vvfrom, vvstep, vld1q_f32(idx1_arr));
        const float32x4_t vgstep4 = vdupq_n_f32(4.0f * vstep);
        if (__builtin_expect(fade < 0.0f, 1)) {
            const float32x4_t vgstep8 = vdupq_n_f32(8.0f * vstep);
            float32x4_t vgB = vaddq_f32(vg_cur, vgstep4);
            unsigned int g = g0, rem = 64u, j = 0u;
            while (rem > 0u) {
                unsigned int cnt = 40u - g;
                if (cnt > rem)
                    cnt = rem;
                const uint8_t *meta = &g_resamp_44k_meta[g];
                unsigned int k = 0u;
                for (; k + 2u <= cnt; k += 2u, j += 8u) {
                    if ((j & 8u) == 0u)
                        __builtin_prefetch(p + 48u, 0, 0);
                    unsigned int mA = meta[k], mB = meta[k + 1u];
                    const float *pA = p;
                    const float *pB = p + (mA >> 2);
                    p = pB + (mB >> 2);
                    const float *wA = g_resamp_44k_w[g + k];
                    const float *wB = g_resamp_44k_w[g + k + 1u];
                    float32x4_t xm1A, x0A, x1A, x2A, xm1B, x0B, x1B, x2B;
                    load_4_lt1_ptr(pA, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                    float32x4_t a0 = vmulq_f32(vld1q_f32(wA + 0u), xm1A);
                    float32x4_t a2 = vmulq_f32(vld1q_f32(wA + 8u), x1A);
                    float32x4_t w1A = vld1q_f32(wA + 4u);
                    float32x4_t w3A = vld1q_f32(wA + 12u);
                    load_4_lt1_ptr(pB, vld1q_u32(k_resamp_lt1_masks[mB & 3u]), &xm1B, &x0B, &x1B, &x2B);
                    a0 = vfmaq_f32(a0, w1A, x0A);
                    a2 = vfmaq_f32(a2, w3A, x2A);
                    float32x4_t b0 = vmulq_f32(vld1q_f32(wB + 0u), xm1B);
                    float32x4_t b2 = vmulq_f32(vld1q_f32(wB + 8u), x1B);
                    float32x4_t w1B = vld1q_f32(wB + 4u);
                    float32x4_t w3B = vld1q_f32(wB + 12u);
                    float32x4_t sumA = vaddq_f32(a0, a2);
                    b0 = vfmaq_f32(b0, w1B, x0B);
                    b2 = vfmaq_f32(b2, w3B, x2B);
                    vst1q_f32(dst + j + 0u, vmulq_f32(sumA, vg_cur));
                    vst1q_f32(dst + j + 4u, vmulq_f32(vaddq_f32(b0, b2), vgB));
                    vg_cur = vaddq_f32(vg_cur, vgstep8);
                    vgB = vaddq_f32(vgB, vgstep8);
                }
                if (k < cnt) {
                    unsigned int mA = meta[k];
                    const float *wA = g_resamp_44k_w[g + k];
                    float32x4_t xm1A, x0A, x1A, x2A;
                    load_4_lt1_ptr(p, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                    p += (mA >> 2);
                    float32x4_t a0 = vfmaq_f32(vmulq_f32(vld1q_f32(wA + 0u), xm1A), vld1q_f32(wA + 4u), x0A);
                    float32x4_t a2 = vfmaq_f32(vmulq_f32(vld1q_f32(wA + 8u), x1A), vld1q_f32(wA + 12u), x2A);
                    vst1q_f32(dst + j, vmulq_f32(vaddq_f32(a0, a2), vg_cur));
                    vg_cur = vgB;
                    vgB = vaddq_f32(vgB, vgstep4);
                    j += 4u;
                }
                g += cnt;
                if (g == 40u) g = 0u;
                rem -= cnt;
            }
            return;
        }
        const float32x4_t vfour = vdupq_n_f32(4.0f), vone = vdupq_n_f32(1.0f);
        const float32x4_t vinv256 = vdupq_n_f32(inv256), vfade = vdupq_n_f32(fade);
        const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
        float32x4_t vidx0 = vld1q_f32(idx0_arr);
        unsigned int g = g0, rem = 64u, j = 0u;
        while (rem > 0u) {
            unsigned int cnt = 40u - g;
            if (cnt > rem)
                cnt = rem;
            const uint8_t *meta = &g_resamp_44k_meta[g];
            for (unsigned int k = 0u; k < cnt; k++, j += 4u) {
                if ((j & 12u) == 0u)
                    __builtin_prefetch(p + 48u, 0, 0);
                unsigned int mA = meta[k];
                const float *wA = g_resamp_44k_w[g + k];
                float32x4_t xm1A, x0A, x1A, x2A;
                load_4_lt1_ptr(p, vld1q_u32(k_resamp_lt1_masks[mA & 3u]), &xm1A, &x0A, &x1A, &x2A);
                p += (mA >> 2);
                float32x4_t a0 = vmulq_f32(vld1q_f32(wA + 0u), xm1A);
                float32x4_t a2 = vmulq_f32(vld1q_f32(wA + 8u), x1A);
                float32x4_t vg = vmulq_f32(vg_cur, vmulq_f32(vfade, vfmsq_f32(vone, vinv256, vidx0)));
                vg_cur = vaddq_f32(vg_cur, vgstep4);
                vidx0 = vaddq_f32(vidx0, vfour);
                a0 = vfmaq_f32(a0, vld1q_f32(wA + 4u), x0A);
                a2 = vfmaq_f32(a2, vld1q_f32(wA + 12u), x2A);
                vst1q_f32(dst + j, vmulq_f32(vaddq_f32(a0, a2), vg));
            }
            g += cnt;
            if (g == 40u) g = 0u;
            rem -= cnt;
        }
        return;
    }

    if (channels == 2u) {
        const float *p0 = fifo + (i0 - 1u);
        const float *p1 = fifo + fifo_stride + (i0 - 1u);
        float *dst0 = mix, *dst1 = mix + XAUDIO_DSP_FRAME_SAMPLES;
        __builtin_prefetch(p0, 0, 0);
        __builtin_prefetch(p0 + 16u, 0, 0);
        __builtin_prefetch(p1, 0, 0);
        __builtin_prefetch(p1 + 16u, 0, 0);
        unsigned int g = g0, rem = 64u, j = 0u;
        if (unit_gain) {
            while (rem > 0u) {
                unsigned int cnt = 40u - g;
                if (cnt > rem)
                    cnt = rem;
                const uint8_t *meta = &g_resamp_44k_meta[g];
                for (unsigned int k = 0u; k < cnt; k++, j += 4u) {
                    if ((j & 12u) == 0u) {
                        __builtin_prefetch(p0 + 32u, 0, 0);
                        __builtin_prefetch(p1 + 32u, 0, 0);
                    }
                    unsigned int m = meta[k];
                    const float *w = g_resamp_44k_w[g + k];
                    uint32x4_t vm = vld1q_u32(k_resamp_lt1_masks[m & 3u]);
                    float32x4_t w0 = vld1q_f32(w + 0u), w1 = vld1q_f32(w + 4u);
                    float32x4_t w2 = vld1q_f32(w + 8u), w3 = vld1q_f32(w + 12u);
                    float32x4_t xm1a, x0a, x1a, x2a, xm1b, x0b, x1b, x2b;
                    load_4_lt1_ptr(p0, vm, &xm1a, &x0a, &x1a, &x2a);
                    load_4_lt1_ptr(p1, vm, &xm1b, &x0b, &x1b, &x2b);
                    unsigned int a = m >> 2;
                    p0 += a;
                    p1 += a;
                    float32x4_t a0 = vmulq_f32(w0, xm1a), b0 = vmulq_f32(w0, xm1b);
                    float32x4_t a2 = vmulq_f32(w2, x1a), b2 = vmulq_f32(w2, x1b);
                    a0 = vfmaq_f32(a0, w1, x0a);
                    b0 = vfmaq_f32(b0, w1, x0b);
                    a2 = vfmaq_f32(a2, w3, x2a);
                    b2 = vfmaq_f32(b2, w3, x2b);
                    vst1q_f32(dst0 + j, vaddq_f32(a0, a2));
                    vst1q_f32(dst1 + j, vaddq_f32(b0, b2));
                }
                g += cnt;
                if (g == 40u) g = 0u;
                rem -= cnt;
            }
            return;
        }
        const float inv256 = 1.0f / 256.0f;
        const float vstep = (volume_to - volume_from) * inv256;
        const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
        float32x4_t vg_cur = const_gain ? vdupq_n_f32(volume_to)
                                        : vfmaq_f32(vdupq_n_f32(volume_from), vdupq_n_f32(vstep), vld1q_f32(idx1_arr));
        const float32x4_t vgstep4 = const_gain ? vdupq_n_f32(0.0f) : vdupq_n_f32(4.0f * vstep);
        if (__builtin_expect(fade < 0.0f, 1)) {
            while (rem > 0u) {
                unsigned int cnt = 40u - g;
                if (cnt > rem)
                    cnt = rem;
                const uint8_t *meta = &g_resamp_44k_meta[g];
                for (unsigned int k = 0u; k < cnt; k++, j += 4u) {
                    if ((j & 12u) == 0u) {
                        __builtin_prefetch(p0 + 32u, 0, 0);
                        __builtin_prefetch(p1 + 32u, 0, 0);
                    }
                    unsigned int m = meta[k];
                    const float *w = g_resamp_44k_w[g + k];
                    uint32x4_t vm = vld1q_u32(k_resamp_lt1_masks[m & 3u]);
                    float32x4_t w0 = vld1q_f32(w + 0u), w1 = vld1q_f32(w + 4u);
                    float32x4_t w2 = vld1q_f32(w + 8u), w3 = vld1q_f32(w + 12u);
                    float32x4_t xm1a, x0a, x1a, x2a, xm1b, x0b, x1b, x2b;
                    load_4_lt1_ptr(p0, vm, &xm1a, &x0a, &x1a, &x2a);
                    load_4_lt1_ptr(p1, vm, &xm1b, &x0b, &x1b, &x2b);
                    unsigned int a = m >> 2;
                    p0 += a;
                    p1 += a;
                    float32x4_t vg = vg_cur;
                    vg_cur = vaddq_f32(vg_cur, vgstep4);
                    float32x4_t a0 = vmulq_f32(w0, xm1a), b0 = vmulq_f32(w0, xm1b);
                    float32x4_t a2 = vmulq_f32(w2, x1a), b2 = vmulq_f32(w2, x1b);
                    a0 = vfmaq_f32(a0, w1, x0a);
                    b0 = vfmaq_f32(b0, w1, x0b);
                    a2 = vfmaq_f32(a2, w3, x2a);
                    b2 = vfmaq_f32(b2, w3, x2b);
                    vst1q_f32(dst0 + j, vmulq_f32(vaddq_f32(a0, a2), vg));
                    vst1q_f32(dst1 + j, vmulq_f32(vaddq_f32(b0, b2), vg));
                }
                g += cnt;
                if (g == 40u) g = 0u;
                rem -= cnt;
            }
            return;
        }
        const float32x4_t vfour = vdupq_n_f32(4.0f), vone = vdupq_n_f32(1.0f);
        const float32x4_t vinv256 = vdupq_n_f32(inv256), vfade = vdupq_n_f32(fade);
        const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
        float32x4_t vidx0 = vld1q_f32(idx0_arr);
        while (rem > 0u) {
            unsigned int cnt = 40u - g;
            if (cnt > rem)
                cnt = rem;
            const uint8_t *meta = &g_resamp_44k_meta[g];
            for (unsigned int k = 0u; k < cnt; k++, j += 4u) {
                unsigned int m = meta[k];
                const float *w = g_resamp_44k_w[g + k];
                uint32x4_t vm = vld1q_u32(k_resamp_lt1_masks[m & 3u]);
                float32x4_t w0 = vld1q_f32(w + 0u), w1 = vld1q_f32(w + 4u);
                float32x4_t w2 = vld1q_f32(w + 8u), w3 = vld1q_f32(w + 12u);
                float32x4_t xm1a, x0a, x1a, x2a, xm1b, x0b, x1b, x2b;
                load_4_lt1_ptr(p0, vm, &xm1a, &x0a, &x1a, &x2a);
                load_4_lt1_ptr(p1, vm, &xm1b, &x0b, &x1b, &x2b);
                unsigned int a = m >> 2;
                p0 += a;
                p1 += a;
                float32x4_t vg = vmulq_f32(vg_cur, vmulq_f32(vfade, vfmsq_f32(vone, vinv256, vidx0)));
                vg_cur = vaddq_f32(vg_cur, vgstep4);
                vidx0 = vaddq_f32(vidx0, vfour);
                float32x4_t a0 = vmulq_f32(w0, xm1a), b0 = vmulq_f32(w0, xm1b);
                float32x4_t a2 = vmulq_f32(w2, x1a), b2 = vmulq_f32(w2, x1b);
                a0 = vfmaq_f32(a0, w1, x0a);
                b0 = vfmaq_f32(b0, w1, x0b);
                a2 = vfmaq_f32(a2, w3, x2a);
                b2 = vfmaq_f32(b2, w3, x2b);
                vst1q_f32(dst0 + j, vmulq_f32(vaddq_f32(a0, a2), vg));
                vst1q_f32(dst1 + j, vmulq_f32(vaddq_f32(b0, b2), vg));
            }
            g += cnt;
            if (g == 40u) g = 0u;
            rem -= cnt;
        }
        return;
    }

    // Multi-channel (4-ch, 6-ch): paired channels interleave FMAs to hide 4-cycle A53 latency.
    if (unit_gain && (channels & 1u) == 0u && channels <= 8u) {
        const float *ch_p[8];
        float *ch_dst[8];
        for (unsigned int c = 0u; c < channels; c++) {
            ch_p[c] = fifo + c * fifo_stride + (i0 - 1u);
            ch_dst[c] = mix + c * XAUDIO_DSP_FRAME_SAMPLES;
            __builtin_prefetch(ch_p[c], 0, 0);
        }
        unsigned int g = g0, rem = 64u, j = 0u;
        while (rem > 0u) {
            unsigned int cnt = 40u - g;
            if (cnt > rem)
                cnt = rem;
            const uint8_t *meta = &g_resamp_44k_meta[g];
            for (unsigned int k = 0u; k < cnt; k++, j += 4u) {
                unsigned int m = meta[k];
                const float *w = g_resamp_44k_w[g + k];
                uint32x4_t vm = vld1q_u32(k_resamp_lt1_masks[m & 3u]);
                float32x4_t w0 = vld1q_f32(w + 0u), w1 = vld1q_f32(w + 4u);
                float32x4_t w2 = vld1q_f32(w + 8u), w3 = vld1q_f32(w + 12u);
                unsigned int a = m >> 2;
                for (unsigned int c = 0u; c < channels; c += 2u) {
                    const float *p0 = ch_p[c], *p1 = ch_p[c + 1u];
                    if ((j & 12u) == 0u) {
                        __builtin_prefetch(p0 + 32u, 0, 0);
                        __builtin_prefetch(p1 + 32u, 0, 0);
                    }
                    float32x4_t xm1a, x0a, x1a, x2a, xm1b, x0b, x1b, x2b;
                    load_4_lt1_ptr(p0, vm, &xm1a, &x0a, &x1a, &x2a);
                    load_4_lt1_ptr(p1, vm, &xm1b, &x0b, &x1b, &x2b);
                    ch_p[c] = p0 + a;
                    ch_p[c + 1u] = p1 + a;
                    float32x4_t a0 = vmulq_f32(w0, xm1a), b0 = vmulq_f32(w0, xm1b);
                    float32x4_t a2 = vmulq_f32(w2, x1a), b2 = vmulq_f32(w2, x1b);
                    a0 = vfmaq_f32(a0, w1, x0a);
                    b0 = vfmaq_f32(b0, w1, x0b);
                    a2 = vfmaq_f32(a2, w3, x2a);
                    b2 = vfmaq_f32(b2, w3, x2b);
                    vst1q_f32(ch_dst[c] + j, vaddq_f32(a0, a2));
                    vst1q_f32(ch_dst[c + 1u] + j, vaddq_f32(b0, b2));
                }
            }
            g += cnt;
            if (g == 40u) g = 0u;
            rem -= cnt;
        }
        return;
    }

    const float inv256 = 1.0f / 256.0f;
    const float32x4_t vvfrom = vdupq_n_f32(volume_from);
    const float32x4_t vvstep = vdupq_n_f32((volume_to - volume_from) * inv256);
    const float32x4_t vfour = vdupq_n_f32(4.0f), vone = vdupq_n_f32(1.0f);
    const float32x4_t vinv256 = vdupq_n_f32(inv256), vfade = vdupq_n_f32(fade);
    const float32x4_t vconst_g = vdupq_n_f32(volume_to);
    const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f}, idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float32x4_t vidx0 = vld1q_f32(idx0_arr), vidx1 = vld1q_f32(idx1_arr);
    unsigned int cur_off = i0 - 1u;
    unsigned int g = g0, rem = 64u, j = 0u;
    while (rem > 0u) {
        unsigned int cnt = 40u - g;
        if (cnt > rem)
            cnt = rem;
        const uint8_t *meta = &g_resamp_44k_meta[g];
        for (unsigned int k = 0u; k < cnt; k++, j += 4u) {
            unsigned int m = meta[k];
            const float *w = g_resamp_44k_w[g + k];
            uint32x4_t vm = vld1q_u32(k_resamp_lt1_masks[m & 3u]);
            float32x4_t w0 = vld1q_f32(w + 0u), w1 = vld1q_f32(w + 4u);
            float32x4_t w2 = vld1q_f32(w + 8u), w3 = vld1q_f32(w + 12u);
            if (!unit_gain) {
                float32x4_t vg;
                if (const_gain) {
                    vg = vconst_g;
                } else {
                    vg = vfmaq_f32(vvfrom, vvstep, vidx1);
                    if (__builtin_expect(fade >= 0.0f, 0))
                        vg = vmulq_f32(vg, vmulq_f32(vfade, vfmsq_f32(vone, vinv256, vidx0)));
                    vidx0 = vaddq_f32(vidx0, vfour);
                    vidx1 = vaddq_f32(vidx1, vfour);
                }
                w0 = vmulq_f32(w0, vg);
                w1 = vmulq_f32(w1, vg);
                w2 = vmulq_f32(w2, vg);
                w3 = vmulq_f32(w3, vg);
            }
            for (unsigned int c = 0u; c < channels; c++) {
                float32x4_t xm1, x0, x1, x2;
                load_4_lt1_ptr(fifo + c * fifo_stride + cur_off, vm, &xm1, &x0, &x1, &x2);
                float32x4_t s0 = vmulq_f32(w0, xm1), s2 = vmulq_f32(w2, x1);
                s0 = vfmaq_f32(s0, w1, x0);
                s2 = vfmaq_f32(s2, w3, x2);
                vst1q_f32(mix + c * XAUDIO_DSP_FRAME_SAMPLES + j, vaddq_f32(s0, s2));
            }
            cur_off += (m >> 2);
        }
        g += cnt;
        if (g == 40u) g = 0u;
        rem -= cnt;
    }
}

static inline int gain_needs_ref_scalar(float v_from, float v_to)
{
    uint32_t bf, bt;
    memcpy(&bf, &v_from, sizeof(bf));
    memcpy(&bt, &v_to, sizeof(bt));
    // Nonfinite endpoints (Inf/NaN) or magnitudes where |v_to - v_from| * 256 can overflow FLT_MAX.
    return (bf & 0x7fffffffu) >= 0x7a800000u || (bt & 0x7fffffffu) >= 0x7a800000u;
}

#endif

void PORT_MS_ABI xaudio_resample_planar(const float *fifo, unsigned int fifo_stride, unsigned int channels,
                                        unsigned int need, double position, double step,
                                        float volume_from, float volume_to, float fade, float *mix)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    if (__builtin_expect(gain_needs_ref_scalar(volume_from, volume_to), 0))
        goto scalar_fallback;

    // Special case 1: 44.1 kHz pitch-0 voices (step == 147/160).
    if (step == (44100.0 / 48000.0) && position >= 1.0) {
        unsigned int i0 = (unsigned int)position;
        double p160_d = (position - (double)i0) * 160.0;
        unsigned int p160 = (unsigned int)(p160_d + 0.5);
        double err = p160_d - (double)p160;
        if (err < 0.0)
            err = -err;
        if (__builtin_expect(err < 1.0e-5, 1)) {
            if (p160 == 160u) {
                p160 = 0u;
                i0++;
            }
            if ((p160 & 3u) == 0u) {
                unsigned int last_i = i0 + ((p160 + 255u * 147u) / 160u);
                if (__builtin_expect(i0 >= 1u && last_i + 2u < need && last_i + 4u < fifo_stride, 1)) {
                    unsigned int g0 = ((p160 * 123u) % 160u) >> 2;
                    resample_44k_pitch0(fifo, fifo_stride, channels, i0, g0, volume_from, volume_to, fade, mix);
                    return;
                }
            }
        }
    }

    // Special case 2: exact step == 1.0 (e.g. 48 kHz voices with pitch 0 and frequency scale 1).
    if (step == 1.0) {
        unsigned int i0 = (unsigned int)position;
        if (__builtin_expect(i0 >= 1u && i0 + 257u < need, 1)) {
            double frac = position - (double)i0;
            if (frac == 0.0) {
                resample_step1_exact(fifo, fifo_stride, channels, i0, volume_from, volume_to, fade, mix);
                return;
            }
            if (i0 + 258u < fifo_stride) {
                resample_step1_frac(fifo, fifo_stride, channels, i0, (float)frac, volume_from, volume_to, fade, mix);
                return;
            }
        }
    }

    // 32.32 fixed-point position and step: exact to < 3e-8 samples over 256 samples.
    uint64_t pos_fp = (uint64_t)(position * 4294967296.0 + 0.5);
    const uint64_t step_fp = (uint64_t)(step * 4294967296.0 + 0.5);
    const unsigned int first_i = (unsigned int)(pos_fp >> 32);
    const unsigned int last_i = (unsigned int)((pos_fp + 255ull * step_fp) >> 32);

    if (__builtin_expect(first_i >= 1u && last_i + 2u < need, 1)) {
        const float32x4_t v_half = vdupq_n_f32(0.5f);
        const float32x4_t v_one = vdupq_n_f32(1.0f);
        const float32x4_t v_1p5 = vdupq_n_f32(1.5f);
        const float32x4_t v_two = vdupq_n_f32(2.0f);
        const float32x4_t v_2p5 = vdupq_n_f32(2.5f);
        const float32x4_t v_three = vdupq_n_f32(3.0f);
        const int const_gain = (volume_from == volume_to) && (fade < 0.0f);
        const int unit_gain = const_gain && (volume_to == 1.0f);
        // Pure-NEON 32-bit fractional phase accumulator avoids GP->NEON transfer stalls on Cortex-A53.
        const uint32_t f0_arr[4] = {
            (uint32_t)pos_fp,
            (uint32_t)(pos_fp + step_fp),
            (uint32_t)(pos_fp + 2ull * step_fp),
            (uint32_t)(pos_fp + 3ull * step_fp),
        };
        const uint32x4_t vstep4 = vdupq_n_u32((uint32_t)(4ull * step_fp));
        const uint32x4_t vstep8 = vdupq_n_u32((uint32_t)(8ull * step_fp));
        uint32x4_t vfrac = vld1q_u32(f0_arr);

        // Zero-transpose NEON fast path for 2/3 <= step <= 4/3 (most active voices); the sample selection has no branches.
        // Uses 2 loads + vextq + vbslq driven directly by vfrac comparison (zero branch mispredicts, zero transposes).
        if (__builtin_expect(step_fp >= 0xAAAAAAABull && step_fp <= 0x155555555ull && last_i + 4u < fifo_stride, 1)) {
            const int is_lt1 = (step_fp < 0x100000000ull);
            const uint64_t step4_fp = 4ull * step_fp;

            if (channels == 1u) {
                const float *const src = fifo;
                float *const dst = mix;
                if (const_gain) {
                    const float32x4_t vconst_g = vdupq_n_f32(volume_to);
#define MONO_CONST_LOOP(LOAD_FN, MASK_EXPR, APPLY_GAIN) \
                    do { \
                        __builtin_prefetch(src + first_i, 0, 0); \
                        __builtin_prefetch(src + first_i + 16u, 0, 0); \
                        __builtin_prefetch(src + first_i + 32u, 0, 0); \
                        for (unsigned int j = 0u; j < XAUDIO_DSP_FRAME_SAMPLES; j += 8u) { \
                            uint32_t i0A = (uint32_t)(pos_fp >> 32); \
                            pos_fp += step4_fp; \
                            uint32_t i0B = (uint32_t)(pos_fp >> 32); \
                            pos_fp += step4_fp; \
                            if ((j & 8u) == 0u) \
                                __builtin_prefetch(src + i0A + 48u, 0, 0); \
                            uint32x4_t vfA = vfrac; \
                            uint32x4_t vfB = vaddq_u32(vfA, vstep4); \
                            vfrac = vaddq_u32(vfB, vstep4); \
                            float32x4_t tA = vcvtq_n_f32_u32(vfA, 32); \
                            float32x4_t xm1A, x0A, x1A, x2A, xm1B, x0B, x1B, x2B; \
                            LOAD_FN(src, i0A, MASK_EXPR(vfA), &xm1A, &x0A, &x1A, &x2A); \
                            float32x4_t t2A = vmulq_f32(tA, tA); \
                            float32x4_t tB = vcvtq_n_f32_u32(vfB, 32); \
                            LOAD_FN(src, i0B, MASK_EXPR(vfB), &xm1B, &x0B, &x1B, &x2B); \
                            float32x4_t t2B = vmulq_f32(tB, tB); \
                            /* Interleave A and B Estrin chains to hide 4-cycle A53 FP latency (peak <= 22 regs). */ \
                            float32x4_t d0A = vsubq_f32(x1A, x0A), d0B = vsubq_f32(x1B, x0B); \
                            float32x4_t s1A = vsubq_f32(x1A, xm1A), s1B = vsubq_f32(x1B, xm1B); \
                            float32x4_t s2A = vsubq_f32(x2A, xm1A), s2B = vsubq_f32(x2B, xm1B); \
                            float32x4_t c1A = vmulq_f32(v_half, s1A), c1B = vmulq_f32(v_half, s1B); \
                            float32x4_t aA  = vmulq_f32(v_half, s2A), aB  = vmulq_f32(v_half, s2B); \
                            float32x4_t loA = vfmaq_f32(x0A, c1A, tA), loB = vfmaq_f32(x0B, c1B, tB); \
                            float32x4_t c3A = vfmsq_f32(aA, v_1p5, d0A), c3B = vfmsq_f32(aB, v_1p5, d0B); \
                            float32x4_t dcA = vsubq_f32(d0A, c1A), dcB = vsubq_f32(d0B, c1B); \
                            float32x4_t c2A = vsubq_f32(dcA, c3A), c2B = vsubq_f32(dcB, c3B); \
                            float32x4_t hiA = vfmaq_f32(c2A, c3A, tA), hiB = vfmaq_f32(c2B, c3B, tB); \
                            float32x4_t outA = vfmaq_f32(loA, hiA, t2A), outB = vfmaq_f32(loB, hiB, t2B); \
                            if (APPLY_GAIN) { \
                                outA = vmulq_f32(outA, vconst_g); \
                                outB = vmulq_f32(outB, vconst_g); \
                            } \
                            vst1q_f32(dst + j + 0u, outA); \
                            vst1q_f32(dst + j + 4u, outB); \
                        } \
                    } while (0)
#define MASK_LT1(vf) vcleq_u32((vf), vdupq_laneq_u32((vf), 0))
#define MASK_GT1(vf) vcgeq_u32((vf), vdupq_laneq_u32((vf), 0))
                    if (is_lt1) {
                        if (unit_gain)
                            MONO_CONST_LOOP(load_4_lt1_branchless, MASK_LT1, 0);
                        else
                            MONO_CONST_LOOP(load_4_lt1_branchless, MASK_LT1, 1);
                    } else {
                        if (unit_gain)
                            MONO_CONST_LOOP(load_4_gt1_branchless, MASK_GT1, 0);
                        else
                            MONO_CONST_LOOP(load_4_gt1_branchless, MASK_GT1, 1);
                    }
#undef MONO_CONST_LOOP
                    return;
                }

                // Ramping or fading mono voice (is_lt1 and fade < 0 hoisted outside loop; additive ramp keeps <= 25 NEON regs)
                const float inv256 = 1.0f / 256.0f;
                const float vstep = (volume_to - volume_from) * inv256;
                const float32x4_t vvfrom = vdupq_n_f32(volume_from);
                const float32x4_t vvstep = vdupq_n_f32(vstep);
                const float idx1A_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
                const float idx1B_arr[4] = {5.0f, 6.0f, 7.0f, 8.0f};
                if (__builtin_expect(fade < 0.0f, 1)) {
                    const float32x4_t vgstep8 = vdupq_n_f32(8.0f * vstep);
                    float32x4_t vgA = vfmaq_f32(vvfrom, vvstep, vld1q_f32(idx1A_arr));
                    float32x4_t vgB = vfmaq_f32(vvfrom, vvstep, vld1q_f32(idx1B_arr));
#define MONO_RAMP_NOFADE_LOOP(LOAD_FN, MASK_EXPR) \
                    do { \
                        __builtin_prefetch(src + first_i, 0, 0); \
                        __builtin_prefetch(src + first_i + 16u, 0, 0); \
                        __builtin_prefetch(src + first_i + 32u, 0, 0); \
                        for (unsigned int j = 0u; j < XAUDIO_DSP_FRAME_SAMPLES; j += 8u) { \
                            uint32_t i0A = (uint32_t)(pos_fp >> 32); \
                            pos_fp += step4_fp; \
                            uint32_t i0B = (uint32_t)(pos_fp >> 32); \
                            pos_fp += step4_fp; \
                            if ((j & 8u) == 0u) \
                                __builtin_prefetch(src + i0A + 48u, 0, 0); \
                            uint32x4_t vfA = vfrac; \
                            uint32x4_t vfB = vaddq_u32(vfA, vstep4); \
                            vfrac = vaddq_u32(vfB, vstep4); \
                            float32x4_t tA = vcvtq_n_f32_u32(vfA, 32); \
                            float32x4_t xm1A, x0A, x1A, x2A, xm1B, x0B, x1B, x2B; \
                            LOAD_FN(src, i0A, MASK_EXPR(vfA), &xm1A, &x0A, &x1A, &x2A); \
                            float32x4_t t2A = vmulq_f32(tA, tA); \
                            float32x4_t tB = vcvtq_n_f32_u32(vfB, 32); \
                            LOAD_FN(src, i0B, MASK_EXPR(vfB), &xm1B, &x0B, &x1B, &x2B); \
                            float32x4_t t2B = vmulq_f32(tB, tB); \
                            float32x4_t d0A = vsubq_f32(x1A, x0A), d0B = vsubq_f32(x1B, x0B); \
                            float32x4_t s1A = vsubq_f32(x1A, xm1A), s1B = vsubq_f32(x1B, xm1B); \
                            float32x4_t s2A = vsubq_f32(x2A, xm1A), s2B = vsubq_f32(x2B, xm1B); \
                            float32x4_t c1A = vmulq_f32(v_half, s1A), c1B = vmulq_f32(v_half, s1B); \
                            float32x4_t aA  = vmulq_f32(v_half, s2A), aB  = vmulq_f32(v_half, s2B); \
                            float32x4_t loA = vfmaq_f32(x0A, c1A, tA), loB = vfmaq_f32(x0B, c1B, tB); \
                            float32x4_t c3A = vfmsq_f32(aA, v_1p5, d0A), c3B = vfmsq_f32(aB, v_1p5, d0B); \
                            float32x4_t dcA = vsubq_f32(d0A, c1A), dcB = vsubq_f32(d0B, c1B); \
                            float32x4_t c2A = vsubq_f32(dcA, c3A), c2B = vsubq_f32(dcB, c3B); \
                            float32x4_t hiA = vfmaq_f32(c2A, c3A, tA), hiB = vfmaq_f32(c2B, c3B, tB); \
                            float32x4_t outA = vfmaq_f32(loA, hiA, t2A), outB = vfmaq_f32(loB, hiB, t2B); \
                            vst1q_f32(dst + j + 0u, vmulq_f32(outA, vgA)); \
                            vst1q_f32(dst + j + 4u, vmulq_f32(outB, vgB)); \
                            vgA = vaddq_f32(vgA, vgstep8); \
                            vgB = vaddq_f32(vgB, vgstep8); \
                        } \
                    } while (0)
                    if (is_lt1)
                        MONO_RAMP_NOFADE_LOOP(load_4_lt1_branchless, MASK_LT1);
                    else
                        MONO_RAMP_NOFADE_LOOP(load_4_gt1_branchless, MASK_GT1);
#undef MONO_RAMP_NOFADE_LOOP
                    return;
                }
                const float32x4_t veight = vdupq_n_f32(8.0f);
                const float32x4_t vinv256 = vdupq_n_f32(inv256);
                const float32x4_t vfade = vdupq_n_f32(fade);
                const float idx0A_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
                const float idx0B_arr[4] = {4.0f, 5.0f, 6.0f, 7.0f};
                float32x4_t vidx0A = vld1q_f32(idx0A_arr), vidx0B = vld1q_f32(idx0B_arr);
                float32x4_t vidx1A = vld1q_f32(idx1A_arr), vidx1B = vld1q_f32(idx1B_arr);
#define MONO_RAMP_LOOP(LOAD_FN, MASK_EXPR) \
                do { \
                    __builtin_prefetch(src + first_i, 0, 0); \
                    __builtin_prefetch(src + first_i + 16u, 0, 0); \
                    __builtin_prefetch(src + first_i + 32u, 0, 0); \
                    for (unsigned int j = 0u; j < XAUDIO_DSP_FRAME_SAMPLES; j += 8u) { \
                        uint32_t i0A = (uint32_t)(pos_fp >> 32); \
                        pos_fp += step4_fp; \
                        uint32_t i0B = (uint32_t)(pos_fp >> 32); \
                        pos_fp += step4_fp; \
                        if ((j & 8u) == 0u) \
                            __builtin_prefetch(src + i0A + 48u, 0, 0); \
                        uint32x4_t vfA = vfrac; \
                        uint32x4_t vfB = vaddq_u32(vfA, vstep4); \
                        vfrac = vaddq_u32(vfB, vstep4); \
                        float32x4_t tA = vcvtq_n_f32_u32(vfA, 32); \
                        float32x4_t xm1A, x0A, x1A, x2A, xm1B, x0B, x1B, x2B; \
                        LOAD_FN(src, i0A, MASK_EXPR(vfA), &xm1A, &x0A, &x1A, &x2A); \
                        float32x4_t t2A = vmulq_f32(tA, tA); \
                        float32x4_t tB = vcvtq_n_f32_u32(vfB, 32); \
                        LOAD_FN(src, i0B, MASK_EXPR(vfB), &xm1B, &x0B, &x1B, &x2B); \
                        float32x4_t t2B = vmulq_f32(tB, tB); \
                        float32x4_t d0A = vsubq_f32(x1A, x0A), d0B = vsubq_f32(x1B, x0B); \
                        float32x4_t s1A = vsubq_f32(x1A, xm1A), s1B = vsubq_f32(x1B, xm1B); \
                        float32x4_t s2A = vsubq_f32(x2A, xm1A), s2B = vsubq_f32(x2B, xm1B); \
                        float32x4_t c1A = vmulq_f32(v_half, s1A), c1B = vmulq_f32(v_half, s1B); \
                        float32x4_t aA  = vmulq_f32(v_half, s2A), aB  = vmulq_f32(v_half, s2B); \
                        float32x4_t loA = vfmaq_f32(x0A, c1A, tA), loB = vfmaq_f32(x0B, c1B, tB); \
                        float32x4_t c3A = vfmsq_f32(aA, v_1p5, d0A), c3B = vfmsq_f32(aB, v_1p5, d0B); \
                        float32x4_t dcA = vsubq_f32(d0A, c1A), dcB = vsubq_f32(d0B, c1B); \
                        float32x4_t c2A = vsubq_f32(dcA, c3A), c2B = vsubq_f32(dcB, c3B); \
                        float32x4_t hiA = vfmaq_f32(c2A, c3A, tA), hiB = vfmaq_f32(c2B, c3B, tB); \
                        float32x4_t outA = vfmaq_f32(loA, hiA, t2A), outB = vfmaq_f32(loB, hiB, t2B); \
                        float32x4_t vgA = vmulq_f32(vfmaq_f32(vvfrom, vvstep, vidx1A), \
                                                    vmulq_f32(vfade, vfmsq_f32(v_one, vinv256, vidx0A))); \
                        float32x4_t vgB = vmulq_f32(vfmaq_f32(vvfrom, vvstep, vidx1B), \
                                                    vmulq_f32(vfade, vfmsq_f32(v_one, vinv256, vidx0B))); \
                        vidx0A = vaddq_f32(vidx0A, veight); \
                        vidx0B = vaddq_f32(vidx0B, veight); \
                        vidx1A = vaddq_f32(vidx1A, veight); \
                        vidx1B = vaddq_f32(vidx1B, veight); \
                        vst1q_f32(dst + j + 0u, vmulq_f32(outA, vgA)); \
                        vst1q_f32(dst + j + 4u, vmulq_f32(outB, vgB)); \
                    } \
                } while (0)
                if (is_lt1)
                    MONO_RAMP_LOOP(load_4_lt1_branchless, MASK_LT1);
                else
                    MONO_RAMP_LOOP(load_4_gt1_branchless, MASK_GT1);
#undef MONO_RAMP_LOOP
                return;
            }

            // Stereo and multi-channel (2, 4, 6 ch): shared NEON mask & basis weights + branchless zero-transpose gather.
            const float inv256 = 1.0f / 256.0f;
            const float vstep = (volume_to - volume_from) * inv256;
            const float32x4_t vvfrom = vdupq_n_f32(volume_from);
            const float32x4_t vvstep = vdupq_n_f32(vstep);
            const float32x4_t vfour = vdupq_n_f32(4.0f);
            const float32x4_t vinv256 = vdupq_n_f32(inv256);
            const float32x4_t vfade = vdupq_n_f32(fade);
            const float32x4_t vconst_g = vdupq_n_f32(volume_to);
            const float32x4_t vconst_hg = vdupq_n_f32(0.5f * volume_to);
            const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
            const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            float32x4_t vidx0 = vld1q_f32(idx0_arr), vidx1 = vld1q_f32(idx1_arr);

#define COMPUTE_BASIS(t, w0, w1, w2, w3) \
            do { \
                float32x4_t _t2 = vmulq_f32((t), (t)); \
                if (unit_gain) { \
                    float32x4_t _ht = vmulq_f32(v_half, (t)); \
                    float32x4_t _ht3 = vmulq_f32(_ht, _t2); \
                    (w0) = vsubq_f32(vsubq_f32(_t2, _ht), _ht3); \
                    (w1) = vfmaq_f32(vfmsq_f32(v_one, v_2p5, _t2), v_three, _ht3); \
                    (w2) = vfmsq_f32(vfmaq_f32(_ht, v_two, _t2), v_three, _ht3); \
                    (w3) = vfmsq_f32(_ht3, v_half, _t2); \
                } else { \
                    float32x4_t _vg, _vhg; \
                    if (const_gain) { \
                        _vg = vconst_g; \
                        _vhg = vconst_hg; \
                    } else { \
                        _vg = vfmaq_f32(vvfrom, vvstep, vidx1); \
                        if (fade >= 0.0f) \
                            _vg = vmulq_f32(_vg, vmulq_f32(vfade, vfmsq_f32(v_one, vinv256, vidx0))); \
                        vidx0 = vaddq_f32(vidx0, vfour); \
                        vidx1 = vaddq_f32(vidx1, vfour); \
                        _vhg = vmulq_f32(v_half, _vg); \
                    } \
                    float32x4_t _ght = vmulq_f32(_vhg, (t)); \
                    float32x4_t _gt2 = vmulq_f32(_vg, _t2); \
                    float32x4_t _ght3 = vmulq_f32(_ght, _t2); \
                    (w0) = vsubq_f32(vsubq_f32(_gt2, _ght), _ght3); \
                    (w1) = vfmaq_f32(vfmsq_f32(_vg, v_2p5, _gt2), v_three, _ght3); \
                    (w2) = vfmsq_f32(vfmaq_f32(_ght, v_two, _gt2), v_three, _ght3); \
                    (w3) = vfmsq_f32(_ght3, v_half, _gt2); \
                } \
            } while (0)

            if (channels == 2u) {
                const float *const src0 = fifo;
                const float *const src1 = fifo + fifo_stride;
                float *const dst0 = mix;
                float *const dst1 = mix + XAUDIO_DSP_FRAME_SAMPLES;
                // Interleave channel loads between t2/ht and ht3/basis terms to hide A53 FMA latency completely.
#define STEREO_UNIT_LOOP(LOAD_FN, MASK_EXPR) \
                do { \
                    __builtin_prefetch(src0 + first_i, 0, 0); \
                    __builtin_prefetch(src0 + first_i + 16u, 0, 0); \
                    __builtin_prefetch(src1 + first_i, 0, 0); \
                    __builtin_prefetch(src1 + first_i + 16u, 0, 0); \
                    for (unsigned int j = 0u; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) { \
                        uint32_t i0 = (uint32_t)(pos_fp >> 32); \
                        pos_fp += step4_fp; \
                        if ((j & 12u) == 0u) { \
                            __builtin_prefetch(src0 + i0 + 32u, 0, 0); \
                            __builtin_prefetch(src1 + i0 + 32u, 0, 0); \
                        } \
                        uint32x4_t vf = vfrac; \
                        vfrac = vaddq_u32(vfrac, vstep4); \
                        uint32x4_t vm = MASK_EXPR(vf); \
                        float32x4_t t = vcvtq_n_f32_u32(vf, 32); \
                        float32x4_t t2 = vmulq_f32(t, t); \
                        float32x4_t ht = vmulq_f32(v_half, t); \
                        float32x4_t xm1a, x0a, x1a, x2a, xm1b, x0b, x1b, x2b; \
                        LOAD_FN(src0, i0, vm, &xm1a, &x0a, &x1a, &x2a); \
                        float32x4_t ht3 = vmulq_f32(ht, t2); \
                        float32x4_t w0p = vsubq_f32(t2, ht); \
                        float32x4_t w1p = vfmsq_f32(v_one, v_2p5, t2); \
                        float32x4_t w2p = vfmaq_f32(ht, v_two, t2); \
                        LOAD_FN(src1, i0, vm, &xm1b, &x0b, &x1b, &x2b); \
                        float32x4_t w0 = vsubq_f32(w0p, ht3); \
                        float32x4_t w1 = vfmaq_f32(w1p, v_three, ht3); \
                        float32x4_t w2 = vfmsq_f32(w2p, v_three, ht3); \
                        float32x4_t w3 = vfmsq_f32(ht3, v_half, t2); \
                        float32x4_t a01 = vfmaq_f32(vmulq_f32(w0, xm1a), w1, x0a); \
                        float32x4_t b01 = vfmaq_f32(vmulq_f32(w0, xm1b), w1, x0b); \
                        float32x4_t a23 = vfmaq_f32(vmulq_f32(w2, x1a), w3, x2a); \
                        float32x4_t b23 = vfmaq_f32(vmulq_f32(w2, x1b), w3, x2b); \
                        vst1q_f32(dst0 + j, vaddq_f32(a01, a23)); \
                        vst1q_f32(dst1 + j, vaddq_f32(b01, b23)); \
                    } \
                } while (0)
#define STEREO_LOOP(LOAD_FN, MASK_EXPR) \
                do { \
                    __builtin_prefetch(src0 + first_i, 0, 0); \
                    __builtin_prefetch(src0 + first_i + 16u, 0, 0); \
                    __builtin_prefetch(src1 + first_i, 0, 0); \
                    __builtin_prefetch(src1 + first_i + 16u, 0, 0); \
                    for (unsigned int j = 0u; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) { \
                        uint32_t i0 = (uint32_t)(pos_fp >> 32); \
                        pos_fp += step4_fp; \
                        if ((j & 12u) == 0u) { \
                            __builtin_prefetch(src0 + i0 + 32u, 0, 0); \
                            __builtin_prefetch(src1 + i0 + 32u, 0, 0); \
                        } \
                        uint32x4_t vf = vfrac; \
                        vfrac = vaddq_u32(vfrac, vstep4); \
                        uint32x4_t vm = MASK_EXPR(vf); \
                        float32x4_t t = vcvtq_n_f32_u32(vf, 32); \
                        float32x4_t w0, w1, w2, w3; \
                        COMPUTE_BASIS(t, w0, w1, w2, w3); \
                        float32x4_t xm1a, x0a, x1a, x2a, xm1b, x0b, x1b, x2b; \
                        LOAD_FN(src0, i0, vm, &xm1a, &x0a, &x1a, &x2a); \
                        LOAD_FN(src1, i0, vm, &xm1b, &x0b, &x1b, &x2b); \
                        float32x4_t a01 = vfmaq_f32(vmulq_f32(w0, xm1a), w1, x0a); \
                        float32x4_t b01 = vfmaq_f32(vmulq_f32(w0, xm1b), w1, x0b); \
                        float32x4_t a23 = vfmaq_f32(vmulq_f32(w2, x1a), w3, x2a); \
                        float32x4_t b23 = vfmaq_f32(vmulq_f32(w2, x1b), w3, x2b); \
                        vst1q_f32(dst0 + j, vaddq_f32(a01, a23)); \
                        vst1q_f32(dst1 + j, vaddq_f32(b01, b23)); \
                    } \
                } while (0)
                if (unit_gain) {
                    if (is_lt1)
                        STEREO_UNIT_LOOP(load_4_lt1_branchless, MASK_LT1);
                    else
                        STEREO_UNIT_LOOP(load_4_gt1_branchless, MASK_GT1);
                } else {
                    if (is_lt1)
                        STEREO_LOOP(load_4_lt1_branchless, MASK_LT1);
                    else
                        STEREO_LOOP(load_4_gt1_branchless, MASK_GT1);
                }
#undef STEREO_LOOP
#undef STEREO_UNIT_LOOP
                return;
            }

#define MULTI_LOOP(LOAD_FN, MASK_EXPR) \
            do { \
                for (unsigned int j = 0u; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) { \
                    uint32_t i0 = (uint32_t)(pos_fp >> 32); \
                    pos_fp += step4_fp; \
                    uint32x4_t vf = vfrac; \
                    vfrac = vaddq_u32(vfrac, vstep4); \
                    uint32x4_t vm = MASK_EXPR(vf); \
                    float32x4_t t = vcvtq_n_f32_u32(vf, 32); \
                    float32x4_t w0, w1, w2, w3; \
                    COMPUTE_BASIS(t, w0, w1, w2, w3); \
                    for (unsigned int c = 0u; c < channels; c++) { \
                        float32x4_t xm1, x0, x1, x2; \
                        LOAD_FN(fifo + c * fifo_stride, i0, vm, &xm1, &x0, &x1, &x2); \
                        float32x4_t s01 = vfmaq_f32(vmulq_f32(w0, xm1), w1, x0); \
                        float32x4_t s23 = vfmaq_f32(vmulq_f32(w2, x1), w3, x2); \
                        vst1q_f32(mix + c * XAUDIO_DSP_FRAME_SAMPLES + j, vaddq_f32(s01, s23)); \
                    } \
                } \
            } while (0)
            if (is_lt1)
                MULTI_LOOP(load_4_lt1_branchless, MASK_LT1);
            else
                MULTI_LOOP(load_4_gt1_branchless, MASK_GT1);
#undef MULTI_LOOP
#undef COMPUTE_BASIS
#undef MASK_GT1
#undef MASK_LT1
            return;
        }

        if (channels == 1u) {
            const float *const src = fifo;
            float *const dst = mix;
            if (const_gain) {
                const float32x4_t vconst_g = vdupq_n_f32(volume_to);
                uint32x4_t vfrac0 = vfrac;
                uint32x4_t vfrac1 = vaddq_u32(vfrac0, vstep4);
                for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 8u) {
                    uint64_t p0 = pos_fp;
                    uint64_t p1 = p0 + step_fp;
                    uint64_t p2 = p1 + step_fp;
                    uint64_t p3 = p2 + step_fp;
                    uint64_t p4 = p3 + step_fp;
                    uint64_t p5 = p4 + step_fp;
                    uint64_t p6 = p5 + step_fp;
                    uint64_t p7 = p6 + step_fp;
                    pos_fp = p7 + step_fp;

                    float32x4_t tA = vcvtq_n_f32_u32(vfrac0, 32);
                    float32x4_t tB = vcvtq_n_f32_u32(vfrac1, 32);
                    vfrac0 = vaddq_u32(vfrac0, vstep8);
                    vfrac1 = vaddq_u32(vfrac1, vstep8);

                    float32x4_t xm1A, x0A, x1A, x2A;
                    transpose_4x4(vld1q_f32(src + (uint32_t)(p0 >> 32) - 1u),
                                  vld1q_f32(src + (uint32_t)(p1 >> 32) - 1u),
                                  vld1q_f32(src + (uint32_t)(p2 >> 32) - 1u),
                                  vld1q_f32(src + (uint32_t)(p3 >> 32) - 1u), &xm1A, &x0A, &x1A, &x2A);
                    float32x4_t xm1B, x0B, x1B, x2B;
                    transpose_4x4(vld1q_f32(src + (uint32_t)(p4 >> 32) - 1u),
                                  vld1q_f32(src + (uint32_t)(p5 >> 32) - 1u),
                                  vld1q_f32(src + (uint32_t)(p6 >> 32) - 1u),
                                  vld1q_f32(src + (uint32_t)(p7 >> 32) - 1u), &xm1B, &x0B, &x1B, &x2B);

                    // Estrin cubic Hermite interleaved across two 4-sample vectors to hide A53 FMA latency.
                    float32x4_t t2A = vmulq_f32(tA, tA), t2B = vmulq_f32(tB, tB);
                    float32x4_t d0A = vsubq_f32(x1A, x0A), d0B = vsubq_f32(x1B, x0B);
                    float32x4_t c1A = vmulq_f32(v_half, vsubq_f32(x1A, xm1A));
                    float32x4_t c1B = vmulq_f32(v_half, vsubq_f32(x1B, xm1B));
                    float32x4_t aA  = vmulq_f32(v_half, vsubq_f32(x2A, xm1A));
                    float32x4_t aB  = vmulq_f32(v_half, vsubq_f32(x2B, xm1B));
                    float32x4_t loA = vfmaq_f32(x0A, c1A, tA), loB = vfmaq_f32(x0B, c1B, tB);
                    float32x4_t c3A = vfmsq_f32(aA, v_1p5, d0A), c3B = vfmsq_f32(aB, v_1p5, d0B);
                    float32x4_t c2A = vsubq_f32(vsubq_f32(d0A, c1A), c3A);
                    float32x4_t c2B = vsubq_f32(vsubq_f32(d0B, c1B), c3B);
                    float32x4_t hiA = vfmaq_f32(c2A, c3A, tA), hiB = vfmaq_f32(c2B, c3B, tB);
                    float32x4_t outA = vfmaq_f32(loA, hiA, t2A), outB = vfmaq_f32(loB, hiB, t2B);
                    if (!unit_gain) {
                        outA = vmulq_f32(outA, vconst_g);
                        outB = vmulq_f32(outB, vconst_g);
                    }
                    vst1q_f32(dst + j + 0u, outA);
                    vst1q_f32(dst + j + 4u, outB);
                }
                return;
            }
            const float inv256 = 1.0f / 256.0f;
            const float32x4_t vvfrom = vdupq_n_f32(volume_from);
            const float32x4_t vvstep = vdupq_n_f32((volume_to - volume_from) * inv256);
            const float32x4_t vfour = vdupq_n_f32(4.0f);
            const float32x4_t vinv256 = vdupq_n_f32(inv256);
            const float32x4_t vfade = vdupq_n_f32(fade);
            const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
            const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            float32x4_t vidx0 = vld1q_f32(idx0_arr), vidx1 = vld1q_f32(idx1_arr);
            for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
                uint64_t p0 = pos_fp;
                uint64_t p1 = p0 + step_fp;
                uint64_t p2 = p1 + step_fp;
                uint64_t p3 = p2 + step_fp;
                pos_fp = p3 + step_fp;

                float32x4_t t = vcvtq_n_f32_u32(vfrac, 32);
                vfrac = vaddq_u32(vfrac, vstep4);

                float32x4_t xm1, x0, x1, x2;
                transpose_4x4(vld1q_f32(src + (uint32_t)(p0 >> 32) - 1u),
                              vld1q_f32(src + (uint32_t)(p1 >> 32) - 1u),
                              vld1q_f32(src + (uint32_t)(p2 >> 32) - 1u),
                              vld1q_f32(src + (uint32_t)(p3 >> 32) - 1u), &xm1, &x0, &x1, &x2);

                float32x4_t d0 = vsubq_f32(x1, x0);
                float32x4_t c1 = vmulq_f32(v_half, vsubq_f32(x1, xm1));
                float32x4_t c3 = vfmsq_f32(vmulq_f32(v_half, vsubq_f32(x2, xm1)), v_1p5, d0);
                float32x4_t c2 = vsubq_f32(vsubq_f32(d0, c1), c3);
                float32x4_t out = vfmaq_f32(x0, vfmaq_f32(c1, vfmaq_f32(c2, c3, t), t), t);

                float32x4_t vg = vfmaq_f32(vvfrom, vvstep, vidx1);
                if (fade >= 0.0f)
                    vg = vmulq_f32(vg, vmulq_f32(vfade, vfmsq_f32(v_one, vinv256, vidx0)));
                vidx0 = vaddq_f32(vidx0, vfour);
                vidx1 = vaddq_f32(vidx1, vfour);
                vst1q_f32(dst + j, vmulq_f32(out, vg));
            }
            return;
        }

        if (channels == 2u) {
            const float *const src0 = fifo;
            const float *const src1 = fifo + fifo_stride;
            float *const dst0 = mix;
            float *const dst1 = mix + XAUDIO_DSP_FRAME_SAMPLES;
            if (const_gain) {
                const float32x4_t vg = vdupq_n_f32(volume_to);
                const float32x4_t v_half_g = vdupq_n_f32(0.5f * volume_to);
                for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
                    uint64_t p0 = pos_fp;
                    uint64_t p1 = p0 + step_fp;
                    uint64_t p2 = p1 + step_fp;
                    uint64_t p3 = p2 + step_fp;
                    pos_fp = p3 + step_fp;
                    uint32_t i0 = (uint32_t)(p0 >> 32), i1 = (uint32_t)(p1 >> 32);
                    uint32_t i2 = (uint32_t)(p2 >> 32), i3 = (uint32_t)(p3 >> 32);

                    float32x4_t t = vcvtq_n_f32_u32(vfrac, 32);
                    vfrac = vaddq_u32(vfrac, vstep4);

                    float32x4_t t2 = vmulq_f32(t, t), t3 = vmulq_f32(t2, t);
                    float32x4_t g_t2 = vmulq_f32(vg, t2);
                    float32x4_t g_ht = vmulq_f32(v_half_g, t);
                    float32x4_t g_ht3 = vmulq_f32(v_half_g, t3);
                    float32x4_t w0 = vsubq_f32(vsubq_f32(g_t2, g_ht), g_ht3);
                    float32x4_t w1 = vfmaq_f32(vfmsq_f32(vg, v_2p5, g_t2), v_three, g_ht3);
                    float32x4_t w2 = vfmsq_f32(vfmaq_f32(g_ht, v_two, g_t2), v_three, g_ht3);
                    float32x4_t w3 = vfmsq_f32(g_ht3, v_half, g_t2);

                    float32x4_t xm1, x0, x1, x2, out;
                    transpose_4x4(vld1q_f32(src0 + i0 - 1u), vld1q_f32(src0 + i1 - 1u),
                                  vld1q_f32(src0 + i2 - 1u), vld1q_f32(src0 + i3 - 1u), &xm1, &x0, &x1, &x2);
                    out = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(w0, xm1), w1, x0), w2, x1), w3, x2);
                    vst1q_f32(dst0 + j, out);

                    transpose_4x4(vld1q_f32(src1 + i0 - 1u), vld1q_f32(src1 + i1 - 1u),
                                  vld1q_f32(src1 + i2 - 1u), vld1q_f32(src1 + i3 - 1u), &xm1, &x0, &x1, &x2);
                    out = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(w0, xm1), w1, x0), w2, x1), w3, x2);
                    vst1q_f32(dst1 + j, out);
                }
                return;
            }
            const float inv256 = 1.0f / 256.0f;
            const float32x4_t vvfrom = vdupq_n_f32(volume_from);
            const float32x4_t vvstep = vdupq_n_f32((volume_to - volume_from) * inv256);
            const float32x4_t vfour = vdupq_n_f32(4.0f);
            const float32x4_t vinv256 = vdupq_n_f32(inv256);
            const float32x4_t vfade = vdupq_n_f32(fade);
            const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
            const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            float32x4_t vidx0 = vld1q_f32(idx0_arr), vidx1 = vld1q_f32(idx1_arr);
            for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
                uint64_t p0 = pos_fp;
                uint64_t p1 = p0 + step_fp;
                uint64_t p2 = p1 + step_fp;
                uint64_t p3 = p2 + step_fp;
                pos_fp = p3 + step_fp;
                uint32_t i0 = (uint32_t)(p0 >> 32), i1 = (uint32_t)(p1 >> 32);
                uint32_t i2 = (uint32_t)(p2 >> 32), i3 = (uint32_t)(p3 >> 32);

                float32x4_t t = vcvtq_n_f32_u32(vfrac, 32);
                vfrac = vaddq_u32(vfrac, vstep4);

                float32x4_t vg = vfmaq_f32(vvfrom, vvstep, vidx1);
                if (fade >= 0.0f)
                    vg = vmulq_f32(vg, vmulq_f32(vfade, vfmsq_f32(v_one, vinv256, vidx0)));
                vidx0 = vaddq_f32(vidx0, vfour);
                vidx1 = vaddq_f32(vidx1, vfour);

                float32x4_t t2 = vmulq_f32(t, t), t3 = vmulq_f32(t2, t);
                float32x4_t v_half_g = vmulq_f32(v_half, vg);
                float32x4_t g_t2 = vmulq_f32(vg, t2);
                float32x4_t g_ht = vmulq_f32(v_half_g, t);
                float32x4_t g_ht3 = vmulq_f32(v_half_g, t3);
                float32x4_t w0 = vsubq_f32(vsubq_f32(g_t2, g_ht), g_ht3);
                float32x4_t w1 = vfmaq_f32(vfmsq_f32(vg, v_2p5, g_t2), v_three, g_ht3);
                float32x4_t w2 = vfmsq_f32(vfmaq_f32(g_ht, v_two, g_t2), v_three, g_ht3);
                float32x4_t w3 = vfmsq_f32(g_ht3, v_half, g_t2);

                float32x4_t xm1, x0, x1, x2, out;
                transpose_4x4(vld1q_f32(src0 + i0 - 1u), vld1q_f32(src0 + i1 - 1u),
                              vld1q_f32(src0 + i2 - 1u), vld1q_f32(src0 + i3 - 1u), &xm1, &x0, &x1, &x2);
                out = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(w0, xm1), w1, x0), w2, x1), w3, x2);
                vst1q_f32(dst0 + j, out);

                transpose_4x4(vld1q_f32(src1 + i0 - 1u), vld1q_f32(src1 + i1 - 1u),
                              vld1q_f32(src1 + i2 - 1u), vld1q_f32(src1 + i3 - 1u), &xm1, &x0, &x1, &x2);
                out = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(w0, xm1), w1, x0), w2, x1), w3, x2);
                vst1q_f32(dst1 + j, out);
            }
            return;
        }

        // General multi-channel (4-ch, 6-ch, etc.): compute basis weights once and reuse across all channels.
        const float inv256 = 1.0f / 256.0f;
        const float32x4_t vvfrom = vdupq_n_f32(volume_from);
        const float32x4_t vvstep = vdupq_n_f32((volume_to - volume_from) * inv256);
        const float32x4_t vfour = vdupq_n_f32(4.0f);
        const float32x4_t vinv256 = vdupq_n_f32(inv256);
        const float32x4_t vfade = vdupq_n_f32(fade);
        const float idx0_arr[4] = {0.0f, 1.0f, 2.0f, 3.0f};
        const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
        float32x4_t vidx0 = vld1q_f32(idx0_arr), vidx1 = vld1q_f32(idx1_arr);
        const float32x4_t vconst_g = vdupq_n_f32(volume_to);
        for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j += 4u) {
            uint64_t p0 = pos_fp;
            uint64_t p1 = p0 + step_fp;
            uint64_t p2 = p1 + step_fp;
            uint64_t p3 = p2 + step_fp;
            pos_fp = p3 + step_fp;
            uint32_t i0 = (uint32_t)(p0 >> 32), i1 = (uint32_t)(p1 >> 32);
            uint32_t i2 = (uint32_t)(p2 >> 32), i3 = (uint32_t)(p3 >> 32);

            float32x4_t t = vcvtq_n_f32_u32(vfrac, 32);
            vfrac = vaddq_u32(vfrac, vstep4);

            float32x4_t vg;
            if (const_gain) {
                vg = vconst_g;
            } else {
                vg = vfmaq_f32(vvfrom, vvstep, vidx1);
                if (fade >= 0.0f)
                    vg = vmulq_f32(vg, vmulq_f32(vfade, vfmsq_f32(v_one, vinv256, vidx0)));
                vidx0 = vaddq_f32(vidx0, vfour);
                vidx1 = vaddq_f32(vidx1, vfour);
            }

            float32x4_t t2 = vmulq_f32(t, t), t3 = vmulq_f32(t2, t);
            float32x4_t v_half_g = vmulq_f32(v_half, vg);
            float32x4_t g_t2 = vmulq_f32(vg, t2);
            float32x4_t g_ht = vmulq_f32(v_half_g, t);
            float32x4_t g_ht3 = vmulq_f32(v_half_g, t3);
            float32x4_t w0 = vsubq_f32(vsubq_f32(g_t2, g_ht), g_ht3);
            float32x4_t w1 = vfmaq_f32(vfmsq_f32(vg, v_2p5, g_t2), v_three, g_ht3);
            float32x4_t w2 = vfmsq_f32(vfmaq_f32(g_ht, v_two, g_t2), v_three, g_ht3);
            float32x4_t w3 = vfmsq_f32(g_ht3, v_half, g_t2);

            for (unsigned int c = 0; c < channels; c++) {
                const float *src = fifo + c * fifo_stride;
                float32x4_t xm1, x0, x1, x2;
                transpose_4x4(vld1q_f32(src + i0 - 1u), vld1q_f32(src + i1 - 1u),
                              vld1q_f32(src + i2 - 1u), vld1q_f32(src + i3 - 1u), &xm1, &x0, &x1, &x2);
                float32x4_t out = vfmaq_f32(vfmaq_f32(vfmaq_f32(vmulq_f32(w0, xm1), w1, x0), w2, x1), w3, x2);
                vst1q_f32(mix + c * XAUDIO_DSP_FRAME_SAMPLES + j, out);
            }
        }
        return;
    }
scalar_fallback:
#endif

    // Scalar fallback (non-ARM64, clamped rare edge case when need reached fifo_capacity,
    // or nonfinite / overflow-prone voice gains that require the reference ramp order).
    const float change = volume_to - volume_from;
    const float per_frame = 1.0f / 256.0f;
    for (unsigned int j = 0; j < XAUDIO_DSP_FRAME_SAMPLES; j++, position += step) {
        unsigned int i = (unsigned int)position;
        if (i + 2u >= need)
            i = need - 3u;
        float t = (float)(position - (double)i);
        float ramp = change * (float)(j + 1u);
        float gain = volume_from + ramp * per_frame;
        if (!(fade < 0.0f))
            gain = gain * (fade * (1.0f - (float)j * per_frame));
        for (unsigned int c = 0; c < channels; c++) {
            const float *x = fifo + c * fifo_stride + (i - 1u);
            float xm1 = x[0], x0 = x[1], x1 = x[2], x2 = x[3];
            float c1 = 0.5f * (x1 - xm1);
            float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
            float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
            mix[c * XAUDIO_DSP_FRAME_SAMPLES + j] = (((c3 * t + c2) * t + c1) * t + x0) * gain;
        }
    }
}

// ---- batched N-to-1 NEON channel mixer ----------------------------------------------------------------------------

#if defined(__aarch64__) || defined(_M_ARM64)

static void mix_const_group(float *out, int overwrite, const float *const *ins, const float *gains, unsigned int n)
{
    if (n == 1u) {
        const float *in0 = ins[0];
        const float g0 = gains[0];
        if (overwrite && g0 == 1.0f) {
            memcpy(out, in0, XAUDIO_DSP_FRAME_SAMPLES * sizeof(float));
            return;
        }
        if (!overwrite && g0 == 1.0f) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 16u) {
                float32x4_t o0 = vld1q_f32(out + i + 0), x0 = vld1q_f32(in0 + i + 0);
                float32x4_t o1 = vld1q_f32(out + i + 4), x1 = vld1q_f32(in0 + i + 4);
                float32x4_t o2 = vld1q_f32(out + i + 8), x2 = vld1q_f32(in0 + i + 8);
                float32x4_t o3 = vld1q_f32(out + i + 12), x3 = vld1q_f32(in0 + i + 12);
                vst1q_f32(out + i + 0, vaddq_f32(o0, x0));
                vst1q_f32(out + i + 4, vaddq_f32(o1, x1));
                vst1q_f32(out + i + 8, vaddq_f32(o2, x2));
                vst1q_f32(out + i + 12, vaddq_f32(o3, x3));
            }
            return;
        }
        const float32x4_t vg0 = vdupq_n_f32(g0);
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 16u) {
                float32x4_t x0 = vld1q_f32(in0 + i + 0);
                float32x4_t x1 = vld1q_f32(in0 + i + 4);
                float32x4_t x2 = vld1q_f32(in0 + i + 8);
                float32x4_t x3 = vld1q_f32(in0 + i + 12);
                vst1q_f32(out + i + 0, vmulq_f32(x0, vg0));
                vst1q_f32(out + i + 4, vmulq_f32(x1, vg0));
                vst1q_f32(out + i + 8, vmulq_f32(x2, vg0));
                vst1q_f32(out + i + 12, vmulq_f32(x3, vg0));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 16u) {
                float32x4_t o0 = vld1q_f32(out + i + 0), x0 = vld1q_f32(in0 + i + 0);
                float32x4_t o1 = vld1q_f32(out + i + 4), x1 = vld1q_f32(in0 + i + 4);
                float32x4_t o2 = vld1q_f32(out + i + 8), x2 = vld1q_f32(in0 + i + 8);
                float32x4_t o3 = vld1q_f32(out + i + 12), x3 = vld1q_f32(in0 + i + 12);
                vst1q_f32(out + i + 0, vfmaq_f32(o0, x0, vg0));
                vst1q_f32(out + i + 4, vfmaq_f32(o1, x1, vg0));
                vst1q_f32(out + i + 8, vfmaq_f32(o2, x2, vg0));
                vst1q_f32(out + i + 12, vfmaq_f32(o3, x3, vg0));
            }
        }
        return;
    }
    // Packed 4-lane gain vectors (vfmaq_laneq_f32) keep gain registers to 1-4 total (zero spills even for n=16).
    const float32x4_t vg03 = vld1q_f32(gains);
    if (n == 2u) {
        const float *in0 = ins[0], *in1 = ins[1];
        if (overwrite) {
            if (gains[0] == 1.0f && gains[1] == 1.0f) {
                for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 16u) {
                    float32x4_t a0 = vld1q_f32(in0 + i + 0), b0 = vld1q_f32(in1 + i + 0);
                    float32x4_t a1 = vld1q_f32(in0 + i + 4), b1 = vld1q_f32(in1 + i + 4);
                    float32x4_t a2 = vld1q_f32(in0 + i + 8), b2 = vld1q_f32(in1 + i + 8);
                    float32x4_t a3 = vld1q_f32(in0 + i + 12), b3 = vld1q_f32(in1 + i + 12);
                    vst1q_f32(out + i + 0, vaddq_f32(a0, b0));
                    vst1q_f32(out + i + 4, vaddq_f32(a1, b1));
                    vst1q_f32(out + i + 8, vaddq_f32(a2, b2));
                    vst1q_f32(out + i + 12, vaddq_f32(a3, b3));
                }
                return;
            }
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t x0a = vld1q_f32(in0 + i + 0), x0b = vld1q_f32(in0 + i + 4);
                float32x4_t x1a = vld1q_f32(in1 + i + 0), x1b = vld1q_f32(in1 + i + 4);
                float32x4_t a0 = vmulq_laneq_f32(x0a, vg03, 0), b0 = vmulq_laneq_f32(x0b, vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(x1a, vg03, 1), b1 = vmulq_laneq_f32(x1b, vg03, 1);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t x0a = vld1q_f32(in0 + i + 0), x0b = vld1q_f32(in0 + i + 4);
                float32x4_t x1a = vld1q_f32(in1 + i + 0), x1b = vld1q_f32(in1 + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, x0a, vg03, 0), b0 = vfmaq_laneq_f32(ob, x0b, vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(x1a, vg03, 1), b1 = vmulq_laneq_f32(x1b, vg03, 1);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    if (n == 3u) {
        const float *in0 = ins[0], *in1 = ins[1], *in2 = ins[2];
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t x0a = vld1q_f32(in0 + i + 0), x0b = vld1q_f32(in0 + i + 4);
                float32x4_t x1a = vld1q_f32(in1 + i + 0), x1b = vld1q_f32(in1 + i + 4);
                float32x4_t x2a = vld1q_f32(in2 + i + 0), x2b = vld1q_f32(in2 + i + 4);
                float32x4_t a0 = vmulq_laneq_f32(x0a, vg03, 0), b0 = vmulq_laneq_f32(x0b, vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(x1a, vg03, 1), b1 = vmulq_laneq_f32(x1b, vg03, 1);
                a0 = vfmaq_laneq_f32(a0, x2a, vg03, 2);
                b0 = vfmaq_laneq_f32(b0, x2b, vg03, 2);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t x0a = vld1q_f32(in0 + i + 0), x0b = vld1q_f32(in0 + i + 4);
                float32x4_t x1a = vld1q_f32(in1 + i + 0), x1b = vld1q_f32(in1 + i + 4);
                float32x4_t x2a = vld1q_f32(in2 + i + 0), x2b = vld1q_f32(in2 + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, x0a, vg03, 0), b0 = vfmaq_laneq_f32(ob, x0b, vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(x1a, vg03, 1), b1 = vmulq_laneq_f32(x1b, vg03, 1);
                a0 = vfmaq_laneq_f32(a0, x2a, vg03, 2);
                b0 = vfmaq_laneq_f32(b0, x2b, vg03, 2);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    if (n == 4u) {
        const float *in0 = ins[0], *in1 = ins[1], *in2 = ins[2], *in3 = ins[3];
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t x0a = vld1q_f32(in0 + i + 0), x0b = vld1q_f32(in0 + i + 4);
                float32x4_t x1a = vld1q_f32(in1 + i + 0), x1b = vld1q_f32(in1 + i + 4);
                float32x4_t a0 = vmulq_laneq_f32(x0a, vg03, 0), b0 = vmulq_laneq_f32(x0b, vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(x1a, vg03, 1), b1 = vmulq_laneq_f32(x1b, vg03, 1);
                float32x4_t x2a = vld1q_f32(in2 + i + 0), x2b = vld1q_f32(in2 + i + 4);
                float32x4_t x3a = vld1q_f32(in3 + i + 0), x3b = vld1q_f32(in3 + i + 4);
                a0 = vfmaq_laneq_f32(a0, x2a, vg03, 2);
                b0 = vfmaq_laneq_f32(b0, x2b, vg03, 2);
                a1 = vfmaq_laneq_f32(a1, x3a, vg03, 3);
                b1 = vfmaq_laneq_f32(b1, x3b, vg03, 3);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t x0a = vld1q_f32(in0 + i + 0), x0b = vld1q_f32(in0 + i + 4);
                float32x4_t x1a = vld1q_f32(in1 + i + 0), x1b = vld1q_f32(in1 + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, x0a, vg03, 0), b0 = vfmaq_laneq_f32(ob, x0b, vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(x1a, vg03, 1), b1 = vmulq_laneq_f32(x1b, vg03, 1);
                float32x4_t x2a = vld1q_f32(in2 + i + 0), x2b = vld1q_f32(in2 + i + 4);
                float32x4_t x3a = vld1q_f32(in3 + i + 0), x3b = vld1q_f32(in3 + i + 4);
                a0 = vfmaq_laneq_f32(a0, x2a, vg03, 2);
                b0 = vfmaq_laneq_f32(b0, x2b, vg03, 2);
                a1 = vfmaq_laneq_f32(a1, x3a, vg03, 3);
                b1 = vfmaq_laneq_f32(b1, x3b, vg03, 3);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    const float *in0 = ins[0], *in1 = ins[1], *in2 = ins[2], *in3 = ins[3], *in4 = ins[4];
    const float32x4_t vg47 = vld1q_f32(gains + 4);
    if (n == 5u) {
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t a0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vfmaq_laneq_f32(ob, vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    const float *in5 = ins[5];
    if (n == 6u) {
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t a0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vfmaq_laneq_f32(ob, vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    const float *in6 = ins[6];
    if (n == 7u) {
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t a0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in6 + i + 0), vg47, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in6 + i + 4), vg47, 2);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vfmaq_laneq_f32(ob, vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in6 + i + 0), vg47, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in6 + i + 4), vg47, 2);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    const float *in7 = ins[7];
    if (n == 8u) {
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t a0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in6 + i + 0), vg47, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in6 + i + 4), vg47, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in7 + i + 0), vg47, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in7 + i + 4), vg47, 3);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t oa = vld1q_f32(out + i + 0), ob = vld1q_f32(out + i + 4);
                float32x4_t a0 = vfmaq_laneq_f32(oa, vld1q_f32(in0 + i + 0), vg03, 0);
                float32x4_t b0 = vfmaq_laneq_f32(ob, vld1q_f32(in0 + i + 4), vg03, 0);
                float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1);
                float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1);
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in6 + i + 0), vg47, 2);
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in6 + i + 4), vg47, 2);
                a1 = vfmaq_laneq_f32(a1, vld1q_f32(in7 + i + 0), vg47, 3);
                b1 = vfmaq_laneq_f32(b1, vld1q_f32(in7 + i + 4), vg47, 3);
                vst1q_f32(out + i + 0, vaddq_f32(a0, a1));
                vst1q_f32(out + i + 4, vaddq_f32(b0, b1));
            }
        }
        return;
    }
    // Single-pass 9..16-to-1 NEON mix (eliminates second out[] read+write pass for sub_reverb/sub_dry/sub_master).
    const float32x4_t vg8b = vld1q_f32(gains + 8);
    const float32x4_t vgcf = vld1q_f32(gains + 12);
    const float *in8  = ins[8];
    const float *in9  = n > 9u  ? ins[9]  : 0;
    const float *in10 = n > 10u ? ins[10] : 0;
    const float *in11 = n > 11u ? ins[11] : 0;
    const float *in12 = n > 12u ? ins[12] : 0;
    const float *in13 = n > 13u ? ins[13] : 0;
    const float *in14 = n > 14u ? ins[14] : 0;
    const float *in15 = n > 15u ? ins[15] : 0;
#define MIX_HI_LOOP(INIT_A0B0) \
    for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) { \
        float32x4_t a0, b0; \
        INIT_A0B0; \
        float32x4_t a1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 0), vg03, 1); \
        float32x4_t b1 = vmulq_laneq_f32(vld1q_f32(in1 + i + 4), vg03, 1); \
        a0 = vfmaq_laneq_f32(a0, vld1q_f32(in2 + i + 0), vg03, 2); \
        b0 = vfmaq_laneq_f32(b0, vld1q_f32(in2 + i + 4), vg03, 2); \
        a1 = vfmaq_laneq_f32(a1, vld1q_f32(in3 + i + 0), vg03, 3); \
        b1 = vfmaq_laneq_f32(b1, vld1q_f32(in3 + i + 4), vg03, 3); \
        a0 = vfmaq_laneq_f32(a0, vld1q_f32(in4 + i + 0), vg47, 0); \
        b0 = vfmaq_laneq_f32(b0, vld1q_f32(in4 + i + 4), vg47, 0); \
        a1 = vfmaq_laneq_f32(a1, vld1q_f32(in5 + i + 0), vg47, 1); \
        b1 = vfmaq_laneq_f32(b1, vld1q_f32(in5 + i + 4), vg47, 1); \
        a0 = vfmaq_laneq_f32(a0, vld1q_f32(in6 + i + 0), vg47, 2); \
        b0 = vfmaq_laneq_f32(b0, vld1q_f32(in6 + i + 4), vg47, 2); \
        a1 = vfmaq_laneq_f32(a1, vld1q_f32(in7 + i + 0), vg47, 3); \
        b1 = vfmaq_laneq_f32(b1, vld1q_f32(in7 + i + 4), vg47, 3); \
        a0 = vfmaq_laneq_f32(a0, vld1q_f32(in8 + i + 0), vg8b, 0); \
        b0 = vfmaq_laneq_f32(b0, vld1q_f32(in8 + i + 4), vg8b, 0); \
        if (n > 9u) { \
            a1 = vfmaq_laneq_f32(a1, vld1q_f32(in9 + i + 0), vg8b, 1); \
            b1 = vfmaq_laneq_f32(b1, vld1q_f32(in9 + i + 4), vg8b, 1); \
            if (n > 10u) { \
                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in10 + i + 0), vg8b, 2); \
                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in10 + i + 4), vg8b, 2); \
                if (n > 11u) { \
                    a1 = vfmaq_laneq_f32(a1, vld1q_f32(in11 + i + 0), vg8b, 3); \
                    b1 = vfmaq_laneq_f32(b1, vld1q_f32(in11 + i + 4), vg8b, 3); \
                    if (n > 12u) { \
                        a0 = vfmaq_laneq_f32(a0, vld1q_f32(in12 + i + 0), vgcf, 0); \
                        b0 = vfmaq_laneq_f32(b0, vld1q_f32(in12 + i + 4), vgcf, 0); \
                        if (n > 13u) { \
                            a1 = vfmaq_laneq_f32(a1, vld1q_f32(in13 + i + 0), vgcf, 1); \
                            b1 = vfmaq_laneq_f32(b1, vld1q_f32(in13 + i + 4), vgcf, 1); \
                            if (n > 14u) { \
                                a0 = vfmaq_laneq_f32(a0, vld1q_f32(in14 + i + 0), vgcf, 2); \
                                b0 = vfmaq_laneq_f32(b0, vld1q_f32(in14 + i + 4), vgcf, 2); \
                                if (n > 15u) { \
                                    a1 = vfmaq_laneq_f32(a1, vld1q_f32(in15 + i + 0), vgcf, 3); \
                                    b1 = vfmaq_laneq_f32(b1, vld1q_f32(in15 + i + 4), vgcf, 3); \
                                } \
                            } \
                        } \
                    } \
                } \
            } \
        } \
        vst1q_f32(out + i + 0, vaddq_f32(a0, a1)); \
        vst1q_f32(out + i + 4, vaddq_f32(b0, b1)); \
    }
    if (overwrite) {
        MIX_HI_LOOP(
            a0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 0), vg03, 0);
            b0 = vmulq_laneq_f32(vld1q_f32(in0 + i + 4), vg03, 0))
    } else {
        MIX_HI_LOOP(
            a0 = vfmaq_laneq_f32(vld1q_f32(out + i + 0), vld1q_f32(in0 + i + 0), vg03, 0);
            b0 = vfmaq_laneq_f32(vld1q_f32(out + i + 4), vld1q_f32(in0 + i + 4), vg03, 0))
    }
#undef MIX_HI_LOOP
}

static void mix_ramp_group(float *out, int overwrite, const xaudio_mix_src *srcs, unsigned int n)
{
    const float inv256 = 1.0f / 256.0f;
    const float idx1_arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    const float idx5_arr[4] = {5.0f, 6.0f, 7.0f, 8.0f};
    const float32x4_t vidx0 = vld1q_f32(idx1_arr);

    if (n == 1u) {
        const float *in0 = srcs[0].in;
        const float s0 = (srcs[0].to - srcs[0].from) * inv256;
        const float32x4_t vf0 = vdupq_n_f32(srcs[0].from), vs0 = vdupq_n_f32(s0);
        const float32x4_t vstep0 = vdupq_n_f32(8.0f * s0);
        float32x4_t g0 = vfmaq_f32(vf0, vs0, vidx0);
        float32x4_t g1 = vfmaq_f32(vf0, vs0, vld1q_f32(idx5_arr));
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                vst1q_f32(out + i + 0, vmulq_f32(vld1q_f32(in0 + i + 0), g0));
                vst1q_f32(out + i + 4, vmulq_f32(vld1q_f32(in0 + i + 4), g1));
                g0 = vaddq_f32(g0, vstep0);
                g1 = vaddq_f32(g1, vstep0);
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                vst1q_f32(out + i + 0, vfmaq_f32(vld1q_f32(out + i + 0), vld1q_f32(in0 + i + 0), g0));
                vst1q_f32(out + i + 4, vfmaq_f32(vld1q_f32(out + i + 4), vld1q_f32(in0 + i + 4), g1));
                g0 = vaddq_f32(g0, vstep0);
                g1 = vaddq_f32(g1, vstep0);
            }
        }
        return;
    }
    const float *in0 = srcs[0].in, *in1 = srcs[1].in;
    const float s0 = (srcs[0].to - srcs[0].from) * inv256;
    const float s1 = (srcs[1].to - srcs[1].from) * inv256;
    const float32x4_t vf0 = vdupq_n_f32(srcs[0].from), vs0 = vdupq_n_f32(s0);
    const float32x4_t vf1 = vdupq_n_f32(srcs[1].from), vs1 = vdupq_n_f32(s1);
    if (n == 2u) {
        const float32x4_t vidx1 = vld1q_f32(idx5_arr);
        const float32x4_t vstep0 = vdupq_n_f32(8.0f * s0), vstep1 = vdupq_n_f32(8.0f * s1);
        float32x4_t g0a = vfmaq_f32(vf0, vs0, vidx0), g0b = vfmaq_f32(vf0, vs0, vidx1);
        float32x4_t g1a = vfmaq_f32(vf1, vs1, vidx0), g1b = vfmaq_f32(vf1, vs1, vidx1);
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t a0 = vmulq_f32(vld1q_f32(in0 + i + 0), g0a);
                float32x4_t b0 = vmulq_f32(vld1q_f32(in0 + i + 4), g0b);
                a0 = vfmaq_f32(a0, vld1q_f32(in1 + i + 0), g1a);
                b0 = vfmaq_f32(b0, vld1q_f32(in1 + i + 4), g1b);
                g0a = vaddq_f32(g0a, vstep0);
                g0b = vaddq_f32(g0b, vstep0);
                g1a = vaddq_f32(g1a, vstep1);
                g1b = vaddq_f32(g1b, vstep1);
                vst1q_f32(out + i + 0, a0);
                vst1q_f32(out + i + 4, b0);
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 8u) {
                float32x4_t a0 = vfmaq_f32(vld1q_f32(out + i + 0), vld1q_f32(in0 + i + 0), g0a);
                float32x4_t b0 = vfmaq_f32(vld1q_f32(out + i + 4), vld1q_f32(in0 + i + 4), g0b);
                a0 = vfmaq_f32(a0, vld1q_f32(in1 + i + 0), g1a);
                b0 = vfmaq_f32(b0, vld1q_f32(in1 + i + 4), g1b);
                g0a = vaddq_f32(g0a, vstep0);
                g0b = vaddq_f32(g0b, vstep0);
                g1a = vaddq_f32(g1a, vstep1);
                g1b = vaddq_f32(g1b, vstep1);
                vst1q_f32(out + i + 0, a0);
                vst1q_f32(out + i + 4, b0);
            }
        }
        return;
    }
    const float *in2 = srcs[2].in;
    const float s2 = (srcs[2].to - srcs[2].from) * inv256;
    const float32x4_t vstep0 = vdupq_n_f32(4.0f * s0), vstep1 = vdupq_n_f32(4.0f * s1), vstep2 = vdupq_n_f32(4.0f * s2);
    float32x4_t g0 = vfmaq_f32(vf0, vs0, vidx0);
    float32x4_t g1 = vfmaq_f32(vf1, vs1, vidx0);
    float32x4_t g2 = vfmaq_f32(vdupq_n_f32(srcs[2].from), vdupq_n_f32(s2), vidx0);
    if (n == 3u) {
        if (overwrite) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 4u) {
                float32x4_t a0 = vmulq_f32(vld1q_f32(in0 + i), g0);
                float32x4_t a1 = vmulq_f32(vld1q_f32(in1 + i), g1);
                a0 = vfmaq_f32(a0, vld1q_f32(in2 + i), g2);
                g0 = vaddq_f32(g0, vstep0);
                g1 = vaddq_f32(g1, vstep1);
                g2 = vaddq_f32(g2, vstep2);
                vst1q_f32(out + i, vaddq_f32(a0, a1));
            }
        } else {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 4u) {
                float32x4_t a0 = vfmaq_f32(vld1q_f32(out + i), vld1q_f32(in0 + i), g0);
                float32x4_t a1 = vmulq_f32(vld1q_f32(in1 + i), g1);
                a0 = vfmaq_f32(a0, vld1q_f32(in2 + i), g2);
                g0 = vaddq_f32(g0, vstep0);
                g1 = vaddq_f32(g1, vstep1);
                g2 = vaddq_f32(g2, vstep2);
                vst1q_f32(out + i, vaddq_f32(a0, a1));
            }
        }
        return;
    }
    // n == 4
    const float *in3 = srcs[3].in;
    const float s3 = (srcs[3].to - srcs[3].from) * inv256;
    const float32x4_t vstep3 = vdupq_n_f32(4.0f * s3);
    float32x4_t g3 = vfmaq_f32(vdupq_n_f32(srcs[3].from), vdupq_n_f32(s3), vidx0);
    if (overwrite) {
        for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 4u) {
            float32x4_t a0 = vmulq_f32(vld1q_f32(in0 + i), g0);
            float32x4_t a1 = vmulq_f32(vld1q_f32(in1 + i), g1);
            a0 = vfmaq_f32(a0, vld1q_f32(in2 + i), g2);
            a1 = vfmaq_f32(a1, vld1q_f32(in3 + i), g3);
            g0 = vaddq_f32(g0, vstep0);
            g1 = vaddq_f32(g1, vstep1);
            g2 = vaddq_f32(g2, vstep2);
            g3 = vaddq_f32(g3, vstep3);
            vst1q_f32(out + i, vaddq_f32(a0, a1));
        }
    } else {
        for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 4u) {
            float32x4_t a0 = vfmaq_f32(vld1q_f32(out + i), vld1q_f32(in0 + i), g0);
            float32x4_t a1 = vmulq_f32(vld1q_f32(in1 + i), g1);
            a0 = vfmaq_f32(a0, vld1q_f32(in2 + i), g2);
            a1 = vfmaq_f32(a1, vld1q_f32(in3 + i), g3);
            g0 = vaddq_f32(g0, vstep0);
            g1 = vaddq_f32(g1, vstep1);
            g2 = vaddq_f32(g2, vstep2);
            g3 = vaddq_f32(g3, vstep3);
            vst1q_f32(out + i, vaddq_f32(a0, a1));
        }
    }
}

#endif

void PORT_MS_ABI xaudio_mix_to_channel(float *out, int overwrite,
                                       const xaudio_mix_src *srcs, unsigned int count)
{
    if (count == 0u)
        return;

#if defined(__aarch64__) || defined(_M_ARM64)
    const float *c_ins[16];
    float c_gains[16] __attribute__((aligned(16))) = {0.0f};
    unsigned int c_n = 0u;
    xaudio_mix_src r_srcs[4];
    unsigned int r_n = 0u;

    for (unsigned int k = 0; k < count; k++) {
        if (srcs[k].from == srcs[k].to) {
            c_ins[c_n] = srcs[k].in;
            c_gains[c_n] = srcs[k].to;
            c_n++;
            if (c_n == 16u) {
                mix_const_group(out, overwrite, c_ins, c_gains, 16u);
                overwrite = 0;
                c_n = 0u;
            }
        } else {
            r_srcs[r_n++] = srcs[k];
            if (r_n == 4u) {
                mix_ramp_group(out, overwrite, r_srcs, 4u);
                overwrite = 0;
                r_n = 0u;
            }
        }
    }
    if (c_n > 0u) {
        mix_const_group(out, overwrite, c_ins, c_gains, c_n);
        overwrite = 0;
    }
    if (r_n > 0u)
        mix_ramp_group(out, overwrite, r_srcs, r_n);
#else
    if (overwrite)
        memset(out, 0, XAUDIO_DSP_FRAME_SAMPLES * sizeof(float));
    for (unsigned int k = 0; k < count; k++) {
        const float *in = srcs[k].in;
        float from = srcs[k].from, to = srcs[k].to;
        if (from == to) {
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i++)
                out[i] += to * in[i];
        } else {
            float step = (to - from) * (1.0f / 256.0f);
            for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i++)
                out[i] += (from + step * (float)(i + 1u)) * in[i];
        }
    }
#endif
}

void PORT_MS_ABI xaudio_add_channel(float *out, const float *in)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 16u) {
        float32x4_t o0 = vld1q_f32(out + i + 0), x0 = vld1q_f32(in + i + 0);
        float32x4_t o1 = vld1q_f32(out + i + 4), x1 = vld1q_f32(in + i + 4);
        float32x4_t o2 = vld1q_f32(out + i + 8), x2 = vld1q_f32(in + i + 8);
        float32x4_t o3 = vld1q_f32(out + i + 12), x3 = vld1q_f32(in + i + 12);
        vst1q_f32(out + i + 0, vaddq_f32(o0, x0));
        vst1q_f32(out + i + 4, vaddq_f32(o1, x1));
        vst1q_f32(out + i + 8, vaddq_f32(o2, x2));
        vst1q_f32(out + i + 12, vaddq_f32(o3, x3));
    }
#else
    for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i++)
        out[i] += in[i];
#endif
}

// ---- 6-channel master interleave & mono PCM16 conversion ----------------------------------------------------------

void PORT_MS_ABI xaudio_interleave_6ch(float *dst, const float *src_planar)
{
    const float *c0 = src_planar + 0u * XAUDIO_DSP_FRAME_SAMPLES;
    const float *c1 = src_planar + 1u * XAUDIO_DSP_FRAME_SAMPLES;
    const float *c2 = src_planar + 2u * XAUDIO_DSP_FRAME_SAMPLES;
    const float *c3 = src_planar + 3u * XAUDIO_DSP_FRAME_SAMPLES;
    const float *c4 = src_planar + 4u * XAUDIO_DSP_FRAME_SAMPLES;
    const float *c5 = src_planar + 5u * XAUDIO_DSP_FRAME_SAMPLES;
#if defined(__aarch64__) || defined(_M_ARM64)
    for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i += 4u) {
        float32x4_t f0, f1, f2, f3;
        transpose_4x4(vld1q_f32(c0 + i), vld1q_f32(c1 + i), vld1q_f32(c2 + i), vld1q_f32(c3 + i),
                      &f0, &f1, &f2, &f3);
        float32x4_t v4 = vld1q_f32(c4 + i), v5 = vld1q_f32(c5 + i);
        float32x4_t e01 = vzip1q_f32(v4, v5);
        float32x4_t e23 = vzip2q_f32(v4, v5);
        float *p = dst + i * 6u;
        // Pack 4 x 6 = 24 floats into 6 aligned 16-byte stores (zero unaligned store splits).
        vst1q_f32(p + 0, f0);
        vst1q_f32(p + 4, vcombine_f32(vget_low_f32(e01), vget_low_f32(f1)));
        vst1q_f32(p + 8, vcombine_f32(vget_high_f32(f1), vget_high_f32(e01)));
        vst1q_f32(p + 12, f2);
        vst1q_f32(p + 16, vcombine_f32(vget_low_f32(e23), vget_low_f32(f3)));
        vst1q_f32(p + 20, vcombine_f32(vget_high_f32(f3), vget_high_f32(e23)));
    }
#else
    for (unsigned int i = 0; i < XAUDIO_DSP_FRAME_SAMPLES; i++) {
        dst[i * 6u + 0u] = c0[i];
        dst[i * 6u + 1u] = c1[i];
        dst[i * 6u + 2u] = c2[i];
        dst[i * 6u + 3u] = c3[i];
        dst[i * 6u + 4u] = c4[i];
        dst[i * 6u + 5u] = c5[i];
    }
#endif
}

void PORT_MS_ABI xaudio_pcm16_mono_to_float(float *dst, const short *src, unsigned int count)
{
    unsigned int i = 0u;
#if defined(__aarch64__) || defined(_M_ARM64)
    const float32x4_t scale = vdupq_n_f32(1.0f / 32768.0f);
    for (; i + 8u <= count; i += 8u) {
        int16x8_t s = vld1q_s16(src + i);
        int32x4_t lo = vmovl_s16(vget_low_s16(s));
        int32x4_t hi = vmovl_s16(vget_high_s16(s));
        vst1q_f32(dst + i + 0, vmulq_f32(vcvtq_f32_s32(lo), scale));
        vst1q_f32(dst + i + 4, vmulq_f32(vcvtq_f32_s32(hi), scale));
    }
    for (; i + 4u <= count; i += 4u) {
        int32x4_t v = vmovl_s16(vld1_s16(src + i));
        vst1q_f32(dst + i, vmulq_f32(vcvtq_f32_s32(v), scale));
    }
#endif
    for (; i < count; i++)
        dst[i] = (float)src[i] * (1.0f / 32768.0f);
}
