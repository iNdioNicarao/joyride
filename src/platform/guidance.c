/*
 * guidance.c - Mission guidance, persistent briefing log, prominent target
 * beacons & distance badges, interactive map HUD bar, soft aim-assist,
 * shared quick-save, and front-end On-Screen Controller Keyboard (OSK).
 *
 * Works across Grand Theft Auto (1997), London 1969, London 1961, and GTA 2.
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

/* ---- helpers ------------------------------------------------------------- */

static int valid_guest_ptr(uint32_t va) {
    return va >= 0x10000u && va < 0x7F000000u;
}

static float wrap_pi(float a) {
    const float pi = 3.14159265359f;
    while (a > pi) a -= 2.0f * pi;
    while (a < -pi) a += 2.0f * pi;
    return a;
}

static void clean_text(const char *in, char *out, size_t cap) {
    size_t j = 0;
    int sp = 1;
    for (size_t i = 0; in[i] && j + 1 < cap; i++) {
        /* Strip GTA2 ~r~/~y~/~b~/~g~/~w~ color tags */
        if (in[i] == '~' && in[i + 1] && in[i + 2] == '~') { i += 2; continue; }
        unsigned char c = (unsigned char)in[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!sp) out[j++] = ' ', sp = 1;
        } else if (c >= 0x20 && c <= 0x7E) {
            out[j++] = (char)c;
            sp = 0;
        }
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = 0;
}

static int starts_with_ci(const char *s, const char *pfx) {
    while (*pfx) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*pfx)) return 0;
        s++, pfx++;
    }
    return 1;
}

static void read_guest_cstr(uint32_t va, char *out, size_t cap) {
    out[0] = 0;
    if (!valid_guest_ptr(va) || cap < 2) return;
    char raw[320];
    size_t i = 0;
    for (; i + 1 < sizeof raw; i++) {
        uint8_t c = MEM8(va + (uint32_t)i);
        if (!c) break;
        raw[i] = (char)c;
    }
    raw[i] = 0;
    clean_text(raw, out, cap);
}

static void read_guest_utf16(uint32_t va, char *out, size_t cap) {
    out[0] = 0;
    if (!valid_guest_ptr(va) || cap < 2) return;
    char raw[320];
    size_t i = 0;
    for (; i + 1 < sizeof raw; i++) {
        uint16_t u = MEM16(va + (uint32_t)(i * 2u));
        if (!u) break;
        raw[i] = (u >= 0x20u && u <= 0x7Eu) ? (char)u : (u == '\n' || u == '\r' || u == '\t' ? ' ' : '?');
    }
    raw[i] = 0;
    clean_text(raw, out, cap);
}

/* ---- persistent mission briefing / pager history log --------------------- */

#define MAX_BRIEFS 48
static char g_briefs[MAX_BRIEFS][240];
static uint8_t g_brief_kind[MAX_BRIEFS]; /* JOYRIDE_BRIEF_MISSION or JOYRIDE_BRIEF_PAGER_TIP */
static uint64_t g_brief_ms[MAX_BRIEFS];
static int g_nbriefs;
static char g_pinned_mission_brief[240]; /* dedicated active mission objective slot (never overwritten by pager tips) */
static int g_was_mission_active;
static uint64_t g_recall_until_ms;
static uint64_t g_recall_dur_ms;
static uint64_t g_boost_until_ms;

/* live mission / event timer HUD state (polled from savegame.c) */
static joyride_timer_info_t g_tinfo;
static uint32_t g_cur_timer_id;
static int g_cur_timer_total;
static uint64_t g_timer_flash_until_ms;
static char g_timer_brief[160];

static int is_mission_status_banner(const char *txt) {
    if (!txt || !*txt) return 0;
    return starts_with_ci(txt, "MISSION COMPLETE") || starts_with_ci(txt, "MISSION FAILED") ||
           starts_with_ci(txt, "JOB COMPLETE") || starts_with_ci(txt, "FRENZY FAILED") ||
           starts_with_ci(txt, "KILL FRENZY PASSED") || starts_with_ci(txt, "KILL FRENZY FAILED") ||
           starts_with_ci(txt, "BUSTED") || starts_with_ci(txt, "WASTED");
}

static void brief_push(const char *txt, int kind) {
    if (!txt || strlen(txt) < 4) return;
    int dup_lim = g_nbriefs < 3 ? g_nbriefs : 3;
    for (int d = 0; d < dup_lim; d++) {
        if (!strcmp(g_briefs[d], txt)) return;
    }
    uint64_t now = SDL_GetTicks();
    int top = g_nbriefs < MAX_BRIEFS ? g_nbriefs : MAX_BRIEFS - 1;
    for (int i = top; i > 0; i--) {
        memcpy(g_briefs[i], g_briefs[i - 1], sizeof g_briefs[0]);
        g_brief_kind[i] = g_brief_kind[i - 1];
        g_brief_ms[i] = g_brief_ms[i - 1];
    }
    snprintf(g_briefs[0], sizeof g_briefs[0], "%s", txt);
    g_brief_kind[0] = (uint8_t)(kind == JOYRIDE_BRIEF_PAGER_TIP ? JOYRIDE_BRIEF_PAGER_TIP : JOYRIDE_BRIEF_MISSION);
    g_brief_ms[0] = now;
    if (g_nbriefs < MAX_BRIEFS) g_nbriefs++;

    /* Pin only real mission objectives; ambient pager tips/blurbs never overwrite the pinned brief */
    if (is_mission_status_banner(txt)) {
        g_pinned_mission_brief[0] = 0;
    } else if (kind == JOYRIDE_BRIEF_MISSION) {
        snprintf(g_pinned_mission_brief, sizeof g_pinned_mission_brief, "%s", txt);
    }

    /* Auto-display large readable Mission Briefing Card for 12..22 seconds */
    uint64_t dur = 11500u + (uint64_t)strlen(txt) * 75u;
    if (dur < 12000u) dur = 12000u;
    if (dur > 20000u) dur = 20000u;
    if (g_nbriefs >= 2 && now - g_brief_ms[1] < 14000u) {
        dur += 4000u;
        if (dur > 22000u) dur = 22000u;
    }
    g_recall_dur_ms = dur;
    g_recall_until_ms = now + dur;
}

int joyride_guidance_brief_count(void) { return g_nbriefs; }
const char *joyride_guidance_brief(int idx) {
    return (idx >= 0 && idx < g_nbriefs) ? g_briefs[idx] : NULL;
}
int joyride_guidance_brief_kind(int idx) {
    return (idx >= 0 && idx < g_nbriefs) ? (int)g_brief_kind[idx] : JOYRIDE_BRIEF_MISSION;
}
const char *joyride_guidance_pinned_brief(void) {
    return g_pinned_mission_brief[0] ? g_pinned_mission_brief : NULL;
}

void joyride_guidance_recall(void) {
    uint64_t now = SDL_GetTicks();
    g_boost_until_ms = now + 3200u;
    if (g_nbriefs > 0) {
        g_recall_dur_ms = 12000u;
        g_recall_until_ms = now + 12000u;
    } else {
        joyride_toast("Objective beacons pulsed (no brief yet)");
    }
}

int joyride_brief_card_active(void) {
    return g_nbriefs > 0 && SDL_GetTicks() < g_recall_until_ms &&
           !joyride_pager_open() && !joyride_map_open() && !joyride_overlay_open();
}

int joyride_brief_dismiss(void) {
    if (g_nbriefs > 0 && SDL_GetTicks() < g_recall_until_ms) {
        g_recall_until_ms = 0;
        return 1;
    }
    return 0;
}

float joyride_guidance_pulse_boost(void) {
    uint64_t now = SDL_GetTicks();
    if (now >= g_boost_until_ms) return 0.0f;
    uint64_t left = g_boost_until_ms - now;
    return left < 600u ? (float)left / 600.0f : 1.0f;
}

/* ---- Burnout-style police cruiser takedowns & off-screen threat cues ----- */

/* Tunable police takedown balance constants */
#define TAKEDOWN_RAM_DAMAGE_MULT_MIN 2.5f   /* minimum player-vs-cop collision damage multiplier */
#define TAKEDOWN_RAM_DAMAGE_MULT_MAX 3.5f   /* peak multiplier at high relative impact speed */
#define TAKEDOWN_WRECK_DMG_THRESHOLD 55     /* ~55% hull damage smoking/immobilized wreck threshold */
#define TAKEDOWN_PINNED_STALL_MS     1500u  /* >1.5s pinned/stalled after heavy impact triggers takedown */

#define TD_NCARS 400
#define TD_NPEDS 512
typedef struct {
    uint8_t was_cop;
    uint8_t was_alive;
    uint8_t counted;
    uint8_t player_engaged;
    int16_t prev_dmg;
    float prev_x, prev_y;
    uint64_t near_until_ms;
    uint64_t ram_cd_ms;
    uint64_t heavy_hit_ms;
    uint32_t pinned_ms;
} cop_track_t;

typedef struct {
    uint8_t isPursuitOfficer;
    uint8_t was_alive;
    uint16_t cruiser_id;
} pursuit_officer_t;

static cop_track_t g_cops[TD_NCARS];
static pursuit_officer_t g_pursuit_officers[TD_NPEDS];
static int g_td_pips;
static uint64_t g_td_fired_ms;
static uint64_t g_td_prev_step_ms;
static uint8_t g_td_prev_ammo[4];
static uint8_t g_td_prev_fb;
static int g_td_ammo_init;
static float g_td_prev_pspd;
static char g_td_banner[80];
static uint64_t g_td_banner_until_ms;

static uint32_t gta1_wanted_heads(uint32_t rec) {
    uint32_t h = MEM32(rec + 0x13Cu);
    if (h == 0u && MEM16(rec + 0x138u) >= 0x66u) h = 1u;
    if (h > 6u) h = 6u;
    return h;
}

static void award_cop_takedown(uint64_t now, uint32_t rec, uint32_t *heads_io, int from_officer) {
    uint32_t heads = *heads_io;
    g_td_pips++;
    int need = heads >= 3u ? 2 : 1;
    if (g_td_pips >= need) {
        g_td_pips = 0;
        uint32_t nh = heads > 0u ? heads - 1u : 0u;
        static const uint16_t k_head_pts[5] = { 0u, 110u, 320u, 620u, 1220u };
        MEM32(rec + 0x13Cu) = nh;
        MEM16(rec + 0x138u) = nh < 5u ? k_head_pts[nh] : 1220u;
        *heads_io = nh;
        uint32_t pi = MEM32(0x74F83Cu) & 3u;
        uint32_t sc_args[5] = { pi, 2500u, 0u, 0u, 0u };
        hle_call_guest(0x461F20u, 5, sc_args);
        uint32_t mult = MEM16(rec + 0xE0u) ? (uint32_t)MEM16(rec + 0xE0u) : 1u;
        joyride_sfx_takedown(1);
        if (joyride_cfg.rumble) joyride_pad_rumble(58000, 48000, 240);
        snprintf(g_td_banner, sizeof g_td_banner, "%s -1 HEAD  +$%u",
                 from_officer ? "OFFICER TAKEDOWN!" : "COP TAKEDOWN!", 2500u * mult);
        g_td_banner_until_ms = now + 2600u;
        joyride_toast("COP TAKEDOWN! -1 Wanted Head (+$%u)", 2500u * mult);
    } else {
        int rem = need - g_td_pips;
        joyride_sfx_takedown(0);
        if (joyride_cfg.rumble) joyride_pad_rumble(44000, 36000, 160);
        snprintf(g_td_banner, sizeof g_td_banner, "%s (%d LEFT FOR -1 HEAD)",
                 from_officer ? "OFFICER TAKEDOWN!" : "COP TAKEDOWN!", rem);
        g_td_banner_until_ms = now + 2200u;
        joyride_toast("COP TAKEDOWN! %d more to drop a Wanted Head", rem);
    }
}

static void takedown_step_gta1(uint64_t now) {
    if (joyride_game != 1 || joyride_net_driveby() >= 0) {
        g_td_pips = 0;
        g_td_prev_step_ms = now;
        return;
    }
    uint32_t dt_ms = (g_td_prev_step_ms && now > g_td_prev_step_ms) ? (uint32_t)(now - g_td_prev_step_ms) : 33u;
    if (dt_ms > 120u) dt_ms = 33u;
    g_td_prev_step_ms = now;

    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(rec + 0xA4u) == 2u;
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    float px = 0.0f, py = 0.0f, pvx = 0.0f, pvy = 0.0f, pspd = 0.0f;
    if (on_foot) {
        uint32_t ped = 0x7284E0u + pid * 256u;
        px = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        py = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        g_td_prev_pspd = 0.0f;
    } else if (pid < TD_NCARS) {
        uint32_t car = 0x4BE248u + pid * 688u;
        px = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
        py = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
        pvx = *(float *)hle_ptr(car + 0x19Cu);
        pvy = *(float *)hle_ptr(car + 0x1A0u);
        pspd = hypotf(pvx, pvy);
        if (pspd > 60.0f || !(pspd == pspd)) { pvx = pvy = 0.0f; pspd = fabsf((float)(int16_t)MEM16(car + 0x10u)); }
    }
    for (int w = 0; w < 4; w++) {
        uint8_t a = MEM8(rec + 0x140u + (uint32_t)w);
        if (g_td_ammo_init && a < g_td_prev_ammo[w]) g_td_fired_ms = now;
        g_td_prev_ammo[w] = a;
    }
    uint8_t fb_a = joyride_gta1_firebomb_ammo(-1);
    if (g_td_ammo_init && fb_a < g_td_prev_fb) g_td_fired_ms = now;
    g_td_prev_fb = fb_a;
    g_td_ammo_init = 1;

    uint32_t heads = gta1_wanted_heads(rec);
    if (heads == 0u || !joyride_cfg.takedowns) g_td_pips = 0;

    for (uint32_t i = 0; i < TD_NCARS; i++) {
        cop_track_t *t = &g_cops[i];
        uint32_t c = 0x4BE248u + i * 688u;
        int is_player_car = (!on_foot && i == pid);
        int is_cop = !is_player_car && (MEM16(c + 0xEEu) == 1u || MEM16(c + 0x22u) == 0x13u);
        int alive = (int16_t)MEM16(c + 8u) != -1 && (int16_t)MEM16(c + 0xFCu) < 100;
        int16_t dmg = (int16_t)MEM16(c + 0xFCu);
        float cx = (float)(int32_t)MEM32(c + 0x48u) / 65536.0f;
        float cy = (float)(int32_t)MEM32(c + 0x5Cu) / 65536.0f;
        float cvx = *(float *)hle_ptr(c + 0x19Cu);
        float cvy = *(float *)hle_ptr(c + 0x1A0u);
        float cspd = hypotf(cvx, cvy);
        if (cspd > 60.0f || !(cspd == cspd)) { cvx = cvy = 0.0f; cspd = fabsf((float)(int16_t)MEM16(c + 0x10u)); }
        float dist = hypotf(cx - px, cy - py);

        if (!is_cop) {
            if (t->was_cop) {
                for (uint32_t p = 0; p < 240u; p++)
                    if (g_pursuit_officers[p].isPursuitOfficer && g_pursuit_officers[p].cruiser_id == (uint16_t)i)
                        g_pursuit_officers[p].isPursuitOfficer = 0;
            }
            memset(t, 0, sizeof *t);
            continue;
        }
        int recycled = (!t->was_cop || hypotf(cx - t->prev_x, cy - t->prev_y) > 256.0f || (dmg < 15 && t->prev_dmg >= 50));
        if (recycled) {
            for (uint32_t p = 0; p < 240u; p++)
                if (g_pursuit_officers[p].isPursuitOfficer && g_pursuit_officers[p].cruiser_id == (uint16_t)i)
                    g_pursuit_officers[p].isPursuitOfficer = 0;
            memset(t, 0, sizeof *t);
            t->was_alive = (uint8_t)alive;
            t->prev_dmg = dmg;
            t->prev_x = cx;
            t->prev_y = cy;
        }
        if (dist < 440.0f || (now < g_td_fired_ms + 3200u && dist < 680.0f)) {
            t->near_until_ms = now + 5000u;
        }

        /* Tag officers seated inside this active pursuit cruiser */
        if (heads > 0u && joyride_cfg.takedowns && !t->counted) {
            int16_t drv = (int16_t)MEM16(c + 2u);
            if (drv >= 0 && drv < TD_NPEDS) {
                g_pursuit_officers[drv].isPursuitOfficer = 1;
                g_pursuit_officers[drv].cruiser_id = (uint16_t)i;
                g_pursuit_officers[drv].was_alive = 1;
            }
        }

        /* Pursuit ramming damage multiplier (2.5x..3.5x scaled by relative impact speed) */
        if (heads > 0u && joyride_cfg.takedowns && !on_foot && alive && t->was_cop && dist < 115.0f) {
            float rel_spd = hypotf(pvx - cvx, pvy - cvy);
            float p_drop = g_td_prev_pspd - pspd;
            if (p_drop > rel_spd) rel_spd = p_drop;
            float rel_t = (rel_spd - 5.0f) / 20.0f;
            if (rel_t < 0.0f) rel_t = 0.0f;
            if (rel_t > 1.0f) rel_t = 1.0f;
            float mult = TAKEDOWN_RAM_DAMAGE_MULT_MIN +
                         (TAKEDOWN_RAM_DAMAGE_MULT_MAX - TAKEDOWN_RAM_DAMAGE_MULT_MIN) * rel_t;
            int16_t raw_delta = dmg - t->prev_dmg;
            if (raw_delta > 0 && raw_delta < 45) {
                int16_t bonus = (int16_t)lrintf((float)raw_delta * (mult - 1.0f));
                int16_t ndmg = (int16_t)(dmg + bonus);
                if (ndmg > 99) ndmg = 99;
                if (ndmg > dmg) {
                    MEM16(c + 0xFCu) = (uint16_t)ndmg;
                    dmg = ndmg;
                }
                t->player_engaged = 1;
                t->heavy_hit_ms = now;
                t->ram_cd_ms = now + 220u;
            } else if (dist < 76.0f && now >= t->ram_cd_ms &&
                       (rel_spd >= 9.0f || p_drop >= 3.0f)) {
                /* Direct heavy ram even when GTA 1 quantized integer impact delta to 0 */
                int16_t synth = (int16_t)lrintf((6.0f + 4.0f * rel_t) * mult);
                if (synth < 14) synth = 14;
                if (synth > 34) synth = 34;
                int16_t ndmg = (int16_t)(dmg + synth);
                if (ndmg > 99) ndmg = 99;
                MEM16(c + 0xFCu) = (uint16_t)ndmg;
                dmg = ndmg;
                t->player_engaged = 1;
                t->heavy_hit_ms = now;
                t->ram_cd_ms = now + 280u;
            }
        }

        /* Track pinned / stalled state after a heavy player ram */
        if (t->heavy_hit_ms > 0u && now - t->heavy_hit_ms <= 5500u && dist < 240.0f && alive) {
            float moved = hypotf(cx - t->prev_x, cy - t->prev_y);
            if (cspd <= 1.6f && moved <= 2.2f) t->pinned_ms += dt_ms;
            else t->pinned_ms = 0u;
        } else {
            t->pinned_ms = 0u;
        }

        /* Trigger Takedown at full wreck, smoking/immobilized threshold (~55%), or pinned >1.5s */
        if (heads > 0u && joyride_cfg.takedowns && t->was_cop && !t->counted && now <= t->near_until_ms) {
            int exploded = (t->was_alive && !alive);
            int smoking_wreck = alive && dmg >= TAKEDOWN_WRECK_DMG_THRESHOLD &&
                                (t->player_engaged || now < g_td_fired_ms + 3200u);
            int pinned_out = alive && t->pinned_ms >= TAKEDOWN_PINNED_STALL_MS &&
                             (dmg >= 30 || t->player_engaged);
            if (exploded || smoking_wreck || pinned_out) {
                t->counted = 1;
                if (alive) {
                    /* Immobilize/smoke the disabled cruiser so it visibly drops out of pursuit */
                    if (dmg < 65) MEM16(c + 0xFCu) = 65u;
                    MEM16(c + 0x10u) = 0u;
                    *(float *)hle_ptr(c + 0x19Cu) *= 0.2f;
                    *(float *)hle_ptr(c + 0x1A0u) *= 0.2f;
                }
                award_cop_takedown(now, rec, &heads, 0);
            }
        }
        t->was_cop = 1;
        t->was_alive = (uint8_t)alive;
        t->prev_dmg = dmg;
        t->prev_x = cx;
        t->prev_y = cy;
    }

    /* On-foot pursuit officer tracking & kill credit (capped at 1 takedown per cruiser unit) */
    if (heads > 0u && joyride_cfg.takedowns) {
        for (uint32_t p = 0; p < 240u; p++) {
            if (on_foot && p == pid) continue;
            uint32_t ped = 0x7284E0u + p * 256u;
            int ped_in_car = (int16_t)MEM16(ped + 0x86u);
            uint32_t pst = MEM32(ped + 0x70u);
            int ped_alive = (MEM8(ped + 0x1Cu) == 1u && MEM8(ped + 0x49u) != 0u && pst != 0xCu && pst != 0x17u);
            float ox = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
            float oy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;

            /* Tag cops currently riding inside or stepping out of an uncounted active cruiser */
            if (ped_alive && ped_in_car >= 0 && ped_in_car < TD_NCARS &&
                g_cops[ped_in_car].was_cop && !g_cops[ped_in_car].counted) {
                g_pursuit_officers[p].isPursuitOfficer = 1;
                g_pursuit_officers[p].cruiser_id = (uint16_t)ped_in_car;
                g_pursuit_officers[p].was_alive = 1;
            } else if (ped_alive && ped_in_car < 0 && !g_pursuit_officers[p].isPursuitOfficer &&
                       (MEM16(ped + 0x16u) == 0u || MEM32(ped + 0x6Cu) == 0x19u)) {
                /* Officer exited an engaged/damaged cruiser just before we polled their seat */
                for (uint32_t ci = 0; ci < TD_NCARS; ci++) {
                    if (!g_cops[ci].was_cop || g_cops[ci].counted) continue;
                    if (!g_cops[ci].player_engaged && g_cops[ci].prev_dmg < 15 && now > g_cops[ci].near_until_ms) continue;
                    if (hypotf(ox - g_cops[ci].prev_x, oy - g_cops[ci].prev_y) < 96.0f) {
                        g_pursuit_officers[p].isPursuitOfficer = 1;
                        g_pursuit_officers[p].cruiser_id = (uint16_t)ci;
                        g_pursuit_officers[p].was_alive = 1;
                        break;
                    }
                }
            }

            if (!g_pursuit_officers[p].isPursuitOfficer) continue;
            uint16_t cid = g_pursuit_officers[p].cruiser_id;
            if (cid >= TD_NCARS || !g_cops[cid].was_cop || g_cops[cid].counted) {
                g_pursuit_officers[p].isPursuitOfficer = 0;
                continue;
            }
            if (ped_in_car < 0 && g_pursuit_officers[p].was_alive && !ped_alive) {
                float pdist = hypotf(ox - px, oy - py);
                int by_gun = (now < g_td_fired_ms + 3500u && pdist < 680.0f);
                int by_car = (!on_foot && pdist < 130.0f);
                int by_close = (pdist < 96.0f);
                if (by_gun || by_car || by_close) {
                    /* Cap at 1 takedown per cruiser unit (prevents double-farming) */
                    g_cops[cid].counted = 1;
                    g_pursuit_officers[p].isPursuitOfficer = 0;
                    award_cop_takedown(now, rec, &heads, 1);
                } else {
                    g_pursuit_officers[p].isPursuitOfficer = 0;
                }
            } else {
                g_pursuit_officers[p].was_alive = (uint8_t)ped_alive;
            }
        }
    } else {
        for (uint32_t p = 0; p < 240u; p++) g_pursuit_officers[p].isPursuitOfficer = 0;
    }

    if (!on_foot) g_td_prev_pspd = pspd;
}

/* Fix 1997 GTA 1 burglar-alarm bug (sub_00464C10 only decrements the player's
 * alarm timer while seated inside the car, so exiting early leaves abandoned
 * stolen cars blaring forever) and shorten burglar alarms when tame_alarms is on. */
static void car_alarm_step_gta1(uint64_t now) {
    if (joyride_game != 1 || joyride_net_driveby() >= 0 || joyride_smooth_running()) return;
    static uint64_t prev_ms;
    static uint32_t g_alarm_ms[TD_NCARS];
    static float g_alarm_x[TD_NCARS], g_alarm_y[TD_NCARS];
    uint64_t dt = (prev_ms && now > prev_ms) ? (now - prev_ms) : 33u;
    if (dt > 120u) dt = 33u;
    prev_ms = now;

    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    if (MEM32(rec + 0xA4u) != 0u) MEM32(rec + 0x1A0u) = 0x12Cu;

    uint32_t ncars = MEM32(0x501554u);
    if (ncars > TD_NCARS) ncars = TD_NCARS;
    for (uint32_t i = 0; i < ncars; i++) {
        uint32_t c = 0x4BE248u + i * 688u;
        int alive = (int16_t)MEM16(c + 8u) != -1 && (int16_t)MEM16(c + 0xFCu) < 100;
        uint16_t model = MEM16(c + 0x22u);
        uint32_t info = MEM32(c + 0x2ACu);
        uint8_t hkind = valid_guest_ptr(info) ? MEM8(info + 0xA9u) : 0u;
        int is_emerg = (MEM16(c + 0xEEu) != 0u) || (MEM16(c + 4u) == 3u) ||
                       (model == 0x13u) || (hkind == 0x21u) || (hkind >= 0x3Cu);
        if (!alive || model == 0x25u || is_emerg || MEM16(c + 0x11Au) != 1u) {
            g_alarm_ms[i] = 0;
            continue;
        }
        float cx = (float)(int32_t)MEM32(c + 0x48u) / 65536.0f;
        float cy = (float)(int32_t)MEM32(c + 0x5Cu) / 65536.0f;
        if (g_alarm_ms[i] > 0 && hypotf(cx - g_alarm_x[i], cy - g_alarm_y[i]) > 192.0f)
            g_alarm_ms[i] = 0;
        g_alarm_x[i] = cx;
        g_alarm_y[i] = cy;

        int abandoned = (int16_t)MEM16(c + 2u) < 0;
        uint32_t limit_ms;
        if (joyride_cfg.tame_alarms) {
            limit_ms = 3500u;
            g_alarm_ms[i] += (uint32_t)dt;
        } else {
            if (!abandoned) { g_alarm_ms[i] = 0; continue; }
            limit_ms = 12000u;
            g_alarm_ms[i] += (uint32_t)dt;
        }
        if (g_alarm_ms[i] >= limit_ms) {
            hle_call_guest(0x40AC30u, 1, &c);
            g_alarm_ms[i] = 0;
        }
    }
}

/* ---- per-step guidance polling (briefings + speed auto-zoom) ------------- */

