/*
 * joyride - Miles Sound System (mss32.dll) for the 2002 GTA executable.
 *
 * The 38 AIL_ calls the game imports: a digital driver, sample voices that
 * play PCM straight out of guest memory, file streams (the WAV music and
 * speech), and timers that call back into the game. Everything is mixed in
 * software to 44.1 kHz stereo 16-bit.
 *
 * Handles given to the game are small blocks in guest memory (the game only
 * passes them back); the state lives host-side, found by handle.
 *
 * Registered before win32hle's own mss module, so these names win.
 *
 * GTA2 uses it too: its streams (the radio, GTAudio's WAVs, and the
 * voices) are IMA ADPCM, decoded a block at a time as they play; and it
 * asks for more (stream positions in ms, rates, a sample's loop block).
 * Miles' 3D sound it finds no provider for (AIL_enumerate_3D_providers),
 * and plays its sounds as plain samples.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#ifdef JOYRIDE_WITH_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#endif

#include "win32hle.h"
#include "joyride_hle.h"

#define OUT_RATE 48000
#define MAX_SAMPLES 64
#define MAX_STREAMS 8
#define MAX_TIMERS 16

/* AIL_sample_status / AIL_stream_status */
#define SMP_FREE    1
#define SMP_DONE    2
#define SMP_PLAYING 4
#define SMP_STOPPED 8

/* sample formats (AIL_set_sample_type) */
#define DIG_F_16BITS_MASK  1
#define DIG_F_STEREO_MASK  2
#define DIG_PCM_SIGN       1

typedef struct {
    uint32_t handle;            /* guest VA handed to the game */
    int      status;
    uint32_t addr, len;         /* PCM in guest memory */
    int      format, flags;
    int      rate, volume, pan, loops;
    uint32_t loop_start, loop_end;  /* AIL_set_sample_loop_block: bytes; end 0 = the end */
    uint64_t pos;               /* 32.32 fixed-point byte-frame position */
    uint32_t loop_seq;          /* completed loop count for cadence gating */
} voice_t;

typedef struct {
    uint32_t handle;
    int      status;
    FILE    *f;
    uint32_t data_off, data_len;    /* bytes of PCM in the file */
    int      channels, bits, rate;     /* bits: as decoded (ADPCM: 16) */
    int      adpcm;                    /* IMA ADPCM (WAVE_FORMAT_IMA_ADPCM, 0x11) */
    uint32_t block_align, spb;         /* ADPCM: bytes and frames per block */
    int      volume, loops;
    uint64_t pos;                   /* 32.32 fixed-point frames */
    uint8_t  buf[65536];            /* read cache */
    uint32_t buf_frame, buf_frames;
    int      track, base_track;     /* music: logical station (1..N) playing, and game's base station */
    int      is_car_radio;          /* 1: in-vehicle tunable radio; 0: menu/ambience/speech */
    int      is_custom;             /* 1: Custom FM PCM playlist stream */
    int16_t *pcm_buf;               /* Custom FM decoded 48kHz stereo S16 PCM */
    uint32_t pcm_frames;
    int      custom_idx;
    int      custom_advance;        /* set by mixer when Custom FM song finishes; handled on main thread */
    int      muted;                 /* Rockstar Classics on-foot "ambience": a looping siren, silenced (tame_alarms) */
} stream_t;

typedef struct {
    uint32_t handle, callback, user;
    volatile int used, running, released;
    uint32_t period_us;
    pthread_t thread;
} atimer_t;

static voice_t   g_voice[MAX_SAMPLES];
static stream_t  g_stream[MAX_STREAMS];
static atimer_t  g_timer[MAX_TIMERS];
static pthread_mutex_t g_mix = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioStream *g_sdl_out;
static uint32_t g_driver;           /* the one HDIGDRIVER */
static int g_master = 127;
static uint64_t g_t0_ms;

/* Host-synthesized short arcade chime for police cruiser / officer takedowns */
static int g_td_sfx_rem;
static int g_td_sfx_tot;
static int g_td_sfx_star;

void joyride_sfx_takedown(int star_dropped) {
    pthread_mutex_lock(&g_mix);
    g_td_sfx_star = star_dropped ? 1 : 0;
    g_td_sfx_tot = star_dropped ? (OUT_RATE * 28 / 100) : (OUT_RATE * 19 / 100);
    g_td_sfx_rem = g_td_sfx_tot;
    pthread_mutex_unlock(&g_mix);
}

static void mix_takedown_sfx(int32_t *acc, int frames) {
    if (g_td_sfx_rem <= 0 || g_td_sfx_tot <= 0) return;
    int n = frames < g_td_sfx_rem ? frames : g_td_sfx_rem;
    int start = g_td_sfx_tot - g_td_sfx_rem;
    float vol = (float)(g_master > 0 ? g_master : 96) / 127.0f * 7200.0f;
    for (int i = 0; i < n; i++) {
        int pos = start + i;
        float t = (float)pos / (float)OUT_RATE;
        float frac = (float)pos / (float)g_td_sfx_tot;
        float env = (frac < 0.06f ? (frac / 0.06f) : (1.0f - (frac - 0.06f) / 0.94f));
        if (env < 0.0f) env = 0.0f;
        /* Crisp two-stage arcade confirm chirp + punchy sub-bass thump */
        float f1 = (frac < 0.42f) ? 520.0f : (g_td_sfx_star ? 880.0f : 700.0f);
        float f2 = (frac < 0.42f) ? 260.0f : (g_td_sfx_star ? 1320.0f : 1050.0f);
        float thump = (t < 0.055f) ? sinf(6.2831853f * (145.0f - t * 1400.0f) * t) * (1.0f - t / 0.055f) * 0.7f : 0.0f;
        float tone = (sinf(6.2831853f * f1 * t) * 0.65f + sinf(6.2831853f * f2 * t) * 0.35f) * env;
        int32_t s = (int32_t)((tone + thump) * vol);
        acc[2 * i]     += s;
        acc[2 * i + 1] += s;
    }
    g_td_sfx_rem -= n;
}

static uint32_t new_handle(uint32_t size) { return hle_va(hle_alloc(size)); }

static voice_t *voice_of(uint32_t h) {
    for (int i = 0; i < MAX_SAMPLES; i++) if (g_voice[i].handle == h) return &g_voice[i];
    return NULL;
}
static stream_t *stream_of(uint32_t h) {
    for (int i = 0; i < MAX_STREAMS; i++) if (g_stream[i].handle == h) return &g_stream[i];
    return NULL;
}
static atimer_t *timer_of(uint32_t h) {
    for (int i = 0; i < MAX_TIMERS; i++) if (g_timer[i].used && g_timer[i].handle == h) return &g_timer[i];
    return NULL;
}

/* ---- mixing -------------------------------------------------------------- */

