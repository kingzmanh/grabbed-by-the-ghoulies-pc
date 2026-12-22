#include <intrin.h>
/* Xbox DirectSound (XDK 5659) replacement: a software mixer (48 kHz stereo) on XAudio2.
 * Implements the C entry points the title's XACT engine calls: sound buffers (static PCM / Xbox ADPCM in
 * title memory), packet streams (XMediaObject), volume/pitch/mix-bin panning. EG/LFO/filters/I3DL2 are accepted
 * and ignored. Stream completion callbacks are delivered from DirectSoundDoWork on the caller's thread, as on Xbox. */
#include "common.h"
#include <xaudio2.h>
#include <vector>
#include <deque>
#include <math.h>
static LONGLONG qpc_ms(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return c.QuadPart * 1000 / f.QuadPart; }

#define DS_RATE 48000
#define STDC __stdcall

struct XWFX { WORD wFormatTag, nChannels; DWORD nSamplesPerSec, nAvgBytesPerSec; WORD nBlockAlign, wBitsPerSample, cbSize, wSamplesPerBlock; };
/* XMEDIAPACKET: the completion event and the context share one slot - with a stream callback it is the context handed to
 * the callback, without one it is the event to signal */
struct XPacket { void *pvBuffer; DWORD dwMaxSize; DWORD *pdwCompletedSize; DWORD *pdwStatus; union { HANDLE hCompletionEvent; void *pContext; }; LONGLONG *prtTimestamp; };
typedef void (STDC *XMO_CB)(void *streamCtx, void *packetCtx, DWORD status);

struct Voice {
    void **vtbl;              /* XMediaObject vtable (streams) - must be first */
    DWORD magic;
    int is_stream;
    LONG refs;
    XWFX fmt;
    /* buffer */
    uint8_t *data; DWORD bytes, own_mem;
    DWORD play_start, play_len, loop_start, loop_len;
    int playing, looping;
    double pos;               /* in sample frames, relative to data */
    /* stream */
    std::deque<XPacket> packets; DWORD pkt_pos; int paused; bool synch = false; XMO_CB cb; void *cb_ctx; DWORD max_packets;
    /* params */
    LONG volume, headroom, pitch;
    float gain_l, gain_r;
    LONG bins[32];
    /* adpcm block cache */
    int dec_block; short dec[2][64];
    DWORD st_packets, st_frames; float st_peak, st_gpeak;   /* debug stats */
    int use3d; LONG att3d, pitch3d; float az3d;            /* from the 3D calculator */
    LONG d3[9]; int has3d;                                   /* raw 3D voice data fields 1..8 */
    Voice *out; int mixin; float gain_main;                  /* submix routing (SetOutputBuffer / DSBCAPS_MIXIN) */
    std::vector<float> acc;
    float gain_rev;                                          /* bin 10 (I3DL2 send) level */
    int nslot; int slot_bin[8]; float slot_gl[8], slot_gr[8]; /* native-DSP path: per mixbin slot, weights for (l, r) */
    /* amplitude envelope (SetEG, DSEG_AMPLITUDE): times in 512-sample units at 48 kHz, levels 0..255 */
    int eg_on, eg_stage; DWORD eg_delay, eg_attack, eg_hold, eg_decay, eg_release; float eg_sustain, eg_gain, eg_t, eg_rel_k;
    int rel_stop;                                            /* releasing: 1 = stream flush, 2 = buffer stop when the envelope ends */
    int s_active, s_ending;                                  /* stream voice running / Discontinuity received (stop when drained) */
    int env_done;                                            /* CMcpxStream 0x2000: stopped by its release envelope; holds new packets until Flush */
    int nbin; LONG binlist[8];                               /* assigned bins in SetMixBins order (for GetVoiceProperties) */
};

extern "C" int g_verbose;
extern "C" { int gp_dsp_init(void); int gp_dsp_frame(const float in[32][32], float *out_lr); void gp_dsp_selftest(int frames); void gp_dsp_set_i3dl2(const void *listener); void gp_dsp_load_image(const void *img, uint32_t sz); }
static CRITICAL_SECTION g_ds_cs;
static std::vector<Voice *> g_voices;
struct Completion { XMO_CB cb; void *sctx, *pctx; DWORD status; };
static std::vector<Completion> g_completions;
static IXAudio2 *g_xa; static IXAudio2MasteringVoice *g_master; static IXAudio2SourceVoice *g_src;
static float g_master_vol = 1.0f;

/* ---------------- decoding ---------------- */
static const int ima_step[89] = { 7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767 };
static const int ima_idx[16] = { -1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8 };
static void adpcm_decode_block(const uint8_t *blk, int ch, short out[2][64]) {
    for (int c = 0; c < ch; c++) {
        int pred = (short)(blk[c * 4] | (blk[c * 4 + 1] << 8)), idx = blk[c * 4 + 2]; if (idx > 88) idx = 88;
        const uint8_t *d = blk + 4 * ch;
        int n = 0;
        for (int chunk = 0; chunk < 8; chunk++) {
            const uint8_t *p = d + (chunk * ch + c) * 4;
            for (int b = 0; b < 4; b++) for (int nib = 0; nib < 2; nib++) {
                int code = (p[b] >> (nib * 4)) & 15, step = ima_step[idx];
                int diff = step >> 3; if (code & 1) diff += step >> 2; if (code & 2) diff += step >> 1; if (code & 4) diff += step;
                if (code & 8) pred -= diff; else pred += diff;
                if (pred > 32767) pred = 32767; if (pred < -32768) pred = -32768;
                idx += ima_idx[code]; if (idx < 0) idx = 0; if (idx > 88) idx = 88;
                out[c][n++] = (short)pred;
            }
        }
    }
}
static DWORD frame_bytes(const XWFX &f) { return f.wFormatTag == 0x69 ? 0 : f.nChannels * (f.wBitsPerSample / 8); }
static DWORD total_frames(const XWFX &f, DWORD bytes) {
    if (f.wFormatTag == 0x69) return bytes / (36 * f.nChannels) * 64;
    DWORD fb = frame_bytes(f); return fb ? bytes / fb : 0;
}
/* fetch one frame (stereo float) at integer frame index from a data block */
static void fetch(Voice *v, const uint8_t *data, DWORD frame, float *l, float *r) {
    const XWFX &f = v->fmt;
    if (f.wFormatTag == 0x69) {
        int blk = frame / 64, k = frame % 64;
        if (blk != v->dec_block || data != (const uint8_t *)(uintptr_t)v->dec_block) {}
        static thread_local const uint8_t *last_ptr; static thread_local int last_blk = -1; static thread_local short cache[2][64]; static thread_local int last_ch;
        if (last_ptr != data || last_blk != blk || last_ch != f.nChannels) { adpcm_decode_block(data + blk * 36 * f.nChannels, f.nChannels, cache); last_ptr = data; last_blk = blk; last_ch = f.nChannels; }
        *l = cache[0][k] / 32768.f; *r = f.nChannels > 1 ? cache[1][k] / 32768.f : *l;
        return;
    }
    if (f.wBitsPerSample == 16) {
        const short *s = (const short *)data + frame * f.nChannels;
        *l = s[0] / 32768.f; *r = f.nChannels > 1 ? s[1] / 32768.f : *l;
    } else {
        const uint8_t *s = data + frame * f.nChannels;
        *l = (s[0] - 128) / 128.f; *r = f.nChannels > 1 ? (s[1] - 128) / 128.f : *l;
    }
}

/* Per-bin volume as the MCPX voice client computes it (CMcpxVoiceClient_SetVolume / 0x1CBDC1):
 * att[bin] = mixbin volume + voice volume - headroom (+ 3D terms for 3D voices), all in mB, clamped to -10000..0.
 * 3D terms: base = d1+d2; bins 6,7 (3D front) d7+d5+d3+base; bins 8,9 (3D rear) d7+d4+base; bin 2 d7+d6+d3+base;
 * bin 10 (reverb send) d8+base; other bins base. The stereo fold-down approximates the HRTF with panning. */
static LONG clamp_mb(LONG x) { return x < -10000 ? -10000 : x > 0 ? 0 : x; }
static LONG bin_att(const Voice *v, int b) {
    LONG V = v->volume - v->headroom, t = 0;
    if (v->use3d && v->has3d) {
        LONG base = clamp_mb(v->d3[1] + v->d3[2]);
        if (b == 6 || b == 7) t = clamp_mb(v->d3[7] + v->d3[5] + v->d3[3] + base);
        else if (b == 8 || b == 9) t = clamp_mb(v->d3[7] + v->d3[4] + base);
        else if (b == 2) t = clamp_mb(v->d3[7] + v->d3[6] + v->d3[3] + base);
        else if (b == 10) t = clamp_mb(v->d3[8] + base);
        else t = base;
    }
    return clamp_mb(v->bins[b] + V + t);
}
static void update_gains(Voice *v) {
    LONG V = v->volume - v->headroom;
    v->gain_main = V <= -10000 ? 0.f : powf(10.f, V / 2000.f);
    int d3on = v->use3d && v->has3d;
    LONG base = d3on ? clamp_mb(v->d3[1] + v->d3[2]) : 0;
    float pan = d3on ? sinf(v->az3d * 3.14159265f / 180.f) * 0.7f : 0.f;
    float L = 0, R = 0;
    for (int b = 0; b <= 10; b++) {
        if (v->bins[b] <= -10000) continue;
        LONG t = 0;
        if (d3on) {
            if (b == 6 || b == 7) t = clamp_mb(v->d3[7] + v->d3[5] + v->d3[3] + base);
            else if (b == 8 || b == 9) t = clamp_mb(v->d3[7] + v->d3[4] + base);
            else if (b == 2) t = clamp_mb(v->d3[7] + v->d3[6] + v->d3[3] + base);
            else if (b == 10) t = clamp_mb(v->d3[8] + base);
            else t = base;
        }
        LONG att = clamp_mb(v->bins[b] + V + t);
        if (att <= -10000) continue;
        float g = powf(10.f, att / 2000.f);
        switch (b) {
        case 0: L += g; break;
        case 1: R += g; break;
        case 2: L += g * 0.707f; R += g * 0.707f; break;
        case 3: L += g * 0.3f; R += g * 0.3f; break;                       /* LFE */
        case 4: L += g * 0.7f; break;
        case 5: R += g * 0.7f; break;
        case 6: L += g * sqrtf(1.f - pan); break;
        case 7: R += g * sqrtf(1.f + pan); break;
        case 8: L += g * 0.7f * sqrtf(1.f - pan); break;
        case 9: R += g * 0.7f * sqrtf(1.f + pan); break;
        case 10: break;                                                    /* I3DL2 send: goes to the reverb (gain_rev) */
        }
    }
    if (L > 1.4f) L = 1.4f; if (R > 1.4f) R = 1.4f;
    v->gain_l = L; v->gain_r = R;
    LONG ra = v->bins[10] > -10000 ? bin_att(v, 10) : -10000;
    v->gain_rev = ra <= -10000 ? 0.f : powf(10.f, ra / 2000.f);
    /* Voice-processor view (native DSP path): each assigned mixbin slot k gets channel (k % channels) at its own
     * attenuation; the GP program does the speaker mixdown, crosstalk and reverb. 3D voices: the HRTF stage feeds
     * the crosstalk bins, left ear -> 6/8, right ear -> 7/9 (azimuth panning stands in for the HRIR filter). */
    v->nslot = 0;
    int stereo = v->fmt.nChannels > 1;
    for (int k = 0; k < v->nbin && k < 8; k++) {
        int b = (int)v->binlist[k];
        if (b < 0 || b >= 32) continue;
        LONG att = bin_att(v, b);
        float g = att <= -10000 ? 0.f : powf(10.f, att / 2000.f);
        float gl = 0, gr = 0;
        if (d3on && b >= 6 && b <= 9) {
            float ear = (b == 6 || b == 8) ? sqrtf(1.f - pan) : sqrtf(1.f + pan);
            gl = g * ear * (stereo ? 0.5f : 1.f); gr = stereo ? gl : 0.f;
        } else if (stereo) { if (k & 1) gr = g; else gl = g; }
        else gl = g;
        v->slot_bin[v->nslot] = b; v->slot_gl[v->nslot] = gl; v->slot_gr[v->nslot] = gr; v->nslot++;
    }
}

