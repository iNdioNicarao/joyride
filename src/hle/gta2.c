/*
 * gta2.c - what GTA2 asks of Windows that win32hle does not answer, and
 * joyride does for it alone (main.c: joyride_gta2_init, before boot).
 *
 * DirectX's version. GTA2 decides it by trying DirectMusic (0x0044DB50):
 * LoadLibraryA("DMUSIC.DLL"), then CoCreateInstance(CLSID_DirectMusic,
 * IID_IDirectMusic); if both work it records 6.1 (0x601 at 0x5E96FC),
 * releases the object and frees the library, and otherwise stops with
 * "Incorrect version of DirectX". It never uses DirectMusic: its music is
 * Miles'. So DMUSIC.DLL is a module with nothing in it, and DirectMusic an
 * object with only IUnknown.
 *
 * DirectInput 8 (DirectInput8Create, its one import from DINPUT8.dll):
 * win32hle has DirectInput 3 and 5. DirectInput 8's interfaces are theirs
 * slot for slot, with more at the end: IDirectInput8A adds
 * EnumDevicesBySemantics and ConfigureDevices, IDirectInputDevice8A adds
 * EnumEffectsInFile, WriteEffectToFile, BuildActionMap, SetActionMap and
 * GetImageInfo. So the object is win32hle's, given a longer copy of its
 * vtable, and each device CreateDevice makes the same; the extra methods
 * say they are not supported (GTA2 reads the keyboard with
 * GetDeviceState). The keys are win32hle's, fed from SDL as GTA1's are.
 *
 * Gamma: Dmavideo.dll's Vid_SetGamma (0x01002D20) asks the primary surface
 * for IDirectDrawGammaControl and uses it without checking it got one
 * (Windows always has it). Served through hle_dd_surface_qi_hook: an object
 * that keeps the ramp the game sets (joyride_gta2_gamma, for the presenter).
 *
 * Direct3D's devices, in Windows' order. d3ddll.dll's gbh_Init numbers the
 * devices IDirect3D3::EnumDevices offers (those it accepts, from 1) and
 * takes number 2 (0x00E01B90): on Windows with DirectX 6 that is the
 * Direct3D HAL, after the software RGB Emulation. win32hle offers the HAL
 * alone, so gbh_Init found no number 2, gave up, and gbh_BeginScene used
 * the device it never made. Here RGB Emulation comes first (the HAL's
 * capabilities, as a software device's), then the HAL as win32hle has it.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "win32hle.h"
#include "ddraw_int.h"
#include "joyride_hle.h"

static const uint8_t CLSID_DirectMusic[16] = {               /* 636B9F10-0C7D-11D1-95B2-0020AFDC7421 */
    0x10, 0x9F, 0x6B, 0x63, 0x7D, 0x0C, 0xD1, 0x11, 0x95, 0xB2, 0x00, 0x20, 0xAF, 0xDC, 0x74, 0x21 };

static const win32hle_shim dmusic_methods[] = {
    { "IDirectMusic::QueryInterface", hle_com_QueryInterface },
    { "IDirectMusic::AddRef",         hle_com_AddRef },
    { "IDirectMusic::Release",        hle_com_Release },
    { NULL, NULL }
};

static uint32_t dmusic_create(const uint8_t *iid, uint32_t *out) {
    (void)iid;
    static uint32_t vt;
    if (!vt) vt = hle_com_vtable(dmusic_methods);
    *out = hle_com_new(vt, 8);
    return 0;                                                 /* S_OK */
}

/* ---- IDirectDrawGammaControl ---- */
static uint16_t g_ramp[3][256];
static int g_ramp_set;

const uint16_t *joyride_gta2_gamma(void) { return g_ramp_set ? &g_ramp[0][0] : NULL; }

static void gamma_ramp_init(void) {
    for (int c = 0; c < 3; c++) for (int i = 0; i < 256; i++) g_ramp[c][i] = (uint16_t)(i * 257);
}
static void gc_GetGammaRamp(void) {                          /* (this, flags, DDGAMMARAMP*) */
    if (A32(2)) memcpy(hle_ptr(A32(2)), g_ramp, sizeof g_ramp);
    RET(0, 3);
}
static void gc_SetGammaRamp(void) {
    if (A32(2)) { memcpy(g_ramp, hle_ptr(A32(2)), sizeof g_ramp); g_ramp_set = 1; }
    RET(0, 3);
}
static const win32hle_shim gamma_methods[] = {
    { "IDirectDrawGammaControl::QueryInterface", hle_com_QueryInterface },
    { "IDirectDrawGammaControl::AddRef", hle_com_AddRef }, { "IDirectDrawGammaControl::Release", hle_com_Release },
    { "IDirectDrawGammaControl::GetGammaRamp", gc_GetGammaRamp },
    { "IDirectDrawGammaControl::SetGammaRamp", gc_SetGammaRamp }, { NULL, NULL } };

