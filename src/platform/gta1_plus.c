/*
 * joyride - GTA 1 / London community modernizations & cut-content restorations:
 *   1. Restored San Andreas streetcars / trams (0x46B2F7, 0x46BDA2 splice).
 *   2. 5-heart on-foot player health buffer + "Stop, Drop & Roll" fire extinguish.
 *   3. Drive-through thin street furniture (poles, signs, hydrants; GTA 2 style).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

#define PLAYER_REC_BASE 0x74F160u
#define PLAYER_REC_STEP 444u
#define PED_POOL_BASE   0x7284E0u
#define PED_STRIDE      256u
#define OBJ_POOL_BASE   0x6B40D0u
#define OBJ_STRIDE      0x88u
#define OBJ_POOL_MAX    0xDACu
#define MAX_PROP_TYPES  128u

static int valid_guest_ptr(uint32_t va) {
    return va >= 0x400000u && va < 0x790000u;
}

static int active_player(int p) {
    if (p >= 0 && p < 4) return p;
    return (int)(MEM32(0x74F83Cu) & 3u);
}

static uint32_t player_rec(int p) {
    return PLAYER_REC_BASE + (uint32_t)(p & 3) * PLAYER_REC_STEP;
}

/* ---- 1. Restored San Andreas Trams --------------------------------------- */

int joyride_trams_enabled(void) {
    return joyride_game == 1 && joyride_cfg.trams && joyride_net_driveby() < 0;
}

/* ---- 2. 5-Heart Player Health Buffer + "Stop, Drop & Roll" --------------- */

static int      g_hp[4]             = { 100, 100, 100, 100 };
static uint16_t g_real_armor[4]     = { 0, 0, 0, 0 };
static uint8_t  g_vshield[4]        = { 0, 0, 0, 0 };
static uint8_t  g_was_dead[4]       = { 0, 0, 0, 0 };
static uint64_t g_hit_flash_ms[4]   = { 0, 0, 0, 0 };
static int      g_prev_jump[4]      = { 0, 0, 0, 0 };
static int      g_hearts_inited[4]  = { 0, 0, 0, 0 };
static int32_t  g_last_section      = -1;

/* ---- 4. Restored 5th Weapon: The Firebomb / Molotov ---------------------- */

#define MAX_FLYING_BOMBS 8
typedef struct {
    int active;
    int owner;
    int step, total_steps;
    float sx, sy, tx, ty;
    uint32_t z_16_16;
} flying_bomb_t;

static uint8_t       g_fb_ammo[4]          = { 0, 0, 0, 0 };
static uint8_t       g_fb_equipped[4]      = { 0, 0, 0, 0 };
static uint64_t      g_fb_next_throw_ms[4] = { 0, 0, 0, 0 };
static uint8_t       g_fb_prev_ammo[4][4];
static int           g_fb_ammo_tracked[4]  = { 0, 0, 0, 0 };
static uint8_t       g_prev_crate_ctr      = 0;
static int           g_crate_ctr_inited    = 0;
static flying_bomb_t g_flying[MAX_FLYING_BOMBS];

static void reset_firebombs(void) {
    for (int i = 0; i < 4; i++) {
        g_fb_ammo[i] = 0;
        g_fb_equipped[i] = 0;
        g_fb_next_throw_ms[i] = 0;
        g_fb_ammo_tracked[i] = 0;
        memset(g_fb_prev_ammo[i], 0, sizeof g_fb_prev_ammo[i]);
    }
    g_prev_crate_ctr = 0;
    g_crate_ctr_inited = 0;
    memset(g_flying, 0, sizeof g_flying);
}

/* ---- 3. Drive-Through Thin Street Furniture ------------------------------ */

static uint32_t g_prop_tbl_snap     = 0;
static int32_t  g_prop_sec_snap     = -1;
static uint32_t g_prop_ntypes       = 0;
static uint16_t g_prop_orig_st[MAX_PROP_TYPES];
static uint8_t  g_prop_thin[MAX_PROP_TYPES];
static int      g_prop_applied      = 0;
static uint32_t g_prop_scan_tick    = 0;