/* ---------------- I3DL2 reverb ----------------
 * The MCPX DSP runs an I3DL2 reverb on mixbin 10 with the parameters from IDirectSound_SetI3DL2Listener.
 * This is a PC implementation of the I3DL2 model: room HF filter, diffusion allpasses, early reflections
 * (Reflections / ReflectionsDelay) and an 8-line feedback delay network for the late field
 * (Reverb / ReverbDelay / DecayTime / DecayHFRatio at HFReference, Density -> line lengths). */
struct I3DL2 { LONG lRoom, lRoomHF; float flRoomRolloff, flDecayTime, flDecayHFRatio; LONG lReflections; float flReflectionsDelay;
               LONG lReverb; float flReverbDelay, flDiffusion, flDensity, flHFReference; };
static I3DL2 g_rev_pending; static volatile LONG g_rev_dirty; static int g_rev_on;
static std::vector<float> g_rev_in;
static float lp_coef_for(float want, float w) {      /* one-pole lowpass coefficient a with |H(w)| = want */
    if (want >= 0.999f) return 0.f;
    float lo = 0.f, hi = 0.999f;
    for (int k = 0; k < 40; k++) { float a = 0.5f * (lo + hi), m = (1 - a) / sqrtf(1 - 2 * a * cosf(w) + a * a); if (m > want) lo = a; else hi = a; }
    return 0.5f * (lo + hi);
}
struct Reverb {
    enum { N = 8, MAXD = 48000, LMAX = 6000 };
    float line[N][LMAX]; int len[N], pos[N]; float g[N], lpa[N], lpz[N], inj[N];
    float pre[MAXD]; int prepos, er_d, late_d;
    float ap[4][1200]; int aplen[4], appos[4]; float apg;
    float hfa, hfz, room_g, er_g, late_g;
    void set(const I3DL2 &p) {
        static const float ms[N] = { 29.7f, 37.1f, 41.1f, 43.7f, 53.0f, 59.9f, 67.7f, 73.3f };
        float dens = 0.5f + 0.5f * (p.flDensity < 0 || p.flDensity > 100 ? 1.f : p.flDensity / 100.f);
        float T = p.flDecayTime < 0.1f ? 0.1f : p.flDecayTime > 20.f ? 20.f : p.flDecayTime;
        float hr = p.flDecayHFRatio < 0.1f ? 0.1f : p.flDecayHFRatio > 2.f ? 2.f : p.flDecayHFRatio;
        float fhf = p.flHFReference > 20.f && p.flHFReference < 20000.f ? p.flHFReference : 5000.f;
        float w = 2.f * 3.14159265f * fhf / DS_RATE;
        for (int i = 0; i < N; i++) {
            len[i] = (int)(ms[i] * dens * DS_RATE / 1000.f); if (len[i] >= LMAX) len[i] = LMAX - 1;
            if (pos[i] >= len[i]) pos[i] = 0;
            float sec = (float)len[i] / DS_RATE;
            g[i] = powf(10.f, -3.f * sec / T);
            lpa[i] = lp_coef_for(powf(10.f, -3.f * sec / (T * hr)) / g[i], w);
            inj[i] = sqrtf(1.f - g[i] * g[i]) * 0.5f;   /* keeps late energy ~independent of decay time */
        }
        hfa = lp_coef_for(powf(10.f, (p.lRoomHF > 0 ? 0 : p.lRoomHF) / 2000.f), w);
        static const int apl[4] = { 142, 107, 379, 277 };
        for (int i = 0; i < 4; i++) { aplen[i] = apl[i] * 2; if (appos[i] >= aplen[i]) appos[i] = 0; }
        apg = 0.15f + 0.55f * (p.flDiffusion < 0 || p.flDiffusion > 100 ? 1.f : p.flDiffusion / 100.f);
        float rd = p.flReflectionsDelay < 0 ? 0 : p.flReflectionsDelay > 0.3f ? 0.3f : p.flReflectionsDelay;
        float vd = p.flReverbDelay < 0 ? 0 : p.flReverbDelay > 0.1f ? 0.1f : p.flReverbDelay;
        er_d = (int)(rd * DS_RATE); late_d = (int)((rd + vd) * DS_RATE); if (late_d >= MAXD - 800) late_d = MAXD - 800;
        room_g = p.lRoom <= -10000 ? 0.f : powf(10.f, (p.lRoom > 0 ? 0 : p.lRoom) / 2000.f);
        er_g = p.lReflections <= -10000 ? 0.f : powf(10.f, (p.lReflections > 1000 ? 1000 : p.lReflections) / 2000.f);
        late_g = p.lReverb <= -10000 ? 0.f : powf(10.f, (p.lReverb > 2000 ? 2000 : p.lReverb) / 2000.f);
    }
    void process(const float *in, float *out, int n) {
        for (int t = 0; t < n; t++) {
            float x = in[t] * room_g;
            hfz = (1 - hfa) * x + hfa * hfz; x = hfz;
            pre[prepos] = x;
            float e0 = pre[(prepos - er_d + MAXD) % MAXD], e1 = pre[(prepos - er_d - 211 + MAXD) % MAXD];
            float e2 = pre[(prepos - er_d - 487 + MAXD) % MAXD], e3 = pre[(prepos - er_d - 733 + MAXD) % MAXD];
            float erl = (e0 * 0.6f + e2 * 0.4f) * er_g, err = (e1 * 0.6f + e3 * 0.4f) * er_g;
            float d = pre[(prepos - late_d + MAXD) % MAXD];
            for (int k = 0; k < 4; k++) { float *b = ap[k]; int &q = appos[k]; float z = b[q]; float y = -apg * d + z; b[q] = d + apg * y; d = y; if (++q >= aplen[k]) q = 0; }
            prepos = (prepos + 1) % MAXD;
            float o[N], sum = 0;
            for (int i = 0; i < N; i++) { o[i] = line[i][pos[i]]; sum += o[i]; }
            float h = sum * (2.f / N), ll = 0, rr = 0;
            for (int i = 0; i < N; i++) {
                float fb = (o[i] - h) * g[i];                       /* Householder feedback, per-line decay */
                lpz[i] = (1 - lpa[i]) * fb + lpa[i] * lpz[i];       /* HF decay */
                line[i][pos[i]] = lpz[i] + d * inj[i];
                if (++pos[i] >= len[i]) pos[i] = 0;
                if (i & 1) rr += o[i]; else ll += o[i];
            }
            out[t * 2] += erl + ll * 0.5f * late_g;
            out[t * 2 + 1] += err + rr * 0.5f * late_g;
        }
    }
};
static Reverb *g_reverb;

/* ---------------- envelope ----------------
 * MCPX amplitude EG: delay -> attack (linear 0..1) -> hold -> decay (to sustain) -> sustain -> release (to 0).
 * XACT starts it with mode DELAY and stops voices with FlushEx/StopEx(ENVELOPE), which runs the release
 * while the queued audio keeps playing; the voice is flushed/stopped when the release reaches zero. */
