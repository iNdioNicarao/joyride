/*
 * joyride - controllers: SDL3 gamepads mapped onto GTA's own controls.
 *
 * How the game reads its controls (0x432E00, once a step): key events for
 * its 10 controls (steer left/right, forward, back, jump/handbrake, fire,
 * enter/exit, special, next and previous weapon; Space, Ctrl, Return, Tab,
 * X, Z by default) become changes in a 32-bit action word
 * through 0x4331F0 (press) and 0x4333C0 (release). Its joystick support
 * already carries analog values through 0x4335A0: steering -7..+7 (word
 * bits 9-12), forward and back levels 0..3. The word is what each step
 * acts on (0x463EC0, into the player record at 0x74F160 + 444 * player)
 * and what network play exchanges, so joyride adds its changes to it at
 * the end of 0x432E00 (spliced at 0x433141) with the game's own handlers.
 * One exception: on foot in the modern scheme joyride turns the character
 * by writing its heading, so the turn is instant (the game's own turning
 * takes several steps); in a network game the other players' copies see
 * that turn late.
 *
 * What the game does with them: on foot (player state +0xA4 == 2) any
 * forward level runs (no walk), back walks backwards, slower; turning is
 * digital and ramps 16 then 48 a step (of 1024 a circle). The ped is
 * 0x7284E0 + 256 * id (id at player +0xA8), heading at +0xA8: 0 faces down
 * the screen, rising turns left, forward is (sin, cos) of it.
 *
 * Two schemes (the F1 overlay's "Controller"):
 *   modern  On foot the left stick is the direction to run in and the
 *           right stick the direction to face (else the left stick's, else
 *           the last): the character faces it at once (its heading set
 *           that step) and runs forward, or walks back when facing away
 *           from where the stick points. X fire, A jump, Y enter/exit, B special, L1/R1
 *           previous/next weapon. Driving: left stick X steers (the game's
 *           analog steering), R2 accelerates, L2 brakes, both progressive
 *           (driving_modern), X fire, A
 *           handbrake, Y exit, B special, L1/R1 previous/next weapon
 *           (for drive-bys, driveby.c); in the tank the right stick aims
 *           the turret (turret() below).
 *   classic The game's tank controls on the pad: left stick steers and
 *           its up/down (or R2/L2) go forward/back, same buttons.
 * Start: the pause menu (continue, save, quit; overlay.c). Select: the city map. D-pad up and
 * down zoom the game in and out (display.c); left and right, in a car,
 * change the radio station. The back buttons (SDL's left paddles: L4 and
 * L5 on a Steam Controller or Steam Deck) are for debugging (debug.c):
 * L4 writes a report, L5 gives all weapons and the next vehicle. L3+R3: the
 * settings overlay (F1). Outside play (the game's menus, the overlay) the
 * pad works them as the keyboard does: joyride_pad_poll at the end.
 *
 * Values are sent only when they change, so the keyboard keeps working
 * alongside the pad. JOYRIDE_PAD_SCRIPT="t:lx,ly,rx,ry,lt,rt,buttons;..."
 * plays a pad for tests (axes -1..1, buttons as SDL gamepad button bits).
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

int joyride_controls_modern = 1;           /* the overlay's "Controller" */

typedef struct { float lx, ly, rx, ry, lt, rt; uint32_t buttons; int present; } pad_t;
#define BTN(b) (1u << (b))

static SDL_Gamepad *g_pad;
#ifdef __APPLE__
static int g_is_ps = 1;                    /* preconfigured for DualShock 4 on macOS */
#else
static int g_is_ps = 0;
#endif
static int g_led_r = -1, g_led_g = -1, g_led_b = -1;

int joyride_pad_is_playstation(void) { return g_is_ps; }
int joyride_pad_connected(void) { return g_pad != NULL; }

static void ds4_set_led(uint8_t r, uint8_t g, uint8_t b) {
    if (!g_pad) return;
    if (r == g_led_r && g == g_led_g && b == g_led_b) return;
    g_led_r = r, g_led_g = g, g_led_b = b;
    SDL_SetGamepadLED(g_pad, r, g, b);
}

static void ds4_rumble(uint16_t lo, uint16_t hi, uint32_t ms) {
    if (!g_pad || !joyride_cfg.rumble) return;
    SDL_RumbleGamepad(g_pad, lo, hi, ms);
}

void joyride_pad_rumble(uint16_t lo, uint16_t hi, uint32_t ms) {
    ds4_rumble(lo, hi, ms);
}

static void open_pad(SDL_JoystickID id) {
    g_pad = SDL_OpenGamepad(id);
    if (!g_pad) return;
    SDL_GamepadType t = SDL_GetGamepadType(g_pad);
    const char *name = SDL_GetGamepadName(g_pad);
    g_is_ps = (t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5) ||
              (name && (strstr(name, "DualShock") || strstr(name, "DualSense") || strstr(name, "PS4") || strstr(name, "PS5")));
    g_led_r = g_led_g = g_led_b = -1;
    fprintf(stderr, "[pad] %s (%s)\n", name ? name : "gamepad", g_is_ps ? "PlayStation/DS4 profile" : "standard profile");
    joyride_toast("%s connected", t == SDL_GAMEPAD_TYPE_PS4 ? "DualShock 4" : (name ? name : "Controller"));
    if (joyride_cfg.rumble) ds4_set_led(235, 155, 15);
}

static uint32_t g_btn_downs;

void joyride_pad_event(const void *ev) {
    const SDL_Event *e = ev;
    if (e->type == SDL_EVENT_GAMEPAD_ADDED && !g_pad) {
        open_pad(e->gdevice.which);
    } else if (e->type == SDL_EVENT_GAMEPAD_REMOVED && g_pad && SDL_GetGamepadID(g_pad) == e->gdevice.which) {
        SDL_CloseGamepad(g_pad);
        g_pad = NULL;
        g_btn_downs = 0;
        g_led_r = g_led_g = g_led_b = -1;
    } else if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && g_pad &&
               SDL_GetGamepadID(g_pad) == e->gbutton.which && e->gbutton.button < 32) {
        g_btn_downs |= BTN(e->gbutton.button);
    }
}

void joyride_pad_init(void) {
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "[pad] SDL: %s\n", SDL_GetError());
        return;
    }
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    if (ids && count > 0 && !g_pad) open_pad(ids[0]);
    SDL_free(ids);
}

/* ---- the pad's state: SDL, or the test script ---------------------------- */

static float axis(SDL_GamepadAxis a) {
    float v = (float)SDL_GetGamepadAxis(g_pad, a) / 32767.0f;
    return v < -1 ? -1 : v > 1 ? 1 : v;
}

static int script(pad_t *p) {
    static const char *spec = (const char *)1;
    if (spec == (const char *)1) spec = getenv("JOYRIDE_PAD_SCRIPT");
    if (!spec) return 0;
    double t = (double)SDL_GetTicks() / 1000.0;
    memset(p, 0, sizeof *p);
    p->present = 1;
    const char *s = spec;                     /* the last entry whose time has come */
    while (s && *s) {
        double at;
        pad_t q = { 0 };
        unsigned b = 0;
        if (sscanf(s, "%lf:%f,%f,%f,%f,%f,%f,%x", &at, &q.lx, &q.ly, &q.rx, &q.ry, &q.lt, &q.rt, &b) >= 7 && at <= t) {
            q.buttons = b, q.present = 1;
            *p = q;
        }
        s = strchr(s, ';');
        if (s) s++;
    }
    return 1;
}

static void read_pad(pad_t *p) {
    if (script(p)) return;
    memset(p, 0, sizeof *p);
    if (!g_pad) return;
    p->present = 1;
    p->lx = axis(SDL_GAMEPAD_AXIS_LEFTX), p->ly = axis(SDL_GAMEPAD_AXIS_LEFTY);
    p->rx = axis(SDL_GAMEPAD_AXIS_RIGHTX), p->ry = axis(SDL_GAMEPAD_AXIS_RIGHTY);
    p->lt = axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), p->rt = axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; b++)
        if (SDL_GetGamepadButton(g_pad, (SDL_GamepadButton)b)) p->buttons |= BTN(b);
}

/* ---- the game's handlers --------------------------------------------------- */

/* the game's control indices, as its handlers number them (checked against
 * the keys: Space 4, Ctrl 5, Return 6, Tab 7, X 8, Z 9) */
enum { C_LEFT, C_RIGHT, C_FORWARD, C_BACK, C_JUMP, C_FIRE, C_ENTER, C_SPECIAL, C_NEXT, C_PREV };

static uint32_t g_word;                    /* the action word being built (guest address) */

static void analog(int control, int v) {
    uint32_t a[3] = { (uint32_t)control, (uint32_t)v, g_word };
    hle_call_guest(0x4335A0, 3, a);
}
static void button(int control, int down) {
    uint32_t a[2] = { (uint32_t)control, g_word };
    hle_call_guest(down ? 0x4331F0 : 0x4333C0, 2, a);
}

/* what joyride last sent, to send only changes */
static int g_steer = 0, g_fwd = 0, g_back = 0, g_held[10];

