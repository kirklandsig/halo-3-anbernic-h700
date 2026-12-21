// port/sdk/audio (both hosts): stand-ins for the Waves DSP modules (interface: port_audio.h).
//
// sound_xaudio_xenon_initialize_dsp_manager loads four Xbox DLLs from the disc (game:\WavesLibDLL.dll,
// game:\WaveShell-Xbox.dll, game:\waves\l360.dll, game:\waves\q10.dll: PowerPC code), checks each one's version
// (export 1), takes 19 exports of WaveShell by ordinal, and hands WaveShell its allocator (export 14). The DSP
// effects the game builds on them (state_variable_filter_effect.cpp: the master "L360,L3M6" surround limiter and the
// "Q10,EQ1M" / "Q10,EQ4M" equalizers of the obstruction, occlusion and radio voices) then create a filter state
// (export 2), check its version (export 1: voice_filter_validate_version), load its preset from the game's own XEX
// section (export 11 registers it) and run it every frame (export 13), with mode and frequency setters (7, 6).
//
// No PowerPC code runs on a PC, so each module here is a table of host functions with those signatures, and a filter
// state runs a host implementation of its plug-in configured from the same preset the Xbox module reads. The presets
// are Waves "PresetXMLTree" documents (XEX resources; the game passes the text to export 11); their
// <Parameters Type="RealWorld"> list holds the settings in display units:
//   Q10 (EQ1M: band 1 only, EQ4M: bands 1-4; mono): per band [on, type, gain dB, frequency Hz, Q] x 10 bands, a second
//     channel's 10 bands, then the globals, [102] the output gain in dB. Types: 0 bell (peaking), 3 high cut
//     (low-pass), 4 low cut (high-pass); no preset the game ships uses another. The game's presets (obstr_qn, occl_qn,
//     radio_qn) are read from the game at run time.
//     The bell is the RBJ peaking biquad at the preset's Q; the cut filters are 12 dB/octave Butterworth biquads (the
//     presets set their Q control to its maximum, 100, which in Q10 shapes the cut filters' slope; it is not taken
//     as a resonance).
//   L360 (L3M6: the master voice, 6 channels FL FR FC LFE BL BR): [1..4] the thresholds and [5..8] the output
//     ceilings of its four channel groups (front pair, center, LFE, surround pair), in dB (from the game's mix_l360).
//     As in the Waves L-series, a signal under the threshold is raised by (ceiling - threshold) and peaks are
//     held at the ceiling by a linked look-ahead brickwall limiter (1.5 ms look-ahead, 100 ms release),
//     so the master voice is delayed by the look-ahead.
// A state with no preset (or one this file cannot read) passes its audio through. Versions are the retail ones the
// game compares against (k_waves_library_versions at 0x8202b040 and the constants in voice_filter_validate_version).
//
// Export ordinals and the cells they land in (sound_xaudio_xenon_import_waves_procedures: export n goes to the slot
// imports[n - 1] names; slot k is the view's procedures[k], bss 0x828c43dc + 4 k):
//   1 -> 3  get_version (also g_voice_queue_get_effect_version)    2 -> 1  new_filter_state (svf_new_filter_state_procedure)
//   6 -> 6  set_frequency (svf_set_frequency_proc)                  7 -> 7  set_mode (svf_set_mode_proc)
//  11 -> 16 register_filter_state (svf_register_filter_state_proc) 13 -> 18 process (g_state_variable_filter_proc)
//  14 -> 0  set_memory_procedures (g_xaudio_waves_set_memory_procedures)
// The other twelve exports have no caller in the game; they are present (the import loop requires all 19) and do
// nothing.
#include "port_audio.h"
#include "../runtime/port_runtime.h"

#include <stddef.h>
#include <stdint.h>
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#define waves_memcpy __builtin_memcpy
#define waves_memset __builtin_memset

#define WAVES_MODULE_MAGIC 0x57415645u // 'WAVE'
#define WAVES_STATE_MAGIC 0x57535446u  // 'WSTF'
#define WAVES_MAX_STATES 64

typedef struct waves_module {
    unsigned magic;
    unsigned index;
    unsigned int version, platform;
} waves_module;

// WavesLibDLL, WaveShell-Xbox, l360, q10 (k_waves_library_versions)
static waves_module g_modules[4] = {
    {WAVES_MODULE_MAGIC, 0, 0x00000301u, 0x6c770004u},
    {WAVES_MODULE_MAGIC, 1, 0x00000301u, 0x73780004u},
    {WAVES_MODULE_MAGIC, 2, 0x00010301u, 0x534c0005u},
    {WAVES_MODULE_MAGIC, 3, 0x00000301u, 0x6e510004u},
};

#define WAVES_MAX_CHANNELS 6
#define WAVES_MAX_BANDS 4
#define WAVES_LOOKAHEAD 72 // 1.5 ms at 48 kHz

enum { k_waves_kind_pass, k_waves_kind_eq, k_waves_kind_limiter };

// A biquad (direct form I coefficients, normalized by a0) and its history per channel.
// h1..h3 and p1/p2 precompute the 4-sample parallel block-IIR recurrence for NEON.
typedef struct waves_biquad {
    float b0, b1, b2, a1, a2;
    float h1, h2, h3;
    float p1[4] __attribute__((aligned(16)));
    float p2[4] __attribute__((aligned(16)));
    float x1[WAVES_MAX_CHANNELS], x2[WAVES_MAX_CHANNELS], y1[WAVES_MAX_CHANNELS], y2[WAVES_MAX_CHANNELS];
} waves_biquad;

#define WAVES_LIMITER_CHUNK 256
#define WAVES_LIMITER_DELAY_LEN (WAVES_LOOKAHEAD - 1 + WAVES_LIMITER_CHUNK)

typedef struct waves_state {
    unsigned magic;
    unsigned int version, platform;
    unsigned int sample_rate;
    unsigned int mode;
    double frequency;
    const void *preset;
    int kind;      // k_waves_kind_*: what the preset configured
    int max_bands; // Q10: the component's band count (EQ1M 1, EQ4M 4)
    // Q10
    int band_count;
    waves_biquad bands[WAVES_MAX_BANDS];
    float output_gain;
    // L360
    float limiter_gain[WAVES_MAX_CHANNELS];       // ceiling - threshold, as a factor
    float limiter_ceiling[WAVES_MAX_CHANNELS];    // the output ceiling, as a factor
    float limiter_inv_thresh[WAVES_MAX_CHANNELS]; // gain / ceiling = 10^(-threshold / 20)
    float limiter_release;                        // per-sample recovery coefficient of the gain
    float limiter_hold;                           // the gain the look-ahead minimum last settled on
    float limiter_smoothed[WAVES_LOOKAHEAD];      // the held gains averaged over the look-ahead (ring)
    float limiter_smoothed_sum;
    // Linearized lookahead delay line: [0..70] holds the 71 delayed samples, [71..326] holds the current chunk.
    float limiter_delay_lin[WAVES_MAX_CHANNELS][WAVES_LIMITER_DELAY_LEN + 9] __attribute__((aligned(16)));
    int limiter_at;
    int limiter_unity_count; // consecutive samples with limiter_hold == 1.0f (exact unity when >= WAVES_LOOKAHEAD)
    uint32_t limiter_sample_index;
    uint32_t limiter_deque_idx[128];
    float limiter_deque_val[128];
    unsigned int limiter_deque_head;
    unsigned int limiter_deque_tail;
} waves_state;

