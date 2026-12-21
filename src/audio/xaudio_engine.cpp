// port/sdk/audio (both hosts): the XAudio engine with sound, and X3DAudio. Built like the game, against the XDK's
// xaudio.h / xaudfx.h / x3daudio.h, so every structure and signature is the Xbox's.
//
// An engine thread renders XAudio frames (256 samples at 48 kHz, 5.33 ms) through the voice graph the title builds
// and hands each finished frame of the mastering voice (6 channels: FL FR FC LFE BL BR) to the host output
// (port_audio.h: a ring drained into PulseAudio / ALSA / PipeWire / winmm; the output's free space paces the
// engine, so voices play in real time, and without a device a null sink keeps the same pace).
//
// A frame:
//   1. FRAMESTART engine callbacks.
//   2. Every source voice that is started renders 256 samples: its queued packets (SubmitPacket) and source buffers
//      (SubmitSourceBuffer) are read in order -- PCM converted to float, XMA decoded (xma_decoder.c: the WMA Pro
//      bitstream, one decoder per XMA stream, streams of a multi-stream voice interleaved by their packet skip
//      counts) -- from PlayBegin to PlayEnd with their loops, and resampled from the voice's rate to 48 kHz at
//      2^pitch * frequency scale (4-point cubic Hermite). Packet completion and loop callbacks run as each packet
//      is used up or loops, on this thread with the API lock held, as XAudio calls them. The voice's volume and
//      effect chain apply, then its output entries mix it into their destination voices through their channel
//      maps (XAUDIOVOICEOUTPUT; SetVoiceOutputVolume changes an entry's volume, ramped over the next frame).
//   3. Submix voices, in SubmixStage order, run their effect chains in place on what was mixed into them and mix
//      on into their destinations; a null destination is the mastering voice.
//   4. The mastering voice's effect chain, then the frame goes to the output.
//   5. FRAMEEND engine callbacks.
//
// Voice states (XAUDIOSOURCESTATE_*): Start sets STARTING (SYNCHRONIZED waits for XAudioSynchStart) and the voice
// renders from the next frame; Stop sets STOPPING and the next frame fades the voice out and stops it
// (XAUDIOSTOP_IMMEDIATE stops it at once). Queued packets stay queued across a stop until flushed (FlushPackets /
// FlushSourceBuffers complete them at once with XAUDIOPACKETSTATUS_FLUSHED). A voice with no packets left starves
// (silence, STARVED) unless Discontinuity was signalled, in which case it stops by itself once its last sample
// has played. READYPACKET is set while the queue has room (MaxPacketCount).
//
// Effects: XAudioRegisterEffects gives each table entry with EffectId 0 a dynamic id (0x80 up) and writes it back,
// as the game reads it; an entry with an id keeps it. A voice creates its chain's effects when it is created
// (query size, a batch allocator over voice-owned memory, create) and runs every frame, through a frame buffer
// (XAudioFrameBuffer_GetProcessingData: planar float, 256 samples a channel, 48 kHz), the ones that process in
// place (XAUDIODATAFLOW_INPLACE) and the ones that only read their input (XAUDIODATAFLOW_INPUT alone: taps, given
// no output buffer). That runs the game's own DSP (state_variable_filter_effect.cpp on the Waves stand-ins of
// waves_bypass.c, the environment shaper, the voice-chat ring buffers: the remote voice and headset rings are filled
// by input-only taps and read back by in-place ones) exactly where the Xbox runs it. The built-in effect the game
// uses, XAUDIOFXID_REVERB (the two I3DL2 reverb voices), is c_port_reverb below.
//
// Sample data: XMA is a byte stream, the same on both ends. 16-bit and float PCM are taken in host byte order: on
// the PC the only PCM producers are the port's own code (the game's sounds are all XMA).
#include <xtl.h>
#include <xaudio.h>
#include <xaudfx.h>
#include <x3daudio.h>
#include <math.h>
#include "port_audio.h"
#include "xma_decoder.h"
#include "xaudio_dsp.h"
#include <stdarg.h>
#include <stdio.h>

#ifdef BENCH_BUILD
#define XAUDIO_HAS_BENCH_HOOKS 1
#endif

namespace {

enum e_voice_type { k_voice_source, k_voice_submix, k_voice_master };

const DWORD k_voice_magic = 0x58415644; // 'XAVD'
const DWORD k_max_packets = 64;
const DWORD k_frame_samples = 256;
const DWORD k_frame_rate = 48000;
const DWORD k_max_channels = 8;
const DWORD k_master_channels = 6;
const DWORD k_max_outputs = 8;
const DWORD k_max_map_entries = 64;
const DWORD k_max_effects = 8;
const DWORD k_max_streams = XAUDIOXMASTREAMCOUNT_MAX;
const DWORD k_inline_routes = 32; // covers all mono/stereo voices (15-30 entries) and all submixes
const DWORD k_inline_packets = 4; // covers Halo 3's MaxPacketCount = 4

struct s_voice;

struct s_route_entry {
    BYTE input, output;
    float volume;  // the entry's volume
    float applied; // the volume the last frame ended at (a change ramps over one frame)
};

// Compact route metadata (24 bytes): entries are packed contiguously into voice->routes[offset .. offset + count).
struct s_route_head {
    s_voice *destination;
    unsigned long long nonzero_mask; // bit k set iff entries[k].volume != 0 or entries[k].applied != 0
    WORD offset;
    WORD count;
    DWORD pad;
};

struct s_frame_buffer {
    XAUDIOFRAMEBUFDATA data;
};

struct s_effect {
    IXAudioEffect *effect;
    void *memory;
    bool enabled;
    bool runs;       // in place, or a tap that only reads its input
    bool is_inplace; // modifies its frame buffer in place (as opposed to an input-only tap)
    bool is_builtin; // built-in engine effect (reverb), safe to run with FZ=1
};

// Keeps FPCR flush-to-zero scoped strictly to engine DSP/mixing and off during every callback into game code.
struct s_ftz_state {
    unsigned long long saved;
    bool on;
    s_ftz_state() : saved(0), on(false) {}
    ~s_ftz_state() { leave(); }
    void enter()
    {
        if (!on) {
            saved = xaudio_fpcr_enter_ftz();
            on = true;
        }
    }
    void leave()
    {
        if (on) {
            xaudio_fpcr_leave(saved);
            on = false;
        }
    }
};

// One XMA stream of a source voice: its decoder and where it is in the current packet's data.
struct s_xma_stream {
    xma_decoder *decoder;
    float *samples; // channels * XMA_SAMPLES_PER_FRAME floats (co-allocated right after decoder)
    xma_cursor cursor;
    BYTE channels, first_channel;
    long next_frame;    // the frame the cursor hands over next
    long decoded_frame; // the frame whose samples are in samples[] (-1: none)
    bool ended;         // the data has no more frames: past the flush frame comes silence
    const BYTE *carried_data;
    DWORD carried_bytes;
};

// A queued packet or source buffer. Positions count samples (per channel) from the start of its data.
struct s_packet {
    void *context;
    const BYTE *data;
    DWORD bytes;
    DWORD end;          // one past the last sample played
    DWORD loop_begin;   // the loop region, when loop_end > loop_begin
    DWORD loop_end;
    DWORD loops_left;   // XAUDIOLOOPCOUNT_INFINITE for ever
    DWORD position;     // the next sample to read
    bool prepared;      // the voice's XMA streams are on this packet's data
};

struct s_retired_block {
    s_retired_block *next;
    void *memory;
};

struct s_voice {
    // Hot per-frame fields grouped at the front of the struct (first 2 cache lines).
    DWORD magic;
    e_voice_type type;
    BYTE state;             // XAUDIOSOURCESTATE_*
    BYTE start_hold_frames; // wait for post-SynchStart mix-master volume/pitch update before settling
    bool in_active_list;    // linked into g_active_src_head (sources only)
    bool flushing;          // keep storage alive across a final Release from a flush callback
    DWORD channels;
    DWORD stage;            // submix stage; source voices 0, the mastering voice after every submix
    DWORD output_count;
    DWORD effect_count;
    volatile LONG routes_gen; // incremented by SetVoiceOutputVolume when any route changes
    LONG seen_routes_gen;     // last `routes_gen` incorporated (engine thread only)
    DWORD active_routes_mask; // bit r set iff route_heads[r].nonzero_mask != 0 (engine thread only)
    DWORD mix_dirty_mask;     // bit c set iff channel c of mix[] was written this frame (submix/master)
    DWORD mix_nonzero_mask;   // bit c set iff channel c of mix[] may hold non-zero floats (submix/master)
    signed char batch_slot[k_max_channels]; // O(1) slot index into g_batch_dsts (-1 when inactive)
    XAUDIOVOLUME volume, applied_volume;
    double base_step;
    double pitch_scale;
    XAUDIOFREQSCALE frequency_scale;
    DWORD rate;
    double max_step;
    // planar FIFO: channel c is at fifo + c * fifo_capacity; `position` >= 1
    float *fifo;
    DWORD fifo_capacity, fifo_frames, fifo_clean_from;
    DWORD fifo_generation; // detect a reentrant flush or seek during pull
    double position;
    float *mix; // channels x 256, planar (submix & master only; sources render into L1-hot batch scratch)
    s_route_entry *routes; // points to inline_routes or heap overflow block
    DWORD routes_capacity;
    bool has_nonfinite_routes; // bypass silent-mute and volume folding when any route endpoint is Inf/NaN
    s_voice *next;
    s_voice *active_prev; // doubly-linked active source list (sources only)
    s_voice *active_next; // active source list (sources) or stage-sorted submix list (submixes)
    // Route heads (compact: 192 bytes for all 8 outputs)
    s_route_head route_heads[k_max_outputs];

    // Remaining voice state
    LONG references;
    void *context;
    LPFNXAUDIOVOICEPROCESSCALLBACK on_process;
    LPFNXAUDIOVOICEPACKETCALLBACK on_complete, on_loop;
    s_effect effects[k_max_effects];
    XAUDIOSOURCEFORMAT format;
    DWORD sample_bytes; // PCM bytes per sample
    DWORD max_packets;
    DWORD packet_capacity;
    XAUDIOPITCH pitch, max_pitch;
    DWORD stream_position;
    s_packet *packets; // points to inline_packets or heap allocation when max_packets > 4
    DWORD packet_head, packet_count;
    s_xma_stream *streams;
    DWORD stream_count;
    s_retired_block *retired_routes;
    s_route_entry inline_routes[k_inline_routes];
    s_packet inline_packets[k_inline_packets];
    // HALO3_AUDIO_TRACE: the voice's number, and what the current play (source) or the current second (submix)
    // rendered: frames, the peak and energy of the voice's own frame (after its volume and effects), and per output
    // entry the peak and energy it delivered to its destination and the largest sum of its channel-map volumes
    DWORD trace_id;
    DWORD trace_frames;
    float trace_peak, trace_max_volume;
    double trace_energy;
    float trace_out_peak[k_max_outputs], trace_out_gain[k_max_outputs];
    double trace_out_energy[k_max_outputs];
};

struct s_engine_callback {
    LPFNXAUDIOENGINECALLBACK callback;
    void *context;
    XAUDIOENGINECALLBACKTYPE type;
};

struct s_effect_type {
    LPFNXAUDIOQUERYFXSIZE query_size;
    LPFNXAUDIOCREATEFX create;
};

CRITICAL_SECTION g_api_lock;  // the XAudio API lock (XAUDIOLOCKTYPE_API), recursive
CRITICAL_SECTION g_spin_lock; // XAUDIOLOCKTYPE_SPINLOCK: the game's effect data lock
volatile LONG g_initialized;  // 0 none, 1 initializing, 2 ready
s_voice *g_voices;
s_voice *g_master;
DWORD g_voice_count;
s_voice *g_active_src_head; // active/starting/callback sources only (skips idle pooled sources in process_frame)
DWORD g_active_src_count;
s_voice *g_submix_head;     // submixes kept sorted in ascending stage order
DWORD g_submix_count;
s_engine_callback g_engine_callbacks[16];
DWORD g_engine_callback_count;
s_effect_type g_effect_types[256];
HANDLE g_thread;
volatile LONG g_stop;
float g_output[k_frame_samples * k_master_channels] __attribute__((aligned(16)));
// The game threads waiting for the API lock (enter_api_lock), which process_frame lets in between voices
// (api_window), and the frame's own list of voices: a voice released in a window is only marked (magic 0), and
// freed when the frame ends.
struct s_active_source {
    s_voice *voice;
    const float *direct_src; // non-null: resample directly from stream.samples + offset (stride 512)
    double step;
    DWORD need;
};

volatile LONG g_api_waiting;
bool g_frame_active;
s_voice *g_released;
s_voice **g_frame_voices;
s_voice **g_frame_submixes;
s_active_source *g_active_sources;
DWORD g_frame_capacity;
// L1D-resident scratch pool for batched source resampling & N-to-1 mixing (12 KB = 12 channels x 256 floats,
// matches k_max_batch_srcs=12 so batches never flush mid-batch and g_batch_buf + sub_dry + sub_reverb fit in 32 KB L1D).
const DWORD k_batch_channels = 12;
float g_batch_buf[k_batch_channels][k_frame_samples] __attribute__((aligned(16)));
// Shared L1D-hot XMA bitstream scratch buffer (replaces per-stream 4 KB buffers; serialized under g_api_lock).
unsigned char g_xma_frame_bits[XMA_FRAME_BUFFER_BYTES] __attribute__((aligned(16)));

// ---- HALO3_AUDIO_TRACE=1: a diagnostic log of what each voice plays (stderr, "audio: " lines) -----------------------
//
//   audio: start T v=ID src=CONTEXT fmt=xma|pcm ch=N rate=HZ samples=N loops=N vol=DB
//       a source voice starts playing (T: engine time in ms; CONTEXT: the voice context, the game's source index;
//       samples / loops: the head packet's)
//   audio: end T v=ID src=CONTEXT ms=N peak=DB rms=DB maxvol=DB o0=PEAK/RMS/GAIN ... how=stop|drain|immediate|release
//       the play ends: its frame's peak and RMS (after its volume), the largest SetVolume, and per output entry the
//       peak and RMS it delivered and the largest sum of the entry's channel-map volumes (dB)
//   audio: bus T v=ID stage=S ch=N fx=N peak=DB rms=DB     every submix voice and the master (v=0), once a second
// The game's side (sound tags, gains) can join on src= through port_audio_trace_time_ms / port_audio_log. Off, it
// costs one test a voice a frame.
bool g_trace;
DWORD g_trace_next_id = 1;
DWORD g_engine_frames; // frames rendered since the engine started (the trace's clock)

struct s_trace_line {
    char text[640];
    DWORD length;
    s_trace_line() : length(0) { text[0] = 0; }
    void add(const char *s)
    {
        while (*s && length + 1 < sizeof(text))
            text[length++] = *s++;
        text[length] = 0;
    }
    void add_unsigned(DWORD value)
    {
        char digits[24];
        DWORD n = 0;
        do {
            digits[n++] = (char)('0' + value % 10);
            value /= 10;
        } while (value != 0 && n < sizeof(digits));
        while (n != 0 && length + 1 < sizeof(text))
            text[length++] = digits[--n];
        text[length] = 0;
    }
    void add_int(LONG value)
    {
        if (value < 0) {
            add("-");
            value = -value;
        }
        add_unsigned((DWORD)value);
    }
    // a level in dB with one decimal; at or below -120 dB "-inf"
    void add_db(double amplitude)
    {
        if (!(amplitude > 1.0e-6)) {
            add("-inf");
            return;
        }
        double tenths = 200.0 * log10(amplitude);
        LONG t = (LONG)(tenths < 0.0 ? tenths - 0.5 : tenths + 0.5);
        if (t < 0) {
            add("-");
            t = -t;
        }
        add_unsigned((DWORD)(t / 10));
        add(".");
        add_unsigned((DWORD)(t % 10));
    }
    void field(const char *name, LONG value)
    {
        add(" ");
        add(name);
        add("=");
        add_int(value);
    }
    void field_db(const char *name, double amplitude)
    {
        add(" ");
        add(name);
        add("=");
        add_db(amplitude);
    }
    void emit()
    {
        add("\n");
        port_audio_log(text);
    }
};

// 256 samples at 48 kHz: 16 / 3 ms a frame (32-bit arithmetic: wraps after 16 days of audio)
DWORD trace_time_ms() { return g_engine_frames * 16 / 3; }
typedef char trace_frame_milliseconds[k_frame_samples * 1000 * 3 == k_frame_rate * 16 ? 1 : -1];

// HALO3_AUDIO_TRACE: the I3DL2 parameters a reverb effect is given, when they change ("audio: reverb T fx=N ...":
// room, room HF, reflections and reverb in mB, decay in ms).
void trace_reverb(const void *effect, const XAUDIOREVERBI3DL2SETTINGS &s)
{
    static const void *effects[4];
    static XAUDIOREVERBI3DL2SETTINGS last[4];
    DWORD slot = 0;
    while (slot < 4 && effects[slot] != 0 && effects[slot] != effect)
        slot++;
    if (slot == 4)
        slot = 3;
    if (effects[slot] == effect && memcmp(&last[slot], &s, sizeof(s)) == 0)
        return;
    effects[slot] = effect;
    last[slot] = s;
    s_trace_line line;
    line.add("audio: reverb ");
    line.add_unsigned(trace_time_ms());
    line.field("fx", slot);
    line.field("room", s.lRoom);
    line.field("room_hf", s.lRoomHF);
    line.field("reflections", s.lReflections);
    line.field("reverb", s.lReverb);
    line.field("decay_ms", (LONG)(s.flDecayTime * 1000.0f));
    line.field("hf_ratio_pct", (LONG)(s.flDecayHFRatio * 100.0f));
    line.field("diffusion", (LONG)s.flDiffusion);
    line.field("density", (LONG)s.flDensity);
    line.emit();
}

void trace_reset(s_voice *voice)
{
    voice->trace_frames = 0;
    voice->trace_peak = voice->trace_max_volume = 0.0f;
    voice->trace_energy = 0.0;
    for (DWORD r = 0; r < k_max_outputs; r++) {
        voice->trace_out_peak[r] = voice->trace_out_gain[r] = 0.0f;
        voice->trace_out_energy[r] = 0.0;
    }
}

void ensure_initialized();

// HALO3_AUDIO_LOCK_STATS=1: every ~3 s, the API lock's takes and waits by the code that took it (the return
// address into the XAudio API function, as an offset from enter_api_lock: llvm-addr2line on the unstripped build at
// enter_api_lock's address + offset), "audio lock:" lines.
struct s_lock_site {
    uintptr_t at;
    DWORD calls, waits;   // waits: takes that waited over 20 us
    LONGLONG wait_ticks;
};
s_lock_site g_lock_sites[64];
bool g_lock_stats; // (read with the engine's other flags in ensure_initialized)
LARGE_INTEGER g_lock_stats_start, g_lock_stats_frequency;

LONGLONG lock_stats_now()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

void enter_api_lock()
{
    LONGLONG waited = 0;
    if (!TryEnterCriticalSection(&g_api_lock)) {
        // blocked: counted, so the engine's frame lets go between voices (api_window)
        const LONGLONG t0 = g_lock_stats ? lock_stats_now() : 0;
        InterlockedIncrement(&g_api_waiting);
        EnterCriticalSection(&g_api_lock);
        InterlockedDecrement(&g_api_waiting);
        if (g_lock_stats)
            waited = lock_stats_now() - t0;
    }
    if (g_lock_stats) { // (the table is the lock's)
        const uintptr_t at = (uintptr_t)__builtin_return_address(0);
        for (DWORD i = 0; i < 64; i++) {
            s_lock_site &site = g_lock_sites[(at / 4u + i) % 64u];
            if (site.at != at && site.at != 0)
                continue;
            site.at = at;
            site.calls++;
            site.wait_ticks += waited;
            if (waited * 50000 > g_lock_stats_frequency.QuadPart)
                site.waits++;
            break;
        }
    }
}

// (vsprintf: the port's, for the game's calling convention; sprintf would be the host's)
void lock_stats_log(const char *format, ...)
{
    char line[200];
    va_list arguments;
    va_start(arguments, format);
    vsprintf(line, format, arguments);
    va_end(arguments);
    port_audio_log(line);
}

// (engine thread, under the API lock)
void lock_stats_report()
{
    if (!g_lock_stats)
        return;
    const LARGE_INTEGER frequency = g_lock_stats_frequency;
    LARGE_INTEGER now;
    now.QuadPart = lock_stats_now();
    if (g_lock_stats_start.QuadPart == 0)
        g_lock_stats_start = now;
    const double seconds = (double)(now.QuadPart - g_lock_stats_start.QuadPart) / (double)frequency.QuadPart;
    if (seconds < 3.0)
        return;
    for (int shown = 0; shown < 8; shown++) {
        s_lock_site *top = 0;
        for (DWORD i = 0; i < 64; i++)
            if (g_lock_sites[i].calls != 0 && (top == 0 || g_lock_sites[i].wait_ticks > top->wait_ticks))
                top = &g_lock_sites[i];
        if (top == 0)
            break;
        const uintptr_t base = (uintptr_t)&enter_api_lock;
        lock_stats_log("audio lock: enter_api_lock %s 0x%llx: %.0f takes/s, %.0f waited/s, %.2f ms/s waiting\n",
                       top->at >= base ? "+" : "-",
                       (unsigned long long)(top->at >= base ? top->at - base : base - top->at), top->calls / seconds,
                       top->waits / seconds, 1000.0 * (double)top->wait_ticks / (double)frequency.QuadPart / seconds);
        top->calls = 0; // (shown: out of the next pick)
    }
    memset(g_lock_sites, 0, sizeof(g_lock_sites));
    g_lock_stats_start = now;
}

struct s_api_lock {
    s_api_lock() { ensure_initialized(); enter_api_lock(); }
    ~s_api_lock() { LeaveCriticalSection(&g_api_lock); }
};

void *allocate(DWORD bytes) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes); }
void release(void *memory)
{
    if (memory != 0)
        HeapFree(GetProcessHeap(), 0, memory);
}

