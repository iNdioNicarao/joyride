/*
 * joyride - the window, input and presenter, on SDL3 and SDL_GPU.
 *
 * Replaces pcrecomp win32hle's screen.c (SDL2) behind the same host-facing
 * interface (hle_screen_open, hle_screen_pump, hle_screen_desktop and the
 * frame hook). The game draws into DirectDraw surfaces in memory; each shown
 * frame is converted to BGRA8, uploaded to a GPU texture and blitted, scaled,
 * onto the window's swapchain with SDL_BlitGPUTexture. SDL_GPU picks Vulkan,
 * Metal or Direct3D 12 for the platform. No shaders are involved yet.
 *
 * Scaling: sharp (nearest to an integer multiple, then linear
 * to the window: crisp pixels without uneven ones), smooth (linear),
 * nearest, integer (largest whole multiple that fits, black around).
 * F1: the settings overlay (src/platform/overlay.c), which holds these and
 * the screen size and texture filtering. F11 or Alt+Enter: fullscreen. Closing the window asks the game to quit
 * (WM_CLOSE); asking again quits outright.
 *
 * The key tables (vk_of, scan_of) follow screen.c's.
 */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_icon.h"
#include "joyride_hle.h"

#define WM_CLOSE       0x0010u
#define WM_MOUSEMOVE   0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u
#define WM_MBUTTONDOWN 0x0207u
#define WM_MBUTTONUP   0x0208u

/* the hooks screen.c defined for hosts; kept so the interface is the same */
void (*hle_screen_frame_hook)(const uint8_t *px, int w, int h, int pitch, int bpp);
int  (*hle_screen_key_hook)(int sdl_scancode, int down);
void (*hle_screen_poll_hook)(void);
int  (*hle_screen_cursor_hook)(void);
int  (*hle_screen_compose_hook)(const uint8_t *px16, int pitch, int w, int h, uint32_t *out);
int  (*hle_screen_overlay_hook)(const uint8_t *px16, int pitch, int w, int h,
                                uint32_t *ov, int *dx, int *dy, int *dw, int *dh);

int joyride_flipping;                    /* set by joyride's Flip around its hle_dd_mark */

enum { MODE_SHARP, MODE_SMOOTH, MODE_NEAREST, MODE_INTEGER, MODE_COUNT };
static const char *const k_modes[MODE_COUNT] = { "sharp", "smooth", "nearest", "integer" };
static const char *const k_mode_labels[MODE_COUNT] = {
    "integer-sharp (full screen)",
    "smooth (full screen)",
    "raw pixels (full screen)",
    "strict integer (boxed)"
};

static int g_headless, g_fullscreen, g_mode = MODE_SHARP, g_close_asked;
static SDL_Window *g_win;
static SDL_GPUDevice *g_gpu;
static SDL_GPUTexture *g_tex, *g_pre;    /* the frame; sharp mode's integer-scaled copy */
static SDL_GPUTransferBuffer *g_upload;
static int g_tw, g_th, g_pw, g_ph;       /* sizes they were made at */
static int g_src_w, g_src_h;             /* the game's picture */
static SDL_FRect g_dst;                  /* where it went, in window pixels */
static unsigned g_shown_seq = ~0u;
static uint32_t g_last_present;
static pthread_t g_video_thread;
static int g_max_fps = -1;
static uint64_t g_last_flip_ns;
static int g_force;                      /* the next present shows the frame even if unchanged */

/* ---- keys -------------------------------------------------------------- */

static int vk_of(SDL_Scancode s) {
    if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z) return 'A' + (s - SDL_SCANCODE_A);
    if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9) return '1' + (s - SDL_SCANCODE_1);
    if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12) return 0x70 + (s - SDL_SCANCODE_F1);
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_9) return 0x61 + (s - SDL_SCANCODE_KP_1);
    switch (s) {
    case SDL_SCANCODE_0: return '0';
    case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0D;
    case SDL_SCANCODE_ESCAPE: return 0x1B;
    case SDL_SCANCODE_BACKSPACE: return 0x08;
    case SDL_SCANCODE_TAB: return 0x09;
    case SDL_SCANCODE_SPACE: return 0x20;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 0x12;
    case SDL_SCANCODE_PAUSE: return 0x13;
    case SDL_SCANCODE_CAPSLOCK: return 0x14;
    case SDL_SCANCODE_PAGEUP: return 0x21;
    case SDL_SCANCODE_PAGEDOWN: return 0x22;
    case SDL_SCANCODE_END: return 0x23;
    case SDL_SCANCODE_HOME: return 0x24;
    case SDL_SCANCODE_LEFT: return 0x25;
    case SDL_SCANCODE_UP: return 0x26;
    case SDL_SCANCODE_RIGHT: return 0x27;
    case SDL_SCANCODE_DOWN: return 0x28;
    case SDL_SCANCODE_INSERT: return 0x2D;
    case SDL_SCANCODE_DELETE: return 0x2E;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x6A;
    case SDL_SCANCODE_KP_PLUS: return 0x6B;
    case SDL_SCANCODE_KP_MINUS: return 0x6D;
    case SDL_SCANCODE_KP_PERIOD: return 0x6E;
    case SDL_SCANCODE_KP_DIVIDE: return 0x6F;
    case SDL_SCANCODE_SEMICOLON: return 0xBA;
    case SDL_SCANCODE_EQUALS: return 0xBB;
    case SDL_SCANCODE_COMMA: return 0xBC;
    case SDL_SCANCODE_MINUS: return 0xBD;
    case SDL_SCANCODE_PERIOD: return 0xBE;
    case SDL_SCANCODE_SLASH: return 0xBF;
    case SDL_SCANCODE_GRAVE: return 0xC0;
    case SDL_SCANCODE_LEFTBRACKET: return 0xDB;
    case SDL_SCANCODE_BACKSLASH: return 0xDC;
    case SDL_SCANCODE_RIGHTBRACKET: return 0xDD;
    case SDL_SCANCODE_APOSTROPHE: return 0xDE;
    default: return 0;
    }
}

/* the PC/AT set-1 scan code, which lParam carries */
static uint32_t scan_of(SDL_Scancode s) {
    static const uint8_t t[SDL_SCANCODE_COUNT] = {
        [SDL_SCANCODE_ESCAPE] = 0x01, [SDL_SCANCODE_1] = 2, [SDL_SCANCODE_2] = 3, [SDL_SCANCODE_3] = 4, [SDL_SCANCODE_4] = 5,
        [SDL_SCANCODE_5] = 6, [SDL_SCANCODE_6] = 7, [SDL_SCANCODE_7] = 8, [SDL_SCANCODE_8] = 9, [SDL_SCANCODE_9] = 10,
        [SDL_SCANCODE_0] = 11, [SDL_SCANCODE_MINUS] = 12, [SDL_SCANCODE_EQUALS] = 13, [SDL_SCANCODE_BACKSPACE] = 14,
        [SDL_SCANCODE_TAB] = 15, [SDL_SCANCODE_Q] = 16, [SDL_SCANCODE_W] = 17, [SDL_SCANCODE_E] = 18, [SDL_SCANCODE_R] = 19,
        [SDL_SCANCODE_T] = 20, [SDL_SCANCODE_Y] = 21, [SDL_SCANCODE_U] = 22, [SDL_SCANCODE_I] = 23, [SDL_SCANCODE_O] = 24,
        [SDL_SCANCODE_P] = 25, [SDL_SCANCODE_LEFTBRACKET] = 26, [SDL_SCANCODE_RIGHTBRACKET] = 27, [SDL_SCANCODE_RETURN] = 28,
        [SDL_SCANCODE_LCTRL] = 29, [SDL_SCANCODE_A] = 30, [SDL_SCANCODE_S] = 31, [SDL_SCANCODE_D] = 32, [SDL_SCANCODE_F] = 33,
        [SDL_SCANCODE_G] = 34, [SDL_SCANCODE_H] = 35, [SDL_SCANCODE_J] = 36, [SDL_SCANCODE_K] = 37, [SDL_SCANCODE_L] = 38,
        [SDL_SCANCODE_SEMICOLON] = 39, [SDL_SCANCODE_APOSTROPHE] = 40, [SDL_SCANCODE_GRAVE] = 41, [SDL_SCANCODE_LSHIFT] = 42,
        [SDL_SCANCODE_BACKSLASH] = 43, [SDL_SCANCODE_Z] = 44, [SDL_SCANCODE_X] = 45, [SDL_SCANCODE_C] = 46, [SDL_SCANCODE_V] = 47,
        [SDL_SCANCODE_B] = 48, [SDL_SCANCODE_N] = 49, [SDL_SCANCODE_M] = 50, [SDL_SCANCODE_COMMA] = 51, [SDL_SCANCODE_PERIOD] = 52,
        [SDL_SCANCODE_SLASH] = 53, [SDL_SCANCODE_RSHIFT] = 54, [SDL_SCANCODE_LALT] = 56, [SDL_SCANCODE_SPACE] = 57,
        [SDL_SCANCODE_CAPSLOCK] = 58, [SDL_SCANCODE_F1] = 59, [SDL_SCANCODE_F2] = 60, [SDL_SCANCODE_F3] = 61, [SDL_SCANCODE_F4] = 62,
        [SDL_SCANCODE_F5] = 63, [SDL_SCANCODE_F6] = 64, [SDL_SCANCODE_F7] = 65, [SDL_SCANCODE_F8] = 66, [SDL_SCANCODE_F9] = 67,
        [SDL_SCANCODE_F10] = 68, [SDL_SCANCODE_F11] = 87, [SDL_SCANCODE_F12] = 88, [SDL_SCANCODE_HOME] = 71, [SDL_SCANCODE_UP] = 72,
        [SDL_SCANCODE_PAGEUP] = 73, [SDL_SCANCODE_LEFT] = 75, [SDL_SCANCODE_RIGHT] = 77, [SDL_SCANCODE_END] = 79,
        [SDL_SCANCODE_DOWN] = 80, [SDL_SCANCODE_PAGEDOWN] = 81, [SDL_SCANCODE_INSERT] = 82, [SDL_SCANCODE_DELETE] = 83 };
    return (unsigned)s < SDL_SCANCODE_COUNT ? t[s] : 0;
}

/* ---- frames ------------------------------------------------------------ */

/* The game's pixels as BGRA8 (what a little-endian XRGB frame already is). */
static int convert_to(uint32_t *out, const uint8_t *px, int w, int h, int pitch, int bpp, const uint32_t *pal) {
    for (int y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t)y * (size_t)pitch;
        uint32_t *o = out + (size_t)y * (size_t)w;
        switch (bpp) {
        case 32:                                 /* the hardware renderer's key: see-through */
        {
            const uint32_t *src = (const uint32_t *)row;
            int x = 0;
#ifdef __ARM_NEON
            uint32x4_t vkey = vdupq_n_u32(JOYRIDE_KEY);
            uint32x4_t valpha = vdupq_n_u32(0xFF000000u);
            for (; x + 4 <= w; x += 4) {
                uint32x4_t v = vld1q_u32(src + x);
                uint32x4_t m = vceqq_u32(v, vkey);
                uint32x4_t a = vorrq_u32(v, valpha);
                vst1q_u32(o + x, vbicq_u32(a, m));
            }
#endif
            for (; x < w; x++) {
                uint32_t c = src[x];
                o[x] = c == JOYRIDE_KEY ? 0 : c | 0xFF000000u;
            }
            break;
        }
        case 24:
            for (int x = 0; x < w; x++)
                o[x] = 0xFF000000u | (uint32_t)row[3 * x + 2] << 16 | (uint32_t)row[3 * x + 1] << 8 | row[3 * x];
            break;
        case 16:
            for (int x = 0; x < w; x++) {
                uint32_t c = ((const uint16_t *)row)[x];
                uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
                o[x] = 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
            }
            break;
        case 8:                                  /* the palette's PALETTEENTRYs: red, green, blue, flags */
            for (int x = 0; x < w; x++) {
                uint32_t c = pal ? pal[row[x]] : row[x] * 0x010101u;
                o[x] = 0xFF000000u | (c & 0xFFu) << 16 | (c & 0xFF00u) | (c >> 16 & 0xFFu);
            }
            break;
        default:
            return 0;
        }
    }
    return 1;
}


static SDL_GPUTexture *make_tex(int w, int h, SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo ti = {
        .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
        .usage = usage, .width = (Uint32)w, .height = (Uint32)h,
        .layer_count_or_depth = 1, .num_levels = 1, .sample_count = SDL_GPU_SAMPLECOUNT_1,
    };
    return SDL_CreateGPUTexture(g_gpu, &ti);
}

static int ensure_resources(int w, int h) {
    if (g_tex && g_tw == w && g_th == h) return 1;
    if (g_tex) SDL_ReleaseGPUTexture(g_gpu, g_tex);
    if (g_upload) SDL_ReleaseGPUTransferBuffer(g_gpu, g_upload);
    g_tex = make_tex(w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);   /* cleared by the hw path */
    SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)(w * h * 4) };
    g_upload = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
    g_tw = w, g_th = h;
    if (!g_tex || !g_upload) { fprintf(stderr, "[screen] GPU resources: %s\n", SDL_GetError()); return 0; }
    return 1;
}

/* Where the picture goes in a sw x sh swapchain, for the scaling mode. */
static void place(int w, int h, int sw, int sh) {
    if (w <= 0 || h <= 0 || sw <= 0 || sh <= 0) { g_dst = (SDL_FRect){ 0, 0, (float)sw, (float)sh }; return; }
    double sx = (double)sw / (double)w, sy = (double)sh / (double)h;
    if (g_mode != MODE_INTEGER && fabs(sx - sy) <= 0.03 * fmax(sx, sy)) {
        /* Aspect ratios match within ~3% (e.g. 854x480 on 1920x1080): snap edge-to-edge full screen */
        g_dst = (SDL_FRect){ 0.0f, 0.0f, (float)sw, (float)sh };
        return;
    }
    double s = fmin(sx, sy);
    if (g_mode == MODE_INTEGER && s >= 1.0) s = floor(s);
    g_dst.w = (float)floor(w * s), g_dst.h = (float)floor(h * s);
    g_dst.x = (float)floor((sw - g_dst.w) / 2), g_dst.y = (float)floor((sh - g_dst.h) / 2);
}

/* The menus on a screen that is not 4:3: the player's wide picture
 * (backdrop.c) fills the window behind them, cropped about its middle to
 * the window's shape; the menu is drawn over it as ever. Made a texture
 * the first time it is needed. */
static SDL_GPUTexture *g_back;
static int g_back_w, g_back_h, g_back_tried;
static int backdrop_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *swap, int sw, int sh, int w, int h) {
    if (w != 640 || h != 480) return 0;                  /* menus only: in play the picture fills the window */
    if (abs(sw * 3 - sh * 4) <= sh / 50) return 0;       /* 4:3 already */
    if (!g_back && !g_back_tried) {
        g_back_tried = 1;
        const uint8_t *px;
        int bw, bh;
        if (!joyride_backdrop(&px, &bw, &bh)) return 0;
        SDL_GPUTexture *t = make_tex(bw, bh, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        SDL_GPUTransferBufferCreateInfo ti = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)bw * (Uint32)bh * 4 };
        SDL_GPUTransferBuffer *tb = t ? SDL_CreateGPUTransferBuffer(g_gpu, &ti) : NULL;
        uint8_t *map = tb ? SDL_MapGPUTransferBuffer(g_gpu, tb, false) : NULL;
        if (!map) {
            if (tb) SDL_ReleaseGPUTransferBuffer(g_gpu, tb);
            if (t) SDL_ReleaseGPUTexture(g_gpu, t);
            return 0;
        }
        memcpy(map, px, (size_t)bw * bh * 4);
        SDL_UnmapGPUTransferBuffer(g_gpu, tb);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureTransferInfo src = { .transfer_buffer = tb, .pixels_per_row = (Uint32)bw, .rows_per_layer = (Uint32)bh };
        SDL_GPUTextureRegion dst = { .texture = t, .w = (Uint32)bw, .h = (Uint32)bh, .d = 1 };
        SDL_UploadToGPUTexture(cp, &src, &dst, false);
        SDL_EndGPUCopyPass(cp);
        SDL_ReleaseGPUTransferBuffer(g_gpu, tb);
        g_back = t, g_back_w = bw, g_back_h = bh;
    }
    if (!g_back) return 0;
    double s = fmax((double)sw / g_back_w, (double)sh / g_back_h);   /* covers the window */
    double cw = sw / s, ch = sh / s;
    SDL_GPUBlitInfo bi;
    SDL_zero(bi);
    bi.source.texture = g_back;
    bi.source.x = (Uint32)((g_back_w - cw) / 2), bi.source.y = (Uint32)((g_back_h - ch) / 2);
    bi.source.w = (Uint32)cw, bi.source.h = (Uint32)ch;
    bi.destination.texture = swap, bi.destination.w = (Uint32)sw, bi.destination.h = (Uint32)sh;
    bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
    bi.filter = SDL_GPU_FILTER_LINEAR;
    SDL_BlitGPUTexture(cmd, &bi);
    return 1;
}