static inline int clamp16(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
static inline int clamp127(int v) { return v < 0 ? 0 : v > 127 ? 127 : v; }

static void pan_gains(int vol, int pan, int *l, int *r) {
    /* vol 0..127, pan 0 (left) .. 64 (centre) .. 127 (right); gains in 1/16384 */
    int v = vol * g_master;              /* 0 .. 16129 */
    *l = pan <= 64 ? v : v * (127 - pan) / 63;
    *r = pan >= 64 ? v : v * pan / 64;
}

/* Identify GTA 1 / London looping positional alarm, pager, horn & payphone
 * sample IDs from the loaded LEVEL00X.SDT table (0x7709C8) and .RAW base (0x770FEC). */
static int gta1_loop_sid(const voice_t *v) {
    if (joyride_game != 1 || v->loops != 0 || !v->len) return -1;
    uint32_t base = MEM32(0x770FECu);
    if (base < 0x10000u || base >= 0x7F000000u || v->addr < base) return -1;
    uint32_t off = v->addr - base;
    static const uint8_t k_ids[] = {
        0x1Cu, 0x35u, 0x3Au, 0x3Bu, 0x3Cu, 0x3Du, 0x3Eu, 0x3Fu,
        0x40u, 0x42u, 0x43u, 0x45u, 0x46u, 0x47u, 0x4Au, 0x4Bu
    };
    for (size_t i = 0; i < sizeof k_ids; i++) {
        uint32_t s = k_ids[i];
        if (MEM32(0x7709C8u + s * 12u) == off && MEM32(0x7709CCu + s * 12u) == v->len)
            return (int)s;
    }
    return -1;
}

/* Signature of active state-5 (timed countdown) GTA 1 belt pager offers so
 * sid=0x47 (0.471s double-beep) plays at most 2 soft alert beeps per offer and
 * stays silent for the rest of the multi-minute countdown, even across voice eviction. */
static uint32_t g_pager_sig;
static uint32_t g_pager_loops;
static uint64_t g_pager_quiet_ms;

static uint32_t gta1_pager_state5_sig(void) {
    if (joyride_game != 1) return 0;
    uint32_t h = 2166136261u;
    int found = 0;
    for (uint32_t slot = 0; slot < 10u; slot++) {
        uint32_t base = 0x77F280u + slot * 0x4E0u;
        if (MEM32(base + 0x4D0u) == 5u) {
            found = 1;
            h ^= (slot + 1u);
            h *= 16777619u;
            for (uint32_t i = 0; i < 16u; i++) {
                h ^= MEM8(base + i);
                h *= 16777619u;
            }
        }
    }
    if (found) return h ? h : 2u;
    return MEM8(0x4BDDF2u) != 0 ? 1u : 0u;
}

static inline int loop_muted(int sid, uint32_t seq, uint32_t pager_loops) {
    switch (sid) {
    case 0x47: return pager_loops >= 2u;
    case 0x40: return seq >= 6u;
    case 0x45: return seq >= 4u;
    case 0x1C: return (seq & 3u) >= 2u;
    case 0x46: return seq >= 12u || (seq % 12u) >= 6u;
    case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
        return seq >= 8u;
    default: return 0;
    }
}

static void mix_voice(voice_t *v, int32_t *out, int frames) {
    int bps = (v->format & DIG_F_16BITS_MASK) ? 2 : 1;
    int ch = (v->format & DIG_F_STEREO_MASK) ? 2 : 1;
    uint32_t frame_bytes = (uint32_t)(bps * ch);
    uint32_t nframes = v->len / frame_bytes;
    if (!nframes || v->rate <= 0) { v->status = SMP_DONE; return; }
    uint64_t step = ((uint64_t)v->rate << 32) / OUT_RATE;
    const uint8_t *pcm = (const uint8_t *)hle_ptr(v->addr);
    int sid = joyride_cfg.tame_alarms ? gta1_loop_sid(v) : -1;
    int eff_vol = v->volume;
    if (sid == 0x47) {
        /* 0.471s timed belt pager countdown beep: 2 soft alerts per message, then silent */
        eff_vol = g_pager_loops >= 2u ? 0 : eff_vol * 28 / 100;
    } else if (sid == 0x1C) {
        /* Payphone ring: 0..25 over 4 blocks -> mute beyond 2 blocks (<=12), softer peak */
        eff_vol = eff_vol <= 12 ? 0 : (eff_vol - 12) * 15 / 13;
    } else if (sid == 0x40) {
        /* Car burglar alarm shrill 0.365s beep: mute distant, soften & cap loops */
        eff_vol = eff_vol <= 20 ? 0 : eff_vol * 35 / 100;
    } else if (sid == 0x45) {
        /* Truck/bus/van 0.503s reversing alarm: mute distant AI trucks, soften & cap */
        eff_vol = eff_vol <= 22 ? 0 : eff_vol * 38 / 100;
    } else if (sid == 0x46) {
        /* World/building 22 kHz alarm bell: tighten radius, soften & cap total ringing */
        eff_vol = eff_vol <= 38 ? 0 : (eff_vol - 38) * 35 / 51;
    } else if (sid == 0x4A) {
        /* 0.424s under-roof / tunnel radio static burst */
        eff_vol = eff_vol * (v->loop_seq >= 2u ? 12 : 28) / 100;
    } else if (sid == 0x4B) {
        /* 0.614s armed car-bomb 2 kHz beep */
        eff_vol = eff_vol <= 18 ? 0 : eff_vol * 42 / 100;
    } else if (sid == 0x35) {
        /* 0.295s damaged-engine metallic clatter loop */
        eff_vol = eff_vol * 40 / 100;
    } else if (sid >= 0x3A && sid <= 0x3F) {
        /* Car horns: keep player's own horn (>=60) crisp, mute distant & soften AI traffic jam horns */
        if (eff_vol <= 20) eff_vol = 0;
        else if (eff_vol < 60) eff_vol = eff_vol * 50 / 100;
    } else if (sid == 0x42 || sid == 0x43) {
        /* Sirens / alarm wails: trim harsh 8-bit square-wave clipping edge */
        eff_vol = eff_vol * 75 / 100;
    }
    int gl, gr;
    pan_gains(eff_vol, v->pan, &gl, &gr);
    int pause_ring = sid >= 0 ? loop_muted(sid, v->loop_seq, g_pager_loops) : 0;
    for (int i = 0; i < frames; i++) {
        uint32_t fi = (uint32_t)(v->pos >> 32);
        uint32_t end = v->loop_end && v->loops != 1 && v->loop_end / frame_bytes < nframes ? v->loop_end / frame_bytes : nframes;
        if (fi >= end) {
            if (v->loops == 1) { v->status = SMP_DONE; return; }
            if (v->loops > 1) v->loops--;
            v->loop_seq++;
            if (sid == 0x47 && g_pager_loops < 1000u) g_pager_loops++;
            if (sid >= 0) pause_ring = loop_muted(sid, v->loop_seq, g_pager_loops);
            uint32_t start = v->loop_start / frame_bytes < end ? v->loop_start / frame_bytes : 0;
            v->pos -= (uint64_t)(end - start) << 32;
            fi = (uint32_t)(v->pos >> 32);
            if (fi >= end) { v->pos = (uint64_t)start << 32; fi = start; }
        }
        if (!pause_ring) {
            const uint8_t *p = pcm + fi * frame_bytes;
            int sl, sr;
            if (bps == 2) {
                sl = (int16_t)(p[0] | p[1] << 8);
                sr = ch == 2 ? (int16_t)(p[2] | p[3] << 8) : sl;
            } else {
                int signed8 = v->flags & DIG_PCM_SIGN;
                sl = signed8 ? (int8_t)p[0] * 256 : (p[0] - 128) * 256;
                sr = ch == 2 ? (signed8 ? (int8_t)p[1] * 256 : (p[1] - 128) * 256) : sl;
            }
            out[2 * i]     += sl * gl >> 14;
            out[2 * i + 1] += sr * gr >> 14;
        }
        v->pos += step;
    }
}

/* Fill the stream's cache so that frame `fi` is in it; 0 at end of data. */
/* IMA ADPCM, as Microsoft's WAV holds it: blocks of block_align bytes, each
 * starting with a header per channel (the first sample, the step index),
 * then 4-bit codes, a channel's eight at a time in four bytes, low nibble
 * first. One block decoded into buf: spb frames of 16-bit PCM. */
static const int16_t IMA_STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
    5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767 };
static const int8_t IMA_INDEX[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };

static uint32_t adpcm_frames(const stream_t *s) {
    uint32_t blocks = s->data_len / s->block_align, rest = s->data_len % s->block_align;
    uint32_t f = blocks * s->spb;
    uint32_t hdr = 4u * (uint32_t)s->channels;
    if (rest > hdr) f += 1 + (rest - hdr) * 2 / (uint32_t)s->channels;     /* a short last block */
    return f;
}

static int adpcm_block(stream_t *s, uint32_t block) {
    uint8_t in[8192];
    uint32_t n = s->block_align < sizeof in ? s->block_align : sizeof in;
    fseek(s->f, (long)(s->data_off + block * s->block_align), SEEK_SET);
    uint32_t got = (uint32_t)fread(in, 1, n, s->f);
    int ch = s->channels;
    if (got < 4u * (uint32_t)ch) return 0;
    int16_t *out = (int16_t *)s->buf;
    uint32_t max = sizeof s->buf / (2u * (uint32_t)ch);
    int pred[2], idx[2];
    for (int c = 0; c < ch; c++) {
        pred[c] = (int16_t)(in[4 * c] | in[4 * c + 1] << 8);
        idx[c] = in[4 * c + 2] > 88 ? 88 : in[4 * c + 2];
        out[c] = (int16_t)pred[c];
    }
    uint32_t frames = 1;
    const uint8_t *p = in + 4 * ch, *end = in + got;
    while (p + 4 * ch <= end && frames + 8 <= max) {
        for (int c = 0; c < ch; c++, p += 4)
            for (int k = 0; k < 8; k++) {
                int code = p[k >> 1] >> ((k & 1) * 4) & 15;
                int step = IMA_STEP[idx[c]];
                int diff = step >> 3;
                if (code & 4) diff += step;
                if (code & 2) diff += step >> 1;
                if (code & 1) diff += step >> 2;
                pred[c] += code & 8 ? -diff : diff;
                pred[c] = pred[c] < -32768 ? -32768 : pred[c] > 32767 ? 32767 : pred[c];
                idx[c] += IMA_INDEX[code & 7];
                idx[c] = idx[c] < 0 ? 0 : idx[c] > 88 ? 88 : idx[c];
                out[(frames + (uint32_t)k) * (uint32_t)ch + (uint32_t)c] = (int16_t)pred[c];
            }
        frames += 8;
    }
    s->buf_frame = block * s->spb;
    s->buf_frames = frames < s->spb ? frames : s->spb;
    return 1;
}

static uint32_t stream_frames(const stream_t *s) {
    if (s->is_custom) return s->pcm_frames;
    if (!s->channels || !s->bits) return 0;
    return s->adpcm ? adpcm_frames(s) : s->data_len / (uint32_t)(s->channels * s->bits / 8);
}

static int stream_fetch(stream_t *s, uint32_t fi) {
    if (s->adpcm) {
        if (fi >= adpcm_frames(s)) return 0;
        if (fi >= s->buf_frame && fi < s->buf_frame + s->buf_frames) return 1;
        return adpcm_block(s, fi / s->spb) && fi < s->buf_frame + s->buf_frames;
    }
    uint32_t fb = (uint32_t)(s->channels * s->bits / 8);
    uint32_t total = s->data_len / fb;
    if (fi >= total) return 0;
    if (fi >= s->buf_frame && fi < s->buf_frame + s->buf_frames) return 1;
    uint32_t want = sizeof s->buf / fb;
    if (fi + want > total) want = total - fi;
    fseek(s->f, (long)(s->data_off + fi * fb), SEEK_SET);
    s->buf_frames = (uint32_t)fread(s->buf, fb, want, s->f);
    s->buf_frame = fi;
    return s->buf_frames > 0;
}