s_voice *voice_of(void *pointer)
{
    s_voice *voice = (s_voice *)pointer;
    return voice != 0 && voice->magic == k_voice_magic ? voice : 0;
}

s_voice *source_of(void *pointer)
{
    s_voice *voice = voice_of(pointer);
    return voice != 0 && voice->type == k_voice_source ? voice : 0;
}

// ---- the built-in I3DL2 reverb (XAUDIOFXID_REVERB) ------------------------------------------------------------------
//
// A mono, in-place, wet-only reverb on the I3DL2 parameters the game sets (XAUDIOREVERBI3DL2SETTINGS, from its
// sound environment tags): the input, filtered by RoomHF at HFReference, feeds early reflections (four taps after
// ReflectionsDelay, at Reflections) and, after ReflectionsDelay + ReverbDelay, a late reverb of eight damped comb
// filters and four allpass diffusers (DecayTime, DecayHFRatio at HFReference, Diffusion, Density), at Reverb; all
// at Room. Until the game sets parameters it is the XDK's default (Room -10000 mB: silent).

const DWORD k_reverb_combs = XAUDIO_REVERB_COMBS, k_reverb_allpasses = XAUDIO_REVERB_ALLPASSES;
const DWORD k_reverb_comb_size = XAUDIO_REVERB_COMB_SIZE, k_reverb_allpass_size = XAUDIO_REVERB_ALLPASS_SIZE;
const float k_reverb_comb_lengths[k_reverb_combs] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617}; // at 44.1 kHz
const float k_reverb_allpass_lengths[k_reverb_allpasses] = {556, 441, 341, 225};
const float k_reverb_tap_ms[4] = {0.0f, 3.1f, 7.3f, 11.9f};

float millibels_to_gain(float millibels) { return millibels <= -10000.0f ? 0.0f : powf(10.0f, millibels / 2000.0f); }

// One-pole low-pass coefficient a (y = x + a (y' - x)) whose gain at the frequency with cosine cw is g.
float lowpass_coefficient(float g, float cw)
{
    if (g >= 0.9999f)
        return 0.0f;
    if (g < 0.001f)
        g = 0.001f;
    float g2 = g * g;
    float d = 2.0f * g2 * (1.0f - cw) - g2 * g2 * (1.0f - cw * cw);
    float a = (1.0f - g2 * cw - sqrtf(d > 0.0f ? d : 0.0f)) / (1.0f - g2);
    return a < 0.0f ? 0.0f : a > 0.99f ? 0.99f : a;
}

class c_port_reverb : public IXAudioEffect
{
public:
    static void *operator new(size_t, void *memory) { return memory; }
    static void operator delete(void *) {}
    static void operator delete(void *, void *) {}

    c_port_reverb(void *context) : m_references(1), m_context(context), m_changed(true)
    {
        static const XAUDIOREVERBI3DL2SETTINGS k_default = {
            -10000, 0, 0.0f, 1.0f, 0.5f, -10000, 0.02f, -10000, 0.04f, 100.0f, 100.0f, 5000.0f};
        m_settings = k_default;
        memset(&m_dsp, 0, sizeof(m_dsp));
        m_dsp.silent = 1u;
        update();
    }

