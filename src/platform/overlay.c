/*
 * joyride - the in-game settings overlay, and the settings file.
 *
 * F1 (or L3+R3 on a controller) opens it over the game; in play the game
 * pauses while it is open (joyride_safe_point holds the game at its frame
 * limiter, 0x47DC80, and keeps the window showing). Up and Down pick a
 * setting, Left and Right change it, Enter applies a new screen size, F1
 * or Esc closes. On a controller (src/platform/pad.c turns it into those
 * keys): d-pad or left stick, A accepts, B goes back.
 *
 * Settings: the screen size in play (the game's own 1024x768, or any size
 * joyride's DirectDraw offers, widescreen included; src/hle/display.c),
 * texture filtering (src/hle/texfilter.c), smooth motion (frames between
 * the game's steps, src/hle/smooth.c), the presenter's scaling and
 * fullscreen, V-Sync; for GTA2 its frame rate (frames between its steps,
 * gta2_hooks.c), language and the cheats it has as debug flags (gta2.c).
 * They are kept in joyride.cfg next to the overlay directory,
 * one `key=value` a line; JOYRIDE_RES, JOYRIDE_FILTER, JOYRIDE_SMOOTH and
 * JOYRIDE_SCALE override the file for one run without changing it.
 *
 * Drawn on the CPU into the converted frame, with SDL's built-in 8x8 debug
 * font through a software renderer, scaled to the frame's height.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

/* the defaults: the desktop's size (set on loading), bilinear textures,
 * sharp scaling, fullscreen, smooth motion, the GPU renderer, the modern
 * controller, the HUD's size by the screen's, drive-bys as the game has
 * them, failed missions retried, V-Sync on, GTA2 in English, no cheats,
 * GTA2 at its own 30 frames a second */
joyride_settings joyride_cfg = {
    .res_w = 0, .res_h = 0,
    .res_mode = JOYRIDE_RES_AUTO,
    .fov = 4,
#ifdef __APPLE__
    .filter = JOYRIDE_FILTER_XBR,
#else
    .filter = JOYRIDE_FILTER_BILINEAR,
#endif
    .scaling = 0,
    .fullscreen = 1,
    .smooth = 1,
    .hwrender = 1,
    .controls_modern = 1,
    .hud = 0,
    .driveby = 0,
    .retry = 1,
    .timer_2x = 1,
    .vsync = 1,
    .language = 'e',
    .cheats = 0,
    .fps = 30,
#ifdef __APPLE__
    .crt = JOYRIDE_CRT_TRINITRON,
#else
    .crt = JOYRIDE_CRT_OFF,
#endif
    .voodoo = 0,
    .lighting = JOYRIDE_LIGHT_DAY,
    .day_night_mins = 20,
    .airplay = 0,
    .rumble = 1,
    .gta1_cheats = 0,
    .radar = 1,
    .guidance = 1,
    .autozoom = JOYRIDE_AUTOZOOM_STEADY,
    .aimassist = 2,
    .mods = 1,
    .pitch = 2,
    .lookahead = 1,
    .steer_mode = 1,
    .steer_assist = 1,
    .handling = 1,
    .takedowns = 1,
    .audio_cues = 1,
    .combat_hud = 1,
    .forgiving = 1,
    .tame_alarms = 1,
    .hearts = 1,
    .smash_props = 1,
    .trams = 1,
    .view3d = JOYRIDE_VIEW_CLASSIC,
    .debug_render = 0,
};
static char g_path[4096];

/* ---- CRT / filter / radar presets & OSD toast notifications -------------- */

static const char *const k_crt_keys[JOYRIDE_CRT_COUNT]   = { "off", "scanlines", "trinitron", "crt" };
static const char *const k_crt_labels[JOYRIDE_CRT_COUNT] = { "off", "scanlines", "Trinitron", "arcade CRT (curved)" };

const char *joyride_crt_key(int mode) {
    return (mode >= 0 && mode < JOYRIDE_CRT_COUNT) ? k_crt_keys[mode] : "off";
}
const char *joyride_crt_label(int mode) {
    return (mode >= 0 && mode < JOYRIDE_CRT_COUNT) ? k_crt_labels[mode] : "off";
}
static int parse_crt(const char *val, int *migrated_voodoo) {
    if (!val || !*val) return JOYRIDE_CRT_OFF;
    if (!strcmp(val, "voodoo") || !strcmp(val, "3dfx") || !strcmp(val, "3dfx-voodoo") || !strcmp(val, "4")) {
        if (migrated_voodoo) *migrated_voodoo = 1;
        return JOYRIDE_CRT_OFF;
    }
    for (int i = 0; i < JOYRIDE_CRT_COUNT; i++)
        if (!strcmp(val, k_crt_keys[i])) return i;
    if (!strcmp(val, "arcade") || !strcmp(val, "arcade-crt")) return JOYRIDE_CRT_ARCADE;
    int n = atoi(val);
    return (n >= 0 && n < JOYRIDE_CRT_COUNT) ? n : JOYRIDE_CRT_OFF;
}

static const char *const k_filter_keys[JOYRIDE_FILTER_COUNT]   = { "0", "1", "sharp-hd", "xbr" };
static const char *const k_filter_labels[JOYRIDE_FILTER_COUNT] = { "sharp", "bilinear", "Sharp-HD", "xBR" };

const char *joyride_filter_key(int mode) {
    return (mode >= 0 && mode < JOYRIDE_FILTER_COUNT) ? k_filter_keys[mode] : "1";
}
const char *joyride_filter_label(int mode) {
    return (mode >= 0 && mode < JOYRIDE_FILTER_COUNT) ? k_filter_labels[mode] : "bilinear";
}
static int parse_filter(const char *val) {
    if (!val || !*val) return JOYRIDE_FILTER_BILINEAR;
    if (!strcmp(val, "0") || !strcmp(val, "off") || !strcmp(val, "sharp") || !strcmp(val, "nearest")) return JOYRIDE_FILTER_SHARP;
    if (!strcmp(val, "1") || !strcmp(val, "bilinear") || !strcmp(val, "linear") || !strcmp(val, "cpu")) return JOYRIDE_FILTER_BILINEAR;
    if (!strcmp(val, "2") || !strcmp(val, "sharp-hd") || !strcmp(val, "sharphd") || !strcmp(val, "sharp_hd")) return JOYRIDE_FILTER_SHARP_HD;
    if (!strcmp(val, "3") || !strcmp(val, "xbr") || !strcmp(val, "xbr-hd") || !strcmp(val, "hq")) return JOYRIDE_FILTER_XBR;
    int n = atoi(val);
    return (n >= 0 && n < JOYRIDE_FILTER_COUNT) ? n : JOYRIDE_FILTER_BILINEAR;
}

static const char *const k_radar_keys[3]   = { "off", "corner", "large" };
static const char *const k_radar_labels[3] = { "off", "corner", "large" };

const char *joyride_radar_key(int mode) {
    return (mode >= 0 && mode < 3) ? k_radar_keys[mode] : "corner";
}
const char *joyride_radar_label(int mode) {
    return (mode >= 0 && mode < 3) ? k_radar_labels[mode] : "corner";
}
static int parse_radar(const char *val) {
    if (!val || !*val) return 1;
    if (!strcmp(val, "0") || !strcmp(val, "off") || !strcmp(val, "no")) return 0;
    if (!strcmp(val, "1") || !strcmp(val, "corner") || !strcmp(val, "on") || !strcmp(val, "small")) return 1;
    if (!strcmp(val, "2") || !strcmp(val, "large") || !strcmp(val, "big")) return 2;
    int n = atoi(val);
    return n < 0 ? 0 : n > 2 ? 2 : n;
}

static const char *const k_pitch_keys[3]   = { "off", "subtle", "chinatown" };
static const char *const k_pitch_labels[3] = { "classic (vertical)", "subtle (12 deg)", "Chinatown (18 deg)" };

const char *joyride_pitch_key(int mode) {
    return (mode >= 0 && mode < 3) ? k_pitch_keys[mode] : "chinatown";
}
const char *joyride_pitch_label(int mode) {
    return (mode >= 0 && mode < 3) ? k_pitch_labels[mode] : "Chinatown (18 deg)";
}
static int parse_pitch(const char *val) {
    if (!val || !*val) return 2;
    if (!strcmp(val, "0") || !strcmp(val, "off") || !strcmp(val, "classic") || !strcmp(val, "vertical")) return 0;
    if (!strcmp(val, "1") || !strcmp(val, "subtle") || !strcmp(val, "low")) return 1;
    if (!strcmp(val, "2") || !strcmp(val, "chinatown") || !strcmp(val, "angled") || !strcmp(val, "high")) return 2;
    int n = atoi(val);
    return n < 0 ? 0 : n > 2 ? 2 : n;
}

static const char *const k_aim_keys[3]   = { "off", "soft", "lockon" };
static const char *const k_aim_labels[3] = { "off", "soft (15 deg)", "smart lock-on" };

const char *joyride_aimassist_key(int mode) {
    return (mode >= 0 && mode < 3) ? k_aim_keys[mode] : "lockon";
}
const char *joyride_aimassist_label(int mode) {
    return (mode >= 0 && mode < 3) ? k_aim_labels[mode] : "smart lock-on";
}
static int parse_aimassist(const char *val) {
    if (!val || !*val) return 2;
    if (!strcmp(val, "0") || !strcmp(val, "off") || !strcmp(val, "no")) return 0;
    if (!strcmp(val, "1") || !strcmp(val, "soft")) return 1;
    if (!strcmp(val, "2") || !strcmp(val, "lockon") || !strcmp(val, "smart") || !strcmp(val, "on")) return 2;
    int n = atoi(val);
    return n < 0 ? 0 : n > 2 ? 2 : n;
}

static const char *const k_autozoom_keys[JOYRIDE_AUTOZOOM_COUNT]   = { "steady", "classic", "subtle" };
static const char *const k_autozoom_labels[JOYRIDE_AUTOZOOM_COUNT] = { "steady (no pump)", "classic (1997)", "subtle" };

const char *joyride_autozoom_key(int mode) {
    return (mode >= 0 && mode < JOYRIDE_AUTOZOOM_COUNT) ? k_autozoom_keys[mode] : "steady";
}
const char *joyride_autozoom_label(int mode) {
    return (mode >= 0 && mode < JOYRIDE_AUTOZOOM_COUNT) ? k_autozoom_labels[mode] : "steady (no pump)";
}
static int parse_autozoom(const char *val) {
    if (!val || !*val) return JOYRIDE_AUTOZOOM_STEADY;
    /* Migrate legacy boolean autozoom=1/0/off seamlessly to steady (no pump) */
    if (!strcmp(val, "steady") || !strcmp(val, "0") || !strcmp(val, "1") || !strcmp(val, "off"))
        return JOYRIDE_AUTOZOOM_STEADY;
    if (!strcmp(val, "classic")) return JOYRIDE_AUTOZOOM_CLASSIC;
    if (!strcmp(val, "subtle") || !strcmp(val, "2") || !strcmp(val, "dynamic") || !strcmp(val, "on"))
        return JOYRIDE_AUTOZOOM_SUBTLE;
    return JOYRIDE_AUTOZOOM_STEADY;
}

static const char *const k_lighting_keys[JOYRIDE_LIGHT_COUNT]   = { "day", "dusk", "night", "auto" };
static const char *const k_lighting_labels[JOYRIDE_LIGHT_COUNT] = { "daylight (classic)", "dusk + headlights", "night + headlights", "Auto (Dynamic Cycle)" };

const char *joyride_lighting_key(int mode) {
    return (mode >= 0 && mode < JOYRIDE_LIGHT_COUNT) ? k_lighting_keys[mode] : "day";
}
const char *joyride_lighting_label(int mode) {
    return (mode >= 0 && mode < JOYRIDE_LIGHT_COUNT) ? k_lighting_labels[mode] : "daylight (classic)";
}
static int parse_lighting(const char *val) {
    if (!val || !*val) return JOYRIDE_LIGHT_DAY;
    if (!strcmp(val, "0") || !strcmp(val, "off") || !strcmp(val, "day") || !strcmp(val, "daylight") || !strcmp(val, "classic"))
        return JOYRIDE_LIGHT_DAY;
    if (!strcmp(val, "1") || !strcmp(val, "dusk") || !strcmp(val, "sunset") || !strcmp(val, "twilight"))
        return JOYRIDE_LIGHT_DUSK;
    if (!strcmp(val, "2") || !strcmp(val, "night") || !strcmp(val, "dark") || !strcmp(val, "midnight"))
        return JOYRIDE_LIGHT_NIGHT;
    if (!strcmp(val, "3") || !strcmp(val, "auto") || !strcmp(val, "cycle") || !strcmp(val, "dynamic"))
        return JOYRIDE_LIGHT_AUTO;
    int n = atoi(val);
    return (n >= 0 && n < JOYRIDE_LIGHT_COUNT) ? n : JOYRIDE_LIGHT_DAY;
}
static int clamp_day_night_mins(int m) {
    return m < 1 ? 1 : m > 120 ? 120 : m;
}

static const char *const k_view3d_keys[JOYRIDE_VIEW_COUNT]   = { "classic", "chase", "first" };
static const char *const k_view3d_labels[JOYRIDE_VIEW_COUNT] = { "Classic Top-Down", "3dSen 3rd-Person", "3dSen 1st-Person" };

const char *joyride_view3d_key(int mode) {
    return (mode >= 0 && mode < JOYRIDE_VIEW_COUNT) ? k_view3d_keys[mode] : "classic";
}
const char *joyride_view3d_label(int mode) {
    return (mode >= 0 && mode < JOYRIDE_VIEW_COUNT) ? k_view3d_labels[mode] : "Classic Top-Down";
}
static int parse_view3d(const char *val) {
    if (!val || !*val) return JOYRIDE_VIEW_CLASSIC;
    if (!strcmp(val, "0") || !strcmp(val, "off") || !strcmp(val, "classic") || !strcmp(val, "topdown") || !strcmp(val, "2d"))
        return JOYRIDE_VIEW_CLASSIC;
    if (!strcmp(val, "1") || !strcmp(val, "chase") || !strcmp(val, "3rd") || !strcmp(val, "tps") || !strcmp(val, "third"))
        return JOYRIDE_VIEW_CHASE;
    if (!strcmp(val, "2") || !strcmp(val, "first") || !strcmp(val, "1st") || !strcmp(val, "fps") || !strcmp(val, "hood"))
        return JOYRIDE_VIEW_FIRST;
    int n = atoi(val);
    return (n >= 0 && n < JOYRIDE_VIEW_COUNT) ? n : JOYRIDE_VIEW_CLASSIC;
}