static void mix_stream(stream_t *s, int32_t *out, int frames) {
    if (s->is_custom) {
        if (!s->pcm_buf || !s->pcm_frames) return;
        uint64_t step = ((uint64_t)s->rate << 32) / OUT_RATE;
        int gl, gr;
        pan_gains(s->volume, 64, &gl, &gr);
        for (int i = 0; i < frames; i++) {
            uint32_t fi = (uint32_t)(s->pos >> 32);
            if (fi >= s->pcm_frames) {
                s->custom_advance = 1;
                s->pos = 0;
                return;
            }
            int sl = s->pcm_buf[2u * fi];
            int sr = s->pcm_buf[2u * fi + 1u];
            out[2 * i]     += sl * gl >> 14;
            out[2 * i + 1] += sr * gr >> 14;
            s->pos += step;
        }
        return;
    }
    if (!s->f) return;
    uint64_t step = ((uint64_t)s->rate << 32) / OUT_RATE;
    if (s->muted && joyride_cfg.tame_alarms) {          /* keep its place, make no sound */
        s->pos += step * (uint64_t)frames;
        uint32_t total = stream_frames(s);
        if (total && (uint32_t)(s->pos >> 32) >= total) {
            if (s->loops == 1) { s->status = SMP_DONE; return; }
            if (s->loops > 1) s->loops--;
            s->pos = 0;
        }
        return;
    }
    uint32_t fb = (uint32_t)(s->channels * s->bits / 8);
    int gl, gr;
    pan_gains(s->volume, 64, &gl, &gr);
    for (int i = 0; i < frames; i++) {
        uint32_t fi = (uint32_t)(s->pos >> 32);
        if (!stream_fetch(s, fi)) {
            if (s->loops == 1) { s->status = SMP_DONE; return; }
            if (s->loops > 1) s->loops--;
            s->pos = 0;
            if (!stream_fetch(s, 0)) { s->status = SMP_DONE; return; }
            fi = 0;
        }
        const uint8_t *p = s->buf + (fi - s->buf_frame) * fb;
        int sl, sr;
        if (s->bits == 16) {
            sl = (int16_t)(p[0] | p[1] << 8);
            sr = s->channels == 2 ? (int16_t)(p[2] | p[3] << 8) : sl;
        } else {
            sl = (p[0] - 128) * 256;
            sr = s->channels == 2 ? (p[1] - 128) * 256 : sl;
        }
        out[2 * i]     += sl * gl >> 14;
        out[2 * i + 1] += sr * gr >> 14;
        s->pos += step;
    }
}

static void mix_out(Uint8 *stream, int len) {
    int frames = len / 4;
    int32_t acc[4096 * 2];
    int16_t *o = (int16_t *)stream;
    while (frames > 0) {
        int n = frames > 4096 ? 4096 : frames;
        memset(acc, 0, sizeof(int32_t) * 2 * (size_t)n);
        pthread_mutex_lock(&g_mix);
        if (joyride_game == 1 && joyride_cfg.tame_alarms) {
            uint32_t sig = gta1_pager_state5_sig();
            uint64_t now = SDL_GetTicks();
            if (!sig) {
                if (g_pager_sig && now - g_pager_quiet_ms > 1200u) {
                    g_pager_sig = 0;
                    g_pager_loops = 0;
                }
            } else {
                g_pager_quiet_ms = now;
                if (sig != g_pager_sig) {
                    g_pager_sig = sig;
                    g_pager_loops = 0;
                }
            }
        }
        for (int i = 0; i < MAX_SAMPLES; i++)
            if (g_voice[i].handle && g_voice[i].status == SMP_PLAYING) mix_voice(&g_voice[i], acc, n);
        for (int i = 0; i < MAX_STREAMS; i++)
            if (g_stream[i].handle && g_stream[i].status == SMP_PLAYING) mix_stream(&g_stream[i], acc, n);
        mix_takedown_sfx(acc, n);
        {   /* JOYRIDE_AUDIO_LOG: once a second, what is sounding */
            static int on = -1;
            static uint64_t last;
            if (on < 0) on = getenv("JOYRIDE_AUDIO_LOG") != NULL;
            uint64_t now = SDL_GetTicks();
            if (on && now - last >= 1000) {
                last = now;
                for (int i = 0; i < MAX_SAMPLES; i++) {
                    voice_t *v = &g_voice[i];
                    if (!v->handle || v->status != SMP_PLAYING) continue;
                    int sid = -1;
                    uint32_t base = joyride_game == 1 ? MEM32(0x770FECu) : 0;
                    if (base >= 0x10000u && base < 0x7F000000u && v->addr >= base)
                        for (uint32_t s = 0; s < 0x83u; s++)
                            if (MEM32(0x7709C8u + s * 12u) == v->addr - base) { sid = (int)s; break; }
                    fprintf(stderr, "[mss] t=%u playing voice=%d sid=0x%02X len=%u rate=%d loops=%d vol=%d seq=%u\n",
                            (unsigned)now, i, sid < 0 ? 0xFF : sid, v->len, v->rate, v->loops, v->volume, v->loop_seq);
                }
                for (int i = 0; i < MAX_STREAMS; i++) {
                    stream_t *s = &g_stream[i];
                    if (!s->handle || s->status != SMP_PLAYING) continue;
                    fprintf(stderr, "[mss] t=%u playing stream=%d track=%d car=%d vol=%d loops=%d muted=%d pos=%.1fs\n",
                            (unsigned)now, i, s->track, s->is_car_radio, s->volume, s->loops, s->muted,
                            s->rate > 0 ? (double)(s->pos >> 32) / s->rate : 0.0);
                }
            }
        }
        pthread_mutex_unlock(&g_mix);
        for (int i = 0; i < 2 * n; i++) o[i] = (int16_t)clamp16(acc[i]);
        {   /* JOYRIDE_AUDIO_DUMP=<file>: the mix as raw 48 kHz stereo s16 (debugging) */
            static FILE *df;
            static int dtried;
            if (!dtried) { dtried = 1; const char *p = getenv("JOYRIDE_AUDIO_DUMP"); if (p) df = fopen(p, "wb"); }
            if (df) fwrite(o, 4, (size_t)n, df);
        }
        o += 2 * n;
        frames -= n;
    }
}

/* SDL3: a stream that asks for audio as it needs it. */
static void stream_cb(void *ud, SDL_AudioStream *st, int additional, int total) {
    (void)ud; (void)total;
    static Uint8 buf[16384];
    while (additional > 0) {
        int n = (additional > (int)sizeof buf ? (int)sizeof buf : additional) & ~3;
        if (n <= 0) break;
        mix_out(buf, n);
        SDL_PutAudioStreamData(st, buf, n);
        additional -= n;
    }
}

static void audio_open(void) {
    if (g_sdl_out) return;
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "game");
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "[mss] no audio: %s\n", SDL_GetError());
        return;
    }
    SDL_AudioSpec want = { SDL_AUDIO_S16, 2, OUT_RATE };
    g_sdl_out = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &want, stream_cb, NULL);
    if (g_sdl_out) SDL_ResumeAudioStreamDevice(g_sdl_out);
    else fprintf(stderr, "[mss] no audio device: %s\n", SDL_GetError());
}

/* ---- held: the pause (and the settings) in play ------------------------------
 * Everything of the game's that goes on by itself stops: the sound (the
 * device paused, so music and effects carry on where they were), the
 * timers that drive the game (their threads wait, without firing), and the
 * clock the game reads (AIL_ms_count: the time held is taken out of it). */
static volatile int g_held;
static uint64_t g_held_t0, g_held_total;

void joyride_game_hold(int on) {
    if (on == g_held) return;
    if (on) {
        g_held_t0 = SDL_GetTicks();
        if (g_sdl_out) SDL_PauseAudioStreamDevice(g_sdl_out);
    } else {
        g_held_total += SDL_GetTicks() - g_held_t0;
        if (g_sdl_out) SDL_ResumeAudioStreamDevice(g_sdl_out);
    }
    g_held = on;
}

/* ---- timers ---------------------------------------------------------------- */

static void *timer_thread(void *arg) {
    atimer_t *t = (atimer_t *)arg;
    uint64_t due = SDL_GetTicks() * 1000;
    while (!t->released) {
        if (!t->running || !t->period_us || g_held) { usleep(1000); due = SDL_GetTicks() * 1000; continue; }
        due += t->period_us;
        int64_t wait = (int64_t)due - (int64_t)(SDL_GetTicks() * 1000);
        if (wait > 0) usleep((useconds_t)wait);
        else if (wait < -200000) due = SDL_GetTicks() * 1000;      /* far behind: no catch-up storm */
        if (t->running && !t->released) {
            uint32_t a[1] = { t->user };
            hle_call_guest(t->callback, 1, a);
        }
    }
    t->used = 0;
    return NULL;
}

/* ---- the shims --------------------------------------------------------------- */

static void a_startup(void)  { g_t0_ms = SDL_GetTicks(); RET(1, 0); }
static void a_shutdown(void) {
    for (int i = 0; i < MAX_TIMERS; i++) if (g_timer[i].used) g_timer[i].released = 1;
    if (g_sdl_out) { SDL_DestroyAudioStream(g_sdl_out); g_sdl_out = NULL; }
    pthread_mutex_lock(&g_mix);
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_stream[i].f) fclose(g_stream[i].f);
        free(g_stream[i].pcm_buf);
        memset(&g_stream[i], 0, sizeof g_stream[i]);
    }
    pthread_mutex_unlock(&g_mix);
    RET(0, 0);
}
static void a_set_preference(void) { RET(0, 2); }            /* (number, value) -> previous */
static void a_ms_count(void) {
    uint64_t now = g_held ? g_held_t0 : SDL_GetTicks();
    RET((uint32_t)(now - g_held_total - g_t0_ms), 0);
}
static void a_mem_alloc_lock(void) { RET(hle_va(hle_alloc(A32(0) ? A32(0) : 1)), 1); }
static void a_mem_free_lock(void)  { if (A32(0)) hle_free(hle_ptr(A32(0))); RET(0, 1); }