static void retry_poll_hold(uint64_t now);
static void day_night_tick(uint64_t now);
void joyride_guidance_step(void) {
    static uint64_t last_ms;
    uint64_t now = SDL_GetTicks();
    if (now - last_ms < 30u) return;        /* throttle to ~30 Hz whether called by pad or presenter */
    last_ms = now;
    day_night_tick(now);

    if (joyride_game == 2) {
        g_tinfo.active = 0;
        uint32_t hud = MEM32(0x672F40u);
        if (valid_guest_ptr(hud)) {
            char buf[240];
            if (MEM32(hud + 0xE4u + 0x6F8u) != 0) {
                read_guest_utf16(hud + 0xE4u, buf, sizeof buf);
                brief_push(buf, JOYRIDE_BRIEF_MISSION);
            }
            if (MEM8(hud + 0x4Cu) != 0) {
                read_guest_utf16(hud + 0x4Cu + 2u, buf, sizeof buf);
                brief_push(buf, JOYRIDE_BRIEF_PAGER_TIP);
            }
        }
        /* GTA2 speed-adaptive auto-zoom */
        static uint32_t prev_step2;
        static float prev_x2, prev_y2;
        static int have_pos2;
        uint32_t step = MEM32(0x5E5BF8u);
        if (step != prev_step2) {
            uint32_t dsteps = step - prev_step2;
            prev_step2 = step;
            joyride_gps_step();
            uint32_t pl = joyride_gta2_player();
            uint32_t ped = valid_guest_ptr(pl) ? MEM32(pl + 0x168u) : 0;
            uint32_t spr = valid_guest_ptr(ped) ? MEM32(ped + 0x80u) : 0;
            int on_foot = valid_guest_ptr(spr) && MEM32(spr + 8u) == ped;
            uint32_t cam = MEM32(0x5E3CC4u);
            if (on_foot || !valid_guest_ptr(cam)) {
                joyride_autozoom_step_speed(0.0f);
                have_pos2 = 0;
            } else {
                float cx = (float)(int32_t)MEM32(cam + 0x98u) / 16384.0f;
                float cy = (float)(int32_t)MEM32(cam + 0x9Cu) / 16384.0f;
                if (have_pos2 && dsteps > 0 && dsteps <= 6) {
                    float dist = hypotf(cx - prev_x2, cy - prev_y2) / (float)dsteps;
                    if (dist < 2.5f) {
                        float norm = (dist - 0.06f) / 0.30f;
                        joyride_autozoom_step_speed(norm);
                    }
                }
                prev_x2 = cx, prev_y2 = cy, have_pos2 = 1;
            }
        }
        return;
    }

    /* GTA 1 / London 1969 / London 1961 */
    {
        int msec = joyride_savegame_mission_secs();
        if (msec >= 0) {
            g_was_mission_active = 1;
        } else if (g_was_mission_active) {
            g_was_mission_active = 0;
            g_pinned_mission_brief[0] = 0;
        }
    }
    char buf[240];
    if (MEM8(0x77E7A4u) != 0) {
        char combined[240] = "", part[120];
        static const uint32_t k_sub_ptrs[3] = { 0x77EC70u, 0x77EC78u, 0x77EC7Cu };
        for (int i = 0; i < 3; i++) {
            uint32_t tp = MEM32(k_sub_ptrs[i]);
            if (valid_guest_ptr(tp)) {
                read_guest_cstr(tp, part, sizeof part);
                if (part[0]) {
                    size_t cur = strlen(combined);
                    snprintf(combined + cur, sizeof combined - cur, "%s%s", cur ? " " : "", part);
                }
            }
        }
        if (combined[0]) brief_push(combined, JOYRIDE_BRIEF_MISSION);
    }
    if (MEM8(0x784740u) != 0) {
        read_guest_cstr(0x784868u, buf, sizeof buf);
        if (buf[0]) brief_push(buf, JOYRIDE_BRIEF_MISSION);
    }
    if (MEM8(0x7846B8u) != 0) {
        uint32_t hp = MEM32(0x77ED3Cu);
        if (valid_guest_ptr(hp)) {
            read_guest_cstr(hp, buf, sizeof buf);
            if (buf[0]) brief_push(buf, JOYRIDE_BRIEF_PAGER_TIP);
        }
    }
    /* Capture scrolling GTA 1 native belt-pager messages (state == 0) as [PAGER TIP] so they never overwrite active mission briefs */
    if (MEM8(0x7850F4u) != 0) {
        uint32_t slot = MEM32(0x78425Cu);
        if (slot < 10u) {
            uint32_t pbase = 0x77F280u + slot * 0x4E0u;
            if (MEM32(pbase + 0x4D0u) == 0u) {
                read_guest_cstr(pbase, buf, sizeof buf);
                int has_alpha = 0;
                for (const char *q = buf; *q; q++)
                    if (isalpha((unsigned char)*q)) { has_alpha = 1; break; }
                if (has_alpha && !starts_with_ci(buf, "Time left")) {
                    brief_push(buf, JOYRIDE_BRIEF_PAGER_TIP);
                }
            }
        }
    }

    joyride_radio_poll();

    /* Poll active mission/event timer and latch initial total + start alert */
    {
        joyride_timer_info_t ti;
        if (joyride_savegame_active_timer(&ti)) {
            if (!g_tinfo.active || ti.timer_id != g_cur_timer_id) {
                g_cur_timer_id = ti.timer_id;
                g_cur_timer_total = ti.total_secs > 0 ? ti.total_secs : ti.secs_left;
                if (g_cur_timer_total < ti.secs_left) g_cur_timer_total = ti.secs_left;
                g_timer_flash_until_ms = now + 2200u;
                g_timer_brief[0] = 0;
                uint64_t max_age = (ti.kind == JOYRIDE_TIMER_FRENZY) ? 3500u : 180000u;
                if (g_nbriefs > 0 && now - g_brief_ms[0] <= max_age)
                    snprintf(g_timer_brief, sizeof g_timer_brief, "%s", g_briefs[0]);
                if (joyride_cfg.rumble && ti.kind != JOYRIDE_TIMER_PAGER)
                    joyride_pad_rumble(14000, 22000, 60);
            } else {
                if (ti.total_secs > g_cur_timer_total) g_cur_timer_total = ti.total_secs;
                if (ti.secs_left > g_cur_timer_total) g_cur_timer_total = ti.secs_left;
                if (g_nbriefs > 0 && g_brief_ms[0] + 1500u >= now)
                    snprintf(g_timer_brief, sizeof g_timer_brief, "%s", g_briefs[0]);
            }
            g_tinfo = ti;
        } else {
            g_tinfo.active = 0;
            g_cur_timer_id = 0;
            g_cur_timer_total = 0;
        }
    }

    /* GTA 1 speed-adaptive auto-zoom (stepped strictly once per guest game step) */
    static uint32_t prev_step1;
    static uint32_t prev_car_id = 0xFFFFFFFFu;
    static float prev_cx1, prev_cy1;
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    uint32_t step1 = joyride_smooth_steps();
    if (step1 != prev_step1) {
        uint32_t dsteps = step1 - prev_step1;
        prev_step1 = step1;
        int on_foot = MEM32(rec + 0xA4u) == 2;
        if (on_foot) {
            joyride_autozoom_step_speed(0.0f);
            prev_car_id = 0xFFFFFFFFu;
        } else {
            uint32_t cid = MEM32(rec + 0xA8u) & 0xFFFFu;
            uint32_t car = 0x4BE248u + cid * 688u;
            float cx = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
            float cy = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
            if (cid == prev_car_id && dsteps > 0 && dsteps <= 6) {
                float dist = hypotf(cx - prev_cx1, cy - prev_cy1) / (float)dsteps;
                if (dist < 180.0f) {
                    float norm = (dist - 3.5f) / 19.5f;
                    joyride_autozoom_step_speed(norm);
                }
            }
            prev_car_id = cid, prev_cx1 = cx, prev_cy1 = cy;
        }
    }
    takedown_step_gta1(now);
    car_alarm_step_gta1(now);
    retry_poll_hold(now);
    /* Forgiving Wasted / Busted penalties (GTA 1 / London) */
    if (joyride_net_driveby() < 0) {
        static int fg_have;
        static int fg_kind; /* 0 none, 1 wasted, 2 busted */
        static uint64_t fg_banner_ms;
        static uint32_t fg_mult, fg_wpn;
        static uint16_t fg_armor;
        static uint8_t fg_ammo[4];
        static uint8_t fg_fb_ammo;
        static int32_t fg_section = -9999;
        int32_t sec = (int32_t)MEM32(0x6B3E28u);
        if (sec != fg_section) {
            fg_section = sec;
            fg_have = 0;
            fg_kind = 0;
        }
        int big_up = MEM8(0x785102u) != 0;
        if (big_up) {
            char btxt[48];
            for (uint32_t i = 0; i < 44u; i++) {
                uint8_t ch = MEM8(0x77EC80u + i);
                btxt[i] = ch ? (char)toupper((unsigned char)ch) : ' ';
            }
            btxt[44] = 0;
            if (strstr(btxt, "BUST")) { fg_kind = 2; fg_banner_ms = now; }
            else if (strstr(btxt, "WAST")) { fg_kind = 1; fg_banner_ms = now; }
        } else if (fg_kind != 0) {
            if (fg_have && joyride_cfg.forgiving && now - fg_banner_ms <= 9000u) {
                uint32_t keep_m = fg_mult > 1u ? fg_mult - 1u : 1u;
                if (MEM32(rec + 0xE0u) < keep_m) MEM32(rec + 0xE0u) = keep_m;
                if (fg_kind == 1) {
                    for (int w = 0; w < 4; w++) {
                        if (MEM8(rec + 0x140u + (uint32_t)w) < fg_ammo[w])
                            MEM8(rec + 0x140u + (uint32_t)w) = fg_ammo[w];
                    }
                    if (joyride_gta1_firebomb_ammo(-1) < fg_fb_ammo)
                        joyride_gta1_set_firebomb(-1, fg_fb_ammo, fg_wpn == JOYRIDE_WPN_FIREBOMB);
                    if (fg_wpn <= 5u) joyride_gta1_select_weapon((int)fg_wpn);
                    if (joyride_gta1_real_armor(-1) < 1u) joyride_gta1_set_real_armor(-1, 1u);
                    joyride_toast("Hospital release: gear kept, mult x%u", (unsigned)MEM32(rec + 0xE0u));
                } else {
                    for (int w = 0; w < 4; w++) {
                        uint8_t keep_a = fg_ammo[w] ? (uint8_t)((fg_ammo[w] + 1u) / 2u) : 0u;
                        if (MEM8(rec + 0x140u + (uint32_t)w) < keep_a)
                            MEM8(rec + 0x140u + (uint32_t)w) = keep_a;
                    }
                    uint8_t keep_fb = fg_fb_ammo ? (uint8_t)((fg_fb_ammo + 1u) / 2u) : 0u;
                    if (joyride_gta1_firebomb_ammo(-1) < keep_fb)
                        joyride_gta1_set_firebomb(-1, keep_fb, fg_wpn == JOYRIDE_WPN_FIREBOMB);
                    if (fg_wpn <= 5u) joyride_gta1_select_weapon((int)fg_wpn);
                    joyride_toast("Bail posted: 50%% ammo kept, mult x%u", (unsigned)MEM32(rec + 0xE0u));
                }
            }
            fg_kind = 0;
            fg_mult = MEM32(rec + 0xE0u);
            for (int w = 0; w < 4; w++) fg_ammo[w] = MEM8(rec + 0x140u + (uint32_t)w);
            fg_fb_ammo = joyride_gta1_firebomb_ammo(-1);
            fg_wpn = joyride_gta1_active_weapon(-1, NULL);
            fg_armor = joyride_gta1_real_armor(-1);
            fg_have = 1;
        } else {
            fg_mult = MEM32(rec + 0xE0u);
            for (int w = 0; w < 4; w++) fg_ammo[w] = MEM8(rec + 0x140u + (uint32_t)w);
            fg_fb_ammo = joyride_gta1_firebomb_ammo(-1);
            fg_wpn = joyride_gta1_active_weapon(-1, NULL);
            fg_armor = joyride_gta1_real_armor(-1);
            fg_have = 1;
        }
        (void)fg_armor;
    }
    joyride_gps_step();
}

/* ---- shared quick-save trigger (F5, Share hold, Options+R1) -------------- */

void joyride_quicksave_trigger(void) {
    if (joyride_game == 2) {
        joyride_toast("GTA 2 saves at churches (Jesus Saves)");
        return;
    }
    if (!joyride_savegame_can_save()) {
        joyride_toast("Quick-Save unavailable here");
        return;
    }
    if (joyride_savegame_mission_secs() >= 0) {
        joyride_toast("In mission: press Options/Esc to save");
        return;
    }
    char msg[160] = "";
    joyride_savegame_save(msg, sizeof msg);
    joyride_toast("%s", msg[0] ? msg : "Game saved");
}

/* ---- contextual threat-priority lock-on & hybrid aim-assist -------------- */

static float g_lock_wx, g_lock_wy;
static int g_lock_tier;
static uint64_t g_lock_until_ms;

int joyride_lockon_target_pos(float *wx_out, float *wy_out) {
    if (SDL_GetTicks() >= g_lock_until_ms) return 0;
    if (wx_out) *wx_out = g_lock_wx;
    if (wy_out) *wy_out = g_lock_wy;
    return 1;
}

static int classify_ped_threat_gta1(uint32_t id, uint32_t ped, uint32_t rec,
                                    float tx, float ty, float obj_uv[][2], int nobj) {
    /* Tier 3: Active mission objective ped or mission script ped */
    if (MEM32(0x784234u) && MEM32(0x784744u) == 3u && MEM16(0x784748u) == (uint16_t)id) return 3;
    int32_t nmp = (int32_t)MEM32(0x6B3B80u);
    if (nmp > 160) nmp = 160;
    for (int32_t i = 0; i < nmp; i++) {
        if ((uint32_t)MEM32(0x676390u + 4u * (uint32_t)i) == id) return 3;
    }
    for (int o = 0; o < nobj; o++) {
        float ox = obj_uv[o][0] * 16384.0f, oy = obj_uv[o][1] * 16384.0f;
        if (hypotf(tx - ox, ty - oy) < 84.0f) return 3;
    }
    /* Tier 2: Armed threat or active pursuing cop */
    if (MEM32(ped + 0x60u) != 0u) return 2;
    if (gta1_wanted_heads(rec) > 0u && (MEM16(ped + 0x16u) == 0u || MEM32(ped + 0x6Cu) == 0x19u)) return 2;
    return 0; /* Unarmed civilian */
}

float joyride_lockon_gta1(uint32_t player_ped_id, int32_t px, int32_t py, float base_angle_rad, int snap_hold) {
    if (!joyride_cfg.aimassist || joyride_net_driveby() >= 0) return base_angle_rad;
    int smart = joyride_cfg.aimassist >= 2;
    if (snap_hold && !smart) return base_angle_rad;
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    float pl_uv[2], obj_uv[8][2];
    int nobj = joyride_map_dots(pl_uv, obj_uv, 8);
    float best_score = 1e9f, best_err = 0.0f, best_tx = 0.0f, best_ty = 0.0f;
    int found = 0, best_tier = 0;
    float max_cone = snap_hold ? 1.047198f : (smart ? 0.418879f : 0.261799f); /* 60° snap, 24° smart, 15° soft */
    float max_dist = snap_hold ? 480.0f : 540.0f;
    for (uint32_t id = 0; id < 200u; id++) {
        if (id == (player_ped_id & 0xFFFFu)) continue;
        uint32_t ped = 0x7284E0u + id * 256u;
        if (MEM8(ped + 0x1Cu) != 1u) continue;
        if (MEM8(ped + 0x49u) == 0u) continue;
        if ((int16_t)MEM16(ped + 0x86u) >= 0) continue;
        uint32_t pst = MEM32(ped + 0x70u);
        if (pst == 0xCu || pst == 0x17u) continue;
        float tx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        float ty = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        float dx = tx - (float)px / 65536.0f;
        float dy = ty - (float)py / 65536.0f;
        float d = hypotf(dx, dy);
        if (d < 16.0f || d > max_dist) continue;
        float err = wrap_pi(atan2f(dx, dy) - base_angle_rad);
        if (fabsf(err) > max_cone) continue;
        int tier = classify_ped_threat_gta1(id, ped, rec, tx, ty, obj_uv, nobj);
        if (smart && tier == 0) continue; /* Smart lock-on strictly ignores unarmed civilians */
        float score = fabsf(err) * (1.0f + d / 400.0f);
        if (tier == 3) score *= 0.22f;
        else if (tier == 2) score *= 0.48f;
        if (score < best_score) {
            best_score = score, best_err = err, best_tx = tx, best_ty = ty, best_tier = tier, found = 1;
        }
    }
    if (!found) return base_angle_rad;
    g_lock_wx = best_tx, g_lock_wy = best_ty, g_lock_tier = best_tier ? best_tier : 2;
    g_lock_until_ms = SDL_GetTicks() + 240u;
    return base_angle_rad + best_err * (snap_hold ? 0.96f : 0.88f);
}

float joyride_aim_assist_gta1(uint32_t player_ped_id, int32_t px, int32_t py, float stick_angle_rad) {
    return joyride_lockon_gta1(player_ped_id, px, py, stick_angle_rad, 0);
}

typedef struct { uint32_t sp, step; int32_t x, y; } gta2_ped_rec;
#define MAX_GTA2_PEDS 64
static gta2_ped_rec g_gta2_peds[MAX_GTA2_PEDS];
static int g_ngta2_peds;
static uint32_t g_gta2_ped_step;

void joyride_gta2_record_ped_sprite(uint32_t sp, uint32_t step) {
    if (!valid_guest_ptr(sp)) return;
    if (MEM32(sp + 0x30u) != 3u) return;    /* pedestrian sprite type */
    uint32_t p = MEM32(sp + 8u);
    if (!valid_guest_ptr(p) || MEM32(p + 0x80u) != sp) return;
    uint32_t st = MEM32(p + 0x84u);
    if (st == 0x3Bu || st == 0x3Cu) return; /* dead / dying */
    if (step != g_gta2_ped_step) {
        g_gta2_ped_step = step;
        g_ngta2_peds = 0;
    }
    int32_t x = (int32_t)MEM32(sp + 0x14u), y = (int32_t)MEM32(sp + 0x18u);
    for (int i = 0; i < g_ngta2_peds; i++) {
        if (g_gta2_peds[i].sp == sp) {
            g_gta2_peds[i].x = x, g_gta2_peds[i].y = y, g_gta2_peds[i].step = step;
            return;
        }
    }
    if (g_ngta2_peds < MAX_GTA2_PEDS) {
        g_gta2_peds[g_ngta2_peds++] = (gta2_ped_rec){ sp, step, x, y };
    }
}

float joyride_aim_assist_gta2(uint32_t player_spr, int32_t px, int32_t py, float stick_angle_rad) {
    if (!joyride_cfg.aimassist || MEM32(0x673E2Cu) != 0) return stick_angle_rad;
    uint32_t cur_step = MEM32(0x5E5BF8u);
    if (cur_step > g_gta2_ped_step + 4u) return stick_angle_rad;
    float pl_uv[2], obj_uv[8][2];
    int nobj = joyride_map_dots(pl_uv, obj_uv, 8);
    float best_score = 1e9f, best_err = 0.0f, best_tx = 0.0f, best_ty = 0.0f;
    int found = 0, best_tier = 2;
    const float max_cone = joyride_cfg.aimassist >= 2 ? 0.418879f : 0.261799f;
    for (int i = 0; i < g_ngta2_peds; i++) {
        if (g_gta2_peds[i].sp == player_spr) continue;
        float tx = (float)g_gta2_peds[i].x / 16384.0f;
        float ty = (float)g_gta2_peds[i].y / 16384.0f;
        float dx = tx - (float)px / 16384.0f;
        float dy = ty - (float)py / 16384.0f;
        float d = hypotf(dx, dy);
        if (d < 0.35f || d > 8.5f) continue;
        float err = wrap_pi(atan2f(dx, dy) - stick_angle_rad);
        if (fabsf(err) > max_cone) continue;
        float score = fabsf(err) * (1.0f + d / 6.0f);
        int tier = 2;
        for (int o = 0; o < nobj; o++) {
            float ox = obj_uv[o][0] * 256.0f, oy = obj_uv[o][1] * 256.0f;
            if (hypotf(tx - ox, ty - oy) < 1.8f) { score *= 0.35f; tier = 3; break; }
        }
        if (score < best_score) best_score = score, best_err = err, best_tx = tx, best_ty = ty, best_tier = tier, found = 1;
    }
    if (found) {
        g_lock_wx = best_tx, g_lock_wy = best_ty, g_lock_tier = best_tier;
        g_lock_until_ms = SDL_GetTicks() + 240u;
    }
    return found ? (stick_angle_rad + best_err * 0.88f) : stick_angle_rad;
}

/* ---- L1-hold Radial Weapon Wheel ----------------------------------------- */

static int g_wheel_open;
static int g_wheel_sel = -1;
static int g_wheel_gta2_slots[8];
static int g_wheel_gta2_n;

int joyride_wheel_open(void) { return g_wheel_open; }

static void refresh_gta2_wheel_slots(void) {
    g_wheel_gta2_n = 0;
    uint32_t game = MEM32(0x5EB4FCu);
    uint32_t pl_slot = valid_guest_ptr(game) ? MEM32(game + 0x38u) : 0;
    if (!valid_guest_ptr(pl_slot)) return;
    for (int s = 0; s < 12 && g_wheel_gta2_n < 8; s++) {
        uint32_t wep = MEM32(pl_slot + 0x718u + (uint32_t)s * 4u);
        if (valid_guest_ptr(wep) && MEM16(wep) > 0u) g_wheel_gta2_slots[g_wheel_gta2_n++] = s;
    }
}

void joyride_wheel_update(int open, float stick_x, float stick_y) {
    if (!open || !joyride_cfg.combat_hud) {
        g_wheel_open = 0;
        return;
    }
    if (!g_wheel_open) {
        g_wheel_open = 1;
        if (joyride_game == 2) {
            refresh_gta2_wheel_slots();
            uint32_t game = MEM32(0x5EB4FCu);
            uint32_t pl_slot = valid_guest_ptr(game) ? MEM32(game + 0x38u) : 0;
            int16_t cur = valid_guest_ptr(pl_slot) ? (int16_t)MEM16(pl_slot + 0x788u) : -1;
            g_wheel_sel = 0;
            for (int i = 0; i < g_wheel_gta2_n; i++) if (g_wheel_gta2_slots[i] == cur) g_wheel_sel = i;
        } else {
            uint32_t cur = joyride_gta1_active_weapon(-1, NULL);
            g_wheel_sel = cur <= 5u ? (int)cur : 0;
        }
    }
    int n = (joyride_game == 2) ? g_wheel_gta2_n : (joyride_net_driveby() < 0 ? 6 : 5);
    if (n <= 0) return;
    if (hypotf(stick_x, stick_y) > 0.28f) {
        /* 0 at top (-pi/2), rising clockwise */
        float a = atan2f(stick_x, -stick_y);
        if (a < 0.0f) a += 6.28318530718f;
        int idx = (int)lrintf(a / (6.28318530718f / (float)n)) % n;
        if (idx < 0) idx += n;
        g_wheel_sel = idx;
    }
}

int joyride_wheel_commit(void) {
    if (!g_wheel_open) return 0;
    g_wheel_open = 0;
    if (joyride_game == 2) {
        if (g_wheel_sel >= 0 && g_wheel_sel < g_wheel_gta2_n) {
            uint32_t game = MEM32(0x5EB4FCu);
            uint32_t pl_slot = valid_guest_ptr(game) ? MEM32(game + 0x38u) : 0;
            if (valid_guest_ptr(pl_slot)) {
                MEM16(pl_slot + 0x788u) = (uint16_t)g_wheel_gta2_slots[g_wheel_sel];
                joyride_pad_rumble(9000, 14000, 35);
                return 1;
            }
        }
        return 0;
    }
    if (g_wheel_sel < 0 || g_wheel_sel > 5) return 0;
    if (!joyride_gta1_select_weapon(g_wheel_sel)) return 0;
    joyride_pad_rumble(9000, 14000, 35);
    return 1;
}

/* ---- front-end On-Screen Controller Keyboard (OSK) ----------------------- */

#define OSK_ROWS 4
#define OSK_COLS 10
typedef struct { const char *lbl; SDL_Scancode sc; int special; } osk_key_t;
static const osk_key_t k_osk[OSK_ROWS][OSK_COLS] = {
    { {"1", SDL_SCANCODE_1, 0}, {"2", SDL_SCANCODE_2, 0}, {"3", SDL_SCANCODE_3, 0}, {"4", SDL_SCANCODE_4, 0}, {"5", SDL_SCANCODE_5, 0},
      {"6", SDL_SCANCODE_6, 0}, {"7", SDL_SCANCODE_7, 0}, {"8", SDL_SCANCODE_8, 0}, {"9", SDL_SCANCODE_9, 0}, {"0", SDL_SCANCODE_0, 0} },
    { {"Q", SDL_SCANCODE_Q, 0}, {"W", SDL_SCANCODE_W, 0}, {"E", SDL_SCANCODE_E, 0}, {"R", SDL_SCANCODE_R, 0}, {"T", SDL_SCANCODE_T, 0},
      {"Y", SDL_SCANCODE_Y, 0}, {"U", SDL_SCANCODE_U, 0}, {"I", SDL_SCANCODE_I, 0}, {"O", SDL_SCANCODE_O, 0}, {"P", SDL_SCANCODE_P, 0} },
    { {"A", SDL_SCANCODE_A, 0}, {"S", SDL_SCANCODE_S, 0}, {"D", SDL_SCANCODE_D, 0}, {"F", SDL_SCANCODE_F, 0}, {"G", SDL_SCANCODE_G, 0},
      {"H", SDL_SCANCODE_H, 0}, {"J", SDL_SCANCODE_J, 0}, {"K", SDL_SCANCODE_K, 0}, {"L", SDL_SCANCODE_L, 0}, {"-", SDL_SCANCODE_MINUS, 0} },
    { {"Z", SDL_SCANCODE_Z, 0}, {"X", SDL_SCANCODE_X, 0}, {"C", SDL_SCANCODE_C, 0}, {"V", SDL_SCANCODE_V, 0}, {"B", SDL_SCANCODE_B, 0},
      {"N", SDL_SCANCODE_N, 0}, {"M", SDL_SCANCODE_M, 0}, {"SPC", SDL_SCANCODE_SPACE, 0}, {"DEL", SDL_SCANCODE_BACKSPACE, 0}, {"OK", SDL_SCANCODE_RETURN, 1} },
};

static int g_osk_open, g_osk_row = 1, g_osk_col = 0;
static int g_osk_held_sc;
static uint64_t g_osk_release_ms;
static uint64_t g_osk_repeat_ms;
static int g_osk_last_dir = -1;

static void osk_send_scancode(SDL_Scancode sc) {
    if (g_osk_held_sc) joyride_screen_key(g_osk_held_sc, 0);
    g_osk_held_sc = (int)sc;
    g_osk_release_ms = SDL_GetTicks() + 85u;     /* held 85 ms so both WM_KEYDOWN and DirectInput8 polls register it */
    joyride_screen_key((int)sc, 1);
}

int joyride_osk_open(void) { return g_osk_open; }
void joyride_osk_close(void) {
    if (!g_osk_open) return;
    g_osk_open = 0;
    g_osk_last_dir = -1;
    joyride_screen_refresh();
}
void joyride_osk_toggle(void) {
    g_osk_open = !g_osk_open;
    g_osk_last_dir = -1;
    joyride_screen_refresh();
}
void joyride_osk_backspace(void) {
    osk_send_scancode(SDL_SCANCODE_BACKSPACE);
}
void joyride_osk_pump(void) {
    if (g_osk_held_sc && SDL_GetTicks() >= g_osk_release_ms) {
        int sc = g_osk_held_sc;
        g_osk_held_sc = 0;
        joyride_screen_key(sc, 0);
    }
}