static void steer(int s) {                 /* -7 (left) .. +7 (right) */
    if (s == g_steer) return;
    g_steer = s;
    int m = s < 0 ? -s : s;
    int v = m ? (m * 127 + 6) / 7 - 9 : -9;   /* the game's (v + 9) * 7 / 127 */
    analog(s < 0 ? C_LEFT : C_RIGHT, v);
}
static void throttle(int fwd, int back) {  /* levels 0..3 */
    static const int v[4] = { 0, 22, 64, 106 };   /* the game's (3v + 63) / 127 */
    if (back != g_back) {
        g_back = back;
        analog(C_BACK, v[back]);
        if (back == 0 && fwd > 0) {
            g_fwd = 0;
            MEM8(0x5134D9u) = 0;
            return;
        }
    }
    if (fwd != g_fwd) { g_fwd = fwd; analog(C_FORWARD, v[fwd]); }
}
static void hold(int control, int down) {
    if (down == g_held[control]) return;
    g_held[control] = down;
    button(control, down);
}

/* ---- the schemes ------------------------------------------------------------ */

static float dead(float v, float d) { return fabsf(v) < d ? 0 : (v - copysignf(d, v)) / (1 - d); }
static int level(float v) { return v < 0.2f ? 0 : v < 0.45f ? 1 : v < 0.75f ? 2 : 3; }

static float g_aim_x, g_aim_y;             /* where the character last faced, by the sticks */
static int g_aim_set;
static int g_l3_long_hold;                 /* L3 held >=400ms without R3 -> horn in car */

static void on_foot_modern(const pad_t *p, uint32_t rec) {
    uint32_t id = MEM32(rec + 0xA8) & 0xFFFF;
    uint32_t ped = 0x7284E0 + id * 256;
    int h = MEM16(ped + 0xA8) & 0x3FF;
    float lm = hypotf(p->lx, p->ly), rm = hypotf(p->rx, p->ry);

    if (joyride_view3d_active()) {
        float cam_yaw = 0.0f;
        if (!joyride_view3d_yaw(&cam_yaw)) cam_yaw = (float)h * 2.0f * (float)M_PI / 1024.0f;
        int moving = lm > 0.25f;
        int firing = !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_WEST));
        int lock_hold = (p->lt > 0.35f);
        int entering_car = !moving && !firing && !lock_hold && (MEM32(ped + 0x70u) == 7u);
        int fwd = 0, back = 0;

        if (!joyride_wheel_open() && !entering_car) {
            if (firing || lock_hold) {
                float ang = joyride_lockon_gta1(id, (int32_t)MEM32(ped + 0x90), (int32_t)MEM32(ped + 0x94),
                                                cam_yaw, lock_hold ? 1 : 0);
                int target = (int)lrintf(ang * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
                if (target != h) MEM16(ped + 0xA8) = (uint16_t)target, h = target;
                if (moving) {
                    if (p->ly > 0.30f) back = 3;
                    else if (p->ly < -0.25f || fabsf(p->lx) > 0.35f) fwd = 3;
                }
            } else if (moving) {
                if (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST && p->ly > 0.45f && fabsf(p->lx) < 0.45f) {
                    int target = (int)lrintf(cam_yaw * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
                    if (target != h) MEM16(ped + 0xA8) = (uint16_t)target, h = target;
                    back = 3;
                } else {
                    float move_ang = cam_yaw - atan2f(p->lx, -p->ly);
                    int target = (int)lrintf(move_ang * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
                    if (target != h) MEM16(ped + 0xA8) = (uint16_t)target, h = target;
                    fwd = 3;
                }
            } else if (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST) {
                int target = (int)lrintf(cam_yaw * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
                if (target != h) MEM16(ped + 0xA8) = (uint16_t)target, h = target;
            }
        }
        steer(0);
        throttle(fwd, back);
        hold(C_FIRE, firing);
        hold(C_JUMP, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_SOUTH)));
        hold(C_ENTER, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_NORTH)));
        hold(C_SPECIAL, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_EAST)));
        if (!joyride_cfg.combat_hud && joyride_net_driveby() >= 0) hold(C_PREV, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)));
        if (joyride_net_driveby() >= 0) hold(C_NEXT, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)));
        else hold(C_NEXT, 0);
        return;
    }

    int moving = lm > 0.3f, aiming = rm > 0.4f;
    if (aiming) g_aim_x = p->rx, g_aim_y = p->ry, g_aim_set = 1;
    else if (moving) g_aim_x = p->lx, g_aim_y = p->ly, g_aim_set = 1;

    /* the turn is instant: the ped faces the stick's direction this step
     * (its heading written, the game's turning left alone) */
    int diff = 0, s = 0;
    int snap_hold = !aiming && ((p->lt > 0.35f) || !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_WEST)));
    int entering_car = !moving && !aiming && !snap_hold && (MEM32(ped + 0x70u) == 7u);
    if (!joyride_wheel_open() && !entering_car) {
        if (g_aim_set) {
            float ang = atan2f(g_aim_x, g_aim_y);
            if (aiming) ang = joyride_lockon_gta1(id, (int32_t)MEM32(ped + 0x90), (int32_t)MEM32(ped + 0x94), ang, 0);
            else if (snap_hold) ang = joyride_lockon_gta1(id, (int32_t)MEM32(ped + 0x90), (int32_t)MEM32(ped + 0x94), ang, 1);
            int target = (int)lrintf(ang * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
            if (target != h) MEM16(ped + 0xA8) = (uint16_t)target, h = target;
        } else if (snap_hold) {
            float ang = (float)h * 2.0f * (float)M_PI / 1024.0f;
            ang = joyride_lockon_gta1(id, (int32_t)MEM32(ped + 0x90), (int32_t)MEM32(ped + 0x94), ang, 1);
            int target = (int)lrintf(ang * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
            if (target != h) MEM16(ped + 0xA8) = (uint16_t)target, h = target;
        }
    }
    steer(0);

    int fwd = 0, back = 0;
    if (moving) {
        float a = (float)h * 2.0f * (float)M_PI / 1024.0f;
        float dot = (sinf(a) * p->lx + cosf(a) * p->ly) / lm;   /* facing . stick */
        if (!aiming || dot > 0.35f) fwd = 3;
        else if (dot < -0.35f) back = 3;                        /* aiming away: walk backwards */
    }
    throttle(fwd, back);
    static int log = -1;
    if (log < 0) log = getenv("JOYRIDE_PAD_LOG") != NULL;
    if (log) {
        fprintf(stderr, "[pad] heading %d target-diff %d steer %d fwd %d back %d pos %d,%d\n", h, diff, s, fwd, back,
                (int32_t)MEM32(ped + 0x90) >> 16, (int32_t)MEM32(ped + 0x94) >> 16);
    }

    hold(C_FIRE, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_WEST)));
    hold(C_JUMP, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_SOUTH)));
    hold(C_ENTER, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_NORTH)));
    hold(C_SPECIAL, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_EAST)));
    if (!joyride_cfg.combat_hud && joyride_net_driveby() >= 0) hold(C_PREV, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)));
    if (joyride_net_driveby() >= 0) hold(C_NEXT, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)));
    else hold(C_NEXT, 0);
}

/* The tank's turret (car model 0x25; the only car with one in this
 * exe): its angle is car +0xF0, relative to the car's heading (+0x268,
 * same convention as a ped's). The game turns it 32 units a step while
 * Special is held and the steering is pushed (0x40A418: left raises it),
 * and does not steer the tank meanwhile. joyride aims it with the right
 * stick through that same input, so the game's state is only changed by
 * the game: while the turret is more than 16 units off where the stick
 * points, it holds Special and steers towards it; then the left stick
 * steers again. Returns 1 while it is turning the turret. */
static int turret(const pad_t *p, uint32_t car) {
    if (MEM16(car + 0x22) != 0x25 || hypotf(p->rx, p->ry) < 0.4f) return 0;
    int target;
    if (joyride_view3d_active()) {
        float cy = 0.0f;
        if (!joyride_view3d_yaw(&cy)) return 0;
        target = (int)lrintf(cy * 1024.0f / (2.0f * (float)M_PI));
    } else {
        target = (int)lrintf(atan2f(p->rx, p->ry) * 1024.0f / (2.0f * (float)M_PI));
    }
    int want = (target - (int)MEM16(car + 0x268)) & 0x3FF;
    int diff = ((want - (int)(MEM16(car + 0xF0) & 0x3FF) + 512) & 0x3FF) - 512;
    if (diff > -16 && diff < 16) return 0;
    hold(C_SPECIAL, 1);
    steer(diff > 0 ? -7 : 7);
    return 1;
}

static int valid_va(uint32_t va) { return va >= 0x10000u && va < 0x7F000000u; }

/* how far the triggers are pressed, for the car being driven (0: none) */
static float g_share_fwd = 1, g_share_back = 1;
static uint32_t g_share_car;