enum { EG_OFF, EG_DELAY, EG_ATTACK, EG_HOLD, EG_DECAY, EG_SUSTAIN, EG_RELEASE, EG_DONE };
static inline float eg_len(DWORD units) { return (float)units * 512.f; }
static inline void eg_step(Voice *v) {
    switch (v->eg_stage) {
    case EG_DELAY: v->eg_gain = 0.f; if (++v->eg_t >= eg_len(v->eg_delay)) { v->eg_stage = EG_ATTACK; v->eg_t = 0; } break;
    case EG_ATTACK: if (!v->eg_attack) { v->eg_gain = 1.f; v->eg_stage = EG_HOLD; v->eg_t = 0; break; }
        v->eg_gain = ++v->eg_t / eg_len(v->eg_attack); if (v->eg_gain >= 1.f) { v->eg_gain = 1.f; v->eg_stage = EG_HOLD; v->eg_t = 0; } break;
    case EG_HOLD: v->eg_gain = 1.f; if (++v->eg_t >= eg_len(v->eg_hold)) { v->eg_stage = EG_DECAY; v->eg_t = 0; } break;
    case EG_DECAY: if (!v->eg_decay) { v->eg_gain = v->eg_sustain; v->eg_stage = EG_SUSTAIN; break; }
        v->eg_gain = 1.f - (1.f - v->eg_sustain) * (++v->eg_t / eg_len(v->eg_decay)); if (v->eg_gain <= v->eg_sustain) { v->eg_gain = v->eg_sustain; v->eg_stage = EG_SUSTAIN; } break;
    case EG_SUSTAIN: v->eg_gain = v->eg_sustain; break;
    /* MCPX release: exponential decay of the current level to -60 dB (e^-6.91) over rate x 512 samples (as xemu's vp.c);
     * a linear ramp kept a stopped voice loud for most of the release (pause-screen music audibly overlapped the
     * resumed level music, more copies with every quick pause/unpause) */
    case EG_RELEASE: if (!v->eg_release || ++v->eg_t >= eg_len(v->eg_release)) { v->eg_gain = 0.f; v->eg_stage = EG_DONE; } else v->eg_gain *= v->eg_rel_k; break;
    default: break;
    }
}
static void eg_finish(Voice *v);   /* defined after flush_stream */
/* start the release; returns 0 when there is no envelope to run (caller stops immediately) */
static int eg_begin_release(Voice *v, int stop_kind) {
    if (!v->eg_on || !v->eg_release || v->eg_stage == EG_OFF) return 0;
    if (v->eg_stage != EG_RELEASE) { v->eg_stage = EG_RELEASE; v->eg_t = 0; v->eg_rel_k = expf(-6.91f / eg_len(v->eg_release)); }
    v->rel_stop = stop_kind;
    return 1;
}

/* ---------------- mixer ---------------- */
static inline bool voice_alive(Voice *t) { for (Voice *x : g_voices) if (x == t) return true; return false; }
static int g_native_dsp;                       /* 1 = mixbins -> native GP DSP program (gp_dsp.c) */
static float g_bins[32][480];
static float g_sfx_gain = 1.f;                 /* Audio > Effects/voices boost, updated once per mix */
static inline void emit(Voice *v, float *out, int i, float l, float r) {
    if (v->eg_on) { eg_step(v); l *= v->eg_gain; r *= v->eg_gain; }
    if (v->fmt.nChannels == 1 && v->fmt.nSamplesPerSec <= 24000) { l *= g_sfx_gain; r *= g_sfx_gain; }
    { static int solo = -1; if (solo < 0) solo = ini_int(L"debug", L"solo_submix", 0);       /* debug: hear only submix-routed voices */
      if (solo && !v->out) { l = r = 0.f; } }
    if (g_native_dsp) {
        if (v->out && v->out->mixin && i < (int)v->out->acc.size()) v->out->acc[i] += 0.5f * (l + r) * v->gain_main;
        for (int k = 0; k < v->nslot; k++) {
            if (v->slot_bin[k] == 10 && !g_cfg.reverb) continue;   /* Audio > Room reverb off: no I3DL2 send */
            g_bins[v->slot_bin[k]][i] += l * v->slot_gl[k] + r * v->slot_gr[k];
        }
        float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r); if (a > v->st_peak) v->st_peak = a; v->st_frames++;
        return;
    }
    if (v->out && v->out->mixin && i < (int)v->out->acc.size()) { v->out->acc[i] += 0.5f * (l + r) * v->gain_main; }   /* main path into the submix voice */
    out[i * 2] += l * v->gain_l; out[i * 2 + 1] += r * v->gain_r;       /* own bins (direct or sends) */
    if (v->gain_rev > 0.f) g_rev_in[i] += 0.5f * (l + r) * v->gain_rev;
    float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r); if (a > v->st_peak) v->st_peak = a; v->st_frames++;
}
static void mix(float *out, int frames) {
    memset(out, 0, frames * 2 * sizeof(float));
    if (g_native_dsp) memset(g_bins, 0, sizeof g_bins);
    g_sfx_gain = powf(10.f, g_cfg.sfx_boost / 20.f);
    EnterCriticalSection(&g_ds_cs);
    for (Voice *v : g_voices) if (v->mixin) { if ((int)v->acc.size() < frames) v->acc.resize(frames); memset(v->acc.data(), 0, frames * sizeof(float)); }
    if ((int)g_rev_in.size() < frames) g_rev_in.resize(frames);
    memset(g_rev_in.data(), 0, frames * sizeof(float));
    if (g_rev_dirty) { if (!g_reverb) g_reverb = (Reverb *)calloc(1, sizeof(Reverb)); if (g_reverb) g_reverb->set(g_rev_pending); g_rev_on = 1; g_rev_dirty = 0; }
    for (Voice *v : g_voices) {
        if (v->mixin) continue;
        if (v->out && !voice_alive(v->out)) v->out = nullptr;
        LONG xp = v->out ? v->out->pitch + (v->out->use3d ? v->out->pitch3d : 0) : 0;   /* submix pitch + doppler */
        if (v->is_stream) {
            if (v->paused || v->env_done) continue;
            if (v->packets.empty()) { if (v->s_ending) { v->s_active = 0; v->s_ending = 0; } continue; }
            v->s_active = 1;
            double step = pow(2.0, (v->pitch + (v->use3d ? v->pitch3d : 0) + xp) / 4096.0);
            for (int i = 0; i < frames && !v->packets.empty(); i++) {
                XPacket &p = v->packets.front();
                DWORD nfr = total_frames(v->fmt, p.dwMaxSize);
                DWORD fi = (DWORD)v->pos;
                if (fi >= nfr) {
                    if (p.pdwCompletedSize) *p.pdwCompletedSize = p.dwMaxSize;
                    if (p.pdwStatus) *p.pdwStatus = 0;
                    if (v->cb) g_completions.push_back({ v->cb, v->cb_ctx, p.pContext, 0 });
                    else if (p.hCompletionEvent) SetEvent(p.hCompletionEvent);
                    v->packets.pop_front(); v->pos -= nfr; if (v->pos < 0) v->pos = 0;
                    if (v->packets.empty() && v->s_ending) { v->s_active = 0; v->s_ending = 0; }
                    i--; continue;
                }
                /* linear interpolation between this frame and the next (which may start the next packet):
                 * nearly every title sound is 22.05 kHz, and a sample-and-hold resample to 48 kHz is harsh and buzzy */
                float l, r, l2, r2, fr = (float)(v->pos - fi);
                fetch(v, (const uint8_t *)p.pvBuffer, fi, &l, &r);
                if (fi + 1 < nfr) fetch(v, (const uint8_t *)p.pvBuffer, fi + 1, &l2, &r2);
                else if (v->packets.size() > 1) fetch(v, (const uint8_t *)v->packets[1].pvBuffer, 0, &l2, &r2);
                else { l2 = l; r2 = r; }
                emit(v, out, i, l + (l2 - l) * fr, r + (r2 - r) * fr);
                v->pos += step;
            }
            continue;
        }
        if (!v->playing || !v->data) continue;
        double step = pow(2.0, (v->pitch + (v->use3d ? v->pitch3d : 0) + xp) / 4096.0);
        DWORD total = total_frames(v->fmt, v->bytes);
        DWORD pstart = total_frames(v->fmt, v->play_start), pend = v->play_len ? pstart + total_frames(v->fmt, v->play_len) : total;
        DWORD lstart = total_frames(v->fmt, v->loop_start), lend = v->loop_len ? lstart + total_frames(v->fmt, v->loop_len) : pend;
        if (pend > total) pend = total; if (lend > total) lend = total;
        for (int i = 0; i < frames; i++) {
            DWORD fi = (DWORD)v->pos;
            DWORD end = v->looping ? lend : pend;
            if (fi >= end) {
                if (v->looping && lend > lstart) { v->pos = lstart + (v->pos - end); fi = (DWORD)v->pos; if (fi >= lend) fi = lstart; }
                else { v->playing = 0; break; }
            }
            float l, r, l2, r2, fr = (float)(v->pos - fi);
            fetch(v, v->data, fi, &l, &r);
            DWORD nx = fi + 1;
            if (nx >= end) nx = (v->looping && lend > lstart) ? lstart : fi;
            fetch(v, v->data, nx, &l2, &r2);
            emit(v, out, i, l + (l2 - l) * fr, r + (r2 - r) * fr);
            v->pos += step;
        }
    }
    for (size_t k = 0; k < g_voices.size(); k++) { Voice *v = g_voices[k]; if (v->rel_stop && (v->eg_stage == EG_DONE || (v->rel_stop == 1 ? v->packets.empty() : !v->playing))) eg_finish(v); }
    /* submix voices: their summed input through their own (3D) bins */
    if (g_native_dsp) {
        /* submix voices read their summed input and output it through their own (3D) slots */
        if (g_verbose) {   /* stage energies: submix inputs and the bins they feed */
            static double eacc, eb[11]; static int cnt;
            for (Voice *v : g_voices) if (v->mixin) for (int i = 0; i < frames; i++) eacc += v->acc[i] * v->acc[i];
            for (int b = 0; b <= 10; b++) for (int i = 0; i < frames; i++) eb[b] += g_bins[b][i] * g_bins[b][i];
            if (++cnt % 400 == 0) {
                char t[300]; int k = 0; for (int b = 0; b <= 10; b++) k += sprintf(t + k, " %d:%.3g", b, eb[b]);
                int nm = 0; for (Voice *v : g_voices) if (v->mixin) nm++;
                LOG("mix: 4s submix input energy %.3g (%d submix voices); source bins%s", eacc, nm, t);
                eacc = 0; memset(eb, 0, sizeof eb);
            }
        }
        for (Voice *v : g_voices) if (v->mixin)
            for (int k = 0; k < v->nslot; k++) { float g = v->slot_gl[k] + v->slot_gr[k]; if (g == 0.f || (v->slot_bin[k] == 10 && !g_cfg.reverb)) continue; float *d = g_bins[v->slot_bin[k]]; for (int i = 0; i < frames; i++) d[i] += v->acc[i] * g; }
        LeaveCriticalSection(&g_ds_cs);
        /* the GP program: 32-sample frames, mixbins in, speaker mix (with crosstalk and I3DL2 reverb) out */
        static float blk[32][32];
        for (int f0 = 0; f0 + 32 <= frames; f0 += 32) {
            for (int b = 0; b < 32; b++) memcpy(blk[b], &g_bins[b][f0], 32 * sizeof(float));
            gp_dsp_frame(blk, out + f0 * 2);
        }
        goto post_mix;
    }
    for (Voice *v : g_voices) if (v->mixin) {
        float gl = v->gain_l, gr = v->gain_r;
        if (gl == 0 && gr == 0) continue;
        for (int i = 0; i < frames; i++) { float x = v->acc[i]; out[i * 2] += x * gl; out[i * 2 + 1] += x * gr; }
    }
    for (Voice *v : g_voices) if (v->mixin && v->gain_rev > 0.f) for (int i = 0; i < frames; i++) g_rev_in[i] += v->acc[i] * v->gain_rev;
    if (g_rev_on && g_reverb && g_cfg.reverb) g_reverb->process(g_rev_in.data(), out, frames);
    LeaveCriticalSection(&g_ds_cs);
post_mix:
    {   /* [debug] audio_dump=N: write the first N seconds of the mix (pre master volume) to audio_dump.wav */
        static int secs = -1; static FILE *wf; static DWORD written;
        if (secs < 0) { secs = ini_int(L"debug", L"audio_dump", 0); if (secs) { wf = fopen("audio_dump.wav", "wb"); if (wf) { uint8_t h[44] = { 0 }; fwrite(h, 1, 44, wf); LOG("audio_dump start t=%lld", qpc_ms()); } } }
        if (wf) {
            for (int i = 0; i < frames * 2; i++) { float x = out[i]; x = x > 1 ? 1 : x < -1 ? -1 : x; short q = (short)(x * 32767); fwrite(&q, 2, 1, wf); }
            written += frames * 4;
            if (written >= (DWORD)secs * DS_RATE * 4) {
                uint8_t h[44]; memcpy(h, "RIFF", 4); *(DWORD *)(h + 4) = 36 + written; memcpy(h + 8, "WAVEfmt ", 8); *(DWORD *)(h + 16) = 16;
                *(WORD *)(h + 20) = 1; *(WORD *)(h + 22) = 2; *(DWORD *)(h + 24) = DS_RATE; *(DWORD *)(h + 28) = DS_RATE * 4; *(WORD *)(h + 32) = 4; *(WORD *)(h + 34) = 16;
                memcpy(h + 36, "data", 4); *(DWORD *)(h + 40) = written; fseek(wf, 0, SEEK_SET); fwrite(h, 1, 44, wf); fclose(wf); wf = NULL; LOG("audio dump written");
            }
        }
    }
    static float peak; static int nmix, active;
    for (int i = 0; i < frames * 2; i++) {
        float s = out[i] * (g_cfg.volume / 100.0f), a = s < 0 ? -s : s; if (a > peak) peak = a;
        if (a > 0.8f) { float o = 0.8f + 0.2f * tanhf((a - 0.8f) / 0.2f); s = s < 0 ? -o : o; }   /* soft limiter */
        out[i] = s;
    }
    if (++nmix % 3000 == 0 && ini_int(L"debug", L"verbose", 0)) { int act = 0; EnterCriticalSection(&g_ds_cs); for (Voice *v : g_voices) if (v->is_stream ? (!v->paused && !v->packets.empty()) : v->playing) act++; LeaveCriticalSection(&g_ds_cs);
        LOG("audio: %d voices, %d active, peak %.3f", (int)g_voices.size(), act, peak); peak = 0;
        EnterCriticalSection(&g_ds_cs);
        for (Voice *v : g_voices) if (v->st_packets || v->playing || v->mixin) {
            char b[200]; int k = 0; for (int i = 0; i < 12; i++) if (v->bins[i] > -10000) k += sprintf(b + k, "%d:%ld ", i, v->bins[i]); b[k] = 0;
            LOG("  voice %p %s fmt=%u ch=%u rate=%lu vol=%ld hr=%ld pitch=%ld p3d=%ld 3d=%d out=%p pkts=%lu frames=%lu peak=%.3f q=%d g=%.3f/%.3f/%.3f bins %s", v, v->is_stream ? "S" : v->mixin ? "M" : "B",
                v->fmt.wFormatTag, v->fmt.nChannels, v->fmt.nSamplesPerSec, v->volume, v->headroom, v->pitch, v->pitch3d, v->use3d && v->has3d, (void *)v->out, v->st_packets, v->st_frames, v->st_peak, (int)v->packets.size(), v->gain_main, v->gain_l, v->gain_r, b);
            v->st_packets = v->st_frames = 0; v->st_peak = v->st_gpeak = 0;
        }
        LeaveCriticalSection(&g_ds_cs); }
}