    ULONG STDMETHODCALLTYPE AddRef() { return (ULONG)InterlockedIncrement(&m_references); }
    ULONG STDMETHODCALLTYPE Release() { return (ULONG)InterlockedDecrement(&m_references); }
    HRESULT STDMETHODCALLTYPE GetInfo(LPXAUDIOFXINFO info)
    {
        if (info == 0)
            return E_INVALIDARG;
        info->DataFlow = XAUDIODATAFLOW_INPLACE;
        float trail = m_settings.flDecayTime * (float)k_frame_rate / (float)k_frame_samples;
        info->TrailFrames = (XAUDIOTRAILFRAME)(trail > 65535.0f ? 65535.0f : trail);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetParam(XAUDIOFXPARAMID, XAUDIOFXPARAMTYPE type, LPXAUDIOFXPARAM param)
    {
        if (param == 0 || type != XAUDIOFXPARAMTYPE_DATA || param->Data.pBuffer == 0 ||
            param->Data.BufferSize < sizeof(m_settings))
            return E_INVALIDARG;
        memcpy(param->Data.pBuffer, &m_settings, sizeof(m_settings));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetParam(XAUDIOFXPARAMID, XAUDIOFXPARAMTYPE type, LPCXAUDIOFXPARAM param)
    {
        if (param == 0 || type != XAUDIOFXPARAMTYPE_DATA || param->Data.pBuffer == 0 ||
            param->Data.BufferSize < sizeof(m_settings))
            return E_INVALIDARG;
        memcpy(&m_settings, param->Data.pBuffer, sizeof(m_settings));
        m_changed = true;
        if (g_trace)
            trace_reverb(this, m_settings);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetContext(LPVOID *context)
    {
        if (context == 0)
            return E_INVALIDARG;
        *context = m_context;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Process(IXAudioFrameBuffer *input, IXAudioFrameBuffer *output);

private:
    void update();

    LONG m_references;
    void *m_context;
    XAUDIOREVERBI3DL2SETTINGS m_settings;
    bool m_changed;
    xaudio_reverb_state m_dsp;
};

void c_port_reverb::update()
{
    const XAUDIOREVERBI3DL2SETTINGS &s = m_settings;
    const float rate = (float)k_frame_rate;
    m_dsp.room = millibels_to_gain((float)s.lRoom);
    m_dsp.reflections = millibels_to_gain((float)s.lReflections);
    m_dsp.reverb = millibels_to_gain((float)s.lReverb);
    float reference = s.flHFReference < 20.0f ? 20.0f : s.flHFReference > 20000.0f ? 20000.0f : s.flHFReference;
    float cw = cosf(6.28318531f * reference / rate);
    m_dsp.input_coeff = lowpass_coefficient(millibels_to_gain((float)(s.lRoomHF > 0 ? 0 : s.lRoomHF)), cw);
    float reflections_delay = s.flReflectionsDelay < 0.0f ? 0.0f : s.flReflectionsDelay > 0.3f ? 0.3f : s.flReflectionsDelay;
    float reverb_delay = s.flReverbDelay < 0.0f ? 0.0f : s.flReverbDelay > 0.1f ? 0.1f : s.flReverbDelay;
    for (DWORD i = 0; i < 4; i++)
        m_dsp.tap_delay[i] = (unsigned int)((reflections_delay + k_reverb_tap_ms[i] * 0.001f) * rate) + 1u;
    m_dsp.late_delay = (unsigned int)((reflections_delay + reverb_delay) * rate) + 1u;
    float density = (s.flDensity < 0.0f ? 0.0f : s.flDensity > 100.0f ? 100.0f : s.flDensity) / 100.0f;
    float diffusion = (s.flDiffusion < 0.0f ? 0.0f : s.flDiffusion > 100.0f ? 100.0f : s.flDiffusion) / 100.0f;
    float size = (0.7f + 0.3f * density) * rate / 44100.0f;
    float decay = s.flDecayTime < 0.1f ? 0.1f : s.flDecayTime > 20.0f ? 20.0f : s.flDecayTime;
    float hf_ratio = s.flDecayHFRatio < 0.1f ? 0.1f : s.flDecayHFRatio > 2.0f ? 2.0f : s.flDecayHFRatio;
    for (DWORD i = 0; i < k_reverb_combs; i++) {
        DWORD length = (DWORD)(k_reverb_comb_lengths[i] * size);
        m_dsp.comb_length[i] = length < 16 ? 16 : length > k_reverb_comb_size ? k_reverb_comb_size : length;
        float seconds = (float)m_dsp.comb_length[i] / rate;
        float g = powf(10.0f, -3.0f * seconds / decay);
        float g_hf = powf(10.0f, -3.0f * seconds / (decay * hf_ratio));
        m_dsp.comb_feedback[i] = g;
        m_dsp.comb_damping[i] = lowpass_coefficient(g_hf < g ? g_hf / g : 1.0f, cw);
        // unit energy from each comb, eight of them summed
        m_dsp.comb_input[i] = sqrtf(1.0f - g * g) * 0.35355339f;
    }
    for (DWORD i = 0; i < k_reverb_allpasses; i++) {
        DWORD length = (DWORD)(k_reverb_allpass_lengths[i] * size);
        m_dsp.allpass_length[i] = length < 8 ? 8 : length > k_reverb_allpass_size ? k_reverb_allpass_size : length;
    }
    m_dsp.allpass_feedback = 0.15f + 0.55f * diffusion;
    m_changed = false;
}

HRESULT c_port_reverb::Process(IXAudioFrameBuffer *input, IXAudioFrameBuffer *output)
{
    if (input == 0 || output != 0)
        return E_INVALIDARG;
    XAUDIOFRAMEBUFDATA data;
    if (FAILED(XAudioFrameBuffer_GetProcessingData(input, &data)))
        return E_INVALIDARG;
    if (m_changed)
        update();
    xaudio_reverb_process(&m_dsp, data.pSampleBuffer, data.Format.ChannelCount);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE reverb_query_size(LPCXAUDIOFXINIT init, LPDWORD size)
{
    if (init == 0 || size == 0)
        return E_INVALIDARG;
    *size = sizeof(c_port_reverb);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE reverb_create(LPCXAUDIOFXINIT init, IXAudioBatchAllocator *allocator, IXAudioEffect **effect)
{
    if (init == 0 || allocator == 0 || effect == 0)
        return E_INVALIDARG;
    void *memory = allocator->Alloc(sizeof(c_port_reverb));
    if (memory == 0)
        return E_OUTOFMEMORY;
    *effect = new (memory) c_port_reverb(init->pContext);
    return S_OK;
}

const XAUDIOFXTABLEENTRY k_builtin_effects[] = {{XAUDIOFXID_REVERB, reverb_query_size, reverb_create}};

// ---- effects ----------------------------------------------------------------------------------------------------

// The allocator an effect's create function takes its memory from: one block owned by the voice.
class c_batch_allocator : public IXAudioBatchAllocator
{
public:
    c_batch_allocator(BYTE *memory, DWORD size) : m_memory(memory), m_size(size), m_used(0) {}
    DWORD STDMETHODCALLTYPE AddRef() { return 1; }
    DWORD STDMETHODCALLTYPE Release() { return 1; }
    void STDMETHODCALLTYPE GrowHeap(DWORD) {}
    HRESULT STDMETHODCALLTYPE CreateHeap(DWORD) { return S_OK; }
    DWORD STDMETHODCALLTYPE GetFreeHeapSize() { return m_size - m_used; }
    LPVOID STDMETHODCALLTYPE Alloc(DWORD bytes)
    {
        DWORD at = (m_used + 15) & ~15u;
        if (at + bytes > m_size)
            return 0;
        m_used = at + bytes;
        return m_memory + at;
    }

private:
    BYTE *m_memory;
    DWORD m_size, m_used;
};

void create_effects(s_voice *voice, LPCXAUDIOVOICEFXCHAIN chain)
{
    if (chain == 0)
        return;
    for (DWORD i = 0; i < chain->EffectCount && voice->effect_count < k_max_effects; i++) {
        LPCXAUDIOFXINIT init = chain->papEffects != 0 ? chain->papEffects[i] : 0;
        s_effect &slot = voice->effects[voice->effect_count++];
        slot.effect = 0;
        slot.enabled = true;
        if (init == 0)
            continue;
        const s_effect_type &type = g_effect_types[init->EffectId];
        if (type.create == 0)
            continue; // not registered: the slot keeps its index and does nothing
        DWORD size = 0;
        if (type.query_size == 0 || FAILED(type.query_size(init, &size)))
            size = 0;
        DWORD capacity = size + 1024; // the query size, alignment and room for small extra allocations
        slot.memory = allocate(capacity);
        if (slot.memory == 0)
            continue;
        c_batch_allocator allocator((BYTE *)(((uintptr_t)slot.memory + 15) & ~(uintptr_t)15), capacity - 16);
        IXAudioEffect *effect = 0;
        if (FAILED(type.create(init, &allocator, &effect)) || effect == 0) {
            release(slot.memory);
            slot.memory = 0;
            continue;
        }
        XAUDIOFXINFO info = {0, 0};
        bool ok = SUCCEEDED(effect->GetInfo(&info));
        slot.is_inplace = ok && (info.DataFlow & XAUDIODATAFLOW_INPLACE) != 0;
        slot.runs = ok && (slot.is_inplace || (info.DataFlow & XAUDIODATAFLOW_MASK) == XAUDIODATAFLOW_INPUT);
        slot.is_builtin = (type.create == reverb_create);
        slot.effect = effect;
    }
}

bool run_effects_buf(s_voice *voice, float *sample_buffer, s_ftz_state &ftz)
{
    if (voice->effect_count == 0)
        return false;
    s_frame_buffer buffer;
    buffer.data.Format.UnionValue = 0;
    buffer.data.Format.SampleType = XAUDIOSAMPLETYPE_FLOAT;
    buffer.data.Format.ChannelCount = (XAUDIOCHANNEL)voice->channels;
    buffer.data.Format.SampleRate = k_frame_rate;
    buffer.data.pSampleBuffer = sample_buffer;
    bool ran_inplace = false;
    for (DWORD i = 0; i < voice->effect_count; i++) {
        s_effect &slot = voice->effects[i];
        if (slot.effect != 0 && slot.enabled && slot.runs) {
            if (slot.is_builtin)
                ftz.enter();
            else
                ftz.leave();
            slot.effect->Process((IXAudioFrameBuffer *)&buffer, 0);
            if (voice->magic != k_voice_magic)
                break;
            if (slot.is_inplace)
                ran_inplace = true;
        }
    }
    return ran_inplace;
}

void destroy_effects(s_voice *voice)
{
    for (DWORD i = 0; i < voice->effect_count; i++) {
        if (voice->effects[i].effect != 0)
            voice->effects[i].effect->Release();
        release(voice->effects[i].memory);
    }
    voice->effect_count = 0;
}

// ---- routing ------------------------------------------------------------------------------------------------------

void active_source_add(s_voice *voice)
{
    if (voice->in_active_list)
        return;
    voice->in_active_list = true;
    voice->active_prev = 0;
    voice->active_next = g_active_src_head;
    if (g_active_src_head != 0)
        g_active_src_head->active_prev = voice;
    g_active_src_head = voice;
    g_active_src_count++;
}

void active_source_remove(s_voice *voice)
{
    if (!voice->in_active_list)
        return;
    voice->in_active_list = false;
    if (voice->active_prev != 0)
        voice->active_prev->active_next = voice->active_next;
    else
        g_active_src_head = voice->active_next;
    if (voice->active_next != 0)
        voice->active_next->active_prev = voice->active_prev;
    voice->active_prev = 0;
    voice->active_next = 0;
    if (g_active_src_count > 0)
        g_active_src_count--;
}

void submix_insert_sorted(s_voice *voice)
{
    // Ascending stage order; newer submixes of the same stage go first to match g_voices LIFO order.
    s_voice **link = &g_submix_head;
    while (*link != 0 && (*link)->stage < voice->stage)
        link = &(*link)->active_next;
    voice->active_next = *link;
    *link = voice;
    g_submix_count++;
}

void submix_remove(s_voice *voice)
{
    for (s_voice **link = &g_submix_head; *link != 0; link = &(*link)->active_next) {
        if (*link == voice) {
            *link = voice->active_next;
            voice->active_next = 0;
            if (g_submix_count > 0)
                g_submix_count--;
            return;
        }
    }
}

bool ensure_route_capacity(s_voice *voice, DWORD needed)
{
    if (needed <= voice->routes_capacity)
        return true;
    s_route_entry *buf = (s_route_entry *)allocate(needed * (DWORD)sizeof(s_route_entry));
    if (buf == 0)
        return false;
    if (voice->routes != 0 && voice->routes != voice->inline_routes) {
        s_retired_block *rb = (s_retired_block *)allocate((DWORD)sizeof(s_retired_block));
        if (rb != 0) {
            rb->memory = voice->routes;
            rb->next = voice->retired_routes;
            voice->retired_routes = rb;
        }
    }
    voice->routes = buf;
    voice->routes_capacity = needed;
    return true;
}

inline bool is_finite_f32(float x)
{
    unsigned int bits;
    memcpy(&bits, &x, sizeof(bits));
    return (bits & 0x7f800000u) != 0x7f800000u;
}

inline bool can_fold_vol(float v)
{
    unsigned int bits;
    memcpy(&bits, &v, sizeof(bits));
    // Finite and |v| <= 1.0f: keeps Halo 3's fast path (<= 0 dB) while matching reference rounding for large/nonfinite gains.
    return (bits & 0x7fffffffu) <= 0x3f800000u;
}

// Match the reference's 256 ordered double additions when the fast endpoint lands near an integer
// (e.g. pitch jumps whose rounding decides FIFO reset or the next frame's `need`).
inline double advance_position(double position, double step)
{
    const double span = (double)k_frame_samples * step;
    const double fast = position + span;
    if (span > 0.0 && span < 4503599627370496.0 && fast < 4503599627370496.0 &&
        span != (double)(unsigned long long)span) {
        const double nearest = (double)(unsigned long long)(fast + 0.5);
        double dist = fast - nearest;
        if (dist < 0.0)
            dist = -dist;
        if (__builtin_expect(dist < 1.0e-9, 0)) {
            double p = position;
            for (DWORD j = 0; j < k_frame_samples; j++)
                p += step;
            return p;
        }
    }
    return fast;
}

void set_outputs(s_voice *voice, LPCXAUDIOVOICEOUTPUT output)
{
    LONG g = __atomic_load_n(&voice->routes_gen, __ATOMIC_ACQUIRE);
    voice->output_count = 0;
    DWORD rmask = 0;
    if (output == 0 || output->paEntries == 0) {
        // no outputs given: the mastering voice, channel for channel (mono to the front pair)
        DWORD r = voice->output_count++;
        s_route_head &rh = voice->route_heads[r];
        s_route_entry *entries = voice->routes;
        rh.destination = g_master;
        rh.offset = 0;
        rh.count = 0;
        unsigned long long emask = 0;
        if (voice->channels == 1) {
            s_route_entry left = {0, 0, 0.70710678f, 0.70710678f}, right = {0, 1, 0.70710678f, 0.70710678f};
            entries[rh.count++] = left;
            entries[rh.count++] = right;
            emask = 3ull;
        } else {
            for (DWORD c = 0; c < voice->channels && c < k_master_channels; c++) {
                s_route_entry entry = {(BYTE)c, (BYTE)c, 1.0f, 1.0f};
                entries[rh.count++] = entry;
                emask |= 1ull << c;
            }
        }
        rh.nonzero_mask = emask;
        if (emask != 0)
            rmask |= 1u << r;
        voice->active_routes_mask = rmask;
        voice->has_nonfinite_routes = false;
        voice->seen_routes_gen = g;
        return;
    }
    DWORD total_entries = 0;
    for (DWORD i = 0; i < output->EntryCount && i < k_max_outputs; i++) {
        const XAUDIOVOICEOUTPUTENTRY &entry = output->paEntries[i];
        if (entry.pChannelMap != 0 && entry.pChannelMap->paEntries != 0) {
            DWORD n = entry.pChannelMap->EntryCount;
            if (n > k_max_map_entries)
                n = k_max_map_entries;
            total_entries += n;
        }
    }
    if (!ensure_route_capacity(voice, total_entries))
        total_entries = voice->routes_capacity;
    DWORD cursor = 0;
    bool nonfinite = false;
    for (DWORD i = 0; i < output->EntryCount && voice->output_count < k_max_outputs; i++) {
        const XAUDIOVOICEOUTPUTENTRY &entry = output->paEntries[i];
        DWORD r = voice->output_count++;
        s_route_head &rh = voice->route_heads[r];
        s_voice *destination = entry.pDestVoice != 0 ? voice_of(entry.pDestVoice) : g_master;
        rh.destination = destination;
        rh.offset = (WORD)cursor;
        rh.count = 0;
        s_route_entry *entries = voice->routes + cursor;
        unsigned long long emask = 0;
        if (entry.pChannelMap != 0 && entry.pChannelMap->paEntries != 0) {
            for (DWORD k = 0; k < entry.pChannelMap->EntryCount && k < k_max_map_entries && cursor < total_entries; k++) {
                const XAUDIOCHANNELMAPENTRY &map = entry.pChannelMap->paEntries[k];
                s_route_entry routed = {map.InputChannel, map.OutputChannel, map.Volume, map.Volume};
                entries[rh.count++] = routed;
                cursor++;
                if (map.Volume != 0.0f)
                    emask |= 1ull << k;
                if (!is_finite_f32(map.Volume))
                    nonfinite = true;
            }
        }
        rh.nonzero_mask = emask;
        if (emask != 0)
            rmask |= 1u << r;
    }
    voice->active_routes_mask = rmask;
    voice->has_nonfinite_routes = nonfinite;
    voice->seen_routes_gen = g;
}

// HALO3_AUDIO_TRACE: what one channel-map entry of output `r` delivers this frame (volume ramping from -> to).
void trace_entry(s_voice *voice, DWORD r, float from, float to, const float *in)
{
    if (from == 0.0f && to == 0.0f)
        return;
    float step = (to - from) / (float)k_frame_samples, peak = voice->trace_out_peak[r];
    double energy = 0.0;
    for (DWORD i = 0; i < k_frame_samples; i++) {
        float v = (from + step * (float)(i + 1)) * in[i];
        float a = v < 0.0f ? -v : v;
        if (a > peak)
            peak = a;
        energy += (double)v * v;
    }
    voice->trace_out_peak[r] = peak;
    voice->trace_out_energy[r] += energy;
}

// HALO3_AUDIO_TRACE: the frame a voice rendered (its own mix, after its volume and effects) and its output volumes.
void trace_frame_buf(s_voice *voice, const float *buf)
{
    float peak = voice->trace_peak;
    double energy = 0.0;
    for (DWORD i = 0; i < voice->channels * k_frame_samples; i++) {
        float v = buf[i], a = v < 0.0f ? -v : v;
        if (a > peak)
            peak = a;
        energy += (double)v * v;
    }
    voice->trace_peak = peak;
    voice->trace_energy += energy;
    voice->trace_frames++;
    if (voice->volume > voice->trace_max_volume)
        voice->trace_max_volume = voice->volume;
    for (DWORD r = 0; r < voice->output_count; r++) {
        float sum = 0.0f;
        const s_route_entry *entries = voice->routes + voice->route_heads[r].offset;
        for (DWORD k = 0; k < voice->route_heads[r].count; k++)
            sum += entries[k].volume;
        if (sum > voice->trace_out_gain[r])
            voice->trace_out_gain[r] = sum;
    }
}

void trace_frame(s_voice *voice) { trace_frame_buf(voice, voice->mix); }

void trace_start(s_voice *voice)
{
    trace_reset(voice);
    s_trace_line line;
    line.add("audio: start ");
    line.add_unsigned(trace_time_ms());
    line.field("v", voice->trace_id);
    line.field("src", (LONG)(LONG)(size_t)voice->context);
    line.add(voice->format.SampleType == XAUDIOSAMPLETYPE_XMA ? " fmt=xma" : " fmt=pcm");
    line.field("ch", voice->channels);
    line.field("rate", voice->rate);
    if (voice->packet_count != 0) {
        const s_packet &packet = voice->packets[voice->packet_head];
        line.field("samples", packet.end - packet.position);
        line.field("loops", packet.loops_left == XAUDIOLOOPCOUNT_INFINITE ? -1 : (LONG)packet.loops_left);
    }
    line.field("queued", voice->packet_count);
    line.field_db("vol", voice->volume);
    line.emit();
}

void trace_end(s_voice *voice, const char *how)
{
    s_trace_line line;
    line.add("audio: end ");
    line.add_unsigned(trace_time_ms());
    line.field("v", voice->trace_id);
    line.field("src", (LONG)(LONG)(size_t)voice->context);
    line.field("ms", (LONG)(voice->trace_frames * 16 / 3));
    double samples = (double)voice->trace_frames * k_frame_samples;
    line.field_db("peak", voice->trace_peak);
    line.field_db("rms", samples > 0.0 ? sqrt(voice->trace_energy / (samples * voice->channels)) : 0.0);
    line.field_db("maxvol", voice->trace_max_volume);
    for (DWORD r = 0; r < voice->output_count; r++) {
        if (voice->trace_out_peak[r] == 0.0f && voice->trace_out_gain[r] == 0.0f)
            continue;
        line.add(" o");
        line.add_unsigned(r);
        line.add("=");
        line.add_db(voice->trace_out_peak[r]);
        line.add("/");
        line.add_db(samples > 0.0 ? sqrt(voice->trace_out_energy[r] / samples) : 0.0);
        line.add("/");
        line.add_db(voice->trace_out_gain[r]);
    }
    line.add(" how=");
    line.add(how);
    line.emit();
}

// HALO3_AUDIO_TRACE: once a second, every submix voice's level (and the master's, v=0).
void trace_buses()
{
    for (s_voice *voice = g_voices; ; voice = voice->next) {
        if (voice == 0)
            voice = g_master;
        if (voice->type != k_voice_source && voice->trace_frames != 0) {
            s_trace_line line;
            line.add("audio: bus ");
            line.add_unsigned(trace_time_ms());
            line.field("v", voice == g_master ? 0 : voice->trace_id);
            line.field("stage", voice == g_master ? -1 : (LONG)voice->stage);
            line.field("ch", voice->channels);
            line.field("fx", voice->effect_count);
            double samples = (double)voice->trace_frames * k_frame_samples * voice->channels;
            line.field_db("peak", voice->trace_peak);
            line.field_db("rms", sqrt(voice->trace_energy / samples));
            line.emit();
        }
        if (voice->type != k_voice_source)
            trace_reset(voice);
        if (voice == g_master)
            break;
    }
}

// Rebuilds engine-owned active_routes_mask / nonzero_mask over the voice's contiguous packed route entries.
void refresh_voice_routes(s_voice *voice, LONG new_gen)
{
    voice->seen_routes_gen = new_gen;
    DWORD rmask = 0;
    bool nonfinite = false;
    const s_route_entry *base = voice->routes;
    for (DWORD r = 0; r < voice->output_count; r++) {
        s_route_head &rh = voice->route_heads[r];
        const s_route_entry *entries = base + rh.offset;
        unsigned long long emask = 0;
        const DWORD cnt = rh.count;
        for (DWORD k = 0; k < cnt; k++) {
            const float v = entries[k].volume;
            const float a = entries[k].applied;
            if (v != 0.0f || a != 0.0f)
                emask |= 1ull << k;
            if (!is_finite_f32(v) || !is_finite_f32(a))
                nonfinite = true;
        }
        rh.nonzero_mask = emask;
        if (emask != 0)
            rmask |= 1u << r;
    }
    voice->active_routes_mask = rmask;
    voice->has_nonfinite_routes = nonfinite;
}

inline void sync_voice_routes(s_voice *voice)
{
    LONG g = __atomic_load_n(&voice->routes_gen, __ATOMIC_ACQUIRE);
    if (__builtin_expect(g != voice->seen_routes_gen, 0))
        refresh_voice_routes(voice, g);
}

// Settle active route entries without mixing (used when a voice/submix rendered pure silence or starts).
void settle_routes_silent(s_voice *voice)
{
    sync_voice_routes(voice);
    DWORD rmask = voice->active_routes_mask;
    while (rmask != 0) {
        DWORD r = (DWORD)__builtin_ctz(rmask);
        rmask &= rmask - 1;
        s_route_head &rh = voice->route_heads[r];
        s_route_entry *entries = voice->routes + rh.offset;
        unsigned long long emask = rh.nonzero_mask;
        unsigned long long clear_emask = 0;
        while (emask != 0) {
            DWORD k = (DWORD)__builtin_ctzll(emask);
            emask &= emask - 1;
            float to = entries[k].volume;
            if (entries[k].applied == 0.0f && to == 0.0f)
                clear_emask |= 1ull << k;
            else
                entries[k].applied = to;
        }
        if (clear_emask != 0) {
            rh.nonzero_mask &= ~clear_emask;
            if (rh.nonzero_mask == 0)
                voice->active_routes_mask &= ~(1u << r);
        }
    }
}

// The voice starts from silence: no ramp from volumes it had before.
void settle_volumes(s_voice *voice)
{
    voice->applied_volume = voice->volume;
    settle_routes_silent(voice);
}

// ---- packets ------------------------------------------------------------------------------------------------------

void call_packet_callback(s_voice *voice, LPFNXAUDIOVOICEPACKETCALLBACK callback, void *packet_context,
    XAUDIOPACKETSTATUS status, s_ftz_state *ftz = 0)
{
    if (callback == 0)
        return;
    if (ftz != 0)
        ftz->leave();
    XAUDIOVOICEPACKETCALLBACK data;
    data.pVoiceContext = voice->context;
    data.pPacketContext = packet_context;
    data.Status = status;
    callback(&data);
}

bool is_xma(const s_voice *voice) { return voice->format.SampleType == XAUDIOSAMPLETYPE_XMA; }

// Samples per channel in the voice's format: PCM from the size, XMA 512 a frame of its (shortest) stream.
DWORD packet_samples(const s_voice *voice, const void *data, DWORD bytes)
{
    if (data == 0)
        return 0;
    if (!is_xma(voice))
        return bytes / (voice->sample_bytes * voice->channels);
    DWORD frames = 0xffffffffu;
    for (DWORD s = 0; s < voice->stream_count; s++) {
        xma_cursor cursor;
        xma_cursor_init(&cursor, data, bytes, s);
        DWORD count = 0;
        while (xma_cursor_skip_frame(&cursor) != 0)
            count++;
        if (count < frames)
            frames = count;
    }
    return frames == 0xffffffffu ? 0 : frames * XMA_SAMPLES_PER_FRAME;
}

// The sample where the XMA frame starting at an absolute bit offset of stream 0 begins, or `fallback`.
DWORD xma_frame_sample(const s_voice *voice, const void *data, DWORD bytes, DWORD bit_offset, DWORD fallback)
{
    xma_cursor cursor;
    xma_cursor_init(&cursor, data, bytes, 0);
    for (DWORD frame = 0; !cursor.done; frame++) {
        DWORD at = xma_cursor_tell_bits(&cursor);
        if (at == bit_offset)
            return frame * XMA_SAMPLES_PER_FRAME;
        if (at > bit_offset || xma_cursor_skip_frame(&cursor) == 0)
            break;
    }
    (void)voice;
    return fallback;
}

HRESULT queue_packet(s_voice *voice, const s_packet &packet, XAUDIOSUBMITPACKET flags)
{
    if (voice->packet_count >= voice->max_packets)
        return E_FAIL; // the queue holds MaxPacketCount packets
    voice->packets[(voice->packet_head + voice->packet_count) % voice->packet_capacity] = packet;
    voice->packet_count++;
    voice->state &= ~XAUDIOSOURCESTATE_STARVED;
    if (flags & XAUDIOSUBMITPACKET_DISCONTINUITY)
        voice->state |= XAUDIOSOURCESTATE_DISCONTINUITY;
    return S_OK;
}

void reset_fifo(s_voice *voice)
{
    ++voice->fifo_generation;
    const DWORD stride = voice->fifo_capacity;
    for (DWORD c = 0; c < voice->channels; c++)
        voice->fifo[c * stride] = 0.0f;
    voice->fifo_frames = 1;
    voice->fifo_clean_from = 1;
    voice->position = 1.0;
}

void free_voice(s_voice *voice);

// Flush only the packets present on entry. Callbacks run under the recursive API
// lock and may refill, seek, flush again or drop the last reference.
void flush_packets(s_voice *voice)
{
    void *contexts[k_max_packets];
    const DWORD count = voice->packet_count;
    if (voice->on_complete) {
        for (DWORD i = 0; i < count; ++i)
            contexts[i] = voice->packets[(voice->packet_head + i) % voice->packet_capacity].context;
    }
    voice->packet_head = (voice->packet_head + count) % voice->packet_capacity;
    voice->packet_count = 0;
    reset_fifo(voice);
    for (DWORD s = 0; s < voice->stream_count; s++) {
        // whatever comes next starts its data over
        voice->streams[s].carried_data = 0;
        voice->streams[s].carried_bytes = 0;
    }
    voice->state &= ~(XAUDIOSOURCESTATE_DISCONTINUITY | XAUDIOSOURCESTATE_STARVED);
    if (voice->on_complete && count) {
        const bool nested = voice->flushing;
        voice->flushing = true;
        for (DWORD i = 0; i < count && voice->magic == k_voice_magic; ++i)
            call_packet_callback(voice, voice->on_complete, contexts[i], XAUDIOPACKETSTATUS_FLUSHED);
        voice->flushing = nested;
        if (!nested && !g_frame_active && voice->magic != k_voice_magic)
            free_voice(voice);
    }
}

// PCM samples [from, from + count) of a packet, written into planar voice->fifo at frame `dst_frame`.
void read_pcm(const s_voice *voice, const s_packet &packet, DWORD from, DWORD count, DWORD dst_frame)
{
    const DWORD channels = voice->channels, stride = voice->fifo_capacity;
    const DWORD first = from * channels;
    switch (voice->format.SampleType) {
    case XAUDIOSAMPLETYPE_FLOAT:
        if (channels == 1) {
            memcpy(voice->fifo + dst_frame, (const float *)packet.data + first, count * sizeof(float));
        } else {
            const float *in = (const float *)packet.data + first;
            for (DWORD i = 0; i < count; i++)
                for (DWORD c = 0; c < channels; c++)
                    voice->fifo[c * stride + dst_frame + i] = in[i * channels + c];
        }
        break;
    case XAUDIOSAMPLETYPE_8BITPCM: {
        const BYTE *in = packet.data + first;
        for (DWORD i = 0; i < count; i++)
            for (DWORD c = 0; c < channels; c++)
                voice->fifo[c * stride + dst_frame + i] = ((float)in[i * channels + c] - 128.0f) * (1.0f / 128.0f);
        break;
    }
    default: {
        const SHORT *in = (const SHORT *)packet.data + first;
        if (channels == 1) {
            xaudio_pcm16_mono_to_float(voice->fifo + dst_frame, in, count);
        } else {
            for (DWORD i = 0; i < count; i++)
                for (DWORD c = 0; c < channels; c++)
                    voice->fifo[c * stride + dst_frame + i] = (float)in[i * channels + c] * (1.0f / 32768.0f);
        }
        break;
    }
    }
}

// The stream's data from the start of a buffer, the decoder cleared.
void xma_start(s_xma_stream &stream, const s_packet &packet, DWORD index)
{
    xma_decoder_reset(stream.decoder);
    xma_cursor_init(&stream.cursor, packet.data, packet.bytes, index);
    stream.next_frame = 0;
    stream.decoded_frame = -1;
    stream.ended = false;
    stream.carried_data = 0;
    stream.carried_bytes = 0;
}

// Decodes frames of one stream until frame `frame` of `packet` is in its samples[]. `next` is the buffer queued
// after it when the decoder may go on into that one at the end of this one's data (see s_xma_stream), else 0.
void xma_reach(s_xma_stream &stream, const s_packet &packet, const s_packet *next, DWORD index, long frame)
{
    if (stream.decoded_frame == frame)
        return;
    if (frame < stream.decoded_frame || stream.next_frame > frame || stream.carried_data != 0)
        xma_start(stream, packet, index); // back (a loop, a new position): start the data over
    if (frame - 1 > stream.next_frame && !stream.ended) {
        // far ahead: step over the frames before the one ahead of `frame` (it rebuilds the overlap)
        xma_decoder_reset(stream.decoder);
        while (stream.next_frame < frame - 1 && xma_cursor_skip_frame(&stream.cursor) != 0)
            stream.next_frame++;
        if (stream.next_frame < frame - 1)
            stream.ended = true;
    }
    while (stream.decoded_frame < frame) {
        if (stream.ended) {
            memset(stream.samples, 0, (size_t)stream.channels * XMA_SAMPLES_PER_FRAME * sizeof(float));
        } else {
            unsigned bits = xma_cursor_next_frame(&stream.cursor, g_xma_frame_bits);
            if (bits == 0 && next != 0) {
                // the data ends and the next buffer is queued: on into its first frame
                xma_cursor_init(&stream.cursor, next->data, next->bytes, index);
                bits = xma_cursor_next_frame(&stream.cursor, g_xma_frame_bits);
                if (bits != 0) {
                    stream.carried_data = next->data;
                    stream.carried_bytes = next->bytes;
                }
            }
            if (bits == 0) {
                xma_decoder_flush(stream.decoder, stream.samples); // the last frame's overlap tail
                stream.ended = true;
            } else {
                xma_decoder_decode_frame(stream.decoder, g_xma_frame_bits, bits, stream.samples);
            }
            if (stream.carried_data != 0) {
                // the frame decoded is the next buffer's frame 0; past it this buffer has only silence left
                stream.decoded_frame = stream.next_frame;
                stream.next_frame++;
                stream.ended = true;
                return;
            }
        }
        stream.decoded_frame = stream.next_frame;
        stream.next_frame++;
    }
}

// XMA samples [from, from + count) of the voice's current packet, copied directly into planar voice->fifo.
void read_xma(s_voice *voice, const s_packet &packet, DWORD from, DWORD count, DWORD dst_frame)
{
    const DWORD stride = voice->fifo_capacity;
    // the next buffer continues this one once this one has no loops left to play
    const s_packet *next = packet.loops_left == 0 && voice->packet_count > 1
                               ? &voice->packets[(voice->packet_head + 1) % voice->packet_capacity]
                               : 0;
    for (DWORD s = 0; s < voice->stream_count; s++) {
        s_xma_stream &stream = voice->streams[s];
        DWORD done = 0;
        while (done < count) {
            DWORD decoder_sample = from + done + XMA_DECODER_DELAY;
            long frame = (long)(decoder_sample / XMA_SAMPLES_PER_FRAME);
            DWORD offset = decoder_sample % XMA_SAMPLES_PER_FRAME;
            DWORD run = XMA_SAMPLES_PER_FRAME - offset;
            if (run > count - done)
                run = count - done;
            xma_reach(stream, packet, next, s, frame);
            for (DWORD c = 0; c < stream.channels; c++) {
                const float *in = stream.samples + c * XMA_SAMPLES_PER_FRAME + offset;
                float *o = voice->fifo + (stream.first_channel + c) * stride + dst_frame + done;
                memcpy(o, in, run * sizeof(float));
            }
            done += run;
        }
    }
}

void prepare_packet(s_voice *voice, s_packet &packet)
{
    packet.prepared = true;
    if (!is_xma(voice))
        return;
    for (DWORD s = 0; s < voice->stream_count; s++) {
        s_xma_stream &stream = voice->streams[s];
        if (stream.carried_data == packet.data && stream.carried_bytes == packet.bytes && packet.data != 0) {
            // the decoder went on into this buffer at the end of the last one: its frame 0 is decoded
            stream.decoded_frame = 0;
            stream.next_frame = 1;
            stream.ended = false;
            stream.carried_data = 0;
            stream.carried_bytes = 0;
        } else {
            xma_start(stream, packet, s);
        }
    }
}

bool in_loop(const s_packet &packet)
{
    return packet.loops_left != 0 && packet.loop_end > packet.loop_begin && packet.position <= packet.loop_end;
}

// A callback needs a packet or loop boundary, and pull only consumes a boundary
// if it still needs samples. Avoid breaking a batch for every streaming voice.
bool may_callback(const s_voice *voice, DWORD count)
{
    if ((!voice->on_complete && !voice->on_loop) || !voice->packet_count)
        return false;
    const s_packet &packet = voice->packets[voice->packet_head];
    const DWORD limit = in_loop(packet) ? packet.loop_end : packet.end;
    return packet.position >= limit || limit - packet.position < count;
}

// Under the API lock: reads up to `count` frames from the voice's packets into planar voice->fifo at `dst_frame`,
// running the completion and loop callbacks as packets are used up or loop. Returns the frames read.
DWORD pull(s_voice *voice, DWORD dst_frame, DWORD count, s_ftz_state &ftz)
{
    const bool xma1 = is_xma(voice) && voice->stream_count == 1;
    if (!xma1)
        voice->fifo_clean_from = 0xffffffffu;
    DWORD produced = 0;
    DWORD boundaries = 0;
    while (produced < count && voice->packet_count != 0) {
        s_packet &packet = voice->packets[voice->packet_head];
        if (!packet.prepared) {
            prepare_packet(voice, packet);
            if (xma1)
                voice->fifo_clean_from = dst_frame + produced;
        }
        // in the loop region (or at its end) with loops left: play to the loop end, then jump back
        bool looping = in_loop(packet);
        DWORD limit = looping ? packet.loop_end : packet.end;
        if (packet.position >= limit) {
            // A callback can keep replacing empty packets. After a full queue
            // without one sample, let this frame finish and retry next frame.
            if (++boundaries > k_max_packets)
                break;
            const DWORD generation = voice->fifo_generation;
            if (looping) {
                if (packet.loops_left != XAUDIOLOOPCOUNT_INFINITE)
                    packet.loops_left--;
                packet.position = packet.loop_begin;
                if (xma1)
                    voice->fifo_clean_from = dst_frame + produced;
                call_packet_callback(voice, voice->on_loop, packet.context, XAUDIOPACKETSTATUS_SUCCESS, &ftz);
            } else {
                void *context = packet.context;
                voice->packet_head = (voice->packet_head + 1) % voice->packet_capacity;
                voice->packet_count--;
                if (xma1)
                    voice->fifo_clean_from = dst_frame + produced;
                call_packet_callback(voice, voice->on_complete, context, XAUDIOPACKETSTATUS_SUCCESS, &ftz);
            }
            // The frame pins the voice allocation, not the caller's packet data.
            if (voice->magic != k_voice_magic || voice->fifo_generation != generation)
                return 0;
            if (!(voice->state & XAUDIOSOURCESTATE_STARTED))
                break;
            continue;
        }
        boundaries = 0;
        DWORD take = limit - packet.position;
        if (take > count - produced)
            take = count - produced;
        ftz.enter();
        if (is_xma(voice))
            read_xma(voice, packet, packet.position, take, dst_frame + produced);
        else
            read_pcm(voice, packet, packet.position, take, dst_frame + produced);
        packet.position += take;
        produced += take;
        voice->stream_position += take;
    }
    if (produced < count || voice->packet_count == 0 || !voice->packets[voice->packet_head].prepared)
        voice->fifo_clean_from = 0xffffffffu;
    return produced;
}

// ---- source voices ------------------------------------------------------------------------------------------------

// Drop what was played from planar FIFO, keeping the frame before the new read position.
void advance_fifo(s_voice *voice, double new_position, DWORD real)
{
    DWORD advance = (DWORD)new_position - 1;
    if (advance >= real) {
        reset_fifo(voice);
        return;
    }
    if (advance > 0) {
        const DWORD keep = real - advance;
        const DWORD stride = voice->fifo_capacity;
        for (DWORD c = 0; c < voice->channels; c++) {
            float *ch = voice->fifo + c * stride;
            if (keep <= 4) {
                for (DWORD k = 0; k < keep; k++)
                    ch[k] = ch[advance + k];
            } else {
                memmove(ch, ch + advance, keep * sizeof(float));
            }
        }
        voice->fifo_frames = keep;
        voice->position = new_position - (double)advance;
        if (voice->fifo_clean_from != 0xffffffffu)
            voice->fifo_clean_from = voice->fifo_clean_from > advance ? voice->fifo_clean_from - advance : 0;
    } else {
        voice->position = new_position;
    }
}

// Retain only the 2-4 tail samples from a direct-stream source into voice->fifo for the next frame.
void advance_fifo_from(s_voice *voice, const float *src, DWORD src_stride, double new_position, DWORD real)
{
    DWORD advance = (DWORD)new_position - 1;
    if (advance >= real) {
        reset_fifo(voice);
        return;
    }
    const DWORD keep = real - advance;
    const DWORD stride = voice->fifo_capacity;
    for (DWORD c = 0; c < voice->channels; c++) {
        const float *s = src + c * src_stride + advance;
        float *ch = voice->fifo + c * stride;
        if (keep <= 4) {
            for (DWORD k = 0; k < keep; k++)
                ch[k] = s[k];
        } else {
            memcpy(ch, s, keep * sizeof(float));
        }
    }
    voice->fifo_frames = keep;
    voice->position = new_position - (double)advance;
    voice->fifo_clean_from = 0;
}

// True when the voice has played everything it was given.
bool drained(const s_voice *voice) { return voice->packet_count == 0 && (DWORD)voice->position >= voice->fifo_frames; }

void finish_source_state(s_voice *voice, bool stopping)
{
    // Effects can reenter Stop/Start on this voice. Do not retire a cancelled
    // fade or unlink a fresh start. A new stop still needs its own fade unless
    // the sound has drained here, in which case no future tick can clear it.
    if (voice->magic != k_voice_magic || !(voice->state & XAUDIOSOURCESTATE_STARTED))
        return;
    if (stopping && (voice->state & XAUDIOSOURCESTATE_STOPPING)) {
        voice->state &= ~(XAUDIOSOURCESTATE_STOPPING | XAUDIOSOURCESTATE_STARTED);
        if (voice->on_process == 0)
            active_source_remove(voice);
        if (g_trace)
            trace_end(voice, "stop");
        return;
    }
    if (voice->packet_count == 0) {
        if (voice->state & XAUDIOSOURCESTATE_DISCONTINUITY) {
            if (drained(voice)) {
                voice->state &= ~(XAUDIOSOURCESTATE_STARTED | XAUDIOSOURCESTATE_STOPPING | XAUDIOSOURCESTATE_DISCONTINUITY);
                if (voice->on_process == 0)
                    active_source_remove(voice);
                if (g_trace)
                    trace_end(voice, "drain");
            }
        } else if (!(voice->state & XAUDIOSOURCESTATE_STOPPING)) {
            voice->state |= XAUDIOSOURCESTATE_STARVED;
        }
    }
}

// ---- the frame ----------------------------------------------------------------------------------------------------

void run_engine_callbacks(XAUDIOENGINECALLBACKTYPE type)
{
    if (__builtin_expect(g_engine_callback_count == 0, 1))
        return;
    for (DWORD i = 0; i < sizeof(g_engine_callbacks) / sizeof(g_engine_callbacks[0]); i++)
        if (g_engine_callbacks[i].callback != 0 && g_engine_callbacks[i].type == type)
            g_engine_callbacks[i].callback(g_engine_callbacks[i].context);
}

void call_process_callback(s_voice *voice, s_ftz_state &ftz)
{
    if (voice->on_process == 0)
        return;
    ftz.leave();
    XAUDIOVOICEPROCESSCALLBACK data;
    data.pVoiceContext = voice->context;
    voice->on_process(&data);
}

// Between two voices of a frame: a game thread waiting for the API lock takes it (process_frame holds it otherwise,
// from engine_thread). Waits for one of them to get in, a fraction of a millisecond at most.
void api_window()
{
    const LONG waiting = g_api_waiting;
    if (waiting <= 0)
        return;
    LeaveCriticalSection(&g_api_lock);
    for (int i = 0; i < 256 && g_api_waiting >= waiting; i++)
        SwitchToThread();
    EnterCriticalSection(&g_api_lock);
}

// Zero any channel of a submix/master that was not written this frame but still holds stale non-zero floats.
void ensure_clean_mix(s_voice *voice)
{
    DWORD stale = voice->mix_nonzero_mask & ~voice->mix_dirty_mask;
    if (stale == 0)
        return;
    for (DWORD c = 0; c < voice->channels; c++) {
        if (stale & (1u << c))
            memset(voice->mix + c * k_frame_samples, 0, k_frame_samples * sizeof(float));
    }
    voice->mix_nonzero_mask &= voice->mix_dirty_mask;
}

const DWORD k_max_batch_dsts = 32;
const DWORD k_max_batch_srcs = 12;
const DWORD k_max_fanout_groups = 4;

struct s_batch_dst {
    s_voice *voice;
    BYTE out_ch;
    DWORD count;
    xaudio_mix_src srcs[k_max_batch_srcs];
};

struct s_fanout_group {
    s_voice *dest;
    DWORD ch_mask;
    DWORD count;
    xaudio_mix_src srcs[k_max_batch_srcs];
};

// Kept static (process_frame is serialized under g_api_lock) to avoid >4 KB stack frames (__chkstk).
s_batch_dst g_batch_dsts[k_max_batch_dsts];
s_fanout_group g_fanout_groups[k_max_fanout_groups];
DWORD g_fanout_count;
float g_mix_dup_tmp[k_frame_samples] __attribute__((aligned(16)));

void flush_one_dst(s_batch_dst &d)
{
    if (d.count == 0)
        return;
    s_voice *dest = d.voice;
    if (__builtin_expect(dest->magic == k_voice_magic && dest->mix != 0, 1)) {
        DWORD oc = d.out_ch;
        int ow = (dest->mix_dirty_mask & (1u << oc)) == 0;
        xaudio_mix_to_channel(dest->mix + oc * k_frame_samples, ow, d.srcs, d.count);
        dest->mix_dirty_mask |= 1u << oc;
        dest->mix_nonzero_mask |= 1u << oc;
    }
    d.count = 0;
}

inline bool batch_srcs_equal(const s_batch_dst &a, const s_batch_dst &b)
{
    if (a.count != b.count || a.srcs[0].in != b.srcs[0].in ||
        a.srcs[0].to != b.srcs[0].to || a.srcs[0].from != b.srcs[0].from)
        return false;
    for (DWORD k = 1; k < a.count; k++) {
        if (a.srcs[k].in != b.srcs[k].in || a.srcs[k].to != b.srcs[k].to ||
            a.srcs[k].from != b.srcs[k].from)
            return false;
    }
    return true;
}

// Flushes dsts[i] and deduplicates any other eligible destinations with identical source lists
// (e.g. dual reverb send buses receiving identical voice inputs and gains).
void flush_dst_dedup(s_batch_dst *dsts, DWORD dst_count, DWORD i, DWORD max_stage)
{
    s_batch_dst &d = dsts[i];
    if (d.count == 0)
        return;
    s_voice *dest = d.voice;
    if (__builtin_expect(dest->magic != k_voice_magic || dest->mix == 0, 0)) {
        d.count = 0;
        return;
    }
    const DWORD oc = d.out_ch;
    const int ow = (dest->mix_dirty_mask & (1u << oc)) == 0;
    if ((ow && d.count >= 2) || (!ow && d.count >= 3)) {
        DWORD first_dup = dst_count;
        for (DWORD k = i + 1; k < dst_count; k++) {
            if (dsts[k].count == d.count && dsts[k].voice->stage <= max_stage &&
                dsts[k].voice->magic == k_voice_magic && dsts[k].voice->mix != 0 &&
                batch_srcs_equal(d, dsts[k])) {
                first_dup = k;
                break;
            }
        }
        if (first_dup < dst_count) {
            float *out_i = dest->mix + oc * k_frame_samples;
            const float *sum_buf;
            if (ow) {
                xaudio_mix_to_channel(out_i, 1, d.srcs, d.count);
                sum_buf = out_i;
            } else {
                xaudio_mix_to_channel(g_mix_dup_tmp, 1, d.srcs, d.count);
                xaudio_add_channel(out_i, g_mix_dup_tmp);
                sum_buf = g_mix_dup_tmp;
            }
            dest->mix_dirty_mask |= 1u << oc;
            dest->mix_nonzero_mask |= 1u << oc;
            for (DWORD k = first_dup; k < dst_count; k++) {
                if (k != first_dup && (dsts[k].count != d.count || dsts[k].voice->stage > max_stage ||
                                       dsts[k].voice->magic != k_voice_magic || dsts[k].voice->mix == 0 ||
                                       !batch_srcs_equal(d, dsts[k])))
                    continue;
                s_voice *dk = dsts[k].voice;
                DWORD ock = dsts[k].out_ch;
                float *out_k = dk->mix + ock * k_frame_samples;
                if ((dk->mix_dirty_mask & (1u << ock)) == 0)
                    memcpy(out_k, sum_buf, k_frame_samples * sizeof(float));
                else
                    xaudio_add_channel(out_k, sum_buf);
                dk->mix_dirty_mask |= 1u << ock;
                dk->mix_nonzero_mask |= 1u << ock;
                dsts[k].count = 0;
            }
            d.count = 0;
            return;
        }
    }
    flush_one_dst(d);
}

void flush_mix_batch(s_batch_dst *dsts, DWORD &dst_count)
{
    for (DWORD i = 0; i < dst_count; i++) {
        flush_dst_dedup(dsts, dst_count, i, 0xffffffffu);
        dsts[i].voice->batch_slot[dsts[i].out_ch] = -1;
    }
    dst_count = 0;
}

void batch_add_route(s_batch_dst *dsts, DWORD &dst_count, s_voice *dest, BYTE out_ch, const float *in,
                     float from, float to, s_ftz_state &ftz);

// Factors multi-channel mono-submix fanouts (e.g. reverb/obstr/occl -> sub_master FL/FR/BL/BR) into a single
// scratch sum in g_batch_buf[f] before expanding to destination channels.
void flush_fanout_upto_stage(s_batch_dst *dsts, DWORD &dst_count, DWORD max_stage, s_ftz_state &ftz)
{
    DWORD keep = 0;
    for (DWORD f = 0; f < g_fanout_count; f++) {
        s_fanout_group &fg = g_fanout_groups[f];
        if (fg.dest->stage <= max_stage) {
            if (fg.dest->magic == k_voice_magic && fg.dest->mix != 0 && fg.count > 0) {
                DWORD mask = fg.ch_mask;
                if (fg.count >= 2) {
                    float *tmp = g_batch_buf[f];
                    xaudio_mix_to_channel(tmp, 1, fg.srcs, fg.count);
                    while (mask != 0) {
                        DWORD oc = (DWORD)__builtin_ctz(mask);
                        mask &= mask - 1;
                        batch_add_route(dsts, dst_count, fg.dest, (BYTE)oc, tmp, 1.0f, 1.0f, ftz);
                    }
                } else {
                    while (mask != 0) {
                        DWORD oc = (DWORD)__builtin_ctz(mask);
                        mask &= mask - 1;
                        batch_add_route(dsts, dst_count, fg.dest, (BYTE)oc,
                                        fg.srcs[0].in, fg.srcs[0].from, fg.srcs[0].to, ftz);
                    }
                }
            }
            fg.count = 0;
        } else {
            if (keep != f)
                g_fanout_groups[keep] = fg;
            keep++;
        }
    }
    g_fanout_count = keep;
}

// Flushes destinations at or below max_stage while keeping higher-stage destinations (e.g. sub_master) buffered
// across stage boundaries so Stage 1 and Stage 2 inputs combine in a single N-to-1 pass.
void flush_mix_batch_upto_stage(s_batch_dst *dsts, DWORD &dst_count, DWORD max_stage, s_ftz_state &ftz)
{
    if (g_fanout_count > 0)
        flush_fanout_upto_stage(dsts, dst_count, max_stage, ftz);
    DWORD keep = 0;
    for (DWORD i = 0; i < dst_count; i++) {
        s_batch_dst &d = dsts[i];
        if (d.voice->stage <= max_stage) {
            flush_dst_dedup(dsts, dst_count, i, max_stage);
            d.voice->batch_slot[d.out_ch] = -1;
        } else {
            if (keep != i) {
                dsts[keep] = d;
                dsts[keep].voice->batch_slot[dsts[keep].out_ch] = (signed char)keep;
            }
            keep++;
        }
    }
    dst_count = keep;
}

void batch_add_route(s_batch_dst *dsts, DWORD &dst_count, s_voice *dest, BYTE out_ch, const float *in,
                     float from, float to, s_ftz_state &ftz)
{
    int slot = dest->batch_slot[out_ch];
    if (slot < 0) {
        if (dst_count == k_max_batch_dsts) {
            ftz.enter();
            flush_mix_batch(dsts, dst_count);
        }
        slot = (int)dst_count++;
        dest->batch_slot[out_ch] = (signed char)slot;
        s_batch_dst &d = dsts[slot];
        d.voice = dest;
        d.out_ch = out_ch;
        d.count = 0;
    }
    s_batch_dst &d = dsts[slot];
    if (d.count == k_max_batch_srcs) {
        ftz.enter();
        flush_one_dst(d);
    }
    DWORD idx = d.count++;
    d.srcs[idx].in = in;
    d.srcs[idx].from = from;
    d.srcs[idx].to = to;
}

// Batches a submix voice's routes into g_batch_dsts so all submixes of the same stage mix into downstream
// submixes (such as sub_master) in a single N-to-1 NEON pass per destination channel.
void batch_route_submix(s_voice *voice, s_batch_dst *dsts, DWORD &dst_count, s_ftz_state &ftz)
{
    sync_voice_routes(voice);
    const bool track_nonfinite = voice->has_nonfinite_routes;
    if (voice->mix_dirty_mask == 0 && !g_trace && !track_nonfinite) {
        settle_routes_silent(voice);
        return;
    }
    if (__builtin_expect(track_nonfinite, 0))
        ensure_clean_mix(voice);
    bool still_nonfinite = false;
    DWORD rmask = voice->active_routes_mask;
    while (rmask != 0) {
        DWORD r = (DWORD)__builtin_ctz(rmask);
        rmask &= rmask - 1;
        s_route_head &rh = voice->route_heads[r];
        s_voice *destination = rh.destination;
        if (destination == 0 || destination->magic != k_voice_magic || destination->mix == 0)
            continue;
        s_route_entry *entries = voice->routes + rh.offset;
        unsigned long long emask = rh.nonzero_mask;
        unsigned long long clear_emask = 0;
        const bool can_batch = (destination->stage > voice->stage);
        if (__builtin_expect(voice->channels == 1 && can_batch && !g_trace && !track_nonfinite &&
                             (voice->mix_dirty_mask & 1u) != 0, 1)) {
            unsigned long long em = emask;
            DWORD ch_mask = 0;
            DWORD active_cnt = 0;
            bool uniform = true;
            float u_from = 0.0f, u_to = 0.0f;
            while (em != 0) {
                DWORD k = (DWORD)__builtin_ctzll(em);
                em &= em - 1;
                const s_route_entry &entry = entries[k];
                if (entry.output >= destination->channels)
                    continue;
                float from = entry.applied, to = entry.volume;
                if (from == 0.0f && to == 0.0f)
                    continue;
                DWORD bit = 1u << entry.output;
                if (ch_mask & bit) {
                    uniform = false;
                    break;
                }
                if (active_cnt == 0) {
                    u_from = from;
                    u_to = to;
                } else if (from != u_from || to != u_to) {
                    uniform = false;
                    break;
                }
                ch_mask |= bit;
                active_cnt++;
            }
            if (uniform && active_cnt >= 2) {
                DWORD slot = k_max_fanout_groups;
                for (DWORD f = 0; f < g_fanout_count; f++) {
                    if (g_fanout_groups[f].dest == destination && g_fanout_groups[f].ch_mask == ch_mask) {
                        slot = f;
                        break;
                    }
                }
                if (slot == k_max_fanout_groups && g_fanout_count < k_max_fanout_groups) {
                    slot = g_fanout_count++;
                    g_fanout_groups[slot].dest = destination;
                    g_fanout_groups[slot].ch_mask = ch_mask;
                    g_fanout_groups[slot].count = 0;
                }
                if (slot < k_max_fanout_groups && g_fanout_groups[slot].count < k_max_batch_srcs) {
                    unsigned long long em2 = emask;
                    while (em2 != 0) {
                        DWORD k = (DWORD)__builtin_ctzll(em2);
                        em2 &= em2 - 1;
                        s_route_entry &entry = entries[k];
                        float to = entry.volume;
                        if (entry.applied == 0.0f && to == 0.0f)
                            clear_emask |= 1ull << k;
                        else
                            entry.applied = to;
                    }
                    if (clear_emask != 0) {
                        rh.nonzero_mask &= ~clear_emask;
                        if (rh.nonzero_mask == 0)
                            voice->active_routes_mask &= ~(1u << r);
                    }
                    s_fanout_group &fg = g_fanout_groups[slot];
                    DWORD idx = fg.count++;
                    fg.srcs[idx].in = voice->mix;
                    fg.srcs[idx].from = u_from;
                    fg.srcs[idx].to = u_to;
                    continue;
                }
            }
        }
        while (emask != 0) {
            DWORD k = (DWORD)__builtin_ctzll(emask);
            emask &= emask - 1;
            s_route_entry &entry = entries[k];
            DWORD input_channel = voice->channels == 1 ? 0u : entry.input;
            float to = entry.volume;
            if (track_nonfinite && !is_finite_f32(to))
                still_nonfinite = true;
            if (input_channel >= voice->channels || entry.output >= destination->channels) {
                entry.applied = to;
                continue;
            }
            float from = entry.applied;
            const float *in = voice->mix + input_channel * k_frame_samples;
            if (g_trace)
                trace_entry(voice, r, from, to, in);
            if (from == 0.0f && to == 0.0f) {
                clear_emask |= 1ull << k;
                continue;
            }
            entry.applied = to;
            if ((voice->mix_dirty_mask & (1u << input_channel)) == 0 && !track_nonfinite)
                continue;
            if (__builtin_expect(can_batch, 1)) {
                batch_add_route(dsts, dst_count, destination, entry.output, in, from, to, ftz);
            } else {
                ftz.enter();
                if (g_fanout_count > 0)
                    flush_fanout_upto_stage(dsts, dst_count, 0xffffffffu, ftz);
                if (dst_count > 0)
                    flush_mix_batch(dsts, dst_count);
                DWORD oc = entry.output;
                xaudio_mix_src src = {in, from, to};
                int ow = (destination->mix_dirty_mask & (1u << oc)) == 0;
                xaudio_mix_to_channel(destination->mix + oc * k_frame_samples, ow, &src, 1u);
                destination->mix_dirty_mask |= 1u << oc;
                destination->mix_nonzero_mask |= 1u << oc;
            }
        }
        if (clear_emask != 0) {
            rh.nonzero_mask &= ~clear_emask;
            if (rh.nonzero_mask == 0)
                voice->active_routes_mask &= ~(1u << r);
        }
    }
    if (__builtin_expect(track_nonfinite && !still_nonfinite, 0))
        voice->has_nonfinite_routes = false;
}

// Grows the per-frame snapshot arrays outside process_frame() so the audio thread never allocates in a frame.
void ensure_frame_capacity(DWORD needed)
{
    if (g_frame_active || needed <= g_frame_capacity)
        return;
    DWORD capacity = g_frame_capacity != 0 ? g_frame_capacity : 256;
    while (capacity < needed)
        capacity *= 2;
    s_voice **voices = (s_voice **)allocate(capacity * (DWORD)sizeof(s_voice *));
    s_voice **submixes = (s_voice **)allocate(capacity * (DWORD)sizeof(s_voice *));
    s_active_source *actives = (s_active_source *)allocate(capacity * (DWORD)sizeof(s_active_source));
    if (voices != 0 && submixes != 0 && actives != 0) {
        release(g_frame_voices);
        release(g_frame_submixes);
        release(g_active_sources);
        g_frame_voices = voices;
        g_frame_submixes = submixes;
        g_active_sources = actives;
        g_frame_capacity = capacity;
    } else {
        release(voices);
        release(submixes);
        release(actives);
    }
}

// Per-voice source fallback used when the snapshot arrays could not grow to cover all active voices.
// Renders into static g_batch_buf[0] (12 channels >= k_max_channels) and mixes directly with zero heap allocation.
template <bool Profiled>
void process_source_fallback(s_voice *voice, s_ftz_state &ftz)
{
    call_process_callback(voice, ftz);
    if (voice->magic != k_voice_magic)
        return;
    if (voice->state & XAUDIOSOURCESTATE_STARTING) {
        if (voice->start_hold_frames > 0) {
            voice->start_hold_frames--;
            return;
        }
        voice->state = (BYTE)((voice->state & ~XAUDIOSOURCESTATE_STARTING) | XAUDIOSOURCESTATE_STARTED);
        settle_volumes(voice);
        if (g_trace)
            trace_start(voice);
        return;
    }
    if (!(voice->state & XAUDIOSOURCESTATE_STARTED))
        return;
    double step = voice->base_step * voice->pitch_scale *
                  (voice->frequency_scale > 0.0f ? voice->frequency_scale : 1.0f);
    if (step > voice->max_step)
        step = voice->max_step;
    if (step < 1.0 / 4096.0)
        step = 1.0 / 4096.0;
    DWORD need = (DWORD)(voice->position + (double)(k_frame_samples - 1) * step) + 3;
    if (need > voice->fifo_capacity)
        need = voice->fifo_capacity;
    if (voice->fifo_frames < need) {
        const DWORD pull_cnt = need - voice->fifo_frames;
#ifdef BENCH_BUILD
        unsigned long long dec0 = Profiled ? g_bench_prof.decode_ns : 0;
        unsigned long long t0 = Profiled ? bench_clock_ns() : 0;
#endif
        const DWORD generation = voice->fifo_generation;
        const DWORD pulled = pull(voice, voice->fifo_frames, pull_cnt, ftz);
#ifdef BENCH_BUILD
        if (Profiled) {
            unsigned long long dt = bench_clock_ns() - t0;
            unsigned long long dec_dt = g_bench_prof.decode_ns - dec0;
            if (dt > dec_dt)
                g_bench_prof.resample_ns += dt - dec_dt;
        }
#endif
        if (voice->magic != k_voice_magic || generation != voice->fifo_generation ||
            !(voice->state & XAUDIOSOURCESTATE_STARTED))
            return;
        voice->fifo_frames += pulled;
    }
    const bool stopping = (voice->state & XAUDIOSOURCESTATE_STOPPING) != 0;
    sync_voice_routes(voice);
    const float v_from = voice->applied_volume, v_to = voice->volume;
    DWORD rmask = voice->active_routes_mask;
    const DWORD real = voice->fifo_frames;
    const double new_pos = advance_position(voice->position, step);
    if (!g_trace && voice->effect_count == 0 && !voice->has_nonfinite_routes &&
        ((v_from == 0.0f && v_to == 0.0f) || rmask == 0)) {
        voice->applied_volume = v_to;
        advance_fifo(voice, new_pos, real);
        if (rmask != 0)
            settle_routes_silent(voice);
        finish_source_state(voice, stopping);
        return;
    }
    float *buf = g_batch_buf[0];
    const bool fold_vol = (!g_trace && voice->effect_count == 0 && !stopping &&
                           v_from == v_to && can_fold_vol(v_to) && !voice->has_nonfinite_routes);
    const float vol_scale = fold_vol ? v_to : 1.0f;
    ftz.enter();
#ifdef BENCH_BUILD
    unsigned long long t_res0 = Profiled ? bench_clock_ns() : 0;
#endif
    if (real < need) {
        const DWORD pad = need - real;
        const DWORD stride = voice->fifo_capacity;
        for (DWORD c = 0; c < voice->channels; c++)
            memset(voice->fifo + c * stride + real, 0, pad * sizeof(float));
        voice->fifo_clean_from = 0xffffffffu;
    }
    xaudio_resample_planar(voice->fifo, voice->fifo_capacity, voice->channels, need,
                           voice->position, step, fold_vol ? 1.0f : v_from, fold_vol ? 1.0f : v_to,
                           stopping ? 1.0f : -1.0f, buf);
    voice->applied_volume = v_to;
    advance_fifo(voice, new_pos, real);
#ifdef BENCH_BUILD
    if (Profiled)
        g_bench_prof.resample_ns += bench_clock_ns() - t_res0;
#endif
    if (voice->effect_count != 0) {
#ifdef BENCH_BUILD
        unsigned long long t_fx0 = Profiled ? bench_clock_ns() : 0;
#endif
        run_effects_buf(voice, buf, ftz);
#ifdef BENCH_BUILD
        if (Profiled)
            g_bench_prof.effects_ns += bench_clock_ns() - t_fx0;
#endif
        if (voice->magic != k_voice_magic)
            return;
        sync_voice_routes(voice);
        rmask = voice->active_routes_mask;
    }
    if (g_trace)
        trace_frame_buf(voice, buf);
    ftz.enter();
#ifdef BENCH_BUILD
    unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
    DWORD rm = rmask;
    const bool track_nonfinite = voice->has_nonfinite_routes;
    bool still_nonfinite = false;
    while (rm != 0) {
        DWORD r = (DWORD)__builtin_ctz(rm);
        rm &= rm - 1;
        s_route_head &rh = voice->route_heads[r];
        s_voice *dest = rh.destination;
        if (dest == 0 || dest->magic != k_voice_magic || dest->mix == 0)
            continue;
        s_route_entry *entries = voice->routes + rh.offset;
        unsigned long long emask = rh.nonzero_mask;
        unsigned long long clear_emask = 0;
        while (emask != 0) {
            DWORD k = (DWORD)__builtin_ctzll(emask);
            emask &= emask - 1;
            s_route_entry &e = entries[k];
            DWORD in_ch = voice->channels == 1 ? 0u : e.input;
            float to = e.volume;
            if (track_nonfinite && !is_finite_f32(to))
                still_nonfinite = true;
            if (in_ch >= voice->channels || e.output >= dest->channels) {
                e.applied = to;
                continue;
            }
            float from = e.applied;
            const float *in_ptr = buf + in_ch * k_frame_samples;
            if (g_trace)
                trace_entry(voice, r, from, to, in_ptr);
            if (from == 0.0f && to == 0.0f) {
                clear_emask |= 1ull << k;
                continue;
            }
            e.applied = to;
            DWORD oc = e.output;
            xaudio_mix_src src = {in_ptr, from * vol_scale, to * vol_scale};
            int ow = (dest->mix_dirty_mask & (1u << oc)) == 0;
            xaudio_mix_to_channel(dest->mix + oc * k_frame_samples, ow, &src, 1u);
            dest->mix_dirty_mask |= 1u << oc;
            dest->mix_nonzero_mask |= 1u << oc;
        }
        if (clear_emask != 0) {
            rh.nonzero_mask &= ~clear_emask;
            if (rh.nonzero_mask == 0)
                voice->active_routes_mask &= ~(1u << r);
        }
    }
    if (__builtin_expect(track_nonfinite && !still_nonfinite, 0))
        voice->has_nonfinite_routes = false;
#ifdef BENCH_BUILD
    if (Profiled)
        g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
    finish_source_state(voice, stopping);
}

template <bool Profiled>
void process_submix_voice(s_voice *voice, s_batch_dst *dsts, DWORD &dst_count, s_ftz_state &ftz)
{
    const DWORD full_mask = (1u << voice->channels) - 1u;
    if (voice->on_process != 0 || voice->effect_count != 0)
        ensure_clean_mix(voice);
    if (voice->on_process != 0) {
        call_process_callback(voice, ftz);
        if (voice->magic != k_voice_magic)
            return;
        voice->mix_dirty_mask = full_mask;
        voice->mix_nonzero_mask = full_mask;
    }
    if (voice->effect_count != 0) {
        const bool was_clean = (voice->mix_dirty_mask == 0);
#ifdef BENCH_BUILD
        unsigned long long t0 = Profiled ? bench_clock_ns() : 0;
#endif
        bool ran_inplace = run_effects_buf(voice, voice->mix, ftz);
#ifdef BENCH_BUILD
        if (Profiled) {
            unsigned long long dt = bench_clock_ns() - t0;
            g_bench_prof.effects_ns += dt;
            if (voice->context == (void *)(uintptr_t)0xB001)
                g_bench_prof.reverb_ns += dt;
            else if (voice->context == (void *)(uintptr_t)0xB002)
                g_bench_prof.waves_ns += dt;
        }
#endif
        if (voice->magic != k_voice_magic)
            return;
        if (ran_inplace) {
            if (!was_clean || !xaudio_buffer_is_zero(voice->mix, voice->channels * k_frame_samples)) {
                voice->mix_dirty_mask = full_mask;
                voice->mix_nonzero_mask = full_mask;
            }
        }
    }
    if (g_trace) {
        ensure_clean_mix(voice);
        trace_frame(voice);
    }
#ifdef BENCH_BUILD
    unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
    batch_route_submix(voice, dsts, dst_count, ftz);
#ifdef BENCH_BUILD
    if (Profiled)
        g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
}

// Commit the sources fetched so far, including the final batch of routes. No
// pending work may straddle an API handoff or a later voice's callback.
template <bool Profiled>
void render_sources(DWORD &n_active, s_ftz_state &ftz)
{
    if (n_active == 0)
        return;
    DWORD dst_count = 0;
    for (DWORD idx = 0; idx < n_active;) {
        DWORD batch_ch = 0;
        dst_count = 0;
        while (idx < n_active) {
            const s_active_source &as = g_active_sources[idx];
            s_voice *voice = as.voice;
            if (voice->magic != k_voice_magic || !(voice->state & XAUDIOSOURCESTATE_STARTED)) {
                if (voice->magic == k_voice_magic && as.direct_src != 0 &&
                    voice->fifo_clean_from == 0 && voice->fifo_frames == as.need) {
                    const DWORD stride = voice->fifo_capacity;
                    for (DWORD c = 0; c < voice->channels; c++)
                        memcpy(voice->fifo + c * stride, as.direct_src + c * XMA_SAMPLES_PER_FRAME,
                               as.need * sizeof(float));
                }
                idx++;
                continue;
            }
            if (batch_ch + voice->channels > k_batch_channels && batch_ch > 0)
                break;
            idx++;
            if (idx < n_active) {
                const s_active_source &nas = g_active_sources[idx];
                __builtin_prefetch(nas.voice, 0, 1);
                __builtin_prefetch(nas.voice->route_heads, 0, 1);
                __builtin_prefetch(nas.direct_src != 0 ? nas.direct_src : nas.voice->fifo, 0, 1);
            }

            // A packet callback may have changed the stop request during pull.
            const bool stopping = (voice->state & XAUDIOSOURCESTATE_STOPPING) != 0;
            sync_voice_routes(voice);
            const float v_from = voice->applied_volume, v_to = voice->volume;
            DWORD rmask = voice->active_routes_mask;
            const DWORD real = voice->fifo_frames;
            const DWORD need = as.need;
            const double new_pos = advance_position(voice->position, as.step);
            const float *src_buf = (as.direct_src != 0 && voice->fifo_clean_from == 0 && real == need)
                                       ? as.direct_src : 0;

            // Zero-volume or zero-route source: advance FIFO and settle route state without touching buffers.
            if (!g_trace && voice->effect_count == 0 && !voice->has_nonfinite_routes &&
                ((v_from == 0.0f && v_to == 0.0f) || rmask == 0)) {
                voice->applied_volume = v_to;
                if (src_buf != 0)
                    advance_fifo_from(voice, src_buf, XMA_SAMPLES_PER_FRAME, new_pos, real);
                else
                    advance_fifo(voice, new_pos, real);
                if (rmask != 0)
                    settle_routes_silent(voice);
                finish_source_state(voice, stopping);
                continue;
            }

            float *buf = g_batch_buf[batch_ch];
            // When voice volume is constant, finite, and <= 1.0 with no voice effects or tracing, fold it into
            // route gains so the resampler skips per-sample gain multiplication (unit_gain fast path).
            const bool fold_vol = (!g_trace && voice->effect_count == 0 && !stopping &&
                                   v_from == v_to && can_fold_vol(v_to) && !voice->has_nonfinite_routes);
            const float vol_scale = fold_vol ? v_to : 1.0f;
            ftz.enter();
#ifdef BENCH_BUILD
            unsigned long long t_res0 = Profiled ? bench_clock_ns() : 0;
#endif
            if (src_buf != 0) {
                xaudio_resample_planar(src_buf, XMA_SAMPLES_PER_FRAME, voice->channels, need,
                                       voice->position, as.step, fold_vol ? 1.0f : v_from, fold_vol ? 1.0f : v_to,
                                       stopping ? 1.0f : -1.0f, buf);
                voice->applied_volume = v_to;
                advance_fifo_from(voice, src_buf, XMA_SAMPLES_PER_FRAME, new_pos, real);
            } else {
                if (real < need) {
                    const DWORD pad = need - real;
                    const DWORD stride = voice->fifo_capacity;
                    for (DWORD c = 0; c < voice->channels; c++)
                        memset(voice->fifo + c * stride + real, 0, pad * sizeof(float));
                    voice->fifo_clean_from = 0xffffffffu;
                }
                xaudio_resample_planar(voice->fifo, voice->fifo_capacity, voice->channels, need,
                                       voice->position, as.step, fold_vol ? 1.0f : v_from, fold_vol ? 1.0f : v_to,
                                       stopping ? 1.0f : -1.0f, buf);
                voice->applied_volume = v_to;
                advance_fifo(voice, new_pos, real);
            }
#ifdef BENCH_BUILD
            if (Profiled)
                g_bench_prof.resample_ns += bench_clock_ns() - t_res0;
#endif

            if (voice->effect_count != 0) {
#ifdef BENCH_BUILD
                unsigned long long t_fx0 = Profiled ? bench_clock_ns() : 0;
#endif
                run_effects_buf(voice, buf, ftz);
#ifdef BENCH_BUILD
                if (Profiled)
                    g_bench_prof.effects_ns += bench_clock_ns() - t_fx0;
#endif
                if (voice->magic != k_voice_magic)
                    continue;
                sync_voice_routes(voice);
                rmask = voice->active_routes_mask;
            }
            if (g_trace)
                trace_frame_buf(voice, buf);

#ifdef BENCH_BUILD
            unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
            DWORD rm = rmask;
            const bool track_nonfinite = voice->has_nonfinite_routes;
            bool still_nonfinite = false;
            while (rm != 0) {
                DWORD r = (DWORD)__builtin_ctz(rm);
                rm &= rm - 1;
                s_route_head &rh = voice->route_heads[r];
                s_voice *dest = rh.destination;
                if (dest == 0 || dest->magic != k_voice_magic || dest->mix == 0)
                    continue;
                s_route_entry *entries = voice->routes + rh.offset;
                unsigned long long emask = rh.nonzero_mask;
                unsigned long long clear_emask = 0;
                while (emask != 0) {
                    DWORD k = (DWORD)__builtin_ctzll(emask);
                    emask &= emask - 1;
                    s_route_entry &e = entries[k];
                    DWORD in_ch = voice->channels == 1 ? 0u : e.input;
                    float to = e.volume;
                    if (track_nonfinite && !is_finite_f32(to))
                        still_nonfinite = true;
                    if (in_ch >= voice->channels || e.output >= dest->channels) {
                        e.applied = to;
                        continue;
                    }
                    float from = e.applied;
                    const float *in_ptr = buf + in_ch * k_frame_samples;
                    if (g_trace)
                        trace_entry(voice, r, from, to, in_ptr);
                    if (from == 0.0f && to == 0.0f) {
                        clear_emask |= 1ull << k;
                        continue;
                    }
                    e.applied = to;
                    batch_add_route(g_batch_dsts, dst_count, dest, e.output, in_ptr,
                                    from * vol_scale, to * vol_scale, ftz);
                }
                if (clear_emask != 0) {
                    rh.nonzero_mask &= ~clear_emask;
                    if (rh.nonzero_mask == 0)
                        voice->active_routes_mask &= ~(1u << r);
                }
            }
            if (__builtin_expect(track_nonfinite && !still_nonfinite, 0))
                voice->has_nonfinite_routes = false;
#ifdef BENCH_BUILD
            if (Profiled)
                g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
            batch_ch += voice->channels;
            finish_source_state(voice, stopping);
        }
        if (dst_count > 0) {
            ftz.enter();
#ifdef BENCH_BUILD
            unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
            flush_mix_batch(g_batch_dsts, dst_count);
#ifdef BENCH_BUILD
            if (Profiled)
                g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
        }
    }
    n_active = 0;
}

// Under the API lock: one XAudio frame, into g_output (6 channels, interleaved).
// Batch fetch and render within each uninterrupted stretch of source work. Never allocates on the audio thread;
// falls back to walking live voice lists per-voice without api_window() if pre-allocated snapshot arrays are too small.
template <bool Profiled>
__attribute__((noinline)) void process_frame_impl()
{
    run_engine_callbacks(XAUDIOENGINECALLBACKTYPE_FRAMESTART);
    s_ftz_state ftz;
    g_master->mix_dirty_mask = 0;
    const DWORD need_cap = g_active_src_count > g_submix_count ? g_active_src_count : g_submix_count;
    const bool use_snapshot = (need_cap <= g_frame_capacity &&
                               (need_cap == 0 ||
                                (g_frame_voices != 0 && g_frame_submixes != 0 && g_active_sources != 0)));
    g_frame_active = true;
    DWORD dst_count = 0;
    g_fanout_count = 0;

    if (!use_snapshot) {
        for (s_voice *voice = g_submix_head; voice != 0; voice = voice->active_next)
            voice->mix_dirty_mask = 0;
        for (s_voice *voice = g_voices; voice != 0;) {
            s_voice *next = voice->next;
            if (voice->type == k_voice_source)
                process_source_fallback<Profiled>(voice, ftz);
            if (next != 0 && next->magic != k_voice_magic)
                break;
            voice = next;
        }
        DWORD cur_stage = g_submix_head != 0 ? g_submix_head->stage : 0;
        for (s_voice *voice = g_submix_head; voice != 0;) {
            s_voice *next = voice->active_next;
            if (voice->stage != cur_stage) {
                if (dst_count > 0 || g_fanout_count > 0) {
                    ftz.enter();
#ifdef BENCH_BUILD
                    unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
                    flush_mix_batch_upto_stage(g_batch_dsts, dst_count, voice->stage, ftz);
#ifdef BENCH_BUILD
                    if (Profiled)
                        g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
                }
                cur_stage = voice->stage;
            }
            process_submix_voice<Profiled>(voice, g_batch_dsts, dst_count, ftz);
            if (next != 0 && next->magic != k_voice_magic)
                break;
            voice = next;
        }
    } else {
        // Snapshot only active sources and stage-sorted submixes (skips all stopped/idle pooled sources).
        DWORD n_src = 0, n_sub = 0;
        for (s_voice *voice = g_active_src_head; voice != 0; voice = voice->active_next) {
            if (voice->active_next != 0)
                __builtin_prefetch(voice->active_next, 0, 1);
            g_frame_voices[n_src++] = voice;
        }
        for (s_voice *voice = g_submix_head; voice != 0; voice = voice->active_next) {
            if (voice->active_next != 0)
                __builtin_prefetch(voice->active_next, 0, 1);
            voice->mix_dirty_mask = 0;
            g_frame_submixes[n_sub++] = voice;
        }

        // Phase 1 & 2: Batch XMA decode / PCM pull and NEON resample+route within each uninterrupted stretch.
        DWORD n_active = 0;
        for (DWORD i = 0; i < n_src; i++) {
            s_voice *voice = g_frame_voices[i];
            // Check once before deciding to yield. An unconditional api_window()
            // after a negative check could admit a new waiter with work pending.
            if (__builtin_expect(g_api_waiting > 0, 0)) {
                render_sources<Profiled>(n_active, ftz);
                ftz.leave();
                api_window();
            }
            if (voice->magic != k_voice_magic)
                continue;
            if (__builtin_expect(voice->on_process != 0, 0)) {
                render_sources<Profiled>(n_active, ftz);
                call_process_callback(voice, ftz);
                if (voice->magic != k_voice_magic)
                    continue;
            }
            if (voice->state & XAUDIOSOURCESTATE_STARTING) {
                if (voice->start_hold_frames > 0) {
                    voice->start_hold_frames--;
                    continue;
                }
                voice->state = (BYTE)((voice->state & ~XAUDIOSOURCESTATE_STARTING) | XAUDIOSOURCESTATE_STARTED);
                settle_volumes(voice);
                if (g_trace)
                    trace_start(voice);
                continue;
            }
            if (!(voice->state & XAUDIOSOURCESTATE_STARTED))
                continue;
            double step = voice->base_step * voice->pitch_scale *
                          (voice->frequency_scale > 0.0f ? voice->frequency_scale : 1.0f);
            if (step > voice->max_step)
                step = voice->max_step;
            if (step < 1.0 / 4096.0)
                step = 1.0 / 4096.0;
            DWORD need = (DWORD)(voice->position + (double)(k_frame_samples - 1) * step) + 3;
            if (need > voice->fifo_capacity)
                need = voice->fifo_capacity;
            const float *direct_src = 0;
            if (voice->fifo_frames < need) {
                const DWORD pull_cnt = need - voice->fifo_frames;
#ifdef BENCH_BUILD
                unsigned long long dec0 = Profiled ? g_bench_prof.decode_ns : 0;
                unsigned long long t0 = Profiled ? bench_clock_ns() : 0;
#endif
                // Zero-copy XMA fast path: when the whole resampling window fits inside one XMA frame of a single-stream
                // voice, skip copying stream.samples -> voice->fifo in Phase 1 and resample straight from stream.samples.
                if (voice->fifo_clean_from == 0 && voice->packet_count != 0 &&
                    is_xma(voice) && voice->stream_count == 1) {
                    s_packet &packet = voice->packets[voice->packet_head];
                    s_xma_stream &stream = voice->streams[0];
                    if (packet.prepared && !stream.ended && stream.carried_data == 0 &&
                        packet.position >= voice->fifo_frames) {
                        bool looping = in_loop(packet);
                        DWORD limit = looping ? packet.loop_end : packet.end;
                        if (packet.position < limit && limit - packet.position >= pull_cnt) {
                            DWORD dec_start = packet.position - voice->fifo_frames + XMA_DECODER_DELAY;
                            DWORD frame0 = dec_start / XMA_SAMPLES_PER_FRAME;
                            DWORD offset = dec_start % XMA_SAMPLES_PER_FRAME;
                            if (stream.decoded_frame == (long)frame0 &&
                                offset + need + 4u <= XMA_SAMPLES_PER_FRAME) {
                                packet.position += pull_cnt;
                                voice->stream_position += pull_cnt;
                                voice->fifo_frames = need;
                                direct_src = stream.samples + offset;
                            }
                        }
                    }
                }
                if (direct_src == 0) {
                    if (n_active != 0 && may_callback(voice, pull_cnt)) {
                        render_sources<Profiled>(n_active, ftz);
#ifdef BENCH_BUILD
                        if (Profiled) {
                            dec0 = g_bench_prof.decode_ns;
                            t0 = bench_clock_ns();
                        }
#endif
                    }
                    const DWORD generation = voice->fifo_generation;
                    const DWORD pulled = pull(voice, voice->fifo_frames, pull_cnt, ftz);
                    if (voice->magic != k_voice_magic || generation != voice->fifo_generation)
                        continue;
                    voice->fifo_frames += pulled;
                }
#ifdef BENCH_BUILD
                if (Profiled) {
                    unsigned long long dt = bench_clock_ns() - t0;
                    unsigned long long dec_dt = g_bench_prof.decode_ns - dec0;
                    if (dt > dec_dt)
                        g_bench_prof.resample_ns += dt - dec_dt;
                }
#endif
            }
            s_active_source &as = g_active_sources[n_active++];
            as.voice = voice;
            as.direct_src = direct_src;
            as.step = step;
            as.need = need;
            // Process a source's effects before even fetching a later source.
            if (__builtin_expect(voice->effect_count != 0, 0))
                render_sources<Profiled>(n_active, ftz);
        }

        render_sources<Profiled>(n_active, ftz);

        // Phase 3: Submix voices in ascending stage order (g_frame_submixes is pre-sorted by stage).
        // Routes from all submixes of the same stage are batched and flushed at stage boundaries.
        dst_count = 0;
        g_fanout_count = 0;
        DWORD cur_stage = n_sub > 0 ? g_frame_submixes[0]->stage : 0;
        for (DWORD i = 0; i < n_sub; i++) {
            s_voice *voice = g_frame_submixes[i];
            if (voice->stage != cur_stage) {
                if (dst_count > 0 || g_fanout_count > 0) {
                    ftz.enter();
#ifdef BENCH_BUILD
                    unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
                    flush_mix_batch_upto_stage(g_batch_dsts, dst_count, voice->stage, ftz);
#ifdef BENCH_BUILD
                    if (Profiled)
                        g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
                }
                cur_stage = voice->stage;
            }
            if (__builtin_expect(g_api_waiting > 0, 0)) {
                ftz.leave();
                api_window();
            }
            if (voice->magic != k_voice_magic)
                continue;
            process_submix_voice<Profiled>(voice, g_batch_dsts, dst_count, ftz);
        }
    }

    // Phase 4: Master voice effects and NEON 6-channel interleave to g_output.
    // Fast path: if g_master has no callbacks/effects and receives a single contiguous 6-ch unit-gain route
    // (sub_master -> g_master), interleave directly from it and skip the 6 KB copy into g_master->mix.
    if (g_fanout_count > 0) {
        ftz.enter();
#ifdef BENCH_BUILD
        unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
        flush_fanout_upto_stage(g_batch_dsts, dst_count, 0xffffffffu, ftz);
#ifdef BENCH_BUILD
        if (Profiled)
            g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
    }
    const float *direct_master_src = 0;
    if (!g_trace && g_master->on_process == 0 && g_master->effect_count == 0 &&
        g_master->mix_dirty_mask == 0 && dst_count == k_master_channels) {
        int s0 = g_master->batch_slot[0];
        if (s0 >= 0 && g_batch_dsts[s0].count == 1 &&
            g_batch_dsts[s0].srcs[0].from == 1.0f && g_batch_dsts[s0].srcs[0].to == 1.0f) {
            const float *base = g_batch_dsts[s0].srcs[0].in;
            bool ok = true;
            for (DWORD c = 1; c < k_master_channels; c++) {
                int sc = g_master->batch_slot[c];
                if (sc < 0 || g_batch_dsts[sc].count != 1 ||
                    g_batch_dsts[sc].srcs[0].from != 1.0f || g_batch_dsts[sc].srcs[0].to != 1.0f ||
                    g_batch_dsts[sc].srcs[0].in != base + c * k_frame_samples) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                direct_master_src = base;
                for (DWORD i = 0; i < dst_count; i++) {
                    g_batch_dsts[i].count = 0;
                    g_batch_dsts[i].voice->batch_slot[g_batch_dsts[i].out_ch] = -1;
                }
                dst_count = 0;
            }
        }
    }
    if (dst_count > 0) {
        ftz.enter();
#ifdef BENCH_BUILD
        unsigned long long t_rt0 = Profiled ? bench_clock_ns() : 0;
#endif
        flush_mix_batch(g_batch_dsts, dst_count);
#ifdef BENCH_BUILD
        if (Profiled)
            g_bench_prof.route_ns += bench_clock_ns() - t_rt0;
#endif
    }

    if (direct_master_src != 0) {
        g_engine_frames++;
        xaudio_interleave_6ch(g_output, direct_master_src);
    } else {
        if (g_master->on_process != 0 || g_master->effect_count != 0) {
            ensure_clean_mix(g_master);
            if (g_master->on_process != 0) {
                call_process_callback(g_master, ftz);
                g_master->mix_dirty_mask = (1u << k_master_channels) - 1u;
                g_master->mix_nonzero_mask = (1u << k_master_channels) - 1u;
            }
            if (g_master->effect_count != 0) {
#ifdef BENCH_BUILD
                unsigned long long t0 = Profiled ? bench_clock_ns() : 0;
#endif
                run_effects_buf(g_master, g_master->mix, ftz);
#ifdef BENCH_BUILD
                if (Profiled)
                    g_bench_prof.effects_ns += bench_clock_ns() - t0;
#endif
                g_master->mix_dirty_mask = (1u << k_master_channels) - 1u;
                g_master->mix_nonzero_mask = (1u << k_master_channels) - 1u;
            }
        } else {
            ensure_clean_mix(g_master);
        }
        if (g_trace) {
            trace_frame(g_master);
            if (g_master->trace_frames >= k_frame_rate / k_frame_samples)
                trace_buses();
        }
        g_engine_frames++;
        xaudio_interleave_6ch(g_output, g_master->mix);
    }
    ftz.leave();
    run_engine_callbacks(XAUDIOENGINECALLBACKTYPE_FRAMEEND);
    g_frame_active = false;
    while (g_released != 0) {
        s_voice *next = g_released->next;
        free_voice(g_released);
        g_released = next;
    }
}

void process_frame() { process_frame_impl<false>(); }

#ifdef BENCH_BUILD
void src_process_frame_profiled() { process_frame_impl<true>(); }
#endif

DWORD WINAPI engine_thread(LPVOID parameter)
{
    (void)parameter;
    void *boost = port_audio_thread_boost();
    port_audio_open();
    while (!g_stop) {
        if (port_audio_writable() < k_frame_samples) {
            port_audio_wait_writable(k_frame_samples, 10);
            continue;
        }
        EnterCriticalSection(&g_api_lock);
        process_frame();
        lock_stats_report();
        LeaveCriticalSection(&g_api_lock);
        port_audio_write(g_output, k_frame_samples);
    }
    port_audio_thread_unboost(boost);
    return 0;
}

s_voice *new_voice(e_voice_type type, DWORD channels, void *context, LPFNXAUDIOVOICEPROCESSCALLBACK on_process)
{
    s_voice *voice = (s_voice *)allocate(sizeof(s_voice));
    if (voice == 0)
        return 0;
    if (channels == 0)
        channels = 1;
    if (channels > k_max_channels)
        channels = k_max_channels;
    if (type != k_voice_source) {
        voice->mix = (float *)allocate(channels * k_frame_samples * sizeof(float));
        if (voice->mix == 0) {
            release(voice);
            return 0;
        }
    }
    voice->magic = k_voice_magic;
    voice->type = type;
    voice->references = 1;
    voice->channels = channels;
    voice->context = context;
    voice->on_process = on_process;
    voice->frequency_scale = XAUDIOFREQSCALE_DEFAULT;
    voice->volume = voice->applied_volume = 1.0f;
    voice->trace_id = g_trace_next_id++;
    for (DWORD c = 0; c < k_max_channels; c++)
        voice->batch_slot[c] = -1;
    voice->routes = voice->inline_routes;
    voice->routes_capacity = k_inline_routes;
    voice->packets = voice->inline_packets;
    voice->packet_capacity = k_inline_packets;
    // the mastering voice is processed apart from the list
    if (type != k_voice_master) {
        voice->next = g_voices;
        g_voices = voice;
        g_voice_count++;
    }
    return voice;
}

void free_voice(s_voice *voice)
{
    destroy_effects(voice);
    if (voice->streams != 0) {
        for (DWORD s = 0; s < voice->stream_count; s++)
            release(voice->streams[s].decoder);
        release(voice->streams);
    }
    if (voice->packets != 0 && voice->packets != voice->inline_packets)
        release(voice->packets);
    if (voice->routes != 0 && voice->routes != voice->inline_routes)
        release(voice->routes);
    while (voice->retired_routes != 0) {
        s_retired_block *rb = voice->retired_routes;
        voice->retired_routes = rb->next;
        release(rb->memory);
        release(rb);
    }
    release(voice->fifo);
    release(voice->mix);
    voice->magic = 0;
    release(voice);
}

void ensure_initialized()
{
    if (g_initialized == 2)
        return;
    if (InterlockedCompareExchange(&g_initialized, 1, 0) == 0) {
        InitializeCriticalSectionAndSpinCount(&g_api_lock, 4000);
        InitializeCriticalSectionAndSpinCount(&g_spin_lock, 4000);
        char trace[8];
        g_trace = port_audio_getenv("HALO3_AUDIO_TRACE", trace, sizeof(trace)) && trace[0] == '1';
        g_lock_stats = port_audio_getenv("HALO3_AUDIO_LOCK_STATS", trace, sizeof(trace)) && trace[0] == '1';
        QueryPerformanceFrequency(&g_lock_stats_frequency);
        g_master = new_voice(k_voice_master, k_master_channels, 0, 0);
        g_master->stage = 0xff;
        ensure_frame_capacity(256);
        g_stop = 0;
        g_thread = CreateThread(0, 0, engine_thread, 0, 0, 0);
        InterlockedExchange(&g_initialized, 2);
    }
    while (g_initialized != 2)
        SwitchToThread();
}

void register_effects(const XAUDIOFXTABLEENTRY *entries, DWORD count, XAUDIOFXTABLEENTRY *write_back)
{
    for (DWORD i = 0; i < count; i++) {
        DWORD id = entries[i].EffectId;
        if (id == 0) {
            for (id = XAUDIOFXID_DYNMIN; id <= XAUDIOFXID_DYNMAX && g_effect_types[id].create != 0; id++)
                ;
            if (id > XAUDIOFXID_DYNMAX)
                continue;
        }
        g_effect_types[id].query_size = entries[i].pfnQueryEffectSize;
        g_effect_types[id].create = entries[i].pfnCreateEffect;
        if (write_back != 0)
            write_back[i].EffectId = (XAUDIOFXID)id;
    }
}

} // namespace

extern "C" {

// ---- engine ----

// The engine runs from the first XAudio call (voice chat and Bink use voices too); XAudioInitialize adds the
// title's built-in effects. HALO3_NO_AUDIO=1 declines it, as a console without audio would, and the game then
// runs without its DSP voices (as before this engine had sound).
int port_audio_trace_enabled(void)
{
    ensure_initialized();
    return g_trace ? 1 : 0;
}

unsigned port_audio_trace_time_ms(void) { return trace_time_ms(); }

HRESULT XAudioInitialize(LPCXAUDIOENGINEINIT pInit)
{
    if (port_audio_disabled())
        return E_FAIL;
    s_api_lock lock;
    register_effects(k_builtin_effects, sizeof(k_builtin_effects) / sizeof(k_builtin_effects[0]), 0);
    ensure_frame_capacity(256);
    if (pInit != 0 && pInit->pEffectTable != 0 && pInit->pEffectTable->paEffects != 0)
        register_effects(pInit->pEffectTable->paEffects, pInit->pEffectTable->EffectCount, 0);
    if (pInit != 0 && pInit->pMasteringVoiceInit != 0) {
        destroy_effects(g_master);
        create_effects(g_master, pInit->pMasteringVoiceInit->pEffectChain);
        g_master->on_process = pInit->pMasteringVoiceInit->pfnProcessCallback;
        g_master->context = pInit->pMasteringVoiceInit->pContext;
    }
    return S_OK;
}

ULONG XAudioShutDown(void)
{
    if (g_initialized != 2)
        return 0;
    InterlockedExchange(&g_stop, 1);
    port_audio_wake_writer();
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
    g_thread = 0;
    port_audio_close();
    EnterCriticalSection(&g_api_lock);
    for (s_voice *voice = g_voices; voice != 0;) {
        s_voice *next = voice->next;
        free_voice(voice);
        voice = next;
    }
    g_voices = 0;
    g_voice_count = 0;
    g_active_src_head = 0;
    g_active_src_count = 0;
    g_submix_head = 0;
    g_submix_count = 0;
    free_voice(g_master);
    g_master = 0;
    release(g_frame_voices);
    g_frame_voices = 0;
    release(g_frame_submixes);
    g_frame_submixes = 0;
    release(g_active_sources);
    g_active_sources = 0;
    g_frame_capacity = 0;
    memset(g_engine_callbacks, 0, sizeof(g_engine_callbacks));
    g_engine_callback_count = 0;
    memset(g_effect_types, 0, sizeof(g_effect_types));
    LeaveCriticalSection(&g_api_lock);
    InterlockedExchange(&g_initialized, 0);
    return 0;
}

HRESULT XAudioRegisterEngineCallback(XAUDIOENGINECALLBACKTYPE CallbackType, LPFNXAUDIOENGINECALLBACK pfnCallback,
    LPVOID pContext, LPXAUDIOCALLBACKHANDLE phCallbackHandle)
{
    if (pfnCallback == 0 || CallbackType >= XAUDIOENGINECALLBACKTYPE_COUNT)
        return E_INVALIDARG;
    s_api_lock lock;
    for (DWORD i = 0; i < sizeof(g_engine_callbacks) / sizeof(g_engine_callbacks[0]); i++) {
        if (g_engine_callbacks[i].callback == 0) {
            g_engine_callbacks[i].callback = pfnCallback;
            g_engine_callbacks[i].context = pContext;
            g_engine_callbacks[i].type = CallbackType;
            g_engine_callback_count++;
            if (phCallbackHandle != 0)
                *phCallbackHandle = &g_engine_callbacks[i];
            return S_OK;
        }
    }
    return E_OUTOFMEMORY;
}

HRESULT XAudioUnregisterEngineCallback(XAUDIOCALLBACKHANDLE hCallbackHandle)
{
    s_api_lock lock;
    s_engine_callback *entry = (s_engine_callback *)hCallbackHandle;
    if (entry < &g_engine_callbacks[0] || entry >= &g_engine_callbacks[16])
        return E_INVALIDARG;
    if (entry->callback != 0) {
        entry->callback = 0;
        if (g_engine_callback_count > 0)
            g_engine_callback_count--;
    }
    return S_OK;
}

HRESULT XAudioRegisterEffects(LPCXAUDIOFXREGISTER pEffects)
{
    if (pEffects == 0 || (pEffects->EffectCount != 0 && pEffects->paEffects == 0))
        return E_INVALIDARG;
    s_api_lock lock;
    register_effects(pEffects->paEffects, pEffects->EffectCount, pEffects->paEffects);
    return S_OK;
}

HRESULT XAudioUnregisterEffects(LPCXAUDIOFXUNREGISTER pEffects)
{
    if (pEffects == 0 || (pEffects->EffectCount != 0 && pEffects->paEffectIds == 0))
        return E_INVALIDARG;
    s_api_lock lock;
    for (DWORD i = 0; i < pEffects->EffectCount; i++) {
        g_effect_types[pEffects->paEffectIds[i]].query_size = 0;
        g_effect_types[pEffects->paEffectIds[i]].create = 0;
    }
    return S_OK;
}

// The XDK's table of the built-in effects the title passes to XAudioInitialize: the reverb (XAUDIOFXID_REVERB).
// The source, router and render effects are the engine's own and are not created by id.
extern "C" const XAUDIOFXTABLE XAudioDefaultEffectTable = {
    (XAUDIOFXID)(sizeof(k_builtin_effects) / sizeof(k_builtin_effects[0])), k_builtin_effects};

HRESULT XAudioSynchStart(void)
{
    s_api_lock lock;
    for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
        if (voice->state & XAUDIOSOURCESTATE_SYNCHRONIZED) {
            voice->state = (BYTE)((voice->state & ~XAUDIOSOURCESTATE_SYNCHRONIZED) | XAUDIOSOURCESTATE_STARTING);
            active_source_add(voice);
        }
    }
    ensure_frame_capacity(g_active_src_count);
    return S_OK;
}

HRESULT XAudioQueryPIXCounters(LPXAUDIOPIXCOUNTERS pCounters)
{
    if (pCounters == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    memset(pCounters, 0, sizeof(*pCounters));
    for (s_voice *voice = g_voices; voice != 0; voice = voice->next) {
        if (voice->type == k_voice_submix) {
            pCounters->ActiveVoices_Submix++;
            pCounters->ActiveVoices_Total++;
        } else if (voice->state & XAUDIOSOURCESTATE_STARTED) {
            pCounters->ActiveVoices_Source++;
            pCounters->ActiveVoices_Total++;
            if (is_xma(voice))
                pCounters->ActiveVoices_XMA++;
            else
                pCounters->ActiveVoices_PCM++;
        }
    }
    pCounters->ActiveVoices_Total++; // the mastering voice
    return S_OK;
}

HRESULT XAudioLock(XAUDIOLOCKTYPE LockType)
{
    ensure_initialized();
    CRITICAL_SECTION *lock = (LockType & XAUDIOLOCKTYPE_LOCKMASK) == XAUDIOLOCKTYPE_SPINLOCK ? &g_spin_lock : &g_api_lock;
    switch (LockType & XAUDIOLOCKTYPE_OPERATIONMASK) {
    case XAUDIOLOCKTYPE_LOCK:
        if (lock == &g_api_lock)
            enter_api_lock();
        else
            EnterCriticalSection(lock);
        return S_OK;
    case XAUDIOLOCKTYPE_TRYLOCK:
        return TryEnterCriticalSection(lock) ? S_OK : S_FALSE;
    case XAUDIOLOCKTYPE_UNLOCK:
        LeaveCriticalSection(lock);
        return S_OK;
    default:
        return E_INVALIDARG;
    }
}

// The host's output: 5.1 (reported as the digital Dolby Digital output, with which the game uses its surround
// mixes) when the output was opened with six channels (HALO3_AUDIO_CHANNELS=6), else plain stereo.
HRESULT XAudioGetSpeakerConfig(LPXAUDIOSPEAKERCONFIG pConfig)
{
    if (pConfig == 0)
        return E_INVALIDARG;
    unsigned channels = port_audio_disabled() ? 2 : port_audio_open();
    *pConfig = channels == 6 ? (XAUDIOSPEAKERCONFIG_ANALOG_SURROUND | XAUDIOSPEAKERCONFIG_DIGITAL_DOLBYDIGITAL)
                             : XAUDIOSPEAKERCONFIG_ANALOG_STEREOBYPASS;
    return S_OK;
}

// The frame buffer an effect's Process gets (run_effects).
HRESULT XAudioFrameBuffer_GetProcessingData(IXAudioFrameBuffer *pFrameBuffer, LPXAUDIOFRAMEBUFDATA pProcessData)
{
    if (pProcessData == 0)
        return E_INVALIDARG;
    if (pFrameBuffer == 0) {
        memset(pProcessData, 0, sizeof(*pProcessData));
        return E_INVALIDARG;
    }
    *pProcessData = ((const s_frame_buffer *)pFrameBuffer)->data;
    return S_OK;
}

// The engine's frame buffers hold no prepared state to release.
HRESULT XAudioFrameBuffer_Unprepare(IXAudioFrameBuffer *pFrameBuffer) { return pFrameBuffer != 0 ? S_OK : E_INVALIDARG; }

// ---- voices ----

HRESULT XAudioCreateSourceVoice(LPCXAUDIOSOURCEVOICEINIT pInit, IXAudioSourceVoice **ppVoice)
{
    if (pInit == 0 || ppVoice == 0)
        return E_INVALIDARG;
    const XAUDIOSOURCEFORMAT &format = pInit->Format;
    DWORD channels = 0, rate = 0, streams = 0;
    if (format.SampleType == XAUDIOSAMPLETYPE_XMA) {
        streams = format.NumStreams != 0 ? format.NumStreams : 1;
        if (streams > k_max_streams)
            return E_INVALIDARG;
        for (DWORD s = 0; s < streams; s++) {
            if (format.Stream[s].ChannelCount < 1 || format.Stream[s].ChannelCount > 2)
                return E_INVALIDARG;
            channels += format.Stream[s].ChannelCount;
        }
        rate = format.Stream[0].SampleRate;
    } else if (format.SampleType <= XAUDIOSAMPLETYPE_16BITPCMLE) {
        channels = format.ChannelCount;
        rate = format.SampleRate;
    } else {
        return E_INVALIDARG;
    }
    if (channels == 0 || channels > XAUDIOCHANNEL_SOURCEMAX)
        return E_INVALIDARG;
    if (rate == 0)
        rate = k_frame_rate;
    s_api_lock lock;
    s_voice *voice = new_voice(k_voice_source, channels, pInit->pContext, pInit->pfnProcessCallback);
    if (voice == 0)
        return E_OUTOFMEMORY;
    voice->format = format;
    voice->rate = rate;
    voice->base_step = (double)rate / (double)k_frame_rate;
    voice->sample_bytes = format.SampleType == XAUDIOSAMPLETYPE_FLOAT ? 4 : format.SampleType == XAUDIOSAMPLETYPE_8BITPCM ? 1 : 2;
    voice->max_packets = pInit->MaxPacketCount != 0 && pInit->MaxPacketCount < k_max_packets ? pInit->MaxPacketCount
                                                                                             : k_max_packets;
    voice->packet_capacity = voice->max_packets;
    if (voice->packet_capacity > k_inline_packets) {
        voice->packets = (s_packet *)allocate(voice->packet_capacity * (DWORD)sizeof(s_packet));
        if (voice->packets == 0) {
            voice->packets = voice->inline_packets;
            voice->packet_capacity = k_inline_packets;
            XAudioVoice_Release((IXAudioVoice *)voice);
            return E_OUTOFMEMORY;
        }
    }
    voice->on_complete = pInit->pfnPacketCompletionCallback;
    voice->on_loop = pInit->pfnPacketLoopCallback;
    // the pitch range the resampler's buffer is sized for: MaxPitchShift octaves up (XMA voices state it; PCM
    // voices get two), and a frequency scale up to 2 (allocated upfront so the audio thread never reallocates)
    XAUDIOPITCH octaves = pInit->MaxPitchShift > 0.0f ? pInit->MaxPitchShift : 2.0f;
    if (octaves > 6.0f)
        octaves = 6.0f;
    voice->max_pitch = octaves;
    voice->pitch_scale = 1.0;
    voice->max_step = (double)rate / (double)k_frame_rate * pow(2.0, (double)octaves) * 2.0;
    voice->fifo_capacity = ((DWORD)(voice->max_step * k_frame_samples) + 11u) & ~3u;
    voice->fifo = (float *)allocate(voice->fifo_capacity * channels * sizeof(float));
    if (voice->fifo == 0) {
        XAudioVoice_Release((IXAudioVoice *)voice);
        return E_OUTOFMEMORY;
    }
    reset_fifo(voice);
    if (streams != 0) {
        voice->streams = (s_xma_stream *)allocate(streams * sizeof(s_xma_stream));
        if (voice->streams == 0) {
            XAudioVoice_Release((IXAudioVoice *)voice);
            return E_OUTOFMEMORY;
        }
        voice->stream_count = streams;
        DWORD first = 0;
        const DWORD dec_sz = (xma_decoder_size() + 15u) & ~15u;
        for (DWORD s = 0; s < streams; s++) {
            s_xma_stream &stream = voice->streams[s];
            stream.channels = format.Stream[s].ChannelCount;
            stream.first_channel = (BYTE)first;
            first += stream.channels;
            // Co-allocate decoder and exact channel sample buffer in one 16-byte-aligned block.
            BYTE *blk = (BYTE *)allocate(dec_sz + stream.channels * XMA_SAMPLES_PER_FRAME * (DWORD)sizeof(float));
            stream.decoder = (xma_decoder *)blk;
            stream.samples = blk != 0 ? (float *)(blk + dec_sz) : 0;
            if (stream.decoder == 0 || !xma_decoder_init(stream.decoder, format.Stream[s].SampleRate != 0 ?
                    format.Stream[s].SampleRate : rate, stream.channels)) {
                XAudioVoice_Release((IXAudioVoice *)voice);
                return E_OUTOFMEMORY;
            }
            stream.decoded_frame = -1;
        }
    }
    create_effects(voice, pInit->pEffectChain);
    set_outputs(voice, pInit->pVoiceOutput);
    if (voice->on_process != 0)
        active_source_add(voice);
    ensure_frame_capacity(g_voice_count);
    *ppVoice = (IXAudioSourceVoice *)voice;
    return S_OK;
}

HRESULT XAudioCreateSubmixVoice(LPCXAUDIOSUBMIXVOICEINIT pInit, IXAudioSubmixVoice **ppVoice)
{
    if (pInit == 0 || ppVoice == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = new_voice(k_voice_submix, pInit->Format.ChannelCount, pInit->pContext, pInit->pfnProcessCallback);
    if (voice == 0)
        return E_OUTOFMEMORY;
    voice->stage = pInit->SubmixStage;
    submix_insert_sorted(voice);
    create_effects(voice, pInit->pEffectChain);
    set_outputs(voice, pInit->pVoiceOutput);
    ensure_frame_capacity(g_submix_count);
    *ppVoice = (IXAudioSubmixVoice *)voice;
    return S_OK;
}

HRESULT XAudioGetMasteringVoice(IXAudioMasteringVoice **ppVoice)
{
    if (ppVoice == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    *ppVoice = (IXAudioMasteringVoice *)g_master;
    return S_OK;
}

ULONG XAudioVoice_AddRef(IXAudioVoice *pVoice)
{
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    return voice != 0 ? (ULONG)++voice->references : 0;
}

ULONG XAudioVoice_Release(IXAudioVoice *pVoice)
{
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || voice->type == k_voice_master)
        return 0;
    if (--voice->references != 0)
        return (ULONG)voice->references;
    if (g_trace && voice->type == k_voice_source && (voice->state & XAUDIOSOURCESTATE_STARTED))
        trace_end(voice, "release");
    if (voice->type == k_voice_source)
        active_source_remove(voice);
    else if (voice->type == k_voice_submix)
        submix_remove(voice);
    for (s_voice **link = &g_voices; *link != 0; link = &(*link)->next) {
        if (*link == voice) {
            *link = voice->next;
            if (g_voice_count > 0)
                g_voice_count--;
            break;
        }
    }
    // outputs of other voices that went to this one go nowhere now
    for (s_voice *other = g_voices; other != 0; other = other->next)
        for (DWORD r = 0; r < other->output_count; r++)
            if (other->route_heads[r].destination == voice)
                other->route_heads[r].destination = 0;
    voice->magic = 0;
    if (g_frame_active) {
        // the engine's frame may still hold it (a window): marked here, freed when the frame ends
        voice->next = g_released;
        g_released = voice;
    } else if (!voice->flushing) {
        free_voice(voice);
    }
    return 0;
}

HRESULT XAudioVoice_GetVoiceState(IXAudioVoice *pVoice, LPXAUDIOSOURCESTATE pState)
{
    if (pState == 0)
        return E_INVALIDARG;
    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    BYTE state = __atomic_load_n(&voice->state, __ATOMIC_RELAXED);
    if (__atomic_load_n(&voice->packet_count, __ATOMIC_RELAXED) < voice->max_packets)
        state |= XAUDIOSOURCESTATE_READYPACKET;
    *pState = state;
    return S_OK;
}

HRESULT XAudioVoice_GetVoiceType(IXAudioVoice *pVoice, LPXAUDIOVOICETYPE pType)
{
    if (pType == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    *pType = voice->type == k_voice_source ? XAUDIOVOICETYPE_SOURCE
             : voice->type == k_voice_submix ? XAUDIOVOICETYPE_SUBMIX : XAUDIOVOICETYPE_MASTERING;
    return S_OK;
}

HRESULT XAudioVoice_GetVoiceContext(IXAudioVoice *pVoice, LPVOID *ppContext)
{
    if (ppContext == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    *ppContext = voice->context;
    return S_OK;
}

HRESULT XAudioVoice_GetEffectState(IXAudioVoice *pVoice, XAUDIOVOICEFXINDEX EffectIndex, LPXAUDIOVOICEFXSTATE pEffectState)
{
    if (pEffectState == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || EffectIndex >= voice->effect_count)
        return E_INVALIDARG;
    *pEffectState = voice->effects[EffectIndex].enabled ? XAUDIOVOICEFXSTATE_ENABLED : 0;
    return S_OK;
}

HRESULT XAudioVoice_SetEffectState(IXAudioVoice *pVoice, XAUDIOVOICEFXINDEX EffectIndex, XAUDIOVOICEFXSTATE EffectState)
{
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || EffectIndex >= voice->effect_count)
        return E_INVALIDARG;
    voice->effects[EffectIndex].enabled = (EffectState & XAUDIOVOICEFXSTATE_ENABLED) != 0;
    return S_OK;
}

HRESULT XAudioVoice_GetEffectParam(IXAudioVoice *pVoice, XAUDIOVOICEFXINDEX EffectIndex, XAUDIOFXPARAMID ParamId,
    XAUDIOFXPARAMTYPE ParamType, LPXAUDIOFXPARAM pParam)
{
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || EffectIndex >= voice->effect_count)
        return E_INVALIDARG;
    IXAudioEffect *effect = voice->effects[EffectIndex].effect;
    return effect != 0 ? effect->GetParam(ParamId, ParamType, pParam) : S_OK;
}

HRESULT XAudioVoice_SetEffectParam(IXAudioVoice *pVoice, XAUDIOVOICEFXINDEX EffectIndex, XAUDIOFXPARAMID ParamId,
    XAUDIOFXPARAMTYPE ParamType, LPCXAUDIOFXPARAM pParam)
{
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || EffectIndex >= voice->effect_count)
        return E_INVALIDARG;
    IXAudioEffect *effect = voice->effects[EffectIndex].effect;
    return effect != 0 ? effect->SetParam(ParamId, ParamType, pParam) : S_OK; // an unregistered effect takes any
}

HRESULT XAudioVoice_SetVoiceOutput(IXAudioVoice *pVoice, LPCXAUDIOVOICEOUTPUT pVoiceOutput)
{
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || voice->type == k_voice_master)
        return E_INVALIDARG;
    set_outputs(voice, pVoiceOutput);
    return S_OK;
}

HRESULT XAudioVoice_SetVoiceOutputVolume(IXAudioVoice *pVoice, LPCXAUDIOVOICEOUTPUTVOLUME pVolume)
{
    if (pVolume == 0 || (pVolume->EntryCount != 0 && pVolume->paEntries == 0))
        return E_INVALIDARG;
    s_voice *voice = voice_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    __atomic_store_n(&voice->start_hold_frames, (BYTE)0, __ATOMIC_RELAXED);
    bool any_changed = false;
    s_route_entry *base = voice->routes;
    for (DWORD i = 0; i < pVolume->EntryCount; i++) {
        const XAUDIOVOICEOUTPUTVOLUMEENTRY &entry = pVolume->paEntries[i];
        if (entry.OutputVoiceIndex >= voice->output_count || entry.pVolume == 0 || entry.pVolume->paEntries == 0)
            continue;
        DWORD r = entry.OutputVoiceIndex;
        DWORD count = voice->route_heads[r].count;
        s_route_entry *entries = base + voice->route_heads[r].offset;
        for (DWORD k = 0; k < entry.pVolume->EntryCount; k++) {
            const XAUDIOCHANNELVOLUMEENTRY &volume = entry.pVolume->paEntries[k];
            float value = volume.Volume;
            if (volume.EntryIndex < count) {
                float prev = entries[volume.EntryIndex].volume;
                if (prev != value) {
                    __atomic_store(&entries[volume.EntryIndex].volume, &value, __ATOMIC_RELAXED);
                    any_changed = true;
                }
            }
        }
    }
    if (any_changed)
        InterlockedIncrement(&voice->routes_gen);
    return S_OK;
}

HRESULT XAudioSourceVoice_GetVoiceFormat(IXAudioSourceVoice *pVoice, LPXAUDIOSOURCEFORMAT pFormat)
{
    if (pFormat == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    *pFormat = voice->format;
    return S_OK;
}

HRESULT XAudioSubmixVoice_GetVoiceFormat(IXAudioSubmixVoice *pVoice, LPXAUDIOFORMAT pFormat)
{
    if (pFormat == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = voice_of(pVoice);
    if (voice == 0 || voice->type != k_voice_submix)
        return E_INVALIDARG;
    pFormat->UnionValue = 0;
    pFormat->SampleType = XAUDIOSAMPLETYPE_FLOAT;
    pFormat->ChannelCount = (XAUDIOCHANNEL)voice->channels;
    pFormat->SampleRate = k_frame_rate;
    return S_OK;
}

HRESULT XAudioMasteringVoice_GetVoiceFormat(IXAudioMasteringVoice *pVoice, LPXAUDIOFORMAT pFormat)
{
    if (pFormat == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    (void)pVoice;
    pFormat->UnionValue = 0;
    pFormat->SampleType = XAUDIOSAMPLETYPE_FLOAT;
    pFormat->ChannelCount = (XAUDIOCHANNEL)k_master_channels;
    pFormat->SampleRate = k_frame_rate;
    return S_OK;
}

HRESULT XAudioSourceVoice_SubmitPacket(IXAudioSourceVoice *pVoice, LPCXAUDIOPACKET pPacket, XAUDIOSUBMITPACKET Flags)
{
    if (pPacket == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    s_packet packet = {};
    packet.context = pPacket->pContext;
    packet.data = (const BYTE *)pPacket->pBuffer;
    packet.bytes = pPacket->BufferSize;
    packet.end = packet_samples(voice, pPacket->pBuffer, pPacket->BufferSize);
    packet.loops_left = pPacket->LoopCount;
    if (is_xma(voice)) {
        // XMA loop regions are bit offsets of frames (stream 0's), with subframes (128 samples) cut off the loop's
        // last frame and skipped at its first
        const XMALOOPREGION &loop = pPacket->XMALoop[0];
        packet.loop_begin = 0;
        packet.loop_end = packet.end;
        if (packet.loops_left != 0 && loop.LoopEnd > loop.LoopStart) {
            DWORD begin = xma_frame_sample(voice, packet.data, packet.bytes, loop.LoopStart, 0);
            DWORD end = xma_frame_sample(voice, packet.data, packet.bytes, loop.LoopEnd, packet.end);
            begin += loop.LoopSubframeSkip * XMA_SUBFRAME_SAMPLES;
            if (end < packet.end)
                end += (loop.LoopSubframeEnd + 1u) * XMA_SUBFRAME_SAMPLES;
            packet.loop_begin = begin;
            packet.loop_end = end < packet.end ? end : packet.end;
        }
    } else {
        packet.loop_begin = pPacket->LoopStart;
        packet.loop_end = pPacket->LoopLength != 0 ? pPacket->LoopStart + pPacket->LoopLength : packet.end;
        if (packet.loop_end > packet.end)
            packet.loop_end = packet.end;
    }
    return queue_packet(voice, packet, Flags);
}

HRESULT XAudioSourceVoice_SubmitSourceBuffer(IXAudioSourceVoice *pVoice, LPCXAUDIOSOURCEBUFFER pSourceBuffer,
    XAUDIOSUBMITPACKET Flags)
{
    if (pSourceBuffer == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    s_packet packet = {};
    packet.context = pSourceBuffer->pContext;
    packet.data = (const BYTE *)pSourceBuffer->pBuffer;
    packet.bytes = pSourceBuffer->BufferSize;
    DWORD total = packet_samples(voice, pSourceBuffer->pBuffer, pSourceBuffer->BufferSize);
    packet.end = pSourceBuffer->PlayEnd != 0 && pSourceBuffer->PlayEnd < total ? pSourceBuffer->PlayEnd : total;
    packet.position = pSourceBuffer->PlayBegin < packet.end ? pSourceBuffer->PlayBegin : packet.end;
    packet.loops_left = pSourceBuffer->LoopCount;
    packet.loop_begin = pSourceBuffer->LoopBegin;
    packet.loop_end = pSourceBuffer->LoopEnd < packet.end ? pSourceBuffer->LoopEnd : packet.end;
    return queue_packet(voice, packet, Flags);
}

HRESULT XAudioSourceVoice_FlushPackets(IXAudioSourceVoice *pVoice)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    flush_packets(voice);
    return S_OK;
}

HRESULT XAudioSourceVoice_FlushSourceBuffers(IXAudioSourceVoice *pVoice) { return XAudioSourceVoice_FlushPackets(pVoice); }

HRESULT XAudioSourceVoice_Start(IXAudioSourceVoice *pVoice, XAUDIOSTART Flags)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    voice->state &= ~(XAUDIOSOURCESTATE_STOPPING | XAUDIOSOURCESTATE_STARVED);
    if (voice->state & XAUDIOSOURCESTATE_STARTED)
        return S_OK;
    if (Flags & XAUDIOSTART_SYNCHRONIZED) {
        voice->state |= XAUDIOSOURCESTATE_SYNCHRONIZED;
        voice->start_hold_frames = 2;
    } else {
        voice->state |= XAUDIOSOURCESTATE_STARTING;
        voice->start_hold_frames = 0;
        active_source_add(voice);
        ensure_frame_capacity(g_active_src_count);
    }
    return S_OK;
}

HRESULT XAudioSourceVoice_Stop(IXAudioSourceVoice *pVoice, XAUDIOSTOP Flags)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    voice->state &= ~(XAUDIOSOURCESTATE_STARTING | XAUDIOSOURCESTATE_SYNCHRONIZED | XAUDIOSOURCESTATE_STARVED);
    if (Flags & XAUDIOSTOP_IMMEDIATE) {
        if (g_trace && (voice->state & XAUDIOSOURCESTATE_STARTED))
            trace_end(voice, "immediate");
        voice->state &= ~(XAUDIOSOURCESTATE_STARTED | XAUDIOSOURCESTATE_STOPPING);
        if (voice->on_process == 0)
            active_source_remove(voice);
    } else if (voice->state & XAUDIOSOURCESTATE_STARTED) {
        voice->state |= XAUDIOSOURCESTATE_STOPPING;
    } else if (voice->on_process == 0) {
        // Was only STARTING (cleared above) and not STARTED: remove from active source list.
        active_source_remove(voice);
    }
    return S_OK;
}

HRESULT XAudioSourceVoice_Discontinuity(IXAudioSourceVoice *pVoice)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    voice->state |= XAUDIOSOURCESTATE_DISCONTINUITY;
    return S_OK;
}

// The packet at the head of the queue continues from a new position: a sample (PCM), or the frame at a bit offset
// plus a sample into it (XMA). What was read ahead is dropped.
HRESULT XAudioSourceVoice_SetPacketPosition(IXAudioSourceVoice *pVoice, LPCXAUDIOPACKETPOSITION pPosition)
{
    if (pPosition == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || voice->packet_count == 0)
        return voice == 0 ? E_INVALIDARG : E_FAIL;
    s_packet &packet = voice->packets[voice->packet_head];
    DWORD position;
    if (is_xma(voice)) {
        position = xma_frame_sample(voice, packet.data, packet.bytes, pPosition->XMAPosition[0].ReadOffset, 0) +
                   pPosition->XMAPosition[0].SampleIndex;
    } else {
        position = pPosition->Position;
    }
    packet.position = position < packet.end ? position : packet.end;
    reset_fifo(voice);
    return S_OK;
}

HRESULT XAudioSourceVoice_GetPacketPosition(IXAudioSourceVoice *pVoice, LPXAUDIOPACKETPOSITION pPosition)
{
    if (pPosition == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || voice->packet_count == 0)
        return voice == 0 ? E_INVALIDARG : E_FAIL;
    const s_packet &packet = voice->packets[voice->packet_head];
    memset(pPosition, 0, sizeof(*pPosition));
    if (is_xma(voice)) {
        DWORD frame = packet.position / XMA_SAMPLES_PER_FRAME;
        xma_cursor cursor;
        xma_cursor_init(&cursor, packet.data, packet.bytes, 0);
        for (DWORD f = 0; f < frame && xma_cursor_skip_frame(&cursor) != 0; f++)
            ;
        pPosition->XMAPosition[0].ReadOffset = xma_cursor_tell_bits(&cursor);
        pPosition->XMAPosition[0].SampleIndex = (WORD)(packet.position % XMA_SAMPLES_PER_FRAME);
    } else {
        pPosition->Position = packet.position;
    }
    return S_OK;
}

HRESULT XAudioSourceVoice_GetStreamPosition(IXAudioSourceVoice *pVoice, LPDWORD pPosition)
{
    if (pPosition == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0)
        return E_INVALIDARG;
    *pPosition = voice->stream_position;
    return S_OK;
}

HRESULT XAudioSourceVoice_GetPacketLoopCount(IXAudioSourceVoice *pVoice, LPDWORD pLoopCount)
{
    if (pLoopCount == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || voice->packet_count == 0)
        return voice == 0 ? E_INVALIDARG : E_FAIL;
    *pLoopCount = voice->packets[voice->packet_head].loops_left;
    return S_OK;
}

HRESULT XAudioSourceVoice_SetPacketLoopCount(IXAudioSourceVoice *pVoice, DWORD LoopCount)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || voice->packet_count == 0)
        return voice == 0 ? E_INVALIDARG : E_FAIL;
    voice->packets[voice->packet_head].loops_left = LoopCount;
    return S_OK;
}

HRESULT XAudioSourceVoice_GetPacketContext(IXAudioSourceVoice *pVoice, LPVOID *ppContext)
{
    if (ppContext == 0)
        return E_INVALIDARG;
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || voice->packet_count == 0)
        return voice == 0 ? E_INVALIDARG : E_FAIL;
    *ppContext = voice->packets[voice->packet_head].context;
    return S_OK;
}

HRESULT XAudioSourceVoice_GetPitch(IXAudioSourceVoice *pVoice, LPXAUDIOPITCH pPitch)
{
    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0 || pPitch == 0)
        return E_INVALIDARG;
    __atomic_load(&voice->pitch, pPitch, __ATOMIC_RELAXED);
    return S_OK;
}

HRESULT XAudioSourceVoice_SetPitch(IXAudioSourceVoice *pVoice, XAUDIOPITCH Pitch)
{
    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    XAUDIOPITCH clamped = Pitch > voice->max_pitch ? voice->max_pitch : Pitch;
    XAUDIOPITCH current;
    __atomic_load(&voice->pitch, &current, __ATOMIC_RELAXED);
    if (current != clamped) {
        double scale = pow(2.0, (double)clamped);
        __atomic_store(&voice->pitch_scale, &scale, __ATOMIC_RELAXED);
        __atomic_store(&voice->pitch, &clamped, __ATOMIC_RELAXED);
    }
    return S_OK;
}

HRESULT XAudioSourceVoice_GetFrequencyScale(IXAudioSourceVoice *pVoice, LPXAUDIOFREQSCALE pScale)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || pScale == 0)
        return E_INVALIDARG;
    *pScale = voice->frequency_scale;
    return S_OK;
}