/* (HDIGDRIVER *drvr, LPHWAVEOUT *lphWaveOut, s32 device, LPWAVEFORMAT fmt) -> 0 ok */
static void a_waveOutOpen(void) {
    audio_open();
    if (!g_driver) g_driver = new_handle(64);
    if (A32(0)) MEM32(A32(0)) = g_driver;
    if (A32(1)) MEM32(A32(1)) = 0;
    RET(0, 4);
}
static void a_waveOutClose(void) { RET(0, 1); }
/* (drv, s32 *rate, s32 *format, char *string) */
static void a_digital_configuration(void) {
    if (A32(1)) MEM32(A32(1)) = OUT_RATE;
    if (A32(2)) MEM32(A32(2)) = DIG_F_16BITS_MASK | DIG_F_STEREO_MASK;
    if (A32(3)) strcpy(ASTR(3), "joyride software mixer");
    RET(0, 4);
}
static void a_set_digital_master_volume(void) { g_master = clamp127((int32_t)A32(1)); RET(0, 2); }

static void a_allocate_sample_handle(void) {
    pthread_mutex_lock(&g_mix);
    for (int i = 0; i < MAX_SAMPLES; i++) if (!g_voice[i].handle) {
        memset(&g_voice[i], 0, sizeof g_voice[i]);
        g_voice[i].handle = new_handle(64);
        g_voice[i].status = SMP_DONE;
        g_voice[i].volume = 127; g_voice[i].pan = 64; g_voice[i].loops = 1; g_voice[i].rate = 11025;
        uint32_t h = g_voice[i].handle;
        pthread_mutex_unlock(&g_mix);
        RET(h, 1);
    }
    pthread_mutex_unlock(&g_mix);
    RET(0, 1);
}
static void a_release_sample_handle(void) {
    pthread_mutex_lock(&g_mix);
    voice_t *v = voice_of(A32(0));
    if (v) { hle_free(hle_ptr(v->handle)); memset(v, 0, sizeof *v); }
    pthread_mutex_unlock(&g_mix);
    RET(0, 1);
}
static void a_init_sample(void) {
    pthread_mutex_lock(&g_mix);
    voice_t *v = voice_of(A32(0));
    if (v) {
        uint32_t h = v->handle;
        memset(v, 0, sizeof *v);
        v->handle = h; v->status = SMP_DONE;
        v->volume = 127; v->pan = 64; v->loops = 1; v->rate = 11025;
    }
    pthread_mutex_unlock(&g_mix);
    RET(0, 1);
}

#define VOICE_SET(fn, argc, body) static void fn(void) { \
    pthread_mutex_lock(&g_mix); voice_t *v = voice_of(A32(0)); if (v) { body; } \
    pthread_mutex_unlock(&g_mix); RET(0, argc); }

VOICE_SET(a_set_sample_type,          3, v->format = (int)A32(1); v->flags = (int)A32(2))
VOICE_SET(a_set_sample_address,       3, v->addr = A32(1); v->len = A32(2); v->pos = 0; v->loop_seq = 0)
VOICE_SET(a_set_sample_playback_rate, 2, v->rate = (int)A32(1))
VOICE_SET(a_set_sample_volume,        2, v->volume = clamp127((int32_t)A32(1)))
VOICE_SET(a_set_sample_pan,           2, v->pan = clamp127((int32_t)A32(1)))
VOICE_SET(a_set_sample_loop_count,    2, v->loops = (int)A32(1))
/* JOYRIDE_AUDIO_LOG=1: each sample started, with its GTA 1 sound-table index (for tracking down loops) */
static void audio_log_start(const voice_t *v) {
    static int on = -1;
    if (on < 0) on = getenv("JOYRIDE_AUDIO_LOG") != NULL;
    if (!on) return;
    int sid = -1;
    uint32_t base = joyride_game == 1 ? MEM32(0x770FECu) : 0;
    if (base >= 0x10000u && base < 0x7F000000u && v->addr >= base) {
        uint32_t off = v->addr - base;
        for (uint32_t s = 0; s < 0x83u; s++)
            if (MEM32(0x7709C8u + s * 12u) == off) { sid = (int)s; break; }
    }
    fprintf(stderr, "[mss] t=%u start voice=%d sid=0x%02X len=%u rate=%d loops=%d vol=%d pan=%d caller=0x%08X\n",
            (unsigned)SDL_GetTicks(), (int)(v - g_voice), sid < 0 ? 0xFF : sid, v->len, v->rate, v->loops,
            v->volume, v->pan, g_cur_func);
}
VOICE_SET(a_start_sample,             1, v->pos = 0; v->loop_seq = 0; v->status = SMP_PLAYING; audio_log_start(v))
VOICE_SET(a_end_sample,               1, v->status = SMP_DONE)
VOICE_SET(a_set_sample_loop_block,    3, v->loop_start = A32(1); v->loop_end = (int32_t)A32(2) < 0 ? 0 : A32(2))

/* ---- Miles' 3D sound: no provider. GTA2 asks for one (enumerate), finds
 * none, and plays its sounds as plain samples; the rest is answered as a
 * Miles with no 3D would, should anything call it. */
static void a_enumerate_3D_providers(void) { RET(0, 3); }       /* (&next, &dest, &name): none */
static void a_open_3D_provider(void) { if (A32(0)) MEM32(A32(0)) = 0; RET(1, 1); }   /* M3D_NOTINIT */
static void a_none1(void) { RET(0, 1); }
static void a_none2(void) { RET(0, 2); }
static void a_none3(void) { RET(0, 3); }
static void a_none4(void) { RET(0, 4); }
static void a_none5(void) { RET(0, 5); }
static void a_sample3d_status(void) { RET(SMP_DONE, 1); }
static void a_delay(void) { SDL_Delay(A32(0) * 1000u / 60u); RET(0, 1); }          /* in 60ths of a second */
static void a_one1(void) { RET(1, 1); }

static void a_sample_status(void) {
    pthread_mutex_lock(&g_mix);
    voice_t *v = voice_of(A32(0));
    int st = v ? v->status : SMP_FREE;
    pthread_mutex_unlock(&g_mix);
    RET(st, 1);
}

/* WAV header: find fmt and data chunks. */
static int wav_parse(stream_t *s) {
    uint8_t h[12];
    if (fread(h, 1, 12, s->f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return 0;
    for (;;) {
        uint8_t c[8];
        if (fread(c, 1, 8, s->f) != 8) return 0;
        uint32_t n = (uint32_t)(c[4] | c[5] << 8 | c[6] << 16 | (uint32_t)c[7] << 24);
        if (!memcmp(c, "fmt ", 4)) {
            uint8_t f[20];
            uint32_t want = n >= 20 ? 20 : 16;
            if (n < 16 || fread(f, 1, want, s->f) != want) return 0;
            int tag = f[0] | f[1] << 8;
            if (tag != 1 && tag != 0x11) return 0;           /* PCM, or IMA ADPCM */
            s->channels = f[2] | f[3] << 8;
            s->rate = (int)(f[4] | f[5] << 8 | f[6] << 16 | (uint32_t)f[7] << 24);
            s->bits = f[14] | f[15] << 8;
            if (tag == 0x11) {
                s->block_align = (uint32_t)(f[12] | f[13] << 8);
                s->spb = want == 20 ? (uint32_t)(f[18] | f[19] << 8) : 0;
                if (!s->spb && s->channels) s->spb = (s->block_align - 4u * (uint32_t)s->channels) * 2 / (uint32_t)s->channels + 1;
                if (s->bits != 4 || s->channels < 1 || s->channels > 2 || !s->block_align || !s->spb) return 0;
                s->adpcm = 1, s->bits = 16;                  /* what it decodes to */
            }
            fseek(s->f, (long)(n - want + (n & 1)), SEEK_CUR);
        } else if (!memcmp(c, "data", 4)) {
            s->data_off = (uint32_t)ftell(s->f);
            s->data_len = n;
            return s->channels && s->rate && (s->bits == 8 || s->bits == 16);
        } else {
            fseek(s->f, (long)(n + (n & 1)), SEEK_CUR);
        }
    }
}

/* ---- the radio: L1/R1 in a car (src/platform/pad.c) & Pager 3:FM -----------
 * Fixes the 2004 Rockstar Classics GTA 1 WINO Track1..Track10.wav shift where
 * Track1.wav is the GTA Theme ("Joyride"), Track2..Track8.wav are the 7 radio
 * stations, Track9.wav is the Police Radio Scanner, and Track10.wav is on-foot
 * City Street Ambience — while leaving retail CD and London 1969/1961 untouched.
 * Also supports a Custom FM playlist from mods/<profile>/radio/ & mods/radio/. */
#define TRACKS 10
#define MAX_CUSTOM_TRACKS 128
static int g_radio_offset;
static int g_last_radio_track = 1;
static int g_pending_preset_station;
static int g_rc_layout = -1; /* -1 unprobed, 0 retail/London, 1 Rockstar Classics GTA1 */

/* Logical station names for Rockstar Classics GTA 1 (1..9 + optional 10 Custom FM) */
static const char *const k_gta1_rc_stations[9] = {
    "Head Radio",
    "B'klyn Underground",
    "N-CT FM",
    "Fergus Buckner FM",
    "It's Unleashed",
    "The Fix FM",
    "Funkotronic",
    "Joyride Theme FM",
    "Police Scanner",
};

/* Logical station -> physical Track<N>.wav file number on Rockstar Classics GTA 1 */
static const int k_gta1_rc_phys[9] = { 2, 3, 4, 5, 6, 7, 8, 1, 9 };

static const char *const k_gta1_classic_stations[TRACKS] = {
    "Head Radio",
    "B'klyn Underground",
    "N-CT FM",
    "Fergus Buckner FM",
    "It's Unleashed",
    "The Fix FM",
    "Funkotronic",
    "Police Scanner",
    "Joyride Theme FM",
    "Studio Mix",
};

static const char *const k_london_stations[TRACKS] = {
    "Bush Sounds",
    "Heavy Monster Sound",
    "Blowup Radio",
    "Kaleidoscope",
    "Sound of Soho",
    "Radio Penelope",
    "Radio Andorra",
    "Westminster Wireless",
    "Pirate 69 FM",
    "Carnaby Beat",
};

typedef struct {
    char path[1024];
    char title[96];
} custom_track_t;

static custom_track_t g_custom_tracks[MAX_CUSTOM_TRACKS];
static int g_custom_count;
static int g_custom_scanned;
static int g_custom_cur_idx;
static char g_custom_title[96];

static int is_london_radio(void) {
    const char *p = getenv("JOYRIDE_PROFILE");
    if (p) {
        for (const char *s = p; *s; s++) {
            if ((s[0] == 'l' || s[0] == 'L') && (s[1] == 'o' || s[1] == 'O') &&
                (s[2] == 'n' || s[2] == 'N') && (s[3] == 'd' || s[3] == 'D'))
                return 1;
        }
    }
    if (joyride_game == 1) {
        uint8_t c0 = MEM8(0x6B3E88u), c1 = MEM8(0x6B3E89u);
        if ((c0 == 'u' || c0 == 'U') && (c1 == 'k' || c1 == 'K')) return 1;
    }
    return 0;
}

static int wav_probe_secs(const char *guest_path) {
    char host[1024];
    if (!hle_host_path(guest_path, host, sizeof host)) return -1;
    stream_t t;
    memset(&t, 0, sizeof t);
    t.f = fopen(host, "rb");
    if (!t.f) return -1;
    int ok = wav_parse(&t);
    fclose(t.f);
    if (!ok || t.rate <= 0) return -1;
    return (int)(stream_frames(&t) / (uint32_t)t.rate);
}

static int is_rockstar_classics_gta1_layout(void) {
    if (joyride_game != 1 || is_london_radio()) return 0;
    if (g_rc_layout >= 0) return g_rc_layout;
    int d1 = wav_probe_secs("..//music//track1.wav");
    int d9 = wav_probe_secs("..//music//track9.wav");
    int d10 = wav_probe_secs("..//music//track10.wav");
    if (d1 >= 90 && d1 <= 180 && d9 >= 35 && d9 <= 90 && d10 >= 45 && d10 <= 110) {
        g_rc_layout = 1;
        fprintf(stderr, "[mss] Rockstar Classics GTA1 WAV layout detected (track1=%ds track9=%ds track10=%ds): remapping radio/scanner/ambience\n",
                d1, d9, d10);
    } else {
        g_rc_layout = 0;
    }
    return g_rc_layout;
}

static int has_audio_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || !dot[1]) return 0;
    if (!strcasecmp(dot, ".wav")) return 1;
#ifdef JOYRIDE_WITH_FFMPEG
    if (!strcasecmp(dot, ".mp3") || !strcasecmp(dot, ".ogg") ||
        !strcasecmp(dot, ".flac") || !strcasecmp(dot, ".m4a") ||
        !strcasecmp(dot, ".aac") || !strcasecmp(dot, ".opus"))
        return 1;
#endif
    return 0;
}

