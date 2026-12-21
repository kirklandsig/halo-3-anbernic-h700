// AArch64 NEON DSP kernels for xaudio_engine.cpp (compiled as normal host C with arm_neon.h).
// Plain C types and PORT_MS_ABI on every entry point so the MS-ABI engine and host C agree.
#ifndef PORT_AUDIO_XAUDIO_DSP_H
#define PORT_AUDIO_XAUDIO_DSP_H

#ifndef PORT_MS_ABI
#error "PORT_MS_ABI must be defined (include port_abi.h)"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define XAUDIO_DSP_FRAME_SAMPLES 256u
// 80 frames (80 KB/reverb; max I3DL2 delay is 0.4 s = 19201 samples + 256 frame = 19457 < 20480).
#define XAUDIO_REVERB_PREDELAY 20480u
#define XAUDIO_REVERB_COMBS 8u
#define XAUDIO_REVERB_ALLPASSES 4u
#define XAUDIO_REVERB_COMB_SIZE 2048u
#define XAUDIO_REVERB_ALLPASS_SIZE 1024u
#define XAUDIO_REVERB_COMB_STRIDE (XAUDIO_REVERB_COMB_SIZE + 16u)
#define XAUDIO_REVERB_ALLPASS_STRIDE (XAUDIO_REVERB_ALLPASS_SIZE + 16u)

typedef struct xaudio_reverb_state {
    float room, reflections, reverb;
    float input_coeff;
    unsigned int tap_delay[4];
    unsigned int late_delay;
    unsigned int comb_length[XAUDIO_REVERB_COMBS];
    unsigned int allpass_length[XAUDIO_REVERB_ALLPASSES];
    float comb_feedback[XAUDIO_REVERB_COMBS];
    float comb_damping[XAUDIO_REVERB_COMBS];
    float comb_input[XAUDIO_REVERB_COMBS];
    float allpass_feedback;
    float input_filter;
    float comb_filter[XAUDIO_REVERB_COMBS];
    unsigned int predelay_at;
    unsigned int comb_at[XAUDIO_REVERB_COMBS];
    unsigned int allpass_at[XAUDIO_REVERB_ALLPASSES];
    unsigned int silent;
    float predelay[XAUDIO_REVERB_PREDELAY];
    float combs[XAUDIO_REVERB_COMBS][XAUDIO_REVERB_COMB_STRIDE];
    float allpasses[XAUDIO_REVERB_ALLPASSES][XAUDIO_REVERB_ALLPASS_STRIDE];
} xaudio_reverb_state;

typedef struct xaudio_mix_src {
    const float *in;
    float from;
    float to;
} xaudio_mix_src;

// Enables AArch64 FPCR flush-to-zero (FZ=1) and returns previous FPCR for xaudio_fpcr_leave.
unsigned long long PORT_MS_ABI xaudio_fpcr_enter_ftz(void);
void PORT_MS_ABI xaudio_fpcr_leave(unsigned long long saved);

// Block-based NEON I3DL2 reverb over 256 samples (in-place, replicates channel 0 to 1..channels-1).
void PORT_MS_ABI xaudio_reverb_process(xaudio_reverb_state *st, float *samples, unsigned int channels);

// Planar 4-point cubic Hermite resampler (32.32 fixed-point NEON, step==1 fast path, all channel counts).
// Channel c of fifo is at fifo + c * fifo_stride; channel c of mix is at mix + c * 256.
void PORT_MS_ABI xaudio_resample_planar(const float *fifo, unsigned int fifo_stride, unsigned int channels,
                                        unsigned int need, double position, double step,
                                        float volume_from, float volume_to, float fade, float *mix);

// Mixes `count` 256-sample input channels into `out` (overwriting if overwrite != 0, else accumulating).
void PORT_MS_ABI xaudio_mix_to_channel(float *out, int overwrite,
                                       const xaudio_mix_src *srcs, unsigned int count);

// Accumulates 256 floats from `in` into `out` (out[i] += in[i]).
void PORT_MS_ABI xaudio_add_channel(float *out, const float *in);

// Interleaves 6 planar 256-sample channels into 256 x 6 interleaved floats.
void PORT_MS_ABI xaudio_interleave_6ch(float *dst, const float *src_planar);

// Converts `count` mono 16-bit signed PCM samples to normalized float [-1, 1).
void PORT_MS_ABI xaudio_pcm16_mono_to_float(float *dst, const short *src, unsigned int count);

// Returns 1 if all `count` floats are exact +/-0.0f, 0 otherwise.
int PORT_MS_ABI xaudio_buffer_is_zero(const float *buf, unsigned int count);

#ifdef __cplusplus
}
#endif

#endif