/* The intro movie on a screen that is not 4:3: the game puts it, 320 x 200
 * doubled, at rows 40..440 of its 640 x 480 (0x44B160: SmackToBuffer at
 * y 20). Just that is shown, as large as the window's height lets it, and
 * around it the movie itself, blurred: the frame halved down to a few
 * pixels and stretched back over the window, so the sides take each
 * scene's colours (BMG's dark blue, DMA's white) as it plays. */
#define AMB_N 5
static SDL_GPUTexture *g_amb[AMB_N + 1];
static int g_amb_w[AMB_N + 1], g_amb_h[AMB_N + 1], g_amb_ok = -1;
static void blit_rect(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *src, SDL_FRect s, SDL_GPUTexture *dst, SDL_FRect d, int clear) {
    SDL_GPUBlitInfo bi;
    SDL_zero(bi);
    bi.source.texture = src;
    bi.source.x = (Uint32)s.x, bi.source.y = (Uint32)s.y, bi.source.w = (Uint32)s.w, bi.source.h = (Uint32)s.h;
    bi.destination.texture = dst;
    bi.destination.x = (Uint32)d.x, bi.destination.y = (Uint32)d.y, bi.destination.w = (Uint32)d.w, bi.destination.h = (Uint32)d.h;
    bi.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
    bi.clear_color = (SDL_FColor){ 0, 0, 0, 1 };
    bi.filter = SDL_GPU_FILTER_LINEAR;
    SDL_BlitGPUTexture(cmd, &bi);
}
static int movie_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph, int w, int h,
                      SDL_GPUTexture *swap, int sw, int sh) {
    if (w != 640 || h != 480 || !joyride_movie_playing()) return 0;
    if (abs(sw * 3 - sh * 4) <= sh / 50) return 0;       /* 4:3: as the game shows it */
    if (g_amb_ok < 0) {                                   /* 320x200 halved to 20x12, and 80x50 to come back up */
        g_amb_ok = 1;
        for (int i = 0; i <= AMB_N; i++) {
            g_amb_w[i] = i < AMB_N ? 320 >> i : 80, g_amb_h[i] = i < AMB_N ? 200 >> i : 50;
            g_amb[i] = make_tex(g_amb_w[i], g_amb_h[i], SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            if (!g_amb[i]) g_amb_ok = 0;
        }
    }
    if (!g_amb_ok) return 0;
    SDL_FRect movie = { 0, 40.0f * ph / h, (float)pw, 400.0f * ph / h };
    SDL_FRect prev = movie;
    SDL_GPUTexture *from = pic;
    for (int i = 0; i < AMB_N; i++) {                     /* each step halves: four texels to one */
        SDL_FRect d = { 0, 0, (float)g_amb_w[i], (float)g_amb_h[i] };
        blit_rect(cmd, from, prev, g_amb[i], d, 0);
        from = g_amb[i], prev = d;
    }
    SDL_FRect up = { 0, 0, (float)g_amb_w[AMB_N], (float)g_amb_h[AMB_N] };
    blit_rect(cmd, from, prev, g_amb[AMB_N], up, 0);
    /* over the window, cropped to its shape about the middle */
    double s = fmax((double)sw / up.w, (double)sh / up.h);
    SDL_FRect crop = { (float)((up.w - sw / s) / 2), (float)((up.h - sh / s) / 2), (float)(sw / s), (float)(sh / s) };
    blit_rect(cmd, g_amb[AMB_N], crop, swap, (SDL_FRect){ 0, 0, (float)sw, (float)sh }, 1);
    /* the movie, as large as fits */
    double k = fmin(sw / 640.0, sh / 400.0);
    SDL_FRect d = { (float)floor((sw - 640 * k) / 2), (float)floor((sh - 400 * k) / 2), (float)floor(640 * k), (float)floor(400 * k) };
    blit_rect(cmd, pic, movie, swap, d, 0);
    return 1;
}

static void blit(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *src, int sw, int sh,
                 SDL_GPUTexture *dst, SDL_FRect d, SDL_GPUFilter filter, int clear) {
    SDL_GPUBlitInfo bi;
    SDL_zero(bi);
    bi.source.texture = src, bi.source.w = (Uint32)sw, bi.source.h = (Uint32)sh;
    bi.destination.texture = dst;
    bi.destination.x = (Uint32)d.x, bi.destination.y = (Uint32)d.y;
    bi.destination.w = (Uint32)d.w, bi.destination.h = (Uint32)d.h;
    bi.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
    bi.clear_color = (SDL_FColor){ 0, 0, 0, 1 };
    bi.filter = filter;
    SDL_BlitGPUTexture(cmd, &bi);
}

/* No more frames than the display shows (JOYRIDE_MAX_FPS, default the
 * display's refresh rate, else 60; 0 = as fast as it goes). The game's own
 * frames come at its 23.3 a second; smooth.c's frames between them fill
 * up to this. With the game's limiter off (F8) it moves a step a frame, so
 * this is then its speed. The machine is given up while waiting so timer
 * callbacks run. */
/* JOYRIDE_GTA2_PERF's parts (gta2_hooks.c): the frame hook (the game log,
 * the map), the pacing wait, the wait for a swapchain picture */
uint64_t joyride_perf_ns[4];
static int display_hz(void) {
    if (!g_win) return 60;
    const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_win));
    return dm && dm->refresh_rate >= 30.0f ? (int)(dm->refresh_rate + 0.5f) : 60;
}

static int g_fps_env = -1;               /* JOYRIDE_MAX_FPS given */

/* the cap now: the display's rate while smooth.c draws between steps; 60
 * otherwise (menus and the limiter off move a step a frame) */
static int cap_fps(void) {
    if (g_max_fps < 0) {
        const char *e = getenv("JOYRIDE_MAX_FPS");
        g_fps_env = e != NULL;
        g_max_fps = e ? atoi(e) : display_hz();
    }
    if (joyride_cfg.airplay && !g_fps_env) return g_max_fps > 60 ? 60 : g_max_fps;
    if (g_fps_env || joyride_smooth_running() || (joyride_game == 2 && joyride_cfg.fps > 60)) return g_max_fps;   /* GTA2 at 120: the display's */
    return g_max_fps > 60 ? 60 : g_max_fps;
}

static void pace(void) {
    uint64_t deadline = 0, target = joyride_smooth_target(&deadline);
    if (target) {                                    /* smooth.c's frame: its grid slot, if there is time */
        uint64_t until = target < deadline ? target : deadline, now = SDL_GetTicksNS();
        if (now < until && until - now < 1000000000ull) {
            hle_block_begin();
            SDL_DelayPrecise(until - now);
            hle_block_end();
        }
        g_last_flip_ns = target;
        return;
    }
    int fps = cap_fps();
    uint64_t now = SDL_GetTicksNS();
    if (fps > 0 && g_last_flip_ns) {
        uint64_t due = g_last_flip_ns + 1000000000ull / (uint64_t)fps;
        if (now < due && due - now < 1000000000ull) {
            hle_block_begin();
            SDL_DelayPrecise(due - now);
            hle_block_end();
            now = due;
        }
    }
    g_last_flip_ns = now;
}


/* ---- texture filtering on the GPU --------------------------------------- */

/* shaders/: on Apple Silicon macOS native Metal Shading Language (shaders_msl.h);
 * elsewhere GLSL compiled to SPIR-V by glslc */
#ifdef JOYRIDE_GPU_FILTER
#ifdef __APPLE__
#include "shaders_msl.h"
#else
static const uint32_t k_vs[] =
#include "fullscreen.vert.h"
;
static const uint32_t k_fs[] =
#include "texfilter.frag.h"
;
static const uint32_t k_hw_vs[] =
#include "hwquad.vert.h"
;
static const uint32_t k_hw_fs[] =
#include "hwquad.frag.h"
;
static const uint32_t k_comp_fs[] =
#include "composite.frag.h"
;
static const uint32_t k_map_fs[] =
#include "map.frag.h"
;
static const uint32_t k_ovl_fs[] =
#include "overlay.frag.h"
;
#endif
#endif

static SDL_GPUGraphicsPipeline *g_fpipe, *g_hwpipe, *g_comppipe, *g_mappipe, *g_ovlpipe, *g_crtpipe, *g_lightpipe;
#ifdef __APPLE__
static SDL_GPUGraphicsPipeline *g_v3d_sky_pipe, *g_v3d_opaque_pipe, *g_v3d_blend_pipe;
static SDL_GPUTexture *g_v3d_depth;
static int g_v3d_dw, g_v3d_dh;
static SDL_GPUBuffer *g_v3d_buf;
static Uint32 g_v3d_cap;
static SDL_GPUTransferBuffer *g_v3d_up;
static Uint32 g_v3d_up_cap;
#endif
static SDL_GPUTextureFormat g_crt_fmt = SDL_GPU_TEXTUREFORMAT_INVALID;
static SDL_GPUSampler *g_linear;
static SDL_GPUSampler *g_near;
static SDL_GPUTexture *g_gtex, *g_pages, *g_pals, *g_filt;
static SDL_GPUTexture *g_toast_tex;
static SDL_GPUTransferBuffer *g_toast_up;
static uint32_t *g_toast_buf;
static int g_toast_w, g_toast_h;
static int g_gtw, g_gth, g_fw, g_fh;
static SDL_GPUTransferBuffer *g_fup;
static Uint32 g_fup_cap;
static int g_filter_ok = -1;                 /* -1 not tried yet */

static int filter_init(void) {
    if (g_filter_ok >= 0) return g_filter_ok;
    g_filter_ok = 0;
#ifdef JOYRIDE_GPU_FILTER
#ifdef __APPLE__
    if (!g_gpu || !(SDL_GetGPUShaderFormats(g_gpu) & SDL_GPU_SHADERFORMAT_MSL)) return 0;
#else
    if (!g_gpu || !(SDL_GetGPUShaderFormats(g_gpu) & SDL_GPU_SHADERFORMAT_SPIRV)) return 0;
#endif
    if (!SDL_GPUTextureSupportsFormat(g_gpu, SDL_GPU_TEXTUREFORMAT_R8_UINT, SDL_GPU_TEXTURETYPE_2D_ARRAY, SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        !SDL_GPUTextureSupportsFormat(g_gpu, SDL_GPU_TEXTUREFORMAT_R32G32_UINT, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER))
        return 0;
#ifdef __APPLE__
    SDL_GPUShaderCreateInfo vi = { .code_size = strlen(k_msl_fullscreen_vs), .code = (const Uint8 *)k_msl_fullscreen_vs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_VERTEX };
    SDL_GPUShaderCreateInfo fi = { .code_size = strlen(k_msl_texfilter_fs), .code = (const Uint8 *)k_msl_texfilter_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 4, .num_uniform_buffers = 1 };
#else
    SDL_GPUShaderCreateInfo vi = { .code_size = sizeof k_vs, .code = (const Uint8 *)k_vs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_VERTEX };
    SDL_GPUShaderCreateInfo fi = { .code_size = sizeof k_fs, .code = (const Uint8 *)k_fs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 4 };
#endif
    SDL_GPUShader *vs = SDL_CreateGPUShader(g_gpu, &vi), *fs = SDL_CreateGPUShader(g_gpu, &fi);
    if (vs && fs) {
        SDL_GPUColorTargetDescription ct = { .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM };
        SDL_GPUGraphicsPipelineCreateInfo pi = {
            .vertex_shader = vs, .fragment_shader = fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
            .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1 },
        };
        g_fpipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pi);
    }
    if (fs) SDL_ReleaseGPUShader(g_gpu, fs);
    /* the hardware renderer: quads (blended over what is below), then the
     * CPU's pixels over them */