int joyride_osk_pad(uint32_t buttons, uint32_t pressed, float lx, float ly) {
    if (!g_osk_open) return 0;
    uint64_t now = SDL_GetTicks();
    int dir = -1;
    if (buttons & (1u << SDL_GAMEPAD_BUTTON_DPAD_UP)) dir = 0;
    else if (buttons & (1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN)) dir = 1;
    else if (buttons & (1u << SDL_GAMEPAD_BUTTON_DPAD_LEFT)) dir = 2;
    else if (buttons & (1u << SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) dir = 3;
    else if (hypotf(lx, ly) > 0.55f) dir = fabsf(ly) >= fabsf(lx) ? (ly < 0 ? 0 : 1) : (lx < 0 ? 2 : 3);

    int moved = 0;
    if (dir != g_osk_last_dir) {
        g_osk_last_dir = dir;
        if (dir >= 0) { moved = 1; g_osk_repeat_ms = now + 320u; }
    } else if (dir >= 0 && now >= g_osk_repeat_ms) {
        moved = 1;
        g_osk_repeat_ms = now + 110u;
    }
    if (moved) {
        if (dir == 0) g_osk_row = (g_osk_row + OSK_ROWS - 1) % OSK_ROWS;
        else if (dir == 1) g_osk_row = (g_osk_row + 1) % OSK_ROWS;
        else if (dir == 2) g_osk_col = (g_osk_col + OSK_COLS - 1) % OSK_COLS;
        else if (dir == 3) g_osk_col = (g_osk_col + 1) % OSK_COLS;
        joyride_screen_refresh();
    }
    if (pressed & (1u << SDL_GAMEPAD_BUTTON_SOUTH)) {
        const osk_key_t *k = &k_osk[g_osk_row][g_osk_col];
        osk_send_scancode(k->sc);
        if (k->special == 1) joyride_osk_close();
        else joyride_screen_refresh();
    } else if (pressed & (1u << SDL_GAMEPAD_BUTTON_WEST)) {
        osk_send_scancode(SDL_SCANCODE_BACKSPACE);
        joyride_screen_refresh();
    } else if (pressed & (1u << SDL_GAMEPAD_BUTTON_START)) {
        osk_send_scancode(SDL_SCANCODE_RETURN);
        joyride_osk_close();
    } else if (pressed & ((1u << SDL_GAMEPAD_BUTTON_EAST) | (1u << SDL_GAMEPAD_BUTTON_NORTH))) {
        joyride_osk_close();
    }
    return 1;
}

/* ---- full-frame HUD overlay drawing (beacons, map HUD, recall, OSK, toast) */

static int project_world(float wx, float wy, float wz_offset, int w, int h, float *vx_out, float *vy_out) {
    if (joyride_game == 1 && joyride_view3d_active())
        return joyride_view3d_project(wx, wy, 255.0f + wz_offset, w, h, vx_out, vy_out);
    if (joyride_game == 2) {
        uint32_t cam = MEM32(0x5E3CC4u);
        if (!valid_guest_ptr(cam)) return 0;
        float cx = (float)(int32_t)MEM32(cam + 0x70u);
        float cy = (float)(int32_t)MEM32(cam + 0x74u);
        if (cx <= 1.0f || cy <= 1.0f) return 0;
        float dcam[3];
        float cam_x, cam_y, cam_h;
        if (joyride_gta2_drawn_cam(dcam)) {
            cam_x = dcam[0], cam_y = dcam[1], cam_h = dcam[2];
        } else {
            cam_x = (float)(int32_t)MEM32(cam + 0x98u) / 16384.0f;
            cam_y = (float)(int32_t)MEM32(cam + 0x9Cu) / 16384.0f;
            cam_h = (float)(int32_t)MEM32(cam + 0xA0u) / 16384.0f;
        }
        float cam_s = (float)(int32_t)MEM32(cam + 0x60u) / 16384.0f;
        float t = joyride_gta2_zoom_t(cam);
        float denom = 6.0f + cam_h + wz_offset;
        if (denom < 0.5f) denom = 0.5f;
        float ppb = cam_s * t / denom;
        float gx = cx + (wx - cam_x) * ppb;
        float gy = cy + (wy - cam_y) * ppb;
        *vx_out = gx * (float)w / (2.0f * cx);
        *vy_out = gy * (float)h / (2.0f * cy);
        return 1;
    }
    float dv[8];
    float vcx, vcy, vw, vh, cam_x, cam_y, cam_z, cam_s;
    if (joyride_camera_drawn_view(dv) && dv[2] > 1.0f && dv[3] > 1.0f) {
        vcx = dv[0], vcy = dv[1], vw = dv[2], vh = dv[3];
        cam_x = dv[4], cam_y = dv[5], cam_z = dv[6] + wz_offset, cam_s = dv[7];
    } else {
        uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
        vcx = (float)(int32_t)MEM32(rec + 0u);
        vcy = (float)(int32_t)MEM32(rec + 4u);
        vw  = (float)(int32_t)MEM32(rec + 8u);
        vh  = (float)(int32_t)MEM32(rec + 0xCu);
        if (vw <= 1.0f || vh <= 1.0f) return 0;
        cam_z = (float)(int32_t)joyride_zoom_height(MEM32(rec + 0x18u)) + 320.0f + wz_offset;
        cam_x = (float)(int32_t)MEM32(rec + 0x1Cu);
        cam_y = (float)(int32_t)MEM32(rec + 0x20u);
        cam_s = (float)(int32_t)MEM32(rec + 0x24u);
    }
    if (cam_z < 16.0f) cam_z = 16.0f;
    float gx = vcx + (wx - cam_x) * cam_s / cam_z;
    float gy = vcy + (wy - cam_y) * cam_s / cam_z;
    *vx_out = gx * (float)w / vw;
    *vy_out = gy * (float)h / vh;
    return 1;
}

static int project_objective(const float obj_uv[2], int w, int h, float *vx_out, float *vy_out) {
    if (joyride_game == 2) return project_world(obj_uv[0] * 256.0f, obj_uv[1] * 256.0f, 0.0f, w, h, vx_out, vy_out);
    return project_world(obj_uv[0] * 16384.0f, obj_uv[1] * 16384.0f, 0.0f, w, h, vx_out, vy_out);
}

/* Compute screen-space spotlight cutaway lenses (in game surface w x h pixels)
 * for k_msl_hwquad_fs: cut0 follows the player & forward/reverse parking bumper;
 * cut1 peels back roofs over nearby mission objectives / open garage bays. */
void joyride_guidance_cutaway(int w, int h, float cut0[4], float cut1[4]) {
    if (cut0) cut0[0] = cut0[1] = cut0[2] = cut0[3] = 0.0f;
    if (cut1) cut1[0] = cut1[1] = cut1[2] = cut1[3] = 0.0f;
    if (joyride_game != 1 || MEM8(0x502F34u) == 0 || w <= 0 || h <= 0) return;

    float dv[8];
    float block_px = 64.0f;
    if (joyride_camera_drawn_view(dv) && dv[2] > 1.0f && dv[6] > 1.0f)
        block_px = 64.0f * dv[7] / dv[6] * ((float)w / dv[2]);
    if (block_px < 20.0f) block_px = 20.0f;
    if (block_px > 420.0f) block_px = 420.0f;

    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(rec + 0xA4u) == 2u;
    uint32_t id = MEM32(rec + 0xA8u) & 0xFFFFu;
    float wx, wy, heading;
    int pz, spd_signed = 0;
    if (on_foot) {
        uint32_t ped = 0x7284E0u + id * 256u;
        wx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        wy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        pz = (int32_t)MEM32(ped + 0x98u) >> 16;
        heading = (float)(MEM16(ped + 0xA8u) & 0x3FFu) * (6.2831853f / 1024.0f);
    } else {
        uint32_t car = 0x4BE248u + id * 688u;
        wx = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
        wy = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
        pz = (int32_t)MEM32(car + 0x258u) >> 16;
        heading = (float)(MEM16(car + 0x268u) & 0x3FFu) * (6.2831853f / 1024.0f);
        spd_signed = (int16_t)MEM16(car + 0x10u);
    }
    float dir_sign = spd_signed < -1 ? -1.0f : 1.0f;
    int abs_spd = spd_signed < 0 ? -spd_signed : spd_signed;
    float lead = on_foot ? 10.0f : (abs_spd < 16 ? 26.0f : 16.0f);
    float fx = sinf(heading) * dir_sign, fy = cosf(heading) * dir_sign;
    float sx = 0, sy = 0;
    if (cut0 && project_world(wx + fx * lead, wy + fy * lead, 0.0f, w, h, &sx, &sy)) {
        int under = joyride_map_has_roof_above((int)(wx / 64.0f), (int)(wy / 64.0f), pz);
        float slow_t = on_foot ? 0.6f : (20.0f - (float)abs_spd) / 16.0f;
        if (slow_t < 0.0f) slow_t = 0.0f;
        if (slow_t > 1.0f) slow_t = 1.0f;
        if (under) slow_t = 1.0f;
        cut0[0] = sx;
        cut0[1] = sy;
        cut0[2] = block_px * (0.85f + 0.55f * slow_t);
        cut0[3] = block_px * (1.45f + 0.75f * slow_t);
    }

    if (cut1) {
        float pl[2] = { wx / 16384.0f, wy / 16384.0f }, obj[8][2];
        int n = joyride_map_dots(pl, obj, 8);
        float best_d = 640.0f;
        int best_i = -1;
        for (int i = 0; i < n; i++) {
            float owx = obj[i][0] * 16384.0f, owy = obj[i][1] * 16384.0f;
            float d = hypotf(owx - wx, owy - wy);
            if (d < best_d) { best_d = d; best_i = i; }
        }
        if (best_i >= 0) {
            float osx = 0, osy = 0;
            if (project_world(obj[best_i][0] * 16384.0f, obj[best_i][1] * 16384.0f, 0.0f, w, h, &osx, &osy) &&
                osx > -2.0f * block_px && osx < (float)w + 2.0f * block_px &&
                osy > -2.0f * block_px && osy < (float)h + 2.0f * block_px) {
                cut1[0] = osx;
                cut1[1] = osy;
                cut1[2] = block_px * 1.15f;
                cut1[3] = block_px * 1.90f;
            }
        }
    }
}

typedef struct {
    float prio;
    joyride_gpu_light_t L;
} light_cand_t;

static void push_light_cand(light_cand_t *cands, int *nc, int max_c, float prio,
                            float sx, float sy, float rad_px, int w, int h,
                            float r, float g, float b, float intensity,
                            float dx, float dy, float cos_outer, float cos_inner) {
    if (*nc >= max_c || rad_px <= 1.0f || intensity <= 0.01f) return;
    if (sx < -rad_px || sx > (float)w + rad_px || sy < -rad_px || sy > (float)h + rad_px) return;
    light_cand_t *c = &cands[(*nc)++];
    c->prio = prio;
    c->L.pos_rad[0] = sx / (float)w;
    c->L.pos_rad[1] = sy / (float)h;
    c->L.pos_rad[2] = rad_px / (float)w;
    c->L.pos_rad[3] = (float)w / (float)h;
    c->L.col_int[0] = r;
    c->L.col_int[1] = g;
    c->L.col_int[2] = b;
    c->L.col_int[3] = intensity;
    c->L.dir_cone[0] = dx;
    c->L.dir_cone[1] = dy;
    c->L.dir_cone[2] = cos_outer;
    c->L.dir_cone[3] = cos_inner;
}

/* ---- Task 5: Automatic Day-Night Cycle Evaluator ------------------------- */

#define JOYRIDE_DAY_NIGHT_CYCLE_SEC 1200.0f /* default 20 real-time minutes per 24h loop */

static float    g_tod = 0.36f;              /* 0.0=midnight, 0.25=dawn, 0.50=noon, 0.75=dusk */
static uint64_t g_tod_last_ms = 0;

static float dn_smoothstep(float e0, float e1, float x) {
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static float dn_lerp(float a, float b, float t) {
    return a + (b - a) * t;
}

static void day_night_tick(uint64_t now) {
    if (joyride_cfg.lighting != JOYRIDE_LIGHT_AUTO || joyride_overlay_open() ||
        joyride_movie_playing() || (joyride_game == 1 && MEM8(0x502F34u) == 0u)) {
        g_tod_last_ms = now;
        return;
    }
    if (g_tod_last_ms == 0u) {
        g_tod_last_ms = now;
        return;
    }
    uint64_t dms = (now >= g_tod_last_ms) ? (now - g_tod_last_ms) : 0u;
    g_tod_last_ms = now;
    if (dms > 500u) dms = 33u; /* returning from pause menu: do not skip time */
    float cycle_sec = (joyride_cfg.day_night_mins >= 1 && joyride_cfg.day_night_mins <= 120)
                        ? ((float)joyride_cfg.day_night_mins * 60.0f)
                        : JOYRIDE_DAY_NIGHT_CYCLE_SEC;
    g_tod = fmodf(g_tod + ((float)dms * 0.001f) / cycle_sec, 1.0f);
    if (g_tod < 0.0f) g_tod += 1.0f;
}

float joyride_lighting_tod(void) {
    return g_tod;
}

typedef struct {
    float phase_w;
    float amb[3];
    float emissive_keep;
    float headlight_gain;
    float shadow_scale;
    float sky_top[3];
    float sky_hor[3];
    float v3d_amb_scale;
    float water[3];
} dn_keyframe_t;

static void dn_lerp_kf(const dn_keyframe_t *a, const dn_keyframe_t *b, float t, joyride_lighting_state_t *out) {
    out->phase_w        = dn_lerp(a->phase_w, b->phase_w, t);
    out->emissive_keep  = dn_lerp(a->emissive_keep, b->emissive_keep, t);
    out->headlight_gain = dn_lerp(a->headlight_gain, b->headlight_gain, t);
    out->shadow_scale   = dn_lerp(a->shadow_scale, b->shadow_scale, t);
    out->v3d_amb_scale  = dn_lerp(a->v3d_amb_scale, b->v3d_amb_scale, t);
    for (int i = 0; i < 3; i++) {
        out->amb[i]       = dn_lerp(a->amb[i], b->amb[i], t);
        out->sky_top[i]   = dn_lerp(a->sky_top[i], b->sky_top[i], t);
        out->sky_hor[i]   = dn_lerp(a->sky_hor[i], b->sky_hor[i], t);
        float wv          = dn_lerp(a->water[i], b->water[i], t);
        out->water_rgb[i] = (uint8_t)(wv < 0.0f ? 0 : wv > 255.0f ? 255 : (int)lrintf(wv));
    }
}

void joyride_lighting_eval(joyride_lighting_state_t *out) {
    if (!out) return;
    /* Exact static preset anchors (Day, Dusk, Night) plus a warm-rosy Dawn anchor */
    static const dn_keyframe_t k_day = {
        0.00f, { 1.00f, 1.00f, 1.00f }, 0.00f, 0.00f, 1.00f,
        { 0.24f, 0.56f, 0.90f }, { 0.68f, 0.82f, 0.95f }, 1.00f, { 32.0f, 92.0f, 148.0f }
    };
    static const dn_keyframe_t k_dawn = {
        0.95f, { 0.68f, 0.58f, 0.72f }, 0.65f, 0.70f, 0.72f,
        { 0.26f, 0.28f, 0.52f }, { 0.90f, 0.58f, 0.44f }, 0.78f, { 48.0f, 68.0f, 108.0f }
    };
    static const dn_keyframe_t k_dusk = {
        1.00f, { 0.58f, 0.50f, 0.66f }, 0.72f, 0.85f, 0.65f,
        { 0.22f, 0.19f, 0.42f }, { 0.86f, 0.46f, 0.34f }, 0.72f, { 44.0f, 58.0f, 92.0f }
    };
    static const dn_keyframe_t k_night = {
        2.00f, { 0.32f, 0.37f, 0.54f }, 0.88f, 1.15f, 0.35f,
        { 0.03f, 0.05f, 0.14f }, { 0.10f, 0.13f, 0.25f }, 0.42f, { 14.0f, 28.0f, 52.0f }
    };

    memset(out, 0, sizeof *out);
    int mode = joyride_cfg.lighting;
    if (mode == JOYRIDE_LIGHT_DAY) {
        out->tod = 0.50f;
        dn_lerp_kf(&k_day, &k_day, 0.0f, out);
    } else if (mode == JOYRIDE_LIGHT_DUSK) {
        out->tod = 0.78f;
        dn_lerp_kf(&k_dusk, &k_dusk, 0.0f, out);
    } else if (mode == JOYRIDE_LIGHT_NIGHT) {
        out->tod = 0.00f;
        dn_lerp_kf(&k_night, &k_night, 0.0f, out);
    } else {
        float t = g_tod;
        out->tod = t;
        if (t < 0.18f || t >= 0.87f) {
            dn_lerp_kf(&k_night, &k_night, 0.0f, out);
        } else if (t < 0.26f) {
            dn_lerp_kf(&k_night, &k_dawn, dn_smoothstep(0.18f, 0.26f, t), out);
        } else if (t < 0.35f) {
            dn_lerp_kf(&k_dawn, &k_day, dn_smoothstep(0.26f, 0.35f, t), out);
        } else if (t < 0.68f) {
            dn_lerp_kf(&k_day, &k_day, 0.0f, out);
        } else if (t < 0.78f) {
            dn_lerp_kf(&k_day, &k_dusk, dn_smoothstep(0.68f, 0.78f, t), out);
        } else {
            dn_lerp_kf(&k_dusk, &k_night, dn_smoothstep(0.78f, 0.87f, t), out);
        }
        /* Switch headlights & night emissives cleanly across dawn/dusk threshold */
        float h_gate = dn_smoothstep(0.28f, 0.68f, out->phase_w);
        out->headlight_gain *= h_gate;
    }
    out->lights_active = (out->headlight_gain > 0.02f);
    out->pass_active   = (out->phase_w > 0.01f || out->lights_active);
}

int joyride_collect_world_lights(int w, int h, joyride_light_ubo_t *ubo) {
    if (!ubo || joyride_game != 1 || joyride_cfg.lighting <= JOYRIDE_LIGHT_DAY ||
        MEM8(0x502F34u) == 0u || joyride_movie_playing() || w <= 0 || h <= 0)
        return 0;

    joyride_lighting_state_t ls;
    joyride_lighting_eval(&ls);
    if (!ls.pass_active) return 0;

    memset(ubo, 0, sizeof *ubo);
    float aspect = (float)w / (float)h;
    uint64_t now = SDL_GetTicks();
    float now_s = (float)now * 0.001f;

    ubo->ambient[0] = ls.amb[0];
    ubo->ambient[1] = ls.amb[1];
    ubo->ambient[2] = ls.amb[2];
    ubo->ambient[3] = ls.phase_w;
    ubo->meta[1] = ls.emissive_keep;
    ubo->meta[2] = aspect;
    ubo->meta[3] = now_s;

    if (!ls.lights_active) {
        ubo->meta[0] = 0.0f;
        return 1;
    }

    float dv[8];
    float block_px = 64.0f;
    if (joyride_camera_drawn_view(dv) && dv[2] > 1.0f && dv[6] > 1.0f)
        block_px = 64.0f * dv[7] / dv[6] * ((float)w / dv[2]);
    if (block_px < 18.0f) block_px = 18.0f;
    if (block_px > 420.0f) block_px = 420.0f;

    light_cand_t cands[96];
    int nc = 0;

    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = (MEM32(rec + 0xA4u) == 2u);
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    uint32_t wanted = gta1_wanted_heads(rec);
    int strobe = (int)((now / 110u) & 1u);
    float night_boost = ls.headlight_gain;
    float cx_scr = (float)w * 0.5f, cy_scr = (float)h * 0.5f;

    /* 1. Player on-foot soft streetlamp visibility halo */
    if (on_foot && pid < 512u) {
        uint32_t ped = 0x7284E0u + pid * 256u;
        float pwx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        float pwy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        float pwz = (float)(int32_t)MEM32(ped + 0x98u) / 65536.0f;
        float psx, psy;
        if (project_world(pwx, pwy, pwz - 320.0f, w, h, &psx, &psy)) {
            push_light_cand(cands, &nc, 96, 110.0f,
                            psx, psy, block_px * 1.75f, w, h,
                            1.0f, 0.88f, 0.68f, 0.44f * night_boost,
                            0.0f, 0.0f, -2.0f, -2.0f);
        }
    }

    /* 2. Active vehicles: headlights, taillights, and emergency red/blue strobes */
    for (uint32_t i = 0; i < 320u && nc < 90; i++) {
        uint32_t c = 0x4BE248u + i * 688u;
        if ((int16_t)MEM16(c + 8u) == -1) continue;
        int dmg = (int)(int16_t)MEM16(c + 0xFCu);
        if (dmg >= 100) continue;
        float wx = 0.0f, wy = 0.0f, wz = 255.0f;
        float sxyz[3];
        if (joyride_smooth_sprite_drawn(c + 0x250u, sxyz)) {
            wx = sxyz[0]; wy = sxyz[1]; wz = sxyz[2];
        } else {
            wx = (float)(int32_t)MEM32(c + 0x250u) / 65536.0f;
            wy = (float)(int32_t)MEM32(c + 0x254u) / 65536.0f;
            wz = (float)(int32_t)MEM32(c + 0x258u) / 65536.0f;
            if (wx < 1.0f && wy < 1.0f) {
                wx = (float)(int32_t)MEM32(c + 0x48u) / 65536.0f;
                wy = (float)(int32_t)MEM32(c + 0x5Cu) / 65536.0f;
            }
        }
        if (wx < 1.0f || wy < 1.0f || wx > 16384.0f || wy > 16384.0f) continue;

        float zoff = wz - 320.0f;
        float csx, csy;
        if (!project_world(wx, wy, zoff, w, h, &csx, &csy)) continue;
        float margin = block_px * 3.4f;
        if (csx < -margin || csx > (float)w + margin || csy < -margin || csy > (float)h + margin) continue;

        int is_player = (!on_foot && i == pid);
        int has_driver = ((int16_t)MEM16(c + 2u) >= 0);
        uint16_t em = MEM16(c + 0xEEu);
        int spd = (int)(int16_t)MEM16(c + 0x10u);
        int lights_on = is_player || has_driver || em != 0u || abs(spd) > 0;
        if (!lights_on) continue;

        /* Forward vector directly from front axle (0x14/0x18) minus rear exhaust axle (0xAC/0xB0) */
        float ax = (float)((int32_t)MEM32(c + 0x14u) - (int32_t)MEM32(c + 0xACu)) / 65536.0f;
        float ay = (float)((int32_t)MEM32(c + 0x18u) - (int32_t)MEM32(c + 0xB0u)) / 65536.0f;
        float alen = hypotf(ax, ay);
        float fx, fy;
        if (alen > 1.0f) {
            fx = ax / alen;
            fy = ay / alen;
        } else {
            float hrad = (float)(MEM16(c + 0x268u) & 0x3FFu) * (6.2831853f / 1024.0f);
            fx = sinf(hrad);
            fy = -cosf(hrad);
        }
        float half_l = (float)(int16_t)MEM16(c + 0x8Cu);
        if (half_l < 10.0f || half_l > 64.0f) half_l = 18.0f;

        float fsx, fsy, asx, asy, rsx, rsy;
        if (!project_world(wx + fx * half_l, wy + fy * half_l, zoff, w, h, &fsx, &fsy)) continue;
        if (!project_world(wx + fx * (half_l + 56.0f), wy + fy * (half_l + 56.0f), zoff, w, h, &asx, &asy)) continue;
        float dpx = asx - fsx, dpy = asy - fsy;
        float dlen = hypotf(dpx, dpy);
        if (dlen < 1e-3f) { dpx = fx; dpy = fy; dlen = 1.0f; }
        dpx /= dlen; dpy /= dlen;

        float dc = hypotf(csx - cx_scr, csy - cy_scr) / fmaxf((float)w, 1.0f);
        float base_prio = is_player ? 120.0f : (em != 0u ? 92.0f : (62.0f - dc * 40.0f));

        /* Warm halogen forward headlight cone */
        float cone_rad = block_px * (is_player ? 3.25f : 2.45f);
        float cone_int = (is_player ? 1.30f : 0.96f) * night_boost;
        push_light_cand(cands, &nc, 96, base_prio,
                        fsx, fsy, cone_rad, w, h,
                        1.0f, 0.91f, 0.68f, cone_int,
                        dpx, dpy, is_player ? 0.60f : 0.66f, 0.90f);

        /* Soft close bumper spill on player car so immediate hood/curb is well-lit */
        if (is_player) {
            push_light_cand(cands, &nc, 96, 118.0f,
                            csx, csy, block_px * 1.15f, w, h,
                            1.0f, 0.90f, 0.72f, 0.42f * night_boost,
                            0.0f, 0.0f, -2.0f, -2.0f);
        }

        /* Ruby rear taillights (brighter when braking/slow) */
        if (project_world(wx - fx * half_l, wy - fy * half_l, zoff, w, h, &rsx, &rsy)) {
            float brake = (abs(spd) <= 4) ? 1.25f : 0.85f;
            push_light_cand(cands, &nc, 96, base_prio - 8.0f,
                            rsx, rsy, block_px * (is_player ? 0.78f : 0.60f), w, h,
                            1.0f, 0.14f, 0.10f, (is_player ? 0.75f : 0.56f) * brake * night_boost,
                            0.0f, 0.0f, -2.0f, -2.0f);
        }

        /* Emergency police / ambulance / fire truck red & blue lightbar strobe */
        if (em != 0u && (wanted > 0u || is_player || abs(spd) > 4)) {
            int ph = strobe ^ ((int)i & 1);
            float sx_l = csx + (ph ? -dpy : dpy) * (block_px * 0.14f);
            float sy_l = csy + (ph ? dpx : -dpx) * (block_px * 0.14f);
            float lr = ph ? 1.0f : 0.16f;
            float lg = ph ? 0.12f : 0.48f;
            float lb = ph ? 0.15f : 1.0f;
            push_light_cand(cands, &nc, 96, is_player ? 116.0f : 96.0f,
                            sx_l, sy_l, block_px * 2.55f, w, h,
                            lr, lg, lb, 1.18f * night_boost,
                            0.0f, 0.0f, -2.0f, -2.0f);
        }
    }

    /* 3. Airborne Firebombs, burning peds, and world fires/explosions */
    joyride_firebomb_vis_t fb[8];
    int nfb = joyride_gta1_flying_firebombs(fb, 8);
    for (int i = 0; i < nfb && nc < 94; i++) {
        float sx, sy;
        if (project_world(fb[i].wx, fb[i].wy, fb[i].wz - 320.0f, w, h, &sx, &sy)) {
            float flk = 0.90f + 0.22f * sinf(now_s * 34.0f + (float)i * 1.9f);
            push_light_cand(cands, &nc, 96, 102.0f,
                            sx, sy - fb[i].lift_px * 0.5f, block_px * 1.85f, w, h,
                            1.0f, 0.55f, 0.14f, 1.05f * flk * night_boost,
                            0.0f, 0.0f, -2.0f, -2.0f);
        }
    }
    for (uint32_t id = 0; id < 200u && nc < 94; id++) {
        uint32_t ped = 0x7284E0u + id * 256u;
        if (MEM8(ped + 0x1Cu) != 1u || MEM8(ped + 0x49u) == 0u) continue;
        int16_t fid = (int16_t)MEM16(ped + 0x58u);
        if (fid < 0 || fid >= 0xDAC || MEM16(0x6B40D0u + (uint32_t)fid * 0x88u + 0x0Cu) == 0u) continue;
        float wx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        float wy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        float wz = (float)(int32_t)MEM32(ped + 0x98u) / 65536.0f;
        float sx, sy;
        if (project_world(wx, wy, wz - 320.0f, w, h, &sx, &sy)) {
            float flk = 0.88f + 0.20f * sinf(now_s * 26.0f + (float)id);
            push_light_cand(cands, &nc, 96, 98.0f,
                            sx, sy, block_px * 1.65f, w, h,
                            1.0f, 0.48f, 0.12f, 0.95f * flk * night_boost,
                            0.0f, 0.0f, -2.0f, -2.0f);
        }
    }
    int n_fires = 0;
    for (uint32_t id = 0; id < 0xDACu && n_fires < 8 && nc < 95; id++) {
        uint32_t obj = 0x6B40D0u + id * 0x88u;
        if (MEM16(obj + 0x0Cu) == 0u) continue;
        uint16_t ot = MEM16(obj + 0x10u);
        if (ot != 0x33u && ot != 0x4Bu) continue;
        float wx = (float)(int32_t)MEM32(obj + 0x2Cu) / 65536.0f;
        float wy = (float)(int32_t)MEM32(obj + 0x30u) / 65536.0f;
        float wz = (float)(int32_t)MEM32(obj + 0x34u) / 65536.0f;
        float sx, sy;
        if (!project_world(wx, wy, wz - 320.0f, w, h, &sx, &sy)) continue;
        if (sx < -block_px * 2.0f || sx > (float)w + block_px * 2.0f ||
            sy < -block_px * 2.0f || sy > (float)h + block_px * 2.0f) continue;
        float flk = 0.85f + 0.25f * sinf(now_s * 22.0f + (float)id * 1.3f);
        push_light_cand(cands, &nc, 96, 94.0f,
                        sx, sy, block_px * (ot == 0x4Bu ? 2.4f : 1.75f), w, h,
                        1.0f, 0.50f, 0.14f, (ot == 0x4Bu ? 1.25f : 0.90f) * flk * night_boost,
                        0.0f, 0.0f, -2.0f, -2.0f);
        n_fires++;
    }

    /* 4. Active trains & restored San Andreas trams: forward transit headlight */
    if (MEM8(0x75377Au) != 0u) {
        uint32_t n_lines = MEM8(0x75377Bu);
        if (n_lines > 20u) n_lines = 20u;
        for (uint32_t i = 0; i < n_lines && nc < 95; i++) {
            uint32_t line = 0x7514A8u + i * 1480u;
            uint8_t kind = MEM8(line + 0x00u);
            uint8_t st   = MEM8(line + 0x02u);
            if ((kind != 1u && kind != 2u) || st == 0x0Du) continue;
            float tx = 0.0f, ty = 0.0f, tz = 255.0f;
            uint32_t tang = 0;
            if (kind == 2u) {
                tx = (float)(int32_t)MEM32(line + 0x24u) / 65536.0f;
                ty = (float)(int32_t)MEM32(line + 0x28u) / 65536.0f;
                tz = (float)(int32_t)MEM32(line + 0x2Cu) / 65536.0f;
                tang = MEM16(line + 0x3Cu) & 0x3FFu;
            }
            if (tx < 1.0f && ty < 1.0f) {
                uint32_t carr = line + 0x100u;
                if (MEM8(carr + 0x5Du) != 0x0Eu) continue;
                tx = (float)(int32_t)MEM32(carr + 0x00u) / 65536.0f;
                ty = (float)(int32_t)MEM32(carr + 0x04u) / 65536.0f;
                tz = (float)(int32_t)MEM32(carr + 0x08u) / 65536.0f;
                tang = MEM16(carr + 0x18u) & 0x3FFu;
            }
            if (tx < 1.0f || ty < 1.0f || tx > 16384.0f || ty > 16384.0f) continue;
            float hrad = (float)tang * (6.2831853f / 1024.0f);
            float fx = sinf(hrad), fy = cosf(hrad);
            float fsx, fsy, asx, asy;
            if (!project_world(tx + fx * 28.0f, ty + fy * 28.0f, tz - 320.0f, w, h, &fsx, &fsy)) continue;
            if (!project_world(tx + fx * 84.0f, ty + fy * 84.0f, tz - 320.0f, w, h, &asx, &asy)) continue;
            float dpx = asx - fsx, dpy = asy - fsy;
            float dlen = hypotf(dpx, dpy);
            if (dlen < 1e-3f) continue;
            push_light_cand(cands, &nc, 96, 86.0f,
                            fsx, fsy, block_px * 3.6f, w, h,
                            1.0f, 0.94f, 0.78f, 1.25f * night_boost,
                            dpx / dlen, dpy / dlen, 0.65f, 0.92f);
        }
    }

    /* Keep the top JOYRIDE_MAX_LIGHTS highest-priority lights */
    int out_n = nc < JOYRIDE_MAX_LIGHTS ? nc : JOYRIDE_MAX_LIGHTS;
    for (int i = 0; i < out_n; i++) {
        int best = i;
        for (int j = i + 1; j < nc; j++) {
            if (cands[j].prio > cands[best].prio) best = j;
        }
        if (best != i) {
            light_cand_t tmp = cands[i];
            cands[i] = cands[best];
            cands[best] = tmp;
        }
        ubo->lights[i] = cands[i].L;
    }
    ubo->meta[0] = (float)out_n;
    return 1;
}

static void draw_thick_line(SDL_Renderer *r, float x0, float y0, float x1, float y1) {
    SDL_RenderLine(r, x0, y0, x1, y1);
    SDL_RenderLine(r, x0 + 1.0f, y0, x1 + 1.0f, y1);
    SDL_RenderLine(r, x0, y0 + 1.0f, x1, y1 + 1.0f);
}

static int player_is_under_roof(float *wx_out, float *wy_out, int *on_foot_out, float *heading_out, float corners_out[4][2]) {
    if (joyride_game == 2) {
        uint32_t pl = joyride_gta2_player();
        if (!valid_guest_ptr(pl)) return 0;
        uint32_t ped = MEM32(pl + 0x168u);
        uint32_t spr = valid_guest_ptr(ped) ? MEM32(ped + 0x80u) : 0;
        int on_foot = valid_guest_ptr(spr) && MEM32(spr + 8u) == ped;
        float bx = 0, by = 0, h = 0;
        int bz = 2;
        if (on_foot) {
            bx = (float)(int32_t)MEM32(spr + 0x14u) / 16384.0f;
            by = (float)(int32_t)MEM32(spr + 0x18u) / 16384.0f;
            bz = (int32_t)MEM32(spr + 0x1Cu) >> 14;
            h = (float)(MEM16(spr) % 1440u) * (6.2831853f / 1440.0f);
        } else {
            uint32_t car = MEM32(pl + 0x16Cu);
            uint32_t cspr = valid_guest_ptr(car) ? MEM32(car + 0x50u) : 0;
            if (!valid_guest_ptr(cspr)) return 0;
            bx = (float)(int32_t)MEM32(cspr + 0x14u) / 16384.0f;
            by = (float)(int32_t)MEM32(cspr + 0x18u) / 16384.0f;
            bz = (int32_t)MEM32(cspr + 0x1Cu) >> 14;
            h = (float)(MEM16(cspr) % 1440u) * (6.2831853f / 1440.0f);
        }
        if (!joyride_map_has_roof_above((int)bx, (int)by, bz)) return 0;
        if (wx_out) *wx_out = bx;
        if (wy_out) *wy_out = by;
        if (on_foot_out) *on_foot_out = on_foot;
        if (heading_out) *heading_out = h;
        if (!on_foot && corners_out) {
            float fx = sinf(h), fy = cosf(h), rx = -fy, ry = fx;
            float hl = 0.55f, hw = 0.28f;
            corners_out[0][0] = bx + fx * hl - rx * hw; corners_out[0][1] = by + fy * hl - ry * hw;
            corners_out[1][0] = bx + fx * hl + rx * hw; corners_out[1][1] = by + fy * hl + ry * hw;
            corners_out[2][0] = bx - fx * hl + rx * hw; corners_out[2][1] = by - fy * hl + ry * hw;
            corners_out[3][0] = bx - fx * hl - rx * hw; corners_out[3][1] = by - fy * hl - ry * hw;
        }
        return 1;
    }
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(rec + 0xA4u) == 2u;
    uint32_t id = MEM32(rec + 0xA8u) & 0xFFFFu;
    float wx = 0, wy = 0, h = 0;
    int pz = 255;
    if (on_foot) {
        uint32_t ped = 0x7284E0u + id * 256u;
        wx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        wy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        pz = (int32_t)MEM32(ped + 0x98u) >> 16;
        h = (float)(MEM16(ped + 0xA8u) & 0x3FFu) * (6.2831853f / 1024.0f);
    } else {
        uint32_t car = 0x4BE248u + id * 688u;
        wx = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
        wy = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
        pz = (int32_t)MEM32(car + 0x258u) >> 16;
        h = (float)(MEM16(car + 0x268u) & 0x3FFu) * (6.2831853f / 1024.0f);
        if (corners_out) {
            /* GTA 1 stores vehicle corners in Z-order (0=FL, 1=FR, 2=RL, 3=RR;
             * perimeter table 0x4ABE70 is [1, 3, 0, 2]). Walk perimeter order
             * (0->1->3->2) so the quad is a proper rectangle, never a bowtie. */
            static const uint32_t k_perim[4] = { 0u, 1u, 3u, 2u };
            for (int k = 0; k < 4; k++) {
                uint32_t ci = k_perim[k];
                corners_out[k][0] = (float)(int32_t)MEM32(car + 0x38u + ci * 4u) / 65536.0f;
                corners_out[k][1] = (float)(int32_t)MEM32(car + 0x4Cu + ci * 4u) / 65536.0f;
            }
        }
    }
    /* In GPU hardware rendering, the spotlight cutaway shader (cut0) already
     * reveals the vehicle and player cleanly beneath roofs and overpasses, so
     * keep the cyan wireframe box gated behind off-by-default debug_render. */
    if (joyride_cfg.hwrender && !joyride_cfg.debug_render) return 0;

    int bx = (int)(wx / 64.0f), by = (int)(wy / 64.0f);
    int occluded = joyride_map_has_roof_above(bx, by, pz);
    if (occluded && !on_foot && !joyride_cfg.debug_render) {
        uint32_t car = 0x4BE248u + id * 688u;
        int roof_corners = 0;
        for (int k = 0; k < 4; k++) {
            float cx = (float)(int32_t)MEM32(car + 0x38u + (uint32_t)k * 4u) / 65536.0f;
            float cy = (float)(int32_t)MEM32(car + 0x4Cu + (uint32_t)k * 4u) / 65536.0f;
            if (joyride_map_has_roof_above((int)(cx / 64.0f), (int)(cy / 64.0f), pz)) roof_corners++;
        }
        if (roof_corners < 2) occluded = 0;
    }
    if (!occluded && !joyride_cfg.debug_render) return 0;
    if (wx_out) *wx_out = wx;
    if (wy_out) *wy_out = wy;
    if (on_foot_out) *on_foot_out = on_foot;
    if (heading_out) *heading_out = h;
    return 1;
}

static void draw_underpass_xray(SDL_Renderer *r, int w, int h) {
    if (joyride_view3d_active()) return;
    float wx = 0, wy = 0, head = 0, corners[4][2];
    int on_foot = 0;
    if (!player_is_under_roof(&wx, &wy, &on_foot, &head, corners)) return;
    float px, py;
    if (!project_world(wx, wy, 0.0f, w, h, &px, &py)) return;
    if (px < -40 || px > w + 40 || py < -40 || py > h + 40) return;

    float fx = sinf(head), fy = cosf(head);
    if (!on_foot) {
        float sx[4], sy[4];
        for (int k = 0; k < 4; k++) {
            if (!project_world(corners[k][0], corners[k][1], 0.0f, w, h, &sx[k], &sy[k])) return;
        }
        /* Translucent cyan X-ray fill + crisp outline + forward hood chevron */
        SDL_Vertex tri1[3] = {
            { { sx[0], sy[0] }, { 0.12f, 0.90f, 1.0f, 0.28f }, { 0, 0 } },
            { { sx[1], sy[1] }, { 0.12f, 0.90f, 1.0f, 0.28f }, { 0, 0 } },
            { { sx[2], sy[2] }, { 0.12f, 0.90f, 1.0f, 0.28f }, { 0, 0 } },
        };
        SDL_Vertex tri2[3] = {
            { { sx[0], sy[0] }, { 0.12f, 0.90f, 1.0f, 0.28f }, { 0, 0 } },
            { { sx[2], sy[2] }, { 0.12f, 0.90f, 1.0f, 0.28f }, { 0, 0 } },
            { { sx[3], sy[3] }, { 0.12f, 0.90f, 1.0f, 0.28f }, { 0, 0 } },
        };
        SDL_RenderGeometry(r, NULL, tri1, 3, NULL, 0);
        SDL_RenderGeometry(r, NULL, tri2, 3, NULL, 0);
        SDL_SetRenderDrawColor(r, 85, 240, 255, 240);
        for (int k = 0; k < 4; k++) draw_thick_line(r, sx[k], sy[k], sx[(k + 1) & 3], sy[(k + 1) & 3]);
        float nx = px + fx * 11.0f, ny = py + fy * 11.0f;
        SDL_SetRenderDrawColor(r, 255, 235, 90, 245);
        draw_thick_line(r, px, py, nx, ny);
    } else {
        /* Crisp 12-segment cyan ring + heading indicator for occluded pedestrian */
        const float rad = 7.5f;
        SDL_SetRenderDrawColor(r, 85, 240, 255, 240);
        for (int i = 0; i < 12; i++) {
            float a0 = (float)i * (6.2831853f / 12.0f);
            float a1 = (float)(i + 1) * (6.2831853f / 12.0f);
            draw_thick_line(r, px + cosf(a0) * rad, py + sinf(a0) * rad, px + cosf(a1) * rad, py + sinf(a1) * rad);
        }
        SDL_SetRenderDrawColor(r, 255, 235, 90, 245);
        draw_thick_line(r, px, py, px + fx * 12.0f, py + fy * 12.0f);
    }
}

static void draw_pill(SDL_Renderer *r, float cx, float cy, const char *txt,
                      uint8_t br, uint8_t bg, uint8_t bb, uint8_t alpha) {
    int len = (int)strlen(txt);
    float pw = (float)(len * 8 + 10), ph = 14.0f;
    SDL_FRect box = { cx - pw * 0.5f, cy - ph * 0.5f, pw, ph };
    SDL_SetRenderDrawColor(r, 12, 12, 18, (Uint8)((220u * alpha) / 255u));
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, br, bg, bb, alpha);
    SDL_RenderRect(r, &box);
    SDL_SetRenderDrawColor(r, 255, 255, 255, alpha);
    SDL_RenderDebugText(r, box.x + 5.0f, box.y + 3.0f, txt);
}

static void draw_elev_pill(SDL_Renderer *r, float cx, float cy, int elev_dir, uint8_t alpha) {
    /* elev_dir > 0: ABOVE (up triangle), elev_dir < 0: BELOW (down triangle) */
    const char *lbl = elev_dir > 0 ? "ABOVE" : "BELOW";
    uint8_t br = elev_dir > 0 ? 105 : 255;
    uint8_t bg = elev_dir > 0 ? 225 : 165;
    uint8_t bb = elev_dir > 0 ? 255 : 65;
    float pw = (float)((int)strlen(lbl) * 8 + 20), ph = 14.0f;
    SDL_FRect box = { cx - pw * 0.5f, cy - ph * 0.5f, pw, ph };
    SDL_SetRenderDrawColor(r, 12, 14, 22, (Uint8)((225u * alpha) / 255u));
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, br, bg, bb, alpha);
    SDL_RenderRect(r, &box);
    /* Crisp vector triangle (SDL_RenderDebugText is ASCII-only) */
    float tx = box.x + 8.5f, ty = box.y + ph * 0.5f;
    float af = (float)alpha / 255.0f;
    SDL_Vertex tri[3];
    if (elev_dir > 0) {
        tri[0] = (SDL_Vertex){ { tx, ty - 3.5f },        { br / 255.0f, bg / 255.0f, bb / 255.0f, af }, { 0, 0 } };
        tri[1] = (SDL_Vertex){ { tx - 3.8f, ty + 3.0f }, { br / 255.0f, bg / 255.0f, bb / 255.0f, af }, { 0, 0 } };
        tri[2] = (SDL_Vertex){ { tx + 3.8f, ty + 3.0f }, { br / 255.0f, bg / 255.0f, bb / 255.0f, af }, { 0, 0 } };
    } else {
        tri[0] = (SDL_Vertex){ { tx, ty + 3.5f },        { br / 255.0f, bg / 255.0f, bb / 255.0f, af }, { 0, 0 } };
        tri[1] = (SDL_Vertex){ { tx - 3.8f, ty - 3.0f }, { br / 255.0f, bg / 255.0f, bb / 255.0f, af }, { 0, 0 } };
        tri[2] = (SDL_Vertex){ { tx + 3.8f, ty - 3.0f }, { br / 255.0f, bg / 255.0f, bb / 255.0f, af }, { 0, 0 } };
    }
    SDL_RenderGeometry(r, NULL, tri, 3, NULL, 0);
    SDL_SetRenderDrawColor(r, 255, 255, 255, alpha);
    SDL_RenderDebugText(r, box.x + 15.0f, box.y + 3.0f, lbl);
}

