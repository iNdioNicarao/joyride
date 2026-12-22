/*
 * joyride - controllers in GTA2: the pad (read by pad.c) onto GTA2's own
 * controls, as pad.c does for GTA (the F1 overlay's "Controller": modern
 * or classic).
 *
 * How GTA2 reads its controls: an input object at 0x5ECAC8 keeps a word of
 * held controls at +4; a key bound to control i (registry Control\i)
 * pressed or released sets or clears bit i (0x0045ED10, 0x0045ED30). Once
 * a frame 0x0045FD10 takes the word for the step (0x00462773, into its
 * replay buffer at 0x6626F8); a step counter at 0x5E5BF8. The bits, in GTA2's
 * order: 0 forward, 1 back, 2 left, 3 right, 4 attack, 5 enter/exit,
 * 6 jump/handbrake, 7 previous weapon, 8 next weapon, 9 special,
 * 10 special 2. joyride sets and clears the pad's bits when they change,
 * so the keyboard keeps working alongside.
 *
 * The local player is [[0x5EB4FC]+0x38]; its own object at +0x2C4 (which
 * the game links back to it at +0x15C: what answering a phone checks) has
 * the character at +0x168. (0x5E5BC4 is not the player: it is whichever
 * object the game's update loop at 0x4456EC handled last.) The character has its
 * heading at +0x40 and its sprite at +0x80, which points back at +8 and has
 * the heading too, at +0. A heading is 0..1439 (a quarter of a degree):
 * 0 faces down the screen, 360 right, 720 up, 1080 left (rising turns
 * left), and forward is (sin, cos) of it. A character in a car has no
 * sprite of its own: the back pointer is how joyride tells on foot.
 *
 *   modern  On foot: the left stick is where to run (the character faces
 *           it at once: its heading set, then forward held), the right
 *           stick where to face (moving against it walks backwards).
 *           Driving: left stick steers, R2 accelerates, L2 brakes, all
 *           progressive: GTA2's car controls are on or off, read once a
 *           step, so a control is held for that share of the steps,
 *           spread evenly (half the trigger: every other step). The car's
 *           own inertia makes that a smaller pull, a gentler turn.
 *   classic GTA2's tank controls: left stick turns, up/down go forward
 *           and back (R2/L2 too).
 * Both: X attack, A jump/handbrake, Y enter/exit, B special, L3 special
 * 2, L1/R1 previous/next weapon, Start the quit prompt (Esc; there A
 * quits, B or Start play on), d-pad up and down the zoom (gbh.c), left and
 * right the radio station, Back the city map (map.c), L3+R3 the settings.
 */
#ifdef __linux__
#define _GNU_SOURCE                                 /* process_vm_readv */
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/uio.h>
#include <unistd.h>
#endif

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

#define INPUT_WORD   0x5ECACCu
#define STEP_COUNT   0x5E5BF8u          /* +1 each game step (stops in its menus and pause) */

enum { B_FORWARD, B_BACK, B_LEFT, B_RIGHT, B_ATTACK, B_ENTER, B_JUMP, B_PREV, B_NEXT, B_SPECIAL, B_SPECIAL2, B_COUNT };
#define BTN(b) (1u << (b))

static uint32_t g_ours;                     /* the bits the pad holds */
static uint32_t g_step_seen, g_step_ms;

/* GTA2's "Is that it?" (Esc in play: Enter quits, Esc plays on) is up: a
 * byte of the object the game keeps at +0x38 (0x004C871D tests it to draw
 * the prompt). The game goes on meanwhile; the pad works the prompt. */
#define GAME_PTR 0x5EB4FCu
uint32_t joyride_gta2_player(void) {
    uint32_t game = MEM32(GAME_PTR), pl = game >= 0x10000u ? MEM32(game + 0x38) : 0;
    uint32_t me = pl >= 0x10000u ? MEM32(pl + 0x2C4) : 0;
    return me >= 0x10000u ? me : 0;
}

int joyride_gta2_prompt(void) {
    uint32_t game = MEM32(GAME_PTR), o = game >= 0x10000u ? MEM32(game + 0x38) : 0;
    return o >= 0x10000u && MEM8(o + 0x78A) != 0;
}