static const char *const k_res_mode_keys[] = {
    "auto", "1x", "2x", "3x", "laptop", "tv1080p", "classic", "custom"
};

static const char *res_mode_key(int mode) {
    return (mode >= 0 && mode <= JOYRIDE_RES_CUSTOM) ? k_res_mode_keys[mode] : "auto";
}

static int parse_res_mode(const char *val) {
    if (!val || !*val) return JOYRIDE_RES_AUTO;
    if (!strcmp(val, "auto") || !strcmp(val, "desktop") || !strcmp(val, "native")) return JOYRIDE_RES_AUTO;
    if (!strcmp(val, "1x") || !strcmp(val, "base") || !strcmp(val, "480p")) return JOYRIDE_RES_SCALE1X;
    if (!strcmp(val, "2x") || !strcmp(val, "hd") || !strcmp(val, "720p")) return JOYRIDE_RES_SCALE2X;
    if (!strcmp(val, "3x") || !strcmp(val, "sharp")) return JOYRIDE_RES_SCALE3X;
    if (!strcmp(val, "laptop") || !strcmp(val, "macbook") || !strcmp(val, "16:10")) return JOYRIDE_RES_LAPTOP;
    if (!strcmp(val, "tv1080p") || !strcmp(val, "tv") || !strcmp(val, "1080p") || !strcmp(val, "16:9")) return JOYRIDE_RES_TV1080P;
    if (!strcmp(val, "classic") || !strcmp(val, "game") || !strcmp(val, "4:3")) return JOYRIDE_RES_CLASSIC;
    if (!strcmp(val, "custom")) return JOYRIDE_RES_CUSTOM;
    return JOYRIDE_RES_AUTO;
}

static const int k_fov_steps[] = { 5, 4, 3, 2, 1, 0 };
static const char *const k_fov_labels[] = {
    "close (80% area)",
    "standard (100%)",
    "wide (+15% city)",
    "wider (+33% city)",
    "panoramic (+60% city)",
    "bird's-eye (2x city)"
};

static const char *fov_label(int idx) {
    for (int i = 0; i < (int)(sizeof k_fov_steps / sizeof *k_fov_steps); i++)
        if (k_fov_steps[i] == idx) return k_fov_labels[i];
    if (idx >= 6) return "extra close";
    return "standard (100%)";
}

static int g_custom_w, g_custom_h;

static void target_screen_size(int *tw, int *th) {
    *tw = *th = 0;
    if (joyride_cfg.fullscreen) {
        joyride_screen_pixels(tw, th);
        if (!*tw) hle_screen_desktop(tw, th);
    } else {
        joyride_screen_pixels(tw, th);
        if (!*tw) hle_screen_desktop(tw, th);
    }
    if (!*tw) {
        const char *e = getenv("JOYRIDE_GPU_DUMP_SIZE");
        int w = 0, h = 0;
        if (e && sscanf(e, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) *tw = w, *th = h;
    }
}

static void fit_valid_even(int w, int h, int *ow, int *oh) {
    if (w < 1) w = 1920;
    if (h < 1) h = 1080;
    if (w > 3840 || h > 2160) {
        int picked = 0;
        for (int div = 2; div <= 4; div++) {
            if (w % div == 0 && h % div == 0) {
                int cw = w / div, ch = h / div;
                if ((cw & 1) == 0 && (ch & 1) == 0 && joyride_display_valid(cw, ch)) {
                    w = cw, h = ch, picked = 1;
                    break;
                }
            }
        }
        if (!picked) {
            double s = fmin(3840.0 / (double)w, 2160.0 / (double)h);
            w = (int)lrint((double)w * s);
            h = (int)lrint((double)h * s);
        }
    }
    if (w < 640 || h < 480) {
        double s = fmax(640.0 / (double)w, 480.0 / (double)h);
        w = (int)lrint((double)w * s);
        h = (int)lrint((double)h * s);
    }
    w = (w + 1) & ~1;
    h = (h + 1) & ~1;
    if (w < 640) w = 640;
    if (w > 3840) w = 3840;
    if (h < 480) h = 480;
    if (h > 2160) h = 2160;
    *ow = w, *oh = h;
}

static void resolve_res_mode(int mode, int custom_w, int custom_h, int *out_w, int *out_h) {
    int tw = 0, th = 0;
    target_screen_size(&tw, &th);
    if (tw < 640 || th < 480) { tw = 1920; th = 1080; }
    double aspect = (double)tw / (double)th;
    if (aspect < 1.25) aspect = 1.25;
    if (aspect > 3.6) aspect = 3.6;
    int is_16_10 = abs(tw * 10 - th * 16) <= th;
    int is_16_9  = abs(tw * 9  - th * 16) <= th;

    switch (mode) {
    case JOYRIDE_RES_AUTO: {
        int aw = tw, ah = th;
        if (joyride_cfg.airplay && (aw > 1920 || ah > 1200)) {
            double s = fmin(1920.0 / (double)aw, 1200.0 / (double)ah);
            aw = (int)lrint((double)aw * s);
            ah = (int)lrint((double)ah * s);
        }
        fit_valid_even(aw, ah, out_w, out_h);
        break;
    }
    case JOYRIDE_RES_SCALE1X:
        fit_valid_even((int)lrint(480.0 * aspect), 480, out_w, out_h);
        break;
    case JOYRIDE_RES_SCALE2X: {
        int h2 = is_16_10 ? 800 : 720;
        fit_valid_even((int)lrint((double)h2 * aspect), h2, out_w, out_h);
        break;
    }
    case JOYRIDE_RES_SCALE3X:
        if (is_16_10) { *out_w = 1680; *out_h = 1050; }
        else if (is_16_9) { *out_w = 1920; *out_h = 1080; }
        else fit_valid_even((int)lrint(1080.0 * aspect), 1080, out_w, out_h);
        break;
    case JOYRIDE_RES_LAPTOP:
        *out_w = 2560; *out_h = 1600;
        break;
    case JOYRIDE_RES_TV1080P:
        *out_w = 1920; *out_h = 1080;
        break;
    case JOYRIDE_RES_CLASSIC:
        *out_w = 0; *out_h = 0;
        break;
    case JOYRIDE_RES_CUSTOM:
        if (joyride_display_valid(custom_w, custom_h)) { *out_w = custom_w; *out_h = custom_h; }
        else fit_valid_even(tw, th, out_w, out_h);
        break;
    default:
        fit_valid_even(tw, th, out_w, out_h);
        break;
    }
}

/* Sequential FIFO toast queue so status/pager notifications never overwrite
 * or render on top of one another. */
#define TOAST_QUEUE_CAP 12
typedef struct {
    char text[128];
} toast_item_t;
static toast_item_t g_toast_q[TOAST_QUEUE_CAP];
static int g_toast_head;
static int g_toast_count;
static uint64_t g_toast_until_ms;

static uint64_t toast_duration_ms(int backlog) {
    return backlog >= 3 ? 1600u : (backlog == 2 ? 2000u : 2400u);
}

static void toast_pump(void) {
    if (g_toast_count <= 0) return;
    uint64_t now = SDL_GetTicks();
    while (g_toast_count > 0 && now >= g_toast_until_ms) {
        g_toast_head = (g_toast_head + 1) % TOAST_QUEUE_CAP;
        g_toast_count--;
        if (g_toast_count > 0)
            g_toast_until_ms = now + toast_duration_ms(g_toast_count);
        else
            g_toast_until_ms = 0;
    }
}

void joyride_toast(const char *fmt, ...) {
    char msg[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (!msg[0]) return;
    toast_pump();
    /* Coalesce identical back-to-back messages instead of spamming the queue. */
    if (g_toast_count > 0) {
        int last = (g_toast_head + g_toast_count - 1) % TOAST_QUEUE_CAP;
        if (!strcmp(g_toast_q[last].text, msg)) {
            if (g_toast_count == 1) g_toast_until_ms = SDL_GetTicks() + toast_duration_ms(1);
            return;
        }
    }
    if (g_toast_count >= TOAST_QUEUE_CAP) {
        /* Drop oldest queued (non-active) slot if saturated. */
        int drop = (g_toast_head + 1) % TOAST_QUEUE_CAP;
        for (int i = 1; i < g_toast_count - 1; i++) {
            int cur = (g_toast_head + i) % TOAST_QUEUE_CAP;
            int nxt = (g_toast_head + i + 1) % TOAST_QUEUE_CAP;
            g_toast_q[cur] = g_toast_q[nxt];
        }
        (void)drop;
        g_toast_count--;
    }
    int slot = (g_toast_head + g_toast_count) % TOAST_QUEUE_CAP;
    snprintf(g_toast_q[slot].text, sizeof g_toast_q[slot].text, "%s", msg);
    g_toast_count++;
    if (g_toast_count == 1)
        g_toast_until_ms = SDL_GetTicks() + toast_duration_ms(1);
}
int joyride_toast_active(void) {
    toast_pump();
    return g_toast_count > 0 && SDL_GetTicks() < g_toast_until_ms;
}
const char *joyride_toast_text(uint8_t *alpha_out) {
    if (!joyride_toast_active()) return NULL;
    uint64_t left = g_toast_until_ms - SDL_GetTicks();
    if (alpha_out) *alpha_out = left < 350 ? (uint8_t)(left * 255 / 350) : 255;
    return g_toast_q[g_toast_head].text;
}
int joyride_toast_draw(uint32_t *bgra, int w, int h) {
    uint8_t alpha = 255;
    const char *msg = joyride_toast_text(&alpha);
    if (!msg || !*msg || w < 120 || h < 24) return 0;
    SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_ARGB8888, bgra, w * 4);
    if (!s) return 0;
    SDL_Renderer *r = SDL_CreateSoftwareRenderer(s);
    if (!r) { SDL_DestroySurface(s); return 0; }
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    int len = (int)strlen(msg);
    float pw = (float)(len * 8 + 20);
    if (pw > (float)(w - 16)) pw = (float)(w - 16);
    float ph = 22.0f;
    SDL_FRect box = { ((float)w - pw) * 0.5f, 10.0f, pw, ph };
    SDL_SetRenderDrawColor(r, 14, 14, 22, (Uint8)((225u * alpha) / 255u));
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, 235, 200, 45, alpha);
    SDL_RenderRect(r, &box);
    SDL_SetRenderDrawColor(r, 255, 255, 255, alpha);
    SDL_RenderDebugText(r, box.x + 10.0f, box.y + 7.0f, msg);
    SDL_RenderPresent(r);
    SDL_DestroyRenderer(r);
    SDL_DestroySurface(s);
    /* Premultiply BGRA for g_ovlpipe (ONE, ONE_MINUS_SRC_ALPHA) */
    int n = w * h;
    for (int i = 0; i < n; i++) {
        uint32_t p = bgra[i];
        uint32_t a = p >> 24;
        if (a == 0 || a == 255) continue;
        uint32_t rb = (((p & 0x00FF00FFu) * a) >> 8) & 0x00FF00FFu;
        uint32_t g  = (((p & 0x0000FF00u) * a) >> 8) & 0x0000FF00u;
        bgra[i] = (a << 24) | rb | g;
    }
    return 1;
}

/* ---- settings file ------------------------------------------------------- */

static int fps_valid(int f) { return f >= 120 ? 120 : f >= 60 ? 60 : 30; }

static uint32_t cheat_bits(const char *list) {
    char buf[256];
    uint32_t bits = 0;
    snprintf(buf, sizeof buf, "%s", list);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ","))
        for (int i = 0; joyride_gta2_cheat_key(i); i++)
            if (!strcmp(t, joyride_gta2_cheat_key(i))) bits |= 1u << i;
    return bits;
}

static uint32_t gta1_cheat_bits(const char *list) {
    char buf[256];
    uint32_t bits = 0;
    snprintf(buf, sizeof buf, "%s", list);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ","))
        for (int i = 0; joyride_gta1_cheat_key(i); i++)
            if (!strcmp(t, joyride_gta1_cheat_key(i))) bits |= 1u << i;
    return bits;
}

static int from_launcher(void) {
    const char *rl = getenv("RECOMPLAUNCHER");
    if (rl && *rl && strcmp(rl, "0") != 0) return 0;
    const char *e = getenv("JOYRIDE_FROM_LAUNCHER");
    return e && atoi(e) != 0;
}

void joyride_quit_to_os(int to_desktop) {
    joyride_config_save();
    joyride_pad_shutdown();
    joyride_dplay_shutdown();
    hle_exit(to_desktop && from_launcher() ? JOYRIDE_EXIT_DESKTOP : 0);
}