static int ped_is_burning(uint32_t ped) {
    if (!ped || MEM8(ped + 0x49u) == 0u) return 0;
    uint32_t pst = MEM32(ped + 0x70u);
    if (pst == 0xCu || pst == 0x17u) return 0;
    int16_t fid = (int16_t)MEM16(ped + 0x58u);
    return fid >= 0 && fid < (int16_t)OBJ_POOL_MAX &&
           MEM16(OBJ_POOL_BASE + (uint32_t)fid * OBJ_STRIDE + 0x0Cu) != 0u;
}

static void reset_health_state(void) {
    for (int i = 0; i < 4; i++) {
        g_hp[i] = 100;
        g_real_armor[i] = 0;
        g_vshield[i] = 0;
        g_was_dead[i] = 0;
        g_hit_flash_ms[i] = 0;
        g_prev_jump[i] = 0;
        g_hearts_inited[i] = 0;
    }
}

void joyride_gta1_plus_menus(void) {
    reset_health_state();
    reset_firebombs();
    g_last_section = -1;
    g_prop_tbl_snap = 0;
    g_prop_sec_snap = -1;
    g_prop_ntypes = 0;
    g_prop_applied = 0;
}

static int banner_is_death_or_bust(void) {
    if (!MEM8(0x785102u)) return 0;
    char txt[45];
    for (uint32_t i = 0; i < 44u; i++) {
        uint8_t ch = MEM8(0x77EC80u + i);
        if (ch >= 'a' && ch <= 'z') ch = (uint8_t)(ch - 32u);
        txt[i] = ch ? (char)ch : ' ';
    }
    txt[44] = 0;
    return strstr(txt, "WAST") != NULL || strstr(txt, "BUST") != NULL;
}

uint16_t joyride_gta1_real_armor(int p) {
    if (joyride_game != 1) return 0u;
    int pi = active_player(p);
    uint32_t rec = player_rec(pi);
    uint16_t raw = MEM16(rec + 0x190u);
    if (g_vshield[pi]) {
        if (raw > 1u) return raw;
        return 0u;
    }
    return raw;
}

void joyride_gta1_set_real_armor(int p, uint16_t armor) {
    if (joyride_game != 1) return;
    int pi = active_player(p);
    uint32_t rec = player_rec(pi);
    g_real_armor[pi] = armor;
    g_vshield[pi] = 0;
    MEM16(rec + 0x190u) = armor;
    if (MEM32(rec + 0xA4u) == 2u) {
        uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
        if (pid < 512u) MEM8(PED_POOL_BASE + pid * PED_STRIDE + 0x4Au) = armor > 0u ? 1u : 0u;
    }
}

int joyride_gta1_hearts_tenth(int p, int *flash_out, int *burning_out) {
    if (flash_out) *flash_out = 0;
    if (burning_out) *burning_out = 0;
    if (joyride_game != 1) return 10;
    int pi = active_player(p);
    uint32_t rec = player_rec(pi);
    if (flash_out) *flash_out = (SDL_GetTicks() < g_hit_flash_ms[pi]) ? 1 : 0;
    if (burning_out && MEM32(rec + 0xA4u) == 2u) {
        uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
        if (pid < 512u && ped_is_burning(PED_POOL_BASE + pid * PED_STRIDE))
            *burning_out = 1;
    }
    if (g_was_dead[pi]) return 0;
    int hp = g_hp[pi];
    if (hp <= 0) return 0;
    int tenths = (hp + 9) / 10;
    if (tenths > 10) tenths = 10;
    return tenths;
}