#ifdef __APPLE__
    SDL_GPUShaderCreateInfo hv = { .code_size = strlen(k_msl_hwquad_vs), .code = (const Uint8 *)k_msl_hwquad_vs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_VERTEX,
                                   .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo hf = { .code_size = strlen(k_msl_hwquad_fs), .code = (const Uint8 *)k_msl_hwquad_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 2, .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo cf = { .code_size = strlen(k_msl_composite_fs), .code = (const Uint8 *)k_msl_composite_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo mf = { .code_size = strlen(k_msl_map_fs), .code = (const Uint8 *)k_msl_map_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo of = { .code_size = strlen(k_msl_overlay_fs), .code = (const Uint8 *)k_msl_overlay_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo lf = { .code_size = strlen(k_msl_lighting_fs), .code = (const Uint8 *)k_msl_lighting_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShader *lfs = SDL_CreateGPUShader(g_gpu, &lf);
    SDL_GPUShaderCreateInfo skyf = { .code_size = strlen(k_msl_sky3d_fs), .code = (const Uint8 *)k_msl_sky3d_fs, .entrypoint = "main0",
                                     .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                     .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo v3dv = { .code_size = strlen(k_msl_view3d_vs), .code = (const Uint8 *)k_msl_view3d_vs, .entrypoint = "main0",
                                     .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_VERTEX,
                                     .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo v3df = { .code_size = strlen(k_msl_view3d_fs), .code = (const Uint8 *)k_msl_view3d_fs, .entrypoint = "main0",
                                     .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                     .num_samplers = 2, .num_uniform_buffers = 1 };
    SDL_GPUShader *v3d_sky_fs = SDL_CreateGPUShader(g_gpu, &skyf);
    SDL_GPUShader *v3d_vs = SDL_CreateGPUShader(g_gpu, &v3dv);
    SDL_GPUShader *v3d_fs = SDL_CreateGPUShader(g_gpu, &v3df);
#else
    SDL_GPUShaderCreateInfo hv = { .code_size = sizeof k_hw_vs, .code = (const Uint8 *)k_hw_vs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_VERTEX,
                                   .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo hf = { .code_size = sizeof k_hw_fs, .code = (const Uint8 *)k_hw_fs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 2, .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo cf = { .code_size = sizeof k_comp_fs, .code = (const Uint8 *)k_comp_fs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo mf = { .code_size = sizeof k_map_fs, .code = (const Uint8 *)k_map_fs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo of = { .code_size = sizeof k_ovl_fs, .code = (const Uint8 *)k_ovl_fs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 1, .num_uniform_buffers = 1 };
#endif
    SDL_GPUShader *hvs = SDL_CreateGPUShader(g_gpu, &hv), *hfs = SDL_CreateGPUShader(g_gpu, &hf), *cfs = SDL_CreateGPUShader(g_gpu, &cf);
    SDL_GPUShader *mfs = SDL_CreateGPUShader(g_gpu, &mf);
    SDL_GPUShader *ofs = SDL_CreateGPUShader(g_gpu, &of);
    if (hvs && hfs && cfs && vs) {
        SDL_GPUColorTargetDescription blend = {
            .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
            .blend_state = { .enable_blend = true,
                             .src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA,
                             .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                             .color_blend_op = SDL_GPU_BLENDOP_ADD,
                             .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                             .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                             .alpha_blend_op = SDL_GPU_BLENDOP_ADD },
        };
        SDL_GPUGraphicsPipelineCreateInfo pq = {
            .vertex_shader = hvs, .fragment_shader = hfs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
            .target_info = { .color_target_descriptions = &blend, .num_color_targets = 1 },
        };
        g_hwpipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pq);
        SDL_GPUColorTargetDescription plain = { .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM };
        SDL_GPUGraphicsPipelineCreateInfo pc = {
            .vertex_shader = vs, .fragment_shader = cfs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
            .target_info = { .color_target_descriptions = &plain, .num_color_targets = 1 },
        };
        g_comppipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pc);
        if (mfs) {                                       /* the city map: blended over the picture */
            SDL_GPUGraphicsPipelineCreateInfo pm = {
                .vertex_shader = vs, .fragment_shader = mfs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .target_info = { .color_target_descriptions = &blend, .num_color_targets = 1 },
            };
            g_mappipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pm);
        }
        if (ofs) {                                       /* F1 over a GPU picture (GTA2's): premultiplied */
            SDL_GPUColorTargetDescription pre = {
                .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
                .blend_state = { .enable_blend = true,
                                 .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                                 .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
                                 .color_blend_op = SDL_GPU_BLENDOP_ADD,
                                 .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
                                 .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO,
                                 .alpha_blend_op = SDL_GPU_BLENDOP_ADD } };
            SDL_GPUGraphicsPipelineCreateInfo po = {
                .vertex_shader = vs, .fragment_shader = ofs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .target_info = { .color_target_descriptions = &pre, .num_color_targets = 1 },
            };
            g_ovlpipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &po);
        }
#ifdef __APPLE__
        if (lfs) {                                       /* GTA 2-style Dusk/Night dynamic city lighting */
            SDL_GPUGraphicsPipelineCreateInfo pl = {
                .vertex_shader = vs, .fragment_shader = lfs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .target_info = { .color_target_descriptions = &plain, .num_color_targets = 1 },
            };
            g_lightpipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pl);
            if (!g_lightpipe) fprintf(stderr, "[screen] Metal lighting pipeline failed: %s\n", SDL_GetError());
        }
        if (v3d_sky_fs) {                                /* 3dSen 3D atmospheric sky dome */
            SDL_GPUGraphicsPipelineCreateInfo ps = {
                .vertex_shader = vs, .fragment_shader = v3d_sky_fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .rasterizer_state = { .cull_mode = SDL_GPU_CULLMODE_NONE },
                .depth_stencil_state = { .enable_depth_test = false, .enable_depth_write = false },
                .target_info = { .color_target_descriptions = &plain, .num_color_targets = 1,
                                 .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                 .has_depth_stencil_target = true },
            };
            g_v3d_sky_pipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &ps);
            if (!g_v3d_sky_pipe) fprintf(stderr, "[screen] Metal view3d sky pipeline failed: %s\n", SDL_GetError());
        }
        if (v3d_vs && v3d_fs) {                          /* 3dSen 3D opaque + alpha-blended geometry */
            SDL_GPUGraphicsPipelineCreateInfo po3 = {
                .vertex_shader = v3d_vs, .fragment_shader = v3d_fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .rasterizer_state = { .cull_mode = SDL_GPU_CULLMODE_NONE },
                .depth_stencil_state = { .compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL,
                                         .enable_depth_test = true, .enable_depth_write = true },
                .target_info = { .color_target_descriptions = &plain, .num_color_targets = 1,
                                 .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                 .has_depth_stencil_target = true },
            };
            g_v3d_opaque_pipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &po3);
            SDL_GPUGraphicsPipelineCreateInfo pb3 = {
                .vertex_shader = v3d_vs, .fragment_shader = v3d_fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .rasterizer_state = { .cull_mode = SDL_GPU_CULLMODE_NONE },
                .depth_stencil_state = { .compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL,
                                         .enable_depth_test = true, .enable_depth_write = false },
                .target_info = { .color_target_descriptions = &blend, .num_color_targets = 1,
                                 .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                 .has_depth_stencil_target = true },
            };
            g_v3d_blend_pipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pb3);
            if (!g_v3d_opaque_pipe || !g_v3d_blend_pipe)
                fprintf(stderr, "[screen] Metal view3d pipelines failed: %s\n", SDL_GetError());
        } else {
            fprintf(stderr, "[screen] Metal view3d shader compile failed: %s\n", SDL_GetError());
        }
#endif
    }
#ifdef __APPLE__
    if (lfs) SDL_ReleaseGPUShader(g_gpu, lfs);
    if (v3d_sky_fs) SDL_ReleaseGPUShader(g_gpu, v3d_sky_fs);
    if (v3d_vs) SDL_ReleaseGPUShader(g_gpu, v3d_vs);
    if (v3d_fs) SDL_ReleaseGPUShader(g_gpu, v3d_fs);
#endif
    if (mfs) SDL_ReleaseGPUShader(g_gpu, mfs);
    if (ofs) SDL_ReleaseGPUShader(g_gpu, ofs);
    if (vs) SDL_ReleaseGPUShader(g_gpu, vs);
    if (hvs) SDL_ReleaseGPUShader(g_gpu, hvs);
    if (hfs) SDL_ReleaseGPUShader(g_gpu, hfs);
    if (cfs) SDL_ReleaseGPUShader(g_gpu, cfs);
    if (!g_hwpipe || !g_comppipe) fprintf(stderr, "[screen] hardware renderer unavailable: %s\n", SDL_GetError());
    SDL_GPUSamplerCreateInfo si = { .min_filter = SDL_GPU_FILTER_NEAREST, .mag_filter = SDL_GPU_FILTER_NEAREST,
                                    .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST,
                                    .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
                                    .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
                                    .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE };
    g_near = SDL_CreateGPUSampler(g_gpu, &si);
    si.min_filter = si.mag_filter = SDL_GPU_FILTER_LINEAR;
    g_linear = SDL_CreateGPUSampler(g_gpu, &si);
    SDL_GPUTextureCreateInfo pg = { .type = SDL_GPU_TEXTURETYPE_2D_ARRAY, .format = SDL_GPU_TEXTUREFORMAT_R8_UINT,
                                    .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER, .width = 256, .height = 256,
                                    .layer_count_or_depth = 1024, .num_levels = 1 };
    g_pages = SDL_CreateGPUTexture(g_gpu, &pg);    /* 256 layers is all a GPU has to allow */
    if (!g_pages) pg.layer_count_or_depth = 256, g_pages = SDL_CreateGPUTexture(g_gpu, &pg);
    joyride_tex_gpu_pages = (int)pg.layer_count_or_depth;
    g_pals = make_tex(256, 4096, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    g_filter_ok = g_fpipe && g_near && g_pages && g_pals;
    if (!g_filter_ok) fprintf(stderr, "[screen] texture filtering on the GPU unavailable: %s\n", SDL_GetError());
#ifdef __APPLE__
    else if (g_hwpipe && g_comppipe) fprintf(stderr, "[screen] Metal GPU pipelines ready (hwrender, view3d, texfilter, lighting, map, overlay, CRT)\n");
#endif
    joyride_gbuf_forget();
#endif
    return g_filter_ok;
}

int joyride_screen_gpu_filter(void) { return filter_init(); }

/* ---- CRT emulation & scanlines post-processor (native Metal) ------------- */

int joyride_screen_crt_ok(void) {
#if defined(__APPLE__) && defined(JOYRIDE_GPU_FILTER)
    return filter_init() && g_linear != NULL;
#else
    return 0;
#endif
}

static int crt_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph,
                    SDL_GPUTexture *swap, int sw, int sh, int clear) {
#if defined(__APPLE__) && defined(JOYRIDE_GPU_FILTER)
    (void)sw; (void)sh;
    if ((joyride_cfg.crt <= JOYRIDE_CRT_OFF && !joyride_cfg.voodoo) || !filter_init() || !g_linear) return 0;
    SDL_GPUTextureFormat fmt = g_win ? SDL_GetGPUSwapchainTextureFormat(g_gpu, g_win) : SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    if (!g_crtpipe || g_crt_fmt != fmt) {
        if (g_crtpipe) SDL_ReleaseGPUGraphicsPipeline(g_gpu, g_crtpipe), g_crtpipe = NULL;
        SDL_GPUShaderCreateInfo vi = { .code_size = strlen(k_msl_fullscreen_vs), .code = (const Uint8 *)k_msl_fullscreen_vs, .entrypoint = "main0",
                                       .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_VERTEX };
        SDL_GPUShaderCreateInfo fi = { .code_size = strlen(k_msl_crt_fs), .code = (const Uint8 *)k_msl_crt_fs, .entrypoint = "main0",
                                       .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                       .num_samplers = 1, .num_uniform_buffers = 1 };
        SDL_GPUShader *vs = SDL_CreateGPUShader(g_gpu, &vi), *fs = SDL_CreateGPUShader(g_gpu, &fi);
        if (vs && fs) {
            SDL_GPUColorTargetDescription ct = { .format = fmt };
            SDL_GPUGraphicsPipelineCreateInfo pi = {
                .vertex_shader = vs, .fragment_shader = fs, .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
                .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1 },
            };
            g_crtpipe = SDL_CreateGPUGraphicsPipeline(g_gpu, &pi);
            if (!g_crtpipe) fprintf(stderr, "[screen] Metal CRT pipeline failed: %s\n", SDL_GetError());
            else g_crt_fmt = fmt;
        } else {
            fprintf(stderr, "[screen] Metal CRT shader compile failed: %s\n", SDL_GetError());
        }
        if (vs) SDL_ReleaseGPUShader(g_gpu, vs);
        if (fs) SDL_ReleaseGPUShader(g_gpu, fs);
    }
    if (!g_crtpipe) return 0;
    SDL_GPUColorTargetInfo ct = { .texture = swap,
                                  .load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD,
                                  .clear_color = { 0, 0, 0, 1 },
                                  .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return 0;
    SDL_GPUViewport vp = { g_dst.x, g_dst.y, g_dst.w, g_dst.h, 0.0f, 1.0f };
    SDL_Rect sc = { (int)g_dst.x, (int)g_dst.y, (int)g_dst.w, (int)g_dst.h };
    SDL_SetGPUViewport(rp, &vp);
    SDL_SetGPUScissor(rp, &sc);
    SDL_BindGPUGraphicsPipeline(rp, g_crtpipe);
    SDL_GPUTextureSamplerBinding b = { pic, g_linear };
    SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
    struct { float dst[4], src[4], opt[4]; } u = {
        .dst = { g_dst.x, g_dst.y, g_dst.w, g_dst.h },
        .src = { (float)pw, (float)ph, 0.0f, 0.0f },
        .opt = { (float)joyride_cfg.crt, g_mode != MODE_SMOOTH ? 1.0f : 0.0f,
                 joyride_cfg.voodoo ? 1.0f : 0.0f, joyride_cfg.airplay ? 1.0f : 0.0f },
    };
    SDL_PushGPUFragmentUniformData(cmd, 0, &u, sizeof u);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
    return 1;
#else
    (void)cmd; (void)pic; (void)pw; (void)ph; (void)swap; (void)sw; (void)sh; (void)clear;
    return 0;
#endif
}

/* ---- HUD overlay pass (beacons, map HUD, recall banner, OSK, toast) ------ */

static void hud_overlay_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph, int in_play) {
    if (!joyride_hud_overlay_active(in_play) || !filter_init() || !g_ovlpipe) return;
    int scale = (ph + 90) / 360;
    if (scale < 1) scale = 1;
    int tw = (pw + scale - 1) / scale, th = (ph + scale - 1) / scale;
    if (tw < 160 || th < 120 || tw > 2048 || th > 2048) return;
    if (!g_toast_tex || !g_toast_up || !g_toast_buf || g_toast_w != tw || g_toast_h != th) {
        if (g_toast_tex) SDL_ReleaseGPUTexture(g_gpu, g_toast_tex);
        if (g_toast_up) SDL_ReleaseGPUTransferBuffer(g_gpu, g_toast_up);
        free(g_toast_buf);
        g_toast_tex = make_tex(tw, th, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)((size_t)tw * (size_t)th * 4) };
        g_toast_up = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
        g_toast_buf = malloc((size_t)tw * (size_t)th * 4);
        g_toast_w = tw, g_toast_h = th;
    }
    if (!g_toast_tex || !g_toast_up || !g_toast_buf) return;
    size_t bytes = (size_t)tw * (size_t)th * 4;
    memset(g_toast_buf, 0, bytes);
    int drew = joyride_hud_overlay_draw(g_toast_buf, tw, th, pw, ph, in_play);
    if (!drew) return;
    uint32_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_toast_up, true);
    if (!map) return;
    memcpy(map, g_toast_buf, bytes);
    SDL_UnmapGPUTransferBuffer(g_gpu, g_toast_up);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo src = { .transfer_buffer = g_toast_up, .pixels_per_row = (Uint32)tw, .rows_per_layer = (Uint32)th };
    SDL_GPUTextureRegion dst = { .texture = g_toast_tex, .w = (Uint32)tw, .h = (Uint32)th, .d = 1 };
    SDL_UploadToGPUTexture(cp, &src, &dst, true);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUColorTargetInfo ct = { .texture = pic, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return;
    float prm[4] = { (float)scale, 0, 0, 0 };
    SDL_BindGPUGraphicsPipeline(rp, g_ovlpipe);
    SDL_GPUTextureSamplerBinding b = { g_toast_tex, g_near };
    SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, prm, sizeof prm);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
}

/* what changed this frame, gathered before the upload */
typedef struct { int npages, npals; int page_slot[1024]; const uint8_t *page[1024]; int pal_slot[4096]; uint32_t *pals; } changes_t;
static void on_page(void *ctx, int slot, const uint8_t *texels) {
    changes_t *c = ctx;
    if (c->npages < 1024) c->page_slot[c->npages] = slot, c->page[c->npages++] = texels;
}
static void on_pal(void *ctx, int slot, const uint32_t *colours) {
    changes_t *c = ctx;
    if (c->npals < 4096) { c->pal_slot[c->npals] = slot; memcpy(c->pals + (size_t)c->npals * 256, colours, 1024); c->npals++; }
}

/* Upload the frame's recording and what changed, and re-sample the recorded
 * pixels of g_tex into g_filt (shaders/texfilter.frag). */
static int filter_pass(SDL_GPUCommandBuffer *cmd, const uint32_t *gb, int gw, int gh, int w, int h) {
    if (!g_gtex || g_gtw != gw || g_gth != gh) {
        if (g_gtex) SDL_ReleaseGPUTexture(g_gpu, g_gtex);
        SDL_GPUTextureCreateInfo ti = { .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_R32G32_UINT,
                                        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER, .width = (Uint32)gw, .height = (Uint32)gh,
                                        .layer_count_or_depth = 1, .num_levels = 1 };
        g_gtex = SDL_CreateGPUTexture(g_gpu, &ti);
        g_gtw = gw, g_gth = gh;
    }
    if (!g_filt || g_fw != w || g_fh != h) {
        if (g_filt) SDL_ReleaseGPUTexture(g_gpu, g_filt);
        g_filt = make_tex(w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        g_fw = w, g_fh = h;
    }
    if (!g_gtex || !g_filt) return 0;

    static changes_t ch;
    static uint32_t pals[4096 * 256];
    ch.npages = ch.npals = 0, ch.pals = pals;
    joyride_gbuf_changes(on_page, on_pal, &ch);

    Uint32 gsize = (Uint32)gw * (Uint32)gh * 8;
    Uint32 need = gsize + (Uint32)ch.npages * 65536u + (Uint32)ch.npals * 1024u;
    if (need > g_fup_cap) {
        if (g_fup) SDL_ReleaseGPUTransferBuffer(g_gpu, g_fup);
        SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = need + need / 4 };
        g_fup = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
        g_fup_cap = g_fup ? bi.size : 0;
        if (!g_fup) return 0;
    }
    uint8_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_fup, true);
    if (!map) return 0;
    memcpy(map, gb, gsize);
    Uint32 off = gsize;
    for (int i = 0; i < ch.npages; i++, off += 65536u) memcpy(map + off, ch.page[i], 65536);
    memcpy(map + off, pals, (size_t)ch.npals * 1024);
    SDL_UnmapGPUTransferBuffer(g_gpu, g_fup);

    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo src = { .transfer_buffer = g_fup, .offset = 0, .pixels_per_row = (Uint32)gw, .rows_per_layer = (Uint32)gh };
    SDL_GPUTextureRegion dst = { .texture = g_gtex, .w = (Uint32)gw, .h = (Uint32)gh, .d = 1 };
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    off = gsize;
    for (int i = 0; i < ch.npages; i++, off += 65536u) {
        SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = g_fup, .offset = off, .pixels_per_row = 256, .rows_per_layer = 256 };
        SDL_GPUTextureRegion d2 = { .texture = g_pages, .layer = (Uint32)ch.page_slot[i], .w = 256, .h = 256, .d = 1 };
        SDL_UploadToGPUTexture(cp, &s2, &d2, false);
    }
    for (int i = 0; i < ch.npals; i++, off += 1024u) {
        SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = g_fup, .offset = off, .pixels_per_row = 256, .rows_per_layer = 1 };
        SDL_GPUTextureRegion d2 = { .texture = g_pals, .y = (Uint32)ch.pal_slot[i], .w = 256, .h = 1, .d = 1 };
        SDL_UploadToGPUTexture(cp, &s2, &d2, false);
    }
    SDL_EndGPUCopyPass(cp);

    SDL_GPUColorTargetInfo ct = { .texture = g_filt, .load_op = SDL_GPU_LOADOP_DONT_CARE, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return 0;
    SDL_BindGPUGraphicsPipeline(rp, g_fpipe);
    SDL_GPUTextureSamplerBinding b[4] = { { g_tex, g_near }, { g_gtex, g_near }, { g_pages, g_near }, { g_pals, g_near } };
    SDL_BindGPUFragmentSamplers(rp, 0, b, 4);
#ifdef __APPLE__
    float fprm[4] = { (float)joyride_cfg.filter, 0, 0, 0 };
    SDL_PushGPUFragmentUniformData(cmd, 0, fprm, sizeof fprm);
#endif
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
    return 1;
}

/* ---- the hardware renderer ------------------------------------------------ */

static SDL_GPUTexture *g_world;                  /* the frame, drawn by the GPU */
static int g_ww, g_wh;
static SDL_GPUTexture *g_world_raw;              /* unlit 3D world quads before Dusk/Night lighting */
static int g_wrw, g_wrh;
static SDL_GPUBuffer *g_qbuf;
static Uint32 g_qcap;
static SDL_GPUTransferBuffer *g_qup;
static Uint32 g_qup_cap;

int joyride_screen_hwrender(void) { return filter_init() && g_hwpipe && g_comppipe; }

/* Draw the frame's quads (hwrender.c) and the CPU's pixels of g_tex over
 * them into g_world; *ow, *oh: its size. */