static waves_state g_states[WAVES_MAX_STATES];
static volatile int g_state_count;
static void *(PORT_MS_ABI *g_allocate)(int size);
static void (PORT_MS_ABI *g_free)(void *pointer);
static void *(PORT_MS_ABI *g_reallocate)(void *pointer, int size);

static int name_is(const char *name, const char *suffix)
{
    // the game's paths are "game:\..." with either case on the file name; compare the file name only
    const char *file = name;
    for (const char *p = name; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            file = p + 1;
    for (; *file && *suffix; file++, suffix++) {
        char a = *file >= 'A' && *file <= 'Z' ? (char)(*file - 'A' + 'a') : *file;
        if (a != *suffix)
            return 0;
    }
    return *file == 0 && *suffix == 0;
}

static int starts_with(const char *text, const char *prefix)
{
    while (*prefix)
        if (*text++ != *prefix++)
            return 0;
    return 1;
}

// export 1 of each module: (0, &version, &platform) for the module, (state, ...) for a filter state
#define DEFINE_GET_VERSION(n) \
    static PORT_MS_ABI int waves_get_version_##n(void *object, unsigned int *version, unsigned int *platform) \
    { \
        const waves_state *state = (const waves_state *)object; \
        if (state != 0 && state->magic == WAVES_STATE_MAGIC) { \
            *version = state->version; \
            *platform = state->platform; \
            return 1; \
        } \
        if (object != 0) \
            return 0; \
        *version = g_modules[n].version; \
        *platform = g_modules[n].platform; \
        return 1; \
    }
DEFINE_GET_VERSION(0)
DEFINE_GET_VERSION(1)
DEFINE_GET_VERSION(2)
DEFINE_GET_VERSION(3)

typedef struct waves_channel {
    float *samples;
    int stride;
    int reserved[3];
} waves_channel;

// ---- the plug-ins ----
// Host code without a C math library on every target: the few transcendental values the filter designs need, computed
// once when a preset is registered.

static double waves_exp(double x)
{
    // x = k ln 2 + r, |r| <= ln 2 / 2: e^x = 2^k e^r
    const double ln2 = 0.69314718055994530942;
    int k = (int)(x / ln2 + (x < 0.0 ? -0.5 : 0.5));
    double r = x - k * ln2, term = 1.0, sum = 1.0;
    for (int n = 1; n < 20; n++) {
        term *= r / n;
        sum += term;
    }
    for (; k > 0; k--)
        sum *= 2.0;
    for (; k < 0; k++)
        sum *= 0.5;
    return sum;
}

static double waves_db_to_gain(double db) { return waves_exp(db * 0.11512925464970228420); } // 10^(db / 20)

// sine and cosine of x in [0, pi] (filter angles 2 pi f / rate)
static void waves_sincos(double x, double *s, double *c)
{
    double x2 = x * x, ts = x, tc = 1.0, sum_s = x, sum_c = 1.0;
    for (int n = 1; n < 14; n++) {
        ts *= -x2 / ((2 * n) * (2 * n + 1));
        tc *= -x2 / ((2 * n - 1) * (2 * n));
        sum_s += ts;
        sum_c += tc;
    }
    *s = sum_s;
    *c = sum_c;
}

// The numbers of a preset's <Parameters Type="RealWorld"> list ('*', a setting with no display value, reads as 0).
// Returns the count read, 0 when the document has no such list.
static int waves_preset_values(const char *text, double *values, int capacity)
{
    static const char k_key[] = "Type=\"RealWorld\">";
    const char *p = 0;
    for (const char *t = text; t != 0 && *t && t < text + 65536; t++) {
        int i = 0;
        while (k_key[i] && t[i] == k_key[i])
            i++;
        if (k_key[i] == 0) {
            p = t + i;
            break;
        }
    }
    if (p == 0)
        return 0;
    int count = 0;
    while (*p && *p != '<' && count < capacity) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        if (*p == '*') {
            values[count++] = 0.0;
            p++;
            continue;
        }
        double sign = 1.0, value = 0.0, scale = 1.0;
        if (*p == '-' || *p == '+')
            sign = *p++ == '-' ? -1.0 : 1.0;
        int digits = 0;
        for (; *p >= '0' && *p <= '9'; p++, digits++)
            value = value * 10.0 + (*p - '0');
        if (*p == '.')
            for (p++; *p >= '0' && *p <= '9'; p++, digits++)
                value += (*p - '0') * (scale *= 0.1);
        if (digits == 0)
            return 0; // not a number list
        values[count++] = sign * value;
    }
    return count;
}

static void waves_biquad_design(waves_biquad *q, int type, double gain_db, double frequency, double bandwidth, double rate)
{
    double s, c;
    waves_sincos(6.28318530717958647692 * frequency / rate, &s, &c);
    double b0, b1, b2, a0, a1, a2;
    if (type == 0) {
        // bell: RBJ peaking EQ
        double a = waves_exp(gain_db * 0.05756462732485114210); // 10^(gain / 40)
        double alpha = s / (2.0 * bandwidth);
        b0 = 1.0 + alpha * a, b1 = -2.0 * c, b2 = 1.0 - alpha * a;
        a0 = 1.0 + alpha / a, a1 = -2.0 * c, a2 = 1.0 - alpha / a;
    } else {
        // high cut (low-pass) / low cut (high-pass): second-order Butterworth
        double alpha = s * 0.70710678118654752440; // s / (2 Q), Q = 1 / sqrt 2
        double k = type == 3 ? (1.0 - c) * 0.5 : (1.0 + c) * 0.5;
        b0 = k, b1 = type == 3 ? 2.0 * k : -2.0 * k, b2 = k;
        a0 = 1.0 + alpha, a1 = -2.0 * c, a2 = 1.0 - alpha;
    }
    q->b0 = (float)(b0 / a0), q->b1 = (float)(b1 / a0), q->b2 = (float)(b2 / a0);
    q->a1 = (float)(a1 / a0), q->a2 = (float)(a2 / a0);
    // Derive block-IIR powers from the quantized float32 poles so the 4-wide NEON loop matches scalar poles exactly.
    double c1 = -(double)q->a1, c2 = -(double)q->a2;
    double h1 = c1;
    double h2 = c1 * h1 + c2;
    double h3 = c1 * h2 + c2 * h1;
    double h4 = c1 * h3 + c2 * h2;
    q->h1 = (float)h1;
    q->h2 = (float)h2;
    q->h3 = (float)h3;
    q->p1[0] = (float)h1;
    q->p1[1] = (float)h2;
    q->p1[2] = (float)h3;
    q->p1[3] = (float)h4;
    q->p2[0] = (float)c2;
    q->p2[1] = (float)(c2 * h1);
    q->p2[2] = (float)(c2 * h2);
    q->p2[3] = (float)(c2 * h3);
    for (int ch = 0; ch < WAVES_MAX_CHANNELS; ch++)
        q->x1[ch] = q->x2[ch] = q->y1[ch] = q->y2[ch] = 0.0f;
}