/* the game stepped lately and its prompt is not up: in play */
int joyride_gta2_in_play(void) {
    uint32_t s = MEM32(STEP_COUNT), now = (uint32_t)SDL_GetTicks();
    if (s != g_step_seen) g_step_seen = s, g_step_ms = now;
    return g_step_ms && now - g_step_ms < 300 && !joyride_gta2_prompt();
}

static void set_bits(uint32_t want) {
    uint32_t w = MEM32(INPUT_WORD), on = want & ~g_ours, off = g_ours & ~want;
    MEM32(INPUT_WORD) = (w | on) & ~off;
    g_ours = want;
}

void joyride_gta2_pad_release(void) { if (g_ours) set_bits(0); }

/* the player's character, and its sprite when on foot (0 in a car) */
static uint32_t character(uint32_t *sprite) {
    *sprite = 0;
    uint32_t player = joyride_gta2_player();
    if (!player || player < 0x10000u) return 0;
    uint32_t ped = MEM32(player + 0x168);
    if (!ped || ped < 0x10000u) return 0;
    uint32_t spr = MEM32(ped + 0x80);
    if (spr >= 0x10000u && MEM32(spr + 8) == ped) *sprite = spr;
    return ped;
}

static float dead(float v, float d) { return fabsf(v) < d ? 0 : (v - copysignf(d, v)) / (1 - d); }

static int g_face = -1;                     /* the heading the sticks last chose */

static uint32_t on_foot_modern(float lx, float ly, float rx, float ry, uint32_t ped, uint32_t spr) {
    float lm = hypotf(lx, ly), rm = hypotf(rx, ry);
    int run = lm > 0.25f, aim = rm > 0.35f;
    float fx = aim ? rx : lx, fy = aim ? ry : ly;
    uint32_t bits = 0;
    if (aim || run) {                                        /* face where the stick points, at once */
        float ang = atan2f(fx, fy);
        if (aim) ang = joyride_aim_assist_gta2(spr, (int32_t)MEM32(spr + 0x14u), (int32_t)MEM32(spr + 0x18u), ang);
        int h = (int)lroundf(ang * 1440.0f / (2.0f * (float)M_PI));
        g_face = (h % 1440 + 1440) % 1440;
    }
    if (g_face >= 0 && (aim || run)) MEM32(ped + 0x40) = (uint32_t)g_face, MEM32(spr) = (uint32_t)g_face;
    if (run) {                                               /* forward, or back when facing away from it */
        float dot = aim ? (lx * rx + ly * ry) / (lm * rm) : 1.0f;
        bits |= dot < -0.3f ? BTN(B_BACK) : BTN(B_FORWARD);
    }
    return bits;
}

/* a share 0..1 as on/off steps, spread evenly (each step's error carried) */
typedef struct { float acc; int on; } pace_t;
static int pace(pace_t *p, float share, int new_step) {
    if (share >= 0.95f) return p->acc = 0, p->on = 1;
    if (share <= 0.05f) return p->acc = 0, p->on = 0;
    if (new_step) {
        p->acc += share;
        p->on = p->acc >= 1.0f;
        if (p->on) p->acc -= 1.0f;
    }
    return p->on;
}
static pace_t g_steer_p, g_gas_p, g_brake_p;

