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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <SDL3/SDL.h>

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
    int      track, base_track;     /* music: the track playing, the one the game asked for */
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
    uint64_t step = ((uint64_t)s->rate << 32) / OUT_RATE;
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
        pthread_mutex_unlock(&g_mix);
        for (int i = 0; i < 2 * n; i++) o[i] = (int16_t)clamp16(acc[i]);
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
VOICE_SET(a_start_sample,             1, v->pos = 0; v->loop_seq = 0; v->status = SMP_PLAYING)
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

/* ---- the radio: L1/R1 in a car (src/platform/pad.c) ------------------------
 * GTA plays one of ten music files, ..//music//trackN.wav, as a car's
 * radio; a station is a track. joyride_radio_step moves the playing music
 * to the next or previous track without stopping it; a car the game starts
 * music for afresh gets its own station again. */
#define TRACKS 10
static int g_radio_offset;
static int g_last_radio_track = 1;

static const char *const k_gta1_stations[TRACKS] = {
    "The Fix FM",
    "Head Radio",
    "B'klyn Underground",
    "N-CT FM",
    "Fergus Buckner FM",
    "It's Unleashed",
    "Funkotronic",
    "GTA Theme FM",
    "Police Scanner",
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

const char *joyride_radio_name(int track) {
    if (track < 1 || track > TRACKS) track = 1;
    return is_london_radio() ? k_london_stations[track - 1] : k_gta1_stations[track - 1];
}

int joyride_radio_current(void) {
    pthread_mutex_lock(&g_mix);
    int cur = g_last_radio_track;
    for (int i = 0; i < MAX_STREAMS; i++) {
        if (g_stream[i].handle && g_stream[i].track) {
            cur = g_stream[i].track;
            break;
        }
    }
    pthread_mutex_unlock(&g_mix);
    return (cur >= 1 && cur <= TRACKS) ? cur : 1;
}

static int track_of(const char *name) {
    const char *t = strstr(name, "track");
    int n;
    if (!t || !strstr(name, "music") || sscanf(t + 5, "%d", &n) != 1 || n < 1 || n > TRACKS) return 0;
    return n;
}

static FILE *open_track(int n, stream_t *s) {
    char guest[64], host[1024];
    snprintf(guest, sizeof guest, "..//music//track%d.wav", n);
    if (!hle_host_path(guest, host, sizeof host)) return NULL;
    stream_t t = *s;
    t.f = fopen(host, "rb");
    if (!t.f) return NULL;
    if (!wav_parse(&t)) { fclose(t.f); return NULL; }
    s->data_off = t.data_off, s->data_len = t.data_len;
    s->channels = t.channels, s->bits = t.bits, s->rate = t.rate;
    return t.f;
}

void joyride_radio_step(int dir) {
    int tuned = 0;
    pthread_mutex_lock(&g_mix);
    g_radio_offset = ((g_radio_offset + dir) % TRACKS + TRACKS) % TRACKS;
    for (int i = 0; i < MAX_STREAMS; i++) {
        stream_t *s = &g_stream[i];
        if (!s->handle || !s->track) continue;
        int n = (s->base_track - 1 + g_radio_offset) % TRACKS + 1;
        FILE *f = open_track(n, s);
        if (!f) continue;
        fclose(s->f);
        s->f = f, s->track = n, s->pos = 0, s->buf_frames = 0;
        g_last_radio_track = n;
        tuned = n;
        fprintf(stderr, "[mss] radio: track %d (%s)\n", n, joyride_radio_name(n));
    }
    pthread_mutex_unlock(&g_mix);
    if (tuned) joyride_toast("FM %d: %s", tuned, joyride_radio_name(tuned));
}

int joyride_radio_select(int track) {
    if (track < 1 || track > TRACKS) return 0;
    int tuned = 0;
    pthread_mutex_lock(&g_mix);
    g_last_radio_track = track;
    for (int i = 0; i < MAX_STREAMS; i++) {
        stream_t *s = &g_stream[i];
        if (!s->handle || !s->track) continue;
        FILE *f = open_track(track, s);
        if (!f) continue;
        fclose(s->f);
        s->f = f, s->track = track, s->pos = 0, s->buf_frames = 0;
        g_radio_offset = ((track - s->base_track) % TRACKS + TRACKS) % TRACKS;
        tuned = 1;
        fprintf(stderr, "[mss] radio select: track %d (%s)\n", track, joyride_radio_name(track));
    }
    pthread_mutex_unlock(&g_mix);
    if (tuned) joyride_toast("FM %d: %s", track, joyride_radio_name(track));
    else joyride_toast("Preset FM %d: %s (enter a car)", track, joyride_radio_name(track));
    return tuned;
}

/* (drv, char *filename, s32 stream_mem) -> HSTREAM */
static void a_open_stream(void) {
    const char *name = ASTR(1);
    char host[1024];
    if (!hle_host_path(name, host, sizeof host)) {
        fprintf(stderr, "[mss] open_stream %s: not found\n", name);
        RET(0, 3);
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
            fprintf(stderr, "[mss] open_stream %s: not a PCM WAV\n", name);
            RET(0, 3);
        }
        s->handle = new_handle(64);
        s->status = SMP_STOPPED; s->volume = 127; s->loops = 1;
        if (getenv("JOYRIDE_GTA2_LOG")) fprintf(stderr, "[mss] t=%u stream %s (from 0x%08X)\n", (unsigned)SDL_GetTicks(), name, g_cur_func);
        if ((s->track = s->base_track = track_of(name))) {
            g_radio_offset = 0;   /* a new car's own station */
            g_last_radio_track = s->track;
        }
        uint32_t h = s->handle;
        pthread_mutex_unlock(&g_mix);
        RET(h, 3);
    }
    pthread_mutex_unlock(&g_mix);
    RET(0, 3);
}
static void a_close_stream(void) {
    pthread_mutex_lock(&g_mix);
    stream_t *s = stream_of(A32(0));
    if (s) { if (s->f) fclose(s->f); hle_free(hle_ptr(s->handle)); memset(s, 0, sizeof *s); }
    pthread_mutex_unlock(&g_mix);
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