static void draw_garage_apron(SDL_Renderer *r, int w, int h, const joyride_waypoint_info_t *wi,
                              float now_s, float pulse) {
    float zoff = wi->apron_wz - 255.0f;
    float d = 27.0f;
    float bx0[4], by0[4];
    if (!project_world(wi->apron_wx - d, wi->apron_wy - d, zoff, w, h, &bx0[0], &by0[0]) ||
        !project_world(wi->apron_wx + d, wi->apron_wy - d, zoff, w, h, &bx0[1], &by0[1]) ||
        !project_world(wi->apron_wx + d, wi->apron_wy + d, zoff, w, h, &bx0[2], &by0[2]) ||
        !project_world(wi->apron_wx - d, wi->apron_wy + d, zoff, w, h, &bx0[3], &by0[3]))
        return;

    float cr = wi->door_ok ? 0.22f : 1.00f;
    float cg = wi->door_ok ? 0.98f : 0.45f;
    float cb = wi->door_ok ? 0.62f : 0.22f;
    float fa = 0.16f + 0.14f * pulse;
    SDL_Vertex t1[3] = {
        { { bx0[0], by0[0] }, { cr, cg, cb, fa }, { 0, 0 } },
        { { bx0[1], by0[1] }, { cr, cg, cb, fa }, { 0, 0 } },
        { { bx0[2], by0[2] }, { cr, cg, cb, fa }, { 0, 0 } },
    };
    SDL_Vertex t2[3] = {
        { { bx0[0], by0[0] }, { cr, cg, cb, fa }, { 0, 0 } },
        { { bx0[2], by0[2] }, { cr, cg, cb, fa }, { 0, 0 } },
        { { bx0[3], by0[3] }, { cr, cg, cb, fa }, { 0, 0 } },
    };
    SDL_RenderGeometry(r, NULL, t1, 3, NULL, 0);
    SDL_RenderGeometry(r, NULL, t2, 3, NULL, 0);

    uint8_t er = (uint8_t)(cr * 255.0f), eg = (uint8_t)(cg * 255.0f), eb = (uint8_t)(cb * 255.0f);
    SDL_SetRenderDrawColor(r, er, eg, eb, 240);
    for (int k = 0; k < 4; k++)
        draw_thick_line(r, bx0[k], by0[k], bx0[(k + 1) & 3], by0[(k + 1) & 3]);

    /* Animated twin alignment chevrons pointing straight into the shutter seam */
    float dx = wi->entry_dx, dy = wi->entry_dy;
    float px = -dy, py = dx;
    float phase = fmodf(now_s * 2.2f, 1.0f);
    for (int ci = 0; ci < 2; ci++) {
        float t = fmodf(phase + (float)ci * 0.5f, 1.0f);
        float along = -14.0f + t * 38.0f; /* slides from apron center straight into door opening */
        float tip_wx = wi->apron_wx + dx * (along + 9.0f);
        float tip_wy = wi->apron_wy + dy * (along + 9.0f);
        float l_wx   = wi->apron_wx + dx * (along - 5.0f) + px * 15.0f;
        float l_wy   = wi->apron_wy + dy * (along - 5.0f) + py * 15.0f;
        float r_wx   = wi->apron_wx + dx * (along - 5.0f) - px * 15.0f;
        float r_wy   = wi->apron_wy + dy * (along - 5.0f) - py * 15.0f;
        float sx_t, sy_t, sx_l, sy_l, sx_r, sy_r;
        if (project_world(tip_wx, tip_wy, zoff, w, h, &sx_t, &sy_t) &&
            project_world(l_wx, l_wy, zoff, w, h, &sx_l, &sy_l) &&
            project_world(r_wx, r_wy, zoff, w, h, &sx_r, &sy_r)) {
            float fade = sinf(t * 3.14159265f);
            uint8_t ca = (uint8_t)(85.0f + 170.0f * fade);
            SDL_SetRenderDrawColor(r, 0, 0, 0, (Uint8)((ca * 180u) / 255u));
            draw_thick_line(r, sx_l, sy_l + 1.0f, sx_t, sy_t + 1.0f);
            draw_thick_line(r, sx_r, sy_r + 1.0f, sx_t, sy_t + 1.0f);
            SDL_SetRenderDrawColor(r, er, eg, eb, ca);
            draw_thick_line(r, sx_l, sy_l, sx_t, sy_t);
            draw_thick_line(r, sx_r, sy_r, sx_t, sy_t);
        }
    }
}

static void draw_beacons(SDL_Renderer *r, int w, int h) {
    float pl[2] = { 0.5f, 0.5f }, obj[8][2];
    int n = joyride_map_dots(pl, obj, 8);
    if (n <= 0) return;

    float boost = joyride_guidance_pulse_boost();
    float now_s = (float)SDL_GetTicks() * 0.001f;
    float pulse = 0.5f + 0.5f * sinf(now_s * (boost > 0.0f ? 13.0f : 5.5f));
    float bounce = sinf(now_s * (boost > 0.0f ? 11.0f : 5.0f)) * 2.5f;

    /* Bottom-left radar exclusion box in virtual coordinates */
    float radar_r = joyride_cfg.radar == 2 ? (float)h * 0.27f : (joyride_cfg.radar == 1 ? (float)h * 0.20f : 0.0f);
    float radar_lift = 0.0f;
    if (joyride_game == 2) {
        g_tinfo.active = 0;
        uint32_t hud = MEM32(0x672F40u);
        if (valid_guest_ptr(hud) && MEM32(hud + 0xE4u + 0x6F8u) != 0) radar_lift = (float)h * 0.11f;
    } else if (MEM8(0x784740u) != 0 || MEM8(0x77E7A4u) != 0) {
        radar_lift = (float)h * 0.085f;
    }
    float radar_excl_x = radar_r > 0.0f ? (radar_r + (float)h * 0.045f + 22.0f) : 0.0f;
    float radar_excl_y = radar_r > 0.0f ? ((float)h - radar_r - radar_lift - (float)h * 0.045f - 22.0f) : (float)h;

    for (int i = 0; i < n; i++) {
        joyride_waypoint_info_t wi;
        int has_wi = (joyride_game == 1)
            ? joyride_savegame_inspect_waypoint(i, obj[i][0] * 16384.0f, obj[i][1] * 16384.0f, &wi)
            : 0;
        float vx, vy;
        int projected = (joyride_game == 1 && has_wi && wi.has_z)
            ? project_world(obj[i][0] * 16384.0f, obj[i][1] * 16384.0f, wi.target_wz - 255.0f, w, h, &vx, &vy)
            : project_objective(obj[i], w, h, &vx, &vy);
        if (!projected) {
            if (joyride_game == 1 && joyride_view3d_active()) {
                float cyaw = 0.0f;
                joyride_view3d_yaw(&cyaw);
                float rgt_x = -cosf(cyaw), rgt_y = sinf(cyaw);
                float dxw = (obj[i][0] - pl[0]) * 16384.0f, dyw = (obj[i][1] - pl[1]) * 16384.0f;
                float sr = dxw * rgt_x + dyw * rgt_y;
                float d = hypotf(dxw, dyw);
                float s = d > 1.0f ? (sr / d) : (sr >= 0.0f ? 1.0f : -1.0f);
                if (fabsf(s) < 0.25f) s = (s >= 0.0f) ? 0.25f : -0.25f;
                vx = (float)w * 0.5f + s * (float)w * 1.4f;
                vy = (float)h * 1.35f;
            } else {
                continue;
            }
        }
        float dist_m = hypotf(obj[i][0] - pl[0], obj[i][1] - pl[1]) * 256.0f * 5.0f;
        char dbuf[20];
        if (dist_m < 6.0f) snprintf(dbuf, sizeof dbuf, "HERE");
        else if (dist_m >= 1000.0f) snprintf(dbuf, sizeof dbuf, "%.1fkm", dist_m * 0.001f);
        else snprintf(dbuf, sizeof dbuf, "%dm", (int)lrintf(dist_m));

        uint8_t br = 255;
        uint8_t bg = (uint8_t)(185 + (int)(65.0f * pulse));
        uint8_t bb = (uint8_t)(30 + (int)(55.0f * boost));

        int elev_dir = 0;
        if (has_wi && wi.has_z) {
            float dz = wi.target_wz - wi.player_wz;
            /* GTA 1 guest Z increases downward (64 units = 1 vertical block) */
            if (dz <= -48.0f) elev_dir = +1;      /* ABOVE */
            else if (dz >= 48.0f) elev_dir = -1;  /* BELOW */
        }

        /* Ground-level Garage Entry Apron & Alignment Chevron (drawn even if center is slightly off-edge) */
        if (has_wi && wi.has_apron && dist_m < 65.0f) {
            draw_garage_apron(r, w, h, &wi, now_s, pulse);
        }

        if (vx >= 22.0f && vx <= (float)w - 22.0f && vy >= 22.0f && vy <= (float)h - 22.0f) {
            /* Fallback ground bay box for non-door covered objectives */
            if (joyride_game == 1 && dist_m < 45.0f && !(has_wi && wi.has_apron)) {
                float owx = obj[i][0] * 16384.0f, owy = obj[i][1] * 16384.0f;
                int obx = (int)(owx / 64.0f), oby = (int)(owy / 64.0f);
                if (joyride_map_has_roof_above(obx, oby, 255) ||
                    (joyride_cfg.pitch > 0 && joyride_map_has_roof_above(obx, oby + 1, 255))) {
                    float bx0[4], by0[4];
                    const float d = 26.0f;
                    if (project_world(owx - d, owy - d, 0.0f, w, h, &bx0[0], &by0[0]) &&
                        project_world(owx + d, owy - d, 0.0f, w, h, &bx0[1], &by0[1]) &&
                        project_world(owx + d, owy + d, 0.0f, w, h, &bx0[2], &by0[2]) &&
                        project_world(owx - d, owy + d, 0.0f, w, h, &bx0[3], &by0[3])) {
                        SDL_Vertex btri1[3] = {
                            { { bx0[0], by0[0] }, { 0.15f, 0.95f, 0.55f, 0.20f }, { 0, 0 } },
                            { { bx0[1], by0[1] }, { 0.15f, 0.95f, 0.55f, 0.20f }, { 0, 0 } },
                            { { bx0[2], by0[2] }, { 0.15f, 0.95f, 0.55f, 0.20f }, { 0, 0 } },
                        };
                        SDL_Vertex btri2[3] = {
                            { { bx0[0], by0[0] }, { 0.15f, 0.95f, 0.55f, 0.20f }, { 0, 0 } },
                            { { bx0[2], by0[2] }, { 0.15f, 0.95f, 0.55f, 0.20f }, { 0, 0 } },
                            { { bx0[3], by0[3] }, { 0.15f, 0.95f, 0.55f, 0.20f }, { 0, 0 } },
                        };
                        SDL_RenderGeometry(r, NULL, btri1, 3, NULL, 0);
                        SDL_RenderGeometry(r, NULL, btri2, 3, NULL, 0);
                        SDL_SetRenderDrawColor(r, 70, 255, 165, 235);
                        for (int k = 0; k < 4; k++)
                            draw_thick_line(r, bx0[k], by0[k], bx0[(k + 1) & 3], by0[(k + 1) & 3]);
                    }
                }
            }
            /* On-screen pulsing corner-bracket reticle + bouncing downward chevron + distance/action/elevation pills */
            float rad = 11.0f + pulse * (3.0f + boost * 3.0f);
            float arm = 5.5f;
            float x0 = vx - rad, x1 = vx + rad, y0 = vy - rad, y1 = vy + rad;
            SDL_SetRenderDrawColor(r, 0, 0, 0, 210);
            draw_thick_line(r, x0 - 1, y0 - 1, x0 + arm, y0 - 1);
            draw_thick_line(r, x0 - 1, y0 - 1, x0 - 1, y0 + arm);
            draw_thick_line(r, x1 + 1, y0 - 1, x1 - arm, y0 - 1);
            draw_thick_line(r, x1 + 1, y0 - 1, x1 + 1, y0 + arm);
            draw_thick_line(r, x0 - 1, y1 + 1, x0 + arm, y1 + 1);
            draw_thick_line(r, x0 - 1, y1 + 1, x0 - 1, y1 - arm);
            draw_thick_line(r, x1 + 1, y1 + 1, x1 - arm, y1 + 1);
            draw_thick_line(r, x1 + 1, y1 + 1, x1 + 1, y1 - arm);

            SDL_SetRenderDrawColor(r, br, bg, bb, 255);
            draw_thick_line(r, x0, y0, x0 + arm, y0);
            draw_thick_line(r, x0, y0, x0, y0 + arm);
            draw_thick_line(r, x1, y0, x1 - arm, y0);
            draw_thick_line(r, x1, y0, x1, y0 + arm);
            draw_thick_line(r, x0, y1, x0 + arm, y1);
            draw_thick_line(r, x0, y1, x0, y1 - arm);
            draw_thick_line(r, x1, y1, x1 - arm, y1);
            draw_thick_line(r, x1, y1, x1, y1 - arm);

            /* Bouncing chevron above reticle */
            float cy_tip = y0 - 5.0f + bounce;
            SDL_SetRenderDrawColor(r, 0, 0, 0, 220);
            draw_thick_line(r, vx - 6.0f, cy_tip - 5.0f, vx, cy_tip + 1.0f);
            draw_thick_line(r, vx + 6.0f, cy_tip - 5.0f, vx, cy_tip + 1.0f);
            SDL_SetRenderDrawColor(r, 255, 70, 45, 255);
            draw_thick_line(r, vx - 5.0f, cy_tip - 5.0f, vx, cy_tip);
            draw_thick_line(r, vx + 5.0f, cy_tip - 5.0f, vx, cy_tip);

            float py_lbl = y1 + 11.0f;
            int stack_above = 0;
            if (py_lbl > (float)h - (elev_dir ? 28.0f : 12.0f)) {
                py_lbl = y0 - 18.0f;
                stack_above = 1;
            }
            if (has_wi && wi.tag[0]) {
                float dw = (float)((int)strlen(dbuf) * 8 + 10);
                float tw = (float)((int)strlen(wi.tag) * 8 + 10);
                float tot = dw + 4.0f + tw;
                float rx0 = vx - tot * 0.5f;
                if (rx0 < 4.0f) rx0 = 4.0f;
                if (rx0 + tot > (float)w - 4.0f) rx0 = (float)w - 4.0f - tot;
                draw_pill(r, rx0 + dw * 0.5f, py_lbl, dbuf, br, bg, bb, 255);
                draw_pill(r, rx0 + dw + 4.0f + tw * 0.5f, py_lbl, wi.tag,
                          wi.tag_rgb[0], wi.tag_rgb[1], wi.tag_rgb[2], 255);
            } else {
                draw_pill(r, vx, py_lbl, dbuf, br, bg, bb, 255);
            }
            if (elev_dir != 0) {
                float ey_lbl = stack_above ? (py_lbl - 16.0f) : (py_lbl + 16.0f);
                draw_elev_pill(r, vx, ey_lbl, elev_dir, 255);
            }
        } else {
            /* Off-screen edge-clamped directional beacon chevron + distance/action/elevation pills */
            float cx = (float)w * 0.5f, cy = (float)h * 0.5f;
            float dx = vx - cx, dy = vy - cy;
            float len = hypotf(dx, dy);
            if (len < 1e-3f) continue;
            float ux = dx / len, uy = dy / len;
            float mx = (float)w * 0.5f - 28.0f, my = (float)h * 0.5f - 24.0f;
            float tx = fabsf(ux) > 1e-4f ? mx / fabsf(ux) : 1e9f;
            float ty = fabsf(uy) > 1e-4f ? my / fabsf(uy) : 1e9f;
            float t = tx < ty ? tx : ty;
            float ex = cx + ux * t, ey = cy + uy * t;

            /* Keep clear of bottom-left circular radar and bottom-right Tactical HUD */
            if (radar_r > 0.0f && ex < radar_excl_x && ey > radar_excl_y) {
                ey = radar_excl_y;
            }
            if (joyride_cfg.combat_hud && ex > (float)w - 230.0f && ey > (float)h - 62.0f) {
                ey = (float)h - 62.0f;
            }
            float tip_x = ex + ux * (9.0f + pulse * 3.0f);
            float tip_y = ey + uy * (9.0f + pulse * 3.0f);
            float px_perp = -uy, py_perp = ux;
            float w1x = ex - ux * 3.5f + px_perp * 6.5f, w1y = ey - uy * 3.5f + py_perp * 6.5f;
            float w2x = ex - ux * 3.5f - px_perp * 6.5f, w2y = ey - uy * 3.5f - py_perp * 6.5f;

            /* Solid filled gold/amber arrowhead with dark outline */
            SDL_Vertex verts[3] = {
                { { tip_x, tip_y }, { br / 255.0f, bg / 255.0f, bb / 255.0f, 1.0f }, { 0, 0 } },
                { { w1x,   w1y   }, { 1.0f, 0.55f, 0.08f, 1.0f },                    { 0, 0 } },
                { { w2x,   w2y   }, { 1.0f, 0.55f, 0.08f, 1.0f },                    { 0, 0 } },
            };
            SDL_RenderGeometry(r, NULL, verts, 3, NULL, 0);
            SDL_SetRenderDrawColor(r, 0, 0, 0, 235);
            SDL_RenderLine(r, w1x, w1y, tip_x, tip_y);
            SDL_RenderLine(r, w2x, w2y, tip_x, tip_y);
            SDL_RenderLine(r, w1x, w1y, w2x, w2y);

            char edge_txt[48];
            if (has_wi && wi.tag[0]) snprintf(edge_txt, sizeof edge_txt, "%s %s", dbuf, wi.tag);
            else snprintf(edge_txt, sizeof edge_txt, "%s", dbuf);

            float pill_w = (float)((int)strlen(edge_txt) * 8 + 10);
            float pill_h = 14.0f;
            float inset = pill_w * 0.5f * fabsf(ux) + pill_h * 0.5f * fabsf(uy) + 9.0f;
            float lx = ex - ux * inset, ly = ey - uy * inset;
            if (lx < pill_w * 0.5f + 4.0f) lx = pill_w * 0.5f + 4.0f;
            if (lx > (float)w - pill_w * 0.5f - 4.0f) lx = (float)w - pill_w * 0.5f - 4.0f;
            if (ly < pill_h * 0.5f + 4.0f) ly = pill_h * 0.5f + 4.0f;
            if (ly > (float)h - pill_h * 0.5f - 4.0f) ly = (float)h - pill_h * 0.5f - 4.0f;
            uint8_t ebr = (has_wi && wi.tag[0]) ? wi.tag_rgb[0] : br;
            uint8_t ebg = (has_wi && wi.tag[0]) ? wi.tag_rgb[1] : bg;
            uint8_t ebb = (has_wi && wi.tag[0]) ? wi.tag_rgb[2] : bb;
            draw_pill(r, lx, ly, edge_txt, ebr, ebg, ebb, 245);
            if (elev_dir != 0) {
                float ely = (ly < (float)h * 0.5f) ? (ly + 16.0f) : (ly - 16.0f);
                draw_elev_pill(r, lx, ely, elev_dir, 245);
            }
        }
    }
}

static void format_money_compact(int32_t v, char *out, size_t n) {
    if (v >= 1000000) {
        int tenths = (int)(((int64_t)v + 50000) / 100000);
        if (tenths % 10 == 0) snprintf(out, n, "$%dM", tenths / 10);
        else snprintf(out, n, "$%d.%dM", tenths / 10, tenths % 10);
    } else if (v >= 1000) {
        snprintf(out, n, "$%dK", (int)((v + 500) / 1000));
    } else {
        snprintf(out, n, "$%d", (int)v);
    }
}