static void step_hearts(int p, uint32_t rec) {
    int on_foot = (MEM32(rec + 0xA4u) == 2u);
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    uint32_t ped = (on_foot && pid < 512u) ? (PED_POOL_BASE + pid * PED_STRIDE) : 0u;
    uint32_t pst = ped ? MEM32(ped + 0x70u) : 0u;
    int hearts_on = (joyride_cfg.hearts && joyride_net_driveby() < 0 && MEM8(0x502F34u) != 0u);
    uint16_t raw_arm = MEM16(rec + 0x190u);

    if (!hearts_on) {
        if (g_vshield[p]) {
            g_vshield[p] = 0;
            if (raw_arm == 1u) MEM16(rec + 0x190u) = 0u;
            if (ped && MEM16(rec + 0x190u) == 0u) MEM8(ped + 0x4Au) = 0u;
        }
        g_real_armor[p] = MEM16(rec + 0x190u);
        g_hearts_inited[p] = 0;
        return;
    }

    if (!g_hearts_inited[p]) {
        g_hearts_inited[p] = 1;
        g_hp[p] = 100;
        g_vshield[p] = 0;
        g_was_dead[p] = 0;
        g_real_armor[p] = raw_arm;
    }

    int dead_now = banner_is_death_or_bust() ||
                   (ped && (MEM8(ped + 0x49u) == 0u || pst == 0xCu || pst == 0x17u));
    if (dead_now) {
        g_was_dead[p] = 1;
        g_vshield[p] = 0;
        return;
    }

    if (g_was_dead[p]) {
        g_was_dead[p] = 0;
        g_hp[p] = 100;
        g_vshield[p] = 0;
        g_real_armor[p] = raw_arm;
        if (ped) MEM8(ped + 0x49u) = 100u;
    } else {
        if (g_vshield[p]) {
            if (raw_arm == 0u) {
                /* Virtual heart-shield absorbed an unarmored lethal hit */
                g_vshield[p] = 0;
                g_real_armor[p] = 0u;
                g_hp[p] = (g_hp[p] > 20) ? (g_hp[p] - 20) : 10;
                g_hit_flash_ms[p] = SDL_GetTicks() + 260u;
                joyride_pad_rumble(30000, 38000, 110);
                if (ped && MEM8(ped + 0x49u) > (uint8_t)g_hp[p])
                    MEM8(ped + 0x49u) = (uint8_t)g_hp[p];
            } else if (raw_arm > 1u) {
                /* Armor pickup or Invulnerable cheat topped armor up */
                g_vshield[p] = 0;
                g_real_armor[p] = raw_arm;
                g_hp[p] = 100;
                if (ped && MEM8(ped + 0x49u) > 0u) MEM8(ped + 0x49u) = 100u;
            } else {
                g_real_armor[p] = 0u;
            }
        } else {
            if (raw_arm > g_real_armor[p] && raw_arm >= 3u) {
                g_hp[p] = 100;
                if (ped && MEM8(ped + 0x49u) > 0u) MEM8(ped + 0x49u) = 100u;
            }
            g_real_armor[p] = raw_arm;
        }

        if (ped) {
            int ped_hp = (int)MEM8(ped + 0x49u);
            if (ped_hp > 0 && ped_hp < g_hp[p]) {
                g_hp[p] = ped_hp;
                g_hit_flash_ms[p] = SDL_GetTicks() + 220u;
            } else if (ped_hp > g_hp[p]) {
                MEM8(ped + 0x49u) = (uint8_t)g_hp[p];
            }
        }
    }

    int invuln = (joyride_cfg.gta1_cheats & 2u) != 0u;
    int burning = ped_is_burning(ped);
    int want_shield = !invuln && (g_real_armor[p] == 0u) && (g_hp[p] > 20) && !burning;
    if (want_shield) {
        g_vshield[p] = 1;
        MEM16(rec + 0x190u) = 1u;
        if (ped) MEM8(ped + 0x4Au) = 1u;
    } else if (g_vshield[p]) {
        g_vshield[p] = 0;
        MEM16(rec + 0x190u) = g_real_armor[p];
        if (ped && g_real_armor[p] == 0u) MEM8(ped + 0x4Au) = 0u;
    }
}

/* ---- 3. Drive-Through Thin Street Furniture ------------------------------ */

