/*
 * gbh.c - GTA2's renderer, d3ddll.dll's 42 exports (the gbh_ API and four
 * helpers), as joyride answers them.
 *
 * GTA2 loads its renderer by name (registry Screen\rendername) and takes
 * each function with GetProcAddress. modules.c hands it these instead of
 * the lifted DLL's: each one runs joyride's own version where there is one
 * (gbh_native[]) and otherwise the lifted original, which stays loaded (it
 * is also what the native one is checked against: JOYRIDE_GBH=lifted runs
 * it alone). JOYRIDE_GBH_TRACE=1 prints each call with its arguments, the
 * first few hundred of each.
 *
 * All are stdcall; the argument counts are the DLL's own (its `ret n`).
 *
 * Always in between: gbh_BeginScene and gbh_EndScene, for joyride's zoom.
 * GTA2's camera is an object (its address at 0x5E3CC4) the game projects
 * the city with (0x0046BC70): a point at height z lands at
 * scale (+0x60) * x / (C - z + h) + centre (+0x70, +0x74), h its height
 * (+0xA0, 1.0 on foot, more as a car speeds up); the blocks it draws are
 * picked by it too, so a higher camera shows more of the city, with its
 * own perspective, and nothing missing at the edges. The game sets them
 * each step; the zoom changes them for the frame being drawn (BeginScene)
 * and puts the game's back after it (EndScene), so the game's own logic
 * never sees it: further out, the camera higher; closer in, the scale
 * bigger. The levels are joyride's (display.c, + and -, as GTA1's), eased
 * in over about a third of a second; and a screen wider than 4:3 is drawn
 * as 4:3 is up and down, with more city sideways.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "win32hle.h"
#include "joyride_hle.h"

typedef struct {
    const char *name;
    int argc;
    void (*native)(void);       /* joyride's, or NULL: the lifted one */
    uint32_t lifted;            /* its address in the lifted d3ddll.dll */
    unsigned calls;
} gbh_fn;

#define GBH_FUNCS(X) \
    X(ConvertColourBank, 1) X(DrawLine, 5) X(MakeScreenTable, 3) X(SetShadeTableA, 5) \
    X(gbh_AddLight, 1) X(gbh_AssignPalette, 2) X(gbh_BeginLevel, 0) X(gbh_BeginScene, 0) \
    X(gbh_BlitBuffer, 6) X(gbh_BlitImage, 7) X(gbh_CloseDLL, 0) X(gbh_CloseScreen, 1) \
    X(gbh_Convert16BitGraphic, 2) X(gbh_ConvertColour, 3) X(gbh_DrawFlatRect, 2) X(gbh_DrawQuad, 4) \
    X(gbh_DrawQuadClipped, 5) X(gbh_DrawTile, 4) X(gbh_DrawTilePart, 4) X(gbh_DrawTriangle, 4) \
    X(gbh_EndLevel, 0) X(gbh_EndScene, 0) X(gbh_FreeImageTable, 0) X(gbh_FreePalette, 1) \
    X(gbh_FreeTexture, 1) X(gbh_GetGlobals, 0) X(gbh_GetUsedCache, 1) X(gbh_Init, 1) \
    X(gbh_InitDLL, 1) X(gbh_InitImageTable, 1) X(gbh_LoadImage, 1) X(gbh_LockTexture, 1) \
    X(gbh_Plot, 4) X(gbh_PrintBitmap, 1) X(gbh_RegisterPalette, 2) X(gbh_RegisterTexture, 5) \
    X(gbh_ResetLights, 0) X(gbh_SetAmbient, 1) X(gbh_SetCamera, 4) X(gbh_SetColourDepth, 0) \
    X(gbh_SetWindow, 4) X(gbh_UnlockTexture, 1)

enum {
#define X(n, a) F_##n,
    GBH_FUNCS(X)
#undef X
    F_COUNT
};

static gbh_fn g_fn[F_COUNT] = {
#define X(n, a) { #n, a, NULL, 0, 0 },
    GBH_FUNCS(X)
#undef X
};

static int g_trace = -1, g_lifted_only = -1;