static uint32_t surface_qi(uint32_t surface, const uint8_t *iid) {
    static const uint8_t IID_IDirectDrawGammaControl[16] = {    /* 69C11C3E-B46B-11D1-AD7A-00C04FC29B4E */
        0x3E, 0x1C, 0xC1, 0x69, 0x6B, 0xB4, 0xD1, 0x11, 0xAD, 0x7A, 0x00, 0xC0, 0x4F, 0xC2, 0x9B, 0x4E };
    (void)surface;
    if (memcmp(iid, IID_IDirectDrawGammaControl, 16)) return 0;
    static uint32_t vt;
    if (!vt) vt = hle_com_vtable(gamma_methods);
    return hle_com_new(vt, 8);
}

/* ---- IDirect3D3::EnumDevices ---- */
static void d3_EnumDevices(void) {                           /* (this, callback, ctx) */
    static uint32_t rgb_guid, hal_guid, rgb_name, hal_name, found;
    static const uint8_t IID_RGB[16] = {                     /* A4665C60-2673-11CF-A31A-00AA00B93356 */
        0x60, 0x5C, 0x66, 0xA4, 0x73, 0x26, 0xCF, 0x11, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56 };
    enum { DESC = 252 };
    if (!found) {
        rgb_guid = hle_va(hle_alloc(16)), memcpy(hle_ptr(rgb_guid), IID_RGB, 16);
        hal_guid = hle_va(hle_alloc(16));
        rgb_name = hle_guest_strdup("RGB Emulation"), hal_name = hle_guest_strdup("Direct3D HAL");
        found = hle_va(hle_alloc(20 + 2 * DESC));            /* D3DFINDDEVICERESULT: size, guid, hw, sw */
    }
    uint32_t search = hle_va(hle_alloc(64));
    memset(hle_ptr(search), 0, 64);
    MEM32(search) = 64;
    MEM32(found) = 20 + 2 * DESC;
    MEM32(found + 20) = MEM32(found + 20 + DESC) = DESC;
    uint32_t fargs[3] = { A32(0), search, found };
    hle_call_guest(hle_resolve("IDirect3D3::FindDevice"), 3, fargs);   /* the HAL: its guid and description */
    hle_free(hle_ptr(search));
    memcpy(hle_ptr(hal_guid), hle_ptr(found + 4), 16);
    uint32_t hal = found + 20;
    uint32_t none = hle_va(hle_alloc(DESC));
    memset(hle_ptr(none), 0, DESC);
    MEM32(none) = DESC;
    uint32_t rgb[6] = { rgb_guid, rgb_name, rgb_name, none, hal, A32(2) };          /* software: hw empty */
    uint32_t hw[6]  = { hal_guid, hal_name, hal_name, hal, none, A32(2) };
    if (hle_call_guest(A32(1), 6, rgb) != 0) hle_call_guest(A32(1), 6, hw);       /* D3DENUMRET_OK: go on */
    hle_free(hle_ptr(none));
    RET(0, 3);
}

#define DIERR_UNSUPPORTED 0x80004001u
static void no2(void) { RET(DIERR_UNSUPPORTED, 2); }
static void no4(void) { RET(DIERR_UNSUPPORTED, 4); }
static void no5(void) { RET(DIERR_UNSUPPORTED, 5); }
static void no6(void) { RET(DIERR_UNSUPPORTED, 6); }

/* a copy of the vtable at `vt` (n slots) with the methods after it */
static uint32_t longer(uint32_t vt, int n, const win32hle_shim *more) {
    int m = 0;
    while (more[m].name) m++;
    uint32_t *nv = (uint32_t *)hle_alloc(4u * (uint32_t)(n + m));
    for (int k = 0; k < n; k++) nv[k] = MEM32(vt + 4u * (uint32_t)k);
    win32hle_register(more);
    for (int k = 0; k < m; k++) nv[n + k] = hle_resolve(more[k].name);
    return hle_va(nv);
}

