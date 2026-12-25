/*
 * joyride - more frames than the game's 23.3 a second, the game's speed kept.
 *
 * GTA advances its world one fixed step a frame and holds each frame to 3
 * ticks of a 70 Hz timer (the limiter at 0x47DC80 spins until a counter
 * the timer bumps, [0x775580], reaches 3). Its loop (0x41490C): flip the
 * last frame (0x430DA0 -> 0x414B10), read input, limiter, update the
 * players and the world and the camera (0x430B20), draw (0x430D40).
 *
 * Instead of spinning, joyride draws while the limiter waits: it calls the
 * game's draw and flip again with the world shown part of the way from the
 * previous step to the current one, one frame for each slot of a fixed
 * grid at the display's rate (see joyride_smooth_wait), and stops in time
 * for the next step, which it knows to the tick from the timer callback
 * (0x47DC70). Every draw, the game's own too, shows the world one step
 * back (interpolated, t = 0 for the game's own): 43 ms behind the
 * simulation, in exchange for smooth motion. The game keeps its 23.3 steps
 * a second; frames come one per grid slot as long as a draw fits (at
 * 1024x768 about 6 ms filtered on the GPU: all of them, 60 a second at 60
 * Hz). JOYRIDE_SMOOTH_DEBUG logs the schedule; JOYRIDE_SMOOTH_TRACE logs
 * each shown frame's place in game time (steps + t), which should rise by
 * the same amount each frame.
 *
 * What moves between steps, and is interpolated for a draw and put back
 * after it:
 *   - the camera: the local player's view ([0x74F83C], records of 444
 *     bytes at 0x74F160): position +0x1C, +0x20, height +0x18, scale +0x24,
 *     zoom +0x28; then 0x43B7E0 and 0x43B780 derive the renderer's copies
 *     from it, as the game's camera update does;
 *   - each sprite object as it is drawn (0x47C050, reached through a
 *     function pointer; its attached sprites at +0x50 follow it): position
 *     +0, +4, +8 (16.16) and angle +0x18 (10 bits).
 * Each object's state is remembered per step by address; one that jumps
 * further than a step can move (spawned, reused, teleported) is not
 * interpolated that step. The game's own draw still runs each step (it
 * moves the HUD's clocks) but is not shown: it shows what joyride's last
 * frame showed.
 *
 * tools/postlift.py splices joyride_smooth_begin/end around the game's
 * own draw (0x41499E) and joyride_smooth_sprite_in/out at 0x47C050's entry
 * and exit; joyride_smooth_wait runs from the frame's safe point.
 * Off when the limiter is (F8), and in the game's alternate draw mode.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

int joyride_smooth = 1;                 /* the overlay switches it */

#define STEP_NS (3ull * 1000000000ull / 70ull)   /* 3 ticks of the 70 Hz timer */

static uint32_t g_step;                 /* steps drawn so far */
static int32_t g_t = 0;                 /* the draw's position between steps, 0..65536 */
static int32_t g_t_drawn = 0;           /* g_t latched for the last drawn frame */
static int g_drawing;                   /* inside a draw with interpolation applied */
static int g_extra;                     /* flipping one of joyride's frames */
static int g_on_now;                    /* drawing between steps this step */
static int g_extras, g_extras_last;     /* frames joyride drew this step, the last */

/* The game's own frame at each step shows what joyride's last frame of the
 * step before already showed (t = 1 there is t = 0 here), at a moment of
 * the game's choosing: shown, it would hold the next step up waiting for a
 * display slot, or knock joyride's frames off the display's rhythm. While
 * joyride's frames are coming, the presenter leaves it out. */
int joyride_smooth_running(void) { return g_on_now; }
static int g_real_shown;                /* the game's own frame serves a slot this step */
static uint64_t g_real_slot;
int joyride_smooth_skip(void) { return g_on_now && !g_extra && !g_real_shown && g_extras_last > 0; }

static inline int32_t lerp(int32_t a, int32_t b, int32_t t) {
    return a + (int32_t)(((int64_t)(b - a) * t) >> 16);
}

uint32_t joyride_smooth_steps(void) { return g_step; }


/* The timer callback (0x47DC70, on the timer's thread): when the counter
 * the limiter waits on last moved, so the next step's start is known to
 * the tick rather than guessed from when the loop came round. */