static void apply_prop_statuses(int breakable, int scan_world) {
    if (!valid_guest_ptr(g_prop_tbl_snap) || g_prop_ntypes == 0u) return;
    uint16_t want = breakable ? 1u : 3u;
    uint16_t from = breakable ? 3u : 1u;
    for (uint32_t t = 0; t < g_prop_ntypes; t++) {
        if (!g_prop_thin[t]) continue;
        uint32_t info = MEM32(g_prop_tbl_snap + t * 4u);
        if (!valid_guest_ptr(info)) continue;
        /* Leave info+0x12 (class) untouched so single-sprite poles never swap to sprite+1 */
        MEM16(info + 0x0Eu) = want;
    }
    if (!scan_world) return;
    for (uint32_t id = 0; id < OBJ_POOL_MAX; id++) {
        uint32_t obj = OBJ_POOL_BASE + id * OBJ_STRIDE;
        if (MEM16(obj + 0x0Cu) == 0u) continue;
        uint16_t t = MEM16(obj + 0x10u);
        if (t < g_prop_ntypes && g_prop_thin[t] && MEM16(obj + 0x08u) == from)
            MEM16(obj + 0x08u) = want;
    }
}

static void step_smash_props(int32_t section) {
    uint32_t n_types = MEM32(0x728438u);
    uint32_t tbl = MEM32(0x728444u);
    if (n_types == 0u || !valid_guest_ptr(tbl)) return;
    if (n_types > MAX_PROP_TYPES) n_types = MAX_PROP_TYPES;

    if (tbl != g_prop_tbl_snap || section != g_prop_sec_snap || n_types != g_prop_ntypes) {
        g_prop_tbl_snap = tbl;
        g_prop_sec_snap = section;
        g_prop_ntypes = n_types;
        g_prop_applied = 0;
        for (uint32_t t = 0; t < n_types; t++) {
            g_prop_orig_st[t] = 0u;
            g_prop_thin[t] = 0u;
            uint32_t info = MEM32(tbl + t * 4u);
            if (!valid_guest_ptr(info)) continue;
            uint16_t st = MEM16(info + 0x0Eu);
            uint32_t w = MEM32(info + 0x00u);
            uint32_t h = MEM32(info + 0x04u);
            g_prop_orig_st[t] = st;
            if (st == 3u && t < 0x4Eu && t != 0x54u &&
                w > 0u && w <= (24u << 16) && h > 0u && h <= (24u << 16)) {
                g_prop_thin[t] = 1u;
            }
        }
    }

    int want_smash = (joyride_cfg.smash_props && joyride_net_driveby() < 0);
    if (want_smash != g_prop_applied) {
        g_prop_applied = want_smash;
        apply_prop_statuses(want_smash, 1);
        g_prop_scan_tick = 0;
    } else if (want_smash) {
        if ((++g_prop_scan_tick & 15u) == 0u) apply_prop_statuses(1, 1);
    }
}

/* ---- 4. Restored 5th Weapon: The Firebomb / Molotov ---------------------- */

uint8_t joyride_gta1_firebomb_ammo(int p) {
    if (joyride_game != 1 || joyride_net_driveby() >= 0) return 0u;
    return g_fb_ammo[active_player(p)];
}

void joyride_gta1_give_firebombs(int p, int add_ammo) {
    if (joyride_game != 1 || joyride_net_driveby() >= 0) return;
    int pi = active_player(p);
    int v = (int)g_fb_ammo[pi] + add_ammo;
    if (v < 0) v = 0;
    if (v > 99) v = 99;
    g_fb_ammo[pi] = (uint8_t)v;
    if (g_fb_ammo[pi] == 0u) g_fb_equipped[pi] = 0u;
}