// Q10: the component's bands that are on, then the output gain.
static int waves_configure_q10(waves_state *state, const double *v, int count)
{
    if (count < 103)
        return 0;
    double rate = state->sample_rate ? (double)state->sample_rate : (double)PORT_AUDIO_RATE;
    state->band_count = 0;
    for (int b = 0; b < state->max_bands && b < 10; b++) {
        const double *band = v + 5 * b;
        int type = (int)band[1];
        if (band[0] == 0.0)
            continue;
        if ((type != 0 && type != 3 && type != 4) || !(band[3] > 10.0 && band[3] < rate * 0.49) || !(band[4] > 0.0))
            return 0; // a setting this stand-in does not implement: pass the audio through rather than guess
        waves_biquad_design(&state->bands[state->band_count++], type, band[2], band[3], band[4], rate);
    }
    state->output_gain = (float)waves_db_to_gain(v[102]);
    if (state->band_count > 0 && state->output_gain != 1.0f) {
        // Fold output gain into the final biquad's numerator (linear filter; poles unchanged) to save 1 mul/sample.
        waves_biquad *last = &state->bands[state->band_count - 1];
        last->b0 *= state->output_gain;
        last->b1 *= state->output_gain;
        last->b2 *= state->output_gain;
        state->output_gain = 1.0f;
    }
    return 1;
}

// L360: per channel group (front pair, center, LFE, surround pair) the make-up gain and the ceiling.
static int waves_configure_l360(waves_state *state, const double *v, int count)
{
    static const int k_group[WAVES_MAX_CHANNELS] = {0, 0, 1, 2, 3, 3};
    if (count < 9)
        return 0;
    double rate = state->sample_rate ? (double)state->sample_rate : (double)PORT_AUDIO_RATE;
    for (int c = 0; c < WAVES_MAX_CHANNELS; c++) {
        double threshold = v[1 + k_group[c]], ceiling = v[5 + k_group[c]];
        if (!(threshold <= 0.0 && threshold >= -30.0 && ceiling <= 0.0 && ceiling >= -30.0))
            return 0;
        double g = waves_db_to_gain(ceiling - threshold);
        double ceil = waves_db_to_gain(ceiling);
        state->limiter_gain[c] = (float)g;
        state->limiter_ceiling[c] = (float)ceil;
        state->limiter_inv_thresh[c] = (float)(g / ceil);
    }
    state->limiter_release = (float)waves_exp(-1.0 / (0.1 * rate)); // 100 ms
    state->limiter_hold = 1.0f;
    for (int i = 0; i < WAVES_LOOKAHEAD; i++)
        state->limiter_smoothed[i] = 1.0f;
    waves_memset(state->limiter_delay_lin, 0, sizeof(state->limiter_delay_lin));
    state->limiter_smoothed_sum = (float)WAVES_LOOKAHEAD;
    state->limiter_at = 0;
    state->limiter_unity_count = WAVES_LOOKAHEAD;
    state->limiter_sample_index = 0;
    state->limiter_deque_head = 0;
    state->limiter_deque_tail = 0;
    return 1;
}

static inline float waves_flush(float x) { return x > -1.0e-20f && x < 1.0e-20f ? 0.0f : x; }

static inline unsigned long long waves_fpcr_enter_ftz(void)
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

static inline void waves_fpcr_leave(unsigned long long saved)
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

static int waves_buf_is_zero(const float *buf, int count)
{
    int i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    uint32x4_t acc = vdupq_n_u32(0u);
    const uint32x4_t mask = vdupq_n_u32(0x7fffffffu);
    for (; i + 16 <= count; i += 16) {
        uint32x4_t a = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 0)), mask);
        uint32x4_t b = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 4)), mask);
        uint32x4_t c = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 8)), mask);
        uint32x4_t d = vandq_u32(vld1q_u32((const uint32_t *)(buf + i + 12)), mask);
        acc = vorrq_u32(acc, vorrq_u32(vorrq_u32(a, b), vorrq_u32(c, d)));
    }
    for (; i + 4 <= count; i += 4)
        acc = vorrq_u32(acc, vandq_u32(vld1q_u32((const uint32_t *)(buf + i)), mask));
    if (vmaxvq_u32(acc) != 0u)
        return 0;
#endif
    for (; i < count; i++) {
        uint32_t bits;
        waves_memcpy(&bits, buf + i, 4);
        if ((bits & 0x7fffffffu) != 0u)
            return 0;
    }
    return 1;
}

