/*
 * gta2_hooks.c - joyride's code around lifted GTA2 functions: each one
 * here is a sub_X the game calls, wrapping the lifted sub_X_lifted
 * (tools/postlift.py renames it, WRAPS). In a file of its own: a static
 * link pulls it in for GTA2 alone (GTA1's lift has its own sub_X).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "win32hle.h"
#include "joyride_hle.h"

#define CAM_HEIGHT 0xA0u

/* 0x0041E7A0: a camera's view, from its current height (+0xA0): its scale
 * (+0x60, +0x64) and the rectangle of the city it shows (+0x78..+0x84),
 * which the game makes its traffic and people outside of. The camera the
 * screen is drawn from is a copy of this one (0x004A80D2), drawn higher
 * when zoomed out or on a wide screen (gbh.c); the rectangle has to be the
 * one seen, or cars come into being in plain sight, in the middle of the
 * road. So the view is worked out at the height it is drawn from, and the
 * camera keeps its own (its smoothing is the game's). */
extern void sub_0041E7A0_lifted(void);
void sub_0041E7A0(void) {
    uint32_t cam = g_ecx;
    float t = joyride_gta2_zoom_t(cam);
    if (t >= 0.999f) { sub_0041E7A0_lifted(); return; }  /* as is, or closer: it shows less than this */
    uint32_t h = MEM32(cam + CAM_HEIGHT);
    MEM32(cam + CAM_HEIGHT) = joyride_gta2_zoom_height(h, t);
    sub_0041E7A0_lifted();
    MEM32(cam + CAM_HEIGHT) = h;
}

/* 0x004BE060: a sprite, drawn (a person, a car, an object), and its shadow:
 * the same quad, 5 street pixels down and right (5 x the camera's +0xA8,
 * screen pixels a street pixel), on the ground. That size is the game's
 * camera's: drawn further out or closer in (gbh.c), the shadow would hang
 * as far from a smaller person as from a full-size one, and everything
 * look to float. So it is the drawn frame's size, here. */
#define CAM_PIXEL 0xA8u
extern void sub_004BE060_lifted(void);
static void sprite_in(uint32_t sp);
static void sprite_out(uint32_t sp);
static void sprite_draw(void);
static void sprite_trace(uint32_t sp);
void sub_004BE060(void) {
    uint32_t sp = g_ecx;
    if (joyride_cfg.aimassist) joyride_gta2_record_ped_sprite(sp, MEM32(0x5E5BF8u));
    sprite_in(sp);
    sprite_trace(sp);
    sprite_draw();
    sprite_out(sp);
}
static void sprite_draw(void) {
    float t = joyride_gta2_drawn_t();
    uint32_t cam = MEM32(0x5E3CC4u);
    if (!cam || (t > 0.999f && t < 1.001f)) { sub_004BE060_lifted(); return; }
    uint32_t p = MEM32(cam + CAM_PIXEL);
    MEM32(cam + CAM_PIXEL) = (uint32_t)(int32_t)((float)(int32_t)p * t);
    sub_004BE060_lifted();
    MEM32(cam + CAM_PIXEL) = p;
}

/* 0x004C82C0: an arrow round the player, pointing the way (to a phone, a
 * target), drawn: at its screen position (+0, +4, 16.14), worked out with
 * the game's camera, the player's place on screen and a set distance out.
 * Drawn further out or closer in (gbh.c), the street is that much smaller
 * or bigger about the screen's centre: the player and the distance with
 * it. So the arrow is too, for the drawing. */
#define CAM_CX 0x70u
#define CAM_CY 0x74u
/* 0x004CBA50: a picture of the HUD's drawn (an arrow among them): counted */
static unsigned g_hud_drawn;
extern void sub_004CBA50_lifted(void);
void sub_004CBA50(void) { g_hud_drawn++; sub_004CBA50_lifted(); }

/* the arrows drawn in the last frame (bit i: arrow i of 17), for the map (gta2.c) */
static uint32_t g_arrows_now;

static void arrow_drawn(uint32_t arrow) {
    uint32_t hud = MEM32(0x672F40u);
    if (!hud || arrow < hud + 0x1F18u) return;
    uint32_t i = (arrow - hud - 0x1F18u) / 0x7Cu;
    if (i < 17) g_arrows_now |= 1u << i;
}