void joyride_config_load(const char *path) {
    snprintf(g_path, sizeof g_path, "%s", path);
    FILE *f = fopen(path, "r");
    char line[256];
    int had_file = (f != NULL);
    int saw_res_mode = 0, legacy_game = 0, saw_voodoo = 0, mig_voodoo = 0, saw_handling = 0;
    joyride_cfg.res_mode = JOYRIDE_RES_AUTO;
    while (f && fgets(line, sizeof line, f)) {
        char key[64], val[128];
        if (sscanf(line, " %63[^= ] = %127s", key, val) != 2) continue;
        if (!strcmp(key, "res_mode")) {
            joyride_cfg.res_mode = parse_res_mode(val);
            saw_res_mode = 1;
        } else if (!strcmp(key, "resolution")) {
            int w, h;
            if (!strcmp(val, "game") || !strcmp(val, "classic")) legacy_game = 1;
            else if (!strcmp(val, "auto") || !strcmp(val, "desktop")) legacy_game = 0;
            else if (sscanf(val, "%dx%d", &w, &h) == 2 && joyride_display_valid(w, h)) g_custom_w = w, g_custom_h = h;
        } else if (!strcmp(key, "fov")) {
            joyride_zoom_set_index(atoi(val), 1);
        } else if (!strcmp(key, "filter")) joyride_cfg.filter = parse_filter(val);
        else if (!strcmp(key, "scaling")) {
            for (int i = 0; joyride_screen_scaling_name(i); i++)
                if (!strcmp(val, joyride_screen_scaling_name(i))) joyride_cfg.scaling = i;
        } else if (!strcmp(key, "fullscreen")) joyride_cfg.fullscreen = atoi(val) != 0;
        else if (!strcmp(key, "smooth")) joyride_cfg.smooth = atoi(val) != 0;
        else if (!strcmp(key, "renderer")) joyride_cfg.hwrender = !strcmp(val, "gpu");
        else if (!strcmp(key, "controller")) joyride_cfg.controls_modern = strcmp(val, "classic") != 0;
        else if (!strcmp(key, "hud")) joyride_cfg.hud = !strcmp(val, "auto") ? 0 : atoi(val) < 1 ? 1 : atoi(val) > 4 ? 4 : atoi(val);
        else if (!strcmp(key, "driveby")) joyride_cfg.driveby = !strcmp(val, "always");
        else if (!strcmp(key, "retry")) joyride_cfg.retry = atoi(val) != 0;
        else if (!strcmp(key, "timer_2x")) joyride_cfg.timer_2x = atoi(val) != 0;
        else if (!strcmp(key, "forgiving")) joyride_cfg.forgiving = atoi(val) != 0;
        else if (!strcmp(key, "vsync")) joyride_cfg.vsync = atoi(val) != 0;
        else if (!strcmp(key, "crt")) joyride_cfg.crt = parse_crt(val, &mig_voodoo);
        else if (!strcmp(key, "voodoo")) { joyride_cfg.voodoo = atoi(val) != 0; saw_voodoo = 1; }
        else if (!strcmp(key, "lighting")) joyride_cfg.lighting = parse_lighting(val);
        else if (!strcmp(key, "day_night_mins")) joyride_cfg.day_night_mins = clamp_day_night_mins(atoi(val));
        else if (!strcmp(key, "airplay")) joyride_cfg.airplay = atoi(val) != 0;
        else if (!strcmp(key, "rumble")) joyride_cfg.rumble = atoi(val) != 0;
        else if (!strcmp(key, "radar")) joyride_cfg.radar = parse_radar(val);
        else if (!strcmp(key, "guidance")) joyride_cfg.guidance = atoi(val) != 0;
        else if (!strcmp(key, "autozoom")) joyride_cfg.autozoom = parse_autozoom(val);
        else if (!strcmp(key, "aimassist")) joyride_cfg.aimassist = parse_aimassist(val);
        else if (!strcmp(key, "combat_hud")) joyride_cfg.combat_hud = atoi(val) != 0;
        else if (!strcmp(key, "mods")) joyride_cfg.mods = atoi(val) != 0;
        else if (!strcmp(key, "pitch")) joyride_cfg.pitch = parse_pitch(val);
        else if (!strcmp(key, "lookahead")) joyride_cfg.lookahead = atoi(val) != 0;
        else if (!strcmp(key, "handling")) {
            joyride_cfg.handling = (strcmp(val, "classic") != 0 && strcmp(val, "0") != 0 && strcmp(val, "off") != 0);
            saw_handling = 1;
        }
        else if (!strcmp(key, "steering")) joyride_cfg.steer_mode = (!strcmp(val, "screen") || !strcmp(val, "camera") || atoi(val) == 1) ? 1 : 0;
        else if (!strcmp(key, "steer_assist")) joyride_cfg.steer_assist = atoi(val) != 0;
        else if (!strcmp(key, "takedowns")) joyride_cfg.takedowns = atoi(val) != 0;
        else if (!strcmp(key, "audio_cues")) joyride_cfg.audio_cues = atoi(val) != 0;
        else if (!strcmp(key, "tame_alarms")) joyride_cfg.tame_alarms = atoi(val) != 0;
        else if (!strcmp(key, "hearts")) joyride_cfg.hearts = atoi(val) != 0;
        else if (!strcmp(key, "smash_props")) joyride_cfg.smash_props = atoi(val) != 0;
        else if (!strcmp(key, "trams")) joyride_cfg.trams = atoi(val) != 0;
        else if (!strcmp(key, "view3d")) joyride_cfg.view3d = parse_view3d(val);
        else if (!strcmp(key, "debug_render")) joyride_cfg.debug_render = atoi(val) != 0;
        else if (!strcmp(key, "gta2_fps")) joyride_cfg.fps = fps_valid(atoi(val));
        else if (!strcmp(key, "gta2_language") && val[0] >= 'a' && val[0] <= 'z') joyride_cfg.language = val[0];
        else if (!strcmp(key, "gta1_cheats")) joyride_cfg.gta1_cheats = gta1_cheat_bits(val);
        else if (!strcmp(key, "gta2_cheats")) joyride_cfg.cheats = cheat_bits(val);   /* their names, by commas */
    }
    if (f) fclose(f);
    if (!saw_res_mode && legacy_game) joyride_cfg.res_mode = JOYRIDE_RES_CLASSIC;
    if (!saw_voodoo && mig_voodoo) {
        joyride_cfg.voodoo = 1;
        fprintf(stderr, "[joyride] migrated legacy crt=voodoo -> voodoo=1, crt=off\n");
    }
    if (had_file && !saw_handling) {
        joyride_cfg.handling = 1;
        joyride_cfg.steer_mode = 1;
        resolve_res_mode(joyride_cfg.res_mode, g_custom_w, g_custom_h, &joyride_cfg.res_w, &joyride_cfg.res_h);
        if (!getenv("JOYRIDE_HEADLESS")) joyride_config_save();
        fprintf(stderr, "[joyride] migrated config -> handling=modern, steering=screen\n");
    }

    /* one-run overrides */
    const char *e;
    if ((e = getenv("JOYRIDE_AIRPLAY")) && *e) joyride_cfg.airplay = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_RES")) && *e) {
        int w = 0, h = 0;
        if (!strcmp(e, "auto") || !strcmp(e, "desktop")) joyride_cfg.res_mode = JOYRIDE_RES_AUTO;
        else if (!strcmp(e, "1x")) joyride_cfg.res_mode = JOYRIDE_RES_SCALE1X;
        else if (!strcmp(e, "2x")) joyride_cfg.res_mode = JOYRIDE_RES_SCALE2X;
        else if (!strcmp(e, "3x")) joyride_cfg.res_mode = JOYRIDE_RES_SCALE3X;
        else if (!strcmp(e, "laptop")) joyride_cfg.res_mode = JOYRIDE_RES_LAPTOP;
        else if (!strcmp(e, "tv") || !strcmp(e, "1080p") || !strcmp(e, "tv1080p")) joyride_cfg.res_mode = JOYRIDE_RES_TV1080P;
        else if (!strcmp(e, "game") || !strcmp(e, "classic")) joyride_cfg.res_mode = JOYRIDE_RES_CLASSIC;
        else if (sscanf(e, "%dx%d", &w, &h) == 2 && joyride_display_valid(w, h)) {
            joyride_cfg.res_mode = JOYRIDE_RES_CUSTOM;
            g_custom_w = w, g_custom_h = h;
        } else {
            fprintf(stderr, "[joyride] JOYRIDE_RES=%s: expected auto, 1x, 2x, 3x, laptop, tv1080p, classic or <W>x<H>\n", e);
        }
    }
    resolve_res_mode(joyride_cfg.res_mode, g_custom_w, g_custom_h, &joyride_cfg.res_w, &joyride_cfg.res_h);
    if ((e = getenv("JOYRIDE_FILTER")) && *e) joyride_cfg.filter = parse_filter(e);    /* "cpu": bilinear on the CPU */
    if ((e = getenv("JOYRIDE_SMOOTH")) && *e) joyride_cfg.smooth = *e != '0';
    if ((e = getenv("JOYRIDE_RENDERER")) && *e) joyride_cfg.hwrender = !strcmp(e, "gpu");
    if ((e = getenv("JOYRIDE_DRIVEBY")) && *e) joyride_cfg.driveby = !strcmp(e, "always");
    if ((e = getenv("JOYRIDE_RETRY")) && *e) joyride_cfg.retry = *e != '0';
    if ((e = getenv("JOYRIDE_TIMER_2X")) && *e) joyride_cfg.timer_2x = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_FORGIVING")) && *e) joyride_cfg.forgiving = *e != '0';
    if ((e = getenv("JOYRIDE_VSYNC")) && *e) joyride_cfg.vsync = *e != '0';
    if ((e = getenv("JOYRIDE_CRT")) && *e) {
        int mv = 0;
        joyride_cfg.crt = parse_crt(e, &mv);
        if (mv) joyride_cfg.voodoo = 1;
    }
    if ((e = getenv("JOYRIDE_VOODOO")) && *e) joyride_cfg.voodoo = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_LIGHTING")) && *e) joyride_cfg.lighting = parse_lighting(e);
    if ((e = getenv("JOYRIDE_DAY_NIGHT_MINS")) && *e) joyride_cfg.day_night_mins = clamp_day_night_mins(atoi(e));
    if ((e = getenv("JOYRIDE_RUMBLE")) && *e) joyride_cfg.rumble = *e != '0';
    if ((e = getenv("JOYRIDE_RADAR")) && *e) joyride_cfg.radar = parse_radar(e);
    if ((e = getenv("JOYRIDE_GUIDANCE")) && *e) joyride_cfg.guidance = *e != '0';
    if ((e = getenv("JOYRIDE_AUTOZOOM")) && *e) joyride_cfg.autozoom = parse_autozoom(e);
    if ((e = getenv("JOYRIDE_AIMASSIST")) && *e) joyride_cfg.aimassist = parse_aimassist(e);
    if ((e = getenv("JOYRIDE_COMBAT_HUD")) && *e) joyride_cfg.combat_hud = *e != '0';
    if ((e = getenv("JOYRIDE_MODS")) && *e) joyride_cfg.mods = *e != '0';
    if ((e = getenv("JOYRIDE_PITCH")) && *e) joyride_cfg.pitch = parse_pitch(e);
    if ((e = getenv("JOYRIDE_LOOKAHEAD")) && *e) joyride_cfg.lookahead = *e != '0';
    if ((e = getenv("JOYRIDE_HANDLING")) && *e)
        joyride_cfg.handling = (strcmp(e, "classic") != 0 && *e != '0' && strcmp(e, "off") != 0);
    if ((e = getenv("JOYRIDE_STEERING")) && *e) joyride_cfg.steer_mode = (!strcmp(e, "screen") || !strcmp(e, "camera") || *e == '1') ? 1 : 0;
    if ((e = getenv("JOYRIDE_STEER_ASSIST")) && *e) joyride_cfg.steer_assist = *e != '0';
    if ((e = getenv("JOYRIDE_TAKEDOWNS")) && *e) joyride_cfg.takedowns = *e != '0';
    if ((e = getenv("JOYRIDE_AUDIO_CUES")) && *e) joyride_cfg.audio_cues = *e != '0';
    if ((e = getenv("JOYRIDE_TAME_ALARMS")) && *e) joyride_cfg.tame_alarms = *e != '0';
    if ((e = getenv("JOYRIDE_HEARTS")) && *e) joyride_cfg.hearts = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_SMASH_PROPS")) && *e) joyride_cfg.smash_props = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_TRAMS")) && *e) joyride_cfg.trams = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_VIEW3D")) && *e) joyride_cfg.view3d = parse_view3d(e);
    if ((e = getenv("JOYRIDE_DEBUG_RENDER")) && *e) joyride_cfg.debug_render = *e != '0' && strcmp(e, "off") != 0;
    if ((e = getenv("JOYRIDE_GTA1_CHEATS"))) joyride_cfg.gta1_cheats = gta1_cheat_bits(e);
    if ((e = getenv("JOYRIDE_GTA2_CHEATS"))) joyride_cfg.cheats = cheat_bits(e);
    if ((e = getenv("JOYRIDE_GTA2_FPS")) && *e) joyride_cfg.fps = fps_valid(atoi(e));
    if ((e = getenv("JOYRIDE_GTA2_LANGUAGE")) && *e >= 'a' && *e <= 'z') joyride_cfg.language = *e;
    if ((e = getenv("JOYRIDE_HUD")) && *e) joyride_cfg.hud = !strcmp(e, "auto") ? 0 : atoi(e) < 1 ? 1 : atoi(e) > 4 ? 4 : atoi(e);
    if ((e = getenv("JOYRIDE_FULLSCREEN")) && *e) joyride_cfg.fullscreen = (*e != '0' && strcasecmp(e, "off") != 0 && strcasecmp(e, "false") != 0);
    if ((e = getenv("JOYRIDE_FOV")) && *e) joyride_zoom_set_index(atoi(e), 1);
    if ((e = getenv("JOYRIDE_CONTROLLER")) && *e) joyride_cfg.controls_modern = strcmp(e, "classic") != 0;
    if ((e = getenv("JOYRIDE_SCALE")) && *e)
        for (int i = 0; joyride_screen_scaling_name(i); i++)
            if (!strcmp(e, joyride_screen_scaling_name(i))) joyride_cfg.scaling = i;
}