static volatile uint64_t g_tick_ns;
void joyride_smooth_tick(void) { g_tick_ns = SDL_GetTicksNS(); }

/* when the limiter will let the next step start */
static uint64_t step_due(void) {
    int32_t c = (int32_t)MEM32(0x775580);
    uint64_t tick = 1000000000ull / 70ull, last = g_tick_ns;
    if (!last) return SDL_GetTicksNS() + (uint64_t)(3 - c) * tick;
    /* the counter is c after the tick at `last` (the callback bumps it right after) */
    return last + (uint64_t)(3 - c) * tick;
}

/* ---- objects, by address ------------------------------------------------ */

#define NOBJ 8192
typedef struct { uint32_t addr, stamp; int32_t prev[3], cur[3]; uint16_t pa, ca; uint8_t has_prev; } obj_t;
static obj_t g_obj[NOBJ];

static obj_t *slot(uint32_t addr) {
    uint32_t h = (addr * 2654435761u) >> 19;              /* 13 bits */
    for (int i = 0; i < 16; i++) {
        obj_t *o = &g_obj[(h + (uint32_t)i) & (NOBJ - 1)];
        if (o->addr == addr || !o->addr || o->stamp + 2 < g_step) return o;
    }
    return &g_obj[h];
}

/* the most an object can move in a step and still be interpolated: more
 * is a jump (spawned, reused, teleported). Cars at full speed cover 25-35
 * pixels a step (a block is 64); at 8, as this was, a fast car was left at
 * its step's place while the camera and the street moved smoothly, and it
 * shook against them. */
#define JUMP (128 << 16)

/* object now (step g_step) -> where to draw it */
static int track(uint32_t a, int32_t pos[3], uint16_t *ang) {
    obj_t *o = slot(a);
    int32_t now[3] = { (int32_t)MEM32(a), (int32_t)MEM32(a + 4), (int32_t)MEM32(a + 8) };
    uint16_t nang = MEM16(a + 0x18);
    if (o->addr != a || o->stamp != g_step) {
        o->has_prev = o->addr == a && o->stamp + 1 == g_step;
        if (o->has_prev) memcpy(o->prev, o->cur, sizeof o->prev), o->pa = o->ca;
        o->addr = a, o->stamp = g_step;
        memcpy(o->cur, now, sizeof now), o->ca = nang;
        if (o->has_prev)
            for (int i = 0; i < 3; i++)
                if (abs(o->cur[i] - o->prev[i]) > JUMP) o->has_prev = 0;
    }
    if (!o->has_prev) return 0;
    for (int i = 0; i < 3; i++) pos[i] = lerp(o->prev[i], o->cur[i], g_t);
    int d = ((int)o->ca - (int)o->pa) & 0x3FF;            /* the short way round */
    if (d >= 0x200) d -= 0x400;
    *ang = (uint16_t)((o->pa + (int)(((int64_t)d * g_t) >> 16)) & 0x3FF);
    return 1;
}

int joyride_smooth_sprite_drawn(uint32_t sprite_va, float out_xyz[3]) {
    if (!sprite_va || !out_xyz || !joyride_smooth) return 0;
    uint32_t h = (sprite_va * 2654435761u) >> 19;
    for (int i = 0; i < 16; i++) {
        const obj_t *o = &g_obj[(h + (uint32_t)i) & (NOBJ - 1)];
        if (o->addr == sprite_va && o->has_prev && o->stamp + 1 >= g_step) {
            for (int k = 0; k < 3; k++)
                out_xyz[k] = (float)lerp(o->prev[k], o->cur[k], g_t_drawn) / 65536.0f;
            return 1;
        }
    }
    return 0;
}

int joyride_smooth_sprite_pose(uint32_t sprite_va, float out_xyz[3], float *out_ang_rad) {
    if (!sprite_va || !out_xyz || !joyride_smooth) return 0;
    uint32_t h = (sprite_va * 2654435761u) >> 19;
    for (int i = 0; i < 16; i++) {
        const obj_t *o = &g_obj[(h + (uint32_t)i) & (NOBJ - 1)];
        if (o->addr == sprite_va && o->has_prev && o->stamp + 1 >= g_step) {
            for (int k = 0; k < 3; k++)
                out_xyz[k] = (float)lerp(o->prev[k], o->cur[k], g_t_drawn) / 65536.0f;
            if (out_ang_rad) {
                int d = ((int)o->ca - (int)o->pa) & 0x3FF;
                if (d >= 0x200) d -= 0x400;
                float ang = (float)o->pa + (float)d * ((float)g_t_drawn / 65536.0f);
                *out_ang_rad = ang * (6.28318530718f / 1024.0f);
            }
            return 1;
        }
    }
    return 0;
}