/* ---- the zoom ---- */
#define CAMERA_PTR 0x5E3CC4u
#define CAM_SCALE  0x60u                        /* 16.14: screen pixels a block at distance 1 */
#define CAM_CX     0x70u                        /* the screen's centre: its size, halved */
#define CAM_CY     0x74u
#define CAM_HEIGHT 0xA0u                        /* 16.14: the camera, above */
#define GROUND     6.0f                         /* 8 - the street's level (2): its distance, less the height */
static float g_zoom = 1.0f;                     /* how much bigger the street is drawn, eased */
static uint32_t g_cam, g_saved_h, g_saved_s;
static float g_drawn_t = 1.0f;                  /* the frame being drawn: how much bigger */
static int g_zoomed;

/* how much bigger the street is drawn, for a camera: the zoom, and the
 * screen's shape. GTA2 scales its view to the screen's width (scale = 567 x
 * width / 640): a wider screen than 4:3 would show less of the city, up and
 * down. The same as 4:3 up and down instead, and more of it sideways. */
float joyride_gta2_zoom_t(uint32_t cam) {
    float w = 2.0f * (float)(int32_t)MEM32(cam + CAM_CX), h = 2.0f * (float)(int32_t)MEM32(cam + CAM_CY);
    float t = g_zoom;
    if (h > 0 && w / h > 4.0f / 3.0f) t *= (4.0f / 3.0f) / (w / h);
    return t;
}
/* a camera's height for that: higher, further out (the street at distance
 * GROUND + h comes out t times as big at (GROUND + h) / t) */
uint32_t joyride_gta2_zoom_height(uint32_t h, float t) {
    float hh = (float)(int32_t)h / 16384.0f;
    return (uint32_t)(int32_t)(((GROUND + hh) / t - GROUND) * 16384.0f);
}

static void zoom_begin(void) {
    float az = joyride_autozoom_factor();
    float az2 = 1.0f - (1.0f - az) * 0.55f;              /* GTA2 has mild native speed zoom; add gentle extra pull-back */
    float want = joyride_zoom_level() * az2;
    if (want < 0.45f) want = 0.45f;
    g_zoom += (want - g_zoom) * 0.3f;
    if (g_zoom > want * 0.995f && g_zoom < want * 1.005f) g_zoom = want;
    g_cam = MEM32(CAMERA_PTR);
    g_zoomed = 0, g_drawn_t = 1.0f;
    if (!g_cam) return;
    float t = joyride_gta2_zoom_t(g_cam);
    if (t > 0.999f && t < 1.001f) return;
    g_saved_h = MEM32(g_cam + CAM_HEIGHT), g_saved_s = MEM32(g_cam + CAM_SCALE);
    g_drawn_t = t;
    if (t > 1) {                                         /* closer: the picture bigger (the camera lower would meet roofs) */
        MEM32(g_cam + CAM_SCALE) = (uint32_t)(int32_t)((float)(int32_t)g_saved_s * t);
    } else {                                             /* further: the camera higher (the game draws more city for it) */
        MEM32(g_cam + CAM_HEIGHT) = joyride_gta2_zoom_height(g_saved_h, t);
    }
    g_zoomed = 1;
}
/* the frame being drawn: how much bigger than the game's own camera (1 out
 * of a scene, or not zoomed) */
float joyride_gta2_drawn_t(void) { return g_zoomed && g_cam == MEM32(CAMERA_PTR) ? g_drawn_t : 1.0f; }
static void zoom_end(void) {
    if (g_zoomed && g_cam == MEM32(CAMERA_PTR)) MEM32(g_cam + CAM_HEIGHT) = g_saved_h, MEM32(g_cam + CAM_SCALE) = g_saved_s;
    g_zoomed = 0, g_drawn_t = 1.0f;
}

/* ---- frames between steps: the camera ----
 * Drawn from +0x98, +0x9C (where it is, 16.14 blocks: the projection,
 * 0x0046BBF0, takes a point less these) and +0xA0 (its height). The values
 * each of the game's own frames had are kept, the last two; a frame between
 * steps (gta2_hooks.c) is drawn from the camera t of the way from the one
 * before to the last, as the sprites are, and the game's put back after. */
static const uint32_t k_cam_off[3] = { 0x98u, 0x9Cu, CAM_HEIGHT };
static int32_t g_cprev[3], g_ccur[3], g_csaved[3];
static uint32_t g_cstep, g_cpstep, g_ccam;
static int g_cmoved;
static float g_look2_x, g_look2_y;
static uint32_t g_look2_step;
static float g_drawn2_cam[3];
static int g_drawn2_valid;

int joyride_gta2_drawn_cam(float out[3]) {
    if (!g_drawn2_valid || !out) return 0;
    out[0] = g_drawn2_cam[0], out[1] = g_drawn2_cam[1], out[2] = g_drawn2_cam[2];
    return 1;
}