static void waves_run_eq(waves_state *state, int channels, int samples, waves_channel *io)
{
    const float out_gain = state->output_gain;
    for (int c = 0; c < channels && c < WAVES_MAX_CHANNELS; c++) {
        float *x = io[c].samples;
        int stride = io[c].stride ? io[c].stride : 1;
        if (x == 0)
            continue;
        if (stride == 1) {
            // Silent bypass: if all band histories are 0 and input is exact 0, output stays exact 0.
            int state_zero = 1;
            for (int b = 0; b < state->band_count; b++) {
                const waves_biquad *q = &state->bands[b];
                if (q->x1[c] != 0.0f || q->x2[c] != 0.0f || q->y1[c] != 0.0f || q->y2[c] != 0.0f) {
                    state_zero = 0;
                    break;
                }
            }
            if (state_zero && waves_buf_is_zero(x, samples))
                continue;

            if (state->band_count == 0) {
                if (out_gain != 1.0f) {
                    int i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
                    float32x4_t vg = vdupq_n_f32(out_gain);
                    for (; i + 4 <= samples; i += 4)
                        vst1q_f32(x + i, vmulq_f32(vld1q_f32(x + i), vg));
#endif
                    for (; i < samples; i++)
                        x[i] *= out_gain;
                }
                continue;
            }

            const unsigned long long saved_fpcr = waves_fpcr_enter_ftz();
            for (int b = 0; b < state->band_count; b++) {
                waves_biquad *q = &state->bands[b];
                float x1 = q->x1[c], x2 = q->x2[c], y1 = q->y1[c], y2 = q->y2[c];
                int i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
                const float32x4_t vzero = vdupq_n_f32(0.0f);
                const float32x4_t vb0 = vdupq_n_f32(q->b0);
                const float32x4_t vb1 = vdupq_n_f32(q->b1);
                const float32x4_t vb2 = vdupq_n_f32(q->b2);
                const float32x4_t vh1 = vdupq_n_f32(q->h1);
                const float32x4_t vh2 = vdupq_n_f32(q->h2);
                const float32x4_t vh3 = vdupq_n_f32(q->h3);
                const float32x4_t vp1 = vld1q_f32(q->p1);
                const float32x4_t vp2 = vld1q_f32(q->p2);
                const float xp_init[4] = {0.0f, 0.0f, x2, x1};
                const float yp_init[4] = {0.0f, 0.0f, y2, y1};
                float32x4_t x_prev = vld1q_f32(xp_init);
                float32x4_t y_prev = vld1q_f32(yp_init);
                // 2x unrolled (8 samples/iter): interleave FIR + intra-block IIR across 2 blocks to hide A53 FMA latency.
                for (; i + 8 <= samples; i += 8) {
                    float32x4_t vx0 = vld1q_f32(x + i + 0);
                    float32x4_t vx1 = vld1q_f32(x + i + 4);
                    float32x4_t x0_m1 = vextq_f32(x_prev, vx0, 3);
                    float32x4_t x0_m2 = vextq_f32(x_prev, vx0, 2);
                    float32x4_t x1_m1 = vextq_f32(vx0, vx1, 3);
                    float32x4_t x1_m2 = vextq_f32(vx0, vx1, 2);
                    x_prev = vx1;
                    float32x4_t u0 = vmulq_f32(vx0, vb0);
                    float32x4_t u1 = vmulq_f32(vx1, vb0);
                    u0 = vfmaq_f32(u0, x0_m1, vb1);
                    u1 = vfmaq_f32(u1, x1_m1, vb1);
                    u0 = vfmaq_f32(u0, x0_m2, vb2);
                    u1 = vfmaq_f32(u1, x1_m2, vb2);
                    float32x4_t z0a = vfmaq_f32(u0, vh1, vextq_f32(vzero, u0, 3));
                    float32x4_t z0b = vmulq_f32(vh2, vextq_f32(vzero, u0, 2));
                    float32x4_t z1a = vfmaq_f32(u1, vh1, vextq_f32(vzero, u1, 3));
                    float32x4_t z1b = vmulq_f32(vh2, vextq_f32(vzero, u1, 2));
                    z0b = vfmaq_f32(z0b, vh3, vextq_f32(vzero, u0, 1));
                    z1b = vfmaq_f32(z1b, vh3, vextq_f32(vzero, u1, 1));
                    float32x4_t zu0 = vaddq_f32(z0a, z0b);
                    float32x4_t zu1 = vaddq_f32(z1a, z1b);
                    float32x4_t y0 = vfmaq_laneq_f32(vfmaq_laneq_f32(zu0, vp2, y_prev, 2), vp1, y_prev, 3);
                    vst1q_f32(x + i + 0, y0);
                    y_prev = vfmaq_laneq_f32(vfmaq_laneq_f32(zu1, vp2, y0, 2), vp1, y0, 3);
                    vst1q_f32(x + i + 4, y_prev);
                }
                for (; i + 4 <= samples; i += 4) {
                    float32x4_t x_cur = vld1q_f32(x + i);
                    float32x4_t x_m1 = vextq_f32(x_prev, x_cur, 3);
                    float32x4_t x_m2 = vextq_f32(x_prev, x_cur, 2);
                    x_prev = x_cur;
                    float32x4_t u = vfmaq_f32(vfmaq_f32(vmulq_f32(x_cur, vb0), x_m1, vb1), x_m2, vb2);
                    float32x4_t z0 = vfmaq_f32(u, vh1, vextq_f32(vzero, u, 3));
                    float32x4_t z1 = vfmaq_f32(vmulq_f32(vh2, vextq_f32(vzero, u, 2)),
                                               vh3, vextq_f32(vzero, u, 1));
                    float32x4_t zu = vaddq_f32(z0, z1);
                    y_prev = vfmaq_laneq_f32(vfmaq_laneq_f32(zu, vp2, y_prev, 2), vp1, y_prev, 3);
                    vst1q_f32(x + i, y_prev);
                }
                if (i > 0) {
                    x2 = vgetq_lane_f32(x_prev, 2);
                    x1 = vgetq_lane_f32(x_prev, 3);
                    y2 = vgetq_lane_f32(y_prev, 2);
                    y1 = vgetq_lane_f32(y_prev, 3);
                }
#endif
                for (; i < samples; i++) {
                    float in = x[i];
                    float y = q->b0 * in + q->b1 * x1 + q->b2 * x2 - q->a1 * y1 - q->a2 * y2;
                    x2 = x1, x1 = in, y2 = y1, y1 = waves_flush(y);
                    x[i] = y1;
                }
                q->x1[c] = x1, q->x2[c] = x2, q->y1[c] = waves_flush(y1), q->y2[c] = waves_flush(y2);
            }
            waves_fpcr_leave(saved_fpcr);
            continue;
        }
        // Strided fallback
        for (int b = 0; b < state->band_count; b++) {
            waves_biquad *q = &state->bands[b];
            float x1 = q->x1[c], x2 = q->x2[c], y1 = q->y1[c], y2 = q->y2[c];
            for (int i = 0; i < samples; i++) {
                float in = x[i * stride];
                float y = q->b0 * in + q->b1 * x1 + q->b2 * x2 - q->a1 * y1 - q->a2 * y2;
                x2 = x1, x1 = in, y2 = y1, y1 = waves_flush(y);
                x[i * stride] = y1;
            }
            q->x1[c] = x1, q->x2[c] = x2, q->y1[c] = y1, q->y2[c] = y2;
        }
        for (int i = 0; i < samples; i++)
            x[i * stride] *= out_gain;
    }
}