extern void sub_004C82C0_lifted(void);
void sub_004C82C0(void) {
    uint32_t arrow = g_ecx, cam = MEM32(0x5E3CC4u);
    float t = joyride_gta2_drawn_t();
    unsigned before = g_hud_drawn;
    uint32_t hud = MEM32(0x672F40u);
    if (hud && arrow == hud + 0x1F18u) joyride_gta2_arrows_set(g_arrows_now), g_arrows_now = 0;   /* the first: a new frame */
    if (!cam || !arrow || (t > 0.999f && t < 1.001f)) {
        sub_004C82C0_lifted();
        if (g_hud_drawn != before) arrow_drawn(arrow);
        return;
    }
    uint32_t x = MEM32(arrow), y = MEM32(arrow + 4);
    float cx = (float)(int32_t)MEM32(cam + CAM_CX) * 16384.0f, cy = (float)(int32_t)MEM32(cam + CAM_CY) * 16384.0f;
    MEM32(arrow) = (uint32_t)(int32_t)(cx + ((float)(int32_t)x - cx) * t);
    MEM32(arrow + 4) = (uint32_t)(int32_t)(cy + ((float)(int32_t)y - cy) * t);
    sub_004C82C0_lifted();
    MEM32(arrow) = x, MEM32(arrow + 4) = y;                 /* the game's again */
    if (g_hud_drawn != before) arrow_drawn(arrow);
}

/* ---- frames between the game's steps ---------------------------------------
 * GTA2 steps its world 30 times a second (0x00462A30, called over and over
 * by its main loop: when the time [0x662748] comes, a step (0x00461930) and
 * the next one 33 ms on; then, as it is called again, the frame drawn and
 * shown (0x00461960), then the controls read (0x004626D0); then nothing
 * until the next step is due). Asked for 60 or 120 frames a second
 * (joyride_cfg.fps), joyride draws in that wait: the frame again, with
 * everything that moves t of the way from where it was at the step before
 * the last to where it is now, for t a half, or a quarter, a half and three
 * quarters, at those parts of the 33 ms; and every frame, the game's own
 * too (t = 0), shows the world a step back. What moves:
 *   - the camera (gbh.c: its place and height, at the scene's start);
 *   - each sprite as it is drawn (0x004BE060, above): its place, +0x14,
 *     +0x18, +0x1C (16.14 blocks), and heading, the word at +0 (0..1439).
 *     Its corners are kept, worked out, in an object at +4 (made again
 *     when its byte +0x48 is 0), which the game's collisions use too: they
 *     are made for the draw from the in-between place, and put back after.
 * The positions each sprite had at the game's own frames are kept by
 * address, the last two, with the step they were at; one drawn at a step
 * that is not the one after its last, or that moved further than a step
 * can (put somewhere, a new one at a reused address), is drawn where it is.
 * In single play only (a network game steps to its own clock). The frame
 * changes nothing of the game's but two timers its debug display shows
 * (0x5E8B78, 0x5E8B7C; all of .data and .bss compared, before and after
 * one of joyride's). JOYRIDE_GTA2_LERP_TRACE=1 logs each frame's camera
 * (gbh.c) and the player's sprite as drawn. */
#define STEP_COUNT  0x5E5BF8u           /* +1 each game step */
#define STEP_DUE    0x662748u           /* the next step's time (timeGetTime) */
#define STEPS_UNDRAWN 0x662740u         /* steps since the last frame drawn */
#define READ_DUE    0x6626E3u           /* the controls are to be read */
#define NETGAME     0x673E2Cu
#define FRAME_CAP   0x595010u           /* the registry's max_frame_rate: steps held to the clock */
#define GAME_PTR    0x5EB4FCu

static int g_extra;                     /* drawing one of joyride's frames */