void joyride_gta1_set_firebomb(int p, uint8_t ammo, int equipped) {
    if (joyride_game != 1 || joyride_net_driveby() >= 0) return;
    int pi = active_player(p);
    if (ammo > 99u) ammo = 99u;
    g_fb_ammo[pi] = ammo;
    g_fb_equipped[pi] = (equipped && ammo > 0u) ? 1u : 0u;
    g_fb_ammo_tracked[pi] = 0;
    if (g_fb_equipped[pi]) {
        uint32_t rec = player_rec(pi);
        MEM32(rec + 0x148u) = 0u;
        if (MEM32(rec + 0xA4u) == 2u) {
            uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
            if (pid < 512u) MEM32(PED_POOL_BASE + pid * PED_STRIDE + 0x60u) = 0u;
        }
    }
}

uint32_t joyride_gta1_active_weapon(int p, uint8_t *ammo_out) {
    if (ammo_out) *ammo_out = 0u;
    if (joyride_game != 1) return 0u;
    int pi = active_player(p);
    uint32_t rec = player_rec(pi);
    if (joyride_net_driveby() < 0 && g_fb_equipped[pi] && g_fb_ammo[pi] > 0u) {
        if (ammo_out) *ammo_out = g_fb_ammo[pi];
        return JOYRIDE_WPN_FIREBOMB;
    }
    uint32_t wpn = MEM32(rec + 0x148u);
    if (wpn > 4u) wpn = 0u;
    if (ammo_out) *ammo_out = (wpn >= 1u) ? MEM8(rec + 0x13Fu + wpn) : 0u;
    return wpn;
}

int joyride_gta1_select_weapon(int slot) {
    if (joyride_game != 1 || slot < 0 || slot > 5) return 0;
    int pi = active_player(-1);
    uint32_t rec = player_rec(pi);
    int on_foot = (MEM32(rec + 0xA4u) == 2u);
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;

    if (slot == (int)JOYRIDE_WPN_FIREBOMB) {
        if (joyride_net_driveby() >= 0 || g_fb_ammo[pi] == 0u) return 0;
        g_fb_equipped[pi] = 1u;
        /* CRITICAL: never write 5 to guest rec+0x148 or ped+0x60 (0x453375 aborts if > 4) */
        MEM32(rec + 0x148u) = 0u;
        if (on_foot && pid < 512u) {
            uint32_t args[2] = { pid, 0u };
            hle_call_guest(0x4532D0u, 2, args);
            MEM32(PED_POOL_BASE + pid * PED_STRIDE + 0x60u) = 0u;
        }
        return 1;
    }

    if (slot > 0 && MEM8(rec + 0x13Fu + (uint32_t)slot) == 0u) return 0;
    g_fb_equipped[pi] = 0u;
    MEM32(rec + 0x148u) = (uint32_t)slot;
    if (on_foot && pid < 512u) {
        uint32_t args[2] = { pid, (uint32_t)slot };
        hle_call_guest(0x4532D0u, 2, args);
    }
    return 1;
}

int joyride_gta1_cycle_weapon(int dir) {
    if (joyride_game != 1) return 0;
    int pi = active_player(-1);
    uint32_t rec = player_rec(pi);
    int cur = (int)joyride_gta1_active_weapon(pi, NULL);
    int step = dir < 0 ? -1 : 1;
    int max_slots = (joyride_net_driveby() < 0) ? 6 : 5;
    for (int k = 1; k <= max_slots; k++) {
        int cand = (cur + step * k + max_slots * 4) % max_slots;
        if (cand == cur) continue;
        if (cand == 0 ||
            (cand >= 1 && cand <= 4 && MEM8(rec + 0x13Fu + (uint32_t)cand) > 0u) ||
            (cand == (int)JOYRIDE_WPN_FIREBOMB && g_fb_ammo[pi] > 0u)) {
            return joyride_gta1_select_weapon(cand);
        }
    }
    return 0;
}