/* Modern handling state (single-player GTA 1 / London; bypassed in classic or online) */
enum { L2_IDLE = 0, L2_BRAKING = 1, L2_HOLD_STOP = 2, L2_REVERSE = 3 };
static uint32_t g_mod_car;                 /* car driven by pad in modern handling mode */
static float    g_mod_want_rel;            /* desired front wheel offset (rad) from pad */
static int      g_mod_pad_steer;           /* 1 if pad stick or steer_assist supplies steering */
static float    g_mod_brake;               /* 0..1 active 4-wheel straight-line brake damping */
static int      g_mod_hold_stop;           /* 1 during 220ms full-stop hold before reverse */
static int      g_mod_handbrake;           /* Cross held */
static int      g_l2_state;
static uint32_t g_l2_car;
static uint64_t g_l2_hold_until;
static int      g_uturn_sign;              /* +-1 latch preventing +-pi U-turn chatter */
static uint32_t g_wheel_car = 0xFFFFFFFFu;
static float    g_wheel_rel;

static float wrap_pi(float a) {
    while (a > (float)M_PI) a -= 2.0f * (float)M_PI;
    while (a <= -(float)M_PI) a += 2.0f * (float)M_PI;
    return a;
}

static float car_straight_rad(uint32_t car) {
    float bx = *(float *)hle_ptr(car + 0x190u);
    float by = *(float *)hle_ptr(car + 0x194u);
    float body_rad = (bx == 0.0f && by == 0.0f)
        ? -(float)(int16_t)MEM16(car + 0x268u) * (2.0f * (float)M_PI / 1024.0f)
        : *(float *)hle_ptr(car + 0x198u);
    return body_rad + (float)M_PI_2;
}

/* Spliced at 0x40A418, in each car's controls (0x40A2E0, the car at
 * `car`): its engine force for this step, +0x188, is set; positive pushes
 * forward. The player's car, driven with the modern scheme, gets the share
 * its trigger asks for, plus optional modern analog steering, full-time
 * wheel self-centering, L2 smart brake-then-reverse, and traction/spin
 * stabilization when joyride_cfg.handling is enabled in single-player. */
void joyride_pad_throttle(uint32_t car) {
    joyride_debug_tank_fire(car);                           /* debug.c: the swap's tank */
    joyride_driveby(car);                                   /* driveby.c: London 1961's */
    float *force = (float *)hle_ptr(car + 0x188u);
    if (car == g_share_car) {
        float k = *force > 0 ? g_share_fwd : g_share_back;
        if (k > 0 && k < 1) *force *= k;
    }

    uint32_t pl_idx = MEM32(0x74F83Cu) & 3u;
    uint32_t rec = 0x74F160u + pl_idx * 444u;
    int is_local_car = joyride_cfg.handling && (joyride_net_driveby() < 0) &&
                       (MEM32(rec + 0xA4u) == 0u) &&
                       ((MEM32(rec + 0xA8u) & 0xFFFFu) < 400u) &&
                       (car == 0x4BE248u + (MEM32(rec + 0xA8u) & 0xFFFFu) * 688u) &&
                       (MEM16(car + 0x4u) == 1u);
    if (!is_local_car) return;

    float straight = car_straight_rad(car);
    float hx = cosf(straight), hy = sinf(straight);
    float nx = -hy, ny = hx;
    float *p_wheel = (float *)hle_ptr(car + 0x18Cu);
    float *p_vx    = (float *)hle_ptr(car + 0x19Cu);
    float *p_vy    = (float *)hle_ptr(car + 0x1A0u);
    float *p_omega = (float *)hle_ptr(car + 0x1A4u);
    int airborne = (MEM16(car + 0x110u) != 0);
    int handbrake = (MEM8(car + 0x146u) != 0) || (car == g_mod_car && g_mod_handbrake);
    int tank_turret = (MEM16(car + 0x22u) == 0x25u) && (MEM8(car + 0x145u) != 0 || g_held[C_SPECIAL]);

    /* A. True proportional analog steering & full-time wheel self-centering */
    if (!airborne && !tank_turret) {
        if (g_wheel_car != car) {
            g_wheel_car = car;
            g_wheel_rel = 0.0f;
            *p_wheel = straight;
        }
        float v_mag = hypotf(*p_vx, *p_vy);
        float speed_t = (v_mag <= 3.0f) ? 0.0f : (v_mag >= 22.0f ? 1.0f : (v_mag - 3.0f) / 19.0f);
        float eff_lock = handbrake ? 0.85f : (0.85f * (1.0f - 0.46f * speed_t));
        uint32_t info = MEM32(car + 0x2ACu);
        int raw_deg = valid_va(info) ? (int)(int16_t)MEM16(info + 0x98u) : 8;
        double native_step = (double)raw_deg * 0.017453292519944444;
        int deg_rate = raw_deg < 5 ? 5 : (raw_deg > 16 ? 16 : raw_deg);
        float base_slew = (float)deg_rate * ((float)M_PI / 180.0f);
        int cur_s = (int)(int8_t)MEM8(rec + 0x17Cu);
        if (g_steer == 0 && cur_s != 0 && !(car == g_mod_car && g_mod_pad_steer)) {
            /* Keyboard arrow steering: 0x40A535 will add +-native_step right after us */
            float step = (float)((cur_s < 0) ? -native_step : native_step);
            float pre = g_wheel_rel;
            if (pre + step >  eff_lock) pre =  eff_lock - step;
            if (pre + step < -eff_lock) pre = -eff_lock - step;
            *p_wheel = straight + pre;
            g_wheel_rel = pre + step;
            if (g_wheel_rel >  eff_lock) g_wheel_rel =  eff_lock;
            if (g_wheel_rel < -eff_lock) g_wheel_rel = -eff_lock;
        } else {
            float want_rel = (car == g_mod_car && g_mod_pad_steer) ? g_mod_want_rel : 0.0f;
            float slew = (want_rel == 0.0f || (g_wheel_rel * want_rel < 0.0f))
                ? fmaxf(base_slew * 1.45f, 0.15f)
                : base_slew * (joyride_cfg.steer_mode ? 1.65f : 1.35f);
            float d = want_rel - g_wheel_rel;
            if (fabsf(d) <= slew) g_wheel_rel = want_rel;
            else g_wheel_rel += copysignf(slew, d);
            if (fabsf(g_wheel_rel) < 0.001f && want_rel == 0.0f) g_wheel_rel = 0.0f;
            if (g_wheel_rel < -eff_lock) g_wheel_rel = -eff_lock;
            if (g_wheel_rel >  eff_lock) g_wheel_rel =  eff_lock;
            /* Pre-compensate for 0x40A535 which adds +-native_step when cur_s != 0 */
            double out_wheel = (double)straight + (double)g_wheel_rel;
            if (cur_s < 0) out_wheel += native_step;
            else if (cur_s > 0) out_wheel -= native_step;
            *p_wheel = (float)out_wheel;
        }
    }

    if (airborne) return;

    /* B. Modern L2 progressive 4-wheel straight-line braking & full-stop hold */
    if (car == g_mod_car && g_mod_brake > 0.0f) {
        *force = 0.0f;
        float vx = *p_vx, vy = *p_vy;
        float vm = hypotf(vx, vy);
        if (g_mod_hold_stop && vm < 0.55f) {
            *p_vx = 0.0f;
            *p_vy = 0.0f;
            *p_omega = 0.0f;
        } else if (vm > 0.001f) {
            float decel = 0.55f + 0.95f * g_mod_brake;
            float vm_new = vm * (1.0f - 0.14f * g_mod_brake) - decel;
            if (vm_new <= 0.05f) {
                *p_vx = 0.0f;
                *p_vy = 0.0f;
                if (!handbrake) *p_omega *= 0.4f;
            } else {
                float s = vm_new / vm;
                *p_vx = vx * s;
                *p_vy = vy * s;
                if (!handbrake) *p_omega *= (1.0f - 0.25f * g_mod_brake);
            }
        }
    }

    /* C. Collision spinout damping, arcade lateral grip & low-end launch pull */
    if (MEM8(car + 0x240u) == 2u) {
        float com_x = *(float *)hle_ptr(car + 0x190u);
        float com_y = *(float *)hle_ptr(car + 0x194u);
        if (com_x != 0.0f || com_y != 0.0f) {
            float *pt_x = (float *)hle_ptr(car + 0x238u);
            float *pt_y = (float *)hle_ptr(car + 0x23Cu);
            *pt_x = com_x + (*pt_x - com_x) * 0.55f;
            *pt_y = com_y + (*pt_y - com_y) * 0.55f;
        }
    }
    *(float *)hle_ptr(car + 0x1D4u) *= 0.55f;

    if (!handbrake) {
        float om = *p_omega;
        if (fabsf(om) > 0.12f) om = copysignf(0.12f + (fabsf(om) - 0.12f) * 0.45f, om);
        if (om >  0.22f) om =  0.22f;
        if (om < -0.22f) om = -0.22f;
        if (fabsf(g_wheel_rel) < 0.03f && g_steer == 0 && (int8_t)MEM8(rec + 0x17Cu) == 0) om *= 0.80f;
        *p_omega = om;
    }

    {
        float vx = *p_vx, vy = *p_vy;
        float v_fwd = vx * hx + vy * hy;
        float v_lat = vx * nx + vy * ny;
        if (!handbrake && fabsf(v_lat) > 0.02f) {
            float lat_keep = (*force > 0.0f) ? 0.76f : 0.82f;
            float v_lat_new = v_lat * lat_keep;
            if (*force > 0.0f && v_fwd > 1.0f && fabsf(v_lat) < v_fwd)
                v_fwd = sqrtf(v_fwd * v_fwd + 0.30f * (v_lat * v_lat - v_lat_new * v_lat_new));
            *p_vx = v_fwd * hx + v_lat_new * nx;
            *p_vy = v_fwd * hy + v_lat_new * ny;
        }
    }

    {
        float v_fwd_now = (*p_vx) * hx + (*p_vy) * hy;
        if (*force > 0.0f && v_fwd_now >= -0.2f && v_fwd_now < 5.5f) {
            float vf_clamped = v_fwd_now > 0.0f ? v_fwd_now : 0.0f;
            *force *= (1.0f + 0.30f * (1.0f - vf_clamped / 5.5f));
        }
    }
}