static uint32_t now_ms(void) {          /* timeGetTime's clock (win32hle: monotonic) */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

/* how many frames to a step: the setting's, at most the display's */
static int frames_a_step(void) {
    int fps = joyride_cfg.fps;
    uint64_t ns = joyride_screen_frame_ns();
    if (ns) { int hz = (int)(1000000000ull / ns); if (fps > hz) fps = hz; }
    return fps >= 120 ? 4 : fps >= 60 ? 2 : 1;
}

/* 0x00461960: the frame drawn and shown */
extern void sub_00461960_lifted(void);
static double perf_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}
/* JOYRIDE_GTA2_PERF=1: each second, the steps, frames and time spent drawing */
static double g_pf_draw, g_pf_drawmax, g_pf_loop, g_pf_t0, g_pf_own;
static int g_pf_frames, g_pf_on = -1;
static uint32_t g_pf_step0;
static void perf_second(void) {
    double now = perf_now();
    if (!g_pf_t0) { g_pf_t0 = now, g_pf_step0 = MEM32(STEP_COUNT); return; }
    if (now - g_pf_t0 < 1000) return;
    uint32_t game = MEM32(GAME_PTR), o = game >= 0x10000u ? MEM32(game + 0x38) : 0;
    fprintf(stderr, "[perf] %u steps, %d frames, drawing %.0f ms (max %.1f), loop %.0f ms, 0x78A=%d;"
            " steps %.0f, log %.0f, pacing %.0f, display wait %.0f ms\n",
            MEM32(STEP_COUNT) - g_pf_step0, g_pf_frames, g_pf_draw, g_pf_drawmax, g_pf_loop,
            o >= 0x10000u ? MEM8(o + 0x78A) : -1, g_pf_loop - g_pf_own,
            joyride_perf_ns[0] / 1e6, joyride_perf_ns[1] / 1e6, joyride_perf_ns[2] / 1e6);
    memset(joyride_perf_ns, 0, sizeof joyride_perf_ns), g_pf_own = 0;
    g_pf_t0 = now, g_pf_step0 = MEM32(STEP_COUNT);
    g_pf_draw = g_pf_drawmax = g_pf_loop = 0, g_pf_frames = 0;
}
void sub_00461960(void) {
    double pf0 = g_pf_on ? perf_now() : 0;
    if (!g_extra) {                                     /* the game's own: a step back */
        joyride_gta2_lerp_real = 1;
        joyride_gta2_lerp_step = MEM32(STEP_COUNT);
        joyride_gta2_lerp_t = frames_a_step() > 1 && !MEM32(NETGAME) ? (joyride_cfg.airplay ? 0.5f : 0.0f) : -1.0f;
    }
    sub_00461960_lifted();
    joyride_gta2_lerp_real = 0;
    if (g_pf_on) {
        double d = perf_now() - pf0;
        g_pf_draw += d, g_pf_frames++;
        if (!g_extra) g_pf_own += d;
        if (d > g_pf_drawmax) g_pf_drawmax = d;
    }
}

/* 0x0046BB90 (this, &x, &y): a corner to the list of the city's corners a
 * frame (+0x2EFC of them from +0x1C, 8 bytes each, emptied by 0x0045B040),
 * if not there already. The game looks through the whole list for it: four
 * a block, every block in view, a million compares a frame with the
 * camera up high (driving fast, a wide screen), 20 to 80 ms of the frame.
 * The same list here, the looking up by a hash of the corner. The game
 * never checks the room (1500, then its count is written over): a corner
 * past that is left out. */
#define CORNERS_MAX 1500u
static uint16_t g_cn_hash[8192];            /* index + 1, 0 empty */
static uint32_t g_cn_list, g_cn_count;      /* the list hashed, and how many of it */
static uint32_t cn_slot(uint32_t x, uint32_t y) { return ((x * 0x9E3779B1u) ^ (y * 0x85EBCA77u)) >> 19; }
static void cn_add(uint32_t list, uint32_t i) {
    uint32_t e = list + 0x1Cu + i * 8u, h = cn_slot(MEM32(e), MEM32(e + 4));
    while (g_cn_hash[h]) h = (h + 1) & 8191u;
    g_cn_hash[h] = (uint16_t)(i + 1);
}
void sub_0046BB90(void) {
    uint32_t list = g_ecx, x = MEM32(A32(0)), y = MEM32(A32(1)), n = MEM32(list + 0x2EFCu);
    if (n > CORNERS_MAX) RET(0, 2);
    if (n < CORNERS_MAX) MEM32(list + 0x1Cu + n * 8u) = x, MEM32(list + 0x20u + n * 8u) = y;
    if (list != g_cn_list || n != g_cn_count) {         /* emptied, or another list: hashed again */
        memset(g_cn_hash, 0, sizeof g_cn_hash);
        for (uint32_t i = 0; i < n; i++) cn_add(list, i);
        g_cn_list = list, g_cn_count = n;
    }
    for (uint32_t h = cn_slot(x, y); g_cn_hash[h]; h = (h + 1) & 8191u) {
        uint32_t e = list + 0x1Cu + (g_cn_hash[h] - 1u) * 8u;
        if (MEM32(e) == x && MEM32(e + 4) == y) RET(1, 2);
    }
    if (n == CORNERS_MAX) RET(0, 2);
    cn_add(list, n);
    MEM32(list + 0x2EFCu) = n + 1, g_cn_count = n + 1;
    RET(n + 1, 2);
}