static int hw_pass(SDL_GPUCommandBuffer *cmd, const joyride_quad *quads, int n, int w, int h, int *ow, int *oh) {
    if (!joyride_screen_hwrender()) return 0;
    int scale = 1;
    int tw = w * scale, th = h * scale;
    if (!g_world || g_ww != tw || g_wh != th) {
        if (g_world) SDL_ReleaseGPUTexture(g_gpu, g_world);
        g_world = make_tex(tw, th, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        g_ww = tw, g_wh = th;
        if (!g_world) return 0;
    }
    /* pages and palettes that changed, as for the filter */
    static changes_t ch;
    static uint32_t pals[4096 * 256];
    ch.npages = ch.npals = 0, ch.pals = pals;
    joyride_gbuf_changes(on_page, on_pal, &ch);
    Uint32 qsize = (Uint32)(n > 0 ? n : 1) * (Uint32)sizeof(joyride_quad);
    if (qsize > g_qcap) {
        if (g_qbuf) SDL_ReleaseGPUBuffer(g_gpu, g_qbuf);
        SDL_GPUBufferCreateInfo bi = { .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = qsize * 2 };
        g_qbuf = SDL_CreateGPUBuffer(g_gpu, &bi);
        g_qcap = g_qbuf ? bi.size : 0;
        if (!g_qbuf) return 0;
    }
    Uint32 need = qsize + (Uint32)ch.npages * 65536u + (Uint32)ch.npals * 1024u;
    if (need > g_qup_cap) {
        if (g_qup) SDL_ReleaseGPUTransferBuffer(g_gpu, g_qup);
        SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = need + need / 4 };
        g_qup = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
        g_qup_cap = g_qup ? bi.size : 0;
        if (!g_qup) return 0;
    }
    uint8_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_qup, true);
    if (!map) return 0;
    if (n > 0) memcpy(map, quads, (size_t)n * sizeof(joyride_quad));
    Uint32 off = qsize;
    for (int i = 0; i < ch.npages; i++, off += 65536u) memcpy(map + off, ch.page[i], 65536);
    memcpy(map + off, pals, (size_t)ch.npals * 1024);
    SDL_UnmapGPUTransferBuffer(g_gpu, g_qup);

    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    if (n > 0) {
        SDL_GPUTransferBufferLocation src = { .transfer_buffer = g_qup, .offset = 0 };
        SDL_GPUBufferRegion dst = { .buffer = g_qbuf, .offset = 0, .size = (Uint32)n * (Uint32)sizeof(joyride_quad) };
        SDL_UploadToGPUBuffer(cp, &src, &dst, false);
    }
    off = qsize;
    for (int i = 0; i < ch.npages; i++, off += 65536u) {
        SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = g_qup, .offset = off, .pixels_per_row = 256, .rows_per_layer = 256 };
        SDL_GPUTextureRegion d2 = { .texture = g_pages, .layer = (Uint32)ch.page_slot[i], .w = 256, .h = 256, .d = 1 };
        SDL_UploadToGPUTexture(cp, &s2, &d2, false);
    }
    for (int i = 0; i < ch.npals; i++, off += 1024u) {
        SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = g_qup, .offset = off, .pixels_per_row = 256, .rows_per_layer = 1 };
        SDL_GPUTextureRegion d2 = { .texture = g_pals, .y = (Uint32)ch.pal_slot[i], .w = 256, .h = 1, .d = 1 };
        SDL_UploadToGPUTexture(cp, &s2, &d2, false);
    }
    SDL_EndGPUCopyPass(cp);

    float ox, oy;                                        /* the camera's rounding (smooth.c) */
    joyride_hw_offset(&ox, &oy);
    float view[4] = { (float)w, (float)h, ox, oy };
    float prm[4] = { (float)scale, joyride_texfilter ? (float)joyride_cfg.filter : 0.0f, ox, oy };

    joyride_light_ubo_t lubo;
    int use_light = 0;
#ifdef __APPLE__
    if (g_lightpipe && joyride_cfg.lighting > JOYRIDE_LIGHT_DAY && joyride_collect_world_lights(w, h, &lubo)) {
        if (!g_world_raw || g_wrw != tw || g_wrh != th) {
            if (g_world_raw) SDL_ReleaseGPUTexture(g_gpu, g_world_raw);
            g_world_raw = make_tex(tw, th, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            g_wrw = tw, g_wrh = th;
        }
        if (g_world_raw) use_light = 1;
    }
#endif

    SDL_GPUColorTargetInfo ct = { .texture = use_light ? g_world_raw : g_world, .load_op = SDL_GPU_LOADOP_CLEAR,
                                  .clear_color = { 0, 0, 0, 1 }, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return 0;
    if (n > 0) {
        SDL_BindGPUGraphicsPipeline(rp, g_hwpipe);
        SDL_BindGPUVertexStorageBuffers(rp, 0, &g_qbuf, 1);
        SDL_GPUTextureSamplerBinding b[2] = { { g_pages, g_near }, { g_pals, g_near } };
        SDL_BindGPUFragmentSamplers(rp, 0, b, 2);
        SDL_BindGPUFragmentStorageBuffers(rp, 0, &g_qbuf, 1);
        SDL_PushGPUVertexUniformData(cmd, 0, view, sizeof view);
#ifdef __APPLE__
        struct { float prm[4]; float cut0[4]; float cut1[4]; } hwu = {
            { prm[0], prm[1], prm[2], prm[3] }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }
        };
        joyride_guidance_cutaway(w, h, hwu.cut0, hwu.cut1);
        SDL_PushGPUFragmentUniformData(cmd, 0, &hwu, sizeof hwu);
#else
        SDL_PushGPUFragmentUniformData(cmd, 0, prm, sizeof prm);
#endif
        SDL_DrawGPUPrimitives(rp, 6, (Uint32)n, 0, 0);
    }
    if (use_light) {
        SDL_EndGPURenderPass(rp);
        SDL_GPUColorTargetInfo lct = { .texture = g_world, .load_op = SDL_GPU_LOADOP_DONT_CARE,
                                       .store_op = SDL_GPU_STOREOP_STORE };
        rp = SDL_BeginGPURenderPass(cmd, &lct, 1, NULL);
        if (!rp) return 0;
        SDL_BindGPUGraphicsPipeline(rp, g_lightpipe);
        SDL_GPUTextureSamplerBinding lb = { g_world_raw, g_near };
        SDL_BindGPUFragmentSamplers(rp, 0, &lb, 1);
        SDL_PushGPUFragmentUniformData(cmd, 0, &lubo, sizeof lubo);
        SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    }
    SDL_BindGPUGraphicsPipeline(rp, g_comppipe);
    SDL_GPUTextureSamplerBinding fb = { g_tex, g_near };
    SDL_BindGPUFragmentSamplers(rp, 0, &fb, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, prm, sizeof prm);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
    *ow = tw, *oh = th;
    return 1;
}

/* ---- 3dSen-style 3D perspective render pass (native Metal + D32 depth) --- */

static int view3d_pass(SDL_GPUCommandBuffer *cmd, int w, int h, int *ow, int *oh) {
#if defined(__APPLE__) && defined(JOYRIDE_GPU_FILTER)
    if (!joyride_screen_hwrender() || !g_v3d_sky_pipe || !g_v3d_opaque_pipe || !g_v3d_blend_pipe) return 0;
    if (!g_world || g_ww != w || g_wh != h) {
        if (g_world) SDL_ReleaseGPUTexture(g_gpu, g_world);
        g_world = make_tex(w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        g_ww = w, g_wh = h;
        if (!g_world) return 0;
    }
    if (!g_v3d_depth || g_v3d_dw != w || g_v3d_dh != h) {
        if (g_v3d_depth) SDL_ReleaseGPUTexture(g_gpu, g_v3d_depth);
        SDL_GPUTextureCreateInfo di = {
            .type = SDL_GPU_TEXTURETYPE_2D, .format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET,
            .width = (Uint32)w, .height = (Uint32)h,
            .layer_count_or_depth = 1, .num_levels = 1, .sample_count = SDL_GPU_SAMPLECOUNT_1,
        };
        g_v3d_depth = SDL_CreateGPUTexture(g_gpu, &di);
        g_v3d_dw = w, g_v3d_dh = h;
        if (!g_v3d_depth) return 0;
    }

    const joyride_v3d_vert_t *op_v = NULL, *bl_v = NULL;
    int n_op = 0, n_bl = 0;
    float mvp[16];
    joyride_v3d_fs_ubo_t fsu;
    if (!joyride_view3d_build(w, h, &op_v, &n_op, &bl_v, &n_bl, mvp, &fsu)) return 0;

    static changes_t ch;
    static uint32_t pals[4096 * 256];
    ch.npages = ch.npals = 0, ch.pals = pals;
    joyride_gbuf_changes(on_page, on_pal, &ch);

    int n_tot = n_op + n_bl;
    Uint32 vsize = (Uint32)(n_tot > 0 ? n_tot : 1) * (Uint32)sizeof(joyride_v3d_vert_t);
    if (vsize > g_v3d_cap) {
        if (g_v3d_buf) SDL_ReleaseGPUBuffer(g_gpu, g_v3d_buf);
        SDL_GPUBufferCreateInfo bi = { .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = vsize + vsize / 2 };
        g_v3d_buf = SDL_CreateGPUBuffer(g_gpu, &bi);
        g_v3d_cap = g_v3d_buf ? bi.size : 0;
        if (!g_v3d_buf) return 0;
    }
    Uint32 need = vsize + (Uint32)ch.npages * 65536u + (Uint32)ch.npals * 1024u;
    if (need > g_v3d_up_cap) {
        if (g_v3d_up) SDL_ReleaseGPUTransferBuffer(g_gpu, g_v3d_up);
        SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = need + need / 4 };
        g_v3d_up = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
        g_v3d_up_cap = g_v3d_up ? bi.size : 0;
        if (!g_v3d_up) return 0;
    }
    if (n_tot > 0 || ch.npages > 0 || ch.npals > 0) {
        uint8_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_v3d_up, true);
        if (!map) return 0;
        Uint32 op_bytes = (Uint32)n_op * (Uint32)sizeof(joyride_v3d_vert_t);
        Uint32 bl_bytes = (Uint32)n_bl * (Uint32)sizeof(joyride_v3d_vert_t);
        if (n_op > 0) memcpy(map, op_v, op_bytes);
        if (n_bl > 0) memcpy(map + op_bytes, bl_v, bl_bytes);
        Uint32 off = vsize;
        for (int i = 0; i < ch.npages; i++, off += 65536u) memcpy(map + off, ch.page[i], 65536);
        memcpy(map + off, pals, (size_t)ch.npals * 1024);
        SDL_UnmapGPUTransferBuffer(g_gpu, g_v3d_up);

        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        if (n_tot > 0) {
            SDL_GPUTransferBufferLocation src = { .transfer_buffer = g_v3d_up, .offset = 0 };
            SDL_GPUBufferRegion dst = { .buffer = g_v3d_buf, .offset = 0, .size = op_bytes + bl_bytes };
            SDL_UploadToGPUBuffer(cp, &src, &dst, false);
        }
        off = vsize;
        for (int i = 0; i < ch.npages; i++, off += 65536u) {
            SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = g_v3d_up, .offset = off, .pixels_per_row = 256, .rows_per_layer = 256 };
            SDL_GPUTextureRegion d2 = { .texture = g_pages, .layer = (Uint32)ch.page_slot[i], .w = 256, .h = 256, .d = 1 };
            SDL_UploadToGPUTexture(cp, &s2, &d2, false);
        }
        for (int i = 0; i < ch.npals; i++, off += 1024u) {
            SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = g_v3d_up, .offset = off, .pixels_per_row = 256, .rows_per_layer = 1 };
            SDL_GPUTextureRegion d2 = { .texture = g_pals, .y = (Uint32)ch.pal_slot[i], .w = 256, .h = 1, .d = 1 };
            SDL_UploadToGPUTexture(cp, &s2, &d2, false);
        }
        SDL_EndGPUCopyPass(cp);
    }

    /* Render Pass 1: Sky dome + depth-buffered 3D city & 3dSen voxel entities */
    SDL_GPUColorTargetInfo ct1 = { .texture = g_world, .load_op = SDL_GPU_LOADOP_DONT_CARE,
                                   .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPUDepthStencilTargetInfo dt = { .texture = g_v3d_depth, .clear_depth = 1.0f,
                                         .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_DONT_CARE,
                                         .stencil_load_op = SDL_GPU_LOADOP_DONT_CARE, .stencil_store_op = SDL_GPU_STOREOP_DONT_CARE,
                                         .cycle = true };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct1, 1, &dt);
    if (!rp) return 0;

    float sin_p = mvp[11];
    float cos_p = sqrtf(fmaxf(1.0f - sin_p * sin_p, 0.01f));
    float sy_scale = sqrtf(mvp[1] * mvp[1] + mvp[5] * mvp[5] + mvp[9] * mvp[9]);
    float v_hor = 0.5f + 0.5f * sy_scale * (sin_p / cos_p);
    float cam_yaw = 0.0f;
    joyride_view3d_yaw(&cam_yaw);
    struct { float sky_top[4], sky_hor[4], meta[4]; } skyu;
    memcpy(skyu.sky_top, fsu.sky_top, sizeof skyu.sky_top);
    memcpy(skyu.sky_hor, fsu.sky_hor, sizeof skyu.sky_hor);
    skyu.meta[0] = (float)w; skyu.meta[1] = (float)h;
    skyu.meta[2] = v_hor;    skyu.meta[3] = cam_yaw;
    SDL_BindGPUGraphicsPipeline(rp, g_v3d_sky_pipe);
    SDL_PushGPUFragmentUniformData(cmd, 0, &skyu, sizeof skyu);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);

    SDL_GPUTextureSamplerBinding tb[2] = { { g_pages, g_near }, { g_pals, g_near } };
    if (n_op > 0) {
        SDL_BindGPUGraphicsPipeline(rp, g_v3d_opaque_pipe);
        SDL_BindGPUVertexStorageBuffers(rp, 0, &g_v3d_buf, 1);
        SDL_BindGPUFragmentSamplers(rp, 0, tb, 2);
        SDL_PushGPUVertexUniformData(cmd, 0, mvp, sizeof mvp);
        SDL_PushGPUFragmentUniformData(cmd, 0, &fsu, sizeof fsu);
        SDL_DrawGPUPrimitives(rp, (Uint32)n_op, 1, 0, 0);
    }
    if (n_bl > 0) {
        SDL_BindGPUGraphicsPipeline(rp, g_v3d_blend_pipe);
        SDL_BindGPUVertexStorageBuffers(rp, 0, &g_v3d_buf, 1);
        SDL_BindGPUFragmentSamplers(rp, 0, tb, 2);
        SDL_PushGPUVertexUniformData(cmd, 0, mvp, sizeof mvp);
        SDL_PushGPUFragmentUniformData(cmd, 0, &fsu, sizeof fsu);
        SDL_DrawGPUPrimitives(rp, (Uint32)n_bl, 1, (Uint32)n_op, 0);
    }
    SDL_EndGPURenderPass(rp);

    /* Render Pass 2: Composite native 2D CPU HUD (g_tex) over g_world without depth attachment */
    SDL_GPUColorTargetInfo ct2 = { .texture = g_world, .load_op = SDL_GPU_LOADOP_LOAD,
                                   .store_op = SDL_GPU_STOREOP_STORE };
    rp = SDL_BeginGPURenderPass(cmd, &ct2, 1, NULL);
    if (!rp) return 0;
    float prm[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    SDL_BindGPUGraphicsPipeline(rp, g_comppipe);
    SDL_GPUTextureSamplerBinding fb = { g_tex, g_near };
    SDL_BindGPUFragmentSamplers(rp, 0, &fb, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, prm, sizeof prm);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);

    *ow = w, *oh = h;
    return 1;
#else
    (void)cmd; (void)w; (void)h; (void)ow; (void)oh;
    return 0;
#endif
}

/* ---- joyride's Pause & F1 settings over any GPU picture ------------------
 * Drawn into a compact virtual texture (tw x th, ~9x smaller than 1600p/4K),
 * premultiplied, uploaded to g_ovl_src, and blended over a copy of `pic`
 * (keeping the frozen 3D city intact in g_world/d3dpic while paused). */