static DWORD WINAPI mixer_thread(void *) {
    const int FR = 480; static float bufs[6][FR * 2]; int next = 0;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
        XAUDIO2_VOICE_STATE st; g_src->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
        if (st.BuffersQueued < 4) {
            mix(bufs[next], FR);
            XAUDIO2_BUFFER b = {}; b.AudioBytes = FR * 2 * sizeof(float); b.pAudioData = (BYTE *)bufs[next];
            g_src->SubmitSourceBuffer(&b);
            next = (next + 1) % 6;
        } else Sleep(2);
    }
}

static void ds_init() {
    static int done; if (done) return; done = 1;
    InitializeCriticalSection(&g_ds_cs);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(XAudio2Create(&g_xa, 0, XAUDIO2_DEFAULT_PROCESSOR)) || FAILED(g_xa->CreateMasteringVoice(&g_master, 2, DS_RATE))) { LOG("XAudio2 init failed - audio disabled"); return; }
    WAVEFORMATEX wf = {}; wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; wf.nChannels = 2; wf.nSamplesPerSec = DS_RATE; wf.wBitsPerSample = 32;
    wf.nBlockAlign = 8; wf.nAvgBytesPerSec = DS_RATE * 8;
    g_xa->CreateSourceVoice(&g_src, &wf, 0, 2.0f);
    g_src->Start();
    wchar_t ini[MAX_PATH]; swprintf(ini, MAX_PATH, L"%s\\" GAME_INI, g_exe_dir);
    g_master_vol = GetPrivateProfileIntW(L"audio", L"volume", 100, ini) / 100.0f;
    g_native_dsp = GetPrivateProfileIntW(L"audio", L"native_dsp", 1, ini) && gp_dsp_init();
    LOG("audio: %s", g_native_dsp ? "native GP DSP program (the title's own effects image)" : "legacy fold-down mixer");
    CloseHandle(CreateThread(NULL, 0, mixer_thread, NULL, 0, NULL));
    LOG("audio: XAudio2 mixer running (48 kHz stereo)");
}

/* ---------------- voices ---------------- */
static LONG calc_pitch(DWORD freq) { return freq ? (LONG)lrint(4096.0 * log2((double)freq / DS_RATE)) : 0; }
static void set_format(Voice *v, const XWFX *f) {
    if (!f) return;
    memset(&v->fmt, 0, sizeof(v->fmt));
    memcpy(&v->fmt, f, f->wFormatTag == 0x69 ? sizeof(XWFX) : 18);
    v->pitch = calc_pitch(f->nSamplesPerSec);
}
static void log_bins(const char *what, Voice *v, const DWORD *mb) {
    static int n; if (!mb || n++ > 60 || !ini_int(L"debug", L"verbose", 0)) return;
    char line[400]; int k = 0; const LONG *pairs = (const LONG *)(uintptr_t)mb[1];
    for (DWORD i = 0; i < mb[0] && i < 12 && pairs; i++) k += sprintf(line + k, "%ld:%ld ", pairs[i * 2], pairs[i * 2 + 1]);
    line[k] = 0; LOG("ds: %s %p fmt=%u ch=%u rate=%lu bins %s", what, v, v->fmt.wFormatTag, v->fmt.nChannels, v->fmt.nSamplesPerSec, line);
}
static void set_mixbins(Voice *v, const DWORD *mb) {
    log_bins("mixbins", v, mb);
    for (int i = 0; i < 32; i++) v->bins[i] = -10000;
    v->nbin = 0;
    if (!mb) { v->bins[0] = v->bins[1] = 0; v->binlist[0] = 0; v->binlist[1] = 1; v->nbin = 2; update_gains(v); return; }
    DWORD n = mb[0]; const LONG *pairs = (const LONG *)(uintptr_t)mb[1];
    for (DWORD i = 0; i < n && pairs; i++) { DWORD bin = pairs[i * 2]; if (bin < 32) { v->bins[bin] = pairs[i * 2 + 1]; if (v->nbin < 8) v->binlist[v->nbin++] = bin; } }
    update_gains(v);
}
static Voice *new_voice(int stream) {
    Voice *v = new Voice(); v->vtbl = nullptr; v->magic = 0x43564F56; v->is_stream = stream; v->refs = 1;
    v->data = nullptr; v->bytes = v->own_mem = 0; v->play_start = v->play_len = v->loop_start = v->loop_len = 0;
    v->playing = v->looping = 0; v->pos = 0; v->pkt_pos = 0; v->paused = 0; v->cb = nullptr; v->cb_ctx = nullptr; v->max_packets = 8;
    v->volume = 0; v->headroom = 0; v->pitch = 0; v->dec_block = -1;
    memset(&v->fmt, 0, sizeof(v->fmt));
    for (int i = 0; i < 32; i++) v->bins[i] = -10000; v->bins[0] = v->bins[1] = 0;
    v->nbin = 2; v->binlist[0] = 0; v->binlist[1] = 1;
    v->eg_on = 0; v->eg_stage = 0; v->eg_gain = 1.f; v->rel_stop = 0; v->s_active = v->s_ending = 0; v->env_done = 0;
    update_gains(v);
    EnterCriticalSection(&g_ds_cs); g_voices.push_back(v); LeaveCriticalSection(&g_ds_cs);
    return v;
}
static void release_voice(Voice *v) {
    if (InterlockedDecrement(&v->refs) > 0) return;
    { static int nl; if (nl++ < 150 && ini_int(L"debug", L"verbose", 0)) {
        char b[200]; int k = 0; for (int i = 0; i < 12; i++) if (v->bins[i] > -10000) k += sprintf(b + k, "%d:%ld ", i, v->bins[i]); b[k] = 0;
        LOG("ds: voice end %s fmt=%u ch=%u rate=%lu vol=%ld hr=%ld pitch=%ld pkts=%lu frames=%lu peak=%.3f gainpeak=%.3f paused=%d bins %s",
            v->is_stream ? "stream" : "buffer", v->fmt.wFormatTag, v->fmt.nChannels, v->fmt.nSamplesPerSec, v->volume, v->headroom, v->pitch,
            v->st_packets, v->st_frames, v->st_peak, v->st_gpeak, v->paused, b); } }
    EnterCriticalSection(&g_ds_cs);
    for (size_t i = 0; i < g_voices.size(); i++) if (g_voices[i] == v) { g_voices.erase(g_voices.begin() + i); break; }
    for (Voice *x : g_voices) if (x->out == v) x->out = nullptr;
    LeaveCriticalSection(&g_ds_cs);
    if (v->own_mem && v->data) free(v->data);
    delete v;
}