/* Tunable steering auto-centering assist deadzone (2-4 deg) & derivative damping */
#define STEER_ASSIST_DEADZONE_DEG 3.0f
#define STEER_ASSIST_DEADZONE_RAD (STEER_ASSIST_DEADZONE_DEG * ((float)M_PI / 180.0f))
#define STEER_ASSIST_KD           0.38f

static void driving_modern(const pad_t *p, uint32_t rec) {
    static uint32_t prev_cid = 0xFFFFFFFFu;
    static float prev_cx, prev_cy;
    static int prev_car_h = -1;
    uint32_t cid = MEM32(rec + 0xA8) & 0xFFFFu;
    uint32_t car = 0x4BE248u + cid * 688u;
    float cx = (float)(int32_t)MEM32(car + 0x250u) / 65536.0f;
    float cy = (float)(int32_t)MEM32(car + 0x254u) / 65536.0f;
    float spd = (cid == prev_cid) ? hypotf(cx - prev_cx, cy - prev_cy) : 0.0f;
    if (spd > 200.0f) spd = 0.0f;
    prev_cid = cid, prev_cx = cx, prev_cy = cy;

    int aiming = turret(p, car);
    /* Progressive triggers: the game's throttle and brake are on or off
     * (0x40A39B only asks whether the level is nonzero), so joyride keeps
     * them on while a trigger is pressed at all, and scales the engine
     * force the game sets for the step by how far it is pressed
     * (joyride_pad_throttle). The cars have drag: half throttle gives half
     * the push and levels off at about half the top speed; half brake
     * slows half as hard. */
    float tf = dead(p->rt, 0.08f), tb = dead(p->lt, 0.08f);
    if (tf > 0.95f) tf = 1;
    if (tb > 0.95f) tb = 1;
    if (tf > 0) tb = 0;                                      /* both: accelerate wins */
    int handbrake = !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_SOUTH));
    int modern_phys = joyride_cfg.handling && (joyride_net_driveby() < 0);
    int fwd = 0, back = 0;

    if (modern_phys) {
        float straight = car_straight_rad(car);
        float hx = cosf(straight), hy = sinf(straight);
        float vx = *(float *)hle_ptr(car + 0x19Cu);
        float vy = *(float *)hle_ptr(car + 0x1A0u);
        float omega = *(float *)hle_ptr(car + 0x1A4u);
        float v_fwd = vx * hx + vy * hy;
        float v_mag = hypotf(vx, vy);

        /* L2 Smart Brake-Then-Reverse state machine */
        if (car != g_l2_car) { g_l2_car = car; g_l2_state = L2_IDLE; }
        if (tb <= 0.0f) {
            g_l2_state = L2_IDLE;
        } else {
            if (g_l2_state == L2_IDLE)
                g_l2_state = (v_fwd > 0.55f) ? L2_BRAKING : L2_REVERSE;
            if (g_l2_state == L2_BRAKING && v_fwd <= 0.35f) {
                g_l2_state = L2_HOLD_STOP;
                g_l2_hold_until = SDL_GetTicks() + 220u;
            }
            if (g_l2_state == L2_HOLD_STOP && SDL_GetTicks() >= g_l2_hold_until)
                g_l2_state = L2_REVERSE;
        }
        fwd = (tf > 0.0f) ? 3 : 0;
        back = (g_l2_state == L2_REVERSE && tb > 0.0f) ? 3 : 0;
        g_mod_brake = (g_l2_state == L2_BRAKING) ? tb : (g_l2_state == L2_HOLD_STOP ? 1.0f : 0.0f);
        g_mod_hold_stop = (g_l2_state == L2_HOLD_STOP);
        g_mod_handbrake = handbrake;

        /* Continuous proportional analog steering & smooth 360-deg PD point-and-drive */
        if (!aiming) {
            float speed_t = (v_mag <= 3.0f) ? 0.0f : (v_mag >= 22.0f ? 1.0f : (v_mag - 3.0f) / 19.0f);
            float eff_lock = handbrake ? 0.85f : (0.85f * (1.0f - 0.46f * speed_t));
            float want_rel = 0.0f;
            int pad_steer = 0;
            int rev_steer = (v_fwd < -0.40f) || (g_l2_state == L2_REVERSE && v_fwd <= 0.25f);

            if (joyride_cfg.steer_mode && !joyride_view3d_active()) {
                float sm = hypotf(p->lx, p->ly);
                float sm_eff = (sm <= 0.18f) ? 0.0f : (sm >= 1.0f ? 1.0f : (sm - 0.18f) / 0.82f);
                if (sm_eff > 0.0f) {
                    pad_steer = 1;
                    float stick_ang = atan2f(p->ly, p->lx);
                    float ref_ang = rev_steer ? wrap_pi(straight + (float)M_PI) : straight;
                    float err = wrap_pi(stick_ang - ref_ang);
                    if (fabsf(err) > 2.45f) {
                        if (g_uturn_sign == 0) g_uturn_sign = (err >= 0.0f) ? 1 : -1;
                        err = copysignf(fabsf(err), (float)g_uturn_sign);
                    } else if (fabsf(err) < 1.80f) {
                        g_uturn_sign = 0;
                    }
                    float raw_turn = rev_steer ? -err : err;
                    float yaw_rate = rev_steer ? -omega : omega;
                    float cmd = raw_turn * 1.15f - yaw_rate * 2.20f;
                    if (fabsf(raw_turn) < 0.012f && fabsf(yaw_rate) < 0.006f) cmd = 0.0f;
                    cmd *= (0.35f + 0.65f * sm_eff);
                    want_rel = cmd < -eff_lock ? -eff_lock : (cmd > eff_lock ? eff_lock : cmd);
                } else {
                    g_uturn_sign = 0;
                }
            } else {
                g_uturn_sign = 0;
                float sx = dead(p->lx, 0.09f);
                if (sx != 0.0f) {
                    pad_steer = 1;
                    float shaped = sx * (0.55f + 0.45f * sx * sx);
                    want_rel = shaped * eff_lock;
                }
            }

            if (joyride_cfg.steer_assist && !pad_steer && !rev_steer && !handbrake && (tf > 0.10f || v_fwd > 1.8f)) {
                float card_ang = roundf(straight / (float)M_PI_2) * (float)M_PI_2;
                float card_err = wrap_pi(card_ang - straight);
                float abs_err = fabsf(card_err);
                if (abs_err > STEER_ASSIST_DEADZONE_RAD && abs_err < 0.26f) {
                    /* Smooth proportional ramp outside 3 deg deadzone + strong kd yaw-rate damping */
                    float excess = copysignf(abs_err - STEER_ASSIST_DEADZONE_RAD, card_err);
                    float assist = excess * 0.44f - omega * (1.85f + STEER_ASSIST_KD * 2.0f);
                    /* Never push away from the target cardinal axis due to derivative kick */
                    if (assist * card_err < 0.0f && fabsf(omega) < 0.04f) assist = 0.0f;
                    if (assist < -0.10f) assist = -0.10f;
                    if (assist >  0.10f) assist =  0.10f;
                    want_rel = assist;
                    pad_steer = 1;
                }
            }
            int guard_s = 0;
            if (pad_steer || fabsf(g_wheel_rel) > 0.002f) {
                float ref = pad_steer ? want_rel : g_wheel_rel;
                guard_s = (ref < 0.0f) ? -1 : 1;
            }
            steer(guard_s);
            g_mod_car = car;
            g_mod_want_rel = want_rel;
            g_mod_pad_steer = pad_steer;
        }
    } else {
        int reversing = tb > 0.08f && tf <= 0.0f;
        if (!aiming) {
            int car_h = MEM16(car + 0x268u) & 0x3FF;
            int s = 0;
            if (joyride_cfg.steer_mode && !reversing && !joyride_view3d_active()) {
                float sm = hypotf(p->lx, p->ly);
                if (sm > 0.24f) {
                    int want = (int)lrintf(atan2f(p->lx, p->ly) * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
                    int diff = ((want - car_h + 512) & 0x3FF) - 512;
                    if (diff > 6 || diff < -6) {
                        s = (int)lrintf(-(float)diff / 16.0f);
                        if (s == 0) s = diff > 0 ? -1 : 1;
                        if (s < -7) s = -7;
                        if (s > 7) s = 7;
                    }
                }
            } else {
                s = (int)lrintf(dead(p->lx, 0.10f) * 7.0f);
            }
            /* Road-grid cardinal auto-centering assist (N/S/E/W: 0, 256, 512, 768)
             * with 3.16 deg deadzone (9/1024) and yaw-rate derivative damping. */
            int yaw_delta = (prev_car_h >= 0) ? (((car_h - prev_car_h + 512) & 0x3FF) - 512) : 0;
            prev_car_h = car_h;
            if (joyride_cfg.steer_assist && s == 0 && !reversing && !handbrake && (tf > 0.10f || spd > 3.0f)) {
                int rem = ((car_h + 128) & 0xFF) - 128;
                /* Derivative check: if already turning toward the cardinal axis fast enough, coast */
                int damped = rem + (int)lrintf((float)yaw_delta * (2.5f + STEER_ASSIST_KD * 4.0f));
                if (rem >= 9 && rem <= 40 && damped >= 5) s = damped > 20 ? 2 : 1;
                else if (rem <= -9 && rem >= -40 && damped <= -5) s = damped < -20 ? -2 : -1;
            }
            steer(s);
        }
        fwd = tf > 0 ? 3 : 0;
        back = tb > 0 ? 3 : 0;
    }

    g_share_fwd = tf, g_share_back = tb, g_share_car = car;
    throttle(fwd, back);
    static int log = -1;
    if (log < 0) log = getenv("JOYRIDE_PAD_LOG") != NULL;
    if (log) {
        float vx = *(float *)hle_ptr(car + 0x19Cu), vy = *(float *)hle_ptr(car + 0x1A0u);
        float st = car_straight_rad(car);
        float vf = vx * cosf(st) + vy * sinf(st);
        float wr = wrap_pi(*(float *)hle_ptr(car + 0x18Cu) - st);
        fprintf(stderr, "[pad] driving: steer %d fwd %d back %d model %d heading %d turret %d l2 %d vf %.2f wr %.3f want %.3f pos %.1f,%.1f\n",
                g_steer, g_fwd, g_back, MEM16(car + 0x22), MEM16(car + 0x268), MEM16(car + 0xF0),
                g_l2_state, vf, wr, g_mod_want_rel, cx, cy);
    }
    hold(C_FIRE, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_WEST)));
    hold(C_JUMP, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_SOUTH)));     /* handbrake */
    hold(C_ENTER, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_NORTH)));
    int horn_l3 = g_l3_long_hold && (p->buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) && !(p->buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK));
    if (!aiming) hold(C_SPECIAL, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_EAST)) || horn_l3);
    if (!joyride_cfg.combat_hud) hold(C_PREV, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)));    /* the weapon, for drive-bys */
    hold(C_NEXT, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)));
}