/* 0x47C050 entry and exit: one sprite object (and what is attached to it) */
#define SDEPTH 64
static uint32_t g_saddr[SDEPTH];
static int32_t g_spos[SDEPTH][3];
static uint16_t g_sang[SDEPTH];
static int g_sn;

void joyride_smooth_sprite_in(uint32_t a) {
    int k = g_sn++;
    if (k >= SDEPTH) return;
    g_saddr[k] = 0;
    if (!g_drawing || !joyride_smooth || !a) return;
    int32_t pos[3];
    uint16_t ang;
    if (!track(a, pos, &ang)) return;
    g_saddr[k] = a;
    for (int i = 0; i < 3; i++) g_spos[k][i] = (int32_t)MEM32(a + 4 * i), MEM32(a + 4 * i) = (uint32_t)pos[i];
    g_sang[k] = MEM16(a + 0x18), MEM16(a + 0x18) = ang;
}

void joyride_smooth_sprite_out(void) {
    int k = --g_sn;
    if (k < 0) { g_sn = 0; return; }
    if (k >= SDEPTH || !g_saddr[k]) return;
    uint32_t a = g_saddr[k];
    for (int i = 0; i < 3; i++) MEM32(a + 4 * i) = (uint32_t)g_spos[k][i];
    MEM16(a + 0x18) = g_sang[k];
}

/* ---- the camera ------------------------------------------------------- */

/* Tunable camera look-ahead critically damped spring & deadzone constants */
#define CAMERA_LOOKAHEAD_SPRING_OMEGA 5.5   /* rad/s critically damped spring frequency */
#define CAMERA_LOOKAHEAD_DEADZONE_DEG 4.5   /* deg straightaway angular deadzone */
#define CAMERA_LOOKAHEAD_LAT_DEADZONE 1.25  /* px/step lateral velocity deadzone */
#define CAMERA_LOOKAHEAD_MIN_SPEED    4.5   /* px/step minimum speed to engage look-ahead */
#define CAMERA_LOOKAHEAD_MAX_OFFSET   148.0 /* max world-pixel look-ahead displacement */

static const int k_cam[] = { 0x18, 0x1C, 0x20, 0x24, 0x28 };
#define NCAM (int)(sizeof k_cam / sizeof *k_cam)
static int32_t g_cprev[NCAM], g_ccur[NCAM], g_csave[NCAM];
static int32_t g_vcy_save;
static int g_cam_modified;
static uint32_t g_cstamp = ~0u;
static int g_chas;
static double g_look_x, g_look_y;
static double g_look_prev_x, g_look_prev_y;
static double g_look_vx, g_look_vy;
static double g_axis_x, g_axis_y;
static int g_axis_valid;
static uint32_t g_vel_cid = 0xFFFFFFFFu;
static double g_vel_cx, g_vel_cy;
static double g_pitch_scale = 1.0, g_pitch_prev = 1.0;
static float g_drawn_view[8];
static int g_drawn_valid;

static uint32_t view(void) { return 0x74F160u + MEM32(0x74F83C) * 444u; }

static float g_off_x, g_off_y;              /* the camera's rounding, screen pixels */

int joyride_camera_drawn_view(float out[8]) {
    if (!g_drawn_valid || !out) return 0;
    memcpy(out, g_drawn_view, sizeof g_drawn_view);
    return 1;
}