static int cmp_custom_track(const void *a, const void *b) {
    return strcasecmp(((const custom_track_t *)a)->title, ((const custom_track_t *)b)->title);
}

static void custom_radio_scan(void) {
    if (g_custom_scanned) return;
    g_custom_scanned = 1;
    g_custom_count = 0;
    char dirs[2][1024];
    int nd = joyride_mods_radio_dirs(dirs);
    for (int di = 0; di < nd && g_custom_count < MAX_CUSTOM_TRACKS; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d)) && g_custom_count < MAX_CUSTOM_TRACKS) {
            if (e->d_name[0] == '.' || !has_audio_ext(e->d_name)) continue;
            char full[1024];
            snprintf(full, sizeof full, "%s/%s", dirs[di], e->d_name);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            custom_track_t *ct = &g_custom_tracks[g_custom_count++];
            snprintf(ct->path, sizeof ct->path, "%s", full);
            snprintf(ct->title, sizeof ct->title, "%s", e->d_name);
            char *dot = strrchr(ct->title, '.');
            if (dot) *dot = 0;
        }
        closedir(d);
    }
    if (g_custom_count > 1)
        qsort(g_custom_tracks, (size_t)g_custom_count, sizeof g_custom_tracks[0], cmp_custom_track);
    if (g_custom_count > 0)
        fprintf(stderr, "[mss] Custom FM: found %d user track%s\n", g_custom_count, g_custom_count == 1 ? "" : "s");
}

static int base_station_count(void) {
    if (is_london_radio()) return TRACKS;
    return is_rockstar_classics_gta1_layout() ? 9 : TRACKS;
}

static int custom_fm_station_id(void) {
    custom_radio_scan();
    return g_custom_count > 0 ? (base_station_count() + 1) : 0;
}

int joyride_radio_station_count(void) {
    int base = base_station_count();
    return custom_fm_station_id() ? (base + 1) : base;
}

const char *joyride_radio_custom_track_title(void) {
    return g_custom_title[0] ? g_custom_title : "";
}

const char *joyride_radio_name(int track) {
    int cfm = custom_fm_station_id();
    if (cfm && track == cfm) return "Custom FM";
    int base = base_station_count();
    if (track < 1 || track > base) track = 1;
    if (is_london_radio()) return k_london_stations[track - 1];
    if (is_rockstar_classics_gta1_layout()) return k_gta1_rc_stations[track - 1];
    return k_gta1_classic_stations[track - 1];
}

int joyride_radio_current(void) {
    pthread_mutex_lock(&g_mix);
    int cur = g_last_radio_track;
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_stream[i].handle && g_stream[i].is_car_radio && g_stream[i].track) {
            cur = g_stream[i].track;
            break;
        }
    }
    pthread_mutex_unlock(&g_mix);
    int max_st = joyride_radio_station_count();
    return (cur >= 1 && cur <= max_st) ? cur : 1;
}

static int gta1_player_in_vehicle(void) {
    if (joyride_game != 1 || !MEM8(0x502F34u)) return 0;
    if (MEM32(0x4AB2E0u) == 0x0Au) return 0; /* on-foot city ambience active */
    uint32_t p = MEM32(0x74F83Cu) & 3u;
    uint32_t rec = 0x74F160u + p * 444u;
    return MEM32(rec + 0xA4u) != 2u; /* 2 == on foot */
}

static int track_of(const char *name) {
    const char *t = strstr(name, "track");
    if (!t) t = strstr(name, "Track");
    if (!t) t = strstr(name, "TRACK");
    int n;
    if (!t || (!strstr(name, "music") && !strstr(name, "MUSIC") && !strstr(name, "Music")) ||
        sscanf(t + 5, "%d", &n) != 1 || n < 1 || n > TRACKS)
        return 0;
    return n;
}

static int station_to_phys_file(int station) {
    if (!is_london_radio() && is_rockstar_classics_gta1_layout()) {
        if (station >= 1 && station <= 9) return k_gta1_rc_phys[station - 1];
        return 2;
    }
    if (station < 1 || station > TRACKS) return 1;
    return station;
}

static int decode_wav_to_s16_stereo(const char *host, int16_t **out_pcm, uint32_t *out_frames) {
    SDL_AudioSpec src_spec;
    Uint8 *src_buf = NULL;
    Uint32 src_len = 0;
    if (!SDL_LoadWAV(host, &src_spec, &src_buf, &src_len)) return 0;
    SDL_AudioSpec dst_spec = { SDL_AUDIO_S16, 2, OUT_RATE };
    Uint8 *dst_buf = NULL;
    int dst_len = 0;
    bool ok = SDL_ConvertAudioSamples(&src_spec, src_buf, (int)src_len, &dst_spec, &dst_buf, &dst_len);
    SDL_free(src_buf);
    if (!ok || !dst_buf || dst_len < 4) {
        if (dst_buf) SDL_free(dst_buf);
        return 0;
    }
    int16_t *pcm = (int16_t *)malloc((size_t)dst_len);
    if (!pcm) { SDL_free(dst_buf); return 0; }
    memcpy(pcm, dst_buf, (size_t)dst_len);
    SDL_free(dst_buf);
    *out_pcm = pcm;
    *out_frames = (uint32_t)(dst_len / 4);
    return 1;
}