void joyride_config_save(void) {
    if (!g_path[0]) return;
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "# Enhanced Joyride for Mac settings (the F1 overlay writes this)\n");
    fprintf(f, "res_mode=%s\n", res_mode_key(joyride_cfg.res_mode));
    if (joyride_cfg.res_mode == JOYRIDE_RES_AUTO) fprintf(f, "resolution=auto\n");
    else if (joyride_cfg.res_mode == JOYRIDE_RES_CLASSIC) fprintf(f, "resolution=game\n");
    else if (joyride_cfg.res_w && joyride_cfg.res_h) fprintf(f, "resolution=%dx%d\n", joyride_cfg.res_w, joyride_cfg.res_h);
    else fprintf(f, "resolution=auto\n");
    fprintf(f, "fov=%d\n", joyride_cfg.fov);
    fprintf(f, "filter=%s\n", joyride_filter_key(joyride_cfg.filter));
    fprintf(f, "scaling=%s\n", joyride_screen_scaling_name(joyride_cfg.scaling));
    fprintf(f, "fullscreen=%d\n", joyride_cfg.fullscreen);
    fprintf(f, "smooth=%d\n", joyride_cfg.smooth);
    fprintf(f, "renderer=%s\n", joyride_cfg.hwrender ? "gpu" : "software");
    fprintf(f, "controller=%s\n", joyride_cfg.controls_modern ? "modern" : "classic");
    if (joyride_cfg.hud) fprintf(f, "hud=%d\n", joyride_cfg.hud);
    else fprintf(f, "hud=auto\n");
    fprintf(f, "driveby=%s\n", joyride_cfg.driveby ? "always" : "game");
    fprintf(f, "retry=%d\n", joyride_cfg.retry);
    fprintf(f, "timer_2x=%d\n", joyride_cfg.timer_2x);
    fprintf(f, "forgiving=%d\n", joyride_cfg.forgiving);
    fprintf(f, "vsync=%d\n", joyride_cfg.vsync);
    fprintf(f, "crt=%s\n", joyride_crt_key(joyride_cfg.crt));
    fprintf(f, "voodoo=%d\n", joyride_cfg.voodoo);
    fprintf(f, "lighting=%s\n", joyride_lighting_key(joyride_cfg.lighting));
    fprintf(f, "day_night_mins=%d\n", clamp_day_night_mins(joyride_cfg.day_night_mins));
    fprintf(f, "airplay=%d\n", joyride_cfg.airplay);
    fprintf(f, "rumble=%d\n", joyride_cfg.rumble);
    fprintf(f, "radar=%s\n", joyride_radar_key(joyride_cfg.radar));
    fprintf(f, "guidance=%d\n", joyride_cfg.guidance);
    fprintf(f, "autozoom=%s\n", joyride_autozoom_key(joyride_cfg.autozoom));
    fprintf(f, "aimassist=%s\n", joyride_aimassist_key(joyride_cfg.aimassist));
    fprintf(f, "combat_hud=%d\n", joyride_cfg.combat_hud);
    fprintf(f, "mods=%d\n", joyride_cfg.mods);
    fprintf(f, "pitch=%s\n", joyride_pitch_key(joyride_cfg.pitch));
    fprintf(f, "lookahead=%d\n", joyride_cfg.lookahead);
    fprintf(f, "handling=%s\n", joyride_cfg.handling ? "modern" : "classic");
    fprintf(f, "steering=%s\n", joyride_cfg.steer_mode ? "screen" : "hood");
    fprintf(f, "steer_assist=%d\n", joyride_cfg.steer_assist);
    fprintf(f, "takedowns=%d\n", joyride_cfg.takedowns);
    fprintf(f, "audio_cues=%d\n", joyride_cfg.audio_cues);
    fprintf(f, "tame_alarms=%d\n", joyride_cfg.tame_alarms);
    fprintf(f, "hearts=%d\n", joyride_cfg.hearts);
    fprintf(f, "smash_props=%d\n", joyride_cfg.smash_props);
    fprintf(f, "trams=%d\n", joyride_cfg.trams);
    fprintf(f, "view3d=%s\n", joyride_view3d_key(joyride_cfg.view3d));
    fprintf(f, "debug_render=%d\n", joyride_cfg.debug_render);
    fprintf(f, "gta2_language=%c\n", joyride_cfg.language);
    fprintf(f, "gta2_fps=%d\n", joyride_cfg.fps);
    fprintf(f, "gta1_cheats=");
    for (int i = 0, n = 0; joyride_gta1_cheat_key(i); i++)
        if (joyride_cfg.gta1_cheats & (1u << i)) fprintf(f, "%s%s", n++ ? "," : "", joyride_gta1_cheat_key(i));
    fprintf(f, "\n");
    fprintf(f, "gta2_cheats=");
    for (int i = 0, n = 0; joyride_gta2_cheat_key(i); i++)
        if (joyride_cfg.cheats & (1u << i)) fprintf(f, "%s%s", n++ ? "," : "", joyride_gta2_cheat_key(i));
    fprintf(f, "\n");
    fclose(f);
    rename(tmp, g_path);
}

/* ---- the menu ------------------------------------------------------------ */

enum {
    CAT_GRAPHICS = 0,
    CAT_CAMERA,
    CAT_GAMEPLAY,
    CAT_CONTROLS,
    CAT_AUDIO,
    CAT_CHEATS,
    CAT_COUNT
};
static const char *const k_cat_tab[CAT_COUNT] = {
    "Graphics", "Camera", "Gameplay", "Controls", "Audio", "Cheats"
};
static const char *const k_cat_title[CAT_COUNT] = {
    "GRAPHICS & LIGHTING", "CAMERA & HUD", "GAMEPLAY & QOL",
    "CONTROLS & DRIVING", "AUDIO", "CHEATS / DEBUG"
};

enum { ITEM_RES, ITEM_FULLSCREEN, ITEM_SCALING, ITEM_VIEW3D, ITEM_RENDERER, ITEM_FILTER, ITEM_CRT, ITEM_VOODOO, ITEM_LIGHTING, ITEM_DAY_NIGHT_MINS, ITEM_SMOOTH, ITEM_FPS, ITEM_VSYNC, ITEM_AIRPLAY,
       ITEM_FOV, ITEM_PITCH, ITEM_LOOKAHEAD, ITEM_AUTOZOOM, ITEM_RADAR, ITEM_GUIDANCE, ITEM_COMBAT_HUD, ITEM_HUD,
       ITEM_RETRY, ITEM_TIMERS, ITEM_FORGIVING, ITEM_HEARTS, ITEM_SMASH_PROPS, ITEM_TAKEDOWNS, ITEM_TRAMS, ITEM_DRIVEBY, ITEM_MODS, ITEM_LANGUAGE,
       ITEM_CONTROLS, ITEM_HANDLING, ITEM_STEER_MODE, ITEM_STEER_ASSIST, ITEM_RUMBLE, ITEM_AIMASSIST,
       ITEM_AUDIO_CUES, ITEM_TAME_ALARMS,
       ITEM_CHEAT, ITEM_CHEAT_LAST = ITEM_CHEAT + 7,   /* GTA1/London or GTA2 cheats */
       ITEM_CAR_SWAP, ITEM_DEBUG_RENDER,
       ITEM_RESUME, ITEM_QUIT_LAUNCHER, ITEM_EXIT_OS, ITEM_COUNT };

static int item_cat(int i) {
    if (i <= ITEM_AIRPLAY) return CAT_GRAPHICS;
    if (i <= ITEM_HUD) return CAT_CAMERA;
    if (i <= ITEM_LANGUAGE) return CAT_GAMEPLAY;
    if (i <= ITEM_AIMASSIST) return CAT_CONTROLS;
    if (i <= ITEM_TAME_ALARMS) return CAT_AUDIO;
    if (i <= ITEM_DEBUG_RENDER) return CAT_CHEATS;
    return -1; /* bottom session actions (shown beneath divider on active category) */
}

/* GTA2's languages: the letters of the gxt files it has, a name each */
char joyride_gta2_languages[8] = "e";
static const char *language_name(char c) {
    switch (c) {
    case 'e': return "English"; case 'f': return "French"; case 'g': return "German";
    case 'i': return "Italian"; case 's': return "Spanish"; case 'j': return "Japanese";
    default: return "?";
    }
}

static int g_open, g_sel, g_cat, g_tab_focus, g_scroll;
static int g_dirty = 1, g_in_hold = 0, g_need_world_redraw = 0;

void joyride_overlay_dirty(void) { g_dirty = 1; }
static void request_redraw(void) {
    g_dirty = 1;
    if (!g_in_hold) joyride_screen_refresh();
}

/* GTA2 (joyride_game 2) has the items that mean something there: its
 * picture is Direct3D's (no texture filter, motion smoothing or HUD size of
 * joyride's), its drive-bys are its own and it keeps its own saves (no
 * retry); its screen size and renderer are taken as it starts. */
static int item_on(int i) {
    if (i >= ITEM_CHEAT && i <= ITEM_CHEAT_LAST)
        return joyride_game == 2 ? (i - ITEM_CHEAT < joyride_gta2_cheat_count())
                                 : (i - ITEM_CHEAT < joyride_gta1_cheat_count());
    if (i == ITEM_CAR_SWAP) return joyride_game == 1;
    if (i == ITEM_DEBUG_RENDER) return 1;
    if (i == ITEM_QUIT_LAUNCHER) return from_launcher();
    if (i == ITEM_RESUME || i == ITEM_EXIT_OS) return 1;
    if (joyride_game != 2) return i != ITEM_LANGUAGE && i != ITEM_FPS;
    return !(i == ITEM_VIEW3D || i == ITEM_LIGHTING || i == ITEM_DAY_NIGHT_MINS || i == ITEM_SMOOTH || i == ITEM_HUD || i == ITEM_DRIVEBY || i == ITEM_RETRY || i == ITEM_TIMERS || i == ITEM_FORGIVING || i == ITEM_HEARTS || i == ITEM_SMASH_PROPS || i == ITEM_TRAMS || i == ITEM_PITCH || i == ITEM_TAKEDOWNS || i == ITEM_AUDIO_CUES || i == ITEM_TAME_ALARMS);
}

static int cat_has_items(int cat) {
    for (int i = 0; i < ITEM_COUNT; i++)
        if (item_cat(i) == cat && item_on(i)) return 1;
    return 0;
}

static int build_cat_list(int cat, int out[ITEM_COUNT], int *n_settings_out) {
    int n = 0;
    for (int i = 0; i < ITEM_COUNT; i++)
        if (item_cat(i) == cat && item_on(i)) out[n++] = i;
    if (n_settings_out) *n_settings_out = n;
    for (int i = ITEM_RESUME; i < ITEM_COUNT; i++)
        if (item_on(i)) out[n++] = i;
    return n;
}

static void select_cat(int cat) {
    if (cat < 0) cat = 0;
    if (cat >= CAT_COUNT) cat = CAT_COUNT - 1;
    for (int tries = 0; tries < CAT_COUNT; tries++) {
        if (cat_has_items(cat)) break;
        cat = (cat + 1) % CAT_COUNT;
    }
    g_cat = cat;
    g_scroll = 0;
    int list[ITEM_COUNT], ns = 0;
    int n = build_cat_list(g_cat, list, &ns);
    g_sel = n > 0 ? list[0] : ITEM_RESUME;
}

static void step_cat(int dir) {
    int c = g_cat;
    for (int tries = 0; tries < CAT_COUNT; tries++) {
        c = (c + dir + CAT_COUNT) % CAT_COUNT;
        if (cat_has_items(c)) break;
    }
    select_cat(c);
}
static int restart_only(int i) { return joyride_game == 2 && (i == ITEM_RES || i == ITEM_RENDERER || i == ITEM_LANGUAGE); }
static int g_start_res_w = -1, g_start_res_h, g_start_hw;   /* GTA2: as it started */
static char g_start_lang;
static int g_modes_list[8], g_nmodes;
static int g_size_i;                               /* index into g_modes_list */

static void list_sizes(void) {
    static const int k_base[] = {
        JOYRIDE_RES_AUTO, JOYRIDE_RES_SCALE1X, JOYRIDE_RES_SCALE2X, JOYRIDE_RES_SCALE3X,
        JOYRIDE_RES_LAPTOP, JOYRIDE_RES_TV1080P, JOYRIDE_RES_CLASSIC
    };
    g_nmodes = 0;
    for (int i = 0; i < (int)(sizeof k_base / sizeof *k_base); i++)
        g_modes_list[g_nmodes++] = k_base[i];
    if (joyride_cfg.res_mode == JOYRIDE_RES_CUSTOM && g_custom_w > 0 && g_custom_h > 0)
        g_modes_list[g_nmodes++] = JOYRIDE_RES_CUSTOM;
}

static int size_index(int mode) {
    for (int i = 0; i < g_nmodes; i++) if (g_modes_list[i] == mode) return i;
    return 0;
}

static void apply_size(void);

void joyride_overlay_display_changed(void) {
    if (joyride_cfg.res_mode > JOYRIDE_RES_SCALE3X) return;
    int nw = 0, nh = 0;
    resolve_res_mode(joyride_cfg.res_mode, g_custom_w, g_custom_h, &nw, &nh);
    if (nw == joyride_cfg.res_w && nh == joyride_cfg.res_h) return;
    joyride_cfg.res_w = nw, joyride_cfg.res_h = nh;
    if (joyride_game != 2) joyride_display_request(nw, nh);
    if (g_open) { g_need_world_redraw = 1; g_dirty = 1; }
}

int joyride_overlay_open(void) { return g_open; }

/* ---- the pause menu: Start or F6 in play ------------------------------------
 * The game held as for the settings (joyride_safe_point); Continue, Save
 * (savegame.c; not in a network game) and Quit, which gives the game its
 * own Esc once play resumes: it asks "Ya want out?", Enter (A) ends the
 * level, Esc (B) goes on playing. Esc itself in play opens this menu: the
 * game's question comes only from Quit. */
enum { P_CONTINUE, P_RESTART, P_SAVE, P_END_LEVEL, P_QUIT_LAUNCHER, P_EXIT_OS, P_COUNT };
static int g_pause, g_psel, g_quit, g_pconfirm, g_prestart_confirm, g_want_restart, g_plog_idx;
static int g_asking;                 /* the game's "Ya want out?" is up, from Quit */
int joyride_quit_asking(void) { return g_asking; }
int joyride_pause_open(void) { return g_open && g_pause; }
static char g_pmsg[160];

void joyride_pause_toggle(void) {
    if (g_open && g_pause) { g_open = g_pause = 0; g_prestart_confirm = 0; request_redraw(); return; }
    if (g_open || !(joyride_game == 2 ? joyride_gta2_in_play() : joyride_pad_in_play())) return;
    joyride_pager_close();
    g_open = g_pause = 1, g_psel = P_CONTINUE, g_pmsg[0] = 0, g_pconfirm = 0, g_prestart_confirm = 0, g_plog_idx = 0;
    request_redraw();
}

static int pause_item_visible(int i) {
    if (i == P_RESTART) return joyride_game == 1 && joyride_net_driveby() < 0 && joyride_savegame_mission_secs() >= 0;
    if (i == P_SAVE && joyride_game == 2) return 0;          /* GTA2 saves itself */
    if (i == P_QUIT_LAUNCHER && !from_launcher()) return 0;
    return 1;
}

/* the items the cursor stops on: Save only where saving is allowed (shown
 * greyed if not) */
static int pause_item_on(int i) {
    if (!pause_item_visible(i)) return 0;
    return i == P_SAVE ? joyride_savegame_can_save() : 1;
}