static void classic(const pad_t *p, int on_foot) {
    steer((int)lrintf(dead(p->lx, 0.10f) * 7.0f));
    float up = -p->ly > p->rt ? -p->ly : p->rt, down = p->ly > p->lt ? p->ly : p->lt;
    throttle(level(up), level(down));
    hold(C_FIRE, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_WEST)));
    hold(C_JUMP, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_SOUTH)));
    hold(C_ENTER, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_NORTH)));
    hold(C_SPECIAL, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_EAST)));
    if (!on_foot || joyride_net_driveby() >= 0) {
        if (!joyride_cfg.combat_hud) hold(C_PREV, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)));
        hold(C_NEXT, !!(p->buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)));
    } else {
        hold(C_PREV, 0);
        hold(C_NEXT, 0);
    }
}

/* Spliced at 0x433141: the action word at `word` (guest) is complete for
 * this step; add the pad's changes to it. */
static uint32_t g_play_ms;                 /* when the game last read the pad (in play) */

static pad_t g_last_pad;
void joyride_pad_state(float axes[6], uint32_t *buttons, float *share_f, float *share_b) {
    axes[0] = g_last_pad.lx, axes[1] = g_last_pad.ly, axes[2] = g_last_pad.rx, axes[3] = g_last_pad.ry;
    axes[4] = g_last_pad.lt, axes[5] = g_last_pad.rt;
    *buttons = g_last_pad.buttons, *share_f = g_share_fwd, *share_b = g_share_back;
}

int joyride_pad_in_play(void) {                           /* the game read its controls lately */
    return g_play_ms && (uint32_t)SDL_GetTicks() - g_play_ms < 300;
}

/* ---- DualShock 4 haptic rumble & reactive lightbar feedback -------------- */

static int has_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static void ds4_step_feedback(uint32_t rec, int in_car) {
    static uint8_t prev_ammo[5];
    static int ammo_init;
    static uint32_t prev_car_id = 0xFFFFFFFFu;
    static int32_t prev_cx, prev_cy, prev_speed;
    if (!g_pad || !joyride_cfg.rumble) {
        ammo_init = 0;
        prev_car_id = 0xFFFFFFFFu;
        return;
    }
    /* Weapon fire rumble via per-slot ammo consumption */
    uint8_t ammo[5];
    for (int w = 1; w <= 4; w++) ammo[w] = MEM8(rec + 0x13Fu + (uint32_t)w);
    if (ammo_init) {
        for (int w = 1; w <= 4; w++) {
            if (ammo[w] < prev_ammo[w]) {
                if (w == 1) ds4_rumble(14000, 30000, 55);         /* Pistol */
                else if (w == 2) ds4_rumble(18000, 38000, 45);    /* Machine gun */
                else if (w == 3) ds4_rumble(58000, 45000, 220);   /* Rocket launcher */
                else ds4_rumble(10000, 20000, 65);                /* Flamethrower */
            }
        }
    }
    for (int w = 1; w <= 4; w++) prev_ammo[w] = ammo[w];
    ammo_init = 1;

    /* Vehicle impact rumble via abrupt deceleration */
    if (in_car) {
        uint32_t cid = MEM32(rec + 0xA8u) & 0xFFFFu;
        if (cid >= 400u) {
            prev_car_id = 0xFFFFFFFFu;
            prev_speed = 0;
            return;
        }
        uint32_t car = 0x4BE248u + cid * 688u;
        int32_t cx = (int32_t)MEM32(car + 0x250) >> 14;
        int32_t cy = (int32_t)MEM32(car + 0x254) >> 14;
        if (cid == prev_car_id) {
            int32_t dx = cx - prev_cx, dy = cy - prev_cy;
            int32_t spd = (int32_t)hypotf((float)dx, (float)dy);
            int32_t drop = prev_speed - spd;
            if (drop > 12 && prev_speed > 16) {
                int mag = drop * 1800;
                if (mag < 24000) mag = 24000;
                if (mag > 62000) mag = 62000;
                ds4_rumble((uint16_t)mag, (uint16_t)(mag * 3 / 4), (uint32_t)(110 + (drop > 40 ? 80 : drop * 2)));
            }
            prev_speed = spd;
        } else {
            prev_car_id = cid;
            prev_speed = 0;
        }
        prev_cx = cx, prev_cy = cy;
    } else {
        prev_car_id = 0xFFFFFFFFu;
        prev_speed = 0;
    }
}