static SDL_GPUTexture *g_ovl, *g_ovl_src;
static SDL_GPUTransferBuffer *g_ovl_up;
static uint32_t *g_ovl_buf;
static int g_ovw, g_ovh, g_ovl_sw, g_ovl_sh;
static SDL_GPUTexture *overlay_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph) {
    if (!joyride_overlay_open() || !filter_init() || !g_ovlpipe) return pic;
    int scale = ph / 480;
    if (scale < 1) scale = 1;
    int tw = (pw + scale - 1) / scale, th = (ph + scale - 1) / scale;
    if (tw < 320 || th < 200 || tw > 2048 || th > 2048) { scale = 1; tw = pw; th = ph; }
    if (!g_ovl_src || !g_ovl_up || !g_ovl_buf || g_ovl_sw != tw || g_ovl_sh != th) {
        if (g_ovl_src) SDL_ReleaseGPUTexture(g_gpu, g_ovl_src);
        if (g_ovl_up) SDL_ReleaseGPUTransferBuffer(g_gpu, g_ovl_up);
        free(g_ovl_buf);
        g_ovl_src = make_tex(tw, th, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)((size_t)tw * (size_t)th * 4) };
        g_ovl_up = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
        g_ovl_buf = malloc((size_t)tw * (size_t)th * 4);
        g_ovl_sw = tw, g_ovl_sh = th;
    }
    if (!g_ovl_src || !g_ovl_up || !g_ovl_buf) return pic;
    size_t bytes = (size_t)tw * (size_t)th * 4;
    memset(g_ovl_buf, 0, bytes);
    joyride_overlay_draw(g_ovl_buf, tw, th);
    int n = tw * th;
    for (int i = 0; i < n; i++) {
        uint32_t p = g_ovl_buf[i];
        uint32_t a = p >> 24;
        if (a == 0 || a == 255) continue;
        uint32_t rb = (((p & 0x00FF00FFu) * a) >> 8) & 0x00FF00FFu;
        uint32_t g  = (((p & 0x0000FF00u) * a) >> 8) & 0x0000FF00u;
        g_ovl_buf[i] = (a << 24) | rb | g;
    }
    uint32_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_ovl_up, true);
    if (!map) return pic;
    memcpy(map, g_ovl_buf, bytes);
    SDL_UnmapGPUTransferBuffer(g_gpu, g_ovl_up);
    if (!g_ovl || g_ovw != pw || g_ovh != ph) {
        if (g_ovl) SDL_ReleaseGPUTexture(g_gpu, g_ovl);
        g_ovl = make_tex(pw, ph, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        g_ovw = pw, g_ovh = ph;
    }
    if (!g_ovl) return pic;
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureTransferInfo src = { .transfer_buffer = g_ovl_up, .pixels_per_row = (Uint32)tw, .rows_per_layer = (Uint32)th };
    SDL_GPUTextureRegion dst = { .texture = g_ovl_src, .w = (Uint32)tw, .h = (Uint32)th, .d = 1 };
    SDL_UploadToGPUTexture(cp, &src, &dst, true);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUBlitInfo bl = { .source = { .texture = pic, .w = (Uint32)pw, .h = (Uint32)ph },
                           .destination = { .texture = g_ovl, .w = (Uint32)pw, .h = (Uint32)ph },
                           .load_op = SDL_GPU_LOADOP_DONT_CARE, .filter = SDL_GPU_FILTER_NEAREST };
    SDL_BlitGPUTexture(cmd, &bl);
    SDL_GPUColorTargetInfo ct = { .texture = g_ovl, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return pic;
    float prm[4] = { (float)scale, 0, 0, 0 };
    SDL_BindGPUGraphicsPipeline(rp, g_ovlpipe);
    SDL_GPUTextureSamplerBinding fb = { g_ovl_src, g_near };
    SDL_BindGPUFragmentSamplers(rp, 0, &fb, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, prm, sizeof prm);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
    return g_ovl;
}

/* ---- the city map & circular corner radar (src/platform/map.c) ----------- */

static SDL_GPUTexture *g_maptex;
static int g_map_id = -1;

static int ensure_map_tex(SDL_GPUCommandBuffer *cmd) {
    int size, id;
    const uint8_t *m = joyride_map_picture(&size, &id);
    if (!m) return 0;
    if (!g_maptex || id != g_map_id) {                   /* a city's picture goes up once */
        if (g_maptex) SDL_ReleaseGPUTexture(g_gpu, g_maptex);
        g_maptex = make_tex(size, size, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)(size * size * 4) };
        SDL_GPUTransferBuffer *up = g_maptex ? SDL_CreateGPUTransferBuffer(g_gpu, &bi) : NULL;
        void *map = up ? SDL_MapGPUTransferBuffer(g_gpu, up, false) : NULL;
        if (!map) { if (up) SDL_ReleaseGPUTransferBuffer(g_gpu, up); return 0; }
        memcpy(map, m, (size_t)size * size * 4);
        SDL_UnmapGPUTransferBuffer(g_gpu, up);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureTransferInfo src = { .transfer_buffer = up, .pixels_per_row = (Uint32)size, .rows_per_layer = (Uint32)size };
        SDL_GPUTextureRegion dst = { .texture = g_maptex, .w = (Uint32)size, .h = (Uint32)size, .d = 1 };
        SDL_UploadToGPUTexture(cp, &src, &dst, false);
        SDL_EndGPUCopyPass(cp);
        SDL_ReleaseGPUTransferBuffer(g_gpu, up);
        g_map_id = id;
    }
    return g_maptex != NULL;
}

static void radar_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph, int in_play) {
    if (!in_play || joyride_cfg.radar <= 0 || joyride_map_open() || joyride_overlay_open()) return;
    if (!filter_init() || !g_mappipe || !g_linear || !ensure_map_tex(cmd)) return;
    float d = (float)ph * (joyride_cfg.radar == 2 ? 0.27f : 0.20f);
    if (d < 96.0f) d = 96.0f;
    if (d > (float)pw * 0.42f) d = (float)pw * 0.42f;
    float margin = (float)ph * 0.025f;
    if (margin < 12.0f) margin = 12.0f;
    float rx = margin, ry = (float)ph - margin - d;
    if (joyride_game == 2) {
        uint32_t hud = MEM32(0x672F40u);
        if (hud >= 0x10000u && hud < 0x7F000000u && MEM32(hud + 0xE4u + 0x6F8u) != 0)
            ry -= (float)ph * 0.11f;
    } else if (MEM8(0x784740u) != 0 || MEM8(0x77E7A4u) != 0) {
        ry -= (float)ph * 0.085f;
    }
    float pl[2] = { 0.5f, 0.5f }, ob[8][2];
    int n = joyride_map_dots(pl, ob, 8);
    float heading = 0.0f;
    joyride_player_heading(&heading);
    float az = joyride_autozoom_factor();
    float span = 0.085f + (1.0f - az) * 0.15f;
    if (span < 0.075f) span = 0.075f;
    if (span > 0.15f) span = 0.15f;
    struct {
        float rect[4], view[4], player[4], obj[8][4], count[4];
        float rinfo[4], route[16][4];
    } u = { 0 };
    u.rect[0] = rx, u.rect[1] = ry, u.rect[2] = d;
    u.rect[3] = d / 40.0f < 3.5f ? 3.5f : d / 40.0f;
    u.view[0] = pl[0] - span * 0.5f, u.view[1] = pl[1] - span * 0.5f, u.view[2] = span, u.view[3] = 1.0f;
    u.player[0] = pl[0], u.player[1] = pl[1], u.player[2] = 1.0f, u.player[3] = heading;
    for (int i = 0; i < n; i++) u.obj[i][0] = ob[i][0], u.obj[i][1] = ob[i][1];
    u.count[0] = (float)n;
    u.count[1] = (float)SDL_GetTicks() * 0.001f;
    u.count[2] = joyride_guidance_pulse_boost();
    u.count[3] = 1.0f / span;
    {
        float rpts[32][2];
        int nr = joyride_gps_route(rpts, 32);
        u.rinfo[0] = (float)nr;
        for (int i = 0; i < nr; i++) {
            u.route[i >> 1][(i & 1) ? 2 : 0] = rpts[i][0];
            u.route[i >> 1][(i & 1) ? 3 : 1] = rpts[i][1];
        }
        float wpu = 0.0f, wpv = 0.0f;
        if (joyride_gps_waypoint(&wpu, &wpv, NULL, 0)) {
            u.rinfo[1] = wpu; u.rinfo[2] = wpv; u.rinfo[3] = 1.0f;
        }
    }
    SDL_GPUColorTargetInfo ct = { .texture = pic, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return;
    SDL_BindGPUGraphicsPipeline(rp, g_mappipe);
    SDL_GPUTextureSamplerBinding b = { g_maptex, g_linear };
    SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, &u, sizeof u);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
}

/* Over the picture `pic` (pw x ph), when the interactive city map is open. */
static void map_pass(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph) {
    if (!joyride_map_open() || joyride_overlay_open() || !filter_init() || !g_mappipe || !g_linear) return;
    if (!ensure_map_tex(cmd)) return;
    struct {
        float rect[4], view[4], player[4], obj[8][4], count[4];
        float rinfo[4], route[16][4];
    } u = { 0 };
    float side = (float)(pw < ph ? pw : ph) * 0.88f;
    u.rect[0] = ((float)pw - side) / 2, u.rect[1] = ((float)ph - side) / 2, u.rect[2] = side;
    u.rect[3] = side / 150.0f < 3.5f ? 3.5f : side / 150.0f;
    float pl[2] = { 0.5f, 0.5f }, ob[8][2], view[3] = { 0, 0, 1 }, zoom = 1.0f, heading = 0.0f;
    int follow = 1;
    joyride_map_state(view, &follow, &zoom);
    int n = joyride_map_dots(pl, ob, 8);
    joyride_player_heading(&heading);
    u.view[0] = view[0], u.view[1] = view[1], u.view[2] = view[2], u.view[3] = 0.0f;
    u.player[0] = pl[0], u.player[1] = pl[1], u.player[2] = 1.0f, u.player[3] = heading;
    for (int i = 0; i < n; i++) u.obj[i][0] = ob[i][0], u.obj[i][1] = ob[i][1];
    u.count[0] = (float)n;
    u.count[1] = (float)SDL_GetTicks() * 0.001f;
    u.count[2] = joyride_guidance_pulse_boost();
    u.count[3] = zoom;
    {
        float rpts[32][2];
        int nr = joyride_gps_route(rpts, 32);
        u.rinfo[0] = (float)nr;
        for (int i = 0; i < nr; i++) {
            u.route[i >> 1][(i & 1) ? 2 : 0] = rpts[i][0];
            u.route[i >> 1][(i & 1) ? 3 : 1] = rpts[i][1];
        }
        float wpu = 0.0f, wpv = 0.0f;
        if (joyride_gps_waypoint(&wpu, &wpv, NULL, 0)) {
            u.rinfo[1] = wpu; u.rinfo[2] = wpv; u.rinfo[3] = 1.0f;
        }
    }
    SDL_GPUColorTargetInfo ct = { .texture = pic, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (!rp) return;
    SDL_BindGPUGraphicsPipeline(rp, g_mappipe);
    SDL_GPUTextureSamplerBinding b = { g_maptex, g_linear };
    SDL_BindGPUFragmentSamplers(rp, 0, &b, 1);
    SDL_PushGPUFragmentUniformData(cmd, 0, &u, sizeof u);
    SDL_DrawGPUPrimitives(rp, 3, 1, 0, 0);
    SDL_EndGPURenderPass(rp);
}

static SDL_GPUTexture *ensure_scratch_copy(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph) {
    if (!g_ovl || g_ovw != pw || g_ovh != ph) {
        if (g_ovl) SDL_ReleaseGPUTexture(g_gpu, g_ovl);
        g_ovl = make_tex(pw, ph, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        g_ovw = pw, g_ovh = ph;
    }
    if (!g_ovl) return pic;
    SDL_GPUBlitInfo bl = { .source = { .texture = pic, .w = (Uint32)pw, .h = (Uint32)ph },
                           .destination = { .texture = g_ovl, .w = (Uint32)pw, .h = (Uint32)ph },
                           .load_op = SDL_GPU_LOADOP_DONT_CARE, .filter = SDL_GPU_FILTER_NEAREST };
    SDL_BlitGPUTexture(cmd, &bl);
    return g_ovl;
}

/* JOYRIDE_HEADLESS_GPU=1 with JOYRIDE_GPU_DUMP=<dir>: no window, but the GPU
 * filters, and the result is read back and saved, once a second (tests). */
static void headless_dump(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *src, int w, int h) {
    static const char *dir;
    static uint32_t last;
    static int n;
    if (!dir) dir = getenv("JOYRIDE_GPU_DUMP");
    uint32_t now = hle_ticks_ms();
    if (!dir || (last && now - last < 1000)) { SDL_SubmitGPUCommandBuffer(cmd); return; }
    last = now;
    SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = (Uint32)(w * h * 4) };
    SDL_GPUTransferBuffer *down = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
    if (!down) { SDL_SubmitGPUCommandBuffer(cmd); return; }
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion r = { .texture = src, .w = (Uint32)w, .h = (Uint32)h, .d = 1 };
    SDL_GPUTextureTransferInfo t = { .transfer_buffer = down, .pixels_per_row = (Uint32)w, .rows_per_layer = (Uint32)h };
    SDL_DownloadFromGPUTexture(cp, &r, &t);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (f) { SDL_WaitForGPUFences(g_gpu, true, &f, 1); SDL_ReleaseGPUFence(g_gpu, f); }
    const uint8_t *px = SDL_MapGPUTransferBuffer(g_gpu, down, false);
    char path[1024];
    snprintf(path, sizeof path, "%s/gpu_%04d.ppm", dir, n++);
    FILE *fo = px ? fopen(path, "wb") : NULL;
    if (fo) {
        fprintf(fo, "P6\n%d %d\n255\n", w, h);
        for (int i = 0; i < w * h; i++) { uint8_t rgb[3] = { px[4 * i + 2], px[4 * i + 1], px[4 * i] }; fwrite(rgb, 1, 3, fo); }
        fclose(fo);
    }
    if (px) SDL_UnmapGPUTransferBuffer(g_gpu, down);
    SDL_ReleaseGPUTransferBuffer(g_gpu, down);
}

/* debug.c's report: the next SNAP_FRAMES frames presented are kept, as the
 * GPU made them (screen_NN.png), with the game's surface for the first
 * (cpu.png); each is copied in memory as it goes by and a thread writes the
 * PNGs after, so the frames keep coming at their pace. frames.txt says when
 * each was presented (the report's FRAMES record has the same clock). */
#define SNAP_FRAMES 10
static char g_snap[4300];
static int g_snap_left, g_snap_n;
typedef struct { uint8_t *px; int w, h, pitch; char path[4400]; } shot_t;
static shot_t g_shots[SNAP_FRAMES + 1];
static FILE *g_snap_log;
static uint64_t g_snap_t0;

void joyride_screen_snapshot(const char *dir) {
    if (g_snap_left) return;                               /* one at a time */
    snprintf(g_snap, sizeof g_snap, "%s", dir);
    char path[4400];
    snprintf(path, sizeof path, "%s/frames.txt", dir);
    g_snap_log = fopen(path, "w");
    if (g_snap_log) fprintf(g_snap_log, "frame ms_after_press ns(SDL) kind\n");
    g_snap_t0 = SDL_GetTicksNS();
    g_snap_left = SNAP_FRAMES, g_snap_n = 0;
}

/* the writer has its own copy of the list: a report asked for while it
 * still writes the last one's (seconds at 4K) starts a list of its own */
typedef struct { int n; shot_t s[SNAP_FRAMES + 1]; } shots_t;
static int write_shots(void *arg) {
    shots_t *l = arg;
    for (int i = 0; i < l->n; i++) {
        SDL_Surface *sf = SDL_CreateSurfaceFrom(l->s[i].w, l->s[i].h, SDL_PIXELFORMAT_XRGB8888, l->s[i].px, l->s[i].pitch);
        if (sf) SDL_SavePNG(sf, l->s[i].path), SDL_DestroySurface(sf);
        free(l->s[i].px);
    }
    fprintf(stderr, "[debug] %d frames saved\n", l->n);
    free(l);
    return 0;
}

static void keep_shot(const uint8_t *px, int w, int h, int pitch, const char *name) {
    if (g_snap_n > SNAP_FRAMES) return;
    uint8_t *copy = malloc((size_t)pitch * (size_t)h);
    if (!copy) return;
    memcpy(copy, px, (size_t)pitch * (size_t)h);
    g_shots[g_snap_n].px = copy, g_shots[g_snap_n].w = w, g_shots[g_snap_n].h = h, g_shots[g_snap_n].pitch = pitch;
    snprintf(g_shots[g_snap_n].path, sizeof g_shots[g_snap_n].path, "%s/%s", g_snap, name);
    g_snap_n++;
}

/* `cmd` is submitted with `src` read back and kept; returns a new one */
static SDL_GPUCommandBuffer *snapshot(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *src, int w, int h, const char *name) {
    SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = (Uint32)(w * h * 4) };
    SDL_GPUTransferBuffer *down = SDL_CreateGPUTransferBuffer(g_gpu, &bi);
    if (!down) return cmd;
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion r = { .texture = src, .w = (Uint32)w, .h = (Uint32)h, .d = 1 };
    SDL_GPUTextureTransferInfo t = { .transfer_buffer = down, .pixels_per_row = (Uint32)w, .rows_per_layer = (Uint32)h };
    SDL_DownloadFromGPUTexture(cp, &r, &t);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (f) { SDL_WaitForGPUFences(g_gpu, true, &f, 1); SDL_ReleaseGPUFence(g_gpu, f); }
    const uint8_t *px = SDL_MapGPUTransferBuffer(g_gpu, down, false);
    if (px) keep_shot(px, w, h, w * 4, name), SDL_UnmapGPUTransferBuffer(g_gpu, down);
    SDL_ReleaseGPUTransferBuffer(g_gpu, down);
    return SDL_AcquireGPUCommandBuffer(g_gpu);
}