static int pause_key(int sc) {
    switch (sc) {
    case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_F6: g_open = g_pause = 0; g_prestart_confirm = 0; break;
    case SDL_SCANCODE_UP:
        g_pconfirm = 0, g_prestart_confirm = 0, g_pmsg[0] = 0;
        do g_psel = (g_psel + P_COUNT - 1) % P_COUNT; while (!pause_item_on(g_psel));
        break;
    case SDL_SCANCODE_DOWN:
        g_pconfirm = 0, g_prestart_confirm = 0, g_pmsg[0] = 0;
        do g_psel = (g_psel + 1) % P_COUNT; while (!pause_item_on(g_psel));
        break;
    case SDL_SCANCODE_LEFT: case SDL_SCANCODE_LEFTBRACKET: {
        int cnt = joyride_guidance_brief_count();
        if (cnt > 1) g_plog_idx = (g_plog_idx - 1 + cnt) % cnt;
        break;
    }
    case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_RIGHTBRACKET: {
        int cnt = joyride_guidance_brief_count();
        if (cnt > 1) g_plog_idx = (g_plog_idx + 1) % cnt;
        break;
    }
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
        if (g_psel == P_CONTINUE) g_open = g_pause = 0;
        else if (g_psel == P_RESTART) {
            if (!g_prestart_confirm) {
                g_prestart_confirm = 1;
                snprintf(g_pmsg, sizeof g_pmsg, "Reset active mission & return to\nits starting payphone?\nEnter again to confirm.");
            } else {
                g_prestart_confirm = 0;
                g_want_restart = 1;
                g_open = g_pause = 0;
            }
        }
        else if (g_psel == P_SAVE) {
            int secs = joyride_savegame_mission_secs();
            if (secs >= 0 && !g_pconfirm) {                 /* a mission under way: say what is lost first */
                g_pconfirm = 1;
                snprintf(g_pmsg, sizeof g_pmsg, "The mission under way is not\nkept: it started %d min %02d s\nago. Enter again to save.",
                         secs / 60, secs % 60);
            } else {
                g_pconfirm = 0;
                joyride_savegame_save(g_pmsg, sizeof g_pmsg);
            }
        }
        else if (g_psel == P_END_LEVEL) g_open = g_pause = 0, g_quit = 1;
        else if (g_psel == P_QUIT_LAUNCHER) joyride_quit_to_os(0);
        else if (g_psel == P_EXIT_OS) joyride_quit_to_os(1);
        break;
    default: break;
    }
    request_redraw();
    return 1;
}

static void set_open(int on) {
    g_open = on;
    if (on) {
        joyride_pager_close();
        list_sizes();
        g_size_i = size_index(joyride_cfg.res_mode);
        g_tab_focus = 0;
        select_cat(g_cat);
        if (g_start_res_w < 0) g_start_res_w = joyride_cfg.res_w, g_start_res_h = joyride_cfg.res_h, g_start_hw = joyride_cfg.hwrender,
                               g_start_lang = joyride_cfg.language;
    }
    request_redraw();
}

static void change(int dir) {
    if (g_sel >= ITEM_CHEAT && g_sel <= ITEM_CHEAT_LAST) {
        if (joyride_game == 2) {
            joyride_cfg.cheats ^= 1u << (g_sel - ITEM_CHEAT);
        } else {
            joyride_cfg.gta1_cheats ^= 1u << (g_sel - ITEM_CHEAT);
            joyride_gta1_cheats_apply(joyride_pad_in_play());
        }
        joyride_config_save();
        return;
    }
    if (g_sel == ITEM_CAR_SWAP) {
        int m = joyride_gta1_cycle_car(dir);
        if (m == 0x25) joyride_toast("Vehicle: Tank!");
        else if (m >= 0) joyride_toast("Vehicle model %d", m);
        else joyride_toast("Get in a car first");
        return;
    }
    switch (g_sel) {
    case ITEM_VSYNC:
        joyride_cfg.vsync = !joyride_cfg.vsync;
        joyride_screen_vsync(joyride_cfg.vsync);
        joyride_config_save();
        break;
    case ITEM_FPS:
        joyride_cfg.fps = dir > 0 ? (joyride_cfg.fps == 30 ? 60 : joyride_cfg.fps == 60 ? 120 : 30)
                                  : (joyride_cfg.fps == 120 ? 60 : joyride_cfg.fps == 60 ? 30 : 120);
        joyride_config_save();
        break;
    case ITEM_LANGUAGE: {
        int n = (int)strlen(joyride_gta2_languages), k = 0;
        if (n < 2) break;
        for (int i = 0; i < n; i++) if (joyride_gta2_languages[i] == joyride_cfg.language) k = i;
        joyride_cfg.language = joyride_gta2_languages[(k + dir + n) % n];
        joyride_config_save();
        break;
    }
    case ITEM_RES:
        g_size_i = (g_size_i + dir + g_nmodes) % g_nmodes;
        apply_size();
        break;
    case ITEM_VIEW3D:
        joyride_cfg.view3d = (joyride_cfg.view3d + dir + JOYRIDE_VIEW_COUNT) % JOYRIDE_VIEW_COUNT;
        joyride_config_save();
        g_need_world_redraw = 1;
        break;
    case ITEM_FOV: {
        int n = (int)(sizeof k_fov_steps / sizeof *k_fov_steps), cur = 1;
        for (int i = 0; i < n; i++) if (k_fov_steps[i] == joyride_zoom_get_index()) { cur = i; break; }
        int next = (cur + dir + n) % n;
        joyride_zoom_set_index(k_fov_steps[next], 1);
        joyride_config_save();
        g_need_world_redraw = 1;
        break;
    }
    case ITEM_FILTER:
        joyride_cfg.filter = (joyride_cfg.filter + dir + JOYRIDE_FILTER_COUNT) % JOYRIDE_FILTER_COUNT;
        if (joyride_game != 2) joyride_texfilter_set(joyride_cfg.filter != JOYRIDE_FILTER_SHARP);   /* GTA2: the GPU's samples (d3d_sdlgpu.c) */
        joyride_config_save();
        break;
    case ITEM_RENDERER:
        if (!joyride_cfg.hwrender && !joyride_screen_hwrender()) break;   /* no GPU path here */
        joyride_cfg.hwrender = !joyride_cfg.hwrender;
        if (joyride_game != 2) joyride_hwrender = joyride_cfg.hwrender;   /* GTA2: when it next starts */
        joyride_config_save();
        break;
    case ITEM_HUD:
        joyride_cfg.hud = (joyride_cfg.hud + dir + 5) % 5;
        joyride_config_save();
        break;
    case ITEM_DRIVEBY:
        joyride_cfg.driveby = !joyride_cfg.driveby;
        joyride_config_save();
        break;
    case ITEM_RETRY:
        joyride_cfg.retry = !joyride_cfg.retry;
        joyride_config_save();
        break;
    case ITEM_TIMERS:
        joyride_cfg.timer_2x = !joyride_cfg.timer_2x;
        joyride_config_save();
        break;
    case ITEM_FORGIVING:
        joyride_cfg.forgiving = !joyride_cfg.forgiving;
        joyride_config_save();
        break;
    case ITEM_HEARTS:
        joyride_cfg.hearts = !joyride_cfg.hearts;
        joyride_config_save();
        break;
    case ITEM_SMASH_PROPS:
        joyride_cfg.smash_props = !joyride_cfg.smash_props;
        joyride_config_save();
        break;
    case ITEM_TRAMS:
        joyride_cfg.trams = !joyride_cfg.trams;
        joyride_config_save();
        break;
    case ITEM_CONTROLS:
        joyride_cfg.controls_modern = !joyride_cfg.controls_modern;
        joyride_controls_modern = joyride_cfg.controls_modern;
        joyride_config_save();
        break;
    case ITEM_HANDLING:
        joyride_cfg.handling = !joyride_cfg.handling;
        joyride_config_save();
        break;
    case ITEM_STEER_MODE:
        joyride_cfg.steer_mode = !joyride_cfg.steer_mode;
        joyride_config_save();
        break;
    case ITEM_STEER_ASSIST:
        joyride_cfg.steer_assist = !joyride_cfg.steer_assist;
        joyride_config_save();
        break;
    case ITEM_SMOOTH:
        joyride_cfg.smooth = !joyride_cfg.smooth;
        joyride_smooth = joyride_cfg.smooth;
        joyride_config_save();
        break;
    case ITEM_SCALING: {
        int n = 0;
        while (joyride_screen_scaling_name(n)) n++;
        joyride_cfg.scaling = (joyride_cfg.scaling + dir + n) % n;
        joyride_screen_scaling(joyride_cfg.scaling);
        joyride_config_save();
        break;
    }
    case ITEM_CRT:
        joyride_cfg.crt = (joyride_cfg.crt + dir + JOYRIDE_CRT_COUNT) % JOYRIDE_CRT_COUNT;
        joyride_config_save();
        break;
    case ITEM_VOODOO:
        joyride_cfg.voodoo = !joyride_cfg.voodoo;
        joyride_config_save();
        break;
    case ITEM_LIGHTING:
        joyride_cfg.lighting = (joyride_cfg.lighting + dir + JOYRIDE_LIGHT_COUNT) % JOYRIDE_LIGHT_COUNT;
        joyride_config_save();
        g_need_world_redraw = 1;
        break;
    case ITEM_DAY_NIGHT_MINS: {
        static const int k_mins[] = { 5, 10, 15, 20, 30, 45, 60 };
        int n = (int)(sizeof k_mins / sizeof *k_mins);
        int cur = 3;
        for (int i = 0; i < n; i++) if (k_mins[i] == joyride_cfg.day_night_mins) { cur = i; break; }
        joyride_cfg.day_night_mins = k_mins[(cur + dir + n) % n];
        joyride_config_save();
        break;
    }
    case ITEM_AIRPLAY:
        joyride_cfg.airplay = !joyride_cfg.airplay;
        joyride_screen_vsync(joyride_cfg.vsync);
        joyride_overlay_display_changed();
        joyride_config_save();
        break;
    case ITEM_RUMBLE:
        joyride_cfg.rumble = !joyride_cfg.rumble;
        joyride_config_save();
        break;
    case ITEM_RADAR:
        joyride_cfg.radar = (joyride_cfg.radar + dir + 3) % 3;
        joyride_config_save();
        break;
    case ITEM_GUIDANCE:
        joyride_cfg.guidance = !joyride_cfg.guidance;
        joyride_config_save();
        break;
    case ITEM_PITCH:
        joyride_cfg.pitch = (joyride_cfg.pitch + dir + 3) % 3;
        joyride_config_save();
        g_need_world_redraw = 1;
        break;
    case ITEM_LOOKAHEAD:
        joyride_cfg.lookahead = !joyride_cfg.lookahead;
        joyride_config_save();
        break;
    case ITEM_AUTOZOOM:
        joyride_cfg.autozoom = (joyride_cfg.autozoom + dir + JOYRIDE_AUTOZOOM_COUNT) % JOYRIDE_AUTOZOOM_COUNT;
        joyride_config_save();
        break;
    case ITEM_AIMASSIST:
        joyride_cfg.aimassist = (joyride_cfg.aimassist + dir + 3) % 3;
        joyride_config_save();
        break;
    case ITEM_COMBAT_HUD:
        joyride_cfg.combat_hud = !joyride_cfg.combat_hud;
        joyride_config_save();
        break;
    case ITEM_TAKEDOWNS:
        joyride_cfg.takedowns = !joyride_cfg.takedowns;
        joyride_config_save();
        break;
    case ITEM_AUDIO_CUES:
        joyride_cfg.audio_cues = !joyride_cfg.audio_cues;
        joyride_config_save();
        break;
    case ITEM_TAME_ALARMS:
        joyride_cfg.tame_alarms = !joyride_cfg.tame_alarms;
        joyride_config_save();
        break;
    case ITEM_MODS:
        joyride_cfg.mods = !joyride_cfg.mods;
        joyride_config_save();
        break;
    case ITEM_FULLSCREEN:
        joyride_cfg.fullscreen = !joyride_cfg.fullscreen;
        joyride_screen_fullscreen(joyride_cfg.fullscreen);
        joyride_config_save();
        break;
    case ITEM_DEBUG_RENDER:
        joyride_cfg.debug_render = !joyride_cfg.debug_render;
        joyride_config_save();
        g_need_world_redraw = 1;
        break;
    }
}

static void apply_size(void) {
    int mode = g_modes_list[g_size_i];
    int w = 0, h = 0;
    resolve_res_mode(mode, g_custom_w, g_custom_h, &w, &h);
    int changed = (mode != joyride_cfg.res_mode || w != joyride_cfg.res_w || h != joyride_cfg.res_h);
    joyride_cfg.res_mode = mode;
    joyride_cfg.res_w = w, joyride_cfg.res_h = h;
    joyride_config_save();
    if (changed && joyride_game != 2) {
        joyride_display_request(w, h);          /* GTA2: when it next starts (main.c) */
        g_need_world_redraw = 1;
    }
}

static int in_play(void) { return joyride_game == 2 ? joyride_gta2_in_play() : joyride_pad_in_play(); }