static uint32_t driving_modern(float lx, float ly, float lt, float rt, int new_step, uint32_t buttons) {
    static uint32_t prev_car;
    static float prev_cx, prev_cy, cur_spd, cur_vfwd;
    static int g_uturn_sign;
    static int g_l2_state;          /* 0 idle, 1 braking, 2 stop-hold, 3 reverse */
    static uint64_t g_l2_hold_until;
    uint32_t bits = 0;
    float s_mag = 0.0f;
    int s_dir = 0; /* -1 left, +1 right */
    int handbrake = !!(buttons & BTN(SDL_GAMEPAD_BUTTON_SOUTH));
    int reversing = lt > 0.10f && rt <= 0.05f;
    int car_h = -1;
    uint32_t car = 0, cspr = 0;
    uint32_t pl = joyride_gta2_player();
    if (pl >= 0x10000u && pl < 0x7F000000u) {
        car = MEM32(pl + 0x16Cu);
        cspr = (car >= 0x10000u && car < 0x7F000000u) ? MEM32(car + 0x50u) : 0;
        if (cspr >= 0x10000u && cspr < 0x7F000000u) car_h = (int)(MEM16(cspr) % 1440u);
    }
    if (car != prev_car || !cspr || car_h < 0) {
        prev_car = car;
        cur_spd = 0.0f;
        cur_vfwd = 0.0f;
        g_uturn_sign = 0;
        g_l2_state = 0;
        if (cspr >= 0x10000u && cspr < 0x7F000000u) {
            prev_cx = (float)(int32_t)MEM32(cspr + 0x14u) / 16384.0f;
            prev_cy = (float)(int32_t)MEM32(cspr + 0x18u) / 16384.0f;
        }
    } else if (new_step) {
        float cx = (float)(int32_t)MEM32(cspr + 0x14u) / 16384.0f;
        float cy = (float)(int32_t)MEM32(cspr + 0x18u) / 16384.0f;
        float dx = cx - prev_cx, dy = cy - prev_cy;
        float d = hypotf(dx, dy);
        if (d < 2.5f) {
            float rad = (float)car_h * (2.0f * (float)M_PI / 1440.0f);
            cur_spd = d;
            cur_vfwd = dx * sinf(rad) + dy * cosf(rad);
        }
        prev_cx = cx, prev_cy = cy;
    }

    int brake_hold_pause = 0;
    if (joyride_cfg.handling && car_h >= 0) {
        if (lt <= 0.08f || rt > 0.08f) {
            g_l2_state = 0;
        } else {
            if (g_l2_state == 0) g_l2_state = (cur_vfwd > 0.03f) ? 1 : 3;
            if (g_l2_state == 1 && cur_vfwd <= 0.015f) {
                g_l2_state = 2;
                g_l2_hold_until = SDL_GetTicks() + 200u;
            }
            if (g_l2_state == 2 && SDL_GetTicks() >= g_l2_hold_until) g_l2_state = 3;
            if (g_l2_state == 2) brake_hold_pause = 1;
        }
    } else {
        g_l2_state = 0;
    }

    float spd_t = (cur_spd <= 0.06f) ? 0.0f : (cur_spd >= 0.35f ? 1.0f : (cur_spd - 0.06f) / 0.29f);
    float max_steer = (joyride_cfg.handling && !handbrake) ? (1.0f - 0.35f * spd_t) : 1.0f;
    int rev_steer = reversing && (!joyride_cfg.handling || cur_vfwd <= 0.02f);

    if (joyride_cfg.steer_mode && car_h >= 0 && (!reversing || joyride_cfg.handling)) {
        float sm = hypotf(lx, ly);
        if (sm > 0.22f) {
            int want = (int)lroundf(atan2f(lx, ly) * 1440.0f / (2.0f * (float)M_PI));
            want = (want % 1440 + 1440) % 1440;
            int ref_h = (joyride_cfg.handling && rev_steer) ? ((car_h + 720) % 1440) : car_h;
            int diff = want - ref_h;
            if (diff > 720) diff -= 1440;
            if (diff < -720) diff += 1440;
            if (joyride_cfg.handling) {
                if (abs(diff) > 560) {
                    if (g_uturn_sign == 0) g_uturn_sign = (diff >= 0) ? 1 : -1;
                    diff = g_uturn_sign * abs(diff);
                } else if (abs(diff) < 420) {
                    g_uturn_sign = 0;
                }
            }
            if (diff > 10 || diff < -10) {
                s_dir = (joyride_cfg.handling && rev_steer) ? (diff > 0 ? 1 : -1) : (diff > 0 ? -1 : 1);
                s_mag = fabsf((float)diff) / 140.0f;
                if (s_mag > max_steer) s_mag = max_steer;
                if (s_mag < 0.20f) s_mag = 0.20f;
            }
        } else {
            g_uturn_sign = 0;
        }
    } else {
        g_uturn_sign = 0;
        float s = fabsf(lx) < 0.11f ? 0.0f : (fabsf(lx) - 0.11f) / 0.89f;
        if (s > 0.0f) {
            if (joyride_cfg.handling) s = s * (0.55f + 0.45f * s * s) * max_steer;
            s_mag = s;
            s_dir = lx < 0 ? -1 : 1;
        }
    }
    if (joyride_cfg.steer_assist && s_dir == 0 && !reversing && car_h >= 0 && rt > 0.10f && !handbrake) {
        int rem = ((car_h + 180) % 360) - 180;
        if (rem >= 5 && rem <= 52) { s_dir = 1; s_mag = rem > 22 ? 0.30f : 0.18f; }
        else if (rem <= -5 && rem >= -52) { s_dir = -1; s_mag = rem < -22 ? 0.30f : 0.18f; }
    }
    if (s_dir != 0 && pace(&g_steer_p, s_mag, new_step)) bits |= s_dir < 0 ? BTN(B_LEFT) : BTN(B_RIGHT);
    else if (s_dir == 0) pace(&g_steer_p, 0.0f, new_step);
    if (pace(&g_gas_p, rt < 0.05f ? 0 : rt, new_step)) bits |= BTN(B_FORWARD);
    if (!brake_hold_pause && pace(&g_brake_p, lt < 0.05f ? 0 : lt, new_step)) bits |= BTN(B_BACK);
    else if (brake_hold_pause) pace(&g_brake_p, 0.0f, new_step);
    return bits;
}