#ifdef JOYRIDE_WITH_FFMPEG
static int decode_ffmpeg_to_s16_stereo(const char *host, int16_t **out_pcm, uint32_t *out_frames) {
    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, host, NULL, NULL) < 0) return 0;
    if (avformat_find_stream_info(fmt, NULL) < 0) { avformat_close_input(&fmt); return 0; }
    int si = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (si < 0) { avformat_close_input(&fmt); return 0; }
    AVCodecParameters *par = fmt->streams[si]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(par->codec_id);
    if (!codec) { avformat_close_input(&fmt); return 0; }
    AVCodecContext *cc = avcodec_alloc_context3(codec);
    if (!cc || avcodec_parameters_to_context(cc, par) < 0 || avcodec_open2(cc, codec, NULL) < 0) {
        if (cc) avcodec_free_context(&cc);
        avformat_close_input(&fmt);
        return 0;
    }
    int src_ch = cc->ch_layout.nb_channels > 0 ? cc->ch_layout.nb_channels : 2;
    int src_rate = cc->sample_rate > 0 ? cc->sample_rate : 44100;
    SDL_AudioSpec src_spec = { SDL_AUDIO_F32, src_ch > 2 ? 2 : src_ch, src_rate };
    SDL_AudioSpec dst_spec = { SDL_AUDIO_S16, 2, OUT_RATE };
    SDL_AudioStream *conv = SDL_CreateAudioStream(&src_spec, &dst_spec);
    if (!conv) {
        avcodec_free_context(&cc);
        avformat_close_input(&fmt);
        return 0;
    }
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    float *tmp = NULL;
    size_t tmp_cap = 0;
    uint8_t *pcm_bytes = NULL;
    size_t pcm_len = 0, pcm_cap = 0;
    const size_t max_bytes = 96u * 1024u * 1024u; /* cap 96 MB (~8.5 min stereo 48kHz) per song */
    int out_ch = src_spec.channels;

    while (pkt && fr && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == si && avcodec_send_packet(cc, pkt) >= 0) {
            while (avcodec_receive_frame(cc, fr) >= 0) {
                int ns = fr->nb_samples;
                size_t need = (size_t)ns * (size_t)out_ch;
                if (need > tmp_cap) {
                    float *nt = (float *)realloc(tmp, need * sizeof(float));
                    if (!nt) break;
                    tmp = nt;
                    tmp_cap = need;
                }
                int f = fr->format;
                int planar = av_sample_fmt_is_planar((enum AVSampleFormat)f);
                int nch = fr->ch_layout.nb_channels > 0 ? fr->ch_layout.nb_channels : src_ch;
                for (int i = 0; i < ns; i++) {
                    for (int c = 0; c < out_ch; c++) {
                        int sc = c < nch ? c : 0;
                        float v = 0.0f;
                        if (f == AV_SAMPLE_FMT_FLTP) v = ((const float *)fr->data[sc])[i];
                        else if (f == AV_SAMPLE_FMT_FLT) v = ((const float *)fr->data[0])[i * nch + sc];
                        else if (f == AV_SAMPLE_FMT_S16P) v = ((const int16_t *)fr->data[sc])[i] / 32768.0f;
                        else if (f == AV_SAMPLE_FMT_S16) v = ((const int16_t *)fr->data[0])[i * nch + sc] / 32768.0f;
                        else if (f == AV_SAMPLE_FMT_S32P) v = (float)(((const int32_t *)fr->data[sc])[i] / 2147483648.0);
                        else if (f == AV_SAMPLE_FMT_S32) v = (float)(((const int32_t *)fr->data[0])[i * nch + sc] / 2147483648.0);
                        else if (f == AV_SAMPLE_FMT_DBLP) v = (float)((const double *)fr->data[sc])[i];
                        else if (f == AV_SAMPLE_FMT_DBL) v = (float)((const double *)fr->data[0])[i * nch + sc];
                        else if (f == AV_SAMPLE_FMT_U8P) v = (((const uint8_t *)fr->data[sc])[i] - 128) / 128.0f;
                        else if (f == AV_SAMPLE_FMT_U8) v = (((const uint8_t *)fr->data[0])[i * nch + sc] - 128) / 128.0f;
                        (void)planar;
                        tmp[(size_t)i * (size_t)out_ch + (size_t)c] = v;
                    }
                }
                SDL_PutAudioStreamData(conv, tmp, (int)(need * sizeof(float)));
                int avail = SDL_GetAudioStreamAvailable(conv);
                if (avail > 0 && pcm_len + (size_t)avail <= max_bytes) {
                    if (pcm_len + (size_t)avail > pcm_cap) {
                        size_t nc = pcm_cap ? pcm_cap * 2 : 1024u * 1024u;
                        while (nc < pcm_len + (size_t)avail) nc *= 2;
                        uint8_t *nb = (uint8_t *)realloc(pcm_bytes, nc);
                        if (!nb) break;
                        pcm_bytes = nb;
                        pcm_cap = nc;
                    }
                    int got = SDL_GetAudioStreamData(conv, pcm_bytes + pcm_len, avail);
                    if (got > 0) pcm_len += (size_t)got;
                }
                av_frame_unref(fr);
            }
        }
        av_packet_unref(pkt);
        if (pcm_len >= max_bytes) break;
    }
    SDL_FlushAudioStream(conv);
    int avail = SDL_GetAudioStreamAvailable(conv);
    if (avail > 0 && pcm_len + (size_t)avail <= max_bytes) {
        if (pcm_len + (size_t)avail > pcm_cap) {
            uint8_t *nb = (uint8_t *)realloc(pcm_bytes, pcm_len + (size_t)avail);
            if (nb) { pcm_bytes = nb; pcm_cap = pcm_len + (size_t)avail; }
        }
        if (pcm_len + (size_t)avail <= pcm_cap) {
            int got = SDL_GetAudioStreamData(conv, pcm_bytes + pcm_len, avail);
            if (got > 0) pcm_len += (size_t)got;
        }
    }
    free(tmp);
    if (fr) av_frame_free(&fr);
    if (pkt) av_packet_free(&pkt);
    SDL_DestroyAudioStream(conv);
    avcodec_free_context(&cc);
    avformat_close_input(&fmt);
    if (!pcm_bytes || pcm_len < 4) { free(pcm_bytes); return 0; }
    *out_pcm = (int16_t *)pcm_bytes;
    *out_frames = (uint32_t)(pcm_len / 4);
    return 1;
}
#endif

static int decode_custom_track(int idx, int16_t **out_pcm, uint32_t *out_frames) {
    if (idx < 0 || idx >= g_custom_count) return 0;
    const char *path = g_custom_tracks[idx].path;
    const char *dot = strrchr(path, '.');
    if (dot && !strcasecmp(dot, ".wav")) {
        if (decode_wav_to_s16_stereo(path, out_pcm, out_frames)) return 1;
    }
#ifdef JOYRIDE_WITH_FFMPEG
    if (decode_ffmpeg_to_s16_stereo(path, out_pcm, out_frames)) return 1;
#endif
    return 0;
}

static FILE *open_phys_track(int phys_n, stream_t *s) {
    char guest[64], host[1024];
    snprintf(guest, sizeof guest, "..//music//track%d.wav", phys_n);
    if (!hle_host_path(guest, host, sizeof host)) return NULL;
    stream_t t;
    memset(&t, 0, sizeof t);
    t.f = fopen(host, "rb");
    if (!t.f) return NULL;
    if (!wav_parse(&t)) { fclose(t.f); return NULL; }
    s->data_off = t.data_off, s->data_len = t.data_len;
    s->channels = t.channels, s->bits = t.bits, s->rate = t.rate;
    s->adpcm = t.adpcm, s->block_align = t.block_align, s->spb = t.spb;
    return t.f;
}

static int switch_stream_to_station(int target_station, int update_offset) {
    int cfm = custom_fm_station_id();
    int total = joyride_radio_station_count();
    if (target_station < 1 || target_station > total) return 0;

    int16_t *new_pcm = NULL;
    uint32_t new_pcm_frames = 0;
    int chosen_cidx = g_custom_cur_idx;
    if (cfm && target_station == cfm) {
        if (g_custom_count <= 0) return 0;
        for (int tries = 0; tries < g_custom_count; tries++) {
            int ci = (g_custom_cur_idx + tries) % g_custom_count;
            if (decode_custom_track(ci, &new_pcm, &new_pcm_frames)) {
                chosen_cidx = ci;
                break;
            }
        }
        if (!new_pcm) return 0;
    }

    int tuned = 0;
    int16_t *old_pcm[MAX_STREAMS] = { NULL };
    int n_old = 0;
    pthread_mutex_lock(&g_mix);
    for (int i = 0; i < MAX_STREAMS; i++) {
        stream_t *s = &g_stream[i];
        if (!s->handle || !s->is_car_radio) continue;
        if (cfm && target_station == cfm) {
            if (s->f) { fclose(s->f); s->f = NULL; }
            if (s->pcm_buf) old_pcm[n_old++] = s->pcm_buf;
            s->pcm_buf = new_pcm;
            s->pcm_frames = new_pcm_frames;
            new_pcm = NULL; /* ownership transferred (only 1 car radio stream active at once) */
            s->is_custom = 1;
            s->custom_idx = chosen_cidx;
            s->custom_advance = 0;
            s->channels = 2; s->bits = 16; s->rate = OUT_RATE; s->adpcm = 0;
            s->track = target_station;
            s->pos = 0; s->buf_frames = 0;
            g_custom_cur_idx = chosen_cidx;
            snprintf(g_custom_title, sizeof g_custom_title, "%s", g_custom_tracks[chosen_cidx].title);
        } else {
            int phys = station_to_phys_file(target_station);
            FILE *f = open_phys_track(phys, s);
            if (!f) continue;
            if (s->f) fclose(s->f);
            if (s->pcm_buf) { old_pcm[n_old++] = s->pcm_buf; s->pcm_buf = NULL; }
            s->pcm_frames = 0; s->is_custom = 0; s->custom_advance = 0;
            s->f = f; s->track = target_station; s->pos = 0; s->buf_frames = 0;
        }
        g_last_radio_track = target_station;
        if (update_offset && s->base_track > 0)
            g_radio_offset = ((target_station - s->base_track) % total + total) % total;
        tuned = target_station;
        fprintf(stderr, "[mss] radio: FM %d (%s)%s%s\n", target_station, joyride_radio_name(target_station),
                (cfm && target_station == cfm) ? " -> " : "",
                (cfm && target_station == cfm) ? g_custom_title : "");
        break;
    }
    pthread_mutex_unlock(&g_mix);
    free(new_pcm);
    for (int i = 0; i < n_old; i++) free(old_pcm[i]);
    return tuned;
}