static void camera_apply(void) {
    uint32_t v = view();
    int32_t now[NCAM];
    for (int i = 0; i < NCAM; i++) now[i] = (int32_t)MEM32(v + (uint32_t)k_cam[i]);
    if (g_cstamp != g_step) {
        g_chas = g_cstamp + 1 == g_step;
        if (g_chas) memcpy(g_cprev, g_ccur, sizeof g_cprev);
        memcpy(g_ccur, now, sizeof now);
        g_cstamp = g_step;
        if (g_chas && (abs(g_ccur[1] - g_cprev[1]) > 64 * 8 || abs(g_ccur[2] - g_cprev[2]) > 64 * 8)) {
            g_chas = 0;
            g_look_x = g_look_y = g_look_prev_x = g_look_prev_y = 0.0;
            g_look_vx = g_look_vy = 0.0;
            g_axis_valid = 0;
            g_vel_cid = 0xFFFFFFFFu;
        }
        g_look_prev_x = g_look_x;
        g_look_prev_y = g_look_y;
        g_pitch_prev = g_pitch_scale;

        /* Decouple camera look-ahead from raw vehicle yaw / steering inputs:
         * compute true world-space linear velocity from the vehicle CoM and
         * filter through a straightaway deadzone + critically damped spring. */
        int driving = MEM32(v + 0xA4u) == 0u;
        double tx = 0.0, ty = 0.0;
        double car_spd = 0.0;
        if (joyride_game == 1 && driving && g_chas) {
            uint32_t cid = MEM32(v + 0xA8u) & 0xFFFFu;
            if (cid < 1024u) {
                uint32_t car = 0x4BE248u + cid * 688u;
                double cx = (double)(int32_t)MEM32(car + 0x48u) / 65536.0;
                double cy = (double)(int32_t)MEM32(car + 0x5Cu) / 65536.0;
                if (cid == g_vel_cid) {
                    double vx = cx - g_vel_cx;
                    double vy = cy - g_vel_cy;
                    double sp = hypot(vx, vy);
                    if (sp < 160.0) {
                        car_spd = sp;
                        if (joyride_cfg.lookahead && sp > CAMERA_LOOKAHEAD_MIN_SPEED) {
                            double ux = vx / sp, uy = vy / sp;
                            if (!g_axis_valid) {
                                g_axis_x = ux; g_axis_y = uy; g_axis_valid = 1;
                            } else {
                                double dot = g_axis_x * ux + g_axis_y * uy;
                                double blend = (dot < 0.35) ? 0.30 : 0.09;
                                g_axis_x += (ux - g_axis_x) * blend;
                                g_axis_y += (uy - g_axis_y) * blend;
                                double al = hypot(g_axis_x, g_axis_y);
                                if (al > 1e-6) { g_axis_x /= al; g_axis_y /= al; }
                            }
                            /* Decompose velocity relative to smoothed travel axis & apply deadzone */
                            double v_long = vx * g_axis_x + vy * g_axis_y;
                            double px_axis = -g_axis_y, py_axis = g_axis_x;
                            double v_lat = vx * px_axis + vy * py_axis;
                            double sin_dz = sin(CAMERA_LOOKAHEAD_DEADZONE_DEG * (3.141592653589793 / 180.0));
                            double lat_dz = fabs(v_long) * sin_dz;
                            if (lat_dz < CAMERA_LOOKAHEAD_LAT_DEADZONE) lat_dz = CAMERA_LOOKAHEAD_LAT_DEADZONE;
                            if (fabs(v_lat) <= lat_dz) {
                                v_lat = 0.0;
                            } else {
                                v_lat = (v_lat > 0.0) ? (v_lat - lat_dz) : (v_lat + lat_dz);
                            }
                            double fvx = g_axis_x * v_long + px_axis * v_lat;
                            double fvy = g_axis_y * v_long + py_axis * v_lat;
                            double sp_eff = sp - CAMERA_LOOKAHEAD_MIN_SPEED;
                            double gain = 5.4 * (sp_eff / sp);
                            tx = fvx * gain;
                            ty = fvy * gain;
                            double mag = hypot(tx, ty);
                            if (mag > CAMERA_LOOKAHEAD_MAX_OFFSET) {
                                tx *= CAMERA_LOOKAHEAD_MAX_OFFSET / mag;
                                ty *= CAMERA_LOOKAHEAD_MAX_OFFSET / mag;
                            }
                        } else if (sp < 1.5) {
                            g_axis_valid = 0;
                        }
                    }
                } else {
                    g_axis_valid = 0;
                }
                g_vel_cid = cid;
                g_vel_cx = cx;
                g_vel_cy = cy;
            }
        } else {
            g_vel_cid = 0xFFFFFFFFu;
            g_axis_valid = 0;
        }
        /* Frame-rate-independent analytical critically damped 2nd-order spring */
        {
            const double dt = (double)STEP_NS * 1e-9;
            const double w = CAMERA_LOOKAHEAD_SPRING_OMEGA;
            const double e = exp(-w * dt);
            double ex = g_look_x - tx;
            double ey = g_look_y - ty;
            g_look_x  = tx + (ex + (g_look_vx + w * ex) * dt) * e;
            g_look_vx = (g_look_vx - w * (g_look_vx + w * ex) * dt) * e;
            g_look_y  = ty + (ey + (g_look_vy + w * ey) * dt) * e;
            g_look_vy = (g_look_vy - w * (g_look_vy + w * ey) * dt) * e;
            if (tx == 0.0 && ty == 0.0 && hypot(g_look_x, g_look_y) < 0.15 && hypot(g_look_vx, g_look_vy) < 0.5) {
                g_look_x = g_look_y = g_look_vx = g_look_vy = 0.0;
            }
        }
        /* Gentle oblique pitch easing when creeping/parking near south buildings */
        double want_ps = 1.0;
        if (joyride_game == 1 && joyride_cfg.pitch > 0 && driving && MEM8(0x502F34u) != 0) {
            if (car_spd < 11.0) {
                uint32_t cid = MEM32(v + 0xA8u) & 0xFFFFu;
                uint32_t car = 0x4BE248u + cid * 688u;
                int bx = ((int32_t)MEM32(car + 0x48u) >> 16) / 64;
                int by = ((int32_t)MEM32(car + 0x5Cu) >> 16) / 64;
                int pz = (int32_t)MEM32(car + 0x258u) >> 16;
                if (joyride_map_has_roof_above(bx, by, pz) ||
                    joyride_map_has_roof_above(bx, by + 1, pz) ||
                    joyride_map_has_roof_above(bx, by + 2, pz))
                    want_ps = 0.52;
            }
        }
        g_pitch_scale += (want_ps - g_pitch_scale) * 0.08;
        if (fabs(g_pitch_scale - want_ps) < 0.002) g_pitch_scale = want_ps;
    }
    memcpy(g_csave, now, sizeof now);
    g_vcy_save = (int32_t)MEM32(v + 0x04u);
    g_off_x = g_off_y = 0;
    g_cam_modified = 0;

    int use_lerp = joyride_smooth && g_chas;
    double tf = use_lerp ? ((double)g_t / 65536.0) : 1.0;
    double ps_interp = g_pitch_prev + (g_pitch_scale - g_pitch_prev) * tf;
    double pitch_wy = (joyride_cfg.pitch == 2 ? 176.0 : (joyride_cfg.pitch == 1 ? 112.0 : 0.0)) * ps_interp;
    double lx = joyride_cfg.lookahead ? (g_look_prev_x + (g_look_x - g_look_prev_x) * tf) : 0.0;
    double ly = joyride_cfg.lookahead ? (g_look_prev_y + (g_look_y - g_look_prev_y) * tf) : 0.0;
    if (joyride_cfg.pitch > 0 && ly > 0.0) ly *= 0.42;

    double fx = use_lerp ? (g_cprev[1] + (double)(g_ccur[1] - g_cprev[1]) * g_t / 65536.0) : (double)now[1];
    double fy = use_lerp ? (g_cprev[2] + (double)(g_ccur[2] - g_cprev[2]) * g_t / 65536.0) : (double)now[2];
    int32_t cz_raw = use_lerp ? lerp(g_cprev[0], g_ccur[0], g_t) : now[0];
    int32_t cs_raw = use_lerp ? lerp(g_cprev[3], g_ccur[3], g_t) : now[3];
    int32_t zm_raw = use_lerp ? lerp(g_cprev[4], g_ccur[4], g_t) : now[4];
    double z = (double)(int32_t)joyride_zoom_height((uint32_t)cz_raw) + 320.0;
    double sc = (double)cs_raw;
    double px = z > 1.0 ? sc / z : 0.0;
    int32_t dvcy = (int32_t)llround(pitch_wy * px);

    if (use_lerp || pitch_wy != 0.0 || lx != 0.0 || ly != 0.0) {
        double wx = fx + lx;
        double wy = fy + ly + pitch_wy;
        if (wx < 128.0) wx = 128.0;
        if (wx > 16256.0) wx = 16256.0;
        if (wy < 128.0) wy = 128.0;
        if (wy > 16256.0) wy = 16256.0;
        int32_t iwx = (int32_t)floor(wx);
        int32_t iwy = (int32_t)floor(wy);
        MEM32(v + 0x18u) = (uint32_t)cz_raw;
        MEM32(v + 0x1Cu) = (uint32_t)iwx;
        MEM32(v + 0x20u) = (uint32_t)iwy;
        MEM32(v + 0x24u) = (uint32_t)cs_raw;
        MEM32(v + 0x28u) = (uint32_t)zm_raw;
        MEM32(v + 0x04u) = (uint32_t)(g_vcy_save + dvcy);
        g_off_x = (float)(-(wx - (double)iwx) * px);
        g_off_y = (float)(-(wy - (double)iwy) * px);
        hle_call_guest(0x43B7E0, 0, NULL);                     /* the renderer's copies of the view */
        hle_call_guest(0x43B780, 0, NULL);
        g_cam_modified = 1;
        g_drawn_view[0] = (float)(int32_t)MEM32(v + 0x00u);
        g_drawn_view[1] = (float)(g_vcy_save + dvcy);
        g_drawn_view[2] = (float)(int32_t)MEM32(v + 0x08u);
        g_drawn_view[3] = (float)(int32_t)MEM32(v + 0x0Cu);
        g_drawn_view[4] = (float)wx;
        g_drawn_view[5] = (float)wy;
        g_drawn_view[6] = (float)z;
        g_drawn_view[7] = (float)sc;
        g_drawn_valid = 1;
    } else {
        g_drawn_view[0] = (float)(int32_t)MEM32(v + 0x00u);
        g_drawn_view[1] = (float)g_vcy_save;
        g_drawn_view[2] = (float)(int32_t)MEM32(v + 0x08u);
        g_drawn_view[3] = (float)(int32_t)MEM32(v + 0x0Cu);
        g_drawn_view[4] = (float)now[1];
        g_drawn_view[5] = (float)now[2];
        g_drawn_view[6] = (float)z;
        g_drawn_view[7] = (float)sc;
        g_drawn_valid = 1;
    }
}