/* ---- JOYRIDE_GTA2_LOG=<file>: a record a step in a car, for finding the
 * car's workings: the time, the step, the word, the pad, the character
 * (0x300 bytes) and every object it points into (0x400 bytes of each).
 * Records: "GLOG", u32 ms, step, word, ped, sprite, buttons, f32 axes[6],
 * u32 n; ped bytes; then n of { u32 address, 0x400 bytes }. */
static FILE *g_log;
/* the guest's [va, va+len) mapped (a value that looks like a pointer may
 * be past the heap's end: reading it would crash) */
static int mapped(uint32_t va, uint32_t len) {
#ifdef __linux__
    static uint8_t buf[0x400];                  /* read through the kernel: an error, not a crash */
    if (len > sizeof buf) return 0;
    struct iovec l = { buf, len }, r = { hle_ptr(va), len };
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)len;
#else
    (void)va, (void)len;
    return 0;                                   /* no probe there: the objects left out */
#endif
}
static float g_last_ax[6];                  /* the pad, as the last poll in play had it */
static uint32_t g_last_buttons;
static void log_step(uint32_t ped, uint32_t spr, const float ax[6], uint32_t buttons) {
    static int tried;
    if (!tried) {
        tried = 1;
        const char *p = getenv("JOYRIDE_GTA2_LOG");
        if (p && *p && (g_log = fopen(p, "wb"))) fprintf(stderr, "[pad] logging to %s\n", p);
    }
    if (!g_log || !ped) return;
    uint32_t hdr[8] = { 0x474F4C47u, (uint32_t)SDL_GetTicks(), MEM32(STEP_COUNT), MEM32(INPUT_WORD), ped, spr, buttons, 0 };
    uint32_t ptrs[0x300 / 4], n = 0;
    for (uint32_t o = 0; o < 0x300; o += 4) {
        uint32_t v = MEM32(ped + o);
        if (v >= 0x10000000u && v < 0x30000000u && (v & 3) == 0 && v != ped && mapped(v, 0x400)) {
            int dup = 0;
            for (uint32_t k = 0; k < n; k++) dup |= ptrs[k] == v;
            if (!dup) ptrs[n++] = v;
        }
    }
    hdr[7] = n;
    fwrite(hdr, 4, 8, g_log);
    fwrite(ax, 4, 6, g_log);
    fwrite(hle_ptr(ped), 1, 0x300, g_log);
    for (uint32_t k = 0; k < n; k++) { fwrite(&ptrs[k], 4, 1, g_log); fwrite(hle_ptr(ptrs[k]), 1, 0x400, g_log); }
    fflush(g_log);
}

static uint32_t classic(float lx, float ly, float lt, float rt) {
    uint32_t bits = 0;
    if (lx < -0.3f) bits |= BTN(B_LEFT);
    if (lx > 0.3f) bits |= BTN(B_RIGHT);
    if (ly < -0.4f || rt > 0.2f) bits |= BTN(B_FORWARD);
    if (ly > 0.4f || lt > 0.2f) bits |= BTN(B_BACK);
    return bits;
}

/* each frame shown (main.c's frame hook): a log record for each new step
 * in play, pad or not */