float joyride_gta1_firebomb_target(float ox, float oy, int oz, float aim_ang, int *too_close_out) {
    float dx = sinf(aim_ang), dy = cosf(aim_ang);
    float max_r = 220.0f;
    float hit = max_r;
    for (float t = 24.0f; t <= max_r; t += 12.0f) {
        if (joyride_map_is_solid_wall((int)((ox + dx * t) / 64.0f), (int)((oy + dy * t) / 64.0f), oz)) {
            hit = t - 10.0f;
            if (hit < 24.0f) hit = 24.0f;
            break;
        }
    }
    float lwx = 0.0f, lwy = 0.0f;
    if (joyride_lockon_target_pos(&lwx, &lwy)) {
        float ld = hypotf(lwx - ox, lwy - oy);
        if (ld >= 44.0f && ld < hit) hit = ld;
    }
    if (too_close_out) *too_close_out = (hit < 68.0f) ? 1 : 0;
    return hit;
}

int joyride_gta1_flying_firebombs(joyride_firebomb_vis_t *out, int max_out) {
    int n = 0;
    if (joyride_game != 1) return 0;
    for (int i = 0; i < MAX_FLYING_BOMBS && n < max_out; i++) {
        if (!g_flying[i].active) continue;
        float t = (float)g_flying[i].step / (float)(g_flying[i].total_steps > 0 ? g_flying[i].total_steps : 1);
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        if (out) {
            out[n].wx = g_flying[i].sx + (g_flying[i].tx - g_flying[i].sx) * t;
            out[n].wy = g_flying[i].sy + (g_flying[i].ty - g_flying[i].sy) * t;
            out[n].wz = (float)(int32_t)g_flying[i].z_16_16 / 65536.0f;
            out[n].lift_px = sinf(3.14159265f * t) * 20.0f;
            out[n].progress = t;
        }
        n++;
    }
    return n;
}

static void detonate_firebomb(const flying_bomb_t *b) {
    int32_t tx_px = (int32_t)lrintf(b->tx);
    int32_t ty_px = (int32_t)lrintf(b->ty);
    if (tx_px < 96) tx_px = 96;
    if (tx_px > 16288) tx_px = 16288;
    if (ty_px < 96) ty_px = 96;
    if (ty_px > 16288) ty_px = 16288;
    int z_px = (int)((int32_t)b->z_16_16 >> 16);

    /* 1. Native explosion + radial damage + score/multiplier/wanted + explosion SFX */
    uint32_t eargs[4] = {
        (uint32_t)(tx_px << 16),
        (uint32_t)(ty_px << 16),
        b->z_16_16,
        (uint32_t)(b->owner & 3)
    };
    hle_call_guest(0x425170u, 4, eargs);

    /* 2. Spawn 4 persistent ground fire patches (type 0x33) in a tight cross around impact */
    static const int k_off[4][2] = { { 18, 0 }, { -18, 0 }, { 0, 18 }, { 0, -18 } };
    for (int k = 0; k < 4; k++) {
        int32_t fx = tx_px + k_off[k][0];
        int32_t fy = ty_px + k_off[k][1];
        if (fx < 96 || fx > 16288 || fy < 96 || fy > 16288) continue;
        if (joyride_map_is_solid_wall(fx / 64, fy / 64, z_px)) continue;
        uint32_t fargs[5] = {
            (uint32_t)(fx << 16),
            (uint32_t)(fy << 16),
            b->z_16_16,
            0x33u,
            (uint32_t)((k * 256) & 0x3FF)
        };
        hle_call_guest(0x44CEF0u, 5, fargs);
    }
    joyride_pad_rumble(48000, 42000, 180);
}