int joyride_overlay_key(int sc, int down, int repeat) {
    if (g_asking && !g_open && (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER || sc == SDL_SCANCODE_ESCAPE)) {
        if (!down) g_asking = 0;                 /* the answer: to the game, then the question is over */
        return 0;
    }
    if (sc == SDL_SCANCODE_ESCAPE && !g_open && in_play()) {   /* Esc in play: our pause menu */
        if (down && !repeat) joyride_pause_toggle();
        return 1;
    }
    if (sc == SDL_SCANCODE_F1) {
        if (down && !repeat && !g_pause) set_open(!g_open);
        return 1;
    }
    if (sc == SDL_SCANCODE_F6 && !g_open && in_play()) {   /* the game's pause key: ours */
        if (down && !repeat) joyride_pause_toggle();
        return 1;
    }
    if (!g_open) return 0;
    if (!down) return 0;                         /* key-ups reach the game: nothing stays held */
    if (g_pause) return pause_key(sc);
    int list[ITEM_COUNT], ns = 0;
    int n = build_cat_list(g_cat, list, &ns);
    int pos = 0;
    for (int k = 0; k < n; k++) if (list[k] == g_sel) { pos = k; break; }
    switch (sc) {
    case SDL_SCANCODE_ESCAPE: set_open(0); break;
    case SDL_SCANCODE_LEFTBRACKET:
        step_cat(-1);
        break;
    case SDL_SCANCODE_RIGHTBRACKET:
    case SDL_SCANCODE_TAB:
        step_cat(+1);
        break;
    case SDL_SCANCODE_UP:
        if (g_tab_focus) {
            g_tab_focus = 0;
            if (n > 0) g_sel = list[n - 1];
        } else if (pos == 0) {
            g_tab_focus = 1;
        } else if (n > 0) {
            g_sel = list[pos - 1];
        }
        break;
    case SDL_SCANCODE_DOWN:
        if (g_tab_focus) {
            g_tab_focus = 0;
            if (n > 0) g_sel = list[0];
        } else if (n > 0) {
            if (pos + 1 >= n) g_tab_focus = 1;
            else g_sel = list[pos + 1];
        }
        break;
    case SDL_SCANCODE_LEFT:
        if (g_tab_focus) step_cat(-1);
        else change(-1);
        break;
    case SDL_SCANCODE_RIGHT:
        if (g_tab_focus) step_cat(+1);
        else change(1);
        break;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
        if (g_tab_focus) {
            g_tab_focus = 0;
            if (n > 0) g_sel = list[0];
        } else if (g_sel == ITEM_RESUME) set_open(0);
        else if (g_sel == ITEM_QUIT_LAUNCHER) joyride_quit_to_os(0);
        else if (g_sel == ITEM_EXIT_OS) joyride_quit_to_os(1);
        else change(1);
        break;
    default: break;
    }
    request_redraw();
    return 1;
}

/* ---- drawing ------------------------------------------------------------- */

static void size_name(int i, char *out, size_t n) {
    int mode = (i >= 0 && i < g_nmodes) ? g_modes_list[i] : JOYRIDE_RES_AUTO;
    int mw = 0, mh = 0;
    resolve_res_mode(mode, g_custom_w, g_custom_h, &mw, &mh);
    switch (mode) {
    case JOYRIDE_RES_AUTO:
        snprintf(out, n, "Auto Full Screen (%dx%d)", mw, mh);
        break;
    case JOYRIDE_RES_SCALE1X:
        snprintf(out, n, "1x Base Full (%dx%d)", mw, mh);
        break;
    case JOYRIDE_RES_SCALE2X:
        snprintf(out, n, "2x Crisp Full (%dx%d)", mw, mh);
        break;
    case JOYRIDE_RES_SCALE3X:
        snprintf(out, n, "3x Sharp Full (%dx%d)", mw, mh);
        break;
    case JOYRIDE_RES_LAPTOP:
        snprintf(out, n, "2560x1600 (Laptop 16:10)");
        break;
    case JOYRIDE_RES_TV1080P:
        snprintf(out, n, "1920x1080 (1080p TV 16:9)");
        break;
    case JOYRIDE_RES_CLASSIC:
        snprintf(out, n, joyride_game == 2 ? "640x480 (Classic 4:3)" : "1024x768 (Classic 4:3)");
        break;
    default:
        snprintf(out, n, "%dx%d (Custom)", mw, mh);
        break;
    }
}

static int wrap_brief_lines(const char *src, int max_cols, char out[][48], int max_lines) {
    int n = 0;
    if (!src || !*src || max_cols < 8) return 0;
    if (max_cols > 47) max_cols = 47;
    const char *p = src;
    while (*p && n < max_lines) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        int len = 0, last_sp = -1;
        while (p[len] && p[len] != '\n' && len < max_cols) {
            if (p[len] == ' ') last_sp = len;
            len++;
        }
        int take = len;
        if (p[len] && p[len] != '\n' && last_sp > 0) take = last_sp;
        memcpy(out[n], p, (size_t)take);
        out[n][take] = 0;
        n++;
        p += take;
        if (*p == '\n') p++;
    }
    return n;
}

static void draw_pause(SDL_Renderer *r, float vw, float vh) {
    int rows = 0;
    for (int i = 0; i < P_COUNT; i++) rows += pause_item_visible(i);

    /* Dedicated top pinned slot for active mission objective (immune to ambient pager tips) */
    const char *pinned = (joyride_game == 2 || joyride_savegame_mission_secs() >= 0)
        ? joyride_guidance_pinned_brief() : NULL;
    char pin_lines[4][48];
    int n_pin = pinned ? wrap_brief_lines(pinned, 45, pin_lines, 4) : 0;

    /* Scrollable session pager history */
    int bcnt = joyride_guidance_brief_count();
    if (g_plog_idx >= bcnt) g_plog_idx = bcnt > 0 ? bcnt - 1 : 0;
    if (g_plog_idx < 0) g_plog_idx = 0;
    char hlines[5][48];
    int n_hist = 0;
    int hkind = JOYRIDE_BRIEF_MISSION;
    if (bcnt > 0) {
        const char *htxt = joyride_guidance_brief(g_plog_idx);
        hkind = joyride_guidance_brief_kind(g_plog_idx);
        n_hist = wrap_brief_lines(htxt, 45, hlines, 5);
    }

    int msg_lines = 0;
    if (g_pmsg[0]) {
        msg_lines = 1;
        for (const char *q = g_pmsg; *q; q++) if (*q == '\n') msg_lines++;
    }
    int32_t ch_score = 0, ch_goal = 0;
    int ch_mleft = 0, ch_mtot = 0;
    int has_ch_goal = (joyride_game == 1 && joyride_savegame_chapter_progress(&ch_score, &ch_goal, &ch_mleft, &ch_mtot) && ch_goal > 0);
    int wide = (n_pin > 0 || n_hist > 0 || has_ch_goal);
    const float pw = (wide ? 49 : 34) * 8.0f;
    float ph = (float)(rows * 14 + 44
                       + (has_ch_goal ? 16 : 0)
                       + (msg_lines ? msg_lines * 11 + 10 : 0)
                       + (n_pin ? n_pin * 11 + 24 : 0)
                       + (n_hist ? n_hist * 11 + 28 : 0));
    if (ph > vh - 10.0f) ph = vh - 10.0f;
    SDL_FRect panel = { (vw - pw) / 2, (vh - ph) / 2, pw, ph };
    SDL_SetRenderDrawColor(r, 14, 16, 24, 242);
    SDL_RenderFillRect(r, &panel);
    SDL_SetRenderDrawColor(r, 235, 200, 45, 255);
    SDL_RenderRect(r, &panel);
    float x = panel.x + 12, y = panel.y + 10;
    SDL_RenderDebugText(r, x, y, "PAUSED");
    y += 15;
    if (has_ch_goal) {
        int pct = ch_score >= ch_goal ? 100 : (int)((int64_t)(ch_score > 0 ? ch_score : 0) * 100 / ch_goal);
        char gline[64];
        if (ch_mtot > 0)
            snprintf(gline, sizeof gline, "Goal: $%d / $%d (%d%%)  Jobs:%d", (int)ch_score, (int)ch_goal, pct, ch_mleft);
        else
            snprintf(gline, sizeof gline, "Goal: $%d / $%d (%d%%)", (int)ch_score, (int)ch_goal, pct);
        SDL_SetRenderDrawColor(r, ch_score >= ch_goal ? 90 : 185, ch_score >= ch_goal ? 245 : 225, ch_score >= ch_goal ? 140 : 255, 255);
        SDL_RenderDebugText(r, x, y, gline);
        y += 14;
    } else {
        y += 3;
    }
    static const char *const label[P_COUNT] = { "Continue", "Restart Mission", "Save game", "End level", "Quit to Launcher", "Exit to Desktop" };
    int can = joyride_savegame_can_save();
    for (int i = 0; i < P_COUNT; i++, y += 14) {
        if (!pause_item_visible(i)) { y -= 14; continue; }
        if (i == g_psel) {
            SDL_FRect bar = { panel.x + 4, y - 3, pw - 8, 13 };
            SDL_SetRenderDrawColor(r, i == P_RESTART && g_prestart_confirm ? 110 : 78,
                                      i == P_RESTART && g_prestart_confirm ? 46 : 66, 12, 255);
            SDL_RenderFillRect(r, &bar);
        }
        int off = i == P_SAVE && !can;
        if (i == P_RESTART && g_prestart_confirm) SDL_SetRenderDrawColor(r, 255, 220, 95, 255);
        else SDL_SetRenderDrawColor(r, off ? 110 : 255, off ? 110 : 255, off ? 110 : 255, 255);
        SDL_RenderDebugText(r, x, y, i == P_SAVE && off && joyride_net_driveby() >= 0 ? "Save game (not online)" :
                                     i == P_SAVE && g_pconfirm ? "Save anyway" :
                                     i == P_RESTART && g_prestart_confirm ? "Confirm Restart Mission?" : label[i]);
    }
    if (g_pmsg[0]) {
        y += 6;
        SDL_SetRenderDrawColor(r, 235, 200, 45, 255);
        char lines[sizeof g_pmsg];                         /* the message, a line at a time */
        snprintf(lines, sizeof lines, "%s", g_pmsg);
        for (char *l = strtok(lines, "\n"); l; l = strtok(NULL, "\n"), y += 11) SDL_RenderDebugText(r, x, y, l);
    }
    /* Pinned Active Mission slot (top of brief panel) */
    if (n_pin > 0 && y + 22 < panel.y + panel.h) {
        y += 6;
        float box_h = (float)(n_pin * 11 + 16);
        if (y + box_h > panel.y + panel.h - 4.0f) box_h = panel.y + panel.h - 4.0f - y;
        SDL_FRect pbox = { panel.x + 8, y, pw - 16, box_h };
        SDL_SetRenderDrawColor(r, 36, 30, 12, 235);
        SDL_RenderFillRect(r, &pbox);
        SDL_SetRenderDrawColor(r, 235, 195, 50, 230);
        SDL_RenderRect(r, &pbox);
        SDL_SetRenderDrawColor(r, 255, 220, 75, 255);
        SDL_RenderDebugText(r, x, y + 3, "[MISSION] ACTIVE OBJECTIVE (PINNED)");
        float py = y + 14;
        for (int i = 0; i < n_pin && py + 8 < pbox.y + pbox.h; i++, py += 11) {
            SDL_SetRenderDrawColor(r, 252, 250, 240, 255);
            SDL_RenderDebugText(r, x, py, pin_lines[i]);
        }
        y = pbox.y + pbox.h + 2;
    }
    /* Scrollable Session Pager & Brief History */
    if (n_hist > 0 && y + 22 < panel.y + panel.h) {
        y += 5;
        SDL_SetRenderDrawColor(r, 75, 82, 105, 255);
        SDL_RenderLine(r, panel.x + 10, y, panel.x + pw - 10, y);
        y += 5;
        char hdr[64];
        const char *tag = (hkind == JOYRIDE_BRIEF_PAGER_TIP) ? "[PAGER TIP]" : "[MISSION]";
        if (bcnt > 1)
            snprintf(hdr, sizeof hdr, "%s  %d/%d  (</>: Scroll Log)", tag, g_plog_idx + 1, bcnt);
        else
            snprintf(hdr, sizeof hdr, "%s  Session Pager Log (1/1)", tag);
        if (hkind == JOYRIDE_BRIEF_PAGER_TIP)
            SDL_SetRenderDrawColor(r, 110, 235, 155, 255);
        else
            SDL_SetRenderDrawColor(r, 235, 200, 65, 255);
        SDL_RenderDebugText(r, x, y, hdr);
        y += 12;
        for (int i = 0; i < n_hist && y + 8 < panel.y + panel.h; i++, y += 11) {
            SDL_SetRenderDrawColor(r, 220, 226, 236, 255);
            SDL_RenderDebugText(r, x, y, hlines[i]);
        }
    }
}