static const win32hle_shim dev8_more[] = {
    { "IDirectInputDevice8A::EnumEffectsInFile", no5 }, { "IDirectInputDevice8A::WriteEffectToFile", no5 },
    { "IDirectInputDevice8A::BuildActionMap", no4 }, { "IDirectInputDevice8A::SetActionMap", no4 },
    { "IDirectInputDevice8A::GetImageInfo", no2 }, { NULL, NULL } };
static uint32_t g_create_device, g_vt_dev8, g_get_state;

/* The keyboard, as GTA2's menus read it, without keys held over from play.
 * The key that answers the quit prompt (Enter, or the pad's A) is still
 * down when the "player quit" screen comes up a moment later, and that
 * screen takes a key down as a new press: it chose its first item, "replay
 * previous area", at once, and the level began again (on Windows, setting
 * the screen up took longer than a press). The menus read the keyboard
 * here and play does not, so when they start reading it again after a
 * while, the keys down then stay up for the game until they are let go. */
static void dev8_GetDeviceState(void) {                      /* (this, size, data) */
    uint32_t args[3] = { A32(0), A32(1), A32(2) };
    uint32_t hr = hle_call_guest(g_get_state, 3, args);
    if (hr != 0 || args[1] != 256 || !args[2]) RET(hr, 3);   /* the keyboard's 256 DIK bytes only */
    static uint8_t held[256];
    static uint32_t last_ms;
    uint8_t *k = (uint8_t *)hle_ptr(args[2]);
    uint32_t now = hle_ticks_ms();
    if (!last_ms || now - last_ms > 250)
        for (int i = 0; i < 256; i++) held[i] = (uint8_t)(k[i] & 0x80);
    last_ms = now;
    for (int i = 0; i < 256; i++)
        if (held[i]) {
            if (k[i] & 0x80) k[i] = 0;
            else held[i] = 0;
        }
    RET(hr, 3);
}
static const win32hle_shim dev8_state[] = { { "IDirectInputDevice8A::GetDeviceState", dev8_GetDeviceState }, { NULL, NULL } };

static void di8_CreateDevice(void) {                         /* (this, guid, &device, outer) */
    uint32_t args[4] = { A32(0), A32(1), A32(2), A32(3) };
    uint32_t hr = hle_call_guest(g_create_device, 4, args);
    if (hr == 0 && args[2] && MEM32(args[2])) {
        uint32_t dev = MEM32(args[2]);
        if (!g_vt_dev8) {
            g_vt_dev8 = longer(MEM32(dev), 27, dev8_more);   /* IDirectInputDevice2A's 27 */
            g_get_state = MEM32(g_vt_dev8 + 9 * 4);          /* slot 9: GetDeviceState */
            win32hle_register(dev8_state);
            MEM32(g_vt_dev8 + 9 * 4) = hle_resolve(dev8_state[0].name);
        }
        MEM32(dev) = g_vt_dev8;
    }
    RET(hr, 4);
}

static const win32hle_shim di8_more[] = {
    { "IDirectInput8A::EnumDevicesBySemantics", no6 }, { "IDirectInput8A::ConfigureDevices", no5 }, { NULL, NULL } };
static const win32hle_shim di8_create_device[] = { { "IDirectInput8A::CreateDevice", di8_CreateDevice }, { NULL, NULL } };

static void x_DirectInput8Create(void) {                     /* (hinst, version, riid, &out, outer) */
    uint32_t out = A32(3);
    uint32_t tmp = hle_va(hle_alloc(4));
    uint32_t args[4] = { A32(0), 0x0500u, tmp, 0 };
    uint32_t hr = hle_call_guest(hle_resolve("DirectInputCreateA"), 4, args);
    if (hr != 0) RET(hr, 5);
    uint32_t di = MEM32(tmp);
    static uint32_t vt8;
    if (!vt8) {
        uint32_t vt = MEM32(di);
        g_create_device = MEM32(vt + 12u);                    /* slot 3 */
        vt8 = longer(vt, 9, di8_more);                        /* IDirectInput2A's 9 */
        win32hle_register(di8_create_device);
        MEM32(vt8 + 12u) = hle_resolve("IDirectInput8A::CreateDevice");
    }
    MEM32(di) = vt8;
    if (out) MEM32(out) = di;
    RET(0, 5);
}