static void step_firebombs_pre(int p, uint32_t rec) {
    if (joyride_net_driveby() >= 0) {
        g_fb_equipped[p] = 0u;
        return;
    }

    /* Advance airborne Molotovs and detonate on landing */
    for (int i = 0; i < MAX_FLYING_BOMBS; i++) {
        if (!g_flying[i].active) continue;
        g_flying[i].step++;
        if (g_flying[i].step >= g_flying[i].total_steps) {
            flying_bomb_t b = g_flying[i];
            g_flying[i].active = 0;
            detonate_firebomb(&b);
        }
    }

    uint8_t cur_ammo[4];
    int any_ammo_up = 0;
    int raised_slot = 0;
    for (int w = 0; w < 4; w++) {
        cur_ammo[w] = MEM8(rec + 0x140u + (uint32_t)w);
        if (g_fb_ammo_tracked[p] && cur_ammo[w] > g_fb_prev_ammo[p][w]) {
            any_ammo_up = 1;
            raised_slot = w + 1;
        }
    }

    /* 5th weapon crate cycle (0x78471C: 5->4->3->2->1->5) awards +5 Firebombs */
    uint8_t ctr = MEM8(0x78471Cu);
    if (g_crate_ctr_inited && g_fb_ammo_tracked[p] && any_ammo_up &&
        g_prev_crate_ctr == 1u && ctr == 5u) {
        joyride_gta1_give_firebombs(p, 5);
        if (MEM32(rec + 0x148u) == 0u) joyride_gta1_select_weapon((int)JOYRIDE_WPN_FIREBOMB);
        joyride_toast("Crate: Firebombs (+5)");
    }
    g_prev_crate_ctr = ctr;
    g_crate_ctr_inited = 1;

    /* Enforce guest safety invariant: while Firebomb equipped, guest weapon stays 0 (Fists),
     * unless a world pickup just increased a guest gun's ammo and auto-selected it. */
    if (g_fb_ammo[p] == 0u) {
        g_fb_equipped[p] = 0u;
    } else if (g_fb_equipped[p]) {
        uint32_t raw_wpn = MEM32(rec + 0x148u);
        if (raw_wpn >= 1u && raw_wpn <= 4u && raised_slot == (int)raw_wpn) {
            g_fb_equipped[p] = 0u;
        } else {
            if (raw_wpn != 0u) MEM32(rec + 0x148u) = 0u;
            if (MEM32(rec + 0xA4u) == 2u) {
                uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
                if (pid < 512u && MEM32(PED_POOL_BASE + pid * PED_STRIDE + 0x60u) != 0u)
                    MEM32(PED_POOL_BASE + pid * PED_STRIDE + 0x60u) = 0u;
            }
        }
    }

    for (int w = 0; w < 4; w++) g_fb_prev_ammo[p][w] = cur_ammo[w];
    g_fb_ammo_tracked[p] = 1;
}

/* ---- Per-step entry points (called from pad.c:joyride_pad_input) --------- */

static void step_player_car_ignition(int p, uint32_t rec) {
    if (joyride_net_driveby() >= 0) return;
    if (MEM32(rec + 0xA4u) != 0u) return;
    uint32_t cid = MEM32(rec + 0xA8u) & 0xFFFFu;
    if (cid >= 400u) return;
    uint32_t car = 0x4BE248u + cid * 688u;
    uint16_t ped_id = MEM16(0x74F14Au + (uint32_t)(p & 3) * PLAYER_REC_STEP);
    if ((int16_t)MEM16(car + 0x8u) == -1 || (int16_t)MEM16(car + 0xFCu) >= 100) return;
    if (MEM8(car + 0x13Au) != 0u) return;
    if (MEM16(car + 0x2u) != ped_id || MEM16(car + 0x4u) != 1u) return;
    if (MEM16(car + 0x88u) == 0u && MEM16(car + 0x80u) == 0u) {
        MEM16(car + 0x80u) = 4u;
    }
}

void joyride_gta1_plus_pre_step(uint32_t word) {
    (void)word;
    if (joyride_game != 1 || MEM8(0x502F34u) == 0u) return;
    int32_t section = (int32_t)MEM32(0x6B3E28u);
    if (section != g_last_section) {
        reset_health_state();
        /* Only clear firebombs on mid-run chapter transitions (g_last_section >= 0);
         * on first step from menus (g_last_section == -1), savegame.c:load() may have just restored them. */
        if (g_last_section >= 0) reset_firebombs();
        g_last_section = section;
    }
    int p = active_player(-1);
    uint32_t rec = player_rec(p);
    step_player_car_ignition(p, rec);
    step_hearts(p, rec);
    step_smash_props(section);
    step_firebombs_pre(p, rec);
}