// A linked look-ahead brickwall limiter: each sample's required gain (the most any channel can take, after its make-up
// gain, under its ceiling) enters a WAVES_LOOKAHEAD window; the window's minimum, released exponentially, is averaged
// over another WAVES_LOOKAHEAD samples, and the audio, delayed WAVES_LOOKAHEAD - 1 samples, takes that gain.
static void waves_run_limiter(waves_state *state, int channels, int samples, waves_channel *io)
{
    if (channels > WAVES_MAX_CHANNELS)
        channels = WAVES_MAX_CHANNELS;
    const int k_delay = WAVES_LOOKAHEAD - 1;
#if defined(__aarch64__) || defined(_M_ARM64)
    int all_unit_stride = 1;
    for (int c = 0; c < channels; c++) {
        if (io[c].samples != 0 && io[c].stride != 0 && io[c].stride != 1) {
            all_unit_stride = 0;
            break;
        }
    }
#endif
    const unsigned long long saved_fpcr = waves_fpcr_enter_ftz();

    float ratio_buf[WAVES_LIMITER_CHUNK] __attribute__((aligned(16)));
    float gain_buf[WAVES_LIMITER_CHUNK] __attribute__((aligned(16)));

    for (int base = 0; base < samples; base += WAVES_LIMITER_CHUNK) {
        int chunk = samples - base;
        if (chunk > WAVES_LIMITER_CHUNK)
            chunk = WAVES_LIMITER_CHUNK;

        // Pass 1: sanitize NaNs into linearized delay_lin[c][71 .. 71 + chunk - 1] and find peak ratio across channels.
        float frame_max_ratio = 0.0f;
#if defined(__aarch64__) || defined(_M_ARM64)
        if (all_unit_stride && (chunk & 3) == 0 && channels == 6 &&
            io[0].samples != 0 && io[1].samples != 0 && io[2].samples != 0 &&
            io[3].samples != 0 && io[4].samples != 0 && io[5].samples != 0) {
            const float *s0 = io[0].samples + base, *s1 = io[1].samples + base, *s2 = io[2].samples + base;
            const float *s3 = io[3].samples + base, *s4 = io[4].samples + base, *s5 = io[5].samples + base;
            float *d0 = state->limiter_delay_lin[0] + k_delay, *d1 = state->limiter_delay_lin[1] + k_delay;
            float *d2 = state->limiter_delay_lin[2] + k_delay, *d3 = state->limiter_delay_lin[3] + k_delay;
            float *d4 = state->limiter_delay_lin[4] + k_delay, *d5 = state->limiter_delay_lin[5] + k_delay;
            const float it0 = state->limiter_inv_thresh[0];
            const int same_thresh = (it0 == state->limiter_inv_thresh[1] && it0 == state->limiter_inv_thresh[2] &&
                                     it0 == state->limiter_inv_thresh[3] && it0 == state->limiter_inv_thresh[4] &&
                                     it0 == state->limiter_inv_thresh[5]);
            float32x4_t vmax = vdupq_n_f32(0.0f);
            if (same_thresh) {
                const float32x4_t vit = vdupq_n_f32(it0);
                for (int i = 0; i < chunk; i += 4) {
                    float32x4_t x0 = vld1q_f32(s0 + i);
                    float32x4_t x1 = vld1q_f32(s1 + i);
                    float32x4_t x2 = vld1q_f32(s2 + i);
                    float32x4_t x3 = vld1q_f32(s3 + i);
                    float32x4_t x4 = vld1q_f32(s4 + i);
                    float32x4_t x5 = vld1q_f32(s5 + i);
                    x0 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x0), vceqq_f32(x0, x0)));
                    x1 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x1), vceqq_f32(x1, x1)));
                    x2 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x2), vceqq_f32(x2, x2)));
                    x3 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x3), vceqq_f32(x3, x3)));
                    x4 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x4), vceqq_f32(x4, x4)));
                    x5 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x5), vceqq_f32(x5, x5)));
                    vst1q_f32(d0 + i, x0);
                    vst1q_f32(d1 + i, x1);
                    vst1q_f32(d2 + i, x2);
                    vst1q_f32(d3 + i, x3);
                    vst1q_f32(d4 + i, x4);
                    vst1q_f32(d5 + i, x5);
                    float32x4_t m01 = vmaxq_f32(vabsq_f32(x0), vabsq_f32(x1));
                    float32x4_t m23 = vmaxq_f32(vabsq_f32(x2), vabsq_f32(x3));
                    float32x4_t m45 = vmaxq_f32(vabsq_f32(x4), vabsq_f32(x5));
                    float32x4_t r = vmulq_f32(vmaxq_f32(vmaxq_f32(m01, m23), m45), vit);
                    vst1q_f32(ratio_buf + i, r);
                    vmax = vmaxq_f32(vmax, r);
                }
            } else {
                const float32x4_t vit0 = vdupq_n_f32(it0);
                const float32x4_t vit1 = vdupq_n_f32(state->limiter_inv_thresh[1]);
                const float32x4_t vit2 = vdupq_n_f32(state->limiter_inv_thresh[2]);
                const float32x4_t vit3 = vdupq_n_f32(state->limiter_inv_thresh[3]);
                const float32x4_t vit4 = vdupq_n_f32(state->limiter_inv_thresh[4]);
                const float32x4_t vit5 = vdupq_n_f32(state->limiter_inv_thresh[5]);
                for (int i = 0; i < chunk; i += 4) {
                    float32x4_t x0 = vld1q_f32(s0 + i);
                    float32x4_t x1 = vld1q_f32(s1 + i);
                    float32x4_t x2 = vld1q_f32(s2 + i);
                    float32x4_t x3 = vld1q_f32(s3 + i);
                    float32x4_t x4 = vld1q_f32(s4 + i);
                    float32x4_t x5 = vld1q_f32(s5 + i);
                    x0 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x0), vceqq_f32(x0, x0)));
                    x1 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x1), vceqq_f32(x1, x1)));
                    x2 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x2), vceqq_f32(x2, x2)));
                    x3 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x3), vceqq_f32(x3, x3)));
                    x4 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x4), vceqq_f32(x4, x4)));
                    x5 = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x5), vceqq_f32(x5, x5)));
                    vst1q_f32(d0 + i, x0);
                    vst1q_f32(d1 + i, x1);
                    vst1q_f32(d2 + i, x2);
                    vst1q_f32(d3 + i, x3);
                    vst1q_f32(d4 + i, x4);
                    vst1q_f32(d5 + i, x5);
                    float32x4_t r01 = vmaxq_f32(vmulq_f32(vabsq_f32(x0), vit0), vmulq_f32(vabsq_f32(x1), vit1));
                    float32x4_t r23 = vmaxq_f32(vmulq_f32(vabsq_f32(x2), vit2), vmulq_f32(vabsq_f32(x3), vit3));
                    float32x4_t r45 = vmaxq_f32(vmulq_f32(vabsq_f32(x4), vit4), vmulq_f32(vabsq_f32(x5), vit5));
                    float32x4_t r = vmaxq_f32(vmaxq_f32(r01, r23), r45);
                    vst1q_f32(ratio_buf + i, r);
                    vmax = vmaxq_f32(vmax, r);
                }
            }
            frame_max_ratio = vmaxvq_f32(vmax);
        } else if (all_unit_stride && (chunk & 3) == 0) {
            int first_ch = 1;
            for (int c = 0; c < channels; c++) {
                if (io[c].samples == 0)
                    continue;
                const float *src = io[c].samples + base;
                float *dst = state->limiter_delay_lin[c] + k_delay;
                const float32x4_t vit = vdupq_n_f32(state->limiter_inv_thresh[c]);
                if (first_ch) {
                    for (int i = 0; i < chunk; i += 4) {
                        float32x4_t x = vld1q_f32(src + i);
                        x = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x), vceqq_f32(x, x)));
                        vst1q_f32(dst + i, x);
                        vst1q_f32(ratio_buf + i, vmulq_f32(vabsq_f32(x), vit));
                    }
                    first_ch = 0;
                } else {
                    for (int i = 0; i < chunk; i += 4) {
                        float32x4_t x = vld1q_f32(src + i);
                        x = vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(x), vceqq_f32(x, x)));
                        vst1q_f32(dst + i, x);
                        float32x4_t r = vmulq_f32(vabsq_f32(x), vit);
                        vst1q_f32(ratio_buf + i, vmaxq_f32(vld1q_f32(ratio_buf + i), r));
                    }
                }
            }
            if (first_ch) {
                waves_memset(ratio_buf, 0, (size_t)chunk * sizeof(float));
            } else {
                float32x4_t vmax = vdupq_n_f32(0.0f);
                for (int i = 0; i < chunk; i += 4)
                    vmax = vmaxq_f32(vmax, vld1q_f32(ratio_buf + i));
                frame_max_ratio = vmaxvq_f32(vmax);
            }
        } else
