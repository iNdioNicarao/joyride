/*
 * joyride - GTA 1 / London community modernizations & cut-content restorations:
 *   1. Restored San Andreas streetcars / trams (0x46B2F7, 0x46BDA2 splice).
 *   2. 5-heart on-foot player health buffer + "Stop, Drop & Roll" fire extinguish.
 *   3. Drive-through thin street furniture (poles, signs, hydrants; GTA 2 style).
 */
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
static int      g_post_roll_hp[4]   = { 0, 0, 0, 0 };
static uint64_t g_hit_flash_ms[4]   = { 0, 0, 0, 0 };
static int      g_prev_jump[4]      = { 0, 0, 0, 0 };
static int      g_hearts_inited[4]  = { 0, 0, 0, 0 };
static int32_t  g_last_section      = -1;

/* ---- 3. Drive-Through Thin Street Furniture ------------------------------ */

static uint32_t g_prop_tbl_snap     = 0;
static int32_t  g_prop_sec_snap     = -1;
static uint32_t g_prop_ntypes       = 0;
static uint16_t g_prop_orig_st[MAX_PROP_TYPES];
static uint8_t  g_prop_thin[MAX_PROP_TYPES];
static int      g_prop_applied      = 0;
static uint32_t g_prop_scan_tick    = 0;

static void reset_health_state(void) {
    for (int i = 0; i < 4; i++) {
        g_hp[i] = 100;
        g_real_armor[i] = 0;
        g_vshield[i] = 0;
        g_was_dead[i] = 0;
        g_post_roll_hp[i] = 0;
        g_hit_flash_ms[i] = 0;
        g_prev_jump[i] = 0;
        g_hearts_inited[i] = 0;
    }
}

void joyride_gta1_plus_menus(void) {
    reset_health_state();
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
        if (pid < 512u && MEM32(PED_POOL_BASE + pid * PED_STRIDE + 0x70u) == 7u)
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
        g_post_roll_hp[p] = 0;
        g_real_armor[p] = raw_arm;
    }

    int dead_now = banner_is_death_or_bust() ||
                   (ped && (MEM8(ped + 0x49u) == 0u || pst == 0xCu || pst == 0x17u));
    if (dead_now) {
        g_was_dead[p] = 1;
        g_vshield[p] = 0;
        g_post_roll_hp[p] = 0;
        return;
    }

    if (g_was_dead[p]) {
        g_was_dead[p] = 0;
        g_hp[p] = 100;
        g_vshield[p] = 0;
        g_post_roll_hp[p] = 0;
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
            if (g_post_roll_hp[p] > 0 && pst != 7u) {
                /* Native extinguish transition (0x45C450) resets ped+0x49 to 100; keep honest burn HP */
                if (MEM8(ped + 0x49u) > (uint8_t)g_post_roll_hp[p])
                    MEM8(ped + 0x49u) = (uint8_t)g_post_roll_hp[p];
                g_hp[p] = g_post_roll_hp[p];
                if (pst == 2u) g_post_roll_hp[p] = 0;
            } else {
                int ped_hp = (int)MEM8(ped + 0x49u);
                if (ped_hp > 0 && ped_hp < g_hp[p]) {
                    g_hp[p] = ped_hp;
                    g_hit_flash_ms[p] = SDL_GetTicks() + 220u;
                } else if (ped_hp > g_hp[p]) {
                    MEM8(ped + 0x49u) = (uint8_t)g_hp[p];
                }
            }

            if (pst == 7u) {
                /* Burning on foot: slow lethal burn slightly (~1.4s window) so player can Stop-Drop-Roll */
                uint16_t bt = MEM16(ped + 0xFCu);
                if (bt >= 5u && bt < 95u) MEM16(ped + 0xFCu) = (uint16_t)(bt - 2u);
                if (g_hp[p] > 15) {
                    g_hp[p] -= 3;
                    if (g_hp[p] < 15) g_hp[p] = 15;
                }
            }
        }
    }

    int invuln = (joyride_cfg.gta1_cheats & 2u) != 0u;
    int want_shield = !invuln && (g_real_armor[p] == 0u) && (g_hp[p] > 20) && !(ped && pst == 7u);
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

/* ---- Per-step entry points (called from pad.c:joyride_pad_input) --------- */

void joyride_gta1_plus_pre_step(uint32_t word) {
    (void)word;
    if (joyride_game != 1 || MEM8(0x502F34u) == 0u) return;
    int32_t section = (int32_t)MEM32(0x6B3E28u);
    if (section != g_last_section) {
        reset_health_state();
        g_last_section = section;
    }
    int p = active_player(-1);
    uint32_t rec = player_rec(p);
    step_hearts(p, rec);
    step_smash_props(section);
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

    if (joyride_cfg.hearts && joyride_net_driveby() < 0 && ped && MEM32(ped + 0x70u) == 7u && jump_edge) {
        /* "Stop, Drop & Roll": trigger native extinguish transition (0x44E66D -> 0x45C443) */
        MEM32(ped + 0x70u) = 0x18u;
        MEM32(ped + 0x7Cu) = 2u;
        MEM16(ped + 0xFCu) = 0u;
        g_post_roll_hp[p] = g_hp[p] < 15 ? 15 : g_hp[p];
        if (word) MEM32(word) = wval & ~0x00100004u;
        joyride_pad_rumble(22000, 32000, 120);
        joyride_toast("Rolled out the flames!");
    }
}