void joyride_radio_poll(void) {
    if (joyride_game != 1) return;
    int need_idx = -1;
    int slot = -1;
    pthread_mutex_lock(&g_mix);
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_stream[i].handle && g_stream[i].is_custom && g_stream[i].custom_advance && g_custom_count > 0) {
            slot = i;
            need_idx = (g_stream[i].custom_idx + 1) % g_custom_count;
            g_stream[i].custom_advance = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_mix);
    if (slot < 0 || need_idx < 0) return;
    int16_t *pcm = NULL;
    uint32_t frames = 0;
    int chosen = need_idx;
    for (int tries = 0; tries < g_custom_count; tries++) {
        int ci = (need_idx + tries) % g_custom_count;
        if (decode_custom_track(ci, &pcm, &frames)) { chosen = ci; break; }
    }
    if (!pcm) return;
    int16_t *old = NULL;
    pthread_mutex_lock(&g_mix);
    if (g_stream[slot].handle && g_stream[slot].is_custom) {
        old = g_stream[slot].pcm_buf;
        g_stream[slot].pcm_buf = pcm;
        g_stream[slot].pcm_frames = frames;
        g_stream[slot].custom_idx = chosen;
        g_stream[slot].pos = 0;
        g_custom_cur_idx = chosen;
        snprintf(g_custom_title, sizeof g_custom_title, "%s", g_custom_tracks[chosen].title);
        pcm = NULL;
    }
    pthread_mutex_unlock(&g_mix);
    free(old);
    free(pcm);
}

void joyride_radio_step(int dir) {
    if (joyride_game == 1 && !gta1_player_in_vehicle()) return;
    int total = joyride_radio_station_count();
    if (total <= 0) return;
    int cur = joyride_radio_current();
    int next = ((cur - 1 + dir) % total + total) % total + 1;
    int tuned = switch_stream_to_station(next, 1);
    if (tuned) {
        int cfm = custom_fm_station_id();
        if (cfm && tuned == cfm && g_custom_title[0])
            joyride_toast("FM %d: Custom FM - %.28s", tuned, g_custom_title);
        else
            joyride_toast("FM %d: %s", tuned, joyride_radio_name(tuned));
    }
}

int joyride_radio_select(int track) {
    int total = joyride_radio_station_count();
    if (track < 1 || track > total) return 0;
    int tuned = 0;
    if (joyride_game != 1 || gta1_player_in_vehicle())
        tuned = switch_stream_to_station(track, 1);
    if (tuned) {
        g_pending_preset_station = 0;
        int cfm = custom_fm_station_id();
        if (cfm && track == cfm && g_custom_title[0])
            joyride_toast("FM %d: Custom FM - %.28s", track, g_custom_title);
        else
            joyride_toast("FM %d: %s", track, joyride_radio_name(track));
    } else {
        g_last_radio_track = track;
        g_pending_preset_station = track;
        joyride_toast("Preset FM %d: %s (enter a car)", track, joyride_radio_name(track));
    }
    return tuned;
}

/* (drv, char *filename, s32 stream_mem) -> HSTREAM */
/* The Rockstar Classics rip's Track9/Track10.wav are one two-tone police siren
 * (a 0.59 s cycle the whole way through) where the retail CD has a police
 * scanner and the street ambience. Tell them apart by that cycle: the loudness
 * envelope of 8 s of it repeating itself at 0.56..0.62 s. */
static int is_siren_loop(stream_t *s) {
    if (s->adpcm || s->bits != 16 || !s->rate || !s->channels) return 0;
    uint32_t fb = (uint32_t)s->channels * 2u, hop = (uint32_t)s->rate / 100u;
    uint32_t want = (uint32_t)s->rate * 8u, start = (uint32_t)s->rate * 5u;
    if ((uint64_t)(start + want) * fb > s->data_len || hop == 0) return 0;
    int16_t *pcm = malloc((size_t)want * fb);
    if (!pcm) return 0;
    long back = ftell(s->f);
    fseek(s->f, (long)(s->data_off + start * fb), SEEK_SET);
    size_t got = fread(pcm, fb, want, s->f);
    fseek(s->f, back, SEEK_SET);
    int n = (int)(got / hop);
    double env[800], mean = 0;
    if (n > 800) n = 800;
    for (int i = 0; i < n; i++) {
        double acc = 0;
        for (uint32_t k = 0; k < hop; k++) { double v = pcm[(i * hop + k) * s->channels]; acc += v * v; }
        env[i] = acc / hop, mean += env[i];
    }
    free(pcm);
    if (n < 200) return 0;
    mean /= n;
    double var = 0, best = 0;
    for (int i = 0; i < n; i++) env[i] -= mean, var += env[i] * env[i];
    if (var <= 0) return 0;
    for (int lag = 56; lag <= 62; lag++) {
        double c = 0;
        for (int i = 0; i + lag < n; i++) c += env[i] * env[i + lag];
        if (c / var > best) best = c / var;
    }
    return best > 0.75;
}

static void a_open_stream(void) {
    const char *name = ASTR(1);
    char host[1024];
    char remap_guest[64];
    const char *open_name = name;
    int guest_trk = track_of(name);
    int logical_station = 0;
    int is_car_radio = 0;
    int mute_stream = 0;

    if (joyride_game == 1 && guest_trk > 0 && g_cur_func != 0x0040C300u) {
        int in_play = (MEM8(0x502F34u) != 0);
        int native_paused = (MEM32(0x513240u) == 2u);
        if (is_rockstar_classics_gta1_layout()) {
            if (!in_play || native_paused) {
                /* Front-end menu / pause theme: Track1.wav ("Joyride") stays Track1.wav */
                logical_station = 0;
                is_car_radio = 0;
            } else if (guest_trk == 9) {
                /* On-foot stream: the game asks for track9.wav, the street ambience
                 * (retail CD track 11), which Rockstar Classics put in Track10.wav. Their
                 * rip of it is broken though: Track9.wav and Track10.wav are both the
                 * same looping two-tone police siren, so on foot it wailed forever.
                 * That rip is detected and silenced ("Tame alarms"); the real ambience,
                 * from a retail CD in mods/gta1/Music/Track10.wav, plays. */
                snprintf(remap_guest, sizeof remap_guest, "..//music//track10.wav");
                open_name = remap_guest;
                logical_station = 0;
                is_car_radio = 0;
                mute_stream = 1;
            } else if (guest_trk == 8) {
                /* Emergency / Police car radio scanner: game requests track8.wav -> Track9.wav */
                snprintf(remap_guest, sizeof remap_guest, "..//music//track9.wav");
                open_name = remap_guest;
                logical_station = 9;
                is_car_radio = 1;
            } else if (guest_trk >= 1 && guest_trk <= 7) {
                /* Civilian car radio stations 1..7: shifted +1 to Track2.wav..Track8.wav */
                snprintf(remap_guest, sizeof remap_guest, "..//music//track%d.wav", guest_trk + 1);
                open_name = remap_guest;
                logical_station = guest_trk;
                is_car_radio = 1;
            } else {
                logical_station = 0;
                is_car_radio = 0;
            }
        } else {
            /* Retail CD / London 1969 / London 1961: preserve original track numbering,
             * only marking in-vehicle streams as tunable car radio. */
            if (in_play && !native_paused && MEM32(0x4AB2E0u) != 0x0Au) {
                logical_station = guest_trk;
                is_car_radio = 1;
            }
        }
    }

    int preset_use = 0;
    if (is_car_radio && g_pending_preset_station > 0) {
        preset_use = g_pending_preset_station;
        g_pending_preset_station = 0;
    }

    if (!hle_host_path(open_name, host, sizeof host)) {
        /* Fallback to original guest name if remapped file is missing */
        if (open_name == name || !hle_host_path(name, host, sizeof host)) {
            fprintf(stderr, "[mss] open_stream %s: not found\n", name);
            RET(0, 3);
        }
    }
    pthread_mutex_lock(&g_mix);
    for (int i = 0; i < MAX_STREAMS; i++) if (!g_stream[i].handle) {
        stream_t *s = &g_stream[i];
        memset(s, 0, sizeof *s);
        s->f = fopen(host, "rb");
        if (!s->f || !wav_parse(s)) {
            if (s->f) fclose(s->f);
            memset(s, 0, sizeof *s);
            pthread_mutex_unlock(&g_mix);
            fprintf(stderr, "[mss] open_stream %s: not a PCM WAV\n", open_name);
            RET(0, 3);
        }
        s->handle = new_handle(64);
        s->status = SMP_STOPPED; s->volume = 127; s->loops = 1;
        s->is_car_radio = is_car_radio;
        s->muted = mute_stream && is_siren_loop(s);
        if (mute_stream)
            fprintf(stderr, "[mss] on-foot ambience %s: %s\n", open_name,
                    s->muted ? "a looping police siren (Rockstar Classics rip), silenced" : "street ambience, playing");
        if (s->muted && joyride_cfg.tame_alarms) {     /* once a run: tell the player why it is quiet */
            static int told;
            if (!told) {
                told = 1;
                fprintf(stderr, "[mss] City sounds missing: this GTA 1 copy ships a siren instead. With your original CD run\n"
                                "      python3 tools/restore-gta1-ambience.py \"<CD image>\"   (README: \"Missing city sounds?\")\n");
            }
        }
        if (getenv("JOYRIDE_GTA2_LOG") || getenv("JOYRIDE_AUDIO_LOG"))
            fprintf(stderr, "[mss] t=%u stream %s -> %s (station=%d car=%d from 0x%08X)\n",
                    (unsigned)SDL_GetTicks(), name, open_name, logical_station, is_car_radio, g_cur_func);
        if (is_car_radio && logical_station > 0) {
            s->track = s->base_track = logical_station;
            g_radio_offset = 0;   /* a new car's own station */
            g_last_radio_track = s->track;
        }
        uint32_t h = s->handle;
        pthread_mutex_unlock(&g_mix);
        if (preset_use > 0) switch_stream_to_station(preset_use, 1);
        RET(h, 3);
    }
    pthread_mutex_unlock(&g_mix);
    RET(0, 3);
}
static void a_close_stream(void) {
    int16_t *old_pcm = NULL;
    pthread_mutex_lock(&g_mix);
    stream_t *s = stream_of(A32(0));
    if (s) {
        if (s->f) fclose(s->f);
        old_pcm = s->pcm_buf;
        hle_free(hle_ptr(s->handle));
        memset(s, 0, sizeof *s);
    }
    pthread_mutex_unlock(&g_mix);
    free(old_pcm);
    RET(0, 1);
}