/* ---- the rest of what it imports that nothing else answers ---- */
static void u_GetKeyboardLayoutNameA(void) {                 /* (char buf[9]) */
    if (A32(0)) strcpy((char *)hle_ptr(A32(0)), "00000409"); /* US English */
    RET(1, 1);
}
static void u_FindWindowExA(void) { RET(0, 4); }            /* no other window: a second copy finds none */
static void a_IsTextUnicode(void) { RET(0, 3); }           /* its files are ANSI */
static void x_DirectPlayLobbyCreateA(void) {                /* #5 (guid, &lobby, outer, data, size): not started by a lobby */
    if (A32(1)) MEM32(A32(1)) = 0;
    RET(0x80004005u, 5);                                     /* E_FAIL */
}
/* Bink, what win32hle's bink.c leaves: BinkOpenMiles hands back the sound
 * system to give BinkSetSoundSystem (bink.c plays the sound itself, so any
 * function will do: this one); the rest are a primary-surface buffer's
 * placement and a statistics report. */
static void b_OpenMiles(void) { RET(hle_resolve("_BinkOpenMiles@4"), 1); }
/* The intro: GTA2 opens a BinkBuffer and points it at DirectDraw's primary
 * surface (BinkBufferSetDDPrimary), so the movie goes straight to the
 * screen. win32hle's buffer (bink.c) is a GDI game's, blitted onto the
 * window, which a DirectDraw game never shows: here its blit goes to that
 * surface instead, its 32-bit pixels made the surface's 16 (565). The
 * buffer is bink.c's BINKBUFFER: Width +0, Height +4, Buffer +20,
 * BufferPitch +24, and its own offset (BinkBufferSetOffset) at +240. */
static uint32_t g_bink_primary;
static void b_BufferSetDDPrimary(void) { g_bink_primary = A32(0); RET(1, 1); }
static void b_BufferBlit(void) {                             /* (buf, rects, n) */
    uint32_t b = A32(0);
    surf_t *d = g_bink_primary ? hle_dd_surf(g_bink_primary) : NULL;
    if (b && d && d->px && d->bpp == 16) {
        int w = (int)MEM32(b), h = (int)MEM32(b + 4), pitch = (int)MEM32(b + 24);
        int dx = (int)MEM32(b + 240), dy = (int)MEM32(b + 244);
        const uint8_t *src = (const uint8_t *)hle_ptr(MEM32(b + 20));
        for (int y = 0; y < h; y++) {
            int ty = dy + y;
            if (ty < 0 || ty >= d->h) continue;
            const uint8_t *row = src + (size_t)y * (size_t)pitch;
            uint16_t *out = (uint16_t *)(d->px + (size_t)ty * (size_t)d->pitch);
            for (int x = 0; x < w; x++) {
                int tx = dx + x;
                if (tx < 0 || tx >= d->w) continue;
                const uint8_t *p = row + 4 * x;                  /* B, G, R */
                out[tx] = (uint16_t)((p[2] >> 3) << 11 | (p[1] >> 2) << 5 | p[0] >> 3);
            }
        }
        hle_dd_mark(d);
    }
    RET(1, 3);
}
static void b_BufferCheckWinPos(void) { RET(0, 3); }
static void b_GetSummary(void) { if (A32(1)) memset(hle_ptr(A32(1)), 0, 128); RET(0, 2); }

static const win32hle_shim gta2_shims[] = {
    { "DirectInput8Create", x_DirectInput8Create },
    { "GetKeyboardLayoutNameA", u_GetKeyboardLayoutNameA },
    { "FindWindowExA", u_FindWindowExA },
    { "IsTextUnicode", a_IsTextUnicode },
    { "dplayx.dll#5", x_DirectPlayLobbyCreateA },
    { "_BinkOpenMiles@4", b_OpenMiles },
    { "_BinkBufferSetDDPrimary@4", b_BufferSetDDPrimary },
    { "_BinkBufferBlit@12", b_BufferBlit },
    { "IDirect3D3::EnumDevices", d3_EnumDevices },
    { "_BinkBufferCheckWinPos@12", b_BufferCheckWinPos },
    { "_BinkGetSummary@8", b_GetSummary },
    { NULL, NULL }
};