/* 0x004C9430: the briefs (a mission's text, with the speaker's face), at
 * the foot of the HUD's 640x480. The HUD's places are multiplied by the
 * camera's +0xA8, which goes with the screen's width: on a screen wider
 * than 4:3 the foot (y 443 of 480, times W/640) is below the screen's, and
 * the briefs are never seen. Drawn at the height's scale instead: smaller,
 * on the screen. */
extern void sub_004C9430_lifted(void);
void sub_004C9430(void) {
    uint32_t cam = MEM32(0x5E3CC4u);
    if (!cam) { sub_004C9430_lifted(); return; }
    float w = (float)(int32_t)MEM32(cam + 0x70), h = (float)(int32_t)MEM32(cam + 0x74);   /* the screen's centre */
    uint32_t s = MEM32(cam + 0xA8);
    int wide = w > 0 && h > 0 && h * 640.0f < w * 480.0f;
    if (wide) MEM32(cam + 0xA8) = (uint32_t)(int32_t)((float)(int32_t)s * (h * 640.0f) / (w * 480.0f));
    sub_004C9430_lifted();
    if (wide) MEM32(cam + 0xA8) = s;
}

/* 0x00462A30: the step, the frame, the controls, as they are due */
extern void sub_00462A30_lifted(void);
static uint32_t g_slot_step;
static int g_slot;
void sub_00462A30(void) {
    if (g_pf_on < 0) g_pf_on = getenv("JOYRIDE_GTA2_PERF") != NULL;
    double pf0 = g_pf_on && !g_extra ? perf_now() : 0;
    uint32_t due0 = MEM32(STEP_DUE), count0 = MEM32(STEP_COUNT);
    sub_00462A30_lifted();
    /* A step taken, the game times the next from when it saw this one due
     * (0x00462AE2: due = now, + 33), so lateness is never made up: a few
     * ms a step, with frames between steps finishing past the due time,
     * and it ran at 25 steps a second. The next kept on the grid instead,
     * when this one was less than a step late (after a pause, the game's). */
    if (!g_extra && MEM32(STEP_COUNT) == count0 + 1 && !MEM32(NETGAME) && MEM8(FRAME_CAP) && !MEM8(0x673598u)) {
        uint32_t game = MEM32(GAME_PTR);
        uint32_t every = game && MEM8(game + 0x30) ? 11u : 33u;
        uint32_t grid = due0 + every, late = MEM32(STEP_DUE) - grid;
        if ((int32_t)late > 0 && late < every) MEM32(STEP_DUE) = grid;
    }
    if (pf0) g_pf_loop += perf_now() - pf0, perf_second();
    int n = frames_a_step();
    if (n < 2 || g_extra || MEM32(NETGAME) || !MEM8(FRAME_CAP)) return;
    if (MEM8(STEPS_UNDRAWN) || MEM8(READ_DUE) || joyride_gta2_lerp_t < 0) return;   /* the game's own first */
    uint32_t game = MEM32(GAME_PTR);
    if (!game || MEM32(STEP_COUNT) != joyride_gta2_lerp_step) return;
    uint32_t every = MEM8(game + 0x30) ? 11u : 33u;      /* 0x0045A460 */
    int32_t into = (int32_t)(now_ms() - (MEM32(STEP_DUE) - every));
    if (into < 0 || into >= (int32_t)every) return;
    int slot = into * n / (int)every;
    if (g_slot_step != joyride_gta2_lerp_step) g_slot_step = joyride_gta2_lerp_step, g_slot = 0;
    if (slot <= g_slot) return;
    g_slot = slot;
    uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx;
    g_extra = 1;
    float lt = (float)slot / (float)n + (joyride_cfg.airplay ? 0.5f : 0.0f);
    if (lt > 1.25f) lt = 1.25f;
    joyride_gta2_lerp_t = lt;
    hle_call_guest(0x00461960u, 0, NULL);
    g_extra = 0;
    g_eax = eax, g_ecx = ecx, g_edx = edx;
}

/* the sprites' places at the game's frames */
typedef struct { uint32_t sp, step, pstep; int32_t x, y, z, px, py, pz; uint16_t a, pa; } spos;
#define NPOS 16384
static spos g_pos[NPOS];
static struct { uint32_t sp, box; int32_t x, y, z; uint16_t a; uint8_t keep[0x4C]; int on; } g_in;