#define STREAM_SET(fn, argc, body) static void fn(void) { \
    pthread_mutex_lock(&g_mix); stream_t *s = stream_of(A32(0)); if (s) { body; } \
    pthread_mutex_unlock(&g_mix); RET(0, argc); }

STREAM_SET(a_start_stream,           1, s->pos = 0; s->status = SMP_PLAYING)
STREAM_SET(a_pause_stream,           2, if (A32(1)) { if (s->status == SMP_PLAYING) s->status = SMP_STOPPED; }
                                        else if (s->status == SMP_STOPPED) s->status = SMP_PLAYING)
STREAM_SET(a_set_stream_volume,      2, s->volume = clamp127((int32_t)A32(1)))
STREAM_SET(a_set_stream_loop_count,  2, s->loops = (int)A32(1))
STREAM_SET(a_set_stream_position,    2, uint32_t fb = (uint32_t)(s->channels * s->bits / 8);
                                        s->pos = (uint64_t)(A32(1) / fb) << 32)
STREAM_SET(a_set_stream_ms_position, 2, s->pos = (uint64_t)((uint64_t)A32(1) * (uint32_t)s->rate / 1000u) << 32)
STREAM_SET(a_set_stream_playback_rate, 2, if ((int)A32(1) > 0) s->rate = (int)A32(1))

/* (stream, s32 *total_ms, s32 *current_ms) */
static void a_stream_ms_position(void) {
    pthread_mutex_lock(&g_mix);
    stream_t *s = stream_of(A32(0));
    uint32_t total = 0, cur = 0;
    if (s && s->rate > 0) {
        total = (uint32_t)((uint64_t)stream_frames(s) * 1000u / (uint32_t)s->rate);
        cur = (uint32_t)((s->pos >> 32) * 1000u / (uint32_t)s->rate);
    }
    pthread_mutex_unlock(&g_mix);
    if (A32(1)) MEM32(A32(1)) = total;
    if (A32(2)) MEM32(A32(2)) = cur;
    RET(0, 3);
}
static void a_stream_playback_rate(void) {
    pthread_mutex_lock(&g_mix); stream_t *s = stream_of(A32(0)); int v = s ? s->rate : 0; pthread_mutex_unlock(&g_mix);
    RET(v, 1);
}
static void a_stream_volume(void) {
    pthread_mutex_lock(&g_mix); stream_t *s = stream_of(A32(0)); int v = s ? s->volume : 0; pthread_mutex_unlock(&g_mix);
    RET(v, 1);
}
static void a_service_stream(void) { RET(0, 2); }          /* we stream from the mixer */

static void a_stream_status(void) {
    pthread_mutex_lock(&g_mix);
    stream_t *s = stream_of(A32(0));
    int st = s ? s->status : SMP_FREE;
    pthread_mutex_unlock(&g_mix);
    RET(st, 1);
}
static void a_stream_position(void) {
    pthread_mutex_lock(&g_mix);
    stream_t *s = stream_of(A32(0));
    uint32_t p = s ? (uint32_t)(s->pos >> 32) * (uint32_t)(s->channels * s->bits / 8) : 0;
    pthread_mutex_unlock(&g_mix);
    RET(p, 1);
}
/* (st, s32 *datarate, s32 *sndtype, s32 *length, s32 *memory) */
static void a_stream_info(void) {
    pthread_mutex_lock(&g_mix);
    stream_t *s = stream_of(A32(0));
    if (s) {
        if (A32(1)) MEM32(A32(1)) = (uint32_t)s->rate;
        if (A32(2)) MEM32(A32(2)) = (s->bits == 16 ? DIG_F_16BITS_MASK : 0) | (s->channels == 2 ? DIG_F_STEREO_MASK : 0);
        if (A32(3)) MEM32(A32(3)) = stream_frames(s) * (uint32_t)(s->channels * s->bits / 8);
        if (A32(4)) MEM32(A32(4)) = sizeof s->buf;
    }
    pthread_mutex_unlock(&g_mix);
    RET(0, 5);
}

static void a_register_timer(void) {                     /* (callback) -> HTIMER */
    for (int i = 0; i < MAX_TIMERS; i++) if (!g_timer[i].used) {
        atimer_t *t = &g_timer[i];
        memset(t, 0, sizeof *t);
        t->used = 1;
        t->handle = (uint32_t)(i + 1);
        t->callback = A32(0);
        t->period_us = 1000000 / 100;
        if (pthread_create(&t->thread, NULL, timer_thread, t) != 0) { t->used = 0; RET(0xFFFFFFFFu, 1); }
        pthread_detach(t->thread);
        RET(t->handle, 1);
    }
    RET(0xFFFFFFFFu, 1);
}
static void a_set_timer_frequency(void) {                /* (timer, hz) */
    atimer_t *t = timer_of(A32(0));
    if (t && A32(1)) t->period_us = 1000000u / A32(1);
    RET(0, 2);
}
static void a_start_timer(void)          { atimer_t *t = timer_of(A32(0)); if (t) t->running = 1; RET(0, 1); }
static void a_stop_timer(void)           { atimer_t *t = timer_of(A32(0)); if (t) t->running = 0; RET(0, 1); }
static void a_release_timer_handle(void) { atimer_t *t = timer_of(A32(0)); if (t) { t->running = 0; t->released = 1; } RET(0, 1); }

const win32hle_shim joyride_mss[] = {
    { "_AIL_startup@0", a_startup },                 { "_AIL_shutdown@0", a_shutdown },
    { "_AIL_set_preference@8", a_set_preference },   { "_AIL_ms_count@0", a_ms_count },
    { "_AIL_mem_alloc_lock@4", a_mem_alloc_lock },   { "_AIL_mem_free_lock@4", a_mem_free_lock },
    { "_AIL_waveOutOpen@16", a_waveOutOpen },        { "_AIL_waveOutClose@4", a_waveOutClose },
    { "_AIL_digital_configuration@16", a_digital_configuration },
    { "_AIL_set_digital_master_volume@8", a_set_digital_master_volume },
    { "_AIL_allocate_sample_handle@4", a_allocate_sample_handle },
    { "_AIL_release_sample_handle@4", a_release_sample_handle },
    { "_AIL_init_sample@4", a_init_sample },
    { "_AIL_set_sample_type@12", a_set_sample_type },
    { "_AIL_set_sample_address@12", a_set_sample_address },
    { "_AIL_set_sample_playback_rate@8", a_set_sample_playback_rate },
    { "_AIL_set_sample_volume@8", a_set_sample_volume },
    { "_AIL_set_sample_pan@8", a_set_sample_pan },
    { "_AIL_set_sample_loop_count@8", a_set_sample_loop_count },
    { "_AIL_start_sample@4", a_start_sample },       { "_AIL_end_sample@4", a_end_sample },
    { "_AIL_sample_status@4", a_sample_status },
    { "_AIL_open_stream@12", a_open_stream },        { "_AIL_close_stream@4", a_close_stream },
    { "_AIL_start_stream@4", a_start_stream },       { "_AIL_pause_stream@8", a_pause_stream },
    { "_AIL_service_stream@8", a_service_stream },
    { "_AIL_set_stream_volume@8", a_set_stream_volume },
    { "_AIL_set_stream_loop_count@8", a_set_stream_loop_count },
    { "_AIL_set_stream_position@8", a_set_stream_position },
    { "_AIL_stream_position@4", a_stream_position }, { "_AIL_stream_status@4", a_stream_status },
    { "_AIL_stream_info@20", a_stream_info },
    { "_AIL_stream_ms_position@12", a_stream_ms_position },
    { "_AIL_set_stream_ms_position@8", a_set_stream_ms_position },
    { "_AIL_stream_playback_rate@4", a_stream_playback_rate },
    { "_AIL_set_stream_playback_rate@8", a_set_stream_playback_rate },
    { "_AIL_stream_volume@4", a_stream_volume },
    { "_AIL_set_sample_loop_block@12", a_set_sample_loop_block },
    { "_AIL_delay@4", a_delay },
    { "_AIL_digital_handle_release@4", a_one1 },     { "_AIL_digital_handle_reacquire@4", a_one1 },
    { "_AIL_enumerate_3D_providers@12", a_enumerate_3D_providers },
    { "_AIL_open_3D_provider@4", a_open_3D_provider }, { "_AIL_close_3D_provider@4", a_none1 },
    { "_AIL_3D_provider_attribute@12", a_none3 },    { "_AIL_set_3D_provider_preference@12", a_none3 },
    { "_AIL_allocate_3D_sample_handle@4", a_none1 }, { "_AIL_release_3D_sample_handle@4", a_none1 },
    { "_AIL_start_3D_sample@4", a_none1 },           { "_AIL_end_3D_sample@4", a_none1 },
    { "_AIL_3D_sample_status@4", a_sample3d_status },
    { "_AIL_set_3D_sample_loop_count@8", a_none2 },  { "_AIL_set_3D_sample_loop_block@12", a_none3 },
    { "_AIL_set_3D_sample_playback_rate@8", a_none2 },
    { "_AIL_set_3D_sample_float_distances@20", a_none5 },
    { "_AIL_set_3D_position@16", a_none4 },          { "_AIL_set_3D_sample_volume@8", a_none2 },
    { "_AIL_set_3D_sample_info@8", a_none2 },
    { "_AIL_register_timer@4", a_register_timer },
    { "_AIL_set_timer_frequency@8", a_set_timer_frequency },
    { "_AIL_start_timer@4", a_start_timer },         { "_AIL_stop_timer@4", a_stop_timer },
    { "_AIL_release_timer_handle@4", a_release_timer_handle },
    { NULL, NULL },
};