#endif
        {
            for (int i = 0; i < chunk; i++) {
                float max_r = 0.0f;
                for (int c = 0; c < channels; c++) {
                    if (io[c].samples == 0)
                        continue;
                    int stride = io[c].stride ? io[c].stride : 1;
                    float x = io[c].samples[(base + i) * stride];
                    x = x == x ? x : 0.0f;
                    state->limiter_delay_lin[c][k_delay + i] = x;
                    float r = (x < 0.0f ? -x : x) * state->limiter_inv_thresh[c];
                    if (r > max_r)
                        max_r = r;
                }
                ratio_buf[i] = max_r;
                if (max_r > frame_max_ratio)
                    frame_max_ratio = max_r;
            }
        }

        // Pass 2: envelope / lookahead minimum & smoothing (skip when unity gain throughout the chunk).
        unsigned int head = state->limiter_deque_head;
        unsigned int tail = state->limiter_deque_tail;
        const int unity = (frame_max_ratio <= 1.0f) && (state->limiter_unity_count >= WAVES_LOOKAHEAD) &&
                          (head == tail || state->limiter_deque_val[head] == 1.0f);
        int same_mg = (channels > 0);
        const float mg0 = channels > 0 ? state->limiter_gain[0] : 1.0f;
        for (int c = 1; c < channels; c++) {
            if (state->limiter_gain[c] != mg0) {
                same_mg = 0;
                break;
            }
        }

        if (unity) {
            state->limiter_sample_index += (uint32_t)chunk;
            state->limiter_at = (state->limiter_at + chunk) % WAVES_LOOKAHEAD;
            state->limiter_deque_head = 0u;
            state->limiter_deque_tail = 1u;
            state->limiter_deque_idx[0] = state->limiter_sample_index - 1u;
            state->limiter_deque_val[0] = 1.0f;
        } else if (frame_max_ratio <= 1.0f && (head == tail || state->limiter_deque_val[head] == 1.0f)) {
            // Release-tail fast path: all samples have need == 1.0f and lookahead window minimum is 1.0f.
            int at = state->limiter_at;
            int unity_count = state->limiter_unity_count;
            float hold = state->limiter_hold;
            float release = state->limiter_release;
            float smoothed_sum = state->limiter_smoothed_sum;
            const float gain_scale = (same_mg ? mg0 : 1.0f) * (1.0f / (float)WAVES_LOOKAHEAD);
            for (int i = 0; i < chunk; i++) {
                hold = 1.0f + (hold - 1.0f) * release;
                unity_count = (hold == 1.0f) ? (unity_count + 1) : 0;
                smoothed_sum += hold - state->limiter_smoothed[at];
                state->limiter_smoothed[at] = hold;
                gain_buf[i] = smoothed_sum * gain_scale;
                at = (at + 1 == WAVES_LOOKAHEAD) ? 0 : at + 1;
            }
            if (unity_count > WAVES_LOOKAHEAD)
                unity_count = WAVES_LOOKAHEAD;
            state->limiter_sample_index += (uint32_t)chunk;
            state->limiter_deque_head = 0u;
            state->limiter_deque_tail = 1u;
            state->limiter_deque_idx[0] = state->limiter_sample_index - 1u;
            state->limiter_deque_val[0] = 1.0f;
            state->limiter_at = at;
            state->limiter_unity_count = unity_count;
            state->limiter_hold = hold;
            float sum = 0.0f;
            for (int k = 0; k < WAVES_LOOKAHEAD; k++)
                sum += state->limiter_smoothed[k];
            state->limiter_smoothed_sum = sum;
        } else {
            uint32_t sample_idx = state->limiter_sample_index;
            int at = state->limiter_at;
            int unity_count = state->limiter_unity_count;
            float hold = state->limiter_hold;
            float release = state->limiter_release;
            float smoothed_sum = state->limiter_smoothed_sum;
            // Bake common make-up gain into gain_buf when all channels share it (saves 6x64 NEON muls in Pass 3).
            const float gain_scale = (same_mg ? mg0 : 1.0f) * (1.0f / (float)WAVES_LOOKAHEAD);
            uint32_t *const didx = state->limiter_deque_idx;
            float *const dval = state->limiter_deque_val;
            float *const sm = state->limiter_smoothed;

            for (int i = 0; i < chunk; i++) {
                float r = ratio_buf[i];
                float need = 1.0f;
                if (__builtin_expect(r > 1.0f, 0))
                    need = 1.0f / r;
                uint32_t idx = sample_idx++;
                // idx advances by 1 per sample, so at most one head entry can expire per iteration.
                if (head != tail && (uint32_t)(idx - didx[head]) >= (uint32_t)WAVES_LOOKAHEAD)
                    head = (head + 1u) & 127u;
                while (head != tail && dval[(tail - 1u) & 127u] >= need)
                    tail = (tail - 1u) & 127u;
                didx[tail] = idx;
                dval[tail] = need;
                tail = (tail + 1u) & 127u;
                float minimum = dval[head];
                hold = minimum < hold ? minimum : minimum + (hold - minimum) * release;
                unity_count = (hold == 1.0f) ? (unity_count + 1) : 0;
                smoothed_sum += hold - sm[at];
                sm[at] = hold;
                gain_buf[i] = smoothed_sum * gain_scale;
                at = (at + 1 == WAVES_LOOKAHEAD) ? 0 : at + 1;
            }
            if (unity_count > WAVES_LOOKAHEAD)
                unity_count = WAVES_LOOKAHEAD;
            state->limiter_deque_head = head;
            state->limiter_deque_tail = tail;
            state->limiter_sample_index = sample_idx;
            state->limiter_at = at;
            state->limiter_unity_count = unity_count;
            state->limiter_hold = hold;
            // Rebuild running sum once per chunk to prevent floating-point drift.
            float sum = 0.0f;
            for (int k = 0; k < WAVES_LOOKAHEAD; k++)
                sum += state->limiter_smoothed[k];
            state->limiter_smoothed_sum = sum;
        }

        // Pass 3: apply delayed samples * makeup_gain * smoothed_gain, clamp to ceiling, shift 71-sample tail.