static void draw_chapter_goal_hud(SDL_Renderer *r, int w, int h) {
    (void)h;
    if (joyride_game != 1 || joyride_net_driveby() >= 0 || joyride_pager_open()) return;
    if (!joyride_cfg.guidance && !joyride_cfg.combat_hud) return;
    int32_t score = 0, goal = 0;
    int mleft = 0, mtot = 0;
    if (!joyride_savegame_chapter_progress(&score, &goal, &mleft, &mtot) || goal <= 0) return;

    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    uint32_t heads = gta1_wanted_heads(rec);
    float by = (heads > 0u && joyride_cfg.takedowns) ? 56.0f : 34.0f;

    float frac = (float)score / (float)goal;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    int pct = score >= goal ? 100 : (int)((int64_t)score * 100 / goal);
    int met = (score >= goal);

    char lbl[64];
    if (met) {
        char gs[16];
        format_money_compact(goal, gs, sizeof gs);
        snprintf(lbl, sizeof lbl, "GOAL %s MET - EXIT OPEN!", gs);
    } else {
        char ss[16], gs[16];
        format_money_compact(score, ss, sizeof ss);
        format_money_compact(goal, gs, sizeof gs);
        if (mtot > 0) snprintf(lbl, sizeof lbl, "GOAL %s/%s %d%% J:%d", ss, gs, pct, mleft);
        else snprintf(lbl, sizeof lbl, "GOAL %s/%s (%d%%)", ss, gs, pct);
    }
    float pw = (float)((int)strlen(lbl) * 8 + 14);
    if (pw < 146.0f) pw = 146.0f;
    if (pw > (float)w * 0.45f) pw = (float)w * 0.45f;
    float ph = 20.0f;
    SDL_FRect box = { (float)w - pw - 8.0f, by, pw, ph };
    SDL_SetRenderDrawColor(r, 12, met ? 28 : 14, met ? 16 : 22, 220);
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, met ? 65 : 235, met ? 235 : 195, met ? 120 : 50, 235);
    SDL_RenderRect(r, &box);

    /* Sleek bottom progress fill track */
    SDL_FRect track = { box.x + 5.0f, box.y + ph - 5.0f, pw - 10.0f, 3.0f };
    SDL_SetRenderDrawColor(r, 38, 44, 58, 220);
    SDL_RenderFillRect(r, &track);
    if (frac > 0.0f) {
        SDL_FRect fill = { track.x, track.y, track.w * frac, track.h };
        if (met) SDL_SetRenderDrawColor(r, 65, 240, 125, 255);
        else SDL_SetRenderDrawColor(r, 245, 200, 48, 255);
        SDL_RenderFillRect(r, &fill);
    }
    SDL_SetRenderDrawColor(r, met ? 155 : 240, met ? 255 : 242, met ? 185 : 248, 255);
    SDL_RenderDebugText(r, box.x + 7.0f, box.y + 4.0f, lbl);
}

static void draw_takedown_hud(SDL_Renderer *r, int w, int h) {
    (void)h;
    if (joyride_game != 1 || joyride_net_driveby() >= 0) return;
    uint64_t now = SDL_GetTicks();
    if (joyride_cfg.takedowns) {
        uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
        uint32_t heads = gta1_wanted_heads(rec);
        if (heads > 0u) {
            int need = heads >= 3u ? 2 : 1;
            int done = g_td_pips > need ? need : g_td_pips;
            int rem_active = need - done;
            float icon_w = 18.0f, gap = 5.0f;
            float icons_tot = (float)need * icon_w + (float)(need - 1) * gap;
            float pw = icons_tot + 82.0f;
            float ph = 18.0f;
            SDL_FRect box = { (float)w - pw - 8.0f, 34.0f, pw, ph };
            SDL_SetRenderDrawColor(r, 12, 14, 22, 222);
            SDL_RenderFillRect(r, &box);
            int phase = (int)((now / 140u) & 1u);
            SDL_SetRenderDrawColor(r, phase ? 235 : 55, 70, phase ? 55 : 245, 240);
            SDL_RenderRect(r, &box);
            SDL_SetRenderDrawColor(r, 235, 210, 85, 255);
            SDL_RenderDebugText(r, box.x + 6.0f, box.y + 5.0f, "TAKEDOWN");
            float ix0 = box.x + 76.0f;
            for (int k = 0; k < need; k++) {
                float ix = ix0 + (float)k * (icon_w + gap);
                float iy = box.y + 4.0f;
                /* Active boxes count down from right to left as takedowns land */
                int wrecked = k >= rem_active;
                SDL_FRect body = { ix, iy, icon_w, 10.0f };
                if (wrecked) {
                    SDL_SetRenderDrawColor(r, 42, 34, 26, 210);
                    SDL_RenderFillRect(r, &body);
                    SDL_SetRenderDrawColor(r, 145, 115, 45, 210);
                    SDL_RenderRect(r, &body);
                    SDL_SetRenderDrawColor(r, 235, 95, 55, 245);
                    SDL_RenderLine(r, ix + 2, iy + 2, ix + icon_w - 2, iy + 8);
                    SDL_RenderLine(r, ix + icon_w - 2, iy + 2, ix + 2, iy + 8);
                } else {
                    SDL_SetRenderDrawColor(r, 36, 42, 58, 255);
                    SDL_RenderFillRect(r, &body);
                    SDL_SetRenderDrawColor(r, 220, 230, 245, 255);
                    SDL_RenderRect(r, &body);
                    SDL_FRect roof_l = { ix + 3.0f, iy + 3.0f, 5.0f, 4.0f };
                    SDL_FRect roof_r = { ix + 10.0f, iy + 3.0f, 5.0f, 4.0f };
                    SDL_SetRenderDrawColor(r, phase ? 255 : 30, 45, phase ? 45 : 255, 255);
                    SDL_RenderFillRect(r, &roof_l);
                    SDL_SetRenderDrawColor(r, phase ? 30 : 255, 45, phase ? 255 : 45, 255);
                    SDL_RenderFillRect(r, &roof_r);
                }
            }
        }
    }
    if (g_td_banner[0] && now < g_td_banner_until_ms) {
        uint64_t left = g_td_banner_until_ms - now;
        uint8_t a = left < 400u ? (uint8_t)(left * 255u / 400u) : 255u;
        float pw = (float)((int)strlen(g_td_banner) * 8 + 22);
        float tdy = joyride_retry_prompt_active() ? 68.0f : 38.0f;
        SDL_FRect bx = { ((float)w - pw) * 0.5f, tdy, pw, 20.0f };
        SDL_SetRenderDrawColor(r, 26, 10, 12, (Uint8)((232u * a) / 255u));
        SDL_RenderFillRect(r, &bx);
        SDL_SetRenderDrawColor(r, 255, 205, 45, a);
        SDL_RenderRect(r, &bx);
        SDL_SetRenderDrawColor(r, 255, 245, 175, a);
        SDL_RenderDebugText(r, bx.x + 11.0f, bx.y + 6.0f, g_td_banner);
    }
}

static void draw_threat_cues(SDL_Renderer *r, int w, int h) {
    if (!joyride_cfg.audio_cues || joyride_game != 1) return;
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(rec + 0xA4u) == 2u;
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    float px = 0.0f, py = 0.0f;
    if (on_foot) {
        uint32_t ped = 0x7284E0u + pid * 256u;
        px = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        py = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
    } else {
        uint32_t car = 0x4BE248u + pid * 688u;
        px = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
        py = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
    }
    uint32_t heads = gta1_wanted_heads(rec);
    uint64_t now = SDL_GetTicks();
    int strobe = (int)((now / 110u) & 1u);
    float cx = (float)w * 0.5f, cy = (float)h * 0.5f;
    float mx = cx - 10.0f, my = cy - 10.0f;

    /* 1. Approaching off-screen police cruisers (red/blue siren arcs at screen border) */
    int drawn_cops = 0;
    for (uint32_t i = 0; i < TD_NCARS && drawn_cops < 4; i++) {
        if (!on_foot && i == pid) continue;
        uint32_t c = 0x4BE248u + i * 688u;
        if (MEM16(c + 0xEEu) != 1u) continue;
        if ((int16_t)MEM16(c + 8u) == -1 || (int16_t)MEM16(c + 0xFCu) >= 100) continue;
        float tx = (float)(int32_t)MEM32(c + 0x48u) / 65536.0f;
        float ty = (float)(int32_t)MEM32(c + 0x5Cu) / 65536.0f;
        float dist = hypotf(tx - px, ty - py);
        if (dist < 48.0f || dist > (heads > 0u ? 860.0f : 520.0f)) continue;
        float vx, vy;
        if (!project_world(tx, ty, 0.0f, w, h, &vx, &vy)) continue;
        if (vx >= 10.0f && vx <= (float)w - 10.0f && vy >= 10.0f && vy <= (float)h - 10.0f) continue;
        float dx = vx - cx, dy = vy - cy, len = hypotf(dx, dy);
        if (len < 1e-3f) continue;
        float ux = dx / len, uy = dy / len;
        float t = fminf(fabsf(ux) > 1e-4f ? mx / fabsf(ux) : 1e9f, fabsf(uy) > 1e-4f ? my / fabsf(uy) : 1e9f);
        float ex = cx + ux * t, ey = cy + uy * t;
        float perpx = -uy, perpy = ux;
        float prox = 1.0f - dist / (heads > 0u ? 860.0f : 520.0f);
        if (prox < 0.25f) prox = 0.25f;
        uint8_t a = (uint8_t)(prox * 235.0f);
        float half_bar = 10.0f + prox * 7.0f;
        SDL_SetRenderDrawColor(r, strobe ? 255 : 40, 55, strobe ? 45 : 255, a);
        draw_thick_line(r, ex - perpx * half_bar, ey - perpy * half_bar, ex, ey);
        SDL_SetRenderDrawColor(r, strobe ? 40 : 255, 55, strobe ? 255 : 45, a);
        draw_thick_line(r, ex, ey, ex + perpx * half_bar, ey + perpy * half_bar);
        drawn_cops++;
    }

    /* 2. Off-screen active gunfire indicators (sharp crimson/amber edge chevrons) */
    int drawn_shots = 0;
    for (uint32_t id = 0; id < 200u && drawn_shots < 4; id++) {
        if (on_foot && id == pid) continue;
        uint32_t ped = 0x7284E0u + id * 256u;
        if (MEM8(ped + 0x1Cu) != 1u || MEM8(ped + 0x49u) == 0u) continue;
        uint32_t pst = MEM32(ped + 0x70u);
        if (pst == 0xCu || pst == 0x17u) continue;
        if (MEM32(ped + 0x60u) == 0u) continue;
        if (MEM8(ped + 0x46u) == 0u && MEM16(ped + 0x64u) == 0u) continue;
        float tx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        float ty = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        float dist = hypotf(tx - px, ty - py);
        if (dist < 40.0f || dist > 680.0f) continue;
        float vx, vy;
        if (!project_world(tx, ty, 0.0f, w, h, &vx, &vy)) continue;
        if (vx >= 10.0f && vx <= (float)w - 10.0f && vy >= 10.0f && vy <= (float)h - 10.0f) continue;
        float dx = vx - cx, dy = vy - cy, len = hypotf(dx, dy);
        if (len < 1e-3f) continue;
        float ux = dx / len, uy = dy / len;
        float t = fminf(fabsf(ux) > 1e-4f ? (mx - 6.0f) / fabsf(ux) : 1e9f, fabsf(uy) > 1e-4f ? (my - 6.0f) / fabsf(uy) : 1e9f);
        float ex = cx + ux * t, ey = cy + uy * t;
        float perpx = -uy, perpy = ux;
        SDL_Vertex tri[3] = {
            { { ex + ux * 7.0f, ey + uy * 7.0f }, { 1.0f, 0.20f, 0.14f, 0.92f }, { 0, 0 } },
            { { ex - ux * 4.0f + perpx * 5.0f, ey - uy * 4.0f + perpy * 5.0f }, { 1.0f, 0.65f, 0.15f, 0.92f }, { 0, 0 } },
            { { ex - ux * 4.0f - perpx * 5.0f, ey - uy * 4.0f - perpy * 5.0f }, { 1.0f, 0.65f, 0.15f, 0.92f }, { 0, 0 } },
        };
        SDL_RenderGeometry(r, NULL, tri, 3, NULL, 0);
        drawn_shots++;
    }

    /* 3. Oncoming Train / Subway / Tram Rail Hazard Warnings (0x7514A8 + i * 1480) */
    if (MEM8(0x75377Au) != 0u) {
        int pz = on_foot ? ((int32_t)MEM32(0x7284E0u + pid * 256u + 0x98u) >> 16)
                         : ((int32_t)MEM32(0x4BE248u + pid * 688u + 0x258u) >> 16);
        uint32_t n_lines = MEM8(0x75377Bu);
        if (n_lines > 20u) n_lines = 20u;
        int drawn_trains = 0;
        for (uint32_t i = 0; i < n_lines && drawn_trains < 2; i++) {
            uint32_t line = 0x7514A8u + i * 1480u;
            uint8_t kind = MEM8(line + 0x00u);   /* 1 = train/subway, 2 = tram */
            uint8_t st   = MEM8(line + 0x02u);   /* 2 = stopped at station, 0xD = inactive */
            uint8_t spd  = MEM8(line + 0x22u);
            if ((kind != 1u && kind != 2u) || st == 2u || st == 0x0Du || spd <= 3u) continue;
            float best_d = 1e9f, best_tx = 0.0f, best_ty = 0.0f;
            int found_carr = 0;
            uint32_t n_carr = (kind == 1u) ? 4u : 1u;
            for (uint32_t c = 0; c < n_carr; c++) {
                float tx = 0.0f, ty = 0.0f;
                int tz = 0;
                uint32_t tang = 0;
                if (kind == 2u) {
                    tx = (float)(int32_t)MEM32(line + 0x24u) / 65536.0f;
                    ty = (float)(int32_t)MEM32(line + 0x28u) / 65536.0f;
                    tz = (int32_t)MEM32(line + 0x2Cu) >> 16;
                    tang = MEM16(line + 0x3Cu) & 0x3FFu;
                    if (tx < 1.0f && ty < 1.0f) {
                        uint32_t carr = line + 0x100u;
                        if (MEM8(carr + 0x5Du) != 0x0Eu) continue;
                        tx = (float)(int32_t)MEM32(carr + 0x00u) / 65536.0f;
                        ty = (float)(int32_t)MEM32(carr + 0x04u) / 65536.0f;
                        tz = (int32_t)MEM32(carr + 0x08u) >> 16;
                        tang = MEM16(carr + 0x18u) & 0x3FFu;
                    }
                } else {
                    uint32_t carr = line + 0x100u + c * 360u;
                    if (MEM8(carr + 0x5Du) != 0x0Eu) continue;
                    tx = (float)(int32_t)MEM32(carr + 0x00u) / 65536.0f;
                    ty = (float)(int32_t)MEM32(carr + 0x04u) / 65536.0f;
                    tz = (int32_t)MEM32(carr + 0x08u) >> 16;
                    tang = MEM16(carr + 0x18u) & 0x3FFu;
                }
                if (tx < 1.0f || ty < 1.0f || tx > 16384.0f || ty > 16384.0f) continue;
                if (abs(tz - pz) > 112) continue; /* different elevation level (underground vs street) */
                float d = hypotf(tx - px, ty - py);
                if (d > 900.0f) continue;
                if (d >= 260.0f) {
                    /* Only warn at medium-long range if train heading approaches player */
                    float rad = (float)tang * (6.2831853f / 1024.0f);
                    float fx = sinf(rad), fy = cosf(rad);
                    float to_x = (px - tx) / d, to_y = (py - ty) / d;
                    if (fx * to_x + fy * to_y < 0.15f) continue;
                }
                if (d < best_d) {
                    best_d = d;
                    best_tx = tx;
                    best_ty = ty;
                    found_carr = 1;
                }
            }
            if (!found_carr) continue;
            float vx, vy;
            if (!project_world(best_tx, best_ty, 0.0f, w, h, &vx, &vy)) continue;
            float dx = vx - cx, dy = vy - cy, len = hypotf(dx, dy);
            float ux = len > 1e-3f ? dx / len : 0.0f;
            float uy = len > 1e-3f ? dy / len : -1.0f;
            int on_scr = (vx >= 28.0f && vx <= (float)w - 28.0f && vy >= 28.0f && vy <= (float)h - 28.0f);
            float ex, ey;
            if (on_scr) {
                ex = vx;
                ey = vy - 18.0f;
                if (ey < 18.0f) ey = vy + 18.0f;
            } else {
                float t = fminf(fabsf(ux) > 1e-4f ? (mx - 34.0f) / fabsf(ux) : 1e9f,
                                fabsf(uy) > 1e-4f ? (my - 14.0f) / fabsf(uy) : 1e9f);
                ex = cx + ux * t;
                ey = cy + uy * t;
            }
            const char *tag = (kind == 2u) ? "! TRAM !" : "! TRAIN !";
            uint8_t cr = 255, cg = strobe ? 65 : 200, cb = strobe ? 35 : 25;
            draw_pill(r, ex, ey, tag, cr, cg, cb, 248);
            drawn_trains++;
        }
    }
}

static const char *gta1_weapon_name(uint32_t w) {
    switch (w) {
    case 1: return "PISTOL";
    case 2: return "UZI SMG";
    case 3: return "ROCKET";
    case 4: return "FLAMER";
    case 5: return "FIREBOMB";
    default: return "FISTS";
    }
}

static const char *gta2_weapon_name(int s) {
    switch (s) {
    case 0: return "PISTOL";
    case 1: return "SMG";
    case 2: return "ROCKET";
    case 3: return "ELECTRO";
    case 4: return "MOLOTOV";
    case 5: return "GRENADE";
    case 6: return "SHOTGUN";
    case 7: return "FLAMER";
    case 8: return "SILENCED";
    case 9: return "DUAL PIST";
    default: return "WEAPON";
    }
}

static void draw_pixel_heart(SDL_Renderer *r, float x, float y, int state, int flash) {
    /* 9x8 crisp pixel-art heart: state 0=empty, 1=half, 2=full */
    static const uint16_t k_mask[8] = {
        0x0C6u, /* .##...##. */
        0x1FFu, /* ######### */
        0x1FFu, /* ######### */
        0x1FFu, /* ######### */
        0x0FEu, /* .#######. */
        0x07Cu, /* ..#####.. */
        0x038u, /* ...###... */
        0x010u, /* ....#.... */
    };
    for (int row = 0; row < 8; row++) {
        uint16_t bits = k_mask[row];
        for (int col = 0; col < 9; col++) {
            if (!((bits >> (8 - col)) & 1u)) continue;
            int filled = (state >= 2) || (state == 1 && col <= 4);
            if (filled) {
                if (flash) SDL_SetRenderDrawColor(r, 255, 245, 190, 255);
                else if (row == 1 && (col == 2 || col == 6)) SDL_SetRenderDrawColor(r, 255, 180, 190, 255);
                else SDL_SetRenderDrawColor(r, 238, 42, 64, 252);
            } else {
                SDL_SetRenderDrawColor(r, 46, 36, 48, 215);
            }
            SDL_FRect px = { x + (float)col, y + (float)row, 1.0f, 1.0f };
            SDL_RenderFillRect(r, &px);
        }
    }
}