void joyride_smooth_offset(float *x, float *y) { *x = g_off_x, *y = g_off_y; }

/* the frame being presented: 1 joyride's (between steps), 0 the game's own */
int joyride_smooth_frame_kind(void) { return g_extra; }

static void camera_restore(void) {
    g_off_x = g_off_y = 0;
    if (!g_cam_modified) return;
    g_cam_modified = 0;
    uint32_t v = view();
    MEM32(v + 0x04u) = (uint32_t)g_vcy_save;
    for (int i = 0; i < NCAM; i++) MEM32(v + (uint32_t)k_cam[i]) = (uint32_t)g_csave[i];
    hle_call_guest(0x43B7E0, 0, NULL);
    hle_call_guest(0x43B780, 0, NULL);
}

/* ---- the HUD ------------------------------------------------------------ */

/* The draw is the game's too: its HUD (0x483390) counts draws per player
 * ([0x7847D8 + 36 * player]) to time its messages, so an extra draw would
 * hurry them. joyride's draws put the HUD module's state back after them;
 * everything else a draw writes is the renderer's own (texture cache and
 * its counters, the sprite sort tree, the sprite drawer's stack). */
#define HUD_LO 0x784000u
#define HUD_HI 0x785200u
static uint8_t g_hud[HUD_HI - HUD_LO];
static void hud_save(void) { memcpy(g_hud, hle_ptr(HUD_LO), sizeof g_hud); }
static void hud_restore(void) { memcpy(hle_ptr(HUD_LO), g_hud, sizeof g_hud); }