/* ---------------- XMediaObject vtable for streams ---------------- */
static ULONG STDC xmo_AddRef(Voice *v) { return InterlockedIncrement(&v->refs); }
static ULONG STDC xmo_Release(Voice *v) { LONG r = v->refs - 1; release_voice(v); return r; }
static HRESULT STDC xmo_GetInfo(Voice *v, DWORD *info) { info[0] = 0; info[1] = v->fmt.nBlockAlign ? v->fmt.nBlockAlign : 4; info[2] = 0; info[3] = 0; return 0; }
static HRESULT STDC xmo_GetStatus(Voice *v, DWORD *st) {
    EnterCriticalSection(&g_ds_cs);
    /* as CMcpxStream_GetStatus (0x1CA7AD): READY while a packet slot is free; 0x80000 once a release envelope has
     * stopped the stream (flag 0x2000, cleared only by Flush); an active voice is PLAYING, or PAUSED (+STARVED when
     * it ran out of data); an idle voice is neither. Reporting STARVED for a finished stream made XACT keep the voice
     * forever; not reporting the envelope stop made XACT keep feeding a stopped stream, which then played again
     * (pause-screen music piled up under the level music on every pause). */
    DWORD s = (v->packets.size() < v->max_packets ? 1 : 0);
    if (v->env_done) s |= 0x00080000;
    if (v->s_active) {
        if (v->paused) s |= 0x00020000;
        else if (v->packets.empty()) s |= 0x00020000 | 0x00040000;
        else s |= 0x00010000;
    }
    LeaveCriticalSection(&g_ds_cs);
    *st = s; return 0;
}
static HRESULT STDC xmo_Process(Voice *v, XPacket *in, XPacket *out) {
    if (!in) return 0;
    { static int nl; if (0 && nl++ < 20) LOG("ds: stream %p Process size=%lu fmt=%u ch=%u rate=%lu paused=%d", v, in->dwMaxSize, v->fmt.wFormatTag, v->fmt.nChannels, v->fmt.nSamplesPerSec, v->paused); }
    if (in->pdwStatus) *in->pdwStatus = 0x8000000A; /* E_PENDING */
    if (in->pdwCompletedSize) *in->pdwCompletedSize = 0;
    if (g_verbose && ini_int(L"debug", L"log_wavereads", 0)) {
        char b[160]; int k = 0; for (int i = 0; i < v->nslot; i++) k += sprintf(b + k, "%d:%.3f ", v->slot_bin[i], v->slot_gl[i] + v->slot_gr[i]); b[k] = 0;
        LOG("ds: packet %p buf=%p size=%lu rate=%lu vol=%ld main=%.3f out=%p(mixin=%d gl=%.3f) paused=%d active=%d eg=%d/%.2f slots %s", v, in->pvBuffer, in->dwMaxSize, v->fmt.nSamplesPerSec, v->volume, v->gain_main,
            (void *)v->out, v->out ? v->out->mixin : -1, v->out ? v->out->slot_gl[0] : 0.f, v->paused, v->s_active, v->eg_stage, v->eg_gain, b);
    }
    if (v->env_done) { static int nh; if (nh++ < 200 && g_verbose) LOG("ds: packet %p held (stopped by envelope, waits for Flush)", v); }
    EnterCriticalSection(&g_ds_cs); v->packets.push_back(*in); v->st_packets++; LeaveCriticalSection(&g_ds_cs);
    return 0;
}
static DWORD frames_to_bytes(Voice *v, DWORD fr);
static void flush_stream(Voice *v) {
    v->env_done = 0;   /* CMcpxStream_Flush(0) clears 0x3000 */
    EnterCriticalSection(&g_ds_cs);
    v->rel_stop = 0; if (v->eg_on && v->eg_stage == EG_RELEASE) { v->eg_stage = EG_SUSTAIN; v->eg_gain = v->eg_sustain; }
    int first = 1;
    while (!v->packets.empty()) {
        XPacket p = v->packets.front(); v->packets.pop_front();
        if (p.pdwCompletedSize) { DWORD used = first ? frames_to_bytes(v, (DWORD)v->pos) : 0; *p.pdwCompletedSize = used > p.dwMaxSize ? p.dwMaxSize : used; }
        first = 0;
        if (p.pdwStatus) *p.pdwStatus = 0x80004004; /* XMEDIAPACKET_STATUS_FLUSHED (E_ABORT) */
        if (v->cb) g_completions.push_back({ v->cb, v->cb_ctx, p.pContext, 0x80004004 });
        else if (p.hCompletionEvent) SetEvent(p.hCompletionEvent);
    }
    v->pos = 0; v->s_active = 0; v->s_ending = 0;
    LeaveCriticalSection(&g_ds_cs);
}
static void eg_finish(Voice *v) {
    int kind = v->rel_stop; v->rel_stop = 0;
    if (g_verbose && ini_int(L"debug", L"log_wavereads", 0)) LOG("ds: release done %p kind=%d stage=%d queued=%d t=%lld", v, kind, v->eg_stage, (int)v->packets.size(), qpc_ms());
    if (kind == 1) { flush_stream(v); v->env_done = 1; }   /* voice idle after release: Flush(1) keeps 0x2000 */
    else if (kind == 2) v->playing = 0;
    v->eg_stage = v->eg_on ? EG_SUSTAIN : EG_OFF; v->eg_gain = v->eg_on ? v->eg_sustain : 1.f;
}
static HRESULT STDC xmo_Discontinuity(Voice *v) {
    EnterCriticalSection(&g_ds_cs);
    if (v->packets.empty()) { v->s_active = 0; v->s_ending = 0; } else v->s_ending = 1;
    LeaveCriticalSection(&g_ds_cs);
    return 0;
}
static HRESULT STDC xmo_Flush(Voice *v) { if (v->env_done && g_verbose && ini_int(L"debug", L"log_wavereads", 0)) LOG("ds: Flush %p clears envelope stop", v); flush_stream(v); return 0; }
static HRESULT STDC xmo_stub(Voice *v) { return 0; }
static void *g_stream_vtbl[32] = { (void *)xmo_AddRef, (void *)xmo_Release, (void *)xmo_GetInfo, (void *)xmo_GetStatus, (void *)xmo_Process,
                                   (void *)xmo_Discontinuity, (void *)xmo_Flush };

/* debug: report a non-empty x87 register stack at hook entry (title math uses x87; a leaked slot makes fld/fistp
 * produce the integer indefinite 0x80000000) */
extern "C" int g_verbose;
extern "C" void fpu_probe(const char *where) {
    static volatile LONG n;
    if (!g_verbose || n > 60) return;
    unsigned short env[14];
    __asm { fnstenv env }
    __asm { fldenv env }
    if (env[4] != 0xFFFF) { InterlockedIncrement(&n); LOG("fpu: %s cw=%04X sw=%04X tag=%04X top=%d", where, env[0], env[2], env[4], (env[2] >> 11) & 7); }
}
/* ---------------- IDirectSound ---------------- */
static DWORD g_dsound_obj[64];
static HRESULT STDC DirectSoundCreate(void *guid, void **out, void *unk) { ds_init(); *out = g_dsound_obj; return 0; }
static ULONG STDC IDirectSound_Release(void *p) { return 1; }
static HRESULT STDC IDirectSound_DownloadEffectsImage(void *p, void *img, DWORD sz, void *loc, void **desc) {
    /* the title's DSP effects image (GP program: I3DL2 reverb, crosstalk, mixdown): the native GP DSP boots with it */
    LOG("ds: DownloadEffectsImage img=%p size=%lu loc=%p desc=%p", img, sz, loc, (void *)desc);
    if (img && sz && ini_int(L"debug", L"dump_dsp", 0)) {
        FILE *f = fopen("dsp_effects_image.bin", "wb"); if (f) { fwrite(img, 1, sz, f); fclose(f); }
        if (loc) { const DWORD *l = (const DWORD *)loc; LOG("ds:   loc %08lX %08lX", l[0], l[1]); }
    }
    if (img && sz) gp_dsp_load_image(img, sz);
    if (desc) *desc = NULL; return 0;
}
static HRESULT STDC IDirectSound_SetMixBinHeadroom(void *p, DWORD mask, DWORD hr) { LOG("ds: SetMixBinHeadroom mask=%08lX headroom=%lu", mask, hr); return 0; }
static HRESULT STDC IDirectSound_CommitDeferredSettings(void *p) { return 0; }
static HRESULT STDC IDirectSound_SetI3DL2Listener(void *p, void *l, DWORD apply) {
    if (!l) return 0;
    I3DL2 q; memcpy(&q, l, sizeof(q));
    { static int nl; if (g_verbose && nl++ < 30) LOG("ds: I3DL2 room=%ld roomHF=%ld rolloff=%.2f decay=%.2f hfratio=%.2f refl=%ld rdelay=%.3f reverb=%ld vdelay=%.3f diff=%.0f dens=%.0f hfref=%.0f",
        q.lRoom, q.lRoomHF, q.flRoomRolloff, q.flDecayTime, q.flDecayHFRatio, q.lReflections, q.flReflectionsDelay, q.lReverb, q.flReverbDelay, q.flDiffusion, q.flDensity, q.flHFReference); }
    EnterCriticalSection(&g_ds_cs); g_rev_pending = q; g_rev_dirty = 1; LeaveCriticalSection(&g_ds_cs);
    if (g_native_dsp) gp_dsp_set_i3dl2(l);   /* DSound's own I3DL2 -> reverb parameter math, into the GP reverb */
    return 0;
}
static void STDC DirectSoundDoWork(void) {
    fpu_probe("DoWork");
    std::vector<Completion> c;
    EnterCriticalSection(&g_ds_cs); c.swap(g_completions); LeaveCriticalSection(&g_ds_cs);
    for (auto &x : c) x.cb(x.sctx, x.pctx, x.status);
}
/* The 3D calculator is pure math in the title's DSound library; use it as-is.
 * CHRTFSource_SetFullHRTF5Channel only installs the HRTF function-pointer table. */