void joyride_gta2_log_frame(void) {
    static uint32_t last;
    /* JOYRIDE_GTA2_GOTO="<s>:<x>,<y>": for tests, put the character on
     * foot at that spot (in blocks) from that time on */
    static double go_at = -1, go_x, go_y;
    static int go_done;
    if (go_at < 0 && getenv("JOYRIDE_GTA2_GOTO") &&
        sscanf(getenv("JOYRIDE_GTA2_GOTO"), "%lf:%lf,%lf", &go_at, &go_x, &go_y) != 3) go_at = -2;
    if (go_at >= 0 && !go_done && joyride_gta2_in_play() && SDL_GetTicks() >= go_at * 1000) {
        uint32_t s, p = character(&s);
        uint32_t body = p ? MEM32(p + 0x7C) : 0;
        if (s && body >= 0x10000u) {
            int32_t x = (int32_t)(go_x * 16384), y = (int32_t)(go_y * 16384);
            MEM32(s + 0x14) = (uint32_t)x, MEM32(s + 0x18) = (uint32_t)y;
            MEM32(body + 0x1AC) = (uint32_t)x, MEM32(body + 0x1B0) = (uint32_t)y;
            fprintf(stderr, "[pad] moved to %.2f,%.2f\n", go_x, go_y);
            go_done = 1;
        }
    }
    if (!getenv("JOYRIDE_GTA2_LOG") || !joyride_gta2_in_play()) return;
    uint32_t step = MEM32(STEP_COUNT);
    if (step == last) return;
    last = step;
    uint32_t spr, ped = character(&spr);
    log_step(ped, spr, g_last_ax, g_last_buttons);
}