static void draw_combat_hud(SDL_Renderer *r, int w, int h) {
    if (!joyride_cfg.combat_hud) return;
    uint64_t now = SDL_GetTicks();

    /* 1. Target Lock-On High-Contrast Diamond Reticle */
    if (now < g_lock_until_ms) {
        float lx, ly;
        if (project_world(g_lock_wx, g_lock_wy, 0.0f, w, h, &lx, &ly) &&
            lx >= 8.0f && lx <= (float)w - 8.0f && ly >= 8.0f && ly <= (float)h - 8.0f) {
            float rad = 10.5f + 1.5f * sinf((float)now * 0.014f);
            SDL_SetRenderDrawColor(r, 0, 0, 0, 225);
            draw_thick_line(r, lx, ly - rad - 1, lx + rad + 1, ly);
            draw_thick_line(r, lx + rad + 1, ly, lx, ly + rad + 1);
            draw_thick_line(r, lx, ly + rad + 1, lx - rad - 1, ly);
            draw_thick_line(r, lx - rad - 1, ly, lx, ly - rad - 1);
            if (g_lock_tier >= 3) SDL_SetRenderDrawColor(r, 255, 215, 45, 250);
            else SDL_SetRenderDrawColor(r, 255, 52, 48, 250);
            draw_thick_line(r, lx, ly - rad, lx + rad, ly);
            draw_thick_line(r, lx + rad, ly, lx, ly + rad);
            draw_thick_line(r, lx, ly + rad, lx - rad, ly);
            draw_thick_line(r, lx - rad, ly, lx, ly - rad);
        }
    }

    if (joyride_game == 2) {
        uint32_t game = MEM32(0x5EB4FCu);
        uint32_t pl_slot = valid_guest_ptr(game) ? MEM32(game + 0x38u) : 0;
        uint32_t me = joyride_gta2_player();
        if (valid_guest_ptr(pl_slot) && valid_guest_ptr(me)) {
            int16_t slot = (int16_t)MEM16(pl_slot + 0x788u);
            uint32_t wep = (slot >= 0 && slot < 28) ? MEM32(pl_slot + 0x718u + (uint32_t)slot * 4u) : 0;
            uint16_t ammo = valid_guest_ptr(wep) ? (uint16_t)(MEM16(wep) / 10u) : 0;
            int16_t hp = (int16_t)MEM16(me + 0x216u);
            uint32_t ped = MEM32(me + 0x168u);
            uint32_t spr = valid_guest_ptr(ped) ? MEM32(ped + 0x80u) : 0;
            int on_foot = valid_guest_ptr(spr) && MEM32(spr + 8u) == ped;
            if (on_foot && slot >= 0 && ammo > 0) {
                float px = (float)(int32_t)MEM32(spr + 0x14u) / 16384.0f;
                float py = (float)(int32_t)MEM32(spr + 0x18u) / 16384.0f;
                int bz = (int32_t)MEM32(spr + 0x1Cu) >> 14;
                float ang = (float)(MEM16(spr) % 1440u) * (6.2831853f / 1440.0f);
                float dx = sinf(ang), dy = cosf(ang);
                float max_r = (slot == 7) ? 2.4f : (slot == 2 ? 6.2f : 4.6f);
                float hit = max_r;
                for (float t = 0.45f; t <= max_r; t += 0.25f) {
                    if (joyride_map_is_solid_wall((int)(px + dx * t), (int)(py + dy * t), bz)) { hit = t; break; }
                }
                float sx0, sy0, sx1, sy1;
                if (project_world(px + dx * 0.25f, py + dy * 0.25f, 0.0f, w, h, &sx0, &sy0) &&
                    project_world(px + dx * hit, py + dy * hit, 0.0f, w, h, &sx1, &sy1)) {
                    SDL_SetRenderDrawColor(r, 255, 65, 55, 130);
                    SDL_RenderLine(r, sx0, sy0, sx1, sy1);
                    if (slot == 2 || slot == 4 || slot == 5) {
                        int danger = hit < 1.8f;
                        SDL_SetRenderDrawColor(r, danger ? 255 : 255, danger ? 40 : 185, danger ? 40 : 50, danger ? 235 : 175);
                        float ex = px + dx * hit, ey = py + dy * hit;
                        for (int k = 0; k < 12; k++) {
                            float a0 = (float)k * (6.2831853f / 12.0f), a1 = (float)(k + 1) * (6.2831853f / 12.0f);
                            float rx0, ry0, rx1, ry1;
                            if (project_world(ex + cosf(a0) * 1.25f, ey + sinf(a0) * 1.25f, 0.0f, w, h, &rx0, &ry0) &&
                                project_world(ex + cosf(a1) * 1.25f, ey + sinf(a1) * 1.25f, 0.0f, w, h, &rx1, &ry1))
                                SDL_RenderLine(r, rx0, ry0, rx1, ry1);
                        }
                    }
                }
            }
            char line[64];
            if (slot >= 0 && ammo > 0) snprintf(line, sizeof line, "%s:%u  HP:%d", gta2_weapon_name(slot), ammo, hp < 0 ? 0 : hp);
            else snprintf(line, sizeof line, "UNARMED  HP:%d", hp < 0 ? 0 : hp);
            float pw = (float)((int)strlen(line) * 8 + 14);
            SDL_FRect box = { (float)w - pw - 8.0f, (float)h - 24.0f, pw, 17.0f };
            SDL_SetRenderDrawColor(r, 12, 14, 22, 215);
            SDL_RenderFillRect(r, &box);
            SDL_SetRenderDrawColor(r, 235, 195, 45, 225);
            SDL_RenderRect(r, &box);
            SDL_SetRenderDrawColor(r, 248, 248, 250, 255);
            SDL_RenderDebugText(r, box.x + 7.0f, box.y + 5.0f, line);
        }
        return;
    }

    /* GTA 1 / London: Laser Sight + Rocket / Firebomb Arc + Ammo/Hearts/Armor HUD Pill */
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(rec + 0xA4u) == 2u;
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    uint8_t ammo = 0u;
    uint32_t wpn = joyride_gta1_active_weapon(-1, &ammo);
    uint16_t armor = joyride_gta1_real_armor(-1);
    if (armor > 3u) armor = 3u;

    int is_tank = 0;
    float ox = 0.0f, oy = 0.0f, aim_ang = 0.0f;
    int oz = 255;
    if (on_foot && wpn >= 1u && ammo > 0u) {
        uint32_t ped = 0x7284E0u + pid * 256u;
        ox = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        oy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        oz = (int32_t)MEM32(ped + 0x98u) >> 16;
        aim_ang = (float)(MEM16(ped + 0xA8u) & 0x3FFu) * (6.2831853f / 1024.0f);
    } else if (!on_foot) {
        uint32_t car = 0x4BE248u + pid * 688u;
        if (MEM16(car + 0x22u) == 0x25u) {
            is_tank = 1;
            ox = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
            oy = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
            oz = (int32_t)MEM32(car + 0x258u) >> 16;
            uint32_t th = (MEM16(car + 0x268u) + MEM16(car + 0xF0u)) & 0x3FFu;
            aim_ang = (float)th * (6.2831853f / 1024.0f);
        }
    }

    int is_v3d = joyride_view3d_active();
    int is_fps = is_v3d && (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST);
    if (is_v3d && (on_foot || is_tank)) {
        float cx = (float)w * 0.5f, cy = (float)h * 0.5f;
        float gap = 3.5f, arm = 7.5f;
        int locked = (now < g_lock_until_ms);
        SDL_SetRenderDrawColor(r, 0, 0, 0, 210);
        draw_thick_line(r, cx - arm - 1.0f, cy, cx - gap + 1.0f, cy);
        draw_thick_line(r, cx + gap - 1.0f, cy, cx + arm + 1.0f, cy);
        draw_thick_line(r, cx, cy - arm - 1.0f, cx, cy - gap + 1.0f);
        draw_thick_line(r, cx, cy + gap - 1.0f, cx, cy + arm + 1.0f);
        if (locked) SDL_SetRenderDrawColor(r, 255, 65, 55, 250);
        else if (wpn == 3u || is_tank) SDL_SetRenderDrawColor(r, 255, 195, 55, 240);
        else SDL_SetRenderDrawColor(r, 245, 250, 255, 235);
        SDL_RenderLine(r, cx - arm, cy, cx - gap, cy);
        SDL_RenderLine(r, cx + gap, cy, cx + arm, cy);
        SDL_RenderLine(r, cx, cy - arm, cx, cy - gap);
        SDL_RenderLine(r, cx, cy + gap, cx, cy + arm);
        SDL_FRect dot = { cx - 1.0f, cy - 1.0f, 2.0f, 2.0f };
        SDL_RenderFillRect(r, &dot);
    }

    if ((on_foot && wpn >= 1u && ammo > 0u) || is_tank) {
        float dx = sinf(aim_ang), dy = cosf(aim_ang);
        if (on_foot && wpn == JOYRIDE_WPN_FIREBOMB && !is_tank) {
            int too_close = 0;
            float hit = joyride_gta1_firebomb_target(ox, oy, oz, aim_ang, &too_close);
            int flash = (int)((now / 120u) & 1u);
            /* Parabolic amber-orange dotted lob arc */
            const int segs = 12;
            for (int k = 0; k < segs; k++) {
                float u0 = (float)k / (float)segs;
                float u1 = (float)(k + 0.55f) / (float)segs;
                if (u1 > 1.0f) u1 = 1.0f;
                float sx0, sy0, sx1, sy1;
                if (project_world(ox + dx * (12.0f + (hit - 12.0f) * u0), oy + dy * (12.0f + (hit - 12.0f) * u0), 0.0f, w, h, &sx0, &sy0) &&
                    project_world(ox + dx * (12.0f + (hit - 12.0f) * u1), oy + dy * (12.0f + (hit - 12.0f) * u1), 0.0f, w, h, &sx1, &sy1)) {
                    sy0 -= sinf(3.14159265f * u0) * 16.0f;
                    sy1 -= sinf(3.14159265f * u1) * 16.0f;
                    SDL_SetRenderDrawColor(r, 255, 165, 35, 210);
                    draw_thick_line(r, sx0, sy0, sx1, sy1);
                }
            }
            float hx, hy;
            float ex = ox + dx * hit, ey = oy + dy * hit;
            if (project_world(ex, ey, 0.0f, w, h, &hx, &hy)) {
                float br = 64.0f;
                SDL_SetRenderDrawColor(r, 255, too_close ? (flash ? 30 : 95) : 130, too_close ? 30 : 25, too_close ? 245 : 210);
                for (int k = 0; k < 16; k++) {
                    float a0 = (float)k * (6.2831853f / 16.0f), a1 = (float)(k + 1) * (6.2831853f / 16.0f);
                    float rx0, ry0, rx1, ry1;
                    if (project_world(ex + cosf(a0) * br, ey + sinf(a0) * br, 0.0f, w, h, &rx0, &ry0) &&
                        project_world(ex + cosf(a1) * br, ey + sinf(a1) * br, 0.0f, w, h, &rx1, &ry1))
                        draw_thick_line(r, rx0, ry0, rx1, ry1);
                }
                if (too_close) draw_pill(r, hx, hy - 14.0f, "TOO CLOSE!", 255, 60, 35, 245);
            }
        } else {
        float max_r = is_tank ? 410.0f : (wpn == 3u ? 370.0f : wpn == 4u ? 145.0f : wpn == 2u ? 320.0f : 260.0f);
        float hit = max_r;
        /* Raycast against .CMP solid walls + locked target distance */
        for (float t = 22.0f; t <= max_r; t += 16.0f) {
            if (joyride_map_is_solid_wall((int)((ox + dx * t) / 64.0f), (int)((oy + dy * t) / 64.0f), oz)) {
                hit = t;
                break;
            }
        }
        if (now < g_lock_until_ms) {
            float ld = hypotf(g_lock_wx - ox, g_lock_wy - oy);
            if (ld > 16.0f && ld < hit) hit = ld;
        }
        /* Dotted Hotline-Miami laser sight + crisp reticle (omitted in 1st-person where crosshair aims) */
        if (!is_fps) {
        for (float t = 18.0f; t < hit; t += 24.0f) {
            float t2 = t + 11.0f < hit ? t + 11.0f : hit;
            float sx0, sy0, sx1, sy1;
            if (project_world(ox + dx * t, oy + dy * t, 0.0f, w, h, &sx0, &sy0) &&
                project_world(ox + dx * t2, oy + dy * t2, 0.0f, w, h, &sx1, &sy1)) {
                uint8_t lr = (wpn == 4u) ? 255 : 255;
                uint8_t lg = (wpn == 4u) ? 145 : (wpn == 3u || is_tank ? 85 : 55);
                uint8_t lb = (wpn == 4u) ? 35 : 55;
                SDL_SetRenderDrawColor(r, lr, lg, lb, 165);
                SDL_RenderLine(r, sx0, sy0, sx1, sy1);
            }
        }
        }
        float hx, hy;
        if (project_world(ox + dx * hit, oy + dy * hit, 0.0f, w, h, &hx, &hy)) {
            if (wpn == 3u || is_tank) {
                /* Rocket / Tank Blast-Radius Ring + Danger Close Warning */
                int danger = hit < 108.0f;
                int flash = (int)((now / 120u) & 1u);
                float br = 82.0f;
                float ex = ox + dx * hit, ey = oy + dy * hit;
                SDL_SetRenderDrawColor(r, 255, danger ? (flash ? 30 : 95) : 175, danger ? 30 : 40, danger ? 245 : 180);
                for (int k = 0; k < 16; k++) {
                    float a0 = (float)k * (6.2831853f / 16.0f), a1 = (float)(k + 1) * (6.2831853f / 16.0f);
                    float rx0, ry0, rx1, ry1;
                    if (project_world(ex + cosf(a0) * br, ey + sinf(a0) * br, 0.0f, w, h, &rx0, &ry0) &&
                        project_world(ex + cosf(a1) * br, ey + sinf(a1) * br, 0.0f, w, h, &rx1, &ry1))
                        draw_thick_line(r, rx0, ry0, rx1, ry1);
                }
                if (danger && !is_tank) {
                    draw_pill(r, hx, hy - 14.0f, "DANGER!", 255, 50, 40, 245);
                }
            } else if (wpn == 4u) {
                /* Flamethrower range arc (+/-18 deg) */
                SDL_SetRenderDrawColor(r, 255, 135, 30, 175);
                for (int k = -3; k < 3; k++) {
                    float a0 = aim_ang + (float)k * 0.105f, a1 = aim_ang + (float)(k + 1) * 0.105f;
                    float rx0, ry0, rx1, ry1;
                    if (project_world(ox + sinf(a0) * hit, oy + cosf(a0) * hit, 0.0f, w, h, &rx0, &ry0) &&
                        project_world(ox + sinf(a1) * hit, oy + cosf(a1) * hit, 0.0f, w, h, &rx1, &ry1))
                        draw_thick_line(r, rx0, ry0, rx1, ry1);
                }
            } else {
                SDL_SetRenderDrawColor(r, 255, 75, 65, 220);
                SDL_RenderLine(r, hx - 4.0f, hy, hx + 4.0f, hy);
                SDL_RenderLine(r, hx, hy - 4.0f, hx, hy + 4.0f);
            }
        }
        }
    }

    /* Persistent Tactical Weapon / Ammo / Hearts / Armor Pill (Bottom-Right) */
    int show_hearts = (joyride_cfg.hearts && joyride_net_driveby() < 0);
    int h_flash = 0, h_burning = 0;
    int h_tenths = show_hearts ? joyride_gta1_hearts_tenth(-1, &h_flash, &h_burning) : 10;
    char wbuf[36];
    if (wpn == 0u) snprintf(wbuf, sizeof wbuf, "FISTS");
    else snprintf(wbuf, sizeof wbuf, "%s %02u", gta1_weapon_name(wpn), ammo);
    float text_w = (float)((int)strlen(wbuf) * 8);
    float hearts_w = show_hearts ? 58.0f : 0.0f;
    float armor_w = 34.0f;
    float pw = text_w + hearts_w + armor_w + 22.0f;
    float ph = 18.0f;
    float bx = (float)w - pw - 8.0f;
    float by = (float)h - ph - ((MEM8(0x784740u) != 0 || MEM8(0x77E7A4u) != 0) ? 28.0f : 8.0f);
    SDL_FRect box = { bx, by, pw, ph };
    SDL_SetRenderDrawColor(r, h_flash ? 58 : 12, 14, 22, 222);
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, h_flash ? 255 : (armor > 0u ? 75 : 235), h_flash ? 70 : (armor > 0u ? 205 : 195), h_flash ? 70 : (armor > 0u ? 255 : 45), 235);
    SDL_RenderRect(r, &box);
    SDL_SetRenderDrawColor(r, 248, 248, 250, 255);
    SDL_RenderDebugText(r, bx + 7.0f, by + 5.0f, wbuf);
    float cur_x = bx + text_w + 15.0f;
    if (show_hearts) {
        for (int k = 0; k < 5; k++) {
            int rem = h_tenths - k * 2;
            int st = rem >= 2 ? 2 : (rem == 1 ? 1 : 0);
            draw_pixel_heart(r, cur_x + (float)k * 11.0f, by + 5.0f, st, h_flash);
        }
        cur_x += hearts_w;
    }
    float ax0 = cur_x;
    for (int k = 0; k < 3; k++) {
        SDL_FRect pip = { ax0 + (float)k * 10.0f, by + 4.0f, 8.0f, 10.0f };
        if (k < (int)armor) {
            SDL_SetRenderDrawColor(r, 60, 200, 255, 245);
            SDL_RenderFillRect(r, &pip);
            SDL_SetRenderDrawColor(r, 210, 245, 255, 255);
            SDL_RenderRect(r, &pip);
        } else {
            SDL_SetRenderDrawColor(r, 42, 46, 58, 200);
            SDL_RenderFillRect(r, &pip);
            SDL_SetRenderDrawColor(r, 120, 70, 70, 210);
            SDL_RenderRect(r, &pip);
        }
    }
    if (show_hearts && h_burning && on_foot) {
        int bflash = (int)((now / 120u) & 1u);
        const char *bmsg = joyride_pad_connected() ? "ON FIRE! [CROSS] ROLL!" : "ON FIRE! [SPACE] ROLL!";
        float px_s = (float)w * 0.5f, py_s = by - 20.0f;
        uint32_t ped = 0x7284E0u + pid * 256u;
        float pwx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        float pwy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        float psx, psy;
        if (project_world(pwx, pwy, 0.0f, w, h, &psx, &psy) &&
            psx > 96.0f && psx < (float)w - 96.0f && psy > 34.0f && psy < (float)h - 34.0f) {
            px_s = psx;
            py_s = psy - 22.0f;
        }
        draw_pill(r, px_s, py_s, bmsg, 255, bflash ? 70 : 190, 30, 250);
    }

    /* Live Vehicle Integrity / Damage Gauge + Critical Smoke Warning while driving */
    if (!on_foot && pid < 1024u) {
        uint32_t car = 0x4BE248u + pid * 688u;
        int dmg = (int)(int16_t)MEM16(car + 0xFCu);
        if (dmg < 0) dmg = 0;
        if (dmg > 100) dmg = 100;
        int hp = 100 - dmg;
        float vbw = pw < 132.0f ? 132.0f : pw;
        float vbh = 16.0f;
        float vbx = (float)w - vbw - 8.0f;
        float vby = by - vbh - 4.0f;
        int crit = (dmg >= 75);
        int warn = (dmg >= 40 && dmg < 75);
        int flash = (int)((now / 150u) & 1u);
        SDL_FRect vbox = { vbx, vby, vbw, vbh };
        SDL_SetRenderDrawColor(r, crit && flash ? 48 : 12, 14, 22, 224);
        SDL_RenderFillRect(r, &vbox);
        SDL_SetRenderDrawColor(r, crit ? 255 : (warn ? 245 : 65), crit ? 55 : (warn ? 185 : 220), crit ? 45 : (warn ? 35 : 115), 240);
        SDL_RenderRect(r, &vbox);
        char vlbl[20];
        snprintf(vlbl, sizeof vlbl, "CAR %3d%%", hp);
        SDL_SetRenderDrawColor(r, 245, 246, 250, 255);
        SDL_RenderDebugText(r, vbx + 6.0f, vby + 4.0f, vlbl);
        float bar_x = vbx + 74.0f;
        float bar_w = vbw - 80.0f;
        if (bar_w >= 16.0f) {
            SDL_FRect tr = { bar_x, vby + 4.0f, bar_w, 8.0f };
            SDL_SetRenderDrawColor(r, 34, 38, 50, 235);
            SDL_RenderFillRect(r, &tr);
            if (hp > 0) {
                SDL_FRect fl = { tr.x + 1.0f, tr.y + 1.0f, (tr.w - 2.0f) * ((float)hp / 100.0f), tr.h - 2.0f };
                SDL_SetRenderDrawColor(r, crit ? 255 : (warn ? 245 : 55), crit ? 48 : (warn ? 185 : 225), crit ? 40 : (warn ? 30 : 105), 255);
                SDL_RenderFillRect(r, &fl);
            }
        }
        if (crit) {
            const char *cmsg = joyride_pad_connected()
                ? "CRITICAL! [HOLD D-DN] SPRAY"
                : "ENGINE CRITICAL! [G] SPRAY";
            float cw = (float)((int)strlen(cmsg) * 8 + 12);
            SDL_FRect cbox = { (float)w - cw - 8.0f, vby - 17.0f, cw, 15.0f };
            SDL_SetRenderDrawColor(r, flash ? 185 : 90, 14, 14, 238);
            SDL_RenderFillRect(r, &cbox);
            SDL_SetRenderDrawColor(r, 255, flash ? 225 : 85, 60, 255);
            SDL_RenderRect(r, &cbox);
            SDL_SetRenderDrawColor(r, 255, 248, 225, 255);
            SDL_RenderDebugText(r, cbox.x + 6.0f, cbox.y + 4.0f, cmsg);
        }
    }
}

static void draw_flying_firebombs(SDL_Renderer *r, int w, int h) {
    if (joyride_game != 1) return;
    joyride_firebomb_vis_t fb[8];
    int n = joyride_gta1_flying_firebombs(fb, 8);
    if (n <= 0) return;
    uint64_t now = SDL_GetTicks();
    for (int i = 0; i < n; i++) {
        float sx, sy;
        if (!project_world(fb[i].wx, fb[i].wy, 0.0f, w, h, &sx, &sy)) continue;
        /* Ground shadow dot */
        SDL_FRect sh = { sx - 3.0f, sy - 1.5f, 6.0f, 3.0f };
        SDL_SetRenderDrawColor(r, 0, 0, 0, 125);
        SDL_RenderFillRect(r, &sh);
        /* Arcing glowing bottle + flickering flame tail */
        float by = sy - fb[i].lift_px;
        float flick = 1.0f + 0.35f * sinf((float)now * 0.045f + (float)i * 2.1f);
        SDL_FRect halo = { sx - 5.0f * flick, by - 5.0f * flick, 10.0f * flick, 10.0f * flick };
        SDL_SetRenderDrawColor(r, 255, 115, 20, 190);
        SDL_RenderFillRect(r, &halo);
        SDL_FRect core = { sx - 2.5f, by - 2.5f, 5.0f, 5.0f };
        SDL_SetRenderDrawColor(r, 255, 245, 165, 255);
        SDL_RenderFillRect(r, &core);
    }
}

static void draw_weapon_wheel(SDL_Renderer *r, int w, int h) {
    if (!g_wheel_open || !joyride_cfg.combat_hud) return;
    float cx = (float)w * 0.5f, cy = (float)h * 0.5f;
    int n = (joyride_game == 2) ? g_wheel_gta2_n : (joyride_net_driveby() < 0 ? 6 : 5);
    if (n <= 0) return;

    /* Soft dim center ring */
    float rad = (n >= 6) ? 64.0f : 58.0f;
    SDL_SetRenderDrawColor(r, 10, 12, 20, 195);
    SDL_FRect hub = { cx - 34.0f, cy - 11.0f, 68.0f, 22.0f };
    SDL_RenderFillRect(r, &hub);
    SDL_SetRenderDrawColor(r, 235, 200, 45, 235);
    SDL_RenderRect(r, &hub);
    SDL_SetRenderDrawColor(r, 245, 240, 200, 255);
    SDL_RenderDebugText(r, cx - 28.0f, cy - 4.0f, "WEAPONS");

    uint32_t rec = joyride_game == 1 ? (0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u) : 0u;
    uint32_t game2 = joyride_game == 2 ? MEM32(0x5EB4FCu) : 0u;
    uint32_t pl2 = (joyride_game == 2 && valid_guest_ptr(game2)) ? MEM32(game2 + 0x38u) : 0u;

    for (int i = 0; i < n; i++) {
        float ang = (float)i * (6.2831853f / (float)n);
        float wx = cx + sinf(ang) * rad;
        float wy = cy - cosf(ang) * rad;
        int sel = (i == g_wheel_sel);
        char lbl[24] = "", abuf[16] = "";
        int owned = 1;
        if (joyride_game == 2) {
            int sl = g_wheel_gta2_slots[i];
            snprintf(lbl, sizeof lbl, "%s", gta2_weapon_name(sl));
            uint32_t wep = valid_guest_ptr(pl2) ? MEM32(pl2 + 0x718u + (uint32_t)sl * 4u) : 0;
            uint16_t am = valid_guest_ptr(wep) ? (uint16_t)(MEM16(wep) / 10u) : 0;
            snprintf(abuf, sizeof abuf, "%u", am);
        } else {
            snprintf(lbl, sizeof lbl, "%s", gta1_weapon_name((uint32_t)i));
            uint8_t am = i == 0 ? 1u : (i == (int)JOYRIDE_WPN_FIREBOMB ? joyride_gta1_firebomb_ammo(-1) : MEM8(rec + 0x13Fu + (uint32_t)i));
            owned = (i == 0 || am > 0u);
            if (i == 0) snprintf(abuf, sizeof abuf, "--");
            else snprintf(abuf, sizeof abuf, "%02u", am);
        }
        float bw = 66.0f, bh = 24.0f;
        SDL_FRect card = { wx - bw * 0.5f, wy - bh * 0.5f, bw, bh };
        if (sel && owned) SDL_SetRenderDrawColor(r, 235, 190, 35, 240);
        else if (owned) SDL_SetRenderDrawColor(r, 18, 22, 34, 228);
        else SDL_SetRenderDrawColor(r, 16, 16, 20, 165);
        SDL_RenderFillRect(r, &card);
        SDL_SetRenderDrawColor(r, sel ? 255 : (owned ? 160 : 70), sel ? 245 : (owned ? 170 : 70), sel ? 170 : (owned ? 190 : 80), 240);
        SDL_RenderRect(r, &card);
        if (sel && owned) SDL_SetRenderDrawColor(r, 14, 14, 18, 255);
        else if (owned) SDL_SetRenderDrawColor(r, 245, 245, 250, 255);
        else SDL_SetRenderDrawColor(r, 110, 110, 120, 200);
        int ll = (int)strlen(lbl);
        SDL_RenderDebugText(r, card.x + (bw - (float)(ll * 8)) * 0.5f, card.y + 3.0f, lbl);
        int al = (int)strlen(abuf);
        SDL_RenderDebugText(r, card.x + (bw - (float)(al * 8)) * 0.5f, card.y + 13.0f, abuf);
    }
}

static void draw_street_turn_arrows(SDL_Renderer *r, int w, int h) {
    if (!joyride_cfg.guidance) return;
    joyride_turn_t turns[2];
    int nt = joyride_gps_turns(turns, 2);
    if (nt <= 0) return;
    float player_wz = 255.0f;
    if (joyride_game == 1 && MEM8(0x502F34u) != 0u) {
        uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
        uint32_t st = MEM32(rec + 0xA4u), id = MEM32(rec + 0xA8u) & 0xFFFFu;
        if (st == 2u && id < 512u) {
            player_wz = (float)(int32_t)MEM32(0x7284E0u + id * 256u + 0x98u) / 65536.0f;
        } else if (id < 1024u) {
            uint32_t c = 0x4BE248u + id * 688u;
            player_wz = (float)(int32_t)MEM32(c + 0x258u) / 65536.0f;
            if (player_wz < 1.0f || player_wz > 448.0f) player_wz = (float)(int32_t)MEM32(c + 0x70u) / 65536.0f;
        }
        if (player_wz < 1.0f || player_wz > 448.0f) player_wz = 255.0f;
    }
    float pulse = 0.5f + 0.5f * sinf((float)SDL_GetTicks() * 0.008f);
    float scale_u = (joyride_game == 2) ? 1.0f : 64.0f;
    for (int i = 0; i < nt; i++) {
        float wx = turns[i].bx * scale_u;
        float wy = turns[i].by * scale_u;
        float fx = turns[i].out_x, fy = turns[i].out_y;
        float fl = hypotf(fx, fy);
        if (fl < 1e-3f) continue;
        float zoff = 0.0f;
        if (joyride_game == 1 && turns[i].wz >= 1.0f && turns[i].wz <= 448.0f) {
            /* Do not ghost a turn from an underpass/overpass directly stacked on another deck */
            if (fabsf(turns[i].wz - player_wz) > 84.0f && turns[i].dist_blk < 3.5f) continue;
            zoff = turns[i].wz - 255.0f;
        }
        fx /= fl; fy /= fl;
        float rx = -fy, ry = fx;
        float step_len = 0.42f * scale_u;
        float half_w   = 0.34f * scale_u;
        /* Draw two staggered translucent neon-gold chevrons painted onto the intersection at its true 3D deck */
        for (int c = 0; c < 2; c++) {
            float off = ((float)c - 0.35f) * (0.42f * scale_u);
            float cx = wx + fx * off, cy = wy + fy * off;
            float tip_x, tip_y, l_x, l_y, r_x, r_y, mid_x, mid_y;
            if (!project_world(cx + fx * step_len, cy + fy * step_len, zoff, w, h, &tip_x, &tip_y)) continue;
            if (tip_x < 18.0f || tip_x > (float)w - 18.0f || tip_y < 18.0f || tip_y > (float)h - 18.0f) continue;
            if (!project_world(cx - fx * (step_len * 0.45f) + rx * half_w, cy - fy * (step_len * 0.45f) + ry * half_w, zoff, w, h, &l_x, &l_y)) continue;
            if (!project_world(cx - fx * (step_len * 0.45f) - rx * half_w, cy - fy * (step_len * 0.45f) - ry * half_w, zoff, w, h, &r_x, &r_y)) continue;
            if (!project_world(cx + fx * (step_len * 0.08f), cy + fy * (step_len * 0.08f), zoff, w, h, &mid_x, &mid_y)) continue;
            if (joyride_view3d_active() && (hypotf(tip_x - l_x, tip_y - l_y) > (float)w * 0.45f ||
                                            hypotf(tip_x - r_x, tip_y - r_y) > (float)w * 0.45f)) continue;
            float al = (c == 1 ? 0.58f : 0.42f) + pulse * 0.22f;
            SDL_Vertex v1[3] = {
                { { tip_x, tip_y }, { 1.0f, 0.86f, 0.22f, al }, { 0, 0 } },
                { { l_x,   l_y   }, { 1.0f, 0.62f, 0.12f, al * 0.85f }, { 0, 0 } },
                { { mid_x, mid_y }, { 1.0f, 0.86f, 0.22f, al }, { 0, 0 } },
            };
            SDL_Vertex v2[3] = {
                { { tip_x, tip_y }, { 1.0f, 0.86f, 0.22f, al }, { 0, 0 } },
                { { mid_x, mid_y }, { 1.0f, 0.86f, 0.22f, al }, { 0, 0 } },
                { { r_x,   r_y   }, { 1.0f, 0.62f, 0.12f, al * 0.85f }, { 0, 0 } },
            };
            SDL_RenderGeometry(r, NULL, v1, 3, NULL, 0);
            SDL_RenderGeometry(r, NULL, v2, 3, NULL, 0);
        }
    }
}

static void draw_map_hud(SDL_Renderer *r, int w, int h) {
    float view[3], zoom = 1.0f;
    int follow = 1;
    joyride_map_state(view, &follow, &zoom);
    float pl[2] = { 0.5f, 0.5f }, obj[8][2];
    int n = joyride_map_dots(pl, obj, 8);

    /* Map square in virtual HUD coordinates (matches screen_sdl3.c map_pass) */
    float side = (float)(w < h ? w : h) * 0.88f;
    float mx0 = ((float)w - side) * 0.5f;
    float my0 = ((float)h - side) * 0.5f;

    /* 1. Neighborhood / District Name Labels (from .CMP nav records, non-overlapping) */
    const joyride_district_t *dists = NULL;
    int nd = joyride_map_districts(&dists);
    SDL_FRect dplaced[48];
    int ndp = 0;
    for (int i = 0; i < nd; i++) {
        float sx = mx0 + (dists[i].u - view[0]) / view[2] * side;
        float sy = my0 + (dists[i].v - view[1]) / view[2] * side;
        float sw_px = dists[i].uw / view[2] * side;
        int len = (int)strlen(dists[i].name);
        float tw = (float)(len * 8);
        if (zoom < 1.3f && sw_px < tw * 0.65f) continue;
        if (sx - tw * 0.5f < mx0 + 6.0f || sx + tw * 0.5f > mx0 + side - 6.0f) continue;
        if (sy < my0 + 18.0f || sy > my0 + side - 18.0f) continue;
        SDL_FRect bg = { sx - tw * 0.5f - 3.0f, sy - 5.0f, tw + 6.0f, 11.0f };
        int clash = 0;
        for (int k = 0; k < ndp; k++) {
            if (bg.x < dplaced[k].x + dplaced[k].w + 2.0f && bg.x + bg.w + 2.0f > dplaced[k].x &&
                bg.y < dplaced[k].y + dplaced[k].h + 2.0f && bg.y + bg.h + 2.0f > dplaced[k].y) {
                clash = 1;
                break;
            }
        }
        if (clash) continue;
        if (ndp < 48) dplaced[ndp++] = bg;
        SDL_SetRenderDrawColor(r, 10, 12, 18, 155);
        SDL_RenderFillRect(r, &bg);
        SDL_SetRenderDrawColor(r, 245, 224, 155, 225);
        SDL_RenderDebugText(r, sx - tw * 0.5f, sy - 3.5f, dists[i].name);
    }

    /* 2. Discovered Pay 'n' Spray (S), Bomb Shop (B) & Crane (C) icons */
    const joyride_shop_t *shops = NULL;
    int ns = joyride_map_shops(&shops);
    for (int i = 0; i < ns; i++) {
        if (!shops[i].discovered) continue;
        float sx = mx0 + (shops[i].u - view[0]) / view[2] * side;
        float sy = my0 + (shops[i].v - view[1]) / view[2] * side;
        if (sx < mx0 + 8.0f || sx > mx0 + side - 8.0f || sy < my0 + 8.0f || sy > my0 + side - 8.0f) continue;
        SDL_FRect ic = { sx - 6.0f, sy - 6.0f, 12.0f, 12.0f };
        if (shops[i].kind == 0) SDL_SetRenderDrawColor(r, 20, 165, 85, 245);
        else if (shops[i].kind == 1) SDL_SetRenderDrawColor(r, 215, 45, 45, 245);
        else SDL_SetRenderDrawColor(r, 225, 165, 30, 245);
        SDL_RenderFillRect(r, &ic);
        SDL_SetRenderDrawColor(r, 12, 12, 16, 255);
        SDL_RenderRect(r, &ic);
        SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
        SDL_RenderDebugText(r, sx - 3.5f, sy - 4.0f, shops[i].kind == 0 ? "S" : shops[i].kind == 1 ? "B" : "C");
    }

    /* 3. Panning Cursor Crosshair (for dropping custom GPS pin with Square / W) */
    if (!follow) {
        float cx = mx0 + side * 0.5f, cy = my0 + side * 0.5f;
        SDL_SetRenderDrawColor(r, 240, 110, 255, 235);
        SDL_RenderLine(r, cx - 8.0f, cy, cx - 2.0f, cy);
        SDL_RenderLine(r, cx + 2.0f, cy, cx + 8.0f, cy);
        SDL_RenderLine(r, cx, cy - 8.0f, cx, cy - 2.0f);
        SDL_RenderLine(r, cx, cy + 2.0f, cx, cy + 8.0f);
    }

    char top[180], wplbl[48] = "";
    float wpu = 0.0f, wpv = 0.0f;
    if (joyride_gps_waypoint(&wpu, &wpv, wplbl, sizeof wplbl)) {
        float dist_m = hypotf(wpu - pl[0], wpv - pl[1]) * 256.0f * 5.0f;
        snprintf(top, sizeof top, "%s  |  Zoom %.1fx  |  GPS: %s (%dm)",
                 joyride_map_city_label(), zoom, wplbl, (int)lrintf(dist_m));
    } else if (n > 0) {
        float dist_m = hypotf(obj[0][0] - pl[0], obj[0][1] - pl[1]) * 256.0f * 5.0f;
        snprintf(top, sizeof top, "%s  |  Zoom %.1fx (%s)  |  Target: %dm",
                 joyride_map_city_label(), zoom, follow ? "Follow" : "Free", (int)lrintf(dist_m));
    } else {
        snprintf(top, sizeof top, "%s  |  Zoom %.1fx (%s)",
                 joyride_map_city_label(), zoom, follow ? "Follow" : "Free");
    }
    int tlen = (int)strlen(top);
    float tpw = (float)(tlen * 8 + 20);
    if (tpw > (float)(w - 16)) tpw = (float)(w - 16);
    SDL_FRect tbox = { ((float)w - tpw) * 0.5f, 4.0f, tpw, 16.0f };
    SDL_SetRenderDrawColor(r, 12, 12, 20, 235);
    SDL_RenderFillRect(r, &tbox);
    SDL_SetRenderDrawColor(r, 235, 200, 45, 255);
    SDL_RenderRect(r, &tbox);
    SDL_SetRenderDrawColor(r, 255, 255, 255, 255);
    SDL_RenderDebugText(r, tbox.x + 10.0f, tbox.y + 4.0f, top);

    const char *legend = joyride_pad_is_playstation()
        ? "L2/R2:Zoom Stick:Pan Square:GPS Pin Cross:Center Circle:Close"
        : "+/-:Zoom Arrows:Pan W:GPS Pin Space:Center M/Esc:Close";
    const char *brief = joyride_guidance_brief(0);
    int has_brief = brief && *brief;
    int maxc = (w - 28) / 8;
    if (maxc < 20) maxc = 20;
    if (maxc > 120) maxc = 120;
    char bline[132] = "";
    if (has_brief) {
        snprintf(bline, sizeof bline, "Brief: %s", brief);
        if ((int)strlen(bline) > maxc) {
            bline[maxc - 3] = '.', bline[maxc - 2] = '.', bline[maxc - 1] = '.', bline[maxc] = 0;
        }
    }
    int l1 = (int)strlen(legend), l2 = (int)strlen(bline);
    int longest = l1 > l2 ? l1 : l2;
    float bpw = (float)(longest * 8 + 20);
    if (bpw > (float)(w - 12)) bpw = (float)(w - 12);
    float bph = has_brief ? 28.0f : 16.0f;
    SDL_FRect bbox = { ((float)w - bpw) * 0.5f, (float)h - bph - 4.0f, bpw, bph };
    SDL_SetRenderDrawColor(r, 12, 12, 20, 235);
    SDL_RenderFillRect(r, &bbox);
    SDL_SetRenderDrawColor(r, 235, 200, 45, 255);
    SDL_RenderRect(r, &bbox);
    if (has_brief) {
        SDL_SetRenderDrawColor(r, 245, 230, 175, 255);
        SDL_RenderDebugText(r, bbox.x + 10.0f, bbox.y + 4.0f, bline);
        SDL_SetRenderDrawColor(r, 185, 195, 210, 255);
        SDL_RenderDebugText(r, bbox.x + 10.0f, bbox.y + 16.0f, legend);
    } else {
        SDL_SetRenderDrawColor(r, 205, 215, 225, 255);
        SDL_RenderDebugText(r, bbox.x + 10.0f, bbox.y + 4.0f, legend);
    }
}

static int wrap_card_text(const char *src, int maxc, char out[][64], int max_lines) {
    int n = 0;
    const char *p = src;
    while (*p && n < max_lines) {
        while (*p == ' ') p++;
        if (!*p) break;
        int len = 0, last_sp = -1;
        while (p[len] && len < maxc) {
            if (p[len] == ' ') last_sp = len;
            len++;
        }
        int take = (p[len] && last_sp > 0) ? last_sp : len;
        if (take > 63) take = 63;
        memcpy(out[n], p, (size_t)take);
        out[n][take] = 0;
        n++;
        p += take;
    }
    return n;
}