static void STDC DirectSoundUseFullHRTF(void) { if (ADDR_DS_HRTF_INSTALL) ((void (__cdecl *)(void))XBOX_PTR(ADDR_DS_HRTF_INSTALL))(); }
static HRESULT STDC IDirectSound_CreateSoundBuffer(void *p, const DWORD *desc, Voice **out, void *unk) {
    { static int nl; if (nl++ < 40 && ini_int(L"debug", L"verbose", 0)) LOG("ds: CreateSoundBuffer size=%lu flags=%08lX bytes=%lu fmt=%p mixbins=%p inputbin=%lu", desc[0], desc[1], desc[2], (void *)(uintptr_t)desc[3], (void *)(uintptr_t)desc[4], desc[0] >= 24 ? desc[5] : 0xFFFFFFFF); }
    ds_init();
    Voice *v = new_voice(0);
    v->mixin = (desc[1] & 0x2000) != 0;   /* DSBCAPS_MIXIN: a submix fed by other voices' SetOutputBuffer */
    set_format(v, (const XWFX *)(uintptr_t)desc[3]);
    if (desc[2]) { v->data = (uint8_t *)calloc(1, desc[2]); v->bytes = desc[2]; v->own_mem = 1; }
    set_mixbins(v, (const DWORD *)(uintptr_t)desc[4]);
    *out = v; return 0;
}
static HRESULT STDC IDirectSound_CreateSoundStream(void *p, const DWORD *desc, Voice **out, void *unk) {
    ds_init();
    { static int nl; if (g_verbose && nl < 40 && desc[2]) { nl++; LOG("ds: CreateSoundStream rate=%lu ch=%u from %08lX", ((const XWFX *)(uintptr_t)desc[2])->nSamplesPerSec, ((const XWFX *)(uintptr_t)desc[2])->nChannels, (DWORD)(uintptr_t)_ReturnAddress()); } }
    Voice *v = new_voice(1); v->vtbl = g_stream_vtbl;
    for (int i = 7; i < 32; i++) if (!g_stream_vtbl[i]) g_stream_vtbl[i] = (void *)xmo_stub;
    v->max_packets = desc[1] ? desc[1] : 8;
    set_format(v, (const XWFX *)(uintptr_t)desc[2]);
    v->cb = (XMO_CB)(uintptr_t)desc[3]; v->cb_ctx = (void *)(uintptr_t)desc[4];
    set_mixbins(v, (const DWORD *)(uintptr_t)desc[5]);
    *out = v; return 0;
}

/* ---------------- IDirectSoundBuffer ---------------- */
#define LOCKED(code) do { EnterCriticalSection(&g_ds_cs); code; LeaveCriticalSection(&g_ds_cs); } while (0)
static ULONG STDC IDirectSoundBuffer_Release(Voice *v) { LONG r = v->refs - 1; release_voice(v); return r; }
static HRESULT STDC Voice_SetVolume(Voice *v, LONG vol) { LOCKED(v->volume = vol; update_gains(v)); return 0; }
static HRESULT STDC Voice_SetPitch(Voice *v, LONG pitch) {
    { static unsigned hist[8], total; int pv = (int)pitch; int b = pv < -6000 ? 0 : pv < -4300 ? 1 : pv < -3000 ? 2 : pv < -1000 ? 3 : pv < -300 ? 4 : pv < 300 ? 5 : pv < 1500 ? 6 : 7;
      hist[b]++; if (g_verbose && ++total % 3000 == 0) LOG("ds: SetPitch histogram: <-6000:%u  -6000..-4300:%u  -4300..-3000:%u  -3000..-1000:%u  -1000..-300:%u  -300..300:%u  300..1500:%u  >1500:%u",
                                             hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7]); }
    fpu_probe("SetPitch");
    { static int nl; if (g_verbose && nl < 40 && v->fmt.nSamplesPerSec && v->fmt.nSamplesPerSec != 48000 && pitch > -1500) { nl++; LOG("ds: SetPitch %p rate=%lu pitch=%ld (base would be %ld) from %08lX", v, v->fmt.nSamplesPerSec, pitch, calc_pitch(v->fmt.nSamplesPerSec), (DWORD)(uintptr_t)_ReturnAddress()); } }
    v->pitch = pitch; return 0; }
static HRESULT STDC Voice_SetFrequency(Voice *v, DWORD f) { v->pitch = calc_pitch(f ? f : v->fmt.nSamplesPerSec); return 0; }
static HRESULT STDC Voice_SetHeadroom(Voice *v, DWORD h) { LOCKED(v->headroom = h; update_gains(v)); return 0; }
static HRESULT STDC Voice_SetMixBinVolumes(Voice *v, const DWORD *mb) {
    log_bins("volumes", v, mb);
    if (!mb) return 0;
    LOCKED(DWORD n = mb[0]; const LONG *pairs = (const LONG *)(uintptr_t)mb[1];
           for (DWORD i = 0; i < n && pairs; i++) { DWORD bin = pairs[i * 2]; if (bin < 32) v->bins[bin] = pairs[i * 2 + 1]; } update_gains(v));
    return 0;
}
static HRESULT STDC Voice_SetMixBins(Voice *v, const DWORD *mb) { LOCKED(set_mixbins(v, mb)); return 0; }
static HRESULT STDC Voice_Ignore1(Voice *v, void *a) { return 0; }
static void log_desc(const char *what, Voice *v, const DWORD *d, int n) {
    static volatile LONG cnt[3]; int k = what[3] == 'E' ? 0 : what[3] == 'F' ? 1 : 2;
    if (!g_verbose || !d || InterlockedIncrement(&cnt[k]) > 60) return;
    char b[256]; int o = 0; for (int i = 0; i < n; i++) o += sprintf(b + o, "%08lX ", d[i]);
    LOG("ds: %s %p %s rate=%lu: %s", what, v, v->is_stream ? "S" : "B", v->fmt.nSamplesPerSec, b);
}
static HRESULT STDC Voice_SetEG(Voice *v, const DWORD *d) {
    log_desc("SetEG", v, d, 10);
    if (!d || d[0] != 1) return 0;                     /* only the amplitude EG affects what we output */
    EnterCriticalSection(&g_ds_cs);
    DWORD mode = d[1];
    v->eg_delay = d[2]; v->eg_attack = d[3]; v->eg_hold = d[4]; v->eg_decay = d[5]; v->eg_release = d[6];
    v->eg_sustain = (float)(d[7] & 0xFF) / 255.f;
    if (mode == 0) { v->eg_on = 0; v->eg_stage = EG_OFF; v->eg_gain = 1.f; }
    else if (mode >= 1 && mode <= 5) { v->eg_on = 1; v->eg_stage = (int)mode; v->eg_t = 0; if (mode == 5) v->eg_gain = v->eg_sustain; }
    else if (mode == 6 || mode == 7) { v->eg_on = 1; v->eg_stage = EG_RELEASE; v->eg_t = 0; v->eg_rel_k = v->eg_release ? expf(-6.91f / eg_len(v->eg_release)) : 0.f; }
    LeaveCriticalSection(&g_ds_cs);
    return 0;
}
static HRESULT STDC Voice_SetFilter(Voice *v, const DWORD *d) { log_desc("SetFilter", v, d, 6); return 0; }
static HRESULT STDC Voice_SetLFO(Voice *v, const DWORD *d) { log_desc("SetLFO", v, d, 6); return 0; }
/* DSVOICEPROPS as CMcpxVoiceClient_GetVoiceProperties (0x1CCB0F) fills it (92 bytes): mixbin count, 8 (bin, current
 * attenuation) pairs padded with (-1, -10000), hardware pitch, then 3D distance/cone volume, doppler pitch and
 * I3DL2 direct/room volume. XACT rebuilds mixbin volumes and submix routing from this. */