void joyride_gta1_plus_post_input(uint32_t word) {
    if (joyride_game != 1 || MEM8(0x502F34u) == 0u) return;
    int p = active_player(-1);
    uint32_t rec = player_rec(p);
    int on_foot = (MEM32(rec + 0xA4u) == 2u);
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    uint32_t ped = (on_foot && pid < 512u) ? (PED_POOL_BASE + pid * PED_STRIDE) : 0u;

    /* Detect Jump rising edge from guest state byte (0x5134DA) or action word (0x00100004) */
    uint32_t wval = word ? MEM32(word) : 0u;
    int jump_now = (MEM8(0x5134DAu) != 0u) || ((wval & 0x00100004u) != 0u);
    int jump_edge = jump_now && !g_prev_jump[p];
    g_prev_jump[p] = jump_now;

    if (joyride_cfg.hearts && joyride_net_driveby() < 0 && ped && ped_is_burning(ped) && jump_edge) {
        /* "Stop, Drop & Roll": delete attached flame object (0x44EB90) and clear ped+0x58 */
        int16_t fid = (int16_t)MEM16(ped + 0x58u);
        if (fid >= 0 && fid < (int16_t)OBJ_POOL_MAX) {
            uint32_t farg = (uint32_t)fid;
            hle_call_guest(0x44EB90u, 1, &farg);
        }
        MEM16(ped + 0x58u) = 0xFFFFu;
        if (word) MEM32(word) = wval & ~0x00100004u;
        joyride_pad_rumble(22000, 32000, 120);
        joyride_toast("Rolled out the flames!");
    }

    /* Firebomb throwing & guest fist-punch suppression when Firebomb is equipped on foot */
    if (joyride_net_driveby() < 0 && ped && g_fb_equipped[p] && g_fb_ammo[p] > 0u) {
        uint32_t cur_w = word ? MEM32(word) : 0u;
        int fire_down = (MEM8(0x5134D8u) != 0u) || ((cur_w & 0x00200008u) != 0u);
        if (word && (cur_w & 0x00200008u)) {
            uint32_t a[2] = { 5u, word };
            hle_call_guest(0x4333C0u, 2, a);
            MEM32(word) &= ~0x00200008u;
        }
        MEM8(ped + 0x46u) = 0u;
        uint64_t now = SDL_GetTicks();
        uint32_t pst = MEM32(ped + 0x70u);
        if (fire_down && !joyride_wheel_open() && pst != 0xCu && pst != 0x17u && pst != 7u &&
            now >= g_fb_next_throw_ms[p]) {
            float ox = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
            float oy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
            int oz = (int32_t)MEM32(ped + 0x98u) >> 16;
            float ang = (float)(MEM16(ped + 0xA8u) & 0x3FFu) * (6.2831853f / 1024.0f);
            float dx = sinf(ang), dy = cosf(ang);
            float hit = joyride_gta1_firebomb_target(ox, oy, oz, ang, NULL);
            int slot = -1;
            for (int i = 0; i < MAX_FLYING_BOMBS; i++) {
                if (!g_flying[i].active) { slot = i; break; }
            }
            if (slot >= 0) {
                g_flying[slot].active = 1;
                g_flying[slot].owner = p;
                g_flying[slot].step = 0;
                g_flying[slot].total_steps = 14;
                g_flying[slot].sx = ox + dx * 14.0f;
                g_flying[slot].sy = oy + dy * 14.0f;
                g_flying[slot].tx = ox + dx * hit;
                g_flying[slot].ty = oy + dy * hit;
                g_flying[slot].z_16_16 = MEM32(ped + 0x98u);
                if (!(joyride_cfg.gta1_cheats & 1u)) {
                    if (g_fb_ammo[p] > 0u) g_fb_ammo[p]--;
                    if (g_fb_ammo[p] == 0u) g_fb_equipped[p] = 0u;
                }
                g_fb_next_throw_ms[p] = now + 420u;
                joyride_pad_rumble(16000, 28000, 70);
            }
        }
    }
}