static void ds4_gta2_step_feedback(void) {
    static uint32_t prev_step;
    static int prev_slot = -1;
    static uint16_t prev_ammo;
    static int16_t prev_hp = -1;
    static int have_car_pos;
    static float prev_cx, prev_cy, prev_spd;
    if (!g_pad || !joyride_cfg.rumble) {
        prev_slot = -1; prev_hp = -1; have_car_pos = 0;
        return;
    }
    uint32_t step = MEM32(0x5E5BF8u);
    if (step == prev_step) return;
    prev_step = step;

    uint32_t game = MEM32(0x5EB4FCu);
    uint32_t pl_slot = valid_va(game) ? MEM32(game + 0x38u) : 0;
    uint32_t me = joyride_gta2_player();
    if (!valid_va(pl_slot) || !valid_va(me)) {
        prev_slot = -1; prev_hp = -1; have_car_pos = 0;
        return;
    }

    /* Weapon fire rumble via active weapon ammo drop */
    int16_t slot = (int16_t)MEM16(pl_slot + 0x788u);
    if (slot >= 0 && slot < 28) {
        uint32_t wep = MEM32(pl_slot + 0x718u + (uint32_t)slot * 4u);
        if (valid_va(wep)) {
            uint16_t raw = MEM16(wep);
            if (slot == prev_slot && raw < prev_ammo) {
                if (slot == 2 || slot == 4 || slot == 5 || slot == 9) ds4_rumble(54000, 44000, 190);
                else if (slot == 3 || slot == 6 || slot == 7 || slot == 8) ds4_rumble(32000, 38000, 85);
                else ds4_rumble(16000, 32000, 50);
            }
            prev_slot = slot;
            prev_ammo = raw;
        }
    } else {
        prev_slot = -1;
    }

    /* Health loss rumble */
    int16_t hp = (int16_t)MEM16(me + 0x216u);
    if (hp >= 0 && hp <= 200) {
        if (prev_hp > 0 && hp < prev_hp) {
            int dmg = prev_hp - hp;
            int mag = 26000 + dmg * 900;
            if (mag > 62000) mag = 62000;
            ds4_rumble((uint16_t)mag, (uint16_t)(mag * 3 / 4), (uint32_t)(100 + (dmg > 40 ? 100 : dmg * 2)));
        }
        prev_hp = hp;
    }

    /* Vehicle collision rumble via sudden deceleration */
    uint32_t ped = MEM32(me + 0x168u);
    uint32_t spr = valid_va(ped) ? MEM32(ped + 0x80u) : 0;
    int on_foot = valid_va(spr) && MEM32(spr + 8u) == ped;
    uint32_t cam = MEM32(0x5E3CC4u);
    if (!on_foot && valid_va(cam)) {
        float cx = (float)(int32_t)MEM32(cam + 0x98u) / 16384.0f;
        float cy = (float)(int32_t)MEM32(cam + 0x9Cu) / 16384.0f;
        if (have_car_pos) {
            float spd = hypotf(cx - prev_cx, cy - prev_cy);
            if (spd < 2.5f) {
                float drop = prev_spd - spd;
                if (prev_spd > 0.20f && drop > 0.13f) {
                    int mag = (int)(drop * 160000.0f);
                    if (mag < 26000) mag = 26000;
                    if (mag > 62000) mag = 62000;
                    ds4_rumble((uint16_t)mag, (uint16_t)(mag * 3 / 4), 145);
                }
                prev_spd = spd;
            }
        } else {
            prev_spd = 0.0f;
            have_car_pos = 1;
        }
        prev_cx = cx, prev_cy = cy;
    } else {
        have_car_pos = 0;
        prev_spd = 0.0f;
    }
}

static void ds4_update_lightbar(uint32_t now_ms, int in_play_now) {
    static uint32_t last_ms;
    if (!g_pad) return;
    if (!joyride_cfg.rumble) {
        ds4_set_led(24, 24, 32);
        return;
    }
    if (now_ms - last_ms < 50) return;
    last_ms = now_ms;
    if (!in_play_now || joyride_overlay_open()) {
        ds4_set_led(235, 155, 15);                         /* warm GTA neon amber */
        return;
    }
    if (joyride_game == 2) {
        uint32_t hud = MEM32(0x672F40u);
        if (valid_va(hud) && MEM8(hud + 0x2854u) != 0) {
            char banner[49];
            int bi = 0;
            for (; bi < 48; bi++) {
                uint16_t ch = MEM16(hud + 0x2854u + 0xCAu + (uint32_t)(bi * 2u));
                if (!ch) break;
                banner[bi] = (ch >= 0x20u && ch <= 0x7Eu) ? (char)ch : ' ';
            }
            banner[bi] = 0;
            if (has_ci(banner, "BUST")) {
                int phase = (now_ms / 105u) & 1u;
                ds4_set_led(phase ? 255 : 0, 0, phase ? 0 : 255);
                return;
            }
            if (has_ci(banner, "WAST") || has_ci(banner, "FAIL")) {
                uint8_t pulse = (uint8_t)(140 + (int)(115.0f * (0.5f + 0.5f * sinf((float)now_ms * 0.012f))));
                ds4_set_led(pulse, 8, 8);
                return;
            }
            if (has_ci(banner, "COMP") || has_ci(banner, "RESPECT")) {
                ds4_set_led(255, 205, 0);
                return;
            }
        }
        uint32_t game = MEM32(0x5EB4FCu);
        uint32_t pl_slot = valid_va(game) ? MEM32(game + 0x38u) : 0;
        uint8_t heads = valid_va(pl_slot) ? MEM8(pl_slot + 0x2Eu) : 0;
        if (heads > 0) {
            uint32_t period = heads >= 5 ? 75u : heads >= 3 ? 105u : 145u;
            int phase = (now_ms / period) & 1u;
            ds4_set_led(phase ? 255 : 0, 0, phase ? 0 : 255);
            return;
        }
        uint32_t me = joyride_gta2_player();
        uint32_t ped = valid_va(me) ? MEM32(me + 0x168u) : 0;
        uint32_t spr = valid_va(ped) ? MEM32(ped + 0x80u) : 0;
        int on_foot = valid_va(spr) && MEM32(spr + 8u) == ped;
        if (!on_foot) ds4_set_led(0, 150, 255);            /* driving: neon cyan-blue */
        else ds4_set_led(0, 210, 85);                      /* on foot: emerald green */
        return;
    }

    /* GTA 1 / London: Big HUD banner active */
    if (MEM8(0x785102u)) {
        char banner[65];
        memcpy(banner, hle_ptr(0x77EC80u), 64);
        banner[64] = 0;
        if (has_ci(banner, "BUST")) {
            int phase = (now_ms / 110u) & 1u;
            ds4_set_led(phase ? 255 : 0, 0, phase ? 0 : 255);
            return;
        }
        if (has_ci(banner, "WAST") || has_ci(banner, "FAIL")) {
            uint8_t pulse = (uint8_t)(140 + (int)(115.0f * (0.5f + 0.5f * sinf((float)now_ms * 0.012f))));
            ds4_set_led(pulse, 8, 8);
            return;
        }
        if (has_ci(banner, "COMP")) {
            ds4_set_led(255, 205, 0);
            return;
        }
    }
    uint32_t rec = 0x74F160u + (MEM32(0x74F83C) & 3u) * 444u;
    uint16_t wanted = MEM16(rec + 0x138u);
    if (wanted > 0) {                                      /* wanted level: red/blue police strobe */
        uint32_t period = wanted >= 3 ? 95u : 135u;
        int phase = (now_ms / period) & 1u;
        ds4_set_led(phase ? 255 : 0, 0, phase ? 0 : 255);
        return;
    }
    uint32_t pstate = MEM32(rec + 0xA4u);
    if (pstate == 0u || pstate == 1u) {
        uint32_t cid = MEM32(rec + 0xA8u) & 0xFFFFu;
        if (pstate == 0u && cid < 400u) {
            uint32_t car = 0x4BE248u + cid * 688u;
            if (MEM16(car + 0xEE) != 0) {                      /* police / ambulance / fire truck siren */
                int phase = (now_ms / 140u) & 1u;
                ds4_set_led(phase ? 255 : 0, 0, phase ? 0 : 255);
                return;
            }
        }
        ds4_set_led(0, 150, 255);                              /* driving / transit: Vice neon cyan-blue */
    } else if (pstate == 2u) {
        ds4_set_led(0, 210, 85);                               /* on foot: emerald green */
    } else {
        ds4_set_led(235, 155, 15);                             /* wasted / busted transition */
    }
}

void joyride_pad_shutdown(void) {
    if (g_pad) SDL_RumbleGamepad(g_pad, 0, 0, 0);
}

int joyride_pad_north_held(void) {
    return g_pad ? (SDL_GetGamepadButton(g_pad, SDL_GAMEPAD_BUTTON_NORTH) ? 1 : 0) : 0;
}