/* ---- draws -------------------------------------------------------------- */

static int active(void) {
    return joyride_smooth && MEM8(0x502F34) && MEM32(0x775584) && MEM32(0x51323C) == 0;
}

static int g_extra_next;                    /* the frame begun is joyride's (for the record) */
static uint64_t g_slot_next;

static void begin(int32_t t, int shown) {
    static int trace = -1;
    if (trace < 0) trace = getenv("JOYRIDE_SMOOTH_TRACE") != NULL;
    if (trace && shown) fprintf(stderr, "[smooth-t] %.4f\n", g_step + t / 65536.0);
    g_t = t;
    g_t_drawn = t;
    g_drawing = 1;
    g_sn = 0;
    camera_apply();
    joyride_debug_frame(g_extra_next, t, g_extra_next ? g_slot_next : g_real_slot);   /* debug.c's record */
}

static void end(void) {
    camera_restore();
    g_drawing = 0;
}

static uint64_t g_grid0, g_last_at, g_target, g_deadline, g_draw_ns = 8000000;

/* what a frame of joyride's costs (its draw, and its flip less the wait
 * for its slot), smoothed: for the debug log */
static uint64_t g_frame_ns;
static uint64_t period_now(void) { return joyride_screen_frame_ns(); }
static uint64_t grid_ceil(uint64_t x, uint64_t period);