static void cam_in(void) {
    uint32_t cam = MEM32(CAMERA_PTR);
    g_cmoved = 0;
    if (!cam) { g_drawn2_valid = 0; return; }
    int32_t raw[3];
    for (int k = 0; k < 3; k++) raw[k] = (int32_t)MEM32(cam + k_cam_off[k]);
    uint32_t step = MEM32(0x5E5BF8u);
    if (joyride_gta2_lerp_t >= 0) step = joyride_gta2_lerp_step;

    int can_lerp = 0;
    if (joyride_gta2_lerp_t >= 0) {
        if (joyride_gta2_lerp_real && (step != g_cstep || cam != g_ccam)) {
            memcpy(g_cprev, g_ccur, sizeof g_cprev);
            memcpy(g_ccur, raw, sizeof g_ccur);
            g_cpstep = cam == g_ccam ? g_cstep : 0, g_cstep = step, g_ccam = cam;
        }
        if (cam == g_ccam && step == g_cstep && g_cpstep + 1 == step) {
            int32_t dx = g_ccur[0] - g_cprev[0], dy = g_ccur[1] - g_cprev[1];
            if (dx <= 4 * 16384 && dx >= -4 * 16384 && dy <= 4 * 16384 && dy >= -4 * 16384) can_lerp = 1;
        }
    } else if (step != g_cstep || cam != g_ccam) {
        memcpy(g_cprev, g_ccur, sizeof g_cprev);
        memcpy(g_ccur, raw, sizeof g_ccur);
        g_cpstep = cam == g_ccam ? g_cstep : 0, g_cstep = step, g_ccam = cam;
    }

    if (step != g_look2_step) {
        g_look2_step = step;
        uint32_t pl = joyride_gta2_player();
        uint32_t ped = (pl >= 0x10000u && pl < 0x7F000000u) ? MEM32(pl + 0x168u) : 0;
        uint32_t spr = (ped >= 0x10000u && ped < 0x7F000000u) ? MEM32(ped + 0x80u) : 0;
        int on_foot = spr >= 0x10000u && spr < 0x7F000000u && MEM32(spr + 8u) == ped;
        if (joyride_cfg.lookahead && !on_foot && g_cpstep + 1 == step) {
            float dx = (float)(g_ccur[0] - g_cprev[0]), dy = (float)(g_ccur[1] - g_cprev[1]);
            float sp = hypotf(dx, dy);
            if (sp < 2.5f * 16384.0f) {
                float tx = dx * 4.5f, ty = dy * 4.5f;
                float mag = hypotf(tx, ty), max_l = 2.1f * 16384.0f;
                if (mag > max_l) { tx *= max_l / mag; ty *= max_l / mag; }
                g_look2_x += (tx - g_look2_x) * 0.14f;
                g_look2_y += (ty - g_look2_y) * 0.14f;
            }
        } else {
            g_look2_x *= 0.85f;
            g_look2_y *= 0.85f;
            if (fabsf(g_look2_x) < 64.0f) g_look2_x = 0.0f;
            if (fabsf(g_look2_y) < 64.0f) g_look2_y = 0.0f;
        }
    }

    float lx = joyride_cfg.lookahead ? g_look2_x : 0.0f;
    float ly = joyride_cfg.lookahead ? g_look2_y : 0.0f;
    if (can_lerp || lx != 0.0f || ly != 0.0f) {
        float t = can_lerp ? joyride_gta2_lerp_t : 1.0f;
        for (int k = 0; k < 3; k++) g_csaved[k] = raw[k];
        int32_t nx = (can_lerp ? (g_cprev[0] + (int32_t)((float)(g_ccur[0] - g_cprev[0]) * t)) : raw[0]) + (int32_t)lx;
        int32_t ny = (can_lerp ? (g_cprev[1] + (int32_t)((float)(g_ccur[1] - g_cprev[1]) * t)) : raw[1]) + (int32_t)ly;
        int32_t nh = can_lerp ? (g_cprev[2] + (int32_t)((float)(g_ccur[2] - g_cprev[2]) * t)) : raw[2];
        MEM32(cam + k_cam_off[0]) = (uint32_t)nx;
        MEM32(cam + k_cam_off[1]) = (uint32_t)ny;
        MEM32(cam + k_cam_off[2]) = (uint32_t)nh;
        g_ccam = cam;
        g_cmoved = 1;
    }
    g_drawn2_cam[0] = (float)(int32_t)MEM32(cam + 0x98u) / 16384.0f;
    g_drawn2_cam[1] = (float)(int32_t)MEM32(cam + 0x9Cu) / 16384.0f;
    g_drawn2_cam[2] = (float)(int32_t)MEM32(cam + CAM_HEIGHT) / 16384.0f;
    g_drawn2_valid = 1;
}
/* JOYRIDE_GTA2_LERP_TRACE=1: each frame's time, step, t and the camera's
 * place it is drawn from (x, y in blocks): x should move by about the
 * same each frame while walking one way */