static HRESULT STDC Voice_GetVoiceProperties(Voice *v, DWORD *props) {
    LONG *p = (LONG *)props;
    EnterCriticalSection(&g_ds_cs);
    int d3on = v->use3d && v->has3d;
    p[0] = v->nbin;
    for (int i = 0; i < 8; i++) {
        if (i < v->nbin) { p[1 + i * 2] = v->binlist[i]; p[2 + i * 2] = bin_att(v, v->binlist[i]); }
        else { p[1 + i * 2] = -1; p[2 + i * 2] = -10000; }
    }
    p[17] = v->pitch + (v->use3d ? v->pitch3d : 0);
    p[18] = d3on ? v->d3[1] : 0; p[19] = d3on ? v->d3[2] : 0; p[20] = d3on ? v->pitch3d : 0;
    p[21] = d3on ? v->d3[7] : 0; p[22] = d3on ? v->d3[8] : 0;
    LeaveCriticalSection(&g_ds_cs);
    return 0;
}
static HRESULT STDC Voice_SetOutputBuffer(Voice *v, void *b) { EnterCriticalSection(&g_ds_cs); v->out = (Voice *)b; if (v->out == v) v->out = nullptr; LeaveCriticalSection(&g_ds_cs); return 0; }
static HRESULT STDC Voice_SetFormat(Voice *v, const XWFX *f) { fpu_probe("SetFormat"); { static int nl; if (g_verbose && f && nl < 60) { nl++; LOG("ds: SetFormat %p %s rate=%lu ch=%u pitch_before=%ld from %08lX", v, v->is_stream ? "S" : "B", f->nSamplesPerSec, f->nChannels, v->pitch, (DWORD)(uintptr_t)_ReturnAddress()); } } LOCKED(set_format(v, f)); return 0; }
static HRESULT STDC Buffer_Play(Voice *v, DWORD r1, DWORD r2, DWORD flags) {
    { static int nl; if (nl++ < 20) LOG("ds: buffer %p Play flags=%lX bytes=%lu fmt=%u ch=%u rate=%lu", v, flags, v->bytes, v->fmt.wFormatTag, v->fmt.nChannels, v->fmt.nSamplesPerSec); }
    LOCKED(if (flags & 2 || !v->playing) v->pos = total_frames(v->fmt, v->play_start); v->looping = flags & 1; v->playing = 1);
    return 0;
}
static HRESULT STDC Buffer_Stop(Voice *v) { LOCKED(v->playing = 0); return 0; }
static HRESULT STDC Buffer_StopEx(Voice *v, LONGLONG ts, DWORD flags) {
    { static int nl; if (nl++ < 20 && ini_int(L"debug", L"verbose", 0)) LOG("ds: StopEx %p ts=%lld flags=%lX", v, ts, flags); }
    LOCKED(if ((flags & 2) && v->looping) v->looping = 0; else if ((flags & 1) && v->playing && eg_begin_release(v, 2)) {} else v->playing = 0);
    return 0;
}
static HRESULT STDC Buffer_SetLoopRegion(Voice *v, DWORD start, DWORD len) { LOCKED(v->loop_start = start; v->loop_len = len); return 0; }
static HRESULT STDC Buffer_SetPlayRegion(Voice *v, DWORD start, DWORD len) { LOCKED(v->play_start = start; v->play_len = len); return 0; }
static HRESULT STDC Buffer_GetStatus(Voice *v, DWORD *st) { *st = v->playing ? (1 | (v->looping ? 4 : 0)) : 0; return 0; }
static DWORD frames_to_bytes(Voice *v, DWORD fr) { return v->fmt.wFormatTag == 0x69 ? fr / 64 * 36 * v->fmt.nChannels : fr * frame_bytes(v->fmt); }
static HRESULT STDC Buffer_GetCurrentPosition(Voice *v, DWORD *play, DWORD *write) {
    DWORD b = frames_to_bytes(v, (DWORD)v->pos);
    if (play) *play = b; if (write) *write = b;
    return 0;
}
static HRESULT STDC Buffer_SetCurrentPosition(Voice *v, DWORD bytes) { LOCKED(v->pos = total_frames(v->fmt, bytes)); return 0; }
static HRESULT STDC Buffer_SetBufferData(Voice *v, void *data, DWORD bytes) {
    LOCKED(if (v->own_mem && v->data) free(v->data); v->own_mem = 0; v->data = (uint8_t *)data; v->bytes = bytes; v->pos = 0; v->play_start = v->play_len = v->loop_start = v->loop_len = 0);
    return 0;
}
static HRESULT STDC Buffer_Lock(Voice *v, DWORD off, DWORD n, void **p1, DWORD *b1, void **p2, DWORD *b2, DWORD flags) {
    if (flags & 2) { off = 0; n = v->bytes; }
    if (off > v->bytes) off = 0;
    if (off + n > v->bytes) { *p1 = v->data + off; *b1 = v->bytes - off; if (p2) *p2 = v->data; if (b2) *b2 = n - (v->bytes - off); }
    else { *p1 = v->data + off; *b1 = n; if (p2) *p2 = NULL; if (b2) *b2 = 0; }
    return 0;
}
static HRESULT STDC Buffer_Unlock(Voice *v, void *a, DWORD b, void *c, DWORD d) { return 0; }
static HRESULT STDC Voice_Set3DVoiceData(Voice *v, void *d) {
    const DWORD *x = (const DWORD *)d;
    static int nl; if (x && nl++ < 80 && ini_int(L"debug", L"verbose", 0))
        LOG("ds: 3D %p flags=%02lX v1=%ld v2=%ld v3=%ld,%ld v4=%ld,%ld v5=%ld,%ld v6=%ld f7=%.3f,%.3f v8=%ld,%ld", v, x[0], (LONG)x[1], (LONG)x[2],
            (LONG)x[3], (LONG)x[4], (LONG)x[5], (LONG)x[6], (LONG)x[7], (LONG)x[8], (LONG)x[9], *(float *)&x[10], *(float *)&x[11], (LONG)x[12], (LONG)x[13]);
    if (x) {
        EnterCriticalSection(&g_ds_cs);
        if (x[0] & 0x01) { v->att3d = (LONG)x[1]; v->d3[1] = (LONG)x[1]; }
        if (x[0] & 0x02) v->d3[2] = (LONG)x[2];
        if (x[0] & 0x04) { v->d3[3] = (LONG)x[3]; v->d3[4] = (LONG)x[4]; }
        if (x[0] & 0x08) { v->d3[5] = (LONG)x[5]; v->d3[6] = (LONG)x[6]; }
        if (x[0] & 0x10) { v->d3[7] = (LONG)x[7]; v->d3[8] = (LONG)x[8]; }
        v->has3d = 1;
        if (x[0] & 0x20) v->pitch3d = (LONG)x[9];
        if (x[0] & 0x40) { float az = *(const float *)&x[10]; if (az > -360.f && az < 360.f) v->az3d = az; }
        update_gains(v);
        LeaveCriticalSection(&g_ds_cs);
    }
    return 0;
}
static HRESULT STDC Voice_Use3DVoiceData(Voice *v, void *d) {
    EnterCriticalSection(&g_ds_cs); v->use3d = d != NULL; update_gains(v); LeaveCriticalSection(&g_ds_cs);
    { static int nl; if (nl++ < 10 && ini_int(L"debug", L"verbose", 0)) LOG("ds: Use3DVoiceData %p %d", v, d != NULL); }
    return 0;
}
typedef HRESULT (STDC *GetVoiceData_t)(void *, void *, void *, void *, void *);
typedef HRESULT (STDC *Calculate3D_t)(void *, void *);
static HRESULT STDC Calc_GetVoiceData(void *a, void *b, void *c, void *d, void *e) {
    if (!*(DWORD *)XBOX_PTR(ADDR_DS_HRTF_FLAG)) DirectSoundUseFullHRTF();
    return ((GetVoiceData_t)XBOX_PTR(ADDR_DS_3D_VOICEDATA))(a, b, c, d, e);
}
static HRESULT STDC Calc_Calculate3D(void *a, void *b) {
    if (!*(DWORD *)XBOX_PTR(ADDR_DS_HRTF_FLAG)) DirectSoundUseFullHRTF();
    return ((Calculate3D_t)XBOX_PTR(ADDR_DS_3D_CALCULATE))(a, b);
}

/* ---------------- IDirectSoundStream ---------------- */
static LONGLONG qpc_ms(void);
static HRESULT STDC Stream_Pause(Voice *v, DWORD pause) {
    if (v->env_done && pause == 0) { static int np; if (np++ < 100 && g_verbose) LOG("ds: Pause(0) on envelope-stopped stream %p (stays silent until Flush)", v); }
    { if (g_verbose && ini_int(L"debug", L"log_wavereads", 0)) LOG("ds: stream %p Pause(%lu) active=%d queued=%d t=%lld", v, pause, v->s_active, (int)v->packets.size(), qpc_ms()); } LOCKED(v->paused = (pause != 0); v->synch = pause == 2 /* DSSTREAMPAUSE_SYNCHPLAYBACK */); return 0; }
static DWORD STDC sample_clock_value(void);
static HRESULT STDC Stream_FlushEx(Voice *v, LONGLONG ts, DWORD flags) {
    { static int nl; if ((nl++ < 40 && g_verbose) || (g_verbose && ini_int(L"debug", L"log_wavereads", 0))) { char st[256]; int n = 0, k = 0; DWORD *sp = (DWORD *)_AddressOfReturnAddress();
          for (int i = 0; i < 400 && k < 18; i++) { DWORD x = 0; __try { x = sp[i]; } __except (1) { break; } if (x >= 0x11000 && x < 0x1E0000) { n += sprintf(st + n, " %06lX", x); k++; } }
          st[n] = 0; LOG("ds: FlushEx %p ts=%lld flags=%lX queued=%d pos=%.0f active=%d paused=%d t=%lld stk%s", v, ts, flags, (int)v->packets.size(), v->pos, v->s_active, v->paused, qpc_ms(), st); } }
    if (flags & 4) { EnterCriticalSection(&g_ds_cs); int r = !v->packets.empty() && eg_begin_release(v, 1); LeaveCriticalSection(&g_ds_cs);
        if (g_verbose && ini_int(L"debug", L"log_wavereads", 0)) LOG("ds: FlushEx %p -> %s (eg_on=%d stage=%d rel=%lu paused=%d)", v, r ? "release" : "flush now", v->eg_on, v->eg_stage, v->eg_release, v->paused);
        if (r) return 0; }
    if (flags) { int keep = v->env_done; flush_stream(v); v->env_done = keep; return 0; }   /* Stop_Ex: does not reset the envelope-stop state */
    flush_stream(v); return 0; }