/* each poll in play: axes lx, ly, rx, ry, lt, rt (-1..1, 0..1), SDL's buttons */
void joyride_gta2_pad(const float ax[6], uint32_t buttons, uint32_t pressed) {
    static uint32_t prev_buttons;
    static uint64_t last_map_ms, r3_down_ms, share_down_ms, l1_down_ms;
    static int r3_fired, share_fired, l1_tap_steps;
    uint32_t released = prev_buttons & ~buttons;
    prev_buttons = buttons;
    uint64_t now = SDL_GetTicks();

    float lx = dead(ax[0], 0.15f), ly = dead(ax[1], 0.15f), rx = dead(ax[2], 0.2f), ry = dead(ax[3], 0.2f);
    uint32_t bits = 0, spr;
    uint32_t ped = character(&spr);
    uint32_t step = MEM32(STEP_COUNT);
    static uint32_t last_step;
    int new_step = step != last_step;
    last_step = step;
    if (new_step) joyride_guidance_step();
    memcpy(g_last_ax, ax, sizeof g_last_ax), g_last_buttons = buttons;

    /* Interactive City Map mode: release game controls and drive map pan/zoom */
    if (joyride_map_open()) {
        set_bits(0);
        float dt = last_map_ms ? (float)(now - last_map_ms) * 0.001f : 0.016f;
        if (dt > 0.08f) dt = 0.08f;
        last_map_ms = now;
        float px = fabsf(ax[2]) > fabsf(ax[0]) ? ax[2] : ax[0];
        float py = fabsf(ax[3]) > fabsf(ax[1]) ? ax[3] : ax[1];
        float pan_x = dead(px, 0.20f) * 0.75f * dt;
        float pan_y = dead(py, 0.20f) * 0.75f * dt;
        if (buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) pan_x -= 0.60f * dt;
        if (buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) pan_x += 0.60f * dt;
        float zdelta = (dead(ax[5], 0.08f) - dead(ax[4], 0.08f)) * 1.4f * dt;
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_UP)) zdelta += 0.22f;
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) zdelta -= 0.22f;
        int recenter = !!(pressed & (BTN(SDL_GAMEPAD_BUTTON_SOUTH) | BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)));
        joyride_map_control(pan_x, pan_y, zdelta, recenter);
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_WEST)) joyride_gps_toggle_at_cursor();
        if (pressed & (BTN(SDL_GAMEPAD_BUTTON_EAST) | BTN(SDL_GAMEPAD_BUTTON_TOUCHPAD) | BTN(SDL_GAMEPAD_BUTTON_BACK)))
            joyride_map_toggle();
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_START)) {
            joyride_map_toggle();
            joyride_pause_toggle();
        }
        r3_down_ms = share_down_ms = 0;
        return;
    }
    last_map_ms = 0;

    /* Diegetic 1997 Belt Pager Hub mode (R3 tap / F9) */
    if (joyride_pager_open()) {
        set_bits(0);
        joyride_pager_pad(buttons, pressed, ax[0], ax[1]);
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_TOUCHPAD)) {
            joyride_pager_close();
            joyride_map_toggle();
        }
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_START)) {
            joyride_pager_close();
            joyride_pause_toggle();
        }
        r3_down_ms = share_down_ms = 0;
        return;
    }

    /* L1 hold (>=180ms) = Radial Weapon Wheel; quick tap = previous weapon */
    if (joyride_cfg.combat_hud && joyride_controls_modern) {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) l1_down_ms = now;
        if ((buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) && l1_down_ms && now - l1_down_ms >= 180u) {
            float sx = hypotf(ax[2], ax[3]) > 0.25f ? ax[2] : ax[0];
            float sy = hypotf(ax[2], ax[3]) > 0.25f ? ax[3] : ax[1];
            joyride_wheel_update(1, sx, sy);
        }
        if (released & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) {
            if (joyride_wheel_open()) joyride_wheel_commit();
            else if (l1_down_ms) l1_tap_steps = 2;
            l1_down_ms = 0;
        }
    } else {
        joyride_wheel_update(0, 0.0f, 0.0f);
        l1_down_ms = 0; l1_tap_steps = 0;
    }

    if (!joyride_controls_modern) bits = classic(lx, ly, ax[4], ax[5]);
    else if (ped && spr) bits = on_foot_modern(lx, ly, joyride_wheel_open() ? 0.0f : rx, joyride_wheel_open() ? 0.0f : ry, ped, spr);
    else bits = driving_modern(ax[0], ax[1], ax[4], ax[5], new_step, buttons);
    static const struct { int button, bit; } k_btn[] = {
        { SDL_GAMEPAD_BUTTON_WEST, B_ATTACK }, { SDL_GAMEPAD_BUTTON_SOUTH, B_JUMP },
        { SDL_GAMEPAD_BUTTON_NORTH, B_ENTER }, { SDL_GAMEPAD_BUTTON_EAST, B_SPECIAL },
        { SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, B_PREV }, { SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, B_NEXT },
    };
    for (size_t i = 0; i < sizeof k_btn / sizeof *k_btn; i++) {
        if (k_btn[i].bit == B_PREV && joyride_cfg.combat_hud && joyride_controls_modern) continue;
        if (buttons & BTN(k_btn[i].button)) bits |= BTN(k_btn[i].bit);
    }
    if (joyride_cfg.combat_hud && joyride_controls_modern && l1_tap_steps > 0) {
        bits |= BTN(B_PREV);
        if (new_step) l1_tap_steps--;
    }
    if ((buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) && !(buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)))
        bits |= BTN(B_SPECIAL2);
    set_bits(bits);

    if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_UP)) joyride_camera_zoom(+1);
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) joyride_camera_zoom(-1);
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_TOUCHPAD)) joyride_map_toggle();
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_BACK)) { share_down_ms = now; share_fired = 0; }
    if ((buttons & BTN(SDL_GAMEPAD_BUTTON_BACK)) && share_down_ms && !share_fired && now - share_down_ms >= 500u) {
        share_fired = 1;
        joyride_quicksave_trigger();
    }
    if (released & BTN(SDL_GAMEPAD_BUTTON_BACK)) {
        if (share_down_ms && !share_fired) joyride_map_toggle();
        share_down_ms = 0; share_fired = 0;
    }
    if (buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) {
        r3_down_ms = 0; r3_fired = 1;
    } else {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) { r3_down_ms = now; r3_fired = 0; }
        if ((buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) && r3_down_ms && !r3_fired && now - r3_down_ms >= 400u) {
            r3_fired = 1;
            joyride_camera_zoom_reset();
            joyride_pad_rumble(10000, 16000, 45);
        }
        if (released & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) {
            if (r3_down_ms && !r3_fired) {
                if (joyride_brief_dismiss()) joyride_pad_rumble(6000, 10000, 25);
                else joyride_pager_toggle();
            }
            r3_down_ms = 0; r3_fired = 0;
        }
    }
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) joyride_gta2_radio(-1);   /* d-pad left / right: the radio (in a car) */
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) joyride_gta2_radio(+1);
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_START)) {
        if (buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) joyride_quicksave_trigger();
        else joyride_pause_toggle();                                           /* joyride's pause menu (overlay.c) */
    }
}