#if defined(__aarch64__) || defined(_M_ARM64)
        const float ceil0 = channels > 0 ? state->limiter_ceiling[0] : 1.0f;
        int same_ceil = (channels == 6 &&
                         ceil0 == state->limiter_ceiling[1] && ceil0 == state->limiter_ceiling[2] &&
                         ceil0 == state->limiter_ceiling[3] && ceil0 == state->limiter_ceiling[4] &&
                         ceil0 == state->limiter_ceiling[5]);
        if (all_unit_stride && (chunk & 3) == 0 && channels == 6 && same_mg && same_ceil &&
            io[0].samples != 0 && io[1].samples != 0 && io[2].samples != 0 &&
            io[3].samples != 0 && io[4].samples != 0 && io[5].samples != 0) {
            float *d0 = state->limiter_delay_lin[0], *d1 = state->limiter_delay_lin[1];
            float *d2 = state->limiter_delay_lin[2], *d3 = state->limiter_delay_lin[3];
            float *d4 = state->limiter_delay_lin[4], *d5 = state->limiter_delay_lin[5];
            float *o0 = io[0].samples + base, *o1 = io[1].samples + base, *o2 = io[2].samples + base;
            float *o3 = io[3].samples + base, *o4 = io[4].samples + base, *o5 = io[5].samples + base;
            const float32x4_t vceil = vdupq_n_f32(ceil0);
            const float32x4_t vnceil = vdupq_n_f32(-ceil0);
            if (unity) {
                const float32x4_t vmg = vdupq_n_f32(mg0);
                for (int i = 0; i < chunk; i += 4) {
                    float32x4_t y0 = vmulq_f32(vld1q_f32(d0 + i), vmg);
                    float32x4_t y1 = vmulq_f32(vld1q_f32(d1 + i), vmg);
                    float32x4_t y2 = vmulq_f32(vld1q_f32(d2 + i), vmg);
                    float32x4_t y3 = vmulq_f32(vld1q_f32(d3 + i), vmg);
                    float32x4_t y4 = vmulq_f32(vld1q_f32(d4 + i), vmg);
                    float32x4_t y5 = vmulq_f32(vld1q_f32(d5 + i), vmg);
                    y0 = vmaxq_f32(y0, vnceil); y1 = vmaxq_f32(y1, vnceil); y2 = vmaxq_f32(y2, vnceil);
                    y3 = vmaxq_f32(y3, vnceil); y4 = vmaxq_f32(y4, vnceil); y5 = vmaxq_f32(y5, vnceil);
                    vst1q_f32(o0 + i, vminq_f32(y0, vceil));
                    vst1q_f32(o1 + i, vminq_f32(y1, vceil));
                    vst1q_f32(o2 + i, vminq_f32(y2, vceil));
                    vst1q_f32(o3 + i, vminq_f32(y3, vceil));
                    vst1q_f32(o4 + i, vminq_f32(y4, vceil));
                    vst1q_f32(o5 + i, vminq_f32(y5, vceil));
                }
            } else {
                // Single gain_buf load shared across all 6 channels; 6-wide interleave hides A53 FP latency.
                for (int i = 0; i < chunk; i += 4) {
                    float32x4_t vg = vld1q_f32(gain_buf + i);
                    float32x4_t y0 = vmulq_f32(vld1q_f32(d0 + i), vg);
                    float32x4_t y1 = vmulq_f32(vld1q_f32(d1 + i), vg);
                    float32x4_t y2 = vmulq_f32(vld1q_f32(d2 + i), vg);
                    float32x4_t y3 = vmulq_f32(vld1q_f32(d3 + i), vg);
                    float32x4_t y4 = vmulq_f32(vld1q_f32(d4 + i), vg);
                    float32x4_t y5 = vmulq_f32(vld1q_f32(d5 + i), vg);
                    y0 = vmaxq_f32(y0, vnceil); y1 = vmaxq_f32(y1, vnceil); y2 = vmaxq_f32(y2, vnceil);
                    y3 = vmaxq_f32(y3, vnceil); y4 = vmaxq_f32(y4, vnceil); y5 = vmaxq_f32(y5, vnceil);
                    vst1q_f32(o0 + i, vminq_f32(y0, vceil));
                    vst1q_f32(o1 + i, vminq_f32(y1, vceil));
                    vst1q_f32(o2 + i, vminq_f32(y2, vceil));
                    vst1q_f32(o3 + i, vminq_f32(y3, vceil));
                    vst1q_f32(o4 + i, vminq_f32(y4, vceil));
                    vst1q_f32(o5 + i, vminq_f32(y5, vceil));
                }
            }
            if (chunk >= k_delay) {
                for (int c = 0; c < 6; c++)
                    waves_memcpy(state->limiter_delay_lin[c], state->limiter_delay_lin[c] + chunk,
                                 (size_t)k_delay * sizeof(float));
            } else {
                for (int c = 0; c < 6; c++) {
                    float *d = state->limiter_delay_lin[c];
                    for (int k = 0; k < k_delay; k++)
                        d[k] = d[chunk + k];
                }
            }
            continue;
        }
#endif
        for (int c = 0; c < channels; c++) {
            if (io[c].samples == 0)
                continue;
            float *d = state->limiter_delay_lin[c];
            const float mg = state->limiter_gain[c];
            const float ceil = state->limiter_ceiling[c];
#if defined(__aarch64__) || defined(_M_ARM64)
            if (all_unit_stride && (chunk & 3) == 0) {
                float *dst = io[c].samples + base;
                const float32x4_t vmg = vdupq_n_f32(mg);
                const float32x4_t vceil = vdupq_n_f32(ceil);
                const float32x4_t vnceil = vdupq_n_f32(-ceil);
                if (unity) {
                    int i = 0;
                    for (; i + 8 <= chunk; i += 8) {
                        float32x4_t y0 = vmulq_f32(vld1q_f32(d + i + 0), vmg);
                        float32x4_t y1 = vmulq_f32(vld1q_f32(d + i + 4), vmg);
                        vst1q_f32(dst + i + 0, vminq_f32(vmaxq_f32(y0, vnceil), vceil));
                        vst1q_f32(dst + i + 4, vminq_f32(vmaxq_f32(y1, vnceil), vceil));
                    }
                    for (; i < chunk; i += 4) {
                        float32x4_t y = vmulq_f32(vld1q_f32(d + i), vmg);
                        vst1q_f32(dst + i, vminq_f32(vmaxq_f32(y, vnceil), vceil));
                    }
                } else if (same_mg) {
                    int i = 0;
                    for (; i + 8 <= chunk; i += 8) {
                        float32x4_t y0 = vmulq_f32(vld1q_f32(d + i + 0), vld1q_f32(gain_buf + i + 0));
                        float32x4_t y1 = vmulq_f32(vld1q_f32(d + i + 4), vld1q_f32(gain_buf + i + 4));
                        vst1q_f32(dst + i + 0, vminq_f32(vmaxq_f32(y0, vnceil), vceil));
                        vst1q_f32(dst + i + 4, vminq_f32(vmaxq_f32(y1, vnceil), vceil));
                    }
                    for (; i < chunk; i += 4) {
                        float32x4_t y = vmulq_f32(vld1q_f32(d + i), vld1q_f32(gain_buf + i));
                        vst1q_f32(dst + i, vminq_f32(vmaxq_f32(y, vnceil), vceil));
                    }
                } else {
                    int i = 0;
                    for (; i + 8 <= chunk; i += 8) {
                        float32x4_t g0 = vmulq_f32(vld1q_f32(gain_buf + i + 0), vmg);
                        float32x4_t g1 = vmulq_f32(vld1q_f32(gain_buf + i + 4), vmg);
                        float32x4_t y0 = vmulq_f32(vld1q_f32(d + i + 0), g0);
                        float32x4_t y1 = vmulq_f32(vld1q_f32(d + i + 4), g1);
                        vst1q_f32(dst + i + 0, vminq_f32(vmaxq_f32(y0, vnceil), vceil));
                        vst1q_f32(dst + i + 4, vminq_f32(vmaxq_f32(y1, vnceil), vceil));
                    }
                    for (; i < chunk; i += 4) {
                        float32x4_t g = vmulq_f32(vld1q_f32(gain_buf + i), vmg);
                        float32x4_t y = vmulq_f32(vld1q_f32(d + i), g);
                        vst1q_f32(dst + i, vminq_f32(vmaxq_f32(y, vnceil), vceil));
                    }
                }
            } else
#endif
            {
                int stride = io[c].stride ? io[c].stride : 1;
                for (int i = 0; i < chunk; i++) {
                    float y = unity ? (d[i] * mg) : (same_mg ? (d[i] * gain_buf[i]) : (d[i] * mg * gain_buf[i]));
                    io[c].samples[(base + i) * stride] = y > ceil ? ceil : y < -ceil ? -ceil : y;
                }
            }
            if (chunk >= k_delay) {
                waves_memcpy(d, d + chunk, (size_t)k_delay * sizeof(float));
            } else {
                for (int k = 0; k < k_delay; k++)
                    d[k] = d[chunk + k];
            }
        }
    }
    waves_fpcr_leave(saved_fpcr);
}