static void draw_active_timer_hud(SDL_Renderer *r, int w, int h, int src_ph) {
    if (joyride_game != 1 || !g_tinfo.active || joyride_pager_open()) return;
    uint64_t now = SDL_GetTicks();

    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(rec + 0xA4u) == 2u;
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    float pwx = 0.0f, pwy = 0.0f;
    if (on_foot && pid < 512u) {
        uint32_t ped = 0x7284E0u + pid * 256u;
        pwx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        pwy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
    } else if (!on_foot && pid < 1024u) {
        uint32_t car = 0x4BE248u + pid * 688u;
        pwx = (float)(int32_t)MEM32(car + 0x48u) / 65536.0f;
        pwy = (float)(int32_t)MEM32(car + 0x5Cu) / 65536.0f;
    }

    int sl = g_tinfo.secs_left < 0 ? 0 : g_tinfo.secs_left;
    char tbuf[16];
    snprintf(tbuf, sizeof tbuf, "%d:%02d", sl / 60, sl % 60);

    char why_hdr[56];
    if (g_tinfo.doubled) snprintf(why_hdr, sizeof why_hdr, "%s [2X]", g_tinfo.why);
    else snprintf(why_hdr, sizeof why_hdr, "%s", g_tinfo.why);

    char what_line[96];
    if (g_tinfo.kind == JOYRIDE_TIMER_FRENZY && g_tinfo.has_score && g_tinfo.score_goal > 0) {
        snprintf(what_line, sizeof what_line, "SCORE $%d / $%d", (int)g_tinfo.score_cur, (int)g_tinfo.score_goal);
    } else if (g_tinfo.has_target && (pwx > 0.0f || pwy > 0.0f)) {
        static const char *const k_dir8[8] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
        float dx = (float)g_tinfo.target_wx - pwx;
        float dy = (float)g_tinfo.target_wy - pwy;
        float dist_m = hypotf(dx, dy) / 64.0f * 5.0f;
        float a = atan2f(dx, -dy);
        if (a < 0.0f) a += 6.2831853f;
        int di = (int)lrintf(a / 0.78539816f) & 7;
        if (dist_m < 10.0f) snprintf(what_line, sizeof what_line, "%s (HERE)", g_tinfo.what);
        else if (dist_m >= 1000.0f) snprintf(what_line, sizeof what_line, "%s (%.1fkm %s)", g_tinfo.what, dist_m * 0.001f, k_dir8[di]);
        else snprintf(what_line, sizeof what_line, "%s (%dm %s)", g_tinfo.what, (int)lrintf(dist_m), k_dir8[di]);
    } else {
        snprintf(what_line, sizeof what_line, "%s", g_tinfo.what);
    }

    float max_cw = fminf((float)w * 0.56f, 336.0f);
    if (max_cw < 220.0f) max_cw = fminf((float)w - 16.0f, 220.0f);
    int max_cols = (int)((max_cw - 20.0f) / 8.0f);
    if (max_cols > 40) max_cols = 40;
    if (max_cols < 22) max_cols = 22;

    char blines[2][64];
    int nbrief = 0;
    if (g_timer_brief[0] && g_tinfo.kind != JOYRIDE_TIMER_BOMB && !joyride_brief_card_active()) {
        nbrief = wrap_card_text(g_timer_brief, max_cols, blines, 2);
        if (nbrief == 2 && (int)(strlen(blines[0]) + strlen(blines[1]) + 2) < (int)strlen(g_timer_brief)) {
            int l2 = (int)strlen(blines[1]);
            if (l2 + 3 > max_cols) l2 = max_cols - 3;
            while (l2 > 0 && blines[1][l2 - 1] == ' ') l2--;
            blines[1][l2] = '.', blines[1][l2 + 1] = '.', blines[1][l2 + 2] = '.', blines[1][l2 + 3] = 0;
        }
    }

    float row1_w = (float)((int)strlen(why_hdr) * 8) + (float)((int)strlen(tbuf) * 10) + 34.0f;
    float row2_w = (float)((int)strlen(what_line) * 8) + 20.0f;
    float cw = row1_w > row2_w ? row1_w : row2_w;
    for (int i = 0; i < nbrief; i++) {
        float bw_i = (float)((int)strlen(blines[i]) * 8) + 20.0f;
        if (bw_i > cw) cw = bw_i;
    }
    if (cw < 216.0f) cw = 216.0f;
    if (cw > max_cw) cw = max_cw;
    if ((int)strlen(what_line) > max_cols) {
        what_line[max_cols - 3] = '.', what_line[max_cols - 2] = '.', what_line[max_cols - 1] = '.', what_line[max_cols] = 0;
    }

    float ch = 34.0f + (float)nbrief * 10.0f + 5.0f;
    float bx = 8.0f;
    float by = 8.0f;
    if (MEM8(0x7850F4u) != 0 && src_ph > 0) {
        uint32_t ph_raw = MEM32(0x784768u);
        if (ph_raw < 28u || ph_raw > 96u) ph_raw = 56u;
        int pk = 1;
        if (joyride_cfg.hwrender) {
            pk = src_ph >= 1350 ? 4 : src_ph >= 900 ? 3 : src_ph >= 600 ? 2 : 1;
            if (joyride_cfg.hud > 0 && joyride_cfg.hud + 1 > pk)
                pk = joyride_cfg.hud + 1 <= 5 ? joyride_cfg.hud + 1 : 5;
        }
        float pbot = (((float)ph_raw + 12.0f) * (float)pk) * ((float)h / (float)src_ph);
        if (pbot > (float)h * 0.36f) pbot = (float)h * 0.36f;
        by = pbot + 6.0f;
    } else if (src_ph > 0) {
        uint32_t pl_idx = MEM32(0x74F83Cu) & 3u;
        if ((int16_t)MEM16(0x74F2F6u + pl_idx * 444u) > 0 || (int16_t)MEM16(0x74F2F8u + pl_idx * 444u) > 0) {
            int fk = joyride_cfg.hwrender ? joyride_screen_hud_scale(src_ph) : 1;
            by = (22.0f * (float)fk) * ((float)h / (float)src_ph) + 4.0f;
        }
    }

    int start_flash = now < g_timer_flash_until_ms;
    int urgent = (sl <= 10 || g_tinfo.kind == JOYRIDE_TIMER_BOMB);
    int warn = (!urgent && sl <= 25);
    int pulse = (int)((now / 150u) & 1u);

    uint8_t ar, ag, ab;
    if (urgent) {
        ar = 255; ag = pulse ? 68 : 115; ab = 52;
    } else if (start_flash && pulse) {
        ar = 255; ag = 235; ab = 75;
    } else if (warn) {
        ar = 255; ag = 178; ab = 42;
    } else if (g_tinfo.kind == JOYRIDE_TIMER_FRENZY) {
        ar = 255; ag = 108; ab = 48;
    } else if (g_tinfo.kind == JOYRIDE_TIMER_PHONE || g_tinfo.kind == JOYRIDE_TIMER_DROPOFF) {
        ar = 158; ag = 225; ab = 55;
    } else {
        ar = 240; ag = 200; ab = 45;
    }

    SDL_FRect shad = { bx + 2.0f, by + 2.0f, cw, ch };
    SDL_SetRenderDrawColor(r, 0, 0, 0, 145);
    SDL_RenderFillRect(r, &shad);

    SDL_FRect box = { bx, by, cw, ch };
    SDL_SetRenderDrawColor(r, urgent ? 28 : 12, urgent ? 12 : 16, urgent ? 14 : 24, 234);
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, ar, ag, ab, 245);
    SDL_RenderRect(r, &box);

    SDL_FRect stripe = { bx + 1.0f, by + 1.0f, 3.0f, ch - 2.0f };
    SDL_SetRenderDrawColor(r, ar, ag, ab, 255);
    SDL_RenderFillRect(r, &stripe);

    /* Row 1: WHY label on left + large 1.25x countdown on right */
    SDL_SetRenderDrawColor(r, ar, ag, ab, 255);
    SDL_RenderDebugText(r, bx + 9.0f, by + 5.0f, why_hdr);

    const float tsc = 1.25f;
    float tw = (float)((int)strlen(tbuf) * 8) * tsc;
    SDL_SetRenderScale(r, tsc, tsc);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 235);
    SDL_RenderDebugText(r, (bx + cw - tw - 7.0f) / tsc + 1.0f, (by + 4.0f) / tsc + 1.0f, tbuf);
    SDL_SetRenderDrawColor(r, urgent ? 255 : 255, urgent ? 110 : 252, urgent ? 95 : 230, 255);
    SDL_RenderDebugText(r, (bx + cw - tw - 7.0f) / tsc, (by + 4.0f) / tsc, tbuf);
    SDL_SetRenderScale(r, 1.0f, 1.0f);

    /* Row 2: Concrete WHAT TO DO (+ live distance & compass direction, or Frenzy $ score) */
    SDL_SetRenderDrawColor(r, 0, 0, 0, 230);
    SDL_RenderDebugText(r, bx + 10.0f, by + 19.0f, what_line);
    SDL_SetRenderDrawColor(r, 252, 252, 248, 255);
    SDL_RenderDebugText(r, bx + 9.0f, by + 18.0f, what_line);

    /* Row 3: Wrapped active brief context (if available) */
    float ty = by + 30.0f;
    for (int i = 0; i < nbrief; i++, ty += 10.0f) {
        SDL_SetRenderDrawColor(r, 195, 206, 188, 240);
        SDL_RenderDebugText(r, bx + 9.0f, ty, blines[i]);
    }

    /* Bottom remaining-time progress bar */
    int tot = g_cur_timer_total > 0 ? g_cur_timer_total : (g_tinfo.total_secs > 0 ? g_tinfo.total_secs : sl);
    if (tot > 0) {
        float frac = (float)sl / (float)tot;
        if (frac > 1.0f) frac = 1.0f;
        if (frac < 0.0f) frac = 0.0f;
        SDL_FRect track = { bx + 5.0f, by + ch - 4.0f, cw - 10.0f, 2.5f };
        SDL_SetRenderDrawColor(r, 34, 40, 52, 220);
        SDL_RenderFillRect(r, &track);
        SDL_FRect fill = { track.x, track.y, track.w * frac, track.h };
        SDL_SetRenderDrawColor(r, ar, ag, ab, 255);
        SDL_RenderFillRect(r, &fill);
    }
}

static void draw_recall_banner(SDL_Renderer *r, int w, int h) {
    uint64_t now = SDL_GetTicks();
    if (g_nbriefs <= 0 || now >= g_recall_until_ms || joyride_pager_open()) return;
    if (joyride_game == 1 && MEM8(0x785102u) != 0) return; /* never overlap big MISSION FAILED! / WASTED! banner */
    uint64_t left = g_recall_until_ms - now;
    uint8_t alpha = left < 700u ? (uint8_t)(left * 255u / 700u) : 255u;

    /* Large 1.35x high-contrast subtitle card (~43px tall per char at 2560x1600) */
    const float sc = 1.35f;
    float sw = (float)w / sc;
    float sh = (float)h / sc;
    float radar_r_px = joyride_cfg.radar > 0
        ? ((float)h * (joyride_cfg.radar == 2 ? 0.27f : 0.20f) + fmaxf((float)h * 0.025f, 12.0f) + 10.0f)
        : 10.0f;
    float left_x = radar_r_px / sc;
    float right_x = sw - 8.0f;
    float avail_w = right_x - left_x;
    if (avail_w < 200.0f) { left_x = 8.0f; avail_w = right_x - left_x; }

    int maxc = (int)((avail_w - 22.0f) / 8.0f);
    if (maxc > 44) maxc = 44;
    if (maxc < 20) maxc = 20;

    char lines[6][64];
    int lkind[6]; /* 0 = current msg, 1 = stacked previous payphone sentence */
    int nlines = 0;
    int stack_prev = (g_nbriefs >= 2 && g_brief_ms[0] >= g_brief_ms[1] &&
                      (g_brief_ms[0] - g_brief_ms[1]) < 14000u &&
                      (now - g_brief_ms[1]) < 22000u);
    if (stack_prev) {
        int np = wrap_card_text(g_briefs[1], maxc, lines, 2);
        for (int i = 0; i < np; i++) lkind[i] = 1;
        nlines = np;
    }
    int nc = wrap_card_text(g_briefs[0], maxc, lines + nlines, 6 - nlines);
    for (int i = 0; i < nc; i++) lkind[nlines + i] = 0;
    nlines += nc;
    if (!nlines) return;

    int longest = 28;
    for (int i = 0; i < nlines; i++) {
        int l = (int)strlen(lines[i]);
        if (l > longest) longest = l;
    }
    float bw = (float)(longest * 8 + 20);
    if (bw > avail_w) bw = avail_w;
    float bh = (float)(18 + nlines * 11 + 9);
    /* Anchor cleanly above bottom-right Weapon/Armor pill (which shifts up 28px while raw subtitle is active) */
    float bottom_margin = (MEM8(0x784740u) != 0 || MEM8(0x77E7A4u) != 0) ? 40.0f : 24.0f;
    float by = sh - bh - bottom_margin;
    if (by < 8.0f) by = 8.0f;
    float bx = left_x + (avail_w - bw) * 0.5f;

    SDL_SetRenderScale(r, sc, sc);
    SDL_FRect shad = { bx + 2.0f, by + 2.0f, bw, bh };
    SDL_SetRenderDrawColor(r, 0, 0, 0, (Uint8)((140u * alpha) / 255u));
    SDL_RenderFillRect(r, &shad);

    SDL_FRect box = { bx, by, bw, bh };
    SDL_SetRenderDrawColor(r, 12, 15, 24, (Uint8)((242u * alpha) / 255u));
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, 240, 200, 45, alpha);
    SDL_RenderRect(r, &box);

    /* Header row + Dismiss hint */
    SDL_SetRenderDrawColor(r, 240, 200, 45, alpha);
    SDL_RenderDebugText(r, bx + 9.0f, by + 5.0f, "MISSION BRIEF");
    const char *hint = joyride_pad_is_playstation() ? "[R3] Dismiss" : "[F9/Bksp] Dismiss";
    float hw = (float)((int)strlen(hint) * 8);
    if (bw > hw + 122.0f) {
        SDL_SetRenderDrawColor(r, 155, 205, 55, alpha);
        SDL_RenderDebugText(r, bx + bw - hw - 9.0f, by + 5.0f, hint);
    }

    /* Word-wrapped mission lines with 1px drop-shadow */
    float ty = by + 18.0f;
    for (int i = 0; i < nlines; i++, ty += 11.0f) {
        SDL_SetRenderDrawColor(r, 0, 0, 0, alpha);
        SDL_RenderDebugText(r, bx + 10.0f, ty + 1.0f, lines[i]);
        if (lkind[i] == 1) SDL_SetRenderDrawColor(r, 195, 202, 182, alpha);
        else SDL_SetRenderDrawColor(r, 255, 252, 238, alpha);
        SDL_RenderDebugText(r, bx + 9.0f, ty, lines[i]);
    }

    /* Subtle remaining-time progress bar along bottom edge */
    if (g_recall_dur_ms > 0u) {
        float frac = (float)left / (float)g_recall_dur_ms;
        if (frac > 1.0f) frac = 1.0f;
        if (frac < 0.0f) frac = 0.0f;
        SDL_FRect bar = { bx + 2.0f, by + bh - 3.0f, (bw - 4.0f) * frac, 2.0f };
        SDL_SetRenderDrawColor(r, 155, 205, 55, alpha);
        SDL_RenderFillRect(r, &bar);
    }
    SDL_SetRenderScale(r, 1.0f, 1.0f);
}

static void draw_osk(SDL_Renderer *r, int w, int h) {
    if (!g_osk_open) {
        if (joyride_pad_connected() && !joyride_movie_playing()) {
            const char *hint = joyride_pad_is_playstation() ? "[Triangle] Keyboard" : "[Y] Keyboard";
            float pw = (float)((int)strlen(hint) * 8 + 14);
            SDL_FRect box = { (float)w - pw - 8.0f, (float)h - 22.0f, pw, 16.0f };
            SDL_SetRenderDrawColor(r, 14, 14, 24, 205);
            SDL_RenderFillRect(r, &box);
            SDL_SetRenderDrawColor(r, 235, 200, 45, 220);
            SDL_RenderRect(r, &box);
            SDL_SetRenderDrawColor(r, 240, 240, 245, 235);
            SDL_RenderDebugText(r, box.x + 7.0f, box.y + 4.0f, hint);
        }
        return;
    }
    const float cw = 28.0f, ch = 20.0f, gap = 3.0f;
    float gw = OSK_COLS * cw + (OSK_COLS - 1) * gap;
    float gh = OSK_ROWS * ch + (OSK_ROWS - 1) * gap;
    const char *foot = joyride_pad_is_playstation()
        ? "Cross: Type  Square: Del  Options: Done  Circle: Close"
        : "A: Type  X: Del  Start: Done  B: Close";
    float foot_w = (float)((int)strlen(foot) * 8);
    float pw = (gw > foot_w ? gw : foot_w) + 24.0f, ph = gh + 44.0f;
    float px = ((float)w - pw) * 0.5f;
    float py = (float)h - ph - 14.0f;
    if (py < 12.0f) py = 12.0f;

    SDL_FRect panel = { px, py, pw, ph };
    SDL_SetRenderDrawColor(r, 14, 15, 24, 242);
    SDL_RenderFillRect(r, &panel);
    SDL_SetRenderDrawColor(r, 235, 200, 45, 255);
    SDL_RenderRect(r, &panel);

    SDL_SetRenderDrawColor(r, 235, 200, 45, 255);
    SDL_RenderDebugText(r, px + 12.0f, py + 7.0f, "Controller Keyboard");

    float gx0 = px + (pw - gw) * 0.5f, gy0 = py + 22.0f;
    for (int rr = 0; rr < OSK_ROWS; rr++) {
        for (int cc = 0; cc < OSK_COLS; cc++) {
            int sel = (rr == g_osk_row && cc == g_osk_col);
            SDL_FRect kb = { gx0 + cc * (cw + gap), gy0 + rr * (ch + gap), cw, ch };
            if (sel) SDL_SetRenderDrawColor(r, 235, 195, 35, 255);
            else SDL_SetRenderDrawColor(r, 34, 38, 52, 240);
            SDL_RenderFillRect(r, &kb);
            SDL_SetRenderDrawColor(r, sel ? 255 : 95, sel ? 250 : 105, sel ? 180 : 130, 255);
            SDL_RenderRect(r, &kb);
            const char *lbl = k_osk[rr][cc].lbl;
            int ll = (int)strlen(lbl);
            SDL_SetRenderDrawColor(r, sel ? 14 : 245, sel ? 14 : 245, sel ? 18 : 250, 255);
            SDL_RenderDebugText(r, kb.x + (cw - (float)(ll * 8)) * 0.5f, kb.y + 6.0f, lbl);
        }
    }
    SDL_SetRenderDrawColor(r, 175, 185, 200, 255);
    SDL_RenderDebugText(r, px + (pw - foot_w) * 0.5f, py + ph - 14.0f, foot);
}

/* ---- Post-Fail Instant Taxi Retry Prompt & 1997 DMA PAGE-97 Belt Pager ---- */

/* Tunable retry prompt window & continuous hold duration */
#define RETRY_PROMPT_TIMEOUT_MS 10000u  /* 10.0s window after contract restored */
#define RETRY_HOLD_DURATION_MS  900u    /* 0.90s continuous Triangle / R hold */

static int32_t g_retry_wx, g_retry_wy;
static uint64_t g_retry_until_ms;
static uint32_t g_retry_hold_ms;
static uint64_t g_retry_poll_ms;

void joyride_retry_ready_notify(int32_t wx, int32_t wy, int32_t wz) {
    (void)wz;
    g_retry_hold_ms = 0;
    g_retry_poll_ms = SDL_GetTicks();
    if (wx > 0 && wy > 0) {
        g_retry_wx = wx;
        g_retry_wy = wy;
        g_retry_until_ms = SDL_GetTicks() + RETRY_PROMPT_TIMEOUT_MS;
        /* Retry banner has its own dedicated non-overlapping HUD layer; do not
         * push a duplicate toast over it. */
    } else {
        g_retry_wx = g_retry_wy = 0;
        g_retry_until_ms = 0;
        joyride_toast("Contract restored! Ready to retry");
    }
}

int joyride_retry_prompt_active(void) {
    if (joyride_game != 1 || g_retry_wx <= 0 || g_retry_wy <= 0) return 0;
    if (joyride_savegame_mission_secs() >= 0) {
        /* Entering a new payphone contract dismisses the retry prompt cleanly. */
        g_retry_until_ms = 0;
        g_retry_hold_ms = 0;
        return 0;
    }
    return SDL_GetTicks() < g_retry_until_ms &&
           !joyride_pager_open() && !joyride_map_open() && !joyride_overlay_open() && !joyride_osk_open();
}

int joyride_retry_prompt_dismiss(void) {
    if (!joyride_retry_prompt_active()) return 0;
    g_retry_until_ms = 0;
    g_retry_hold_ms = 0;
    return 1;
}

int joyride_retry_prompt_trigger(void) {
    if (!joyride_retry_prompt_active()) return 0;
    int ok = joyride_taxi_warp_gta1(g_retry_wx, g_retry_wy);
    g_retry_until_ms = 0;
    g_retry_hold_ms = 0;
    if (ok) {
        if (joyride_cfg.rumble) joyride_pad_rumble(18000, 24000, 90);
        joyride_toast("Taxi Express: back at contract payphone!");
    } else {
        joyride_toast("Taxi unavailable right now");
    }
    return ok;
}

static void retry_poll_hold(uint64_t now) {
    if (!joyride_retry_prompt_active()) {
        g_retry_hold_ms = 0;
        g_retry_poll_ms = now;
        return;
    }
    uint64_t dt = (g_retry_poll_ms && now > g_retry_poll_ms) ? (now - g_retry_poll_ms) : 0u;
    if (dt > 100u) dt = 100u;
    g_retry_poll_ms = now;

    /* Poll raw hardware held state directly so incoming pager/HUD events never
     * consume or reset the continuous hold accumulator. */
    int held = joyride_pad_north_held();
    if (!held) {
        int nkeys = 0;
        const bool *ks = SDL_GetKeyboardState(&nkeys);
        if (ks && SDL_SCANCODE_R < nkeys && ks[SDL_SCANCODE_R]) held = 1;
    }
    if (held) {
        g_retry_hold_ms += (uint32_t)dt;
        /* Never expire the banner mid-hold while the player is filling the ring. */
        if (g_retry_until_ms < now + 1500u) g_retry_until_ms = now + 1500u;
        if (g_retry_hold_ms >= RETRY_HOLD_DURATION_MS) {
            joyride_retry_prompt_trigger();
        }
    } else if (g_retry_hold_ms > 0u) {
        uint32_t dec = (uint32_t)(dt * 3u);
        g_retry_hold_ms = (g_retry_hold_ms > dec) ? (g_retry_hold_ms - dec) : 0u;
    }
}

static void draw_retry_banner(SDL_Renderer *r, int w, int h) {
    (void)h;
    uint64_t now = SDL_GetTicks();
    retry_poll_hold(now);
    if (!joyride_retry_prompt_active()) return;
    uint64_t left = g_retry_until_ms - now;
    uint8_t a = left < 500u ? (uint8_t)(left * 255u / 500u) : 255u;
    float hold_frac = (float)g_retry_hold_ms / (float)RETRY_HOLD_DURATION_MS;
    if (hold_frac < 0.0f) hold_frac = 0.0f;
    if (hold_frac > 1.0f) hold_frac = 1.0f;

    char msg[96];
    int secs_up = (int)((left + 999u) / 1000u);
    if (joyride_pad_is_playstation())
        snprintf(msg, sizeof msg, "MISSION RESTORED  |  Hold Triangle: Taxi Retry  (%ds)", secs_up);
    else
        snprintf(msg, sizeof msg, "MISSION RESTORED  |  Hold R: Taxi Retry  (%ds)", secs_up);

    float ring_pad = 28.0f;
    float pw = ring_pad + (float)((int)strlen(msg) * 8) + 18.0f;
    if (pw > (float)(w - 16)) pw = (float)(w - 16);
    float ph = 28.0f;
    /* Dedicated UI layer cleanly below top FIFO toast slot (y=8..28) */
    float by = 34.0f;
    SDL_FRect shad = { ((float)w - pw) * 0.5f + 2.0f, by + 2.0f, pw, ph };
    SDL_SetRenderDrawColor(r, 0, 0, 0, (Uint8)((150u * a) / 255u));
    SDL_RenderFillRect(r, &shad);

    SDL_FRect box = { ((float)w - pw) * 0.5f, by, pw, ph };
    SDL_SetRenderDrawColor(r, hold_frac > 0.01f ? 22 : 14, hold_frac > 0.01f ? 38 : 26, 16, (Uint8)((240u * a) / 255u));
    SDL_RenderFillRect(r, &box);
    SDL_SetRenderDrawColor(r, hold_frac > 0.01f ? 245 : 155, hold_frac > 0.01f ? 235 : 225, 48, a);
    SDL_RenderRect(r, &box);

    /* Radial fill ring around [▲] / [R] icon on the left side */
    float rcx = box.x + 15.0f, rcy = box.y + 13.0f, rrad = 8.5f;
    const int segs = 16;
    for (int i = 0; i < segs; i++) {
        float a0 = -1.5707963f + (float)i * (6.2831853f / (float)segs);
        float a1 = -1.5707963f + (float)(i + 1) * (6.2831853f / (float)segs);
        float x0 = rcx + cosf(a0) * rrad, y0 = rcy + sinf(a0) * rrad;
        float x1 = rcx + cosf(a1) * rrad, y1 = rcy + sinf(a1) * rrad;
        int filled = ((float)(i + 1) / (float)segs) <= hold_frac + 0.001f;
        if (filled) SDL_SetRenderDrawColor(r, 255, 232, 65, a);
        else SDL_SetRenderDrawColor(r, 55, 86, 55, (Uint8)((180u * a) / 255u));
        draw_thick_line(r, x0, y0, x1, y1);
    }
    if (joyride_pad_is_playstation()) {
        /* Crisp upward triangle glyph inside the radial ring */
        SDL_SetRenderDrawColor(r, 120, 245, 195, a);
        SDL_RenderLine(r, rcx, rcy - 4.0f, rcx + 4.0f, rcy + 3.0f);
        SDL_RenderLine(r, rcx + 4.0f, rcy + 3.0f, rcx - 4.0f, rcy + 3.0f);
        SDL_RenderLine(r, rcx - 4.0f, rcy + 3.0f, rcx, rcy - 4.0f);
    } else {
        SDL_SetRenderDrawColor(r, 230, 255, 165, a);
        SDL_RenderDebugText(r, rcx - 3.5f, rcy - 3.5f, "R");
    }

    SDL_SetRenderDrawColor(r, 0, 0, 0, a);
    SDL_RenderDebugText(r, box.x + ring_pad + 3.0f, box.y + 8.0f, msg);
    SDL_SetRenderDrawColor(r, 236, 255, 185, a);
    SDL_RenderDebugText(r, box.x + ring_pad + 2.0f, box.y + 7.0f, msg);

    /* Bottom progress bar: tracks continuous hold when pressed, else remaining timeout */
    SDL_FRect track = { box.x + 4.0f, box.y + ph - 5.0f, box.w - 8.0f, 3.0f };
    SDL_SetRenderDrawColor(r, 30, 48, 32, (Uint8)((215u * a) / 255u));
    SDL_RenderFillRect(r, &track);
    if (hold_frac > 0.01f) {
        SDL_FRect fill = { track.x, track.y, track.w * hold_frac, track.h };
        SDL_SetRenderDrawColor(r, 255, 225, 48, a);
        SDL_RenderFillRect(r, &fill);
    } else {
        float time_frac = (float)left / (float)RETRY_PROMPT_TIMEOUT_MS;
        if (time_frac > 1.0f) time_frac = 1.0f;
        SDL_FRect fill = { track.x, track.y, track.w * time_frac, track.h };
        SDL_SetRenderDrawColor(r, 120, 200, 65, (Uint8)((185u * a) / 255u));
        SDL_RenderFillRect(r, &fill);
    }
}

enum { PAGER_TAB_MSGS = 0, PAGER_TAB_GPS = 1, PAGER_TAB_FM = 2, PAGER_TAB_TAXI = 3, PAGER_TABS = 4 };
static int g_pager_open;
static int g_pager_tab;
static int g_pager_row[PAGER_TABS];
static uint64_t g_pager_nav_ms;

int joyride_pager_open(void) { return g_pager_open; }
void joyride_pager_close(void) { g_pager_open = 0; }

void joyride_pager_toggle(void) {
    if (g_pager_open) {
        g_pager_open = 0;
        return;
    }
    int in_play = (joyride_game == 2 ? joyride_gta2_in_play() : joyride_pad_in_play()) && !joyride_movie_playing();
    if (!in_play || joyride_overlay_open()) return;
    if (joyride_map_open()) joyride_map_toggle();
    g_recall_until_ms = 0; /* clear active pop-up card so closing Pager never leaves it lingering */
    g_pager_open = 1;
    g_pager_row[PAGER_TAB_FM] = joyride_game == 1 ? (joyride_radio_current() - 1) : 0;
    if (g_pager_row[PAGER_TAB_FM] < 0) g_pager_row[PAGER_TAB_FM] = 0;
    if (g_pager_row[PAGER_TAB_MSGS] >= g_nbriefs) g_pager_row[PAGER_TAB_MSGS] = 0;
}