/* in the presenter, once the frame is made: keep it while a capture runs */
static SDL_GPUCommandBuffer *snap_frame(SDL_GPUCommandBuffer *cmd, SDL_GPUTexture *pic, int pw, int ph,
                                        const uint8_t *px, int w, int h, int pitch, int bpp, int kind) {
    if (!g_snap_left) return cmd;
    int i = SNAP_FRAMES - g_snap_left;
    char name[64];
    if (i == 0 && bpp == 32) keep_shot(px, w, h, pitch, "cpu.png");
    snprintf(name, sizeof name, "screen_%02d.png", i);
    if (g_snap_log) fprintf(g_snap_log, "%d %.2f %llu %d\n", i, (SDL_GetTicksNS() - g_snap_t0) / 1e6,
                            (unsigned long long)SDL_GetTicksNS(), kind);
    if (bpp == 32) cmd = snapshot(cmd, pic, pw, ph, name);
    if (--g_snap_left == 0) {
        if (g_snap_log) fclose(g_snap_log), g_snap_log = NULL;
        shots_t *l = malloc(sizeof *l);
        if (l) {
            l->n = g_snap_n;
            memcpy(l->s, g_shots, sizeof g_shots);
            SDL_Thread *t = SDL_CreateThread(write_shots, "joyride-shots", l);
            if (t) SDL_DetachThread(t);
            else write_shots(l);
        } else for (int k = 0; k < g_snap_n; k++) free(g_shots[k].px);
        g_snap_n = 0;
    }
    return cmd;
}

/* the time between two frames at the cap (0 = uncapped); smooth.c's grid */
uint64_t joyride_screen_frame_ns(void) {
    int fps = cap_fps();
    return fps > 0 ? 1000000000ull / (uint64_t)fps : 0;
}

/* The hardware renderer's CPU layer: the surface is the key colour except
 * where the CPU drew (HUD, text). Find that by bands of 64 rows (pairs of
 * pixels compared at once), tell hwrender.c (its next clear only puts those
 * back), and return each band's extent: only they are converted and sent. */
#define HW_BAND 64
typedef struct { int x0, x1; } band_t;
static int hw_scan(const uint8_t *px, int w, int h, int pitch, band_t *bands) {
#ifndef __ARM_NEON
    static uint32_t *keyrow;                           /* a row of nothing but the key */
    static int keyw;
    if (keyw < w) {
        free(keyrow);
        keyrow = malloc((size_t)w * 4);
        if (!keyrow) { keyw = 0; return 0; }
        for (int i = 0; i < w; i++) keyrow[i] = JOYRIDE_KEY;
        keyw = w;
    }
#endif
    uint32_t va = hle_va(px);
    int nb = (h + HW_BAND - 1) / HW_BAND;
#ifdef __ARM_NEON
    uint32x4_t vkey = vdupq_n_u32(JOYRIDE_KEY);
#endif
    for (int b = 0; b < nb; b++) {
        int x0 = w, x1 = -1;
        for (int y = b * HW_BAND; y < h && y < (b + 1) * HW_BAND; y++) {
            const uint32_t *row = (const uint32_t *)(px + (size_t)y * (size_t)pitch);
#ifdef __ARM_NEON
            int i = 0;
            while (i + 4 <= w && vminvq_u32(vceqq_u32(vld1q_u32(row + i), vkey)) == 0xFFFFFFFFu) i += 4;
            while (i < w && row[i] == JOYRIDE_KEY) i++;
            if (i >= w) continue;                      /* whole row is key: clean */
            if (i < x0) x0 = i;
            int j = w - 1;
            while (j - 3 > x1 && vminvq_u32(vceqq_u32(vld1q_u32(row + j - 3), vkey)) == 0xFFFFFFFFu) j -= 4;
            while (j > x1 && row[j] == JOYRIDE_KEY) j--;
            if (j > x1) x1 = j;
#else
            if (!memcmp(row, keyrow, (size_t)w * 4)) continue;   /* most rows: nothing (vectorised) */
            int i = 0;
            while (i < x0 && row[i] == JOYRIDE_KEY) i++;
            if (i < x0) x0 = i;
            int j = w - 1;
            while (j > x1 && row[j] == JOYRIDE_KEY) j--;
            if (j > x1) x1 = j;
#endif
        }
        if (x1 >= x0) joyride_hw_mark(va, b, x0, x1);
        if (bands) bands[b].x0 = x0, bands[b].x1 = x1;
    }
    return nb;
}

/* ---- the HUD, larger --------------------------------------------------- */

/* The game draws its HUD at the size it had at 640 x 480, at any screen
 * size: at 4K a score is 25 pixels high. With the GPU renderer the CPU's
 * layer is nothing but the HUD and the game's text, so it is enlarged here,
 * by whole times (pixels stay sharp), piece by piece: the layer's pieces
 * (what is drawn, with gaps of up to 16 pixels closed) found on a grid of
 * 8 x 8 cells; a piece near an edge of the screen stays on that edge (the
 * score in its corner), one away from the edges keeps its place from the
 * middle of the screen, scaled (WASTED!, the mission text's lines). */
int joyride_screen_hud_scale(int h) {
    if (joyride_cfg.hud > 0) return joyride_cfg.hud;
    int k = (h + 360) / 720;                          /* 4K: 3, 1440p and 1080p: 2 */
    return k < 1 ? 1 : k;
}

#define HUD_CELL 8
#define HUD_MAXBOX 64
typedef struct { int x, y, w, h; int dx, dy, k; } hudbox_t;
static int hud_boxes(const uint8_t *px, int w, int h, int pitch, const band_t *bands, int nb, int k, hudbox_t *box) {
    static uint8_t *grid;
    static int *stack, gcap;
    int gw = (w + HUD_CELL - 1) / HUD_CELL, gh = (h + HUD_CELL - 1) / HUD_CELL;
    if (gw * gh > gcap) {
        free(grid), free(stack);
        grid = malloc((size_t)gw * gh), stack = malloc(sizeof(int) * (size_t)gw * gh);
        gcap = grid && stack ? gw * gh : 0;
        if (!gcap) return -1;
    }
    memset(grid, 0, (size_t)gw * gh);
    for (int b = 0; b < nb; b++) {                    /* 1: something drawn in the cell */
        if (bands[b].x1 < bands[b].x0) continue;
        for (int y = b * HW_BAND; y < h && y < (b + 1) * HW_BAND; y++) {
            const uint32_t *row = (const uint32_t *)(px + (size_t)y * (size_t)pitch);
            uint8_t *g = grid + (size_t)(y / HUD_CELL) * gw;
            for (int x = bands[b].x0; x <= bands[b].x1; x++)
                if (row[x] != JOYRIDE_KEY) g[x / HUD_CELL] = 1, x |= HUD_CELL - 1;   /* the cell is known: on to the next */
        }
    }
    int n = 0;
    for (int c = 0; c < gw * gh; c++) {               /* the pieces: 2 marks one seen */
        if (grid[c] != 1) continue;
        if (n == HUD_MAXBOX) return -1;
        int sp = 0, x0 = gw, y0 = gh, x1 = -1, y1 = -1;
        stack[sp++] = c, grid[c] = 2;
        while (sp) {
            int e = stack[--sp], ex = e % gw, ey = e / gw;
            if (ex < x0) x0 = ex;
            if (ex > x1) x1 = ex;
            if (ey < y0) y0 = ey;
            if (ey > y1) y1 = ey;
            for (int yy = ey - 2; yy <= ey + 2; yy++)
                for (int xx = ex - 2; xx <= ex + 2; xx++)
                    if (xx >= 0 && yy >= 0 && xx < gw && yy < gh && grid[yy * gw + xx] == 1)
                        grid[yy * gw + xx] = 2, stack[sp++] = yy * gw + xx;
        }
        hudbox_t *o = &box[n++];
        o->x = x0 * HUD_CELL, o->y = y0 * HUD_CELL;
        o->w = (x1 + 1) * HUD_CELL > w ? w - o->x : (x1 + 1 - x0) * HUD_CELL;
        o->h = (y1 + 1) * HUD_CELL > h ? h - o->y : (y1 + 1 - y0) * HUD_CELL;
        int kk = k;
        if (joyride_game == 1 && MEM8(0x7850F4u) != 0 &&
            o->x < 64 && o->y < 64 && o->w <= 220 && o->h <= 96) {
            int pk = h >= 1350 ? 4 : h >= 900 ? 3 : h >= 600 ? 2 : 1;
            if (joyride_cfg.hud > 0 && joyride_cfg.hud + 1 > pk)
                pk = joyride_cfg.hud + 1 <= 5 ? joyride_cfg.hud + 1 : 5;
            if (pk > kk) kk = pk;
            while (kk > k && (o->w * kk > w / 2 || o->h * kk > h / 3)) kk--;
        }
        while (kk > 1 && (o->w * kk > w || o->h * kk > h)) kk--;
        o->k = kk;
    }
    /* Where each piece goes. One near an edge (within 15% of the screen)
     * keeps its distance from that edge, scaled: the score in its corner,
     * the heads above the area's name. The rest (messages: "MISSION
     * COMPLETE!", "Game Paused" over "Secrets Found") go in groups, the
     * lines one above another that belong together: each group grows about
     * its own middle, its lines keeping their gaps, and is moved as a whole
     * to stay on the screen; it stays where the game put it, not pushed
     * away from the middle of the screen. */
    int grp[HUD_MAXBOX];
    for (int i = 0; i < n; i++) grp[i] = -1;
    for (int i = 0; i < n; i++) {
        hudbox_t *o = &box[i];
        int ax = o->x < w * 15 / 100 ? 0 : o->x + o->w > w * 85 / 100 ? w : w / 2;
        int ay = o->y < h * 15 / 100 ? 0 : o->y + o->h > h * 85 / 100 ? h : h / 2;
        if (ay != h / 2 || ax != w / 2) {                 /* near an edge */
            int dw = o->w * o->k, dh = o->h * o->k;
            o->dx = ax + (o->x - ax) * o->k, o->dy = ay + (o->y - ay) * o->k;
            if (o->dx < 0) o->dx = 0;
            if (o->dx + dw > w) o->dx = w - dw;
            if (o->dy < 0) o->dy = 0;
            if (o->dy + dh > h) o->dy = h - dh;
            continue;
        }
        grp[i] = i;                                       /* a message: its own group for now */
    }
    for (int again = 1; again;) {                         /* join the lines one above another */
        again = 0;
        for (int i = 0; i < n; i++)
            for (int j = 0; j < n; j++) {
                if (grp[i] < 0 || grp[j] < 0 || grp[i] == grp[j]) continue;
                hudbox_t *a = &box[i], *b = &box[j];
                int gap = a->y > b->y + b->h ? a->y - (b->y + b->h) : b->y > a->y + a->h ? b->y - (a->y + a->h) : 0;
                int line = a->h > b->h ? a->h : b->h;
                int overlap = a->x < b->x + b->w && b->x < a->x + a->w;
                if (gap <= line && overlap) {
                    int from = grp[j], to = grp[i];
                    for (int m = 0; m < n; m++) if (grp[m] == from) grp[m] = to;
                    again = 1;
                }
            }
    }
    for (int g = 0; g < n; g++) {
        int x0 = w, y0 = h, x1 = 0, y1 = 0, kg = 64, any = 0;
        for (int i = 0; i < n; i++) {
            if (grp[i] != g) continue;
            any = 1;
            hudbox_t *o = &box[i];
            if (o->x < x0) x0 = o->x;
            if (o->y < y0) y0 = o->y;
            if (o->x + o->w > x1) x1 = o->x + o->w;
            if (o->y + o->h > y1) y1 = o->y + o->h;
            if (o->k < kg) kg = o->k;
        }
        if (!any) continue;
        while (kg > 1 && ((x1 - x0) * kg > w || (y1 - y0) * kg > h)) kg--;
        int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        int nx0 = cx + (x0 - cx) * kg, ny0 = cy + (y0 - cy) * kg, nx1 = cx + (x1 - cx) * kg, ny1 = cy + (y1 - cy) * kg;
        int sx = nx0 < 0 ? -nx0 : nx1 > w ? w - nx1 : 0, sy = ny0 < 0 ? -ny0 : ny1 > h ? h - ny1 : 0;
        for (int i = 0; i < n; i++) {
            if (grp[i] != g) continue;
            hudbox_t *o = &box[i];
            o->k = kg;
            o->dx = cx + (o->x - cx) * kg + sx, o->dy = cy + (o->y - cy) * kg + sy;
        }
    }
    return n;
}

/* Upload only the scanned bands of the CPU layer, over a frame texture
 * cleared to transparent (the composite pass keeps what is opaque). */
static int hw_upload(SDL_GPUCommandBuffer *cmd, const uint8_t *px, int w, int h, int pitch) {
    static band_t bands[4096 / HW_BAND + 1];
    static hudbox_t box[HUD_MAXBOX];
    if ((h + HW_BAND - 1) / HW_BAND > (int)(sizeof bands / sizeof *bands)) return 0;
    int nb = hw_scan(px, w, h, pitch, bands);
    int k = joyride_screen_hud_scale(h);
    int want_boxes = k > 1 || (joyride_game == 1 && MEM8(0x7850F4u) != 0 && h >= 600);
    int nbox = want_boxes ? hud_boxes(px, w, h, pitch, bands, nb, k, box) : -1;
    if (nbox >= 0) {                                  /* the pieces, larger, if they fit the buffer */
        size_t need = 0;
        for (int i = 0; i < nbox; i++) need += (size_t)box[i].w * box[i].k * (size_t)box[i].h * box[i].k * 4;
        if (need > (size_t)w * h * 4) nbox = -1;
    }
    if (nbox >= 0) {
        uint8_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_upload, true);
        if (!map) return 0;
        size_t off = 0;
        static uint32_t line[8192];
        for (int i = 0; i < nbox; i++) {
            const hudbox_t *b = &box[i];
            int dw = b->w * b->k;
            for (int y = 0; y < b->h; y++) {
                const uint32_t *row = (const uint32_t *)(px + (size_t)(b->y + y) * (size_t)pitch) + b->x;
                uint32_t *o = (uint32_t *)(map + off);
                if (dw <= (int)(sizeof line / sizeof *line)) {
                    for (int x = 0; x < b->w; x++) {
                        uint32_t v = row[x] == JOYRIDE_KEY ? 0 : row[x] | 0xFF000000u;
                        for (int r = 0; r < b->k; r++) line[x * b->k + r] = v;
                    }
                    for (int r = 0; r < b->k; r++) memcpy(o + (size_t)r * dw, line, (size_t)dw * 4);
                } else {
                    for (int r = 0; r < b->k; r++) {
                        uint32_t *dst = o + (size_t)r * dw;
                        for (int x = 0; x < b->w; x++) {
                            uint32_t v = row[x] == JOYRIDE_KEY ? 0 : row[x] | 0xFF000000u;
                            for (int c = 0; c < b->k; c++) dst[x * b->k + c] = v;
                        }
                    }
                }
                off += (size_t)dw * b->k * 4;
            }
        }
        SDL_UnmapGPUTransferBuffer(g_gpu, g_upload);
        SDL_GPUColorTargetInfo ct = { .texture = g_tex, .load_op = SDL_GPU_LOADOP_CLEAR,
                                      .clear_color = { 0, 0, 0, 0 }, .store_op = SDL_GPU_STOREOP_STORE };
        SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
        if (rp) SDL_EndGPURenderPass(rp);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        off = 0;
        for (int i = 0; i < nbox; i++) {
            const hudbox_t *b = &box[i];
            int dw = b->w * b->k, dh = b->h * b->k;
            SDL_GPUTextureTransferInfo src = { .transfer_buffer = g_upload, .offset = (Uint32)off,
                                               .pixels_per_row = (Uint32)dw, .rows_per_layer = (Uint32)dh };
            SDL_GPUTextureRegion dst = { .texture = g_tex, .x = (Uint32)b->dx, .y = (Uint32)b->dy,
                                         .w = (Uint32)dw, .h = (Uint32)dh, .d = 1 };
            SDL_UploadToGPUTexture(cp, &src, &dst, false);
            off += (size_t)dw * dh * 4;
        }
        SDL_EndGPUCopyPass(cp);
        return 1;
    }
    uint8_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_upload, true);
    if (!map) return 0;
    size_t off = 0;
    for (int b = 0; b < nb; b++) {
        if (bands[b].x1 < bands[b].x0) continue;
        int bw = bands[b].x1 - bands[b].x0 + 1;
        for (int y = b * HW_BAND; y < h && y < (b + 1) * HW_BAND; y++) {
            const uint32_t *row = (const uint32_t *)(px + (size_t)y * (size_t)pitch) + bands[b].x0;
            uint32_t *o = (uint32_t *)(map + off);
            for (int x = 0; x < bw; x++) o[x] = row[x] == JOYRIDE_KEY ? 0 : row[x] | 0xFF000000u;
            off += (size_t)bw * 4;
        }
    }
    SDL_UnmapGPUTransferBuffer(g_gpu, g_upload);
    SDL_GPUColorTargetInfo ct = { .texture = g_tex, .load_op = SDL_GPU_LOADOP_CLEAR,
                                  .clear_color = { 0, 0, 0, 0 }, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (rp) SDL_EndGPURenderPass(rp);
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    off = 0;
    for (int b = 0; b < nb; b++) {
        if (bands[b].x1 < bands[b].x0) continue;
        int bw = bands[b].x1 - bands[b].x0 + 1, y0 = b * HW_BAND, rows = (y0 + HW_BAND <= h ? HW_BAND : h - y0);
        SDL_GPUTextureTransferInfo src = { .transfer_buffer = g_upload, .offset = (Uint32)off,
                                           .pixels_per_row = (Uint32)bw, .rows_per_layer = (Uint32)rows };
        SDL_GPUTextureRegion dst = { .texture = g_tex, .x = (Uint32)bands[b].x0, .y = (Uint32)y0,
                                     .w = (Uint32)bw, .h = (Uint32)rows, .d = 1 };
        SDL_UploadToGPUTexture(cp, &src, &dst, false);
        off += (size_t)bw * (size_t)rows * 4;
    }
    SDL_EndGPUCopyPass(cp);
    return 1;
}