// export 2: a filter state for a plug-in ("L360,L3M6", "Q10,EQ1M", "Q10,EQ4M")
static PORT_MS_ABI void *waves_new_filter_state(const char *name, unsigned int sample_rate, unsigned int flags)
{
    (void)flags;
    if (name == 0)
        return 0;
    int index = __atomic_fetch_add(&g_state_count, 1, __ATOMIC_ACQ_REL);
    if (index >= WAVES_MAX_STATES)
        return 0;
    waves_state *state = &g_states[index];
    const waves_module *module = starts_with(name, "L360") ? &g_modules[2] : &g_modules[3];
    state->version = module->version;
    state->platform = module->platform;
    state->sample_rate = sample_rate;
    state->mode = 0;
    state->frequency = 500.0;
    state->preset = 0;
    state->kind = k_waves_kind_pass;
    state->max_bands = starts_with(name, "Q10,EQ4") ? 4 : 1;
    state->magic = WAVES_STATE_MAGIC;
    return state;
}

// export 6 / 7
static PORT_MS_ABI void waves_set_frequency(void *object, unsigned int mode, double frequency)
{
    waves_state *state = (waves_state *)object;
    if (state != 0 && state->magic == WAVES_STATE_MAGIC) {
        state->mode = mode;
        state->frequency = frequency;
    }
}

static PORT_MS_ABI void waves_set_mode(void *object, unsigned int mode, double *frequency)
{
    waves_state *state = (waves_state *)object;
    if (state != 0 && state->magic == WAVES_STATE_MAGIC) {
        state->mode = mode;
        if (frequency != 0)
            state->frequency = *frequency;
    }
}

// export 11: the preset from the game's XEX section ("mix_l360", "obstr_qn", "occl_qn", "radio_qn")
static PORT_MS_ABI int waves_register_filter_state(void *object, const void *preset, unsigned int flags)
{
    (void)flags;
    waves_state *state = (waves_state *)object;
    if (state == 0 || state->magic != WAVES_STATE_MAGIC)
        return 0;
    state->preset = preset;
    double values[128];
    int count = preset != 0 ? waves_preset_values((const char *)preset, values, 128) : 0;
    state->kind = k_waves_kind_pass;
    if (state->platform == g_modules[2].platform) {
        if (waves_configure_l360(state, values, count))
            state->kind = k_waves_kind_limiter;
    } else if (waves_configure_q10(state, values, count)) {
        state->kind = k_waves_kind_eq;
    }
    if (state->kind == k_waves_kind_pass)
        port_write_error("port: audio: a Waves preset this stand-in cannot read; its effect passes the audio through\n");
    return 1;
}

// export 13: process `in_samples` samples of `in_channels` channels into the output channels (the game passes the
// same channels as both: in place).
static PORT_MS_ABI void waves_process(void *object, int in_channels, int in_samples, waves_channel *in, int out_channels,
    int out_samples, void *output, waves_channel *out, int flags)
{
    (void)output; (void)flags;
    waves_state *state = (waves_state *)object;
    if (in == 0 || out == 0)
        return;
    int channels = in_channels < out_channels ? in_channels : out_channels;
    int samples = in_samples < out_samples ? in_samples : out_samples;
    if (in != out) {
        for (int c = 0; c < channels; c++) {
            if (in[c].samples == out[c].samples || in[c].samples == 0 || out[c].samples == 0)
                continue;
            int is = in[c].stride ? in[c].stride : 1, os = out[c].stride ? out[c].stride : 1;
            for (int i = 0; i < samples; i++)
                out[c].samples[i * os] = in[c].samples[i * is];
        }
    }
    if (state == 0 || state->magic != WAVES_STATE_MAGIC)
        return;
    if (state->kind == k_waves_kind_eq)
        waves_run_eq(state, channels, samples, out);
    else if (state->kind == k_waves_kind_limiter)
        waves_run_limiter(state, channels, samples, out);
}

// export 14
static PORT_MS_ABI void waves_set_memory_procedures(void *(PORT_MS_ABI *allocate)(int size), void (PORT_MS_ABI *release)(void *pointer),
    void *(PORT_MS_ABI *reallocate)(void *pointer, int size))
{
    g_allocate = allocate;
    g_free = release;
    g_reallocate = reallocate;
}

// the exports with no caller in the game
static PORT_MS_ABI int waves_unused(void) { return 0; }

static void *const k_wave_shell_exports[19] = {
    (void *)waves_get_version_1,          // 1
    (void *)waves_new_filter_state,       // 2
    (void *)waves_unused,                 // 3
    (void *)waves_unused,                 // 4
    (void *)waves_unused,                 // 5
    (void *)waves_set_frequency,          // 6
    (void *)waves_set_mode,               // 7
    (void *)waves_unused,                 // 8
    (void *)waves_unused,                 // 9
    (void *)waves_unused,                 // 10
    (void *)waves_register_filter_state,  // 11
    (void *)waves_unused,                 // 12
    (void *)waves_process,                // 13
    (void *)waves_set_memory_procedures,  // 14
    (void *)waves_unused,                 // 15
    (void *)waves_unused,                 // 16
    (void *)waves_unused,                 // 17
    (void *)waves_unused,                 // 18
    (void *)waves_unused,                 // 19
};

void *port_waves_load_library(const char *name)
{
    if (name == 0)
        return 0;
    if (name_is(name, "waveslibdll.dll"))
        return &g_modules[0];
    if (name_is(name, "waveshell-xbox.dll"))
        return &g_modules[1];
    if (name_is(name, "l360.dll"))
        return &g_modules[2];
    if (name_is(name, "q10.dll"))
        return &g_modules[3];
    return 0;
}

void *port_waves_get_procedure(void *handle, const char *name)
{
    const waves_module *module = (const waves_module *)handle;
    if (module == 0 || module->magic != WAVES_MODULE_MAGIC || module->index > 3)
        return 0;
    __UINTPTR_TYPE__ ordinal = (__UINTPTR_TYPE__)name;
    if (ordinal == 0 || ordinal >= 0x10000)
        return 0; // the game imports by ordinal only
    if (module->index == 1)
        return ordinal <= 19 ? k_wave_shell_exports[ordinal - 1] : 0;
    // the other modules: only their version export is used
    if (ordinal != 1)
        return 0;
    switch (module->index) {
    case 0: return (void *)waves_get_version_0;
    case 2: return (void *)waves_get_version_2;
    default: return (void *)waves_get_version_3;
    }
}