static int pager_tab_rows(int tab) {
    switch (tab) {
    case PAGER_TAB_MSGS: return g_nbriefs > 0 ? g_nbriefs : 1;
    case PAGER_TAB_GPS:  return joyride_game == 1 ? 6 : 2;
    case PAGER_TAB_FM:   return joyride_game == 1 ? joyride_radio_station_count() : 2;
    case PAGER_TAB_TAXI: return joyride_game == 1 ? 2 : 1;
    default: return 1;
    }
}

static void pager_step_tab(int dir) {
    g_pager_tab = (g_pager_tab + dir + PAGER_TABS) % PAGER_TABS;
    int n = pager_tab_rows(g_pager_tab);
    if (g_pager_row[g_pager_tab] >= n) g_pager_row[g_pager_tab] = 0;
    if (g_pager_tab == PAGER_TAB_FM && joyride_game == 1) {
        int cur = joyride_radio_current() - 1;
        int nst = joyride_radio_station_count();
        if (cur >= 0 && cur < nst) g_pager_row[PAGER_TAB_FM] = cur;
    }
}

static void pager_step_row(int dir) {
    int n = pager_tab_rows(g_pager_tab);
    if (n <= 1) return;
    g_pager_row[g_pager_tab] = (g_pager_row[g_pager_tab] + dir + n) % n;
}

static void pager_activate(void) {
    int row = g_pager_row[g_pager_tab];
    if (g_pager_tab == PAGER_TAB_MSGS) {
        joyride_guidance_recall();
        joyride_pager_close();
        return;
    }
    if (g_pager_tab == PAGER_TAB_GPS) {
        if (joyride_game == 2) {
            if (row == 0) {
                joyride_gps_clear_waypoint();
                joyride_toast("GPS: Auto-routing to mission target");
                joyride_pager_close();
            } else {
                joyride_pager_close();
                joyride_map_toggle();
            }
            return;
        }
        if (row == 0) {
            joyride_gps_clear_waypoint();
            joyride_toast("GPS: Auto-routing to mission target");
            joyride_pager_close();
        } else if (row >= 1 && row <= 3) {
            static const char *const k_sname[3] = { "Pay 'n' Spray", "Bomb Shop", "Export Crane" };
            int kind = row - 1;
            float u = 0.0f, v = 0.0f, dm = 0.0f;
            if (joyride_map_nearest_shop(kind, &u, &v, &dm)) {
                joyride_gps_set_waypoint(u, v, k_sname[kind]);
                joyride_toast("GPS: %s (%dm)", k_sname[kind], (int)lrintf(dm));
                joyride_pager_close();
            } else {
                joyride_toast("No %s found on this map", k_sname[kind]);
            }
        } else if (row == 4) {
            joyride_map_reveal_all_shops();
        } else if (row == 5) {
            joyride_pager_close();
            joyride_map_toggle();
        }
        return;
    }
    if (g_pager_tab == PAGER_TAB_FM) {
        if (joyride_game == 1) {
            joyride_radio_select(row + 1);
        } else {
            joyride_gta2_radio(row == 0 ? -1 : +1);
        }
        return;
    }
    if (g_pager_tab == PAGER_TAB_TAXI) {
        if (joyride_game != 1) {
            joyride_toast("Taxi Express is available in GTA 1 / London");
            return;
        }
        if (row == 0) {
            int32_t wx = 0, wy = 0, wz = 0;
            if (!joyride_savegame_last_phone(&wx, &wy, &wz)) {
                joyride_toast("Answer a payphone contract first");
                return;
            }
            if (joyride_taxi_warp_gta1(wx, wy)) {
                joyride_pager_close();
                joyride_toast("Taxi Express: arrived at contract payphone!");
            } else {
                joyride_toast("Taxi unavailable right now");
            }
        } else {
            float u = 0.0f, v = 0.0f;
            char lbl[48] = "";
            if (!joyride_gps_waypoint(&u, &v, lbl, sizeof lbl)) {
                joyride_toast("Drop a GPS pin on the City Map first");
                return;
            }
            if (joyride_taxi_warp_gta1((int32_t)(u * 16384.0f), (int32_t)(v * 16384.0f))) {
                joyride_pager_close();
                joyride_toast("Taxi Express: arrived at %s!", lbl[0] ? lbl : "GPS pin");
            } else {
                joyride_toast("Taxi unavailable right now");
            }
        }
    }
}

int joyride_guidance_route_nearest_spray(void) {
    if (joyride_game != 1) return 0;
    float u = 0.0f, v = 0.0f, dm = 0.0f;
    if (joyride_map_nearest_shop(0, &u, &v, &dm)) {
        joyride_gps_set_waypoint(u, v, "Pay 'n' Spray");
        joyride_toast("GPS -> Nearest Pay 'n' Spray (%dm)", (int)lrintf(dm));
        if (joyride_cfg.rumble) joyride_pad_rumble(10000, 18000, 55);
        return 1;
    }
    joyride_toast("No Pay 'n' Spray found on this map");
    return 0;
}

int joyride_pager_pad(uint32_t buttons, uint32_t pressed, float lx, float ly) {
    if (!g_pager_open) return 0;
    const uint32_t B_UP    = 1u << SDL_GAMEPAD_BUTTON_DPAD_UP;
    const uint32_t B_DOWN  = 1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN;
    const uint32_t B_LEFT  = 1u << SDL_GAMEPAD_BUTTON_DPAD_LEFT;
    const uint32_t B_RIGHT = 1u << SDL_GAMEPAD_BUTTON_DPAD_RIGHT;
    const uint32_t B_L1    = 1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER;
    const uint32_t B_R1    = 1u << SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    const uint32_t B_OK    = 1u << SDL_GAMEPAD_BUTTON_SOUTH;
    const uint32_t B_SPRAY = 1u << SDL_GAMEPAD_BUTTON_NORTH;
    const uint32_t B_BACK  = (1u << SDL_GAMEPAD_BUTTON_EAST) | (1u << SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    (void)buttons;
    if (pressed & B_BACK) { joyride_pager_close(); return 1; }
    if (joyride_game == 1 && (pressed & B_SPRAY)) {
        joyride_guidance_route_nearest_spray();
        joyride_pager_close();
        return 1;
    }
    if (pressed & (B_L1 | B_LEFT)) { pager_step_tab(-1); return 1; }
    if (pressed & (B_R1 | B_RIGHT)) { pager_step_tab(+1); return 1; }
    if (pressed & B_UP) { pager_step_row(-1); return 1; }
    if (pressed & B_DOWN) { pager_step_row(+1); return 1; }
    if (pressed & B_OK) { pager_activate(); return 1; }
    uint64_t now = SDL_GetTicks();
    if (now - g_pager_nav_ms >= 210u) {
        if (fabsf(lx) > 0.65f && fabsf(lx) >= fabsf(ly)) {
            pager_step_tab(lx > 0.0f ? +1 : -1);
            g_pager_nav_ms = now;
        } else if (fabsf(ly) > 0.65f) {
            pager_step_row(ly > 0.0f ? +1 : -1);
            g_pager_nav_ms = now;
        }
    }
    return 1;
}

int joyride_pager_key(int sc, int down, int repeat) {
    if (!g_pager_open) return 0;
    (void)repeat;
    if (!down) {
        return sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_TAB ||
               sc == SDL_SCANCODE_UP || sc == SDL_SCANCODE_DOWN ||
               sc == SDL_SCANCODE_LEFT || sc == SDL_SCANCODE_RIGHT ||
               sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER ||
               sc == SDL_SCANCODE_SPACE || sc == SDL_SCANCODE_Q || sc == SDL_SCANCODE_E;
    }
    switch (sc) {
    case SDL_SCANCODE_ESCAPE: joyride_pager_close(); return 1;
    case SDL_SCANCODE_LEFT: case SDL_SCANCODE_Q: pager_step_tab(-1); return 1;
    case SDL_SCANCODE_RIGHT: case SDL_SCANCODE_E: case SDL_SCANCODE_TAB: pager_step_tab(+1); return 1;
    case SDL_SCANCODE_UP: pager_step_row(-1); return 1;
    case SDL_SCANCODE_DOWN: pager_step_row(+1); return 1;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_SPACE:
        pager_activate(); return 1;
    default: return 0;
    }
}

static void draw_pager(SDL_Renderer *r, int w, int h) {
    if (!g_pager_open) return;
    const float psc = 1.22f;
    float vw = (float)w / psc;
    float vh = (float)h / psc;
    float pw = vw - 14.0f;
    if (pw > 444.0f) pw = 444.0f;
    float ph = vh - 14.0f;
    if (ph > 268.0f) ph = 268.0f;
    float px = (vw - pw) * 0.5f;
    float py = (vh - ph) * 0.5f;
    SDL_SetRenderScale(r, psc, psc);

    /* Drop shadow + molded 1997 charcoal plastic pager body */
    SDL_FRect shad = { px + 4.0f, py + 4.0f, pw, ph };
    SDL_SetRenderDrawColor(r, 0, 0, 0, 150);
    SDL_RenderFillRect(r, &shad);

    SDL_FRect body = { px, py, pw, ph };
    SDL_SetRenderDrawColor(r, 28, 31, 38, 248);
    SDL_RenderFillRect(r, &body);
    SDL_SetRenderDrawColor(r, 76, 82, 96, 255);
    SDL_RenderRect(r, &body);
    SDL_FRect inner_rim = { px + 2.0f, py + 2.0f, pw - 4.0f, ph - 4.0f };
    SDL_SetRenderDrawColor(r, 48, 52, 62, 255);
    SDL_RenderRect(r, &inner_rim);

    /* Status LED + DMA PAGE-97 header */
    uint64_t now = SDL_GetTicks();
    int led_hi = ((now / 420u) & 1u) == 0u;
    SDL_FRect led = { px + 13.0f, py + 8.0f, 7.0f, 7.0f };
    SDL_SetRenderDrawColor(r, led_hi ? 255 : 140, led_hi ? 45 : 22, led_hi ? 35 : 20, 255);
    SDL_RenderFillRect(r, &led);
    SDL_SetRenderDrawColor(r, 12, 12, 16, 255);
    SDL_RenderRect(r, &led);

    SDL_SetRenderDrawColor(r, 218, 222, 232, 255);
    SDL_RenderDebugText(r, px + 26.0f, py + 8.0f, "DMA PAGE-97");

    const char *city = joyride_map_city_label();
    int clen = (int)strlen(city);
    SDL_SetRenderDrawColor(r, 165, 175, 192, 255);
    SDL_RenderDebugText(r, px + pw - (float)(clen * 8) - 14.0f, py + 8.0f, city);

    /* Recessed bezel & backlit pea-green 1997 dot-matrix LCD screen */
    SDL_FRect bezel = { px + 11.0f, py + 22.0f, pw - 22.0f, ph - 46.0f };
    SDL_SetRenderDrawColor(r, 14, 22, 14, 255);
    SDL_RenderFillRect(r, &bezel);
    SDL_SetRenderDrawColor(r, 56, 66, 56, 255);
    SDL_RenderRect(r, &bezel);

    SDL_FRect lcd = { bezel.x + 3.0f, bezel.y + 3.0f, bezel.w - 6.0f, bezel.h - 6.0f };
    SDL_SetRenderDrawColor(r, 155, 188, 15, 252);   /* #9BBC0F iconic backlit LCD green */
    SDL_RenderFillRect(r, &lcd);
    SDL_SetRenderDrawColor(r, 139, 172, 15, 110);   /* subtle dot-matrix scanlines */
    for (float sy = lcd.y + 2.0f; sy < lcd.y + lcd.h - 1.0f; sy += 2.0f)
        SDL_RenderLine(r, lcd.x, sy, lcd.x + lcd.w - 1.0f, sy);
    SDL_SetRenderDrawColor(r, 48, 98, 48, 220);
    SDL_RenderRect(r, &lcd);

    /* Top LCD Tab Bar */
    static const char *const k_tabs[PAGER_TABS] = { "1:MSGS", "2:GPS", "3:FM", "4:TAXI" };
    float tab_w = (lcd.w - 8.0f) / (float)PAGER_TABS;
    for (int t = 0; t < PAGER_TABS; t++) {
        SDL_FRect tb = { lcd.x + 4.0f + (float)t * tab_w, lcd.y + 4.0f, tab_w - 3.0f, 15.0f };
        int act = (t == g_pager_tab);
        if (act) {
            SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
            SDL_RenderFillRect(r, &tb);
            SDL_SetRenderDrawColor(r, 155, 188, 15, 255);
        } else {
            SDL_SetRenderDrawColor(r, 48, 98, 48, 220);
            SDL_RenderRect(r, &tb);
            SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
        }
        int tl = (int)strlen(k_tabs[t]);
        SDL_RenderDebugText(r, tb.x + (tb.w - (float)(tl * 8)) * 0.5f, tb.y + 4.0f, k_tabs[t]);
    }
    SDL_SetRenderDrawColor(r, 15, 56, 15, 220);
    SDL_RenderLine(r, lcd.x + 4.0f, lcd.y + 22.0f, lcd.x + lcd.w - 5.0f, lcd.y + 22.0f);

    float cx0 = lcd.x + 7.0f;
    float cy0 = lcd.y + 27.0f;
    float cw  = lcd.w - 14.0f;
    int max_cols = (int)(cw / 8.0f);
    if (max_cols > 46) max_cols = 46;
    if (max_cols < 20) max_cols = 20;

    if (g_pager_tab == PAGER_TAB_MSGS) {
        int row = g_pager_row[PAGER_TAB_MSGS];
        if (row >= g_nbriefs) row = 0;
        char hdr[64];
        int msec = (joyride_game == 1) ? joyride_savegame_mission_secs() : -1;
        const char *ktag = (g_nbriefs > 0 && g_brief_kind[row] == JOYRIDE_BRIEF_PAGER_TIP) ? "[PAGER TIP]" : "[MISSION]";
        if (g_tinfo.active)
            snprintf(hdr, sizeof hdr, "%s %02d/%02d  TMR %d:%02d%s",
                     g_nbriefs ? ktag : "INBOX", g_nbriefs ? row + 1 : 0, g_nbriefs,
                     g_tinfo.secs_left / 60, g_tinfo.secs_left % 60,
                     g_tinfo.doubled ? "[2X]" : "");
        else if (msec >= 0) snprintf(hdr, sizeof hdr, "%s %02d/%02d  JOB %02d:%02d", g_nbriefs ? ktag : "INBOX", g_nbriefs ? row + 1 : 0, g_nbriefs, msec / 60, msec % 60);
        else snprintf(hdr, sizeof hdr, "%s %02d/%02d  FREE ROAM", g_nbriefs ? ktag : "INBOX", g_nbriefs ? row + 1 : 0, g_nbriefs);
        SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
        SDL_RenderDebugText(r, cx0, cy0, hdr);
        if (g_nbriefs <= 0) {
            SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
            SDL_RenderDebugText(r, cx0, cy0 + 22.0f, "NO PAGER MESSAGES RECEIVED YET.");
            SDL_RenderDebugText(r, cx0, cy0 + 36.0f, "ANSWER A RINGING PAYPHONE FOR A JOB.");
            SDL_RenderDebugText(r, cx0, cy0 + 54.0f, "OK: PULSE OBJECTIVE BEACONS");
        } else {
            const float msc = 1.18f;
            int mcols = (int)((cw / msc) / 8.0f);
            if (mcols > 44) mcols = 44;
            if (mcols < 18) mcols = 18;
            const char *txt = g_briefs[row];
            const char *p = txt;
            float ly = (cy0 + 16.0f) / msc;
            float mx = cx0 / msc;
            int line_i = 0;
            SDL_SetRenderScale(r, psc * msc, psc * msc);
            while (*p && line_i < 8) {
                while (*p == ' ') p++;
                if (!*p) break;
                int len = 0, last_sp = -1;
                while (p[len] && len < mcols) {
                    if (p[len] == ' ') last_sp = len;
                    len++;
                }
                int take = (p[len] && last_sp > 0) ? last_sp : len;
                char lbuf[52];
                if (take > 48) take = 48;
                memcpy(lbuf, p, (size_t)take);
                lbuf[take] = 0;
                SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                SDL_RenderDebugText(r, mx, ly, lbuf);
                ly += 11.5f;
                line_i++;
                p += take;
            }
            SDL_SetRenderScale(r, psc, psc);
            int32_t gs = 0, gg = 0; int ml = 0, mt = 0;
            if (joyride_game == 1 && joyride_savegame_chapter_progress(&gs, &gg, &ml, &mt) && gg > 0) {
                char gft[56];
                int gpct = gs >= gg ? 100 : (int)((int64_t)gs * 100 / gg);
                snprintf(gft, sizeof gft, "GOAL $%d/$%d (%d%%)  JOBS:%d", (int)gs, (int)gg, gpct, ml);
                SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
                SDL_RenderDebugText(r, cx0, lcd.y + lcd.h - 14.0f, gft);
            } else {
                SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
                SDL_RenderDebugText(r, cx0, lcd.y + lcd.h - 14.0f, "UP/DN: OLDER MSGS   OK: PULSE BEACON");
            }
        }
    } else if (g_pager_tab == PAGER_TAB_GPS) {
        int sel = g_pager_row[PAGER_TAB_GPS];
        char wplbl[48] = "";
        float wpu = 0.0f, wpv = 0.0f;
        char status[56];
        if (joyride_gps_waypoint(&wpu, &wpv, wplbl, sizeof wplbl))
            snprintf(status, sizeof status, "ACTIVE PIN: %.30s", wplbl);
        else
            snprintf(status, sizeof status, "GPS MODE: AUTO MISSION TARGET");
        SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
        SDL_RenderDebugText(r, cx0, cy0, status);

        char spray_row[48];
        float su = 0.0f, sv = 0.0f, sdm = 0.0f;
        if (joyride_game == 1 && joyride_map_nearest_shop(0, &su, &sv, &sdm))
            snprintf(spray_row, sizeof spray_row, "Route: Nearest Pay 'n' Spray (%dm)", (int)lrintf(sdm));
        else
            snprintf(spray_row, sizeof spray_row, "Route: Nearest Pay 'n' Spray");

        const char *k_gps1[6] = {
            "Route: Active Mission Target (Auto)",
            spray_row,
            "Route: Nearest Bomb Shop",
            "Route: Nearest Export Crane",
            "Reveal All City Shops on Map",
            "Open Full Poster City Map",
        };
        static const char *const k_gps2[2] = {
            "Route: Active Mission Target (Auto)",
            "Open Full Poster City Map",
        };
        int nr = joyride_game == 1 ? 6 : 2;
        for (int i = 0; i < nr; i++) {
            float ry = cy0 + 16.0f + (float)i * 17.0f;
            SDL_FRect bar = { cx0 - 2.0f, ry - 2.0f, cw + 4.0f, 14.0f };
            if (i == sel) {
                SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                SDL_RenderFillRect(r, &bar);
                SDL_SetRenderDrawColor(r, 155, 188, 15, 255);
            } else {
                SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
            }
            char line[56];
            snprintf(line, sizeof line, "%c %s", i == sel ? '>' : ' ', joyride_game == 1 ? k_gps1[i] : k_gps2[i]);
            SDL_RenderDebugText(r, cx0 + 2.0f, ry + 1.0f, line);
        }
    } else if (g_pager_tab == PAGER_TAB_FM) {
        int sel = g_pager_row[PAGER_TAB_FM];
        if (joyride_game == 1) {
            int cur = joyride_radio_current();
            int nst = joyride_radio_station_count();
            if (sel >= nst) sel = 0;
            char hdr[60];
            snprintf(hdr, sizeof hdr, "TUNED FM %02d: %.28s", cur, joyride_radio_name(cur));
            SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
            SDL_RenderDebugText(r, cx0, cy0, hdr);
            int per_col = (nst + 1) / 2;
            if (per_col < 5) per_col = 5;
            float row_step = per_col > 5 ? 16.0f : 19.0f;
            float col_w = cw * 0.5f;
            for (int i = 0; i < nst; i++) {
                int col = i / per_col;
                int rr  = i % per_col;
                float rx = cx0 + (float)col * col_w;
                float ry = cy0 + 16.0f + (float)rr * row_step;
                SDL_FRect bar = { rx - 2.0f, ry - 2.0f, col_w - 4.0f, 13.0f };
                if (i == sel) {
                    SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                    SDL_RenderFillRect(r, &bar);
                    SDL_SetRenderDrawColor(r, 155, 188, 15, 255);
                } else {
                    SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                }
                char st[28];
                snprintf(st, sizeof st, "%c%02d %.18s", (i + 1 == cur) ? '*' : ' ', i + 1, joyride_radio_name(i + 1));
                SDL_RenderDebugText(r, rx + 1.0f, ry + 1.0f, st);
            }
            const char *ctitle = joyride_radio_custom_track_title();
            char foot[64];
            if (!strcmp(joyride_radio_name(cur), "Custom FM") && ctitle[0])
                snprintf(foot, sizeof foot, "NOW PLAYING: %.32s", ctitle);
            else
                snprintf(foot, sizeof foot, "OK: TUNE STATION LIVE IN ANY VEHICLE");
            SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
            SDL_RenderDebugText(r, cx0, lcd.y + lcd.h - 14.0f, foot);
        } else {
            char hdr[56];
            snprintf(hdr, sizeof hdr, "NOW PLAYING: %.28s", joyride_gta2_radio_name());
            SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
            SDL_RenderDebugText(r, cx0, cy0, hdr);
            static const char *const k_fm2[2] = { "Previous Radio Station", "Next Radio Station" };
            for (int i = 0; i < 2; i++) {
                float ry = cy0 + 22.0f + (float)i * 20.0f;
                SDL_FRect bar = { cx0 - 2.0f, ry - 2.0f, cw + 4.0f, 15.0f };
                if (i == sel) {
                    SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                    SDL_RenderFillRect(r, &bar);
                    SDL_SetRenderDrawColor(r, 155, 188, 15, 255);
                } else {
                    SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                }
                char line[48];
                snprintf(line, sizeof line, "%c %s", i == sel ? '>' : ' ', k_fm2[i]);
                SDL_RenderDebugText(r, cx0 + 2.0f, ry + 2.0f, line);
            }
        }
    } else if (g_pager_tab == PAGER_TAB_TAXI) {
        int sel = g_pager_row[PAGER_TAB_TAXI];
        SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
        SDL_RenderDebugText(r, cx0, cy0, "TRIP SKIP / EXPRESS CAB DISPATCH");
        if (joyride_game != 1) {
            SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
            SDL_RenderDebugText(r, cx0, cy0 + 24.0f, "TAXI WARP IS AVAILABLE IN GTA 1 / LONDON.");
        } else {
            float pl[2] = { 0.5f, 0.5f }, obj[1][2];
            joyride_map_dots(pl, obj, 1);
            int32_t pwx = 0, pwy = 0, pwz = 0;
            int has_phone = joyride_savegame_last_phone(&pwx, &pwy, &pwz);
            float wpu = 0.0f, wpv = 0.0f;
            char wplbl[48] = "";
            int has_pin = joyride_gps_waypoint(&wpu, &wpv, wplbl, sizeof wplbl);

            char r0[56], r1[56];
            if (has_phone) {
                float dm = hypotf((float)pwx / 16384.0f - pl[0], (float)pwy / 16384.0f - pl[1]) * 256.0f * 5.0f;
                snprintf(r0, sizeof r0, "Cab to Contract Payphone (%dm)", (int)lrintf(dm));
            } else {
                snprintf(r0, sizeof r0, "Cab to Contract Payphone (none yet)");
            }
            if (has_pin) {
                float dm = hypotf(wpu - pl[0], wpv - pl[1]) * 256.0f * 5.0f;
                snprintf(r1, sizeof r1, "Cab to %.18s (%dm)", wplbl[0] ? wplbl : "GPS Pin", (int)lrintf(dm));
            } else {
                snprintf(r1, sizeof r1, "Cab to GPS Pin (set pin on Map)");
            }
            const char *rows[2] = { r0, r1 };
            for (int i = 0; i < 2; i++) {
                float ry = cy0 + 20.0f + (float)i * 22.0f;
                SDL_FRect bar = { cx0 - 2.0f, ry - 2.0f, cw + 4.0f, 16.0f };
                if (i == sel) {
                    SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                    SDL_RenderFillRect(r, &bar);
                    SDL_SetRenderDrawColor(r, 155, 188, 15, 255);
                } else {
                    SDL_SetRenderDrawColor(r, 15, 56, 15, 255);
                }
                char line[60];
                snprintf(line, sizeof line, "%c %.42s", i == sel ? '>' : ' ', rows[i]);
                SDL_RenderDebugText(r, cx0 + 2.0f, ry + 2.0f, line);
            }
            SDL_SetRenderDrawColor(r, 48, 98, 48, 255);
            SDL_RenderDebugText(r, cx0, cy0 + 72.0f, "SAFELY DROPS YOU ON THE NEAREST CURB.");
        }
    }

    /* Bottom molded rubber button bar */
    const char *foot = joyride_pad_is_playstation()
        ? "L1/R1:Tab  Up/Dn:Move  Cross:OK  Circle:Close"
        : "Tab/L/R:Tab  Up/Dn:Move  Enter:OK  F9/Esc:Close";
    float fw = (float)((int)strlen(foot) * 8);
    SDL_SetRenderDrawColor(r, 175, 185, 200, 255);
    SDL_RenderDebugText(r, px + (pw - fw) * 0.5f, py + ph - 16.0f, foot);
    SDL_SetRenderScale(r, 1.0f, 1.0f);
}

void joyride_guidance_on_mission_reset(void) {
    g_pinned_mission_brief[0] = 0;
    g_was_mission_active = 0;
    g_recall_until_ms = 0;
    g_tinfo.active = 0;
    joyride_retry_prompt_dismiss();
}

int joyride_hud_overlay_active(int in_play) {
    if (joyride_toast_active()) return 1;
    if (joyride_overlay_open()) return 0;
    if (in_play) {
        if (joyride_map_open()) return 1;
        if (g_pager_open) return 1;
        if (g_tinfo.active) return 1;
        if (joyride_retry_prompt_active()) return 1;
        if (g_nbriefs > 0 && SDL_GetTicks() < g_recall_until_ms) return 1;
        if (joyride_cfg.guidance) {
            float pl[2], obj[2][2];
            if (joyride_map_dots(pl, obj, 2) > 0) return 1;
        }
        if (joyride_cfg.combat_hud) return 1;
        if (g_wheel_open) return 1;
        if (player_is_under_roof(NULL, NULL, NULL, NULL, NULL)) return 1;
        if (joyride_game == 1 && joyride_net_driveby() < 0) {
            if (joyride_gta1_flying_firebombs(NULL, 1) > 0) return 1;
            if (joyride_cfg.guidance || joyride_cfg.combat_hud) return 1;
            if (g_td_banner[0] && SDL_GetTicks() < g_td_banner_until_ms) return 1;
            uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
            if (joyride_cfg.takedowns && gta1_wanted_heads(rec) > 0u) return 1;
            if (joyride_cfg.audio_cues) return 1;
        }
        return 0;
    }
    if (g_osk_open) return 1;
    if (joyride_pad_connected() && !joyride_movie_playing()) return 1;
    return 0;
}

int joyride_hud_overlay_draw(uint32_t *bgra, int w, int h, int src_pw, int src_ph, int in_play) {
    (void)src_pw;
    if (!joyride_hud_overlay_active(in_play) || w < 160 || h < 120) return 0;
    static SDL_Surface *s_surf;
    static SDL_Renderer *s_rend;
    static uint32_t *s_bgra;
    static int s_w, s_h;
    if (!s_rend || s_bgra != bgra || s_w != w || s_h != h) {
        if (s_rend) { SDL_DestroyRenderer(s_rend); s_rend = NULL; }
        if (s_surf) { SDL_DestroySurface(s_surf); s_surf = NULL; }
        s_surf = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_ARGB8888, bgra, w * 4);
        if (!s_surf) return 0;
        s_rend = SDL_CreateSoftwareRenderer(s_surf);
        if (!s_rend) { SDL_DestroySurface(s_surf); s_surf = NULL; return 0; }
        s_bgra = bgra, s_w = w, s_h = h;
    }
    SDL_Renderer *r = s_rend;
    SDL_SetRenderScale(r, 1.0f, 1.0f);
    SDL_SetRenderClipRect(r, NULL);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);

    if (!joyride_overlay_open()) {
        if (in_play) {
            if (joyride_map_open()) {
                draw_map_hud(r, w, h);
            } else {
                draw_street_turn_arrows(r, w, h);
                draw_underpass_xray(r, w, h);
                if (!joyride_view3d_active()) draw_flying_firebombs(r, w, h);
                draw_combat_hud(r, w, h);
                draw_threat_cues(r, w, h);
                if (joyride_cfg.guidance) draw_beacons(r, w, h);
                draw_takedown_hud(r, w, h);
                draw_chapter_goal_hud(r, w, h);
                draw_weapon_wheel(r, w, h);
                draw_active_timer_hud(r, w, h, src_ph);
                draw_recall_banner(r, w, h);
                draw_retry_banner(r, w, h);
                draw_pager(r, w, h);
            }
        } else {
            draw_osk(r, w, h);
        }
    }

    uint8_t ta = 255;
    const char *toast = joyride_toast_text(&ta);
    if (toast && *toast) {
        int len = (int)strlen(toast);
        float pw = (float)(len * 8 + 20);
        if (pw > (float)(w - 16)) pw = (float)(w - 16);
        float ty = (in_play && joyride_map_open()) ? 24.0f : 8.0f;
        SDL_FRect box = { ((float)w - pw) * 0.5f, ty, pw, 20.0f };
        SDL_SetRenderDrawColor(r, 14, 14, 22, (Uint8)((228u * ta) / 255u));
        SDL_RenderFillRect(r, &box);
        SDL_SetRenderDrawColor(r, 235, 200, 45, ta);
        SDL_RenderRect(r, &box);
        SDL_SetRenderDrawColor(r, 255, 255, 255, ta);
        SDL_RenderDebugText(r, box.x + 10.0f, box.y + 6.0f, toast);
    }

    SDL_RenderPresent(r);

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