static void present(int flip) {
    const uint8_t *px;
    const uint32_t *pal = NULL;
    int w, h, pitch, bpp;
    unsigned seq = 0;
    if (!hle_dd_frame(&px, &w, &h, &pitch, &bpp, &pal, &seq) &&
        !hle_gdi_window_frame(&px, &w, &h, &pitch, &bpp, &seq)) return;
    if (bpp != 32 && joyride_game == 1) {
        joyride_savegame_menus();   /* the game's menus (16 bits): a level starts afresh */
        joyride_gta1_plus_menus();
    }
    if (flip && joyride_smooth_skip()) {                 /* smooth.c draws this moment itself */
        if (joyride_hw_active() && bpp == 32) hw_scan(px, w, h, pitch, NULL);   /* what to clear next */
        return;
    }
    /* With the GPU renderer, a frame is the world's quads over the CPU's
     * layer, and a draw's quads are used once. A refresh that is not a flip
     * (the window pump's, when 15 ms pass between flips: a step's update
     * at 4K takes about that) has no quads, and showed the CPU layer alone:
     * the HUD over black, a flash. The last frame stays on screen instead. */
    static int last_was_gpu;
    const joyride_quad *pending;
    if (!flip && last_was_gpu && bpp == 32 && joyride_hw_quads(&pending) < 0 && !joyride_overlay_open()) return;
    uint32_t now = hle_ticks_ms();
    if (!flip && !g_force && seq == g_shown_seq && now - g_last_present < 250) return;
    if (!flip && !g_force && now - g_last_present < 15) return;
    g_force = 0;
    g_shown_seq = seq, g_last_present = now;
    g_src_w = w, g_src_h = h;
    uint64_t pt0 = SDL_GetTicksNS();
    if (hle_screen_frame_hook) hle_screen_frame_hook(px, w, h, pitch, bpp);
    uint64_t pt1 = SDL_GetTicksNS();
    if (flip) pace();
    joyride_perf_ns[0] += pt1 - pt0, joyride_perf_ns[1] += SDL_GetTicksNS() - pt1;
    if (!g_gpu || !ensure_resources(w, h)) return;
    SDL_GPUCommandBuffer *cmd;
    SDL_GPUTexture *d3dpic = NULL;                       /* GTA2: Direct3D's picture, drawn on the GPU (d3d_sdlgpu.c) */
    int dpw = 0, dph = 0;
    if (joyride_game == 2) {
        if (!(cmd = SDL_AcquireGPUCommandBuffer(g_gpu))) return;
        if (!(d3dpic = joyride_d3d_picture(cmd, &dpw, &dph))) SDL_SubmitGPUCommandBuffer(cmd);
    }
    int use_gpu_ovl = joyride_overlay_open() && filter_init() && g_ovlpipe;
    int reuse_world = use_gpu_ovl && !d3dpic && last_was_gpu && g_world && bpp == 32 &&
                      g_ww == w && g_wh == h && joyride_hw_quads(&pending) < 0;
    if (d3dpic) {
        /* the whole frame is on the GPU already */
    } else if (reuse_world) {
        /* paused over the GPU hardware renderer: keep frozen 3D city in g_world without 16MB CPU copy */
        if (!(cmd = SDL_AcquireGPUCommandBuffer(g_gpu))) return;
    } else if (joyride_hw_active() && bpp == 32 && (!joyride_overlay_open() || use_gpu_ovl)) {
        /* the hardware renderer: only the CPU's few pixels go up */
        if (!(cmd = SDL_AcquireGPUCommandBuffer(g_gpu))) return;
        if (!hw_upload(cmd, px, w, h, pitch)) { SDL_SubmitGPUCommandBuffer(cmd); return; }
    } else {
        /* converted straight into the upload buffer; stage in cached RAM only when software-blending the overlay */
        int ok = 0;
        if (!use_gpu_ovl && joyride_overlay_open()) {
            static uint32_t *sw_ovl_buf;
            static size_t sw_ovl_cap;
            size_t need = (size_t)w * (size_t)h * 4;
            if (need > sw_ovl_cap) {
                free(sw_ovl_buf);
                sw_ovl_buf = malloc(need);
                sw_ovl_cap = sw_ovl_buf ? need : 0;
            }
            if (!sw_ovl_buf) return;
            ok = convert_to(sw_ovl_buf, px, w, h, pitch, bpp, pal);
            if (ok) {
                joyride_overlay_draw(sw_ovl_buf, w, h);
                uint32_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_upload, true);
                if (!map) return;
                memcpy(map, sw_ovl_buf, need);
                SDL_UnmapGPUTransferBuffer(g_gpu, g_upload);
            }
        } else {
            uint32_t *map = SDL_MapGPUTransferBuffer(g_gpu, g_upload, true);
            if (!map) return;
            ok = convert_to(map, px, w, h, pitch, bpp, pal);
            SDL_UnmapGPUTransferBuffer(g_gpu, g_upload);
        }
        if (!ok) return;
        if (joyride_hw_active() && bpp == 32) hw_scan(px, w, h, pitch, NULL);
        if (!(cmd = SDL_AcquireGPUCommandBuffer(g_gpu))) return;
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureTransferInfo src = { .transfer_buffer = g_upload, .offset = 0,
                                           .pixels_per_row = (Uint32)w, .rows_per_layer = (Uint32)h };
        SDL_GPUTextureRegion dst = { .texture = g_tex, .w = (Uint32)w, .h = (Uint32)h, .d = 1 };
        SDL_UploadToGPUTexture(cp, &src, &dst, true);
        SDL_EndGPUCopyPass(cp);
    }

    SDL_GPUTexture *pic = d3dpic ? d3dpic : (reuse_world ? g_world : g_tex);       /* what goes to the window */
    int pw = d3dpic ? dpw : (reuse_world ? g_ww : w), ph = d3dpic ? dph : (reuse_world ? g_wh : h);
    int in_play = (joyride_game == 2 ? joyride_gta2_in_play() : joyride_pad_in_play()) && !joyride_movie_playing();
    static int last_view3d_mode;
    if (!reuse_world) {
        if (bpp == 32) joyride_gbuf_size(pitch / 4, h);      /* texfilter.c and hwrender.c use this */
        const joyride_quad *quads;
        int nq = joyride_hw_quads(&quads);
        last_was_gpu = nq >= 0 || (last_was_gpu && !flip);
        if (nq >= 0) {                                       /* the world was drawn by the GPU */
            if (in_play && joyride_view3d_active() && view3d_pass(cmd, w, h, &pw, &ph)) {
                pic = g_world;
                last_view3d_mode = joyride_cfg.view3d;
            } else if (hw_pass(cmd, quads, nq, w, h, &pw, &ph)) {
                pic = g_world;
                last_view3d_mode = JOYRIDE_VIEW_CLASSIC;
            }
            joyride_hw_done();
        } else if (joyride_texfilter == 2 && filter_init()) {
            const uint32_t *gb;
            int gw, gh;
            if (joyride_gbuf_frame(&gb, &gw, &gh) && gw >= w && gh >= h && filter_pass(cmd, gb, gw, gh, w, h)) pic = g_filt;
        }
        joyride_gbuf_done();
    } else if (in_play && joyride_view3d_active() && last_view3d_mode != joyride_cfg.view3d) {
        if (view3d_pass(cmd, w, h, &pw, &ph)) {
            pic = g_world;
            last_view3d_mode = joyride_cfg.view3d;
        }
    }
    if (use_gpu_ovl) pic = overlay_pass(cmd, pic, pw, ph);   /* fast GPU-composited F1/Pause overlay */
    if (in_play) joyride_guidance_step();
    int need_overlay = (in_play && joyride_cfg.radar > 0 && !joyride_map_open() && !joyride_overlay_open()) ||
                       (joyride_map_open() && !joyride_overlay_open()) ||
                       joyride_hud_overlay_active(in_play);
    if (d3dpic && pic == d3dpic && need_overlay) pic = ensure_scratch_copy(cmd, pic, pw, ph);
    radar_pass(cmd, pic, pw, ph, in_play);
    map_pass(cmd, pic, pw, ph);
    hud_overlay_pass(cmd, pic, pw, ph, in_play);
    if (g_snap_left && !(cmd = snap_frame(cmd, pic, pw, ph, px, w, h, pitch, bpp, joyride_smooth_frame_kind()))) return;
    joyride_debug_frame(2, 0, 0);                        /* debug.c's record: presented */
    SDL_GPUTexture *swap = NULL;
    Uint32 sw = 0, sh = 0;
    if (!g_win) {
        /* headless: the game's picture as it is, or (JOYRIDE_GPU_DUMP_SIZE=
         * WxH) a window of that size as it would show, for checking the
         * presenting (backdrops, the movie) without a window */
        static int vw = -1, vh;
        static SDL_GPUTexture *virt;
        if (vw < 0) {
            const char *e = getenv("JOYRIDE_GPU_DUMP_SIZE");
            vw = 0;
            if (e && sscanf(e, "%dx%d", &vw, &vh) == 2 && vw > 0 && vh > 0 && vw <= 8192 && vh <= 8192)
                virt = make_tex(vw, vh, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        }
        if (!virt) { headless_dump(cmd, pic, pw, ph); return; }
        swap = virt, sw = (Uint32)vw, sh = (Uint32)vh;
    } else {
        hle_block_begin();                               /* a wait for the display: let timers run */
        uint64_t at0 = SDL_GetTicksNS();
        int ok = SDL_WaitAndAcquireGPUSwapchainTexture(cmd, g_win, &swap, &sw, &sh);
        joyride_perf_ns[2] += SDL_GetTicksNS() - at0;
        hle_block_end();
        if (!ok || !swap || !sw || !sh) { SDL_SubmitGPUCommandBuffer(cmd); return; }
    }

    place(w, h, (int)sw, (int)sh);                       /* the game's size sets the shape */
    if (movie_pass(cmd, pic, pw, ph, w, h, swap, (int)sw, (int)sh)) {
        if (!g_win) headless_dump(cmd, swap, (int)sw, (int)sh);
        else SDL_SubmitGPUCommandBuffer(cmd);
        return;
    }
    int clear = !backdrop_pass(cmd, swap, (int)sw, (int)sh, w, h);
    if ((joyride_cfg.crt > JOYRIDE_CRT_OFF || joyride_cfg.voodoo) && crt_pass(cmd, pic, pw, ph, swap, (int)sw, (int)sh, clear)) {
        /* rendered directly to swapchain through native Metal 3dfx Voodoo + CRT / Scanlines pipeline */
    } else if (g_mode == MODE_SHARP && (g_dst.w > pw || g_dst.h > ph)) {
        int k = (int)ceil(fmax(g_dst.w / pw, g_dst.h / ph));
        if (!g_pre || g_pw != pw * k || g_ph != ph * k) {
            if (g_pre) SDL_ReleaseGPUTexture(g_gpu, g_pre);
            g_pre = make_tex(pw * k, ph * k, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            g_pw = pw * k, g_ph = ph * k;
        }
        if (g_pre) {
            blit(cmd, pic, pw, ph, g_pre, (SDL_FRect){ 0, 0, (float)g_pw, (float)g_ph }, SDL_GPU_FILTER_NEAREST, 0);
            blit(cmd, g_pre, g_pw, g_ph, swap, g_dst, SDL_GPU_FILTER_LINEAR, clear);
        } else {
            blit(cmd, pic, pw, ph, swap, g_dst, SDL_GPU_FILTER_LINEAR, clear);
        }
    } else {
        SDL_GPUFilter f = g_mode == MODE_SMOOTH || g_mode == MODE_SHARP ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
        blit(cmd, pic, pw, ph, swap, g_dst, f, clear);
    }
    if (!g_win) headless_dump(cmd, swap, (int)sw, (int)sh);
    else SDL_SubmitGPUCommandBuffer(cmd);
}

/* The game drew into the primary (a blit, an Unlock, a Flip). */
static void primary_changed(void) {
    if (!g_headless && !pthread_equal(pthread_self(), g_video_thread)) return;
    present(joyride_flipping || hle_dd_flipping());
}
static void present_gdi(void) { present(0); }

/* the overlay asks: show the frame again (with the overlay as it is now) */
void joyride_screen_refresh(void) {
    static int busy;                      /* a script key from inside present */
    if (busy || (!g_headless && !pthread_equal(pthread_self(), g_video_thread))) return;
    busy = 1;
    g_force = 1;
    present(0);
    busy = 0;
}

/* ---- input ------------------------------------------------------------- */

/* window coordinates (points) -> game pixels, clamped to the picture */
static void to_game(float x, float y, int *gx, int *gy) {
    int w = g_src_w, h = g_src_h, bpp;
    if (w <= 0 || h <= 0) hle_dd_mode(&w, &h, &bpp);
    float d = g_win ? SDL_GetWindowPixelDensity(g_win) : 1.0f;
    x *= d, y *= d;
    if (g_dst.w <= 0 || g_dst.h <= 0 || w <= 0 || h <= 0) { *gx = (int)x, *gy = (int)y; return; }
    int ix = (int)((x - g_dst.x) * w / g_dst.w), iy = (int)((y - g_dst.y) * h / g_dst.h);
    *gx = ix < 0 ? 0 : ix >= w ? w - 1 : ix;
    *gy = iy < 0 ? 0 : iy >= h ? h - 1 : iy;
}

static void set_fullscreen(int on) {
    g_fullscreen = on;
    if (g_win) SDL_SetWindowFullscreen(g_win, on);
    if (g_win) { if (on) SDL_HideCursor(); else SDL_ShowCursor(); }
}

int joyride_screen_scaling(int set) {
    if (set >= 0 && set < MODE_COUNT) { g_mode = set; g_shown_seq = ~0u; }
    return g_mode;
}
const char *joyride_screen_scaling_name(int i) { return i >= 0 && i < MODE_COUNT ? k_modes[i] : NULL; }
const char *joyride_screen_scaling_label(int i) { return i >= 0 && i < MODE_COUNT ? k_mode_labels[i] : "integer-sharp (full screen)"; }
SDL_GPUDevice *joyride_screen_device(void) { return g_gpu; }
void joyride_screen_pixels(int *w, int *h) {             /* the window's drawable size, 0 headless */
    *w = *h = 0;
    if (g_win) SDL_GetWindowSizeInPixels(g_win, w, h);
}

/* V-Sync on: mailbox where there is one (a new frame replaces a waiting
 * one, no tearing and no stall on the display; pace() keeps the rate),
 * else the display's own pace. Off: shown at once (it may tear), where
 * the driver allows it. */
static SDL_GPUPresentMode present_mode(int vsync) {
    if (joyride_cfg.airplay) return SDL_GPU_PRESENTMODE_VSYNC;
    if (!vsync && SDL_WindowSupportsGPUPresentMode(g_gpu, g_win, SDL_GPU_PRESENTMODE_IMMEDIATE)) return SDL_GPU_PRESENTMODE_IMMEDIATE;
    return SDL_WindowSupportsGPUPresentMode(g_gpu, g_win, SDL_GPU_PRESENTMODE_MAILBOX)
         ? SDL_GPU_PRESENTMODE_MAILBOX : SDL_GPU_PRESENTMODE_VSYNC;
}
void joyride_screen_vsync(int on) {
    if (!g_gpu || !g_win) return;
    SDL_GPUPresentMode pm = present_mode(on);
    SDL_SetGPUSwapchainParameters(g_gpu, g_win, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, pm);
    fprintf(stderr, "[screen] %s present\n", pm == SDL_GPU_PRESENTMODE_MAILBOX ? "mailbox" : pm == SDL_GPU_PRESENTMODE_IMMEDIATE ? "immediate" : "vsync");
}

int joyride_screen_fullscreen(int set) {
    if (set >= 0 && set != g_fullscreen) set_fullscreen(set);
    return g_fullscreen;
}

/* A key, from the keyboard or a script (joyride_screen_key): the overlay,
 * joyride's own keys, then the game. */
static void key_event(SDL_Scancode sc, int down, int repeat, SDL_Keymod mod) {
    if (hle_screen_key_hook && hle_screen_key_hook((int)sc, down)) return;
    if (joyride_overlay_open() && down && sc != SDL_SCANCODE_F11 &&
        joyride_overlay_key((int)sc, down, repeat)) return;
    if ((sc == SDL_SCANCODE_Q && (mod & SDL_KMOD_GUI)) && down && !repeat) {
        joyride_quit_to_os(1);
        return;
    }
    if ((sc == SDL_SCANCODE_RETURN && (mod & SDL_KMOD_ALT)) ||
        (sc == SDL_SCANCODE_F && (mod & SDL_KMOD_GUI)) || sc == SDL_SCANCODE_F11) {
        if (down && !repeat) {
            set_fullscreen(!g_fullscreen);
            joyride_cfg.fullscreen = g_fullscreen;
            joyride_config_save();
            if (joyride_overlay_open()) joyride_screen_refresh();
        }
        return;
    }
    if (sc == SDL_SCANCODE_F4) {
        if (down && !repeat) {
            if (mod & SDL_KMOD_SHIFT)
                joyride_cfg.voodoo = !joyride_cfg.voodoo;
            else
                joyride_cfg.crt = (joyride_cfg.crt + 1) % JOYRIDE_CRT_COUNT;
            joyride_config_save();
            if (joyride_cfg.voodoo && joyride_cfg.crt > JOYRIDE_CRT_OFF)
                joyride_toast("Display: %s + 3dfx Voodoo", joyride_crt_label(joyride_cfg.crt));
            else if (joyride_cfg.voodoo)
                joyride_toast("Display: 3dfx Voodoo");
            else
                joyride_toast("Display: %s", joyride_crt_label(joyride_cfg.crt));
            joyride_screen_refresh();
        }
        return;
    }
    if (sc == SDL_SCANCODE_F5 && !joyride_overlay_open()) {
        if (down && !repeat) {
            joyride_quicksave_trigger();
            joyride_screen_refresh();
        }
        return;
    }
    if (sc == SDL_SCANCODE_F9 && !joyride_overlay_open()) {
        if (down && !repeat) {
            if (!joyride_pager_open() && joyride_brief_dismiss()) {
                joyride_screen_refresh();
                return;
            }
            joyride_pager_toggle();
        }
        return;
    }
    if (sc == SDL_SCANCODE_BACKSPACE && down && !repeat && !joyride_overlay_open() &&
        !joyride_pager_open() && !joyride_map_open() && !joyride_osk_open()) {
        if ((joyride_game == 2 ? joyride_gta2_in_play() : joyride_pad_in_play()) &&
            (joyride_brief_dismiss() || joyride_retry_prompt_dismiss())) {
            joyride_screen_refresh();
            return;
        }
    }
    if (joyride_pager_open() && !joyride_overlay_open()) {
        if (joyride_pager_key((int)sc, down, repeat)) {
            return;
        }
    }
    /* Keyboard R retry hold is polled continuously in guidance.c (0.90s hold
     * with radial fill ring); swallow R while the retry prompt is active so
     * it does not leak to the guest. */
    if (sc == SDL_SCANCODE_R && !joyride_overlay_open() &&
        !joyride_map_open() && !joyride_pager_open() && joyride_retry_prompt_active()) {
        return;
    }
    if (sc == SDL_SCANCODE_G && down && !repeat && joyride_game == 1 && !joyride_overlay_open() &&
        !joyride_map_open() && !joyride_pager_open() && !joyride_osk_open() && joyride_pad_in_play()) {
        joyride_guidance_route_nearest_spray();
        return;
    }
    if (joyride_map_open() && !joyride_overlay_open()) {
        if (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_M) {
            if (down && !repeat) { joyride_map_toggle(); joyride_screen_refresh(); }
            return;
        }
        if (sc == SDL_SCANCODE_EQUALS || sc == SDL_SCANCODE_KP_PLUS) {
            if (down) { joyride_map_control(0.0f, 0.0f, +0.22f, 0); joyride_screen_refresh(); }
            return;
        }
        if (sc == SDL_SCANCODE_MINUS || sc == SDL_SCANCODE_KP_MINUS) {
            if (down) { joyride_map_control(0.0f, 0.0f, -0.22f, 0); joyride_screen_refresh(); }
            return;
        }
        if (sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_DOWN || sc == SDL_SCANCODE_LEFT || sc == SDL_SCANCODE_RIGHT) {
            if (down) {
                float dx = sc == SDL_SCANCODE_RIGHT ? 0.10f : sc == SDL_SCANCODE_LEFT ? -0.10f : 0.0f;
                float dy = sc == SDL_SCANCODE_DOWN  ? 0.10f : sc == SDL_SCANCODE_UP   ? -0.10f : 0.0f;
                joyride_map_control(dx, dy, 0.0f, 0);
                joyride_screen_refresh();
            }
            return;
        }
        if (sc == SDL_SCANCODE_SPACE || sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER || sc == SDL_SCANCODE_R) {
            if (down && !repeat) { joyride_map_control(0.0f, 0.0f, 0.0f, 1); joyride_screen_refresh(); }
            return;
        }
        if (sc == SDL_SCANCODE_W) {
            if (down && !repeat) { joyride_gps_toggle_at_cursor(); joyride_screen_refresh(); }
            return;
        }
    }
    if (joyride_game != 1) {                             /* GTA2: F1 is joyride's settings, M the map, + and - its zoom; the rest, the game's */
        if (sc == SDL_SCANCODE_F1 && joyride_overlay_key((int)sc, down, repeat)) return;
        if ((sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_F6 || sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER) &&
            joyride_quit_asking()) joyride_overlay_key((int)sc, down, repeat);   /* the answer to the game's question: the game's */
        else if ((sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_F6) && joyride_gta2_in_play()) {   /* in play: the pause menu */
            if (joyride_overlay_key((int)sc, down, repeat)) return;
        }
        if (sc == SDL_SCANCODE_M) {                      /* the city map (map.c) */
            if (down && !repeat) joyride_map_toggle();
            return;
        }
        if (sc == SDL_SCANCODE_F2 || sc == SDL_SCANCODE_F3) {   /* the radio: the previous, the next station (GTA2's F1) */
            if (down && !repeat) joyride_gta2_radio(sc == SDL_SCANCODE_F3 ? +1 : -1);
            return;
        }
        if (sc == SDL_SCANCODE_EQUALS || sc == SDL_SCANCODE_KP_PLUS || sc == SDL_SCANCODE_MINUS || sc == SDL_SCANCODE_KP_MINUS) {
            if (down) joyride_camera_zoom(sc == SDL_SCANCODE_EQUALS || sc == SDL_SCANCODE_KP_PLUS ? +1 : -1);
            return;
        }
        int vk = vk_of(sc);
        if (vk) hle_input_key(down, (uint32_t)vk, scan_of(sc));
        return;
    }
    if (sc == SDL_SCANCODE_F1 || sc == SDL_SCANCODE_F6 || sc == SDL_SCANCODE_ESCAPE || joyride_overlay_open() ||
        ((sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER) && joyride_quit_asking())) {   /* F6, Esc in play: the pause menu */
        if (joyride_overlay_key((int)sc, down, repeat)) return;
    }
    if (sc == SDL_SCANCODE_F3 && down && !repeat && !joyride_overlay_open()) {
        joyride_cfg.lighting = (joyride_cfg.lighting + 1) % JOYRIDE_LIGHT_COUNT;
        joyride_config_save();
        joyride_toast("Lighting: %s", joyride_lighting_label(joyride_cfg.lighting));
        joyride_screen_refresh();
        return;
    }
    if (sc == SDL_SCANCODE_F7 || sc == SDL_SCANCODE_F8) {   /* debugging (debug.c) */
        if (down && !repeat) sc == SDL_SCANCODE_F7 ? joyride_debug_report() : joyride_debug_give();
        return;
    }
    if ((sc == SDL_SCANCODE_X || sc == SDL_SCANCODE_Z) && joyride_pad_in_play() &&
        !joyride_overlay_open() && !joyride_map_open() && !joyride_pager_open() &&
        !joyride_osk_open() && joyride_net_driveby() < 0) {
        uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
        if (MEM32(rec + 0xA4u) == 2u) {
            if (down && !repeat) joyride_gta1_cycle_weapon(sc == SDL_SCANCODE_X ? +1 : -1);
            return;
        }
    }
    if (sc == SDL_SCANCODE_M) {                          /* the city map (map.c) */
        if (down && !repeat) joyride_map_toggle();
        return;
    }
    if (sc == SDL_SCANCODE_V && !joyride_overlay_open() && !joyride_map_open() &&
        !joyride_pager_open() && !joyride_osk_open() && joyride_pad_in_play()) {
        if (down && !repeat) joyride_view3d_cycle();
        return;
    }
    if ((sc == SDL_SCANCODE_Q || sc == SDL_SCANCODE_E) && joyride_view3d_active() &&
        !joyride_overlay_open() && !joyride_map_open() && !joyride_pager_open() && !joyride_osk_open()) {
        if (down) joyride_view3d_look(sc == SDL_SCANCODE_Q ? +0.10f : -0.10f, 0.0f, 0);
        return;
    }
    if (sc == SDL_SCANCODE_EQUALS || sc == SDL_SCANCODE_KP_PLUS || sc == SDL_SCANCODE_MINUS || sc == SDL_SCANCODE_KP_MINUS) {
        int dir = sc == SDL_SCANCODE_EQUALS || sc == SDL_SCANCODE_KP_PLUS ? +1 : -1;
        if (down) joyride_camera_zoom(dir);
        return;                                          /* zoom the game (display.c) */
    }
    int vk = vk_of(sc);
    if (vk) hle_input_key(down, (uint32_t)vk, scan_of(sc));
}

void joyride_screen_key(int sdl_scancode, int down) { key_event((SDL_Scancode)sdl_scancode, down, 0, 0); }

void hle_screen_pump(void) {
    SDL_Event e;
    while (g_win && SDL_PollEvent(&e)) {
        switch (e.type) {
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED: {
            uint32_t hw = hle_first_hwnd();
            if (hw && !g_close_asked) { g_close_asked = 1; hle_post_message(hw, WM_CLOSE, 0, 0); }
            else hle_exit(0);                            /* asked twice, or no window to ask */
            break;
        }
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
            key_event(e.key.scancode, e.type == SDL_EVENT_KEY_DOWN, e.key.repeat, e.key.mod);
            break;
        case SDL_EVENT_MOUSE_MOTION: {
            int gx, gy;
            to_game(e.motion.x, e.motion.y, &gx, &gy);
            hle_input_mouse(WM_MOUSEMOVE, gx, gy);
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
            int gx, gy, down = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            to_game(e.button.x, e.button.y, &gx, &gy);
            uint32_t m = e.button.button == SDL_BUTTON_RIGHT ? (down ? WM_RBUTTONDOWN : WM_RBUTTONUP)
                       : e.button.button == SDL_BUTTON_MIDDLE ? (down ? WM_MBUTTONDOWN : WM_MBUTTONUP)
                       : (down ? WM_LBUTTONDOWN : WM_LBUTTONUP);
            hle_input_mouse(m, gx, gy);
            break;
        }
        case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED:
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
            joyride_pad_event(&e);                       /* src/platform/pad.c */
            break;
        case SDL_EVENT_MOUSE_WHEEL: {
            float y = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
            if (joyride_map_open() && !joyride_overlay_open()) {
                if (y != 0) joyride_map_wheel(y);
            } else if (y != 0) {
                hle_input_wheel((int)(y * 120));
            }
            break;
        }
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
            g_shown_seq = ~0u;
            joyride_overlay_display_changed();
            joyride_overlay_dirty();
            break;
        case SDL_EVENT_WINDOW_EXPOSED:
            g_shown_seq = ~0u;
            joyride_overlay_dirty();
            break;
        default: break;
        }
    }
    joyride_osk_pump();
    joyride_pad_poll();                                  /* the pad in menus, L3+R3; GTA2's in play (pad.c) */
    if (hle_screen_poll_hook) hle_screen_poll_hook();
    if (!joyride_overlay_open()) present(0);
}

/* ---- set-up -------------------------------------------------------------- */

/* The GPU device: Vulkan first. joyride's shaders are SPIR-V (glslc), and
 * on Windows SDL would pick Direct3D 12, which takes DXIL: the GPU renderer
 * and filter then turned themselves off and the game drew on the CPU, at
 * 20 frames a second. Another driver only if there is no Vulkan. */
static SDL_GPUDevice *gpu_device(void) {
    int debug = getenv("JOYRIDE_GPU_DEBUG") != NULL;
#ifdef __APPLE__
    /* Apple Silicon macOS: go straight to native Metal with embedded MSL shaders */
    SDL_GPUDevice *d = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_MSL, debug, "metal");
    if (!d) d = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_MSL, debug, NULL);