/* Around the game's own draw (0x41499E): a new step. Its frame is usually
 * not shown (it repeats joyride's last), but when the next grid slot comes
 * too soon for a frame of joyride's after it, the game's own draw is made
 * that slot's frame: interpolated for it, and shown then. */
void joyride_smooth_begin(void) {
    joyride_hw_begin();                     /* the hardware renderer's draw starts (hwrender.c) */
    g_step++;
    g_real_shown = 0;
    if (!active()) {
        if (MEM8(0x502F34) && MEM32(0x504CB8) == 32 && MEM32(0x51323C) == 0 && (joyride_cfg.pitch || joyride_cfg.lookahead))
            begin(65536, 1);
        else
            g_drawn_valid = 0;
        return;
    }
    int32_t t = joyride_cfg.airplay ? 32768 : 0;
    uint64_t period = period_now(), now = SDL_GetTicksNS();
    if (period && g_on_now) {
        uint64_t earliest = now + g_draw_ns;
        if (g_last_at && earliest < g_last_at + period / 2) earliest = g_last_at + period / 2;
        uint64_t slot = grid_ceil(earliest, period), start = step_due() - STEP_NS;
        if (slot < now + 2 * g_draw_ns + 1000000) {          /* a frame of joyride's would miss it */
            int64_t rel = (int64_t)slot - (int64_t)start;
            t = rel <= 0 ? 0 : (int32_t)(((uint64_t)rel << 16) / STEP_NS);
            if (joyride_cfg.airplay) {
                t += 32768;
                if (t > 65536 * 3 / 2) t = 65536 * 3 / 2;
            } else if (t > 65536) {
                t = 65536;
            }
            g_real_shown = 1, g_real_slot = slot, g_last_at = slot;
            g_deadline = step_due() > 1000000 ? step_due() - 1000000 : step_due();
        }
        if (getenv("JOYRIDE_SMOOTH_DEBUG") && !strcmp(getenv("JOYRIDE_SMOOTH_DEBUG"), "all"))
            fprintf(stderr, "[smooth] step %u begins: real draw %s slot +%.1f\n", g_step, g_real_shown ? "serves" : "misses",
                    ((double)(int64_t)slot - (double)(int64_t)(step_due() - STEP_NS)) / 1e6);
    }
    begin(t, g_real_shown);
}

void joyride_smooth_end(void) {
    if (g_drawing) end();
}

/* Frames go on a fixed grid at the display's rate (the presenter's cap),
 * each drawn for the slot it will be shown in. A step's own update takes
 * the first few ms of it, so the slot falling there is drawn ahead, at the
 * end of the step before: extrapolated a little past the current state
 * (t > 1), handed to the presenter without waiting for its slot (it is
 * past the step's deadline), and a mailbox swapchain shows it then. */
/* for the presenter: the slot the frame being flipped is for (0: none, the
 * game's own frame pacing as usual), and how long it may wait for it */
uint64_t joyride_smooth_target(uint64_t *deadline) {
    if (!g_extra && !g_real_shown) return 0;
    *deadline = g_deadline;
    return g_extra ? g_target : g_real_slot;
}

static uint64_t grid_ceil(uint64_t x, uint64_t period) {
    if (!period) return x;
    if (!g_grid0) g_grid0 = x;
    if (x <= g_grid0) return g_grid0;
    return g_grid0 + (x - g_grid0 + period - 1) / period * period;
}

/* From the frame's safe point: the game's frame for this step has just been
 * drawn; draw joyride's frames until the next step must start. */