void joyride_gta2_init(void) {
    win32hle_register(gta2_shims);
    gamma_ramp_init();
    hle_dd_surface_qi_hook = surface_qi;
    joyride_empty_dll("dmusic.dll");
    hle_com_register_class(CLSID_DirectMusic, dmusic_create);
}

/* ---- cheats ----
 * GTA2's debug flags: bytes it sets at start (0x00451930) from the values
 * its registry's Debug key holds (there at all: on), and reads in play.
 * Its own cheats, typed as a player's name, come to the same. Joyride's are
 * set every frame while on (gta2_hooks.c, at a frame's start), so nothing
 * the game does in between undoes them, and cleared once when turned off;
 * the registry is left alone. "All weapons" is given as a level starts. */
static const struct { const char *key, *label; uint32_t addr; } k_cheats[] = {
    { "weapons",      "All weapons",    0x5EAD74u },     /* get_all_weapons */
    { "invulnerable", "Invulnerable",   0x5EAD71u },     /* do_invulnerable */
    { "lives",        "Infinite lives", 0x5EAD61u },     /* do_infinite_lives */
    { "keepweapons",  "Keep weapons",   0x5EAD9Eu },     /* keep_weapons_after_death */
    { "shopping",     "Free shopping",  0x5EAD84u },     /* do_free_shopping */
    { "nopolice",     "No police",      0x5EAD5Eu },     /* skip_police */
};
#define N_CHEATS (int)(sizeof k_cheats / sizeof *k_cheats)
int joyride_gta2_cheat_count(void) { return N_CHEATS; }
const char *joyride_gta2_cheat_key(int i) { return i >= 0 && i < N_CHEATS ? k_cheats[i].key : NULL; }
const char *joyride_gta2_cheat_label(int i) { return i >= 0 && i < N_CHEATS ? k_cheats[i].label : NULL; }

void joyride_gta2_cheats_apply(void) {
    static uint32_t was;
    uint32_t on = joyride_cfg.cheats;
    for (int i = 0; i < N_CHEATS; i++) {
        uint32_t b = 1u << i;
        if (on & b) MEM8(k_cheats[i].addr) = 1;
        else if (was & b) MEM8(k_cheats[i].addr) = 0;
    }
    was = on;
}

/* the arrows the HUD drew last frame, a bit each (gta2_hooks.c), for the map */
static uint32_t g_arrows_shown;
void joyride_gta2_arrows_set(uint32_t bits) { g_arrows_shown = bits; }
uint32_t joyride_gta2_arrows_shown(void) { return g_arrows_shown; }

/* The radio: GTA2 changes station on F1 (the next of the district's five),
 * and its sound object (0x5DCBC8) takes a request for the next or the
 * previous one (+0x5504; 0x004B2CD0, through 0x004105A0, which loads it:
 * a byte, nonzero for the next), acted on when the player is in a car. F1
 * is joyride's settings; the d-pad (pad_gta2.c) asks here, and the request
 * goes in at the next frame's start (gbh.c), on the game's own thread. */
static volatile int g_radio_ask;
static int g_gta2_station_idx;
static const char *const k_gta2_stations[11] = {
    "Head Radio", "Rockstar Radio", "KREZ", "Lo-Fi FM", "Futuro FM",
    "Funami FM", "Lithium FM", "Rebel Radio", "Osmosis", "Heavenly Radio", "KGBH"
};
const char *joyride_gta2_radio_name(void) {
    int idx = g_gta2_station_idx;
    if (idx < 0 || idx >= 11) idx = 0;
    return k_gta2_stations[idx];
}
void joyride_gta2_radio(int dir) {
    g_gta2_station_idx = (g_gta2_station_idx + (dir >= 0 ? 1 : -1) + 11) % 11;
    g_radio_ask = dir;
    joyride_toast("FM: %s", k_gta2_stations[g_gta2_station_idx]);
}
void joyride_gta2_frame_start(void) {
    joyride_overlay_hold_point();                        /* the settings open: the game held (overlay.c) */
    joyride_gta2_cheats_apply();                         /* the cheats that are on */
    int dir = g_radio_ask;
    if (!dir) return;
    g_radio_ask = 0;
    uint32_t arg = dir > 0;
    hle_call_guest(0x004105A0u, 1, &arg);
}

/* the frame being drawn, between the game's steps (gta2_hooks.c, gbh.c) */
float joyride_gta2_lerp_t = -1.0f;
uint32_t joyride_gta2_lerp_step;
int joyride_gta2_lerp_real;