HRESULT XAudioSourceVoice_SetFrequencyScale(IXAudioSourceVoice *pVoice, XAUDIOFREQSCALE Scale)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || !(Scale > 0.0f))
        return E_INVALIDARG;
    voice->frequency_scale = Scale > 2.0f ? 2.0f : Scale;
    return S_OK;
}

HRESULT XAudioSourceVoice_GetVolume(IXAudioSourceVoice *pVoice, LPXAUDIOVOLUME pVolume)
{
    s_api_lock lock;
    s_voice *voice = source_of(pVoice);
    if (voice == 0 || pVolume == 0)
        return E_INVALIDARG;
    *pVolume = voice->volume;
    return S_OK;
}

HRESULT XAudioSourceVoice_SetVolume(IXAudioSourceVoice *pVoice, XAUDIOVOLUME Volume)
{
    s_voice *voice = source_of(pVoice); // (no API lock: a voice's own values)
    if (voice == 0)
        return E_INVALIDARG;
    __atomic_store(&voice->volume, &Volume, __ATOMIC_RELAXED);
    return S_OK;
}

// ---- X3DAudio ----
//
// The handle (X3DAUDIO_HANDLE, 20 bytes) keeps the speaker mask, its channel count and the speed of sound. The
// calculation follows the X3DAudio model: the volume, LFE, LPF and reverb curves of the emitter (or the documented
// defaults) at the normalized distance, the cone of a single-channel emitter, equal-power panning of each emitter
// channel between the two output speakers around its direction in the listener's frame (the center speaker left out
// with X3DAUDIO_CALCULATE_ZEROCENTER, the LFE channel fed by the LFE curve), the emitter-to-listener angle, and the
// doppler factor from the velocity components along the line between them.

} // extern "C"