void joyride_pad_input(uint32_t word) {
    static uint32_t prev;
    static uint64_t r3_down_ms, l3_down_ms, share_down_ms, l1_down_ms, tri_down_ms, ddn_spray_ms;
    static int r3_fired, l3_combo, share_fired, l1_tap_steps, tri_enter_tap_steps, ddn_spray_fired;
    joyride_debug_step(word);                               /* debug.c's record */
    g_play_ms = SDL_GetTicks() ? (uint32_t)SDL_GetTicks() : 1;
    joyride_savegame_step();                                /* a level just started: its save (savegame.c) */
    joyride_gta1_cheats_apply(1);                           /* live cheats (debug.c), keyboard or pad */
    joyride_gta1_plus_pre_step(word);                       /* 5-heart buffer, breakable props (gta1_plus.c) */
    joyride_guidance_step();
    pad_t p;
    read_pad(&p);
    g_share_car = 0;                                        /* set again below while driving */
    g_mod_car = 0;
    g_mod_brake = 0.0f;
    g_mod_hold_stop = 0;
    g_mod_pad_steer = 0;
    g_mod_handbrake = 0;
    g_last_pad = p;
    if (!p.present) {
        joyride_gta1_plus_post_input(word);
        prev = 0; r3_down_ms = l3_down_ms = share_down_ms = 0; l3_combo = g_l3_long_hold = 0; return;
    }
    if (joyride_quit_asking()) {                            /* the game's "Ya want out?": A Enter, B Esc */
        uint32_t pr = p.buttons & ~prev, rl = prev & ~p.buttons;
        if (pr & BTN(SDL_GAMEPAD_BUTTON_SOUTH)) joyride_screen_key(SDL_SCANCODE_RETURN, 1);
        if (rl & BTN(SDL_GAMEPAD_BUTTON_SOUTH)) joyride_screen_key(SDL_SCANCODE_RETURN, 0);
        if (pr & BTN(SDL_GAMEPAD_BUTTON_EAST)) joyride_screen_key(SDL_SCANCODE_ESCAPE, 1);
        if (rl & BTN(SDL_GAMEPAD_BUTTON_EAST)) joyride_screen_key(SDL_SCANCODE_ESCAPE, 0);
        prev = p.buttons;
        return;
    }
    g_word = word;
    uint32_t rec = 0x74F160u + MEM32(0x74F83C) * 444u;
    uint32_t pstate = MEM32(rec + 0xA4u);
    int on_foot = (pstate == 2u);
    int in_car = (pstate == 0u);
    if (!in_car) { g_l2_state = L2_IDLE; g_uturn_sign = 0; }
    uint32_t pressed = p.buttons & ~prev;
    uint32_t released = prev & ~p.buttons;
    uint64_t now = SDL_GetTicks();

    /* Interactive full-screen City Map mode: block vehicle/fire inputs, route sticks/triggers to map */
    if (joyride_map_open()) {
        steer(0);
        throttle(0, 0);
        for (int c = 0; c < 10; c++) hold(c, 0);
        float px = fabsf(p.rx) > fabsf(p.lx) ? p.rx : p.lx;
        float py = fabsf(p.ry) > fabsf(p.ly) ? p.ry : p.ly;
        float pan_x = dead(px, 0.20f) * 0.032f;
        float pan_y = dead(py, 0.20f) * 0.032f;
        if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) pan_x -= 0.025f;
        if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) pan_x += 0.025f;
        float zdelta = (dead(p.rt, 0.08f) - dead(p.lt, 0.08f)) * 0.06f;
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
        r3_down_ms = l3_down_ms = share_down_ms = 0; l3_combo = g_l3_long_hold = 0;
        prev = p.buttons;
        return;
    }

    /* Diegetic 1997 Belt Pager Hub mode (R3 tap / F9) */
    if (joyride_pager_open()) {
        steer(0);
        throttle(0, 0);
        for (int c = 0; c < 10; c++) hold(c, 0);
        joyride_pager_pad(p.buttons, pressed, p.lx, p.ly);
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_TOUCHPAD)) {
            joyride_pager_close();
            joyride_map_toggle();
        }
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_START)) {
            joyride_pager_close();
            joyride_pause_toggle();
        }
        r3_down_ms = l3_down_ms = share_down_ms = tri_down_ms = 0; l3_combo = g_l3_long_hold = 0;
        prev = p.buttons;
        return;
    }

    /* L1 hold (>=180ms) = Radial Weapon Wheel; quick tap = previous weapon */
    if (joyride_cfg.combat_hud && joyride_controls_modern) {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) l1_down_ms = now;
        if ((p.buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) && l1_down_ms && now - l1_down_ms >= 180u) {
            float sx = hypotf(p.rx, p.ry) > 0.25f ? p.rx : p.lx;
            float sy = hypotf(p.rx, p.ry) > 0.25f ? p.ry : p.ly;
            joyride_wheel_update(1, sx, sy);
        }
        if (released & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) {
            if (joyride_wheel_open()) joyride_wheel_commit();
            else if (l1_down_ms) {
                if (on_foot && joyride_net_driveby() < 0) joyride_gta1_cycle_weapon(-1);
                else l1_tap_steps = 2;
            }
            l1_down_ms = 0;
        }
        if (l1_tap_steps > 0) { hold(C_PREV, 1); l1_tap_steps--; }
        else hold(C_PREV, 0);
    } else {
        joyride_wheel_update(0, 0.0f, 0.0f);
        l1_down_ms = 0; l1_tap_steps = 0;
        if (on_foot && joyride_net_driveby() < 0 && (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)))
            joyride_gta1_cycle_weapon(-1);
    }
    if (on_foot && joyride_net_driveby() < 0 && (pressed & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)))
        joyride_gta1_cycle_weapon(+1);

    ds4_step_feedback(rec, in_car);
    if ((pstate == 0u || pstate == 2u) && word && (MEM32(word) & 0x82u) == 0u) {
        int actual_fwd = ((int8_t)MEM8(rec + 0x17Du) > 0) ? (int)MEM8(rec + 0x179u) : 0;
        int actual_back = ((int8_t)MEM8(rec + 0x17Du) < 0) ? (int)MEM8(rec + 0x179u) : 0;
        if (g_fwd > 0 && actual_fwd != g_fwd && MEM8(0x5135F0u) == 0u) {
            g_fwd = 0;
            MEM8(0x5134D9u) = 0;
        }
        if (g_back > 0 && actual_back != g_back && MEM8(0x5134D9u) == 0u) {
            g_back = 0;
            MEM8(0x5135F0u) = 0;
        }
    }
    /* L3 tap (<400ms, without R3) = cycle 3D Perspective (Classic / 3rd-Person / 1st-Person);
     * L3 hold (>=400ms, without R3) in car = horn; L3+R3 stays F1 Settings. */
    if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) {
        l3_combo = 1;
        g_l3_long_hold = 0;
    }
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) {
        l3_down_ms = now;
        l3_combo = !!(p.buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK));
        g_l3_long_hold = 0;
    }
    if ((p.buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) && l3_down_ms && !l3_combo && now - l3_down_ms >= 400u) {
        g_l3_long_hold = 1;
    }
    if (released & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) {
        if (l3_down_ms && !l3_combo && now - l3_down_ms < 400u) {
            joyride_view3d_cycle();
            ds4_rumble(8000, 14000, 35);
        }
        l3_down_ms = 0; l3_combo = 0; g_l3_long_hold = 0;
    }

    /* Right stick drives smooth 3D camera orbit / look when 3D view is active */
    if (joyride_view3d_active() && !joyride_wheel_open() && pstate <= 2u) {
        float rx_l = dead(p.rx, 0.12f);
        float ry_l = dead(p.ry, 0.12f);
        if (rx_l != 0.0f || ry_l != 0.0f)
            joyride_view3d_look(-rx_l * 0.075f, -ry_l * 0.055f, 0);
    }

    if (pstate > 2u) {
        steer(0);
        throttle(0, 0);
        for (int c = 0; c < 10; c++) hold(c, 0);
    } else if (!joyride_controls_modern || pstate == 1u) {
        classic(&p, on_foot);
    } else if (on_foot) {
        on_foot_modern(&p, rec);
    } else {
        driving_modern(&p, rec);
    }

    /* Options + R1 = Quick-Save; plain Options = Pause menu */
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_START)) {
        if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
            joyride_quicksave_trigger();
            ds4_rumble(12000, 18000, 60);
        } else {
            joyride_pause_toggle();
        }
    }
    /* DS4 Touchpad = instant City Map toggle */
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_TOUCHPAD)) joyride_map_toggle();
    /* Share tap (<500ms) = City Map toggle; Share hold (>=500ms) = Quick-Save */
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_BACK)) { share_down_ms = now; share_fired = 0; }
    if ((p.buttons & BTN(SDL_GAMEPAD_BUTTON_BACK)) && share_down_ms && !share_fired && now - share_down_ms >= 500u) {
        share_fired = 1;
        joyride_quicksave_trigger();
        ds4_rumble(12000, 18000, 60);
    }
    if (released & BTN(SDL_GAMEPAD_BUTTON_BACK)) {
        if (share_down_ms && !share_fired) joyride_map_toggle();
        share_down_ms = 0; share_fired = 0;
    }
    /* While the post-fail Taxi Retry banner is active, Triangle hold is polled
     * continuously inside guidance.c (0.90s hold with radial progress ring).
     * Suppress C_ENTER while holding Triangle so the player is not ejected
     * from their car mid-hold; a quick tap (<220ms) still enters/exits cars. */
    if (joyride_retry_prompt_active()) {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_NORTH)) tri_down_ms = now;
        if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_NORTH)) hold(C_ENTER, 0);
        if (released & BTN(SDL_GAMEPAD_BUTTON_NORTH)) {
            if (tri_down_ms && now - tri_down_ms < 220u) tri_enter_tap_steps = 2;
            tri_down_ms = 0;
        }
    } else {
        tri_down_ms = 0;
    }
    if (tri_enter_tap_steps > 0) {
        hold(C_ENTER, 1);
        tri_enter_tap_steps--;
    }

    /* R3 tap (<400ms, without L3) = 1997 Belt Pager Hub; R3 hold (>=400ms) = reset zoom */
    if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK)) {
        r3_down_ms = 0; r3_fired = 1;       /* L3+R3 belongs to F1 settings */
    } else {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) { r3_down_ms = now; r3_fired = 0; }
        if ((p.buttons & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) && r3_down_ms && !r3_fired && now - r3_down_ms >= 400u) {
            r3_fired = 1;
            joyride_camera_zoom_reset();
            if (joyride_view3d_active()) joyride_view3d_look(0.0f, 0.0f, 1);
            ds4_rumble(10000, 16000, 45);
        }
        if (released & BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK)) {
            if (r3_down_ms && !r3_fired) {
                if (joyride_brief_dismiss()) ds4_rumble(6000, 10000, 25);
                else joyride_pager_toggle();
            }
            r3_down_ms = 0; r3_fired = 0;
        }
    }
    /* d-pad up / down: zoom the game in / out (display.c); holding D-Pad Down
     * while driving a damaged car (>= 65% dmg) routes GPS to nearest Pay 'n' Spray */
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_UP)) joyride_camera_zoom(+1);
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) {
        ddn_spray_ms = now;
        ddn_spray_fired = 0;
    }
    if ((p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) && in_car && ddn_spray_ms && !ddn_spray_fired &&
        now - ddn_spray_ms >= 420u) {
        uint32_t cid = MEM32(rec + 0xA8u) & 0xFFFFu;
        int dmg = (cid < 400u) ? (int)(int16_t)MEM16(0x4BE248u + cid * 688u + 0xFCu) : 0;
        if (dmg >= 65) {
            ddn_spray_fired = 1;
            joyride_guidance_route_nearest_spray();
        }
    }
    if (released & BTN(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) {
        if (ddn_spray_ms && !ddn_spray_fired) joyride_camera_zoom(-1);
        ddn_spray_ms = 0;
        ddn_spray_fired = 0;
    }
    /* d-pad left / right in a car: the radio station */
    if (in_car && (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_LEFT))) joyride_radio_step(-1);
    if (in_car && (pressed & BTN(SDL_GAMEPAD_BUTTON_DPAD_RIGHT))) joyride_radio_step(1);
    /* L4 / L5 (the left back buttons): debugging (debug.c): a report; all weapons and the next vehicle */
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_PADDLE1)) joyride_debug_report();
    if (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_PADDLE2)) joyride_debug_give();
    joyride_gta1_plus_post_input(word);
    prev = p.buttons;
}