void joyride_overlay_draw(uint32_t *bgra, int w, int h) {
    if (!g_open || w < 320 || h < 200) return;
    SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_ARGB8888, bgra, w * 4);
    if (!s) return;
    SDL_Renderer *r = SDL_CreateSoftwareRenderer(s);
    if (!r) { SDL_DestroySurface(s); return; }

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    if (g_pause) {
        float fk = (float)h / 300.0f;
        if (fk < 1.0f) fk = 1.0f;
        if (420.0f * fk > (float)w) fk = (float)w / 420.0f;
        if (fk < 1.0f) fk = 1.0f;
        float vw = (float)w / fk, vh = (float)h / fk;
        SDL_SetRenderScale(r, fk, fk);
        SDL_SetRenderDrawColor(r, 0, 0, 0, 150);
        SDL_RenderFillRect(r, NULL);
        draw_pause(r, vw, vh);
        SDL_RenderPresent(r);
        SDL_DestroyRenderer(r);
        SDL_DestroySurface(s);
        return;
    }

    /* the lines first, to size the panel by the longest */
    enum { LABEL_COL = 19 };                          /* characters before the values */
    char labels[ITEM_COUNT][32], vals[ITEM_COUNT][64];
    int cw, ch;
    joyride_display_current(&cw, &ch);
    for (int i = 0; i < ITEM_COUNT; i++) {
        char *label = labels[i], *val = vals[i];
        label[0] = val[0] = 0;
        switch (i) {
        case ITEM_RES:
            snprintf(label, 32, "Resolution");
            size_name(g_size_i, val, 64);
            break;
        case ITEM_VIEW3D:
            snprintf(label, 32, "3D perspective");
            snprintf(val, 64, "%s", joyride_view3d_label(joyride_cfg.view3d));
            break;
        case ITEM_FOV:
            snprintf(label, 32, "View area (FOV)");
            snprintf(val, 64, "%s", fov_label(joyride_zoom_get_index()));
            break;
        case ITEM_FULLSCREEN:
            snprintf(label, 32, "Fullscreen");
            snprintf(val, 64, "%s", joyride_cfg.fullscreen ? "yes" : "no");
            break;
        case ITEM_SCALING:
            snprintf(label, 32, "Scaling");
            snprintf(val, 64, "%s", joyride_screen_scaling_label(joyride_cfg.scaling));
            break;
        case ITEM_CRT:
            snprintf(label, 32, "CRT / Scanlines");
            if (joyride_cfg.airplay && joyride_cfg.crt >= JOYRIDE_CRT_TRINITRON)
                snprintf(val, 64, "%s (4:2:0 AirPlay)", joyride_crt_label(joyride_cfg.crt));
            else
                snprintf(val, 64, "%s", joyride_crt_label(joyride_cfg.crt));
            break;
        case ITEM_VOODOO:
            snprintf(label, 32, "3dfx Voodoo");
            snprintf(val, 64, "%s", joyride_cfg.voodoo ? "on (16-bit Glide DAC)" : "off");
            break;
        case ITEM_LIGHTING:
            snprintf(label, 32, "City lighting");
            if (joyride_cfg.lighting == JOYRIDE_LIGHT_AUTO) {
                float tod = joyride_lighting_tod();
                int mins_tot = (int)floorf(tod * 1440.0f) % 1440;
                snprintf(val, 64, "Auto (%02d:%02d)", mins_tot / 60, mins_tot % 60);
            } else {
                snprintf(val, 64, "%s", joyride_lighting_label(joyride_cfg.lighting));
            }
            break;
        case ITEM_DAY_NIGHT_MINS:
            snprintf(label, 32, "Day-Night cycle");
            snprintf(val, 64, "%d min / 24h", joyride_cfg.day_night_mins);
            break;
        case ITEM_AIRPLAY:
            snprintf(label, 32, "AirPlay / TV mode");
            snprintf(val, 64, "%s", joyride_cfg.airplay ? "on (1080p + low lag)" : "off");
            break;
        case ITEM_RENDERER:
            snprintf(label, 32, "Renderer");
            snprintf(val, 64, "%s", joyride_cfg.hwrender ? "GPU" : joyride_screen_hwrender() ? "software (as released)" : "software (no GPU here)");
            break;
        case ITEM_FILTER:
            snprintf(label, 32, "Textures");
            if (joyride_game == 2) {
                if (g_start_hw || joyride_cfg.filter == JOYRIDE_FILTER_BILINEAR)
                    snprintf(val, 64, "%s", joyride_filter_label(joyride_cfg.filter));
                else
                    snprintf(val, 64, "%s (GPU only)", joyride_filter_label(joyride_cfg.filter));
            } else {
                if (joyride_cfg.filter == JOYRIDE_FILTER_SHARP) snprintf(val, 64, "sharp");
                else if (joyride_texfilter == 2) snprintf(val, 64, "%s", joyride_filter_label(joyride_cfg.filter));
                else snprintf(val, 64, "bilinear (CPU)");
            }
            break;
        case ITEM_FPS:
            snprintf(label, 32, "Frame rate");
            if (joyride_cfg.fps == 30) snprintf(val, 64, "30 (the game's)");
            else {
                uint64_t ns = joyride_screen_frame_ns();
                int hz = ns ? (int)(1000000000ull / ns) : 0;
                if (hz && hz < joyride_cfg.fps) snprintf(val, 64, "%d (display: %d)", joyride_cfg.fps, hz >= 60 ? 60 : 30);
                else snprintf(val, 64, "%d, smoothed", joyride_cfg.fps);
            }
            break;
        case ITEM_VSYNC:
            snprintf(label, 32, "V-Sync");
            snprintf(val, 64, "%s", joyride_cfg.airplay ? "locked 60 Hz (AirPlay)" : joyride_cfg.vsync ? "on" : "off (may tear)");
            break;
        case ITEM_LANGUAGE:
            snprintf(label, 32, "Language");
            snprintf(val, 64, "%s", language_name(joyride_cfg.language));
            break;
        case ITEM_SMOOTH:
            snprintf(label, 32, "Motion");
            snprintf(val, 64, "%s", joyride_cfg.smooth ? "smooth" : "as released (23 fps)");
            break;
        case ITEM_HUD:
            snprintf(label, 32, "HUD size");
            if (!joyride_cfg.hwrender) snprintf(val, 64, "as released (GPU only)");
            else if (!joyride_cfg.hud) snprintf(val, 64, "auto (x%d)", joyride_screen_hud_scale(ch));
            else snprintf(val, 64, "x%d", joyride_cfg.hud);
            break;
        case ITEM_CONTROLS:
            snprintf(label, 32, "Controller");
            snprintf(val, 64, "%s", joyride_cfg.controls_modern ? "modern (twin stick)" : "classic (tank)");
            break;
        case ITEM_HANDLING:
            snprintf(label, 32, "Car handling");
            if (joyride_game != 2 && joyride_net_driveby() >= 0) snprintf(val, 64, "classic (online)");
            else snprintf(val, 64, "%s", joyride_cfg.handling ? "modern (analog + grip)" : "classic (1997)");
            break;
        case ITEM_STEER_MODE:
            snprintf(label, 32, "Car steering");
            snprintf(val, 64, "%s", joyride_cfg.steer_mode ? "screen-relative" : "hood (classic)");
            break;
        case ITEM_STEER_ASSIST:
            snprintf(label, 32, "Road-grid assist");
            snprintf(val, 64, "%s", joyride_cfg.steer_assist ? "on" : "off");
            break;
        case ITEM_RUMBLE:
            snprintf(label, 32, "DS4 feedback");
            snprintf(val, 64, "%s", joyride_cfg.rumble ? "rumble + lightbar" : "off");
            break;
        case ITEM_RADAR:
            snprintf(label, 32, "Corner radar");
            snprintf(val, 64, "%s", joyride_radar_label(joyride_cfg.radar));
            break;
        case ITEM_GUIDANCE:
            snprintf(label, 32, "Mission beacons");
            snprintf(val, 64, "%s", joyride_cfg.guidance ? "on" : "off");
            break;
        case ITEM_PITCH:
            snprintf(label, 32, "Camera pitch");
            snprintf(val, 64, "%s", joyride_pitch_label(joyride_cfg.pitch));
            break;
        case ITEM_LOOKAHEAD:
            snprintf(label, 32, "Look-ahead");
            snprintf(val, 64, "%s", joyride_cfg.lookahead ? "on" : "off");
            break;
        case ITEM_AUTOZOOM:
            snprintf(label, 32, "Speed zoom");
            snprintf(val, 64, "%s", joyride_autozoom_label(joyride_cfg.autozoom));
            break;
        case ITEM_AIMASSIST:
            snprintf(label, 32, "Aim assist");
            snprintf(val, 64, "%s", joyride_aimassist_label(joyride_cfg.aimassist));
            break;
        case ITEM_COMBAT_HUD:
            snprintf(label, 32, "Combat HUD/wheel");
            snprintf(val, 64, "%s", joyride_cfg.combat_hud ? "on" : "off");
            break;
        case ITEM_TAKEDOWNS:
            snprintf(label, 32, "Cop takedowns");
            snprintf(val, 64, "%s", joyride_cfg.takedowns ? "on" : "off");
            break;
        case ITEM_AUDIO_CUES:
            snprintf(label, 32, "Threat cues");
            snprintf(val, 64, "%s", joyride_cfg.audio_cues ? "on" : "off");
            break;
        case ITEM_TAME_ALARMS:
            snprintf(label, 32, "Tame alarms");
            snprintf(val, 64, "%s", joyride_cfg.tame_alarms ? "on (short & soft)" : "off (1997 loud)");
            break;
        case ITEM_MODS: {
            snprintf(label, 32, "Mods folder");
            if (!joyride_cfg.mods) snprintf(val, 64, "off");
            else {
                int mc = joyride_mods_count();
                if (mc > 0) snprintf(val, 64, "on (%d file%s)", mc, mc == 1 ? "" : "s");
                else snprintf(val, 64, "on (empty)");
            }
            break;
        }
        case ITEM_DRIVEBY:
            snprintf(label, 32, "Drive-bys");
            if (joyride_net_driveby() >= 0)                  /* a network game: the host's */
                snprintf(val, 64, "%s (host's rule)", joyride_net_driveby() ? "always" : "like in the game");
            else snprintf(val, 64, "%s", joyride_cfg.driveby ? "always" : "like in the game");
            break;
        case ITEM_RETRY:
            snprintf(label, 32, "Retry missions");
            snprintf(val, 64, "%s", joyride_cfg.retry ? "yes" : "no (a failed one is lost)");
            break;
        case ITEM_TIMERS:
            snprintf(label, 32, "Mission timers");
            if (joyride_net_driveby() >= 0) snprintf(val, 64, "1x (online)");
            else snprintf(val, 64, "%s", joyride_cfg.timer_2x ? "2x (< 3 min)" : "1x (original)");
            break;
        case ITEM_FORGIVING:
            snprintf(label, 32, "Forgiving busts");
            snprintf(val, 64, "%s", joyride_cfg.forgiving ? "on (keep gear/mult)" : "off (classic wipe)");
            break;
        case ITEM_HEARTS:
            snprintf(label, 32, "5-heart health");
            if (joyride_net_driveby() >= 0) snprintf(val, 64, "off (online)");
            else snprintf(val, 64, "%s", joyride_cfg.hearts ? "on (5 hearts + roll)" : "off (1-hit lethal)");
            break;
        case ITEM_SMASH_PROPS:
            snprintf(label, 32, "Breakable poles");
            if (joyride_net_driveby() >= 0) snprintf(val, 64, "off (online)");
            else snprintf(val, 64, "%s", joyride_cfg.smash_props ? "on (GTA 2 style)" : "off (1997 brick)");
            break;
        case ITEM_TRAMS:
            snprintf(label, 32, "San Andreas trams");
            if (joyride_net_driveby() >= 0) snprintf(val, 64, "off (online)");
            else snprintf(val, 64, "%s", joyride_cfg.trams ? "on (restored)" : "off (cut)");
            break;
        case ITEM_CAR_SWAP:
            snprintf(label, 32, "Cycle vehicle");
            if (joyride_net_driveby() >= 0) snprintf(val, 64, "off (online)");
            else if (joyride_pad_in_play() && MEM32(0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u + 0xA4u) != 2)
                snprintf(val, 64, "swap (incl. Tank)");
            else snprintf(val, 64, "drive a car first");
            break;
        case ITEM_DEBUG_RENDER:
            snprintf(label, 32, "Debug overlays");
            snprintf(val, 64, "%s", joyride_cfg.debug_render ? "on" : "off");
            break;
        case ITEM_RESUME:
            snprintf(label, 32, "Resume Game");
            break;
        case ITEM_QUIT_LAUNCHER:
            snprintf(label, 32, "Quit to Launcher");
            break;
        case ITEM_EXIT_OS:
            snprintf(label, 32, "Exit to Desktop");
            break;
        default:
            if (i >= ITEM_CHEAT && i <= ITEM_CHEAT_LAST) {
                int ci = i - ITEM_CHEAT;
                const char *cl = joyride_game == 2 ? joyride_gta2_cheat_label(ci) : joyride_gta1_cheat_label(ci);
                if (cl) {
                    uint32_t bits = joyride_game == 2 ? joyride_cfg.cheats : joyride_cfg.gta1_cheats;
                    snprintf(label, 32, "%s", cl);
                    if (joyride_game != 2 && joyride_net_driveby() >= 0) snprintf(val, 64, "off (online)");
                    else snprintf(val, 64, "%s", bits & (1u << ci) ? "on" : "off");
                }
            }
            break;
        }
    }
    for (int i = 0; i < ITEM_COUNT; i++) {                /* GTA2: what waits for its next start, said */
        if (!restart_only(i) || !vals[i][0]) continue;
        int changed = i == ITEM_RES ? (joyride_cfg.res_w != g_start_res_w || joyride_cfg.res_h != g_start_res_h)
                    : i == ITEM_LANGUAGE ? joyride_cfg.language != g_start_lang
                    : joyride_cfg.hwrender != g_start_hw;
        if (changed)
            strncat(vals[i], " (next start)", 63 - strlen(vals[i]));
    }

    /* Build active category item list + bottom session actions */
    int vis_idx[ITEM_COUNT], n_set = 0;
    int vis_n = build_cat_list(g_cat, vis_idx, &n_set);
    int sel_pos = 0;
    for (int v = 0; v < vis_n; v++) if (vis_idx[v] == g_sel) { sel_pos = v; break; }

    /* Fixed, TV/desktop-friendly virtual canvas with generous row padding */
    const float pw = 548.0f;
    const float ph = 336.0f;
    float fk = (float)h / (ph + 24.0f);
    if ((pw + 24.0f) * fk > (float)w) fk = (float)w / (pw + 24.0f);
    if (fk < 1.0f) fk = 1.0f;
    float vw = (float)w / fk, vh = (float)h / fk;

    SDL_SetRenderScale(r, fk, fk);
    SDL_SetRenderDrawColor(r, 4, 6, 12, 178);
    SDL_RenderFillRect(r, NULL);

    SDL_FRect panel = { (vw - pw) * 0.5f, (vh - ph) * 0.5f, pw, ph };
    SDL_SetRenderDrawColor(r, 15, 18, 28, 246);
    SDL_RenderFillRect(r, &panel);
    SDL_SetRenderDrawColor(r, 232, 196, 48, 255);
    SDL_RenderRect(r, &panel);

    /* Top Title Bar */
    SDL_FRect hdr = { panel.x + 1.0f, panel.y + 1.0f, pw - 2.0f, 24.0f };
    SDL_SetRenderDrawColor(r, 24, 29, 44, 255);
    SDL_RenderFillRect(r, &hdr);
    SDL_SetRenderDrawColor(r, 245, 210, 62, 255);
    SDL_RenderDebugText(r, panel.x + 12.0f, panel.y + 9.0f, "JOYRIDE SETTINGS");
    int ps = joyride_pad_is_playstation();
    const char *tab_hint = ps ? "L1 / R1: Switch Category" : "Tab / [ ]: Switch Category";
    SDL_SetRenderDrawColor(r, 152, 166, 194, 255);
    SDL_RenderDebugText(r, panel.x + pw - (float)((int)strlen(tab_hint) * 8) - 12.0f, panel.y + 9.0f, tab_hint);

    /* 6-Tab Category Strip */
    int active_cats[CAT_COUNT], n_cats = 0;
    for (int c = 0; c < CAT_COUNT; c++) if (cat_has_items(c)) active_cats[n_cats++] = c;
    if (n_cats < 1) { active_cats[0] = 0; n_cats = 1; }
    float tab_y = panel.y + 29.0f;
    float tab_h = 20.0f;
    float tab_gap = 4.0f;
    float tab_w = (pw - 20.0f - (float)(n_cats - 1) * tab_gap) / (float)n_cats;
    for (int t = 0; t < n_cats; t++) {
        int c = active_cats[t];
        int is_cur = (c == g_cat);
        SDL_FRect tb = { panel.x + 10.0f + (float)t * (tab_w + tab_gap), tab_y, tab_w, tab_h };
        if (is_cur) {
            SDL_SetRenderDrawColor(r, g_tab_focus ? 92 : 56, g_tab_focus ? 78 : 48, g_tab_focus ? 18 : 16, 255);
            SDL_RenderFillRect(r, &tb);
            SDL_SetRenderDrawColor(r, 245, 210, 60, 255);
            SDL_RenderRect(r, &tb);
            SDL_FRect uline = { tb.x + 1.0f, tb.y + tb.h - 2.0f, tb.w - 2.0f, 2.0f };
            SDL_RenderFillRect(r, &uline);
            SDL_SetRenderDrawColor(r, 255, 242, 185, 255);
        } else {
            SDL_SetRenderDrawColor(r, 22, 26, 38, 255);
            SDL_RenderFillRect(r, &tb);
            SDL_SetRenderDrawColor(r, 58, 66, 90, 230);
            SDL_RenderRect(r, &tb);
            SDL_SetRenderDrawColor(r, 175, 184, 204, 255);
        }
        int tl = (int)strlen(k_cat_tab[c]);
        float tx = tb.x + (tb.w - (float)(tl * 8)) * 0.5f;
        if (tx < tb.x + 3.0f) tx = tb.x + 3.0f;
        SDL_RenderDebugText(r, tx, tb.y + 6.0f, k_cat_tab[c]);
    }

    /* Category Section Header Banner */
    float sec_y = tab_y + tab_h + 7.0f;
    SDL_FRect accent = { panel.x + 12.0f, sec_y + 1.0f, 3.0f, 12.0f };
    SDL_SetRenderDrawColor(r, 240, 200, 50, 255);
    SDL_RenderFillRect(r, &accent);
    SDL_SetRenderDrawColor(r, 232, 238, 250, 255);
    SDL_RenderDebugText(r, panel.x + 20.0f, sec_y + 3.0f, k_cat_title[g_cat]);

    /* Viewport-fitted scrolling row window */
    const float list_top = sec_y + 18.0f;
    const float foot_h = 34.0f;
    const float list_bot = panel.y + ph - foot_h - 4.0f;
    const float row_h = 18.0f;
    int max_vis = (int)((list_bot - list_top) / row_h);
    if (max_vis < 6) max_vis = 6;
    if (g_tab_focus) {
        g_scroll = 0;
    } else {
        if (sel_pos < g_scroll) g_scroll = sel_pos;
        if (sel_pos >= g_scroll + max_vis) g_scroll = sel_pos - max_vis + 1;
    }
    if (g_scroll > vis_n - max_vis) g_scroll = vis_n - max_vis;
    if (g_scroll < 0) g_scroll = 0;
    int scroll_end = g_scroll + max_vis;
    if (scroll_end > vis_n) scroll_end = vis_n;

    if (vis_n > max_vis) {
        char sc_buf[32];
        snprintf(sc_buf, sizeof sc_buf, "%s %d-%d / %d %s",
                 g_scroll > 0 ? "^" : " ", g_scroll + 1, scroll_end, vis_n,
                 scroll_end < vis_n ? "v" : " ");
        SDL_SetRenderDrawColor(r, 235, 200, 55, 255);
        SDL_RenderDebugText(r, panel.x + pw - (float)((int)strlen(sc_buf) * 8) - 12.0f, sec_y + 3.0f, sc_buf);
    }

    SDL_SetRenderDrawColor(r, 52, 62, 86, 255);
    SDL_RenderLine(r, panel.x + 10.0f, list_top - 3.0f, panel.x + pw - 10.0f, list_top - 3.0f);

    /* Render rows with subtle striping, crisp dividers, and right-aligned chips/toggles */
    float ry = list_top;
    for (int v = g_scroll; v < scroll_end; v++, ry += row_h) {
        int i = vis_idx[v];
        int is_sel = (!g_tab_focus && i == g_sel);
        int is_action = (i == ITEM_RESUME || i == ITEM_QUIT_LAUNCHER || i == ITEM_EXIT_OS);

        /* Subtle divider above session actions */
        if (i == ITEM_RESUME && v > g_scroll) {
            SDL_SetRenderDrawColor(r, 86, 94, 120, 220);
            SDL_RenderLine(r, panel.x + 14.0f, ry - 1.0f, panel.x + pw - 14.0f, ry - 1.0f);
        }

        SDL_FRect row_rect = { panel.x + 10.0f, ry, pw - 20.0f, row_h - 1.0f };
        if (is_sel) {
            SDL_SetRenderDrawColor(r, 84, 70, 18, 240);
            SDL_RenderFillRect(r, &row_rect);
            SDL_FRect sbar = { row_rect.x, row_rect.y, 3.0f, row_rect.h };
            SDL_SetRenderDrawColor(r, 250, 212, 55, 255);
            SDL_RenderFillRect(r, &sbar);
        } else if ((v & 1) == 1) {
            SDL_SetRenderDrawColor(r, 255, 255, 255, 11);
            SDL_RenderFillRect(r, &row_rect);
        }
        /* Delicate bottom row divider */
        SDL_SetRenderDrawColor(r, 42, 50, 70, 140);
        SDL_RenderLine(r, row_rect.x + 2.0f, ry + row_h - 1.0f, row_rect.x + row_rect.w - 2.0f, ry + row_h - 1.0f);

        /* Left label */
        if (i == ITEM_EXIT_OS) SDL_SetRenderDrawColor(r, 255, 145, 135, 255);
        else if (is_action) SDL_SetRenderDrawColor(r, 245, 220, 130, 255);
        else if (is_sel) SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
        else SDL_SetRenderDrawColor(r, 214, 222, 236, 255);
        SDL_RenderDebugText(r, row_rect.x + 10.0f, ry + 5.0f, labels[i]);

        /* Right-aligned styled value chip / toggle pill */
        if (vals[i][0]) {
            int is_on  = (!strcmp(vals[i], "on") || !strcmp(vals[i], "yes"));
            int is_off = (!strcmp(vals[i], "off") || !strcmp(vals[i], "no"));
            char chip[80];
            if (is_on) snprintf(chip, sizeof chip, "ON");
            else if (is_off) snprintf(chip, sizeof chip, "OFF");
            else if (is_sel) snprintf(chip, sizeof chip, "< %s >", vals[i]);
            else snprintf(chip, sizeof chip, "%s", vals[i]);

            float cw_px = (float)((int)strlen(chip) * 8 + 14);
            float max_cw = pw * 0.56f;
            if (cw_px > max_cw) cw_px = max_cw;
            SDL_FRect cbox = { row_rect.x + row_rect.w - cw_px - 6.0f, ry + 2.0f, cw_px, row_h - 5.0f };

            if (is_on) {
                SDL_SetRenderDrawColor(r, 20, 76, 46, 245);
                SDL_RenderFillRect(r, &cbox);
                SDL_SetRenderDrawColor(r, 80, 232, 145, 255);
                SDL_RenderRect(r, &cbox);
                SDL_SetRenderDrawColor(r, 205, 255, 225, 255);
            } else if (is_off) {
                SDL_SetRenderDrawColor(r, 32, 36, 50, 240);
                SDL_RenderFillRect(r, &cbox);
                SDL_SetRenderDrawColor(r, 102, 112, 136, 230);
                SDL_RenderRect(r, &cbox);
                SDL_SetRenderDrawColor(r, 165, 174, 192, 255);
            } else {
                SDL_SetRenderDrawColor(r, is_sel ? 42 : 24, is_sel ? 38 : 30, is_sel ? 22 : 44, 240);
                SDL_RenderFillRect(r, &cbox);
                SDL_SetRenderDrawColor(r, is_sel ? 245 : 88, is_sel ? 208 : 102, is_sel ? 60 : 134, 240);
                SDL_RenderRect(r, &cbox);
                SDL_SetRenderDrawColor(r, is_sel ? 255 : 230, is_sel ? 232 : 206, is_sel ? 120 : 100, 255);
            }
            SDL_RenderDebugText(r, cbox.x + 7.0f, cbox.y + 3.0f, chip);
        } else if (is_action) {
            const char *act_chip = (i == ITEM_RESUME) ? "ENTER" : "QUIT";
            float cw_px = (float)((int)strlen(act_chip) * 8 + 12);
            SDL_FRect cbox = { row_rect.x + row_rect.w - cw_px - 6.0f, ry + 2.0f, cw_px, row_h - 5.0f };
            SDL_SetRenderDrawColor(r, i == ITEM_EXIT_OS ? 76 : 36, i == ITEM_EXIT_OS ? 26 : 42, i == ITEM_EXIT_OS ? 28 : 58, 235);
            SDL_RenderFillRect(r, &cbox);
            SDL_SetRenderDrawColor(r, i == ITEM_EXIT_OS ? 235 : 155, i == ITEM_EXIT_OS ? 95 : 175, i == ITEM_EXIT_OS ? 95 : 205, 220);
            SDL_RenderRect(r, &cbox);
            SDL_SetRenderDrawColor(r, 245, 245, 250, 255);
            SDL_RenderDebugText(r, cbox.x + 6.0f, cbox.y + 3.0f, act_chip);
        }
    }

    /* Contextual Bottom Footer Bar */
    SDL_FRect foot = { panel.x + 1.0f, panel.y + ph - foot_h, pw - 2.0f, foot_h - 1.0f };
    SDL_SetRenderDrawColor(r, 20, 24, 36, 255);
    SDL_RenderFillRect(r, &foot);
    SDL_SetRenderDrawColor(r, 64, 74, 102, 255);
    SDL_RenderLine(r, foot.x, foot.y, foot.x + foot.w, foot.y);

    const char *desc = "Changes apply live and save automatically to enhanced-joyride.cfg.";
    if (g_tab_focus) desc = "Left/Right: switch category  |  Down/Enter: edit settings";
    else if (g_sel == ITEM_LIGHTING) desc = "Static Day/Dusk/Night presets or automatic 24h dynamic cycle.";
    else if (g_sel == ITEM_DAY_NIGHT_MINS) desc = "Real-time minutes per full 24h loop when Lighting is Auto.";
    else if (g_sel == ITEM_VIEW3D) desc = "V / L3: toggle Classic Top-Down, 3dSen 3rd-Person, or 1st-Person.";
    else if (g_sel == ITEM_DEBUG_RENDER) desc = "Diagnostic overlays & wireframes (off by default).";
    else if (g_sel == ITEM_RETRY) desc = "Keep failed payphone contracts available with 10s quick-retry.";
    else if (g_sel == ITEM_TAKEDOWNS) desc = "Wreck or arrest pursuing cop cruisers/officers to drop wanted heads.";
    else if (g_sel == ITEM_AUTOZOOM) desc = "Speed-scaled camera pullback: fast zoom-out, gentle zoom-in.";
    else if (g_sel == ITEM_QUIT_LAUNCHER || g_sel == ITEM_EXIT_OS) desc = "Press Enter / Cross to quit cleanly back to OS.";

    SDL_SetRenderDrawColor(r, 212, 220, 236, 255);
    SDL_RenderDebugText(r, panel.x + 12.0f, foot.y + 6.0f, desc);
    SDL_SetRenderDrawColor(r, 138, 152, 178, 255);
    SDL_RenderDebugText(r, panel.x + 12.0f, foot.y + 19.0f,
        ps ? "L1/R1: Tab   Up/Dn: Select   L/R: Change   Cross: Toggle   Circle: Close"
           : "Tab/[ ]: Tab   Up/Dn: Select   L/R: Change   Enter: Toggle   Esc/F1: Close");

    SDL_RenderPresent(r);
    SDL_DestroyRenderer(r);
    SDL_DestroySurface(s);
}