void joyride_smooth_wait(void) {
    uint64_t now = SDL_GetTicksNS();
    g_on_now = active();
    g_extras_last = g_extras + g_real_shown, g_extras = 0;
    g_real_shown = 0;                       /* its flip is done */
    if (!g_on_now) return;
#define draw_ns g_draw_ns                   /* how long a draw takes, smoothed */
    uint64_t start = step_due() - STEP_NS;  /* when this step's time began */
    uint64_t period = period_now();
    static int dbg = -1;
    if (dbg < 0) dbg = !getenv("JOYRIDE_SMOOTH_DEBUG") ? 0 : !strcmp(getenv("JOYRIDE_SMOOTH_DEBUG"), "all") ? 2 : 1;
    int log = dbg == 2 || (dbg && g_step % 50 == 0);
    if (log)
        fprintf(stderr, "[smooth] step %u: safe point at +%.1f ms, draw %.1f ms, frame %.1f ms, last step %d frames\n",
                g_step, (double)(int64_t)(now - start) / 1e6, draw_ns / 1e6, g_frame_ns / 1e6, g_extras_last);
    for (;;) {
        if ((int32_t)MEM32(0x775580) >= 3) break;          /* the step is due */
        now = SDL_GetTicksNS();
        uint64_t due = step_due();
        if (now + draw_ns + 1000000 >= due) break;          /* no time to draw before the step */
        uint64_t earliest = now + draw_ns;                  /* drawn by then; one frame a slot */
        if (g_last_at && period && earliest < g_last_at + period / 2) earliest = g_last_at + period / 2;
        uint64_t at = grid_ceil(earliest, period);
        int64_t rel = (int64_t)at - (int64_t)start;
        int32_t t = rel <= 0 ? 0 : (int32_t)(((uint64_t)rel << 16) / STEP_NS);
        if (joyride_cfg.airplay) t += 32768;
        if (t > 65536 * 3 / 2) t = 65536 * 3 / 2;           /* past the step: extrapolated, not far */
        if (log)
            fprintf(stderr, "[smooth]   now +%.1f -> slot +%.1f (t %.2f) due +%.1f\n", (double)(int64_t)(now - start) / 1e6,
                    rel / 1e6, t / 65536.0, (double)(int64_t)(due - start) / 1e6);
        g_extra_next = 1, g_slot_next = at;
        begin(t, 1);
        g_extra_next = 0;
        joyride_hw_begin();
        hud_save();
        hle_call_guest(0x430D40, 0, NULL);                 /* draw */
        hud_restore();
        end();
        draw_ns = (draw_ns * 3 + (SDL_GetTicksNS() - now)) / 4;
        g_target = at, g_deadline = due > 1000000 ? due - 1000000 : due;
        g_extra = 1;
        uint64_t f0 = SDL_GetTicksNS();
        hle_call_guest(0x414B10, 0, NULL);                 /* flip: the presenter waits for the slot */
        g_extra = 0;
        {   /* the frame's cost: the draw, and the flip less its wait for the slot */
            uint64_t f1 = SDL_GetTicksNS(), wait = at > f0 ? (at < f1 ? at - f0 : f1 - f0) : 0;
            uint64_t cost = (f0 - now) + (f1 - f0 - wait);
            g_frame_ns = g_frame_ns ? (g_frame_ns * 7 + cost) / 8 : cost;
        }
        g_last_at = at;
        g_extras++;
        if (at >= due) break;                               /* drawn ahead: that was the last */
    }
#undef draw_ns
}

/* Re-render one fresh 3D world frame while paused inside F1 so live changes to
 * Resolution, View area (FOV), or Camera pitch preview immediately behind F1. */
void joyride_smooth_redraw_paused(void) {
    if (joyride_game != 1 || !MEM8(0x502F34u) || MEM32(0x504CB8u) != 32u || MEM32(0x51323Cu) != 0u)
        return;
    extern uint32_t joyride_view_scale(uint32_t view_h, uint32_t zoom, uint32_t scale);
    uint32_t v = view();
    uint32_t ns = joyride_view_scale(MEM32(v + 0x0Cu), MEM32(v + 0x28u), MEM32(v + 0x24u));
    MEM32(v + 0x24u) = ns;
    g_ccur[3] = (int32_t)ns;
    g_cprev[3] = (int32_t)ns;
    begin(g_t, 1);
    joyride_hw_begin();
    hud_save();
    hle_call_guest(0x430D40u, 0, NULL);
    hud_restore();
    end();
    hle_call_guest(0x414B10u, 0, NULL);
}