static void cam_trace(void) {
    static int on = -1;
    if (on < 0) on = getenv("JOYRIDE_GTA2_LERP_TRACE") && atoi(getenv("JOYRIDE_GTA2_LERP_TRACE"));
    uint32_t cam = MEM32(CAMERA_PTR);
    if (!on || !cam) return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[lerp] %.1f step %u t %.2f %s x %.4f y %.4f\n", ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6, joyride_gta2_lerp_step,
            joyride_gta2_lerp_t, joyride_gta2_lerp_real ? "game" : "ours", (int32_t)MEM32(cam + 0x98) / 16384.0, (int32_t)MEM32(cam + 0x9C) / 16384.0);
}
static void cam_out(void) {
    uint32_t cam = MEM32(CAMERA_PTR);
    if (g_cmoved && cam == g_ccam)
        for (int k = 0; k < 3; k++) MEM32(cam + k_cam_off[k]) = (uint32_t)g_csaved[k];
    g_cmoved = 0;
}

static void call(int i) {
    gbh_fn *f = &g_fn[i];
    if (g_trace < 0) g_trace = getenv("JOYRIDE_GBH_TRACE") && atoi(getenv("JOYRIDE_GBH_TRACE"));
    uint32_t a[8] = { 0 };
    for (int k = 0; k < f->argc; k++) a[k] = A32(k);
    if (g_trace && f->calls < 300) {
        fprintf(stderr, "[gbh] %s(", f->name);
        for (int k = 0; k < f->argc; k++) fprintf(stderr, "%s0x%X", k ? ", " : "", a[k]);
        fprintf(stderr, ")\n");
    }
    f->calls++;
    if (i == F_gbh_BeginScene) joyride_gta2_frame_start(), cam_in(), cam_trace(), zoom_begin();   /* the radio's requests, the cheats (gta2.c) */
    if (f->native) { f->native(); return; }                  /* it RETs itself */
    uint32_t eax = f->lifted ? hle_call_guest(f->lifted, f->argc, a) : 0;
    if (i == F_gbh_EndScene) zoom_end(), cam_out();
    RET(eax, f->argc);
}

#define X(n, a) static void p_##n(void) { call(F_##n); }
GBH_FUNCS(X)
#undef X

static const win32hle_shim g_shims[] = {
#define X(n, a) { "joyride:" #n, p_##n },
    GBH_FUNCS(X)
#undef X
    { NULL, NULL }
};

/* modules.c, GetProcAddress on d3ddll.dll: the export `name`, at `lifted`
 * in the lifted DLL; what GTA2 is given for it */
uint32_t joyride_gbh_export(const char *name, uint32_t lifted) {
    if (g_lifted_only < 0) g_lifted_only = getenv("JOYRIDE_GBH") && !strcmp(getenv("JOYRIDE_GBH"), "lifted");
    if (g_trace < 0) g_trace = getenv("JOYRIDE_GBH_TRACE") && atoi(getenv("JOYRIDE_GBH_TRACE"));
    if (g_lifted_only) return lifted;
    int between = g_trace || !strcmp(name, "gbh_BeginScene") || !strcmp(name, "gbh_EndScene");
    for (int i = 0; i < F_COUNT; i++) if (g_fn[i].native && !strcmp(g_fn[i].name, name)) between = 1;
    if (!between) return lifted;                             /* nothing to do in between: the DLL's own */
    static int registered;
    if (!registered) registered = 1, win32hle_register(g_shims);
    for (int i = 0; i < F_COUNT; i++)
        if (!strcmp(g_fn[i].name, name)) {
            g_fn[i].lifted = lifted;
            char n[80];
            snprintf(n, sizeof n, "joyride:%s", name);
            return hle_resolve(n);
        }
    return lifted;
}