#define D(name, fn) { name, (void *)fn }
static HRESULT STDC DirectSoundCreateStream(const DWORD *desc, Voice **out) { return IDirectSound_CreateSoundStream(nullptr, desc, out, nullptr); }
/* starts everything paused with SYNCHPLAYBACK in the same instant */
static HRESULT STDC IDirectSound_SynchPlayback(void *p) { LOCKED(for (Voice *v : g_voices) if (v->synch) { v->synch = false; v->paused = false; }); return S_OK; }
static const HookImpl g_ds[] = {
    D("DirectSoundCreate", DirectSoundCreate), D("DirectSoundDoWork", DirectSoundDoWork), D("DirectSoundUseFullHRTF", DirectSoundUseFullHRTF),
    D("IDirectSound_Release", IDirectSound_Release), D("IDirectSound_DownloadEffectsImage", IDirectSound_DownloadEffectsImage),
    D("IDirectSound_SetMixBinHeadroom", IDirectSound_SetMixBinHeadroom), D("IDirectSound_CommitDeferredSettings", IDirectSound_CommitDeferredSettings),
    D("IDirectSound_SetI3DL2Listener", IDirectSound_SetI3DL2Listener), D("IDirectSound_CreateSoundBuffer", IDirectSound_CreateSoundBuffer),
    D("IDirectSound_CreateSoundStream", IDirectSound_CreateSoundStream), D("DirectSoundCreateStream", DirectSoundCreateStream),
    D("IDirectSound_SynchPlayback", IDirectSound_SynchPlayback),
    D("IDirectSoundBuffer_Release", IDirectSoundBuffer_Release), D("IDirectSoundBuffer_SetVolume", Voice_SetVolume), D("IDirectSoundBuffer_SetPitch", Voice_SetPitch),
    D("IDirectSoundBuffer_SetFrequency", Voice_SetFrequency), D("IDirectSoundBuffer_SetHeadroom", Voice_SetHeadroom),
    D("IDirectSoundBuffer_SetMixBinVolumes_8", Voice_SetMixBinVolumes), D("IDirectSoundBuffer_SetMixBins", Voice_SetMixBins),
    D("IDirectSoundBuffer_SetLFO", Voice_SetLFO), D("IDirectSoundBuffer_SetEG", Voice_SetEG), D("IDirectSoundBuffer_SetFilter", Voice_SetFilter),
    D("IDirectSoundBuffer_GetVoiceProperties", Voice_GetVoiceProperties), D("IDirectSoundBuffer_SetOutputBuffer", Voice_SetOutputBuffer),
    D("IDirectSoundBuffer_SetFormat", Voice_SetFormat), D("IDirectSoundBuffer_Play", Buffer_Play), D("IDirectSoundBuffer_Stop", Buffer_Stop),
    D("IDirectSoundBuffer_StopEx", Buffer_StopEx), D("IDirectSoundBuffer_SetLoopRegion", Buffer_SetLoopRegion), D("IDirectSoundBuffer_SetPlayRegion", Buffer_SetPlayRegion),
    D("IDirectSoundBuffer_GetStatus", Buffer_GetStatus), D("IDirectSoundBuffer_GetCurrentPosition", Buffer_GetCurrentPosition),
    D("IDirectSoundBuffer_SetCurrentPosition", Buffer_SetCurrentPosition), D("IDirectSoundBuffer_SetBufferData", Buffer_SetBufferData),
    D("IDirectSoundBuffer_Lock", Buffer_Lock), D("IDirectSoundBuffer_Unlock", Buffer_Unlock),
    D("IDirectSoundBuffer_Set3DVoiceData", Voice_Set3DVoiceData), D("IDirectSoundBuffer_Use3DVoiceData", Voice_Use3DVoiceData),
    D("IDirectSoundStream_SetVolume", Voice_SetVolume), D("IDirectSoundStream_SetPitch", Voice_SetPitch), D("IDirectSoundStream_SetLFO", Voice_SetLFO),
    D("IDirectSoundStream_SetEG", Voice_SetEG), D("IDirectSoundStream_SetFilter", Voice_SetFilter), D("IDirectSoundStream_SetHeadroom", Voice_SetHeadroom),
    D("IDirectSoundStream_SetMixBinVolumes_8", Voice_SetMixBinVolumes), D("IDirectSoundStream_SetMixBins", Voice_SetMixBins),
    D("IDirectSoundStream_Pause", Stream_Pause), D("IDirectSoundStream_FlushEx", Stream_FlushEx), D("IDirectSoundStream_GetVoiceProperties", Voice_GetVoiceProperties),
    D("IDirectSoundStream_Set3DVoiceData", Voice_Set3DVoiceData), D("IDirectSoundStream_Use3DVoiceData", Voice_Use3DVoiceData),
    D("IDirectSoundStream_SetOutputBuffer", Voice_SetOutputBuffer), D("IDirectSoundStream_SetFormat", Voice_SetFormat),
    D("IDirectSound3DCalculator_GetVoiceData", Calc_GetVoiceData), D("IDirectSound3DCalculator_Calculate3D", Calc_Calculate3D),
};
extern "C" const HookImpl *dsound_hooks(int *n) { *n = sizeof(g_ds) / sizeof(g_ds[0]); return g_ds; }

/* XACT reads the APU global sample counter (48 kHz) directly as its time base.
 * That read is redirected to this PC clock (QPC-derived 48 kHz sample count). */
static DWORD STDC sample_clock_value(void) {
    static LARGE_INTEGER f, t0; LARGE_INTEGER t;
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0); }
    QueryPerformanceCounter(&t);
    return (DWORD)((t.QuadPart - t0.QuadPart) * DS_RATE / f.QuadPart);
}
static __declspec(naked) void sample_clock_thunk(void) {
    __asm { pushfd
            push ecx
            push edx
            call sample_clock_value
            pop edx
            pop ecx
            popfd
            ret }
}
/* [debug] verbose: log every XACT cue play (cue index, flags, result) through the game's call site ADDR_DBG_XACT_PLAY_CALL */
typedef int (STDC *XactPlay_t)(int bank, const DWORD *params, int *cue);
typedef int (STDC *XactStop_t)(int, DWORD, DWORD, int);
static LONGLONG qpc_ms(void);
static int STDC xact_stop_wrap(int bank, DWORD cue, DWORD flags, int inst) {
    int hr = ((XactStop_t)XBOX_PTR(ADDR_DBG_XACT_STOP))(bank, cue, flags, inst);
    if (g_verbose && ini_int(L"debug", L"log_emitters", 0)) LOG("xact: stop t=%lld bank=%08X cue=%ld flags=%lX inst=%08X -> %08X", qpc_ms(), bank, (long)cue, flags, inst, hr);
    return hr;
}
static int STDC xact_play_wrap(int bank, const DWORD *params, int *cue) {
    int hr = ((XactPlay_t)XBOX_PTR(ADDR_DBG_XACT_PLAY))(bank, params, cue);
    static LONG n; static LONG fails;
    if (hr < 0) InterlockedIncrement(&fails);
    if (g_verbose && (hr < 0 || InterlockedIncrement(&n) < 3000))
        LOG("xact: play t=%lld bank=%08X cue=%lu flags=%04lX p2=%08lX p3=%08lX inst=%08X -> %08X%s", qpc_ms(), bank, params[1], params[0], params[2], params[3], cue ? *cue : 0, hr, hr < 0 ? " FAILED" : "");
    return hr;
}
/* debug ([debug] log_emitters=1): the game's "start sound on an emitter object" (ADDR_DBG_EMITTER; Ghoulies: eax = cue name,
 * ebx = emitter; re-initialising an emitter stops the sound it was playing) */
extern "C" void __cdecl emitter_log(DWORD ret, const char *name, uint8_t *obj) {
    char nm[64] = "?"; __try { strncpy(nm, name, 63); nm[63] = 0; } __except (1) {}
    short slot = -1; DWORD st = 0; __try { slot = *(short *)(obj + 8); if (slot >= 0 && slot < 48) st = *(DWORD *)XBOX_PTR(ADDR_DBG_SOUND_SLOTS + slot * 0x24); } __except (1) {}
    char hist[64]; int h[12] = {0}; for (int i = 0; i < 48; i++) { DWORD x = *(DWORD *)XBOX_PTR(ADDR_DBG_SOUND_SLOTS + i * 0x24); h[x < 11 ? x : 11]++; }
    sprintf(hist, "%d/%d/%d/%d/%d/%d/%d/%d/%d/%d/%d", h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10]);
    LOG("emit: t=%lld ret=%06lX obj=%p old_slot=%d old_state=%lu slots=%s name=%s", qpc_ms(), ret, obj, slot, st, hist, nm);
}
static DWORD g_emit_cont = ADDR_DBG_EMITTER + 8;
static __declspec(naked) void emitter_hook(void) {
    __asm {
        pushad
        pushfd
        push ebx
        push eax
        push dword ptr [esp + 44]
        call emitter_log
        add esp, 12
        popfd
        popad
        sub esp, 0xc
        push ebp
        mov ebp, dword ptr [esp + 0x20]
        jmp dword ptr [g_emit_cont]
    }
}
extern "C" void dsound_patch_title(void) {
    if (ADDR_DBG_EMITTER && ini_int(L"debug", L"log_emitters", 0)) {   /* Ghoulies' emitter function prologue */
        static const uint8_t pro[] = { 0x83, 0xEC, 0x0C, 0x55, 0x8B, 0x6C, 0x24, 0x20 };
        uint8_t *e = (uint8_t *)XBOX_PTR(ADDR_DBG_EMITTER);
        if (!memcmp(e, pro, 8)) { e[0] = 0xE9; *(int32_t *)(e + 1) = (int32_t)((uintptr_t)emitter_hook - (ADDR_DBG_EMITTER + 5)); e[5] = e[6] = e[7] = 0x90; LOG("emitter log hook on"); }
    }
    if (ADDR_XACT_APU_CLOCK_READ) {   /* XACT's "mov eax, [0xFE80200C]" (APU sample counter) */
        static const uint8_t want[] = { 0xA1, 0x0C, 0x20, 0x80, 0xFE };
        uint8_t *p = (uint8_t *)XBOX_PTR(ADDR_XACT_APU_CLOCK_READ);
        if (memcmp(p, want, 5)) LOG("XACT sample-clock site mismatch");
        else { p[0] = 0xE8; *(int32_t *)(p + 1) = (int32_t)((uintptr_t)sample_clock_thunk - (ADDR_XACT_APU_CLOCK_READ + 5)); }
    }
    if (ADDR_DBG_XACT_PLAY_CALL) {
        uint8_t *c = (uint8_t *)XBOX_PTR(ADDR_DBG_XACT_PLAY_CALL);
        if (c[0] == 0xE8 && (uint32_t)(ADDR_DBG_XACT_PLAY_CALL + 5 + *(int32_t *)(c + 1)) == ADDR_DBG_XACT_PLAY)
            *(int32_t *)(c + 1) = (int32_t)((uintptr_t)xact_play_wrap - (ADDR_DBG_XACT_PLAY_CALL + 5));
    }
    if (ADDR_DBG_XACT_STOP_CALL) {
        uint8_t *c2 = (uint8_t *)XBOX_PTR(ADDR_DBG_XACT_STOP_CALL);
        if (c2[0] == 0xE8 && (uint32_t)(ADDR_DBG_XACT_STOP_CALL + 5 + *(int32_t *)(c2 + 1)) == ADDR_DBG_XACT_STOP)
            *(int32_t *)(c2 + 1) = (int32_t)((uintptr_t)xact_stop_wrap - (ADDR_DBG_XACT_STOP_CALL + 5));
    }
}