static spos *pos_of(uint32_t sp, int make) {
    uint32_t h = (sp * 2654435761u) >> 18;
    for (int k = 0; k < 16; k++) {
        spos *p = &g_pos[(h + k) & (NPOS - 1)];
        if (p->sp == sp) return p;
        if (make && (!p->sp || p->step + 2 < joyride_gta2_lerp_step)) {   /* free, or not drawn lately */
            memset(p, 0, sizeof *p);
            p->sp = sp;
            return p;
        }
    }
    return NULL;
}

static int32_t lerp(int32_t a, int32_t b, float t) { return a + (int32_t)((float)(b - a) * t); }

static void sprite_in(uint32_t sp) {
    g_in.on = 0;
    if (!sp || joyride_gta2_lerp_t < 0) return;
    uint32_t step = joyride_gta2_lerp_step;
    int32_t x = (int32_t)MEM32(sp + 0x14), y = (int32_t)MEM32(sp + 0x18), z = (int32_t)MEM32(sp + 0x1C);
    uint16_t a = MEM16(sp);
    spos *p = pos_of(sp, joyride_gta2_lerp_real);
    if (!p) return;
    if (joyride_gta2_lerp_real && p->step != step) {
        p->px = p->x, p->py = p->y, p->pz = p->z, p->pa = p->a, p->pstep = p->step;
        p->x = x, p->y = y, p->z = z, p->a = a, p->step = step;
    }
    if (p->step != step || p->pstep + 1 != step) return;
    if (p->x != x || p->y != y || p->z != z || p->a != a) return;           /* not the one it was */
    int32_t dx = p->x - p->px, dy = p->y - p->py, dz = p->z - p->pz;
    if (dx > 16384 || dx < -16384 || dy > 16384 || dy < -16384 || dz > 16384 || dz < -16384) return;
    if (!dx && !dy && !dz && p->a == p->pa) return;                            /* still */
    float t = joyride_gta2_lerp_t;
    int da = (int)p->a - (int)p->pa;                                           /* the short way round */
    if (da > 720) da -= 1440;
    if (da < -720) da += 1440;
    int na = (int)p->pa + (int)((float)da * t);
    if (na < 0) na += 1440;
    if (na >= 1440) na -= 1440;
    uint32_t box = MEM32(sp + 4);
    g_in.sp = sp, g_in.box = box, g_in.x = x, g_in.y = y, g_in.z = z, g_in.a = a, g_in.on = 1;
    if (box) memcpy(g_in.keep, hle_ptr(box), sizeof g_in.keep), MEM8(box + 0x48) = 0;
    MEM32(sp + 0x14) = (uint32_t)lerp(p->px, p->x, t);
    MEM32(sp + 0x18) = (uint32_t)lerp(p->py, p->y, t);
    MEM32(sp + 0x1C) = (uint32_t)lerp(p->pz, p->z, t);
    MEM16(sp) = (uint16_t)na;
}

static void sprite_out(uint32_t sp) {
    if (!g_in.on || g_in.sp != sp) return;
    MEM32(sp + 0x14) = (uint32_t)g_in.x, MEM32(sp + 0x18) = (uint32_t)g_in.y, MEM32(sp + 0x1C) = (uint32_t)g_in.z;
    MEM16(sp) = g_in.a;
    if (g_in.box && MEM32(sp + 4) == g_in.box) memcpy(hle_ptr(g_in.box), g_in.keep, sizeof g_in.keep);
    g_in.on = 0;
}

/* JOYRIDE_GTA2_LERP_TRACE=1: the player's sprite, as drawn (with gbh.c's camera line) */
static void sprite_trace(uint32_t sp) {
    static int on = -1;
    if (on < 0) on = getenv("JOYRIDE_GTA2_LERP_TRACE") && atoi(getenv("JOYRIDE_GTA2_LERP_TRACE"));
    uint32_t pl = on ? joyride_gta2_player() : 0, ped = pl ? MEM32(pl + 0x168) : 0;
    if (!ped || MEM32(ped + 0x80) != sp) return;
    fprintf(stderr, "[lerp]   player x %.4f y %.4f a %u\n", (int32_t)MEM32(sp + 0x14) / 16384.0, (int32_t)MEM32(sp + 0x18) / 16384.0, MEM16(sp));
}