/* ---- the frame's safe point ------------------------------------------------ */

/* GTA2's (gta2_hooks.c, as a frame starts): the game held while the
 * settings are open, as GTA's */
void joyride_overlay_hold_point(void) {
    if (!g_open) return;
    joyride_game_hold(1);
    g_in_hold = 1;
    g_dirty = 1;
    while (g_open) {
        hle_screen_pump();
        if (g_dirty) {
            g_dirty = 0;
            joyride_screen_refresh();
        } else {
            SDL_Delay(4);
        }
    }
    g_in_hold = 0;
    joyride_game_hold(0);
    if (g_quit) {                                  /* the pause menu's Quit: the game's Esc, its question */
        g_quit = 0, g_asking = 1;
        joyride_screen_key(SDL_SCANCODE_ESCAPE, 1);
        joyride_screen_key(SDL_SCANCODE_ESCAPE, 0);
        g_asking = 1;
    }
}

/* Spliced into the frame limiter (0x47DC80): between two frames of play,
 * the machine held. Applies a new screen size, and holds the game while
 * the overlay is open (the window keeps being pumped and redrawn; timer
 * callbacks wait, so the game's clock stops too). */
void joyride_safe_point(void) {
    joyride_display_apply();
    if (g_open) {
        joyride_game_hold(1);                      /* its sound, timers and clock too (mss.c) */
        g_in_hold = 1;
        g_dirty = 1;
        while (g_open) {
            hle_screen_pump();
            if (joyride_display_pending() || g_need_world_redraw) {
                g_need_world_redraw = 0;
                joyride_display_apply();
                joyride_smooth_redraw_paused();
                g_dirty = 1;
            }
            if (g_dirty) {
                g_dirty = 0;
                joyride_screen_refresh();
            } else {
                SDL_Delay(4);
            }
        }
        g_in_hold = 0;
        joyride_game_hold(0);
        joyride_display_apply();
    }
    if (g_want_restart) {
        g_want_restart = 0;
        char rmsg[128] = "";
        if (joyride_savegame_restart_mission(rmsg, sizeof rmsg))
            joyride_toast("%s", rmsg[0] ? rmsg : "Mission restarted");
        else if (rmsg[0])
            joyride_toast("%s", rmsg);
    }
    if (g_quit) {                                  /* the pause menu's Quit: the game's Esc, its question */
        g_quit = 0, g_asking = 1;
        joyride_screen_key(SDL_SCANCODE_ESCAPE, 1);
        g_asking = 1;                              /* (the key-up of our own Esc is not the answer) */
        joyride_screen_key(SDL_SCANCODE_ESCAPE, 0);
        g_asking = 1;
    }
    joyride_smooth_wait();                         /* frames between steps (smooth.c) */
}