#else
    const SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_MSL;
    SDL_GPUDevice *d = SDL_CreateGPUDevice(formats, debug, "vulkan");
    if (!d) d = SDL_CreateGPUDevice(formats, debug, NULL);
#endif
    if (d) fprintf(stderr, "[screen] GPU: %s\n", SDL_GetGPUDeviceDriver(d));
    return d;
}

int hle_screen_desktop(int *w, int *h) {
    if (g_headless || !SDL_WasInit(SDL_INIT_VIDEO)) return 0;
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(g_win ? SDL_GetDisplayForWindow(g_win) : SDL_GetPrimaryDisplay());
    if (!dm) return 0;
    /* in pixels: with desktop scaling (Wayland's 150%, say) the mode is in
     * scaled units, a size no screen has. Offered as one more mode, it also
     * pushed the last of the list, 3840x2160 at 32 bits, past what the
     * game's mode table holds, and the game played in 16 bits, where the GPU
     * renderer and filter can't help. */
    float d = dm->pixel_density > 0 ? dm->pixel_density : 1.0f;
    *w = (int)lrintf((float)dm->w * d), *h = (int)lrintf((float)dm->h * d);
    return 1;
}

int hle_screen_open(const char *title, int fullscreen, int headless) {
    g_headless = headless, g_fullscreen = fullscreen;
    g_video_thread = pthread_self();
    hle_set_pump_hook(hle_screen_pump);
    hle_dd_primary_hook = primary_changed;
    hle_gdi_window_hook = present_gdi;
    const char *m = getenv("JOYRIDE_SCALE");
    for (int i = 0; m && i < MODE_COUNT; i++) if (!strcmp(m, k_modes[i])) g_mode = i;
    if (headless) {
        /* JOYRIDE_HEADLESS_GPU=1: a GPU device without a window (tests) */
        if (getenv("JOYRIDE_HEADLESS_GPU") && SDL_InitSubSystem(SDL_INIT_VIDEO))
            g_gpu = gpu_device();
        return 0;
    }

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");        /* SIGINT and SIGTERM end the process */
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) { fprintf(stderr, "[screen] SDL: %s\n", SDL_GetError()); return -1; }
    SDL_DisableScreenSaver();                             /* lean-back controller play: never dim or drop AirPlay */
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    joyride_pad_init();
    g_win = SDL_CreateWindow(title, 1280, 960, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY
                                               | (fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
    if (!g_win) { fprintf(stderr, "[screen] window: %s\n", SDL_GetError()); return -1; }
    {                                                     /* joyride's icon (art/) */
        SDL_Surface *icon = SDL_LoadPNG_IO(SDL_IOFromConstMem(joyride_icon_png, sizeof joyride_icon_png), true);
        if (icon) SDL_SetWindowIcon(g_win, icon), SDL_DestroySurface(icon);
    }
    g_gpu = gpu_device();
    if (!g_gpu || !SDL_ClaimWindowForGPUDevice(g_gpu, g_win)) {
        fprintf(stderr, "[screen] SDL_GPU: %s\n", SDL_GetError());
        return -1;
    }
    SDL_GPUPresentMode pm = present_mode(joyride_cfg.vsync);
    SDL_SetGPUSwapchainParameters(g_gpu, g_win, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, pm);
    if (fullscreen) SDL_HideCursor();
    fprintf(stderr, "[screen] SDL %d.%d.%d, %s video, SDL_GPU on %s, %s present, F1 settings, F11 fullscreen\n",
            SDL_VERSIONNUM_MAJOR(SDL_GetVersion()), SDL_VERSIONNUM_MINOR(SDL_GetVersion()),
            SDL_VERSIONNUM_MICRO(SDL_GetVersion()), SDL_GetCurrentVideoDriver(), SDL_GetGPUDeviceDriver(g_gpu),
            pm == SDL_GPU_PRESENTMODE_MAILBOX ? "mailbox" : pm == SDL_GPU_PRESENTMODE_IMMEDIATE ? "immediate" : "vsync");
    return 0;
}