namespace {

struct s_x3daudio_instance {
    UINT32 speaker_mask;
    UINT32 channel_count;
    FLOAT32 speed_of_sound;
    UINT32 magic;
    UINT32 reserved;
};
typedef char x3daudio_instance_fits[sizeof(s_x3daudio_instance) <= X3DAUDIO_HANDLE_BYTESIZE ? 1 : -1];

const UINT32 k_x3daudio_magic = 0x58334441; // 'X3DA'

struct s_vec { float x, y, z; };
s_vec vec(const X3DAUDIO_VECTOR &v) { s_vec r = {v.x, v.y, v.z}; return r; }
s_vec sub(s_vec a, s_vec b) { s_vec r = {a.x - b.x, a.y - b.y, a.z - b.z}; return r; }
float dot(s_vec a, s_vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
s_vec cross(s_vec a, s_vec b) { s_vec r = {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; return r; }
float length(s_vec a) { return sqrtf(dot(a, a)); }

float curve_at(const X3DAUDIO_DISTANCE_CURVE *curve, float distance, float default0, float default1)
{
    if (curve == 0 || curve->pPoints == 0 || curve->PointCount < 2) {
        float t = distance < 0.0f ? 0.0f : distance > 1.0f ? 1.0f : distance;
        return default0 + (default1 - default0) * t;
    }
    const X3DAUDIO_DISTANCE_CURVE_POINT *p = curve->pPoints;
    if (distance <= p[0].Distance)
        return p[0].DSPSetting;
    for (UINT32 i = 1; i < curve->PointCount; i++) {
        if (distance <= p[i].Distance) {
            float span = p[i].Distance - p[i - 1].Distance;
            float t = span > 0.0f ? (distance - p[i - 1].Distance) / span : 1.0f;
            return p[i - 1].DSPSetting + (p[i].DSPSetting - p[i - 1].DSPSetting) * t;
        }
    }
    return p[curve->PointCount - 1].DSPSetting;
}

// Default volume / LFE curve: inverse distance (the inverse square law in intensity), no attenuation up to 1.
float inverse_distance(float distance) { return distance <= 1.0f ? 1.0f : 1.0f / distance; }

// Speaker azimuths (radians clockwise from front) in mask order; LFE is marked by -1.
UINT32 speaker_azimuths(UINT32 mask, float *azimuths, UINT32 capacity)
{
    static const struct { UINT32 bit; float azimuth; } k_speakers[] = {
        {SPEAKER_FRONT_LEFT, -0.523598776f}, {SPEAKER_FRONT_RIGHT, 0.523598776f}, {SPEAKER_FRONT_CENTER, 0.0f},
        {SPEAKER_LOW_FREQUENCY, -1.0f}, {SPEAKER_BACK_LEFT, -2.443460953f}, {SPEAKER_BACK_RIGHT, 2.443460953f},
        {SPEAKER_FRONT_LEFT_OF_CENTER, -0.261799388f}, {SPEAKER_FRONT_RIGHT_OF_CENTER, 0.261799388f},
        {SPEAKER_BACK_CENTER, 3.141592654f}, {SPEAKER_SIDE_LEFT, -1.570796327f}, {SPEAKER_SIDE_RIGHT, 1.570796327f},
    };
    UINT32 count = 0;
    for (UINT32 i = 0; i < sizeof(k_speakers) / sizeof(k_speakers[0]) && count < capacity; i++)
        if (mask & k_speakers[i].bit)
            azimuths[count++] = k_speakers[i].azimuth;
    return count;
}

float wrap_angle(float a)
{
    while (a > 3.141592654f)
        a -= 6.283185307f;
    while (a < -3.141592654f)
        a += 6.283185307f;
    return a;
}

// Equal-power gains for a source at `azimuth` over the speakers (center excluded when zero_center).
void pan(float azimuth, const float *speakers, UINT32 count, bool zero_center, float gain, float *out)
{
    int left = -1, right = -1;
    float left_gap = 7.0f, right_gap = 7.0f;
    for (UINT32 i = 0; i < count; i++) {
        if (speakers[i] == -1.0f || (zero_center && speakers[i] == 0.0f))
            continue;
        float d = wrap_angle(speakers[i] - azimuth);
        if (d >= 0.0f && d < right_gap) { right_gap = d; right = (int)i; }
        if (d <= 0.0f && -d < left_gap) { left_gap = -d; left = (int)i; }
    }
    if (left < 0 && right < 0)
        return;
    if (left < 0 || right < 0 || left == right) {
        out[left >= 0 ? left : right] += gain;
        return;
    }
    float t = left_gap / (left_gap + right_gap);
    out[left] += gain * cosf(t * 1.570796327f);
    out[right] += gain * sinf(t * 1.570796327f);
}

} // namespace

extern "C" {

void X3DAudioInitialize(UINT32 SpeakerChannelMask, FLOAT32 SpeedOfSound, X3DAUDIO_HANDLE Instance)
{
    s_x3daudio_instance *instance = (s_x3daudio_instance *)Instance;
    memset(Instance, 0, X3DAUDIO_HANDLE_BYTESIZE);
    instance->speaker_mask = SpeakerChannelMask;
    UINT32 channels = 0;
    for (UINT32 bit = SpeakerChannelMask; bit != 0; bit &= bit - 1)
        channels++;
    instance->channel_count = channels;
    instance->speed_of_sound = SpeedOfSound;
    instance->magic = k_x3daudio_magic;
}

void X3DAudioCalculate(const X3DAUDIO_HANDLE Instance, const X3DAUDIO_LISTENER *pListener,
    const X3DAUDIO_EMITTER *pEmitter, UINT32 Flags, X3DAUDIO_DSP_SETTINGS *pDSPSettings)
{
    const s_x3daudio_instance *instance = (const s_x3daudio_instance *)Instance;
    if (pListener == 0 || pEmitter == 0 || pDSPSettings == 0 || instance->magic != k_x3daudio_magic)
        return;
    s_vec to_listener = sub(vec(pListener->Position), vec(pEmitter->Position));
    float distance = length(to_listener);
    pDSPSettings->EmitterToListenerDistance = distance;
    const float scaler = pEmitter->CurveDistanceScaler > 0.0f ? pEmitter->CurveDistanceScaler : 1.0f;
    const float normalized = distance / scaler;
    s_vec direction = distance > 0.0f ? s_vec{to_listener.x / distance, to_listener.y / distance, to_listener.z / distance}
                                      : s_vec{0.0f, 0.0f, 0.0f};

    // the cone of a single-channel emitter, by the angle between its front and the listener
    float cone_volume = 1.0f, cone_lpf = 1.0f, cone_reverb = 1.0f;
    float emitter_angle = 0.0f;
    if (distance > 0.0f) {
        float c = dot(vec(pEmitter->OrientFront), direction);
        emitter_angle = acosf(c < -1.0f ? -1.0f : c > 1.0f ? 1.0f : c);
    }
    if (pEmitter->pCone != 0 && pEmitter->ChannelCount == 1) {
        const X3DAUDIO_CONE &cone = *pEmitter->pCone;
        float inner = cone.InnerAngle * 0.5f, outer = cone.OuterAngle * 0.5f;
        float t = emitter_angle <= inner ? 0.0f : emitter_angle >= outer ? 1.0f
                  : (emitter_angle - inner) / (outer - inner > 0.0f ? outer - inner : 1.0f);
        cone_volume = cone.InnerVolume + (cone.OuterVolume - cone.InnerVolume) * t;
        cone_lpf = cone.InnerLPF + (cone.OuterLPF - cone.InnerLPF) * t;
        cone_reverb = cone.InnerReverb + (cone.OuterReverb - cone.InnerReverb) * t;
    }
    if (Flags & X3DAUDIO_CALCULATE_EMITTER_ANGLE)
        pDSPSettings->EmitterToListenerAngle = emitter_angle;

    if (Flags & X3DAUDIO_CALCULATE_MATRIX) {
        const UINT32 sources = pDSPSettings->SrcChannelCount, outputs = pDSPSettings->DstChannelCount;
        float *matrix = pDSPSettings->pMatrixCoefficients;
        float speakers[32];
        UINT32 speaker_count = speaker_azimuths(instance->speaker_mask, speakers, 32);
        if (speaker_count > outputs)
            speaker_count = outputs;
        float volume = (pEmitter->pVolumeCurve != 0 ? curve_at(pEmitter->pVolumeCurve, normalized, 1.0f, 0.0f)
                                                    : inverse_distance(normalized)) * cone_volume;
        float lfe = pEmitter->pLFECurve != 0 ? curve_at(pEmitter->pLFECurve, normalized, 1.0f, 0.0f)
                                             : inverse_distance(normalized);
        // the source's direction in the listener's frame: azimuth clockwise from front about the top axis
        s_vec front = vec(pListener->OrientFront), top = vec(pListener->OrientTop);
        s_vec right = cross(top, front);
        s_vec from_listener = {-direction.x, -direction.y, -direction.z};
        float azimuth = distance > 0.0f ? atan2f(dot(from_listener, right), dot(from_listener, front)) : 0.0f;
        bool inside = distance <= pEmitter->InnerRadius;
        for (UINT32 s = 0; matrix != 0 && s < sources; s++) {
            float row[32] = {0};
            float channel_azimuth = pEmitter->pChannelAzimuths != 0 && sources > 1 ? pEmitter->pChannelAzimuths[s] : 0.0f;
            if (sources > 1 && channel_azimuth >= X3DAUDIO_2PI) {
                for (UINT32 d = 0; d < speaker_count; d++)
                    if (speakers[d] == -1.0f)
                        row[d] = lfe;
            } else if (inside) {
                // within the inner radius the sound surrounds the listener: equal power on every speaker
                UINT32 used = 0;
                for (UINT32 d = 0; d < speaker_count; d++)
                    if (speakers[d] != -1.0f && !((Flags & X3DAUDIO_CALCULATE_ZEROCENTER) && speakers[d] == 0.0f))
                        used++;
                for (UINT32 d = 0; used != 0 && d < speaker_count; d++)
                    if (speakers[d] != -1.0f && !((Flags & X3DAUDIO_CALCULATE_ZEROCENTER) && speakers[d] == 0.0f))
                        row[d] = volume / sqrtf((float)used);
            } else {
                pan(wrap_angle(azimuth + channel_azimuth), speakers, speaker_count,
                    (Flags & X3DAUDIO_CALCULATE_ZEROCENTER) != 0, volume, row);
            }
            for (UINT32 d = 0; d < outputs; d++)
                matrix[sources * d + s] = d < 32 ? row[d] : 0.0f;
        }
    }
    if ((Flags & X3DAUDIO_CALCULATE_DELAY) && pDSPSettings->pDelayTimes != 0)
        for (UINT32 d = 0; d < pDSPSettings->DstChannelCount; d++)
            pDSPSettings->pDelayTimes[d] = 0.0f;
    if (Flags & X3DAUDIO_CALCULATE_LPF_DIRECT)
        pDSPSettings->LPFDirectCoefficient = curve_at(pEmitter->pLPFDirectCurve, normalized, 1.0f, 0.75f) * cone_lpf;
    if (Flags & X3DAUDIO_CALCULATE_LPF_REVERB)
        pDSPSettings->LPFReverbCoefficient = curve_at(pEmitter->pLPFReverbCurve, normalized, 0.75f, 0.75f) * cone_lpf;
    if (Flags & X3DAUDIO_CALCULATE_REVERB)
        pDSPSettings->ReverbLevel = curve_at(pEmitter->pReverbCurve, normalized, 1.0f, 0.0f) * cone_reverb;
    if (Flags & X3DAUDIO_CALCULATE_DOPPLER) {
        float speed = instance->speed_of_sound > 0.0f ? instance->speed_of_sound : X3DAUDIO_SPEED_OF_SOUND;
        float emitter_component = dot(vec(pEmitter->Velocity), direction);
        float listener_component = dot(vec(pListener->Velocity), direction);
        pDSPSettings->EmitterVelocityComponent = emitter_component;
        pDSPSettings->ListenerVelocityComponent = listener_component;
        float scale = pEmitter->DopplerScaler;
        if (scale <= 0.0f || distance == 0.0f) {
            pDSPSettings->DopplerFactor = 1.0f;
        } else {
            // moving towards each other raises the pitch; components are clamped below the speed of sound
            float e = scale * emitter_component, l = scale * listener_component;
            float limit = speed * 0.999f;
            e = e > limit ? limit : e < -limit ? -limit : e;
            l = l > limit ? limit : l < -limit ? -limit : l;
            pDSPSettings->DopplerFactor = (speed - l) / (speed - e);
        }
    }
}

} // extern "C"