/* ---- outside play: menus and the settings overlay ----------------------------
 * Called at every window pump. L3+R3 opens or closes the settings (F1)
 * anywhere. While the game is not reading the pad (its menus, or the
 * settings overlay holding the game), the pad drives them as a keyboard
 * does: d-pad or left stick are the arrow keys (repeating while held, as
 * a key does), A is Enter, B is Esc (back), Start is Enter. */
void joyride_pad_poll(void) {
    static uint32_t prev, next_ms;
    static int held_dir = -1, was_ovl_open = 0;
    if (joyride_game == 1 && !joyride_pad_in_play()) joyride_gta1_cheats_apply(0);
    pad_t p;
    read_pad(&p);
    if (!p.present) { prev = 0; g_btn_downs = 0; held_dir = -1; was_ovl_open = joyride_overlay_open(); return; }
    uint32_t now = (uint32_t)SDL_GetTicks();
    uint32_t latched = g_btn_downs;
    g_btn_downs = 0;
    uint32_t pressed = (p.buttons & ~prev) | latched;
    const uint32_t l3r3 = BTN(SDL_GAMEPAD_BUTTON_LEFT_STICK) | BTN(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    if (((p.buttons & l3r3) == l3r3 && (pressed & l3r3)) || (pressed & BTN(SDL_GAMEPAD_BUTTON_GUIDE))) {
        if (joyride_osk_open()) joyride_osk_close();
        joyride_screen_key(SDL_SCANCODE_F1, 1);
        joyride_screen_key(SDL_SCANCODE_F1, 0);
        prev = p.buttons;
        held_dir = -1;
        was_ovl_open = joyride_overlay_open();
        return;
    }
    int ovl_open = joyride_overlay_open();
    if (ovl_open && !was_ovl_open) {
        /* Swallow the opening button press (e.g. Options) so it never double-fires into Continue */
        prev = p.buttons;
        held_dir = -1;
        was_ovl_open = 1;
        return;
    }
    was_ovl_open = ovl_open;
    int in_play_now = !ovl_open &&
                      (joyride_game == 2 ? joyride_gta2_in_play() : (g_play_ms && now - g_play_ms <= 300));
    ds4_update_lightbar(now, in_play_now);
    if (in_play_now && joyride_osk_open()) joyride_osk_close();
    if (joyride_game == 2) {                                 /* GTA2: in play, its controls (pad_gta2.c) */
        if (in_play_now) {
            ds4_gta2_step_feedback();
            float ax[6] = { p.lx, p.ly, p.rx, p.ry, p.lt, p.rt };
            joyride_gta2_pad(ax, p.buttons, pressed);
            prev = p.buttons; held_dir = -1;
            return;
        }
        joyride_gta2_pad_release();
    }
    int menus = !in_play_now;
    if (!menus) { prev = p.buttons; held_dir = -1; return; }

    static const SDL_Scancode arrow[4] = { SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT };
    static const int dpad_btn[4] = {
        SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
        SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT
    };
    int in_frontend = !ovl_open && !joyride_movie_playing() &&
                      !(joyride_game == 2 && joyride_gta2_prompt()) && !joyride_quit_asking();
    if (in_frontend && joyride_osk_open()) {
        if (held_dir >= 0) joyride_screen_key(arrow[held_dir], 0), held_dir = -1;
        joyride_osk_pad(p.buttons, pressed, p.lx, p.ly);
        prev = p.buttons;
        return;
    }
    if (in_frontend) {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_NORTH)) {       /* Triangle: toggle On-Screen Keyboard */
            if (held_dir >= 0) joyride_screen_key(arrow[held_dir], 0), held_dir = -1;
            joyride_osk_toggle();
            prev = p.buttons;
            return;
        }
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_WEST)) {        /* Square: quick Backspace in name entry */
            joyride_osk_backspace();
        }
    }
    /* Catch feather-quick D-pad taps that went down and up between polls */
    for (int d = 0; d < 4; d++) {
        uint32_t bit = BTN(dpad_btn[d]);
        if ((latched & bit) && !(p.buttons & bit)) {
            joyride_screen_key(arrow[d], 1);
            joyride_screen_key(arrow[d], 0);
        }
    }
    int dir = -1;
    if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_UP)) dir = 0;
    else if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) dir = 1;
    else if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) dir = 2;
    else if (p.buttons & BTN(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) dir = 3;
    else if (hypotf(p.lx, p.ly) > 0.55f) dir = fabsf(p.ly) >= fabsf(p.lx) ? (p.ly < 0 ? 0 : 1) : (p.lx < 0 ? 2 : 3);
    if (dir != held_dir) {
        if (held_dir >= 0) joyride_screen_key(arrow[held_dir], 0);
        if (dir >= 0) joyride_screen_key(arrow[dir], 1), next_ms = now + 210;   /* snappy 210 ms initial repeat */
        held_dir = dir;
    } else if (dir >= 0 && (int32_t)(now - next_ms) >= 0) {
        joyride_screen_key(arrow[dir], 1);                                      /* 75 ms repeat rate */
        next_ms = now + 75;
    }
    uint32_t released = prev & ~p.buttons;
    if (joyride_pause_open() && (pressed & BTN(SDL_GAMEPAD_BUTTON_START))) {
        /* Options while Paused cleanly unpauses (instead of firing RETURN on End level / Exit) */
        joyride_screen_key(SDL_SCANCODE_F6, 1);
        joyride_screen_key(SDL_SCANCODE_F6, 0);
        prev = p.buttons;
        return;
    }
    if (joyride_game == 2 && joyride_gta2_prompt() && (pressed & BTN(SDL_GAMEPAD_BUTTON_START))) {
        joyride_screen_key(SDL_SCANCODE_ESCAPE, 1);          /* GTA2's quit prompt: Start plays on, as Esc */
        joyride_screen_key(SDL_SCANCODE_ESCAPE, 0);
        prev = p.buttons;
        return;
    }
    if (ovl_open) {
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) {
            joyride_screen_key(SDL_SCANCODE_LEFTBRACKET, 1);
            joyride_screen_key(SDL_SCANCODE_LEFTBRACKET, 0);
        }
        if (pressed & BTN(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) {
            joyride_screen_key(SDL_SCANCODE_RIGHTBRACKET, 1);
            joyride_screen_key(SDL_SCANCODE_RIGHTBRACKET, 0);
        }
    }
    static const struct { int button; SDL_Scancode key; } k_keys[] = {
        { SDL_GAMEPAD_BUTTON_SOUTH, SDL_SCANCODE_RETURN },                   /* Cross: accept */
        { SDL_GAMEPAD_BUTTON_START, SDL_SCANCODE_RETURN },
        { SDL_GAMEPAD_BUTTON_EAST, SDL_SCANCODE_ESCAPE },                    /* Circle: back */
    };
    for (size_t i = 0; i < sizeof k_keys / sizeof *k_keys; i++) {
        uint32_t bit = BTN(k_keys[i].button);
        if (pressed & bit) {
            joyride_screen_key(k_keys[i].key, 1);
            if (!(p.buttons & bit)) joyride_screen_key(k_keys[i].key, 0);
        }
        if (released & bit) joyride_screen_key(k_keys[i].key, 0);
    }
    prev = p.buttons;
}
