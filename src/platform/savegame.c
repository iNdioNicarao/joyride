/*
 * joyride - saving a game, which GTA itself never had.
 *
 * The pause menu (Start, or F6; overlay.c) offers Save. One save per
 * character and level: the character's name (player record +0xCC, the
 * name chosen in the front end) and the mission script's section the level
 * was loaded from ([0x6B3E28]: 1 and 2 are Liberty City's two chapters,
 * 102 and 103 San Andreas', 202 and 203 Vice City's; London's the same
 * slots), with the map's name as a check. Kept in
 * <data>/saves/<name>_<section>.sav (saves-<profile>/ for a game of its
 * own, JOYRIDE_PROFILE).
 *
 * What is kept, from the player's record (0x74F160 + 0x1BC each): the
 * score (+0xDC) and its digits as the HUD shows them (+0x10C..+0x128), the
 * multiplier (+0xE0), each weapon's ammunition (+0x13F + weapon, 1 to 4)
 * and the weapon in hand (+0x148). Not the place, the wanted level or
 * anything broken: the level always starts afresh at its spawn point, and
 * the save is put back over it on the first step of play (the first after
 * the game's menus, which run in 16-bit colour; play in 32).
 *
 * Missions: passed, or not started. The script keeps its progress in its
 * counters, objects of its own (32 bytes each at 0x5F30E8, the type first:
 * COUNTER 12, MISSION_COUNTER 66, SECRET_MISSION_COUNTER 67; the values at
 * +4 and +8; found by the script line that made them, through the table of
 * lines at 0x6561C0): which jobs were taken, whether one is under way, how
 * many missions are left (+4 of a MISSION_COUNTER, counting down). Taking a
 * job changes its counters at once, pass or fail (a failed phone job is not
 * offered again), so the counters are kept as they were at a checkpoint:
 *   - the level's start (after a save was put back) and each pass (a
 *     MISSION_COUNTER's or SECRET_MISSION_COUNTER's +4 going down) make one,
 *     following the counters for 5 s more (the level's first lines, the
 *     pass's tidying up: the job's under-way counter going back);
 *   - the first change after a checkpoint is a mission starting: the game
 *     is saved there by itself (autosave), the checkpoint's counters with
 *     the score and weapons of that moment;
 *   - a save during a mission keeps the score and weapons of the moment and
 *     the counters of the checkpoint: the pause menu warns first, with the
 *     time since the mission started.
 * Taking a phone's job also lets go of the phone (TELEPHONE objects, type
 * 7: +4, the booth's world object, becomes -1; the booth stays): kept, and
 * let go of again on loading. And the script's processes (32, each a
 * place in the script and some state; 0x6761C0..) and its commands' state
 * (timers, what each waits on; 0x676660, 24 bytes each): after the first
 * mission its main loop is another one, further on. These are kept as they
 * are once the checkpoint has settled (5 s after the level's start or a
 * pass, and again while the script's opening goes on: refresh()), with
 * each KICKSTART's list of the processes it started (version 5: what
 * KILL_SIDE_PROC ends when a job is taken), and put back on loading.
 * Put back, the counters and phones let the script's own loops offer the
 * next jobs (a failed one is offered again: it was not passed).
 *
 * Retrying a failed mission (the option "retry", off by default): the
 * checkpoint also keeps every script object (0x5F30E8, 32 bytes each: what
 * the mission's cars and people are, phones, counters), the trigger table
 * (0x771620, 210 of 32 bytes: +8 each one's state, DISABLE's 4) and, for
 * each car there before the mission (CAR, type 0, +4 its car), where it
 * stood and its model. A failure is the game's "MISSION FAILED!" or
 * "FRENZY FAILED!" (texts 2501 and 2504; the big message, 0x481320, sets
 * 0x785102 and copies its text to 0x77EC80). Once the message is gone, at
 * least RETRY_MIN_MS after it came up and with the script's processes
 * unchanged for STARTUP_STILL_MS (its way back to the phones over), the city
 * goes back by itself to the checkpoint before the mission, so the player
 * can go back to where it started and start it again: what the mission made is taken away
 * (its cars as KILL_CAR does, 0x43CE60 and 0x4773A0, unless someone is in
 * one; its people as KILL_PED, 0x477320 and 0x41A250, and off the list of
 * the mission's people), the objects, triggers, processes and commands are
 * put back (the phone rings again, a car's trigger waits again), and a car
 * from before the mission that is wrecked or was moved (a job taken by
 * getting in) is made again where the script first put it, as PARKED_ON
 * does (0x475840, 0x4770A0). The score and weapons are not touched.
 * The saves keep to "passed or not started": after a failure the
 * checkpoint stays the one before the mission (loading offers the job
 * again); only the baseline the next mission's start is seen from moves on.
 *
 * Not in a network game: everyone must play the same game.
 */
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

#define MAGIC "JRSV"
#define VERSION 5u               /* 1: no counters, 2: no phones, 3: no processes, 4: no KICKSTART lists (all still read) */
#define MAXPHONE 512
#define MAXCOUNT 256

#define OBJS 0x5F30E8u           /* the script's objects, 32 bytes each */
#define MAXOBJ 4096u
#define LINES 0x6561C0u          /* script line -> object, int16, -1 none */
#define NLINES 65536u
#define CMDS 0x676660u           /* the script's commands, 24 bytes each */
#define CMDLINES 0x693B30u       /* script line -> command, int16 */
#define MAXCMD 8192u
#define CMD_KICKSTART 89u        /* its command's +0x10: an object of its own, beyond the lines' */
#define MAXKICK 256u

/* the script's processes, 32 of them: each array by process (0x448EDD,
 * KICKSTART, fills them; 0x44919D, KILL_PROCESS, empties them) */
static const struct { uint32_t va, size; } k_proc[] = {
    { 0x6761C0, 2 }, { 0x676620, 2 }, { 0x6560B8, 2 }, { 0x676348, 2 }, { 0x656180, 2 },
    { 0x6B3DE8, 2 }, { 0x676280, 2 }, { 0x676200, 4 }, { 0x6762C8, 4 },
};
#define NPROCARR (sizeof k_proc / sizeof *k_proc)
#define PROCBYTES (32u * (2u * 7u + 4u * 2u))
enum { T_TELEPHONE = 7, T_COUNTER = 12, T_MISSIONS = 66, T_SECRETS = 67 };

typedef struct {
    char magic[4];
    uint32_t version;
    int32_t section;
    char map[32], name[32];
    int32_t score, multiplier;
    uint8_t digits[0x1C];        /* +0x10C..+0x128 */
    uint8_t ammo[4];             /* +0x140..+0x143 */
    uint32_t weapon;             /* +0x148 */
    uint32_t ncount;             /* version 2: the counters that follow */
} save_t;
typedef struct { int32_t line, a, b; } counter_t;   /* the object's +4 and +8 */

static char g_dir[4096];
static int g_menus = 1;          /* menus seen since the last level started */

/* this level's counters: their objects and lines, and the checkpoint */
static int g_n;
static uint32_t g_obj[MAXCOUNT];
static counter_t g_check[MAXCOUNT];
/* this level's phones: taking a job takes its phone out of the city (the
 * object's +4, the world object, becomes -1); kept with the checkpoint */
static int g_np;
static uint32_t g_pobj[MAXPHONE];
static int32_t g_pline[MAXPHONE];
static uint8_t g_pgone[MAXPHONE];
/* this level's processes and commands at the checkpoint */
static uint8_t g_cproc[PROCBYTES];
static uint8_t *g_ccmd;
static uint32_t g_ncmd;
/* each KICKSTART's object (no line names it): +0x10.. the processes it
 * started, which KILL_SIDE_PROC (0x4493C1) ends. Kept with the commands
 * (after them, 32 bytes each), or a process put back is one nothing ends:
 * the pointer loop between jobs went on pointing at the phones */
static uint32_t g_kcmd[MAXKICK], g_nkick;   /* the KICKSTART commands; their objects are given as they first run */
#define CMDBYTES ((size_t)g_ncmd * 24u + (size_t)g_nkick * 32u)
static int g_pend_nokick;        /* the save has none (version 4): the start-up's stay */
/* a save's processes and commands, waiting for the level's start-up to end
 * (its first processes are kicked off over its first seconds) */
static uint8_t *g_pend_proc, *g_pend_cmd;
static uint64_t g_level_t0, g_stable_t0;
static uint32_t g_stable_sig;
#define STARTUP_MIN_MS 3000      /* not before */
#define STARTUP_STILL_MS 2500    /* the processes running unchanged that long */
static uint64_t g_started;       /* when a mission started (ms); 0: none since the checkpoint */
static uint64_t g_settle;        /* until then (ms) the checkpoint follows the counters */
static int g_settle_base;        /* ...only the baseline (after a failure) */
#define SETTLE_MS 5000           /* a level's first lines, a pass's tidying up */
#define FAIL_SETTLE_MS 15000     /* a failure's tidying up: the script's way back to its phones */
/* the counters and phones a mission's start is seen from: the checkpoint's,
 * or after a failure the city as the failure left it */
static counter_t g_base[MAXCOUNT];
static uint8_t g_bgone[MAXPHONE];

/* ---- retrying: the city before the mission ---- */
#define TRIGS 0x771620u          /* 8-byte header + 210 x 32-byte triggers + 25 x 8-byte car-trig links */
#define TRIG_BASE 0x771628u      /* trigger 0..209 (32 bytes each, ends at 0x773068) */
#define NTRIG 210u
#define TRIG_CARLINKS 0x773068u  /* 25 x 8-byte {trig_id, car_id} entries (ends at 0x773130) */
#define TRIGBYTES (8u + NTRIG * 32u + 25u * 8u)
static uint8_t g_ctrig[NTRIG];
static int g_have_ctrig;
static counter_t g_pend_count[MAXCOUNT];
static uint32_t g_pend_ncount;
static int32_t g_pend_gone[MAXPHONE];
static uint32_t g_pend_ngone;
static uint8_t g_pend_trig[NTRIG];
static int g_pend_have_trig;
#define CARS 0x4BE248u           /* the cars, 0x2B0 bytes each (0x408200) */
#define CARSIZE 0x2B0u
#define PEDS 0x7284E0u           /* the people, 0x100 bytes each (0x44F500) */
enum {
    T_CAR = 0,
    T_OBJECT = 2,
    T_FUTURE = 11,
    T_FUTUREPED = 24,
    T_FUTUREDROP = 26,
    T_FUTURECAR = 29,
    T_PARKED_PIXELS = 64,
    T_PED = 99,
    T_KICK_OBJ = 100
};
typedef struct { int16_t ok, model; int32_t bx, by, rot; } carinfo_t;   /* where it stood: in blocks */
typedef struct {
    uint8_t proc[PROCBYTES], trig[TRIGBYTES];
    uint8_t *cmds, *objs;
    carinfo_t *cars;
} city_t;
static uint32_t g_nobj;          /* this level's objects */
static int32_t *g_oline;         /* each one's script line */
static city_t g_ccity, g_rcity, g_scity, g_scity_cand; /* chapter checkpoint, active retry, mid-mission sub-phone stage */
static int g_retry;              /* a failed mission to put back */
static uint64_t g_fail_t;        /* when it failed (ms) */
#define RETRY_MIN_MS 2600        /* not before, after the failure */
static int g_fail_on;            /* the failure message up, the last step */
static char g_failtxt[2][48];
static int g_have_last_phone;
static int32_t g_last_phone_wx, g_last_phone_wy, g_last_phone_wz;
static int g_have_init_phone;
static int32_t g_init_phone_wx, g_init_phone_wy, g_init_phone_wz;
static int g_stage_active;
static int g_stage_cand_idx = -1, g_stage_committed_idx = -1;
static uint64_t g_stage_cand_t0;
static int32_t g_stage_wx, g_stage_wy, g_stage_wz;
static int32_t g_stage_cand_wx, g_stage_cand_wy, g_stage_cand_wz;
static uint8_t g_pprev[MAXPHONE];
static int32_t g_cprev_a[MAXCOUNT];
static uint64_t g_death_banner_ms;

/* ---- mission & event timer doubling (< 3 min) + live timer tracker ---- */
enum {
    OP_LOCATE_STOPPED    = 0,
    OP_DESTROY           = 1,
    OP_ANSWER            = 2,
    OP_STEAL             = 3,
    OP_SURVIVE           = 4,
    OP_DUMMYON           = 8,
    OP_SENDTO            = 9,
    OP_MAKEOBJ           = 11,
    OP_OBTAIN            = 13,
    OP_BRIEF             = 15,
    OP_MPHONE            = 16,
    OP_DONOWT            = 17,
    OP_DISABLE           = 18,
    OP_ENABLE            = 19,
    OP_GOTO              = 21,
    OP_ESCORT            = 25,
    OP_ARROW             = 26,
    OP_LOCK_DOOR         = 27,
    OP_UNLOCK_DOOR       = 28,
    OP_DROP_ON           = 30,
    OP_PED_ON            = 31,
    OP_CAR_ON            = 33,
    OP_ARROW_OFF         = 36,
    OP_P_BRIEF           = 37,
    OP_PED_SENDTO        = 38,
    OP_WAIT_FOR_PED      = 39,
    OP_PED_BACK          = 40,
    OP_ARROWPED          = 51,
    OP_ARROWCAR          = 52,
    OP_REMAP_PED         = 53,
    OP_REMAP_CAR         = 54,
    OP_GOTO_DROPOFF      = 57,
    OP_CHECK_PEDBACK     = 61,
    OP_POWERUP_ON        = 64,
    OP_P_BRIEF_TIMED     = 68,
    OP_CHANGE_PED_TYPE   = 69,
    OP_DOOR_ON           = 70,
    OP_OPEN_DOOR         = 73,
    OP_CLOSE_DOOR        = 74,
    OP_PED_OUT_OF_CAR    = 75,
    OP_GET_DRIVER_INFO   = 78,
    OP_DUMMY_DRIVE_ON    = 83,
    OP_CHECK_CAR         = 85,
    OP_PARKED_ON         = 88,
    OP_KICKSTART         = 89,
    OP_IS_PED_IN_CAR     = 90,
    OP_CANCEL_BRIEFING   = 91,
    OP_NEXT_KICK         = 97,
    OP_KILL_SIDE_PROC    = 98,
    OP_KILL_SPEC_PROC    = 101,
    OP_FRENZY_CHECK      = 104,
    OP_IS_GOAL_DEAD      = 105,
    OP_GENERAL_ONSCREEN  = 106,
    OP_LOCATE            = 109,
    OP_SPEECH_BRIEF      = 110,
    OP_MOBILE_BRIEF      = 111,
    OP_PIXEL_CAR_ON      = 112,
    OP_SET_NO_COLLIDE    = 113,
    OP_PED_WEAPON        = 114,
    OP_MESSAGE_BRIEF     = 116,
    OP_PARKED_PIXELS_ON  = 117,
    OP_PED_POLICE        = 118,
    OP_IS_PED_ARRESTED   = 120,
    OP_SET_PED_SPEED     = 124,
    OP_COMPARE           = 128,
    OP_RESET             = 129,
    OP_IS_POWERUP_DONE   = 133,
    OP_STOP_FRENZY       = 134,
    OP_FRENZY_BRIEF      = 135,
    OP_KF_BRIEF_TIMED    = 137,
    OP_KF_CANCEL_BRIEF   = 138,
    OP_KF_BRIEF_GENERAL  = 139,
    OP_KF_CANCEL_GENERAL = 140,
    OP_RESET_KF          = 142,
    OP_IS_PED_STUNNED    = 149
};
enum {
    TF_SCALE_2X = 1u << 0,
    TF_PRE_RING = 1u << 1,   /* SURVIVE right before P_BRIEF_TIMED -> ANSWER / GOTO_DROPOFF */
    TF_FRENZY   = 1u << 2,   /* Kill Frenzy countdown SURVIVE */
    TF_DEADLINE = 1u << 3    /* Mission deadline SURVIVE watchdog */
};
static int32_t g_orig_arg4[MAXCMD];
static uint8_t g_cmd_tflags[MAXCMD];
static int g_applied_2x = -1;

/* the log: what saving and retrying did, printed and kept for the L4 report */
#define NLOG 40
static char g_log[NLOG][200];
static unsigned g_nlog;
static void slog(const char *fmt, ...) {
    char line[180];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[save] %s", line);
    size_t n = strlen(line);
    if (n && line[n - 1] == '\n') line[n - 1] = 0;       /* one entry a line, however long */
    snprintf(g_log[g_nlog++ % NLOG], sizeof g_log[0], "%8.1f s  %s", SDL_GetTicks() / 1000.0, line);
}

static uint32_t rec(void) { return 0x74F160u + MEM32(0x74F83C) * 0x1BCu; }

void joyride_savegame_init(const char *data_dir) {
    const char *prof = getenv("JOYRIDE_PROFILE");
    if (prof && *prof && !strchr(prof, '/') && strcmp(prof, ".") && strcmp(prof, ".."))
        snprintf(g_dir, sizeof g_dir, "%s/saves-%.64s", data_dir, prof);
    else snprintf(g_dir, sizeof g_dir, "%s/saves", data_dir);
}

static void guest_str(uint32_t va, char *out, size_t n) {
    size_t i = 0;
    for (; i + 1 < n; i++) {
        char c = (char)MEM8(va + i);
        if (!c) break;
        out[i] = c;
    }
    out[i] = 0;
}

/* this character and level's file */
static void path_of(char *out, size_t n) {
    char name[32], safe[32];
    guest_str(rec() + 0xCC, name, sizeof name);
    size_t j = 0;
    for (size_t i = 0; name[i] && j + 1 < sizeof safe; i++) {
        char c = name[i];
        safe[j++] = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? c : '_';
    }
    safe[j] = 0;
    snprintf(out, n, "%s/%s_%d.sav", g_dir, j ? safe : "player", (int32_t)MEM32(0x6B3E28));
}

/* ---- the counters -------------------------------------------------------- */

static int is_counter(int32_t t) { return t == T_COUNTER || t == T_MISSIONS || t == T_SECRETS; }

static void find_counters(void) {
    g_n = g_np = 0;
    for (uint32_t line = 0; line < NLINES; line++) {
        int32_t o = (int16_t)MEM16(LINES + 2 * line);
        if (o < 0 || (uint32_t)o >= MAXOBJ) continue;
        uint32_t a = OBJS + (uint32_t)o * 32u;
        int32_t t = (int32_t)MEM32(a);
        if (is_counter(t) && g_n < MAXCOUNT) g_obj[g_n] = a, g_check[g_n].line = (int32_t)line, g_n++;
        else if (t == T_TELEPHONE && g_np < MAXPHONE) g_pobj[g_np] = a, g_pline[g_np] = (int32_t)line, g_np++;
    }
}

static int phone_gone(int i) { return (int32_t)MEM32(g_pobj[i] + 4) < 0; }

/* the number of the script's commands: one past the highest a line names */
static uint32_t count_cmds(void) {
    int32_t hi = -1;
    for (uint32_t line = 0; line < NLINES; line++) {
        int32_t c = (int16_t)MEM16(CMDLINES + 2 * line);
        if (c > hi) hi = c;
    }
    return hi < 0 ? 0 : (uint32_t)hi + 1 > MAXCMD ? MAXCMD : (uint32_t)hi + 1;
}

/* the processes and commands: taken, put back */
/* a KICKSTART's object: given the first time it runs (0x448FEF: the first
 * free one down from 1399, type 0x64 then), 0 before; the processes it
 * started at +0x10, +0x14, +0x18 and +4 (-1 none) */
static uint32_t kick_obj(uint32_t cmd) {
    int32_t o = (int32_t)MEM32(CMDS + cmd * 24u + 0x10);
    return o > 0 && (uint32_t)o < MAXOBJ ? OBJS + (uint32_t)o * 32u : 0;
}
static void take_script(uint8_t *proc, uint8_t *cmds) {
    size_t o = 0;
    for (size_t k = 0; k < NPROCARR; k++)
        for (uint32_t i = 0; i < 32u * k_proc[k].size; i++) proc[o++] = MEM8(k_proc[k].va + i);
    for (uint32_t i = 0; i < g_ncmd * 24u; i++) cmds[i] = MEM8(CMDS + i);
    for (uint32_t k = 0; k < g_nkick; k++) {
        uint32_t a = kick_obj(g_kcmd[k]);
        for (uint32_t i = 0; i < 32; i++) cmds[g_ncmd * 24u + k * 32u + i] = a ? MEM8(a + i) : 0xFF;
    }
}
static void put_script(const uint8_t *proc, const uint8_t *cmds) {
    size_t o = 0;
    for (size_t k = 0; k < NPROCARR; k++)
        for (uint32_t i = 0; i < 32u * k_proc[k].size; i++) MEM8(k_proc[k].va + i) = proc[o++];
    for (uint32_t i = 0; i < g_ncmd * 24u; i++) MEM8(CMDS + i) = cmds[i];
    for (uint32_t k = 0; k < g_nkick; k++) {             /* the commands put back: their objects then */
        uint32_t a = kick_obj(g_kcmd[k]);
        if (a) for (uint32_t i = 0; i < 32; i++) MEM8(a + i) = cmds[g_ncmd * 24u + k * 32u + i];
    }
}
static void find_kicks(void) {
    g_nkick = 0;
    for (uint32_t i = 0; i < g_ncmd; i++) {
        if (MEM16(CMDS + i * 24u) == CMD_KICKSTART && g_nkick < MAXKICK) g_kcmd[g_nkick++] = i;
    }
}

static int32_t cmd_of_line(int32_t line) {
    if (line <= 0 || (uint32_t)line >= NLINES) return -1;
    int32_t c = (int16_t)MEM16(CMDLINES + 2u * (uint32_t)line);
    return (c >= 0 && (uint32_t)c < g_ncmd) ? c : -1;
}

static int cmd_reaches_fail(uint32_t start, int max_steps, int *is_frenzy_out) {
    if (is_frenzy_out) *is_frenzy_out = 0;
    uint32_t q[32], vis[32];
    int qh = 0, qt = 0, nvis = 0, steps = 0;
    int32_t first_a2 = (int32_t)MEM32(CMDS + start * 24u + 8u);
    int32_t nxt = (first_a2 == 0) ? (int32_t)(start + 1u) : cmd_of_line(first_a2);
    if (nxt < 0 || (uint32_t)nxt >= g_ncmd || (uint32_t)nxt == start) return 0;
    q[qt++] = (uint32_t)nxt;
    vis[nvis++] = (uint32_t)nxt;

    while (qh < qt && steps < max_steps) {
        uint32_t u = q[qh++];
        steps++;
        uint16_t op = MEM16(CMDS + u * 24u);
        int32_t a2 = (int32_t)MEM32(CMDS + u * 24u + 8u);
        int32_t a3 = (int32_t)MEM32(CMDS + u * 24u + 12u);
        int32_t a5 = (int32_t)MEM32(CMDS + u * 24u + 20u);

        if (op == OP_STOP_FRENZY || op == OP_RESET_KF || op == OP_KF_CANCEL_BRIEF ||
            op == OP_KF_CANCEL_GENERAL || (op == OP_MESSAGE_BRIEF && a5 == 2504)) {
            if (is_frenzy_out) *is_frenzy_out = 1;
            return 1;
        }
        if (op == OP_KILL_SIDE_PROC || op == OP_KILL_SPEC_PROC || op == OP_RESET ||
            op == OP_CANCEL_BRIEFING || op == OP_DISABLE || (op == OP_MESSAGE_BRIEF && a5 == 2501)) {
            return 1;
        }
        if (op == OP_ANSWER || op == OP_GOTO || op == OP_LOCATE || op == OP_LOCATE_STOPPED ||
            op == OP_STEAL || op == OP_DESTROY || op == OP_GOTO_DROPOFF || op == OP_SURVIVE)
            continue;

        int32_t edges[2] = { -1, -1 };
        int ne = 0;
        if (a2 == 0 && u + 1u < g_ncmd) edges[ne++] = (int32_t)(u + 1u);
        else if (a2 > 0) edges[ne++] = cmd_of_line(a2);

        if (op == OP_COMPARE || op == OP_CHECK_CAR || op == OP_IS_PED_IN_CAR ||
            op == OP_IS_GOAL_DEAD || op == OP_GENERAL_ONSCREEN || op == OP_FRENZY_CHECK ||
            op == OP_IS_POWERUP_DONE) {
            if (a3 == 0 && u + 1u < g_ncmd) edges[ne++] = (int32_t)(u + 1u);
            else if (a3 > 0) edges[ne++] = cmd_of_line(a3);
        }

        for (int e = 0; e < ne; e++) {
            int32_t v = edges[e];
            if (v < 0 || (uint32_t)v >= g_ncmd || (uint32_t)v == start) continue;
            int seen = 0;
            for (int k = 0; k < nvis; k++) if (vis[k] == (uint32_t)v) { seen = 1; break; }
            if (!seen && qt < 32 && nvis < 32) {
                vis[nvis++] = (uint32_t)v;
                q[qt++] = (uint32_t)v;
            }
        }
    }
    return 0;
}

static void classify_timed_cmds(void) {
    memset(g_cmd_tflags, 0, sizeof g_cmd_tflags);
    for (uint32_t c = 0; c < g_ncmd && c < MAXCMD; c++) {
        g_orig_arg4[c] = (int32_t)MEM32(CMDS + c * 24u + 0x10u);
    }
    for (uint32_t c = 0; c < g_ncmd && c < MAXCMD; c++) {
        uint16_t op = MEM16(CMDS + c * 24u);
        int32_t a3 = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
        int32_t a4 = g_orig_arg4[c];
        switch (op) {
        case OP_P_BRIEF_TIMED:
        case OP_FRENZY_BRIEF:
        case OP_KF_BRIEF_TIMED:
        case OP_KF_BRIEF_GENERAL:
            if (a4 >= 7 && a4 <= 180) g_cmd_tflags[c] |= TF_SCALE_2X;
            break;
        case OP_ANSWER:
            if (a4 >= 1 && a4 <= 90 && cmd_of_line(a3) != (int32_t)c)
                g_cmd_tflags[c] |= TF_SCALE_2X;
            break;
        case OP_GOTO_DROPOFF:
            if (a4 >= 20 && a4 <= 562 && cmd_of_line(a3) != (int32_t)c)
                g_cmd_tflags[c] |= TF_SCALE_2X;
            break;
        case OP_LOCATE_STOPPED:
        case OP_DESTROY:
        case OP_STEAL:
        case OP_GOTO:
        case OP_LOCATE:
            if (a4 >= 50 && a4 <= 4500 && cmd_of_line(a3) != (int32_t)c)
                g_cmd_tflags[c] |= TF_SCALE_2X;
            break;
        case OP_IS_POWERUP_DONE:
            if (a4 >= 500 && a4 <= 4500) g_cmd_tflags[c] |= TF_SCALE_2X;
            break;
        case OP_SURVIVE:
            if (a4 >= 50 && a4 <= 4500 && c + 2u < g_ncmd &&
                MEM16(CMDS + (c + 1u) * 24u) == OP_P_BRIEF_TIMED) {
                int32_t pbt = g_orig_arg4[c + 1u];
                uint16_t op2 = MEM16(CMDS + (c + 2u) * 24u);
                int32_t a3_2 = (int32_t)MEM32(CMDS + (c + 2u) * 24u + 0x0Cu);
                int32_t a4_2 = g_orig_arg4[c + 2u];
                int ok2 = ((op2 == OP_ANSWER && a4_2 >= 1 && a4_2 <= 90) ||
                           (op2 == OP_GOTO_DROPOFF && a4_2 >= 20 && a4_2 <= 562)) &&
                          cmd_of_line(a3_2) != (int32_t)(c + 2u);
                if (pbt >= 7 && pbt <= 180 && ok2) {
                    g_cmd_tflags[c] |= (TF_SCALE_2X | TF_PRE_RING);
                    break;
                }
            }
            if (a4 >= 175 && a4 <= 4500) {
                int is_fr = 0;
                if (cmd_reaches_fail(c, 24, &is_fr))
                    g_cmd_tflags[c] |= (uint8_t)(TF_SCALE_2X | (is_fr ? TF_FRENZY : TF_DEADLINE));
            }
            break;
        default:
            break;
        }
    }
}

static int cmd_is_active_in_proc(uint32_t c) {
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) != 0 && MEM16(0x676620u + p * 2u) == c) return 1;
    }
    return 0;
}

static int cmd_is_active_in_snap(const uint8_t *proc, uint32_t c) {
    if (!proc) return 0;
    for (uint32_t p = 0; p < 32u; p++) {
        uint16_t on = 0, idx = 0;
        memcpy(&on, proc + p * 2u, 2);
        memcpy(&idx, proc + 64u + p * 2u, 2);
        if (on && idx == c) return 1;
    }
    return 0;
}

static void patch_snap_timers(uint8_t *cmds, const uint8_t *proc, int mult) {
    if (!cmds) return;
    for (uint32_t c = 0; c < g_ncmd && c < MAXCMD; c++) {
        if (!(g_cmd_tflags[c] & TF_SCALE_2X)) continue;
        uint16_t op = 0;
        memcpy(&op, cmds + c * 24u, 2);
        if (op == OP_GOTO_DROPOFF && cmd_is_active_in_snap(proc, c)) continue;
        int32_t target = g_orig_arg4[c] * mult;
        memcpy(cmds + c * 24u + 0x10u, &target, 4);
    }
}

static void apply_timer_scale(int prev_mode, int new_mode) {
    int mult = new_mode ? 2 : 1;
    int live_toggle = (prev_mode >= 0 && prev_mode != new_mode);
    int n_scaled = 0;
    for (uint32_t c = 0; c < g_ncmd && c < MAXCMD; c++) {
        if (!(g_cmd_tflags[c] & TF_SCALE_2X)) continue;
        n_scaled++;
        uint16_t op = MEM16(CMDS + c * 24u);
        int32_t target = g_orig_arg4[c] * mult;
        if (op == OP_GOTO_DROPOFF && cmd_is_active_in_proc(c)) {
            if (live_toggle) {
                int32_t cur = (int32_t)MEM32(CMDS + c * 24u + 0x10u);
                if (cur > 0) {
                    int32_t ncur = new_mode ? cur * 2 : (cur + 1) / 2;
                    if (ncur < 1) ncur = 1;
                    MEM32(CMDS + c * 24u + 0x10u) = (uint32_t)ncur;
                }
            }
        } else {
            MEM32(CMDS + c * 24u + 0x10u) = (uint32_t)target;
        }
    }
    if (live_toggle) {
        patch_snap_timers(g_ccmd, g_cproc, mult);
        patch_snap_timers(g_ccity.cmds, g_ccity.proc, mult);
        patch_snap_timers(g_rcity.cmds, g_rcity.proc, mult);
        patch_snap_timers(g_scity.cmds, g_scity.proc, mult);
        patch_snap_timers(g_scity_cand.cmds, g_scity_cand.proc, mult);
    }

    if (live_toggle) {
        for (uint32_t p = 0; p < 32u; p++) {
            if (MEM16(0x6761C0u + p * 2u) == 0) continue;
            uint32_t c = MEM16(0x676620u + p * 2u);
            if (c >= g_ncmd || !(g_cmd_tflags[c] & TF_SCALE_2X)) continue;
            uint16_t op = MEM16(CMDS + c * 24u);
            if (op == OP_SURVIVE) {
                int32_t rem = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
                if (rem > 1) {
                    int32_t nrem = new_mode ? rem * 2 : (rem + 1) / 2;
                    if (nrem < 1) nrem = 1;
                    MEM32(CMDS + c * 24u + 0x0Cu) = (uint32_t)nrem;
                }
            } else if (op == OP_ANSWER) {
                int32_t v = (int32_t)MEM16(0x6560B8u + p * 2u);
                if (v > 10) {
                    int32_t rem = v - 10;
                    int32_t nrem = new_mode ? rem * 2 : (rem + 1) / 2;
                    if (nrem < 1) nrem = 1;
                    if (nrem > 29990) nrem = 29990;
                    MEM16(0x6560B8u + p * 2u) = (uint16_t)(nrem + 10);
                }
            } else if (op == OP_GOTO || op == OP_STEAL || op == OP_LOCATE_STOPPED || op == OP_DESTROY) {
                int32_t v = (int32_t)MEM16(0x6560B8u + p * 2u);
                if (v > 5) {
                    int32_t rem = v - 5;
                    int32_t nrem = new_mode ? rem * 2 : (rem + 1) / 2;
                    if (nrem < 1) nrem = 1;
                    if (nrem > 29995) nrem = 29995;
                    MEM16(0x6560B8u + p * 2u) = (uint16_t)(nrem + 5);
                }
            } else if (op == OP_LOCATE) {
                int32_t v = (int32_t)MEM16(0x6560B8u + p * 2u);
                if (v > 5) {
                    int32_t nrem = new_mode ? v * 2 : (v + 1) / 2;
                    if (nrem < 6) nrem = 6;
                    if (nrem > 30000) nrem = 30000;
                    MEM16(0x6560B8u + p * 2u) = (uint16_t)nrem;
                }
            }
        }
        uint32_t pi = MEM32(0x74F83Cu) & 3u;
        uint32_t kf_addrs[2] = { 0x74F2F6u + pi * 444u, 0x74F2F8u + pi * 444u };
        for (int i = 0; i < 2; i++) {
            int32_t v = (int32_t)(int16_t)MEM16(kf_addrs[i]);
            if (v > 0 && v <= 10000) {
                int32_t nv = new_mode ? v * 2 : (v + 1) / 2;
                if (nv < 1) nv = 1;
                if (nv > 20000) nv = 20000;
                MEM16(kf_addrs[i]) = (uint16_t)nv;
            }
        }
        for (uint32_t slot = 0; slot < 10u; slot++) {
            uint32_t base = 0x77F280u + slot * 0x4E0u;
            if (MEM32(base + 0x4D0u) != 5u) continue;
            uint16_t s = MEM16(base + 0x4D8u);
            if (new_mode && s > 6u && s <= 180u) MEM16(base + 0x4D8u) = (uint16_t)(s * 2u);
            else if (!new_mode && s > 12u && s <= 360u) MEM16(base + 0x4D8u) = (uint16_t)((s + 1u) / 2u);
        }
    }
    g_applied_2x = new_mode;
    slog("timers %s: %d timed cmds scaled\n", new_mode ? "2x" : "1x", n_scaled);
}

static uint32_t car_at(int32_t id);

/* Thread-safe pure read-only script object coordinate lookup (world pixels) */
static int obj_where_ro(int32_t line, int32_t *wx_out, int32_t *wy_out) {
    if (line <= 0 || (uint32_t)line >= NLINES) return 0;
    int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)line);
    if (o < 0 || (uint32_t)o >= MAXOBJ) return 0;
    uint32_t a = OBJS + (uint32_t)o * 32u;
    int32_t t = (int32_t)MEM32(a);
    int32_t id = (int32_t)MEM32(a + 4u);
    if (t == 0 || t == 5 || t == 6 || t == 18 || t == 21 || t == 22 || t == 27) {
        if (id >= 0 && id < 1024) {
            uint32_t c = car_at(id);
            if ((int16_t)MEM16(c + 8u) != -1) {
                int32_t x = (int32_t)MEM32(c + 0x48u) >> 16;
                int32_t y = (int32_t)MEM32(c + 0x5Cu) >> 16;
                if (x > 0 && x < 16384 && y > 0 && y < 16384) {
                    *wx_out = x, *wy_out = y;
                    return 1;
                }
            }
        }
    } else if (t == 3 || t == 99) {
        if (id >= 0 && id < 512) {
            uint32_t ped = PEDS + (uint32_t)id * 0x100u;
            int32_t x = (int32_t)MEM32(ped + 0x90u) >> 16;
            int32_t y = (int32_t)MEM32(ped + 0x94u) >> 16;
            if (x > 0 && x < 16384 && y > 0 && y < 16384) {
                *wx_out = x, *wy_out = y;
                return 1;
            }
        }
    }
    int32_t ox = (int32_t)MEM32(a + 0x10u);
    int32_t oy = (int32_t)MEM32(a + 0x14u);
    if (t == 1 || t == 4 || t == 10 || t == 24) {
        if (ox > 0 && ox < 16384 && oy > 0 && oy < 16384) { *wx_out = ox, *wy_out = oy; return 1; }
        return 0;
    }
    if (ox > 0 && ox < 256 && oy > 0 && oy < 256) {
        *wx_out = ox * 64 + 32, *wy_out = oy * 64 + 32;
        return 1;
    }
    if (ox >= 256 && ox < 16384 && oy >= 256 && oy < 16384) {
        *wx_out = ox, *wy_out = oy;
        return 1;
    }
    return 0;
}

static int player_pos_ro(int32_t *wx_out, int32_t *wy_out, int *on_foot_out, uint32_t *ent_id_out) {
    uint32_t r = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = MEM32(r + 0xA4u) == 2u;
    uint32_t id = MEM32(r + 0xA8u) & 0xFFFFu;
    if (on_foot_out) *on_foot_out = on_foot;
    if (ent_id_out) *ent_id_out = id;
    if (on_foot) {
        if (id >= 512u) return 0;
        uint32_t ped = PEDS + id * 0x100u;
        *wx_out = (int32_t)MEM32(ped + 0x90u) >> 16;
        *wy_out = (int32_t)MEM32(ped + 0x94u) >> 16;
        return 1;
    }
    if (id >= 1024u) return 0;
    uint32_t c = car_at((int32_t)id);
    *wx_out = (int32_t)MEM32(c + 0x48u) >> 16;
    *wy_out = (int32_t)MEM32(c + 0x5Cu) >> 16;
    return 1;
}

static int active_arrow_pos_ro(int32_t *wx_out, int32_t *wy_out) {
    if (MEM32(0x784234u) == 0u) return 0;
    uint32_t kind = MEM32(0x784744u);
    if (kind == 1u) {
        int32_t x = (int32_t)MEM32(0x78474Cu) >> 16;
        int32_t y = (int32_t)MEM32(0x784750u) >> 16;
        if (x > 0 && x < 16384 && y > 0 && y < 16384) { *wx_out = x, *wy_out = y; return 1; }
    } else if (kind == 2u) {
        uint32_t cid = MEM16(0x784748u);
        if (cid < 1024u) {
            uint32_t c = car_at((int32_t)cid);
            int32_t x = (int32_t)MEM32(c + 0x48u) >> 16;
            int32_t y = (int32_t)MEM32(c + 0x5Cu) >> 16;
            if (x > 0 && x < 16384 && y > 0 && y < 16384) { *wx_out = x, *wy_out = y; return 1; }
        }
    } else if (kind == 3u) {
        uint32_t pid = MEM16(0x784748u);
        if (pid < 512u) {
            uint32_t ped = PEDS + pid * 0x100u;
            int32_t x = (int32_t)MEM32(ped + 0x90u) >> 16;
            int32_t y = (int32_t)MEM32(ped + 0x94u) >> 16;
            if (x > 0 && x < 16384 && y > 0 && y < 16384) { *wx_out = x, *wy_out = y; return 1; }
        }
    }
    return 0;
}

int joyride_savegame_chapter_progress(int32_t *score_out, int32_t *goal_out,
                                      int *missions_left_out, int *missions_total_out) {
    static uint32_t s_sect = 0xFFFFFFFFu;
    static int s_init_missions = 0;
    if (score_out) *score_out = 0;
    if (goal_out) *goal_out = 0;
    if (missions_left_out) *missions_left_out = 0;
    if (missions_total_out) *missions_total_out = 0;
    if (joyride_game != 1 || g_menus || !MEM8(0x502F34u)) return 0;

    uint32_t pi = MEM32(0x74F83Cu) & 3u;
    int32_t score = (int32_t)MEM32(0x74F160u + pi * 444u + 0xDCu);
    if (score < 0) score = 0;

    int32_t goal = 0;
    uint32_t nc = g_ncmd ? g_ncmd : (uint32_t)MEM16(0x6998E0u);
    if (nc > 6000u) nc = 6000u;
    for (uint32_t c = 0; c < nc; c++) {
        uint32_t cmd = CMDS + c * 24u;
        if (MEM16(cmd) == 102u) { /* OP_SCORE_CHECK */
            int32_t g = (int32_t)MEM32(cmd + 4u);
            if (g >= 100000 && g <= 50000000) {
                if (goal == 0 || g < goal) goal = g;
            }
        }
    }
    int mleft = 0;
    int have_m = 0;
    uint32_t nobj = (uint32_t)MEM16(0x511CD0u);
    if (nobj == 0u || nobj > MAXOBJ) nobj = MAXOBJ;
    for (uint32_t o = 0; o < nobj; o++) {
        uint32_t a = OBJS + o * 32u;
        uint32_t t = MEM32(a);
        if (t == 41u && goal == 0) { /* TARGET_SCORE */
            int32_t g = (int32_t)MEM32(a + 4u);
            if (g < 100000 || g > 50000000) g = (int32_t)MEM32(a + 8u);
            if (g >= 100000 && g <= 50000000) goal = g;
        } else if (t == 66u) { /* MISSION_COUNTER */
            int32_t v = (int32_t)MEM32(a + 4u);
            if (v >= 0 && v <= 64) {
                mleft = (int)v;
                have_m = 1;
            }
        }
    }
    uint32_t sect = MEM32(0x6B3E28u);
    if (sect != s_sect) {
        s_sect = sect;
        s_init_missions = have_m ? mleft : 0;
    } else if (have_m && mleft > s_init_missions) {
        s_init_missions = mleft;
    }

    if (score_out) *score_out = score;
    if (goal_out) *goal_out = goal;
    if (missions_left_out) *missions_left_out = mleft;
    if (missions_total_out) *missions_total_out = s_init_missions;
    return goal > 0;
}

int joyride_savegame_active_timer(joyride_timer_info_t *out) {
    if (out) memset(out, 0, sizeof *out);
    if (joyride_game != 1 || g_menus || g_ncmd == 0 || !out) return 0;

    int32_t pwx = 0, pwy = 0;
    int on_foot = 1;
    uint32_t pl_ent = 0xFFFFFFFFu;
    int have_pl = player_pos_ro(&pwx, &pwy, &on_foot, &pl_ent);

    /* 1. Armed timed car bomb (car +0x9C == 2, fuse ticks in +0xA0 at 25 Hz) */
    uint32_t ncars = MEM32(0x501554u);
    if (ncars > 400u) ncars = 400u;
    int best_bomb_ticks = 0;
    uint32_t best_bomb_cid = 0;
    int32_t best_bomb_x = 0, best_bomb_y = 0;
    for (uint32_t i = 0; i < ncars; i++) {
        uint32_t c = car_at((int32_t)i);
        if ((int16_t)MEM16(c + 8u) == -1 || (int16_t)MEM16(c + 0xFCu) >= 100) continue;
        if (MEM32(c + 0x9Cu) != 2u) continue;
        int ticks = (int)MEM16(c + 0xA0u);
        if (ticks <= 0 || ticks > 5000) continue;
        int32_t cx = (int32_t)MEM32(c + 0x48u) >> 16;
        int32_t cy = (int32_t)MEM32(c + 0x5Cu) >> 16;
        int is_pl_car = (!on_foot && i == pl_ent);
        if (!is_pl_car && have_pl && hypotf((float)(cx - pwx), (float)(cy - pwy)) > 768.0f) continue;
        if (!best_bomb_ticks || ticks < best_bomb_ticks) {
            best_bomb_ticks = ticks;
            best_bomb_cid = i;
            best_bomb_x = cx, best_bomb_y = cy;
        }
    }
    if (best_bomb_ticks > 0) {
        int in_bomb = (!on_foot && best_bomb_cid == pl_ent);
        out->active = 1;
        out->kind = JOYRIDE_TIMER_BOMB;
        out->timer_id = 0x50000u | best_bomb_cid;
        out->secs_left = (best_bomb_ticks + 24) / 25;
        out->total_secs = 0;
        out->doubled = 0;
        out->has_target = 1;
        out->target_wx = best_bomb_x;
        out->target_wy = best_bomb_y;
        snprintf(out->why, sizeof out->why, "CAR BOMB ARMED");
        snprintf(out->what, sizeof out->what, "%s", in_bomb ? "BAIL OUT & GET CLEAR!" : "GET CLEAR OF BLAST!");
        return 1;
    }

    /* 2. Active Kill Frenzy (player KF timer or TF_FRENZY SURVIVE + live FRENZY_CHECK score) */
    uint32_t pi = MEM32(0x74F83Cu) & 3u;
    int kf1 = (int)(int16_t)MEM16(0x74F2F6u + pi * 444u);
    int kf2 = (int)(int16_t)MEM16(0x74F2F8u + pi * 444u);
    int kf_ticks = kf1 > 0 ? kf1 : (kf2 > 0 ? kf2 : 0);
    int best_fr_c = -1, best_fr_rem = 0, best_fr_tot = 0;
    int have_fr_score = 0;
    int32_t fr_cur = 0, fr_goal = 0;
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0) continue;
        uint32_t c = MEM16(0x676620u + p * 2u);
        if (c >= g_ncmd) continue;
        uint16_t op = MEM16(CMDS + c * 24u);
        if (op == OP_SURVIVE && (g_cmd_tflags[c] & TF_FRENZY)) {
            int32_t rem = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
            if (rem > 0 && (best_fr_c < 0 || rem < best_fr_rem)) {
                best_fr_c = (int)c;
                best_fr_rem = rem;
                best_fr_tot = (int32_t)MEM32(CMDS + c * 24u + 0x10u);
            }
        } else if (op == OP_FRENZY_CHECK) {
            int32_t goal = (int32_t)MEM32(CMDS + c * 24u + 0x04u);
            int32_t base_sc = (int32_t)MEM32(CMDS + c * 24u + 0x10u);
            if (goal > 0) {
                int32_t cur = (int32_t)MEM32(0x74F160u + pi * 444u + 0xDCu) - base_sc;
                if (cur < 0) cur = 0;
                have_fr_score = 1;
                fr_cur = cur;
                fr_goal = goal;
            }
        }
    }
    if (best_fr_c >= 0 || kf_ticks > 0) {
        out->active = 1;
        out->kind = JOYRIDE_TIMER_FRENZY;
        if (best_fr_c >= 0) {
            out->timer_id = 0x20000u | (uint32_t)best_fr_c;
            out->secs_left = (best_fr_rem + 24) / 25;
            out->total_secs = (best_fr_tot + 24) / 25;
            out->doubled = (g_applied_2x == 1) && ((g_cmd_tflags[best_fr_c] & TF_SCALE_2X) != 0);
        } else {
            out->timer_id = 0x28000u | (kf1 > 0 ? 1u : 2u);
            out->secs_left = (kf_ticks + 24) / 25;
            out->total_secs = 0;
            out->doubled = (g_applied_2x == 1);
        }
        out->has_score = have_fr_score;
        out->score_cur = fr_cur;
        out->score_goal = fr_goal;
        snprintf(out->why, sizeof out->why, "KILL FRENZY");
        if (have_fr_score && fr_goal > 0)
            snprintf(out->what, sizeof out->what, "SCORE $%d / $%d BEFORE TIME UP", (int)fr_cur, (int)fr_goal);
        else
            snprintf(out->what, sizeof out->what, "CAUSE MAXIMUM CHAOS!");
        return 1;
    }

    /* 3. Pre-ring SURVIVE right before P_BRIEF_TIMED -> ANSWER / GOTO_DROPOFF (visible from t=0!) */
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0) continue;
        uint32_t c = MEM16(0x676620u + p * 2u);
        if (c + 2u >= g_ncmd || !(g_cmd_tflags[c] & TF_PRE_RING)) continue;
        if (MEM16(CMDS + c * 24u) != OP_SURVIVE) continue;
        int32_t rem = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
        if (rem <= 0) continue;
        uint16_t op2 = MEM16(CMDS + (c + 2u) * 24u);
        int32_t a1_2 = (int32_t)MEM32(CMDS + (c + 2u) * 24u + 0x04u);
        int32_t a4_2 = (int32_t)MEM32(CMDS + (c + 2u) * 24u + 0x10u);
        int phase2_s = (op2 == OP_ANSWER) ? (a4_2 * 2) : ((a4_2 * 8 + 24) / 25);
        int surv_tot = ((int32_t)MEM32(CMDS + c * 24u + 0x10u) + 24) / 25;
        out->active = 1;
        out->kind = (op2 == OP_ANSWER) ? JOYRIDE_TIMER_PHONE : JOYRIDE_TIMER_DROPOFF;
        out->timer_id = 0x10000u | (c + 2u);
        out->secs_left = (rem + 24) / 25 + phase2_s;
        out->total_secs = surv_tot + phase2_s;
        out->doubled = (g_applied_2x == 1) && ((g_cmd_tflags[c] & TF_SCALE_2X) != 0);
        out->pre_ring = 1;
        out->has_target = obj_where_ro(a1_2, &out->target_wx, &out->target_wy);
        if (!out->has_target) out->has_target = active_arrow_pos_ro(&out->target_wx, &out->target_wy);
        snprintf(out->why, sizeof out->why, "%s",
                 op2 == OP_ANSWER ? "TIMED PAYPHONE CALL" : "TIMED DROP-OFF");
        snprintf(out->what, sizeof out->what, "%s",
                 op2 == OP_ANSWER ? "RACE TO RINGING PAYPHONE" : "DRIVE TO DROP-OFF ZONE");
        return 1;
    }

    /* 4. Active timed objective commands (ANSWER, GOTO_DROPOFF, GOTO, LOCATE, LOCATE_STOPPED, STEAL, DESTROY) */
    int best_s = 0, best_tot = 0, best_doubled = 0;
    uint32_t best_c = 0;
    uint16_t best_op = 0;
    int32_t best_a1 = 0;
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0) continue;
        uint32_t c = MEM16(0x676620u + p * 2u);
        if (c >= g_ncmd) continue;
        uint16_t op = MEM16(CMDS + c * 24u);
        int32_t a1 = (int32_t)MEM32(CMDS + c * 24u + 0x04u);
        int32_t a3 = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
        int32_t a4 = (int32_t)MEM32(CMDS + c * 24u + 0x10u);
        if (cmd_of_line(a3) == (int32_t)c || g_orig_arg4[c] <= 0) continue;
        int sl = 0, tot = 0;
        int dbl = (g_applied_2x == 1) && ((g_cmd_tflags[c] & TF_SCALE_2X) != 0);
        if (op == OP_ANSWER) {
            int v = (int)MEM16(0x6560B8u + p * 2u);
            if (v <= 10 || a4 <= 0) continue;
            sl = (v - 10) * 2;
            tot = a4 * 2;
        } else if (op == OP_GOTO_DROPOFF) {
            if (a4 <= 0) continue;
            sl = (a4 * 8 + 24) / 25;
            tot = ((g_orig_arg4[c] * (dbl ? 2 : 1)) * 8 + 24) / 25;
        } else if (op == OP_GOTO || op == OP_STEAL || op == OP_LOCATE_STOPPED || op == OP_DESTROY) {
            int v = (int)MEM16(0x6560B8u + p * 2u);
            if (v <= 5 || a4 <= 0) continue;
            sl = (v - 5 + 24) / 25;
            tot = (a4 + 24) / 25;
        } else if (op == OP_LOCATE) {
            int v = (int)MEM16(0x6560B8u + p * 2u);
            if (v <= 5 || a4 <= 0) continue;
            sl = (v + 24) / 25;
            tot = (a4 + 24) / 25;
        } else {
            continue;
        }
        if (sl > 0 && (!best_s || sl < best_s)) {
            best_s = sl;
            best_tot = tot;
            best_doubled = dbl;
            best_c = c;
            best_op = op;
            best_a1 = a1;
        }
    }
    if (best_s > 0) {
        out->active = 1;
        out->timer_id = 0x10000u | best_c;
        out->secs_left = best_s;
        out->total_secs = best_tot;
        out->doubled = best_doubled;
        out->has_target = obj_where_ro(best_a1, &out->target_wx, &out->target_wy);
        if (!out->has_target) out->has_target = active_arrow_pos_ro(&out->target_wx, &out->target_wy);
        switch (best_op) {
        case OP_ANSWER:
            out->kind = JOYRIDE_TIMER_PHONE;
            snprintf(out->why, sizeof out->why, "TIMED PAYPHONE CALL");
            snprintf(out->what, sizeof out->what, "ANSWER THE RINGING PAYPHONE");
            break;
        case OP_GOTO_DROPOFF:
            out->kind = JOYRIDE_TIMER_DROPOFF;
            snprintf(out->why, sizeof out->why, "TIMED DROP-OFF");
            snprintf(out->what, sizeof out->what, "DELIVER VEHICLE TO DROP-OFF");
            break;
        case OP_STEAL:
            out->kind = JOYRIDE_TIMER_MISSION;
            snprintf(out->why, sizeof out->why, "TIMED VEHICLE THEFT");
            snprintf(out->what, sizeof out->what, "STEAL THE TARGET VEHICLE");
            break;
        case OP_DESTROY:
            out->kind = JOYRIDE_TIMER_MISSION;
            snprintf(out->why, sizeof out->why, "TIMED TAKEDOWN");
            snprintf(out->what, sizeof out->what, "DESTROY THE TARGET");
            break;
        case OP_LOCATE_STOPPED:
            out->kind = JOYRIDE_TIMER_MISSION;
            snprintf(out->why, sizeof out->why, "TIMED RENDEZVOUS");
            snprintf(out->what, sizeof out->what, "STOP AT THE TARGET MARKER");
            break;
        default:
            out->kind = JOYRIDE_TIMER_MISSION;
            snprintf(out->why, sizeof out->why, "TIMED OBJECTIVE");
            snprintf(out->what, sizeof out->what, "REACH THE TARGET MARKER");
            break;
        }
        return 1;
    }

    /* 5. Active TF_DEADLINE SURVIVE watchdog */
    int best_dl_c = -1, best_dl_rem = 0, best_dl_tot = 0;
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0) continue;
        uint32_t c = MEM16(0x676620u + p * 2u);
        if (c >= g_ncmd || !(g_cmd_tflags[c] & TF_DEADLINE)) continue;
        if (MEM16(CMDS + c * 24u) != OP_SURVIVE) continue;
        int32_t rem = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
        if (rem > 0 && (best_dl_c < 0 || rem < best_dl_rem)) {
            best_dl_c = (int)c;
            best_dl_rem = rem;
            best_dl_tot = (int32_t)MEM32(CMDS + c * 24u + 0x10u);
        }
    }
    if (best_dl_c >= 0) {
        out->active = 1;
        out->kind = JOYRIDE_TIMER_DEADLINE;
        out->timer_id = 0x30000u | (uint32_t)best_dl_c;
        out->secs_left = (best_dl_rem + 24) / 25;
        out->total_secs = (best_dl_tot + 24) / 25;
        out->doubled = (g_applied_2x == 1) && ((g_cmd_tflags[best_dl_c] & TF_SCALE_2X) != 0);
        out->has_target = active_arrow_pos_ro(&out->target_wx, &out->target_wy);
        snprintf(out->why, sizeof out->why, "MISSION TIME LIMIT");
        snprintf(out->what, sizeof out->what, "%s",
                 out->has_target ? "COMPLETE OBJECTIVE AT MARKER" : "COMPLETE OBJECTIVE BEFORE TIME UP");
        return 1;
    }

    /* 6. Fallback: active state-5 native belt pager countdown */
    for (uint32_t slot = 0; slot < 10u; slot++) {
        uint32_t base = 0x77F280u + slot * 0x4E0u;
        if (MEM32(base + 0x4D0u) != 5u) continue;
        int secs = (int)MEM16(base + 0x4D8u);
        if (secs <= 0) continue;
        int is_fuse = (secs <= 6);
        out->active = 1;
        out->kind = is_fuse ? JOYRIDE_TIMER_BOMB : JOYRIDE_TIMER_PAGER;
        out->timer_id = 0x40000u | (MEM32(base + 0x4D4u) & 0xFFFFu);
        out->secs_left = secs;
        out->total_secs = 0;
        out->doubled = (g_applied_2x == 1) && !is_fuse && secs <= 360;
        out->has_target = active_arrow_pos_ro(&out->target_wx, &out->target_wy);
        snprintf(out->why, sizeof out->why, "%s", is_fuse ? "EXPLOSIVE FUSE" : "MISSION COUNTDOWN");
        snprintf(out->what, sizeof out->what, "%s",
                 is_fuse ? "GET CLEAR!" : (out->has_target ? "FOLLOW MARKER BEFORE TIME UP" : "COMPLETE TASK BEFORE TIME UP"));
        return 1;
    }
    return 0;
}

/* ---- Task 6: Mission Waypoint, .MIS Trigger & Roller-Door Inspector ------ */

static void wp_set_tag(joyride_waypoint_info_t *out, const char *txt, uint8_t r, uint8_t g, uint8_t b) {
    snprintf(out->tag, sizeof out->tag, "%s", txt);
    out->tag_rgb[0] = r;
    out->tag_rgb[1] = g;
    out->tag_rgb[2] = b;
}

static int wp_car_valid_for_door(uint32_t dva, uint32_t car_va) {
    int16_t dmode = (int16_t)MEM16(dva + 0x20u);
    if (dmode == 0 || dmode == 5) return 1;
    if (dmode == 1) {
        /* Exact Spray/Bomb shop check from 0x0047A02A..0x0047A06A */
        uint16_t model = MEM16(car_va + 0x22u);
        uint16_t cls   = MEM16(car_va + 0x34u);
        return cls == 0xEu || model == 4u || model == 5u || model == 0xFu ||
               model == 0x10u || model == 0x20u || model == 0x2Cu;
    }
    if (dmode == 2) {
        /* Exact SPECIFIC_DOOR check from 0x0047A0EC..0x0047A130 */
        int16_t req_id = (int16_t)MEM16(dva + 0x22u);
        int16_t req_rm = (int16_t)MEM16(dva + 0x24u);
        if (req_id != -1 && (int16_t)MEM16(car_va) != req_id) return 0;
        if (req_rm != -1 && (int16_t)MEM8(car_va + 0x24Cu) != req_rm) return 0;
        return 1;
    }
    if (dmode == 3) {
        /* Exact MODEL_DOOR check from 0x0047A1B2..0x0047A1D0 */
        return (int16_t)MEM16(car_va + 0x22u) == (int16_t)MEM16(dva + 0x22u);
    }
    if (dmode == 4) {
        /* Exact SPECIFIC_DOOR_BOMB check from 0x0047A252..0x0047A28A */
        int16_t req_ln = (int16_t)MEM16(dva + 0x22u);
        if (req_ln != -1 && (int16_t)MEM16(car_va + 0x134u) != req_ln) return 0;
        return MEM32(car_va + 0x9Cu) != 0u;
    }
    return 1;
}

int joyride_savegame_inspect_waypoint(int slot, float obj_wx, float obj_wy, joyride_waypoint_info_t *out) {
    (void)slot;
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    if (joyride_game != 1 || g_menus || !MEM8(0x502F34u)) return 0;

    /* 1. Player world pose (X, Y, Z) and current vehicle */
    uint32_t r = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    int on_foot = (MEM32(r + 0xA4u) == 2u);
    uint32_t pl_id = MEM32(r + 0xA8u) & 0xFFFFu;
    float pl_wx = obj_wx, pl_wy = obj_wy, pl_wz = 255.0f;
    uint32_t pl_car = 0u;
    if (on_foot && pl_id < 512u) {
        uint32_t ped = PEDS + pl_id * 0x100u;
        pl_wx = (float)(int32_t)MEM32(ped + 0x90u) / 65536.0f;
        pl_wy = (float)(int32_t)MEM32(ped + 0x94u) / 65536.0f;
        pl_wz = (float)(int32_t)MEM32(ped + 0x98u) / 65536.0f;
    } else if (!on_foot && pl_id < 1024u) {
        pl_car = car_at((int32_t)pl_id);
        pl_wx = (float)(int32_t)MEM32(pl_car + 0x48u) / 65536.0f;
        pl_wy = (float)(int32_t)MEM32(pl_car + 0x5Cu) / 65536.0f;
        pl_wz = (float)(int32_t)MEM32(pl_car + 0x258u) / 65536.0f;
        if (pl_wz < 1.0f || pl_wz > 448.0f) {
            float z2 = (float)(int32_t)MEM32(pl_car + 0x70u) / 65536.0f;
            pl_wz = (z2 >= 1.0f && z2 <= 448.0f) ? z2 : 255.0f;
        }
    }
    if (pl_wz < 1.0f || pl_wz > 448.0f) pl_wz = 255.0f;
    out->player_wz = pl_wz;
    float dist_m = hypotf(obj_wx - pl_wx, obj_wy - pl_wy) * (5.0f / 64.0f);

    /* 2. Match against GTA 1 Yellow (0x784234) and Red (0x78472C) arrows + extract target Z */
    int arrow_kind = -1;     /* 0 car, 1 point, 3 ped */
    int arrow_oid  = -1;
    float target_wz = 0.0f;
    if (MEM32(0x784234u) != 0u) {
        uint32_t k = MEM32(0x784744u);
        uint32_t oid = MEM16(0x784748u);
        float ax = -1e6f, ay = -1e6f, az = 0.0f;
        if (k == 0u && oid < 1024u) {
            uint32_t c = car_at((int32_t)oid);
            if ((int16_t)MEM16(c + 8u) != -1) {
                ax = (float)(int32_t)MEM32(c + 0x48u) / 65536.0f;
                ay = (float)(int32_t)MEM32(c + 0x5Cu) / 65536.0f;
                az = (float)(int32_t)MEM32(c + 0x258u) / 65536.0f;
                if (az < 1.0f || az > 448.0f) az = (float)(int32_t)MEM32(c + 0x70u) / 65536.0f;
            }
        } else if (k == 3u && oid < 512u) {
            uint32_t p = PEDS + oid * 0x100u;
            ax = (float)(int32_t)MEM32(p + 0x90u) / 65536.0f;
            ay = (float)(int32_t)MEM32(p + 0x94u) / 65536.0f;
            az = (float)(int32_t)MEM32(p + 0x98u) / 65536.0f;
        } else if (k == 1u) {
            ax = (float)(int32_t)MEM32(0x78474Cu) / 65536.0f;
            ay = (float)(int32_t)MEM32(0x784750u) / 65536.0f;
            az = (float)(int32_t)MEM32(0x784754u) / 65536.0f;
        }
        if (hypotf(ax - obj_wx, ay - obj_wy) <= 32.0f) {
            arrow_kind = (int)k;
            arrow_oid  = (int)oid;
            target_wz  = az;
        }
    }
    if (arrow_kind < 0 && MEM32(0x78472Cu) != 0u) {
        float ax = (float)(int32_t)MEM32(0x785110u) / 65536.0f;
        float ay = (float)(int32_t)MEM32(0x785114u) / 65536.0f;
        float az = (float)(int32_t)MEM32(0x785118u) / 65536.0f;
        if (hypotf(ax - obj_wx, ay - obj_wy) <= 32.0f) {
            arrow_kind = 1;
            target_wz  = az;
        }
    }
    if (target_wz >= 1.0f && target_wz <= 448.0f) {
        out->has_z = 1;
        out->target_wz = target_wz;
    }

    /* 3. Live Garage / Roller-Door Table (0x773220, ndoors at 0x7710F0, stride 0x28) */
    if (arrow_kind != 0 && arrow_kind != 3) {
        uint32_t ndoors = MEM32(0x7710F0u);
        if (ndoors > 64u) ndoors = 64u;
        uint32_t best_dva = 0u;
        float best_dd = 176.0f; /* <= 2.75 blocks (handles drop-off points inside a garage behind its shutter) */
        for (uint32_t di = 0; di < ndoors; di++) {
            uint32_t dva = 0x773220u + di * 0x28u;
            if (MEM32(dva + 0x08u) != 0u) continue; /* locked */
            uint32_t dbx = MEM8(dva + 0x14u);
            uint32_t dby = MEM8(dva + 0x15u);
            if (dbx == 0u && dby == 0u) continue;
            float dwx = (float)dbx * 64.0f + 32.0f;
            float dwy = (float)dby * 64.0f + 32.0f;
            float dd = hypotf(dwx - obj_wx, dwy - obj_wy);
            if (dd < best_dd) {
                best_dd = dd;
                best_dva = dva;
            }
        }
        if (best_dva != 0u) {
            int dbx = (int)MEM8(best_dva + 0x14u);
            int dby = (int)MEM8(best_dva + 0x15u);
            int dbz = (int)MEM8(best_dva + 0x16u);
            uint32_t ddir = MEM32(best_dva + 0x10u);
            float door_wz = (float)((dbz + 1) * 64 - 1);
            if (door_wz < 63.0f) door_wz = 63.0f;
            if (door_wz > 383.0f) door_wz = 383.0f;

            /* Exact approach side from sub_00474900: 0=E->W, 1=W->E, 2=S->N, 3=N->S */
            int ox = 0, oy = 0;
            if (ddir == 0u) { ox = 1; oy = 0; }
            else if (ddir == 1u) { ox = -1; oy = 0; }
            else if (ddir == 2u) { ox = 0; oy = 1; }
            else { ox = 0; oy = -1; }
            int abx = dbx + ox, aby = dby + oy;
            if (joyride_map_is_solid_wall(abx, aby, (int)door_wz) &&
                !joyride_map_is_solid_wall(dbx - ox, dby - oy, (int)door_wz)) {
                ox = -ox; oy = -oy;
                abx = dbx + ox; aby = dby + oy;
            }
            out->has_apron = 1;
            out->apron_wx  = (float)abx * 64.0f + 32.0f;
            out->apron_wy  = (float)aby * 64.0f + 32.0f;
            out->apron_wz  = door_wz;
            out->entry_dx  = (float)(-ox);
            out->entry_dy  = (float)(-oy);
            if (!out->has_z) {
                out->has_z = 1;
                out->target_wz = door_wz;
            }

            int door_ok = (!on_foot && pl_car != 0u && wp_car_valid_for_door(best_dva, pl_car));
            out->door_ok = door_ok;
            if (dist_m <= 22.0f && on_foot)
                wp_set_tag(out, "[NEED CAR]", 255, 175, 55);
            else if (dist_m <= 22.0f && !door_ok)
                wp_set_tag(out, "[WRONG VEHICLE]", 255, 85, 65);
            else
                wp_set_tag(out, "[DRIVE IN]", 75, 245, 165);
            return 1;
        }
    }

    /* 4. Inspect Active .MIS Script Processes (32 slots: active 0x6761C0, cmd 0x676620) */
    int saw_destroy = 0, saw_pickup = 0, saw_steal = 0;
    uint32_t nc = g_ncmd ? g_ncmd : (uint32_t)MEM16(0x6998E0u);
    if (nc > MAXCMD) nc = MAXCMD;
    for (uint32_t p = 0; p < 32u && !out->tag[0]; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0u) continue;
        uint32_t c = MEM16(0x676620u + p * 2u);
        if (c >= nc) continue;
        uint16_t op = MEM16(CMDS + c * 24u);
        int32_t a1  = (int32_t)MEM32(CMDS + c * 24u + 0x04u);
        int32_t a2  = (int32_t)MEM32(CMDS + c * 24u + 0x08u);

        if (op == OP_DESTROY || op == OP_IS_GOAL_DEAD) saw_destroy = 1;
        if (op == OP_WAIT_FOR_PED || op == OP_PED_BACK || op == OP_CHECK_PEDBACK || op == OP_ESCORT) saw_pickup = 1;
        if (op == OP_STEAL || op == OP_OBTAIN || op == OP_IS_PED_IN_CAR) saw_steal = 1;

        /* Check whether this command directly references our target coordinate or entity */
        int32_t tx = 0, ty = 0;
        int matched = 0;
        int obj_t = -1;
        int32_t obj_id = -1;
        if (a1 > 0 && (uint32_t)a1 < NLINES) {
            int32_t oi = (int16_t)MEM16(LINES + 2u * (uint32_t)a1);
            if (oi >= 0 && (uint32_t)oi < MAXOBJ) {
                uint32_t oa = OBJS + (uint32_t)oi * 32u;
                obj_t = (int)MEM32(oa);
                obj_id = (int32_t)MEM32(oa + 4u);
            }
            if (obj_where_ro(a1, &tx, &ty) && hypotf((float)tx - obj_wx, (float)ty - obj_wy) <= 192.0f)
                matched = 1;
        }
        if (!matched && arrow_oid >= 0 && obj_id == arrow_oid) {
            if (arrow_kind == 0 && (obj_t == 0 || obj_t == 5 || obj_t == 6 || obj_t == 18 || obj_t == 21 || obj_t == 22 || obj_t == 27))
                matched = 1;
            else if (arrow_kind == 3 && (obj_t == 3 || obj_t == 99))
                matched = 1;
        }
        if (!matched) continue;

        switch (op) {
        case OP_ANSWER:
        case OP_MPHONE:
        case OP_PED_OUT_OF_CAR:
            wp_set_tag(out, "[ON FOOT]", 95, 225, 255);
            break;
        case OP_WAIT_FOR_PED:
        case OP_PED_BACK:
        case OP_CHECK_PEDBACK:
        case OP_ESCORT:
            if (dist_m <= 20.0f) wp_set_tag(out, "[STOP NEAR]", 255, 225, 85);
            else wp_set_tag(out, "[PICK UP]", 130, 245, 120);
            break;
        case OP_STEAL:
        case OP_OBTAIN:
        case OP_IS_PED_IN_CAR:
            wp_set_tag(out, "[STEAL CAR]", 255, 215, 55);
            break;
        case OP_DESTROY:
        case OP_IS_GOAL_DEAD:
            if (arrow_kind == 3 || obj_t == 3 || obj_t == 99 || obj_t == 24)
                wp_set_tag(out, "[KILL]", 255, 80, 70);
            else
                wp_set_tag(out, "[DESTROY]", 255, 80, 70);
            break;
        case OP_GOTO_DROPOFF:
        case OP_LOCATE_STOPPED:
        case OP_LOCATE:
        case OP_GOTO: {
            if (obj_t == T_TELEPHONE) {
                wp_set_tag(out, "[ON FOOT]", 95, 225, 255);
                break;
            }
            /* Check if a2 specifies a required mission vehicle */
            int req_cid = -1;
            if (a2 > 0 && (uint32_t)a2 < NLINES) {
                int32_t oi2 = (int16_t)MEM16(LINES + 2u * (uint32_t)a2);
                if (oi2 >= 0 && (uint32_t)oi2 < MAXOBJ) {
                    uint32_t oa2 = OBJS + (uint32_t)oi2 * 32u;
                    int t2 = (int)MEM32(oa2);
                    if (t2 == 0 || t2 == 5 || t2 == 6 || t2 == 18 || t2 == 21 || t2 == 22 || t2 == 27)
                        req_cid = (int)MEM32(oa2 + 4u);
                }
            }
            int covered = joyride_map_has_roof_above((int)(obj_wx / 64.0f), (int)(obj_wy / 64.0f), (int)pl_wz);
            if (req_cid >= 0 || op == OP_GOTO_DROPOFF || covered) {
                if (dist_m <= 22.0f && on_foot)
                    wp_set_tag(out, "[NEED CAR]", 255, 175, 55);
                else if (dist_m <= 22.0f && req_cid >= 0 && (int)pl_id != req_cid)
                    wp_set_tag(out, "[WRONG VEHICLE]", 255, 85, 65);
                else
                    wp_set_tag(out, "[DRIVE IN]", 75, 245, 165);
            } else if (op == OP_LOCATE_STOPPED) {
                wp_set_tag(out, "[STOP NEAR]", 255, 225, 85);
            }
            break;
        }
        default:
            break;
        }
    }

    /* 5. Payphone, Shop (Pay 'n' Spray / Bomb / Crane), and Entity-Kind Fallbacks */
    if (!out->tag[0]) {
        /* Active untaken payphone object near target */
        for (int i = 0; i < g_np; i++) {
            if (phone_gone(i)) continue;
            int32_t pwx = 0, pwy = 0;
            if (obj_where_ro(g_pline[i], &pwx, &pwy) &&
                hypotf((float)pwx - obj_wx, (float)pwy - obj_wy) <= 96.0f) {
                wp_set_tag(out, "[ON FOOT]", 95, 225, 255);
                break;
            }
        }
    }
    if (!out->tag[0] && arrow_kind != 0 && arrow_kind != 3) {
        const joyride_shop_t *shops = NULL;
        int ns = joyride_map_shops(&shops);
        for (int s = 0; s < ns; s++) {
            float swx = shops[s].u * 16384.0f, swy = shops[s].v * 16384.0f;
            if (hypotf(swx - obj_wx, swy - obj_wy) <= 112.0f) {
                if (dist_m <= 22.0f && on_foot) wp_set_tag(out, "[NEED CAR]", 255, 175, 55);
                else wp_set_tag(out, "[DRIVE IN]", 75, 245, 165);
                break;
            }
        }
    }
    if (!out->tag[0]) {
        if (arrow_kind == 0) {
            if (saw_destroy && !saw_steal) wp_set_tag(out, "[DESTROY]", 255, 80, 70);
            else wp_set_tag(out, "[STEAL CAR]", 255, 215, 55);
        } else if (arrow_kind == 3) {
            if (saw_pickup && !saw_destroy)
                wp_set_tag(out, dist_m <= 20.0f ? "[STOP NEAR]" : "[PICK UP]",
                           dist_m <= 20.0f ? 255 : 130, dist_m <= 20.0f ? 225 : 245, dist_m <= 20.0f ? 85 : 120);
            else
                wp_set_tag(out, "[KILL]", 255, 80, 70);
        } else if (arrow_kind == 1) {
            int obx = (int)(obj_wx / 64.0f), oby = (int)(obj_wy / 64.0f);
            if (joyride_map_has_roof_above(obx, oby, (int)pl_wz)) {
                if (dist_m <= 22.0f && on_foot) wp_set_tag(out, "[NEED CAR]", 255, 175, 55);
                else wp_set_tag(out, "[DRIVE IN]", 75, 245, 165);
            }
        }
    }

    return out->tag[0] != 0 || out->has_z || out->has_apron;
}

/* ---- Task 8.3: Idle Payphone Waypoint Snap (Active Ringing Sidewalk) ----- */

static int phone_has_active_trigger(int phone_idx, int32_t pwx, int32_t pwy) {
    int32_t pl = g_pline[phone_idx];
    int32_t po = (pl >= 0 && (uint32_t)pl < NLINES) ? (int16_t)MEM16(LINES + 2u * (uint32_t)pl) : -1;
    int pbx = pwx >> 6, pby = pwy >> 6;
    for (uint32_t tid = 0; tid < NTRIG; tid++) {
        uint32_t tva = TRIG_BASE + tid * 32u;
        if (MEM32(tva + 4u) != 12u) continue; /* MPHONES */
        uint32_t st = MEM32(tva);
        if (st == 3u || st == 4u) continue;   /* consumed / disabled */
        int32_t mphone_ln = (int32_t)MEM32(tva + 8u);
        int32_t mc = cmd_of_line(mphone_ln);
        if (mc >= 0 && MEM16(CMDS + (uint32_t)mc * 24u) == OP_MPHONE) {
            int32_t first_ln = (int32_t)MEM32(CMDS + (uint32_t)mc * 24u + 4u);
            int32_t cnt      = (int32_t)MEM32(CMDS + (uint32_t)mc * 24u + 12u);
            if (cnt >= 1 && cnt <= 16) {
                if (pl >= first_ln && pl < first_ln + cnt) return 1;
                int32_t first_obj = (first_ln >= 0 && (uint32_t)first_ln < NLINES)
                                    ? (int16_t)MEM16(LINES + 2u * (uint32_t)first_ln) : -1;
                if (first_obj >= 0 && po >= first_obj && po < first_obj + cnt) return 1;
            }
        }
        int32_t tx = (int32_t)MEM8(tva + 0x10u);
        int32_t ty = (int32_t)MEM8(tva + 0x11u);
        int32_t rad = (int32_t)MEM32(tva + 0x14u);
        int32_t lim = (rad + 2 > 5) ? (rad + 2) : 5;
        if (abs(pbx - tx) <= lim && abs(pby - ty) <= lim) return 1;
    }
    return 0;
}

static void snap_phone_to_sidewalk(int32_t pwx, int32_t pwy, float *wx_out, float *wy_out) {
    int bx = pwx >> 6, by = pwy >> 6;
    if (!joyride_map_is_solid_wall(bx, by, 255)) {
        *wx_out = (float)pwx;
        *wy_out = (float)pwy;
        return;
    }
    /* Phone prop sits inside a wall/courtyard tile: shift 1 tile onto adjacent accessible sidewalk */
    static const int kdx[4] = { 0, 1, 0, -1 };
    static const int kdy[4] = { -1, 0, 1, 0 };
    for (int d = 0; d < 4; d++) {
        int nx = bx + kdx[d], ny = by + kdy[d];
        if (!joyride_map_is_solid_wall(nx, ny, 255)) {
            *wx_out = (float)nx * 64.0f + 32.0f;
            *wy_out = (float)ny * 64.0f + 32.0f;
            return;
        }
    }
    int cwx = pwx, cwy = pwy, cwz = 255;
    if (joyride_map_nearest_safe_curb(bx, by, &cwx, &cwy, &cwz)) {
        *wx_out = (float)cwx;
        *wy_out = (float)cwy;
    } else {
        *wx_out = (float)pwx;
        *wy_out = (float)pwy;
    }
}

int joyride_savegame_resolve_idle_phone(float *wx_io, float *wy_io) {
    if (joyride_game != 1 || g_menus || !MEM8(0x502F34u) || g_started != 0u || !wx_io || !wy_io)
        return 0;
    if (MEM32(0x784234u) == 0u || MEM32(0x784744u) != 1u || g_np <= 0)
        return 0;

    float ax = *wx_io, ay = *wy_io;
    int32_t best_act_x = 0, best_act_y = 0;
    float best_act_d = 1e9f;
    int32_t best_any_x = 0, best_any_y = 0;
    float best_any_d = 1e9f;
    int have_act = 0, have_any = 0;

    for (int i = 0; i < g_np; i++) {
        if (phone_gone(i)) continue;
        int32_t wo = (int32_t)MEM32(g_pobj[i] + 4u);
        if (wo < 0 || wo >= 0xDAC) continue;
        uint32_t wobj = 0x6B40D0u + (uint32_t)wo * 0x88u;
        if (MEM16(wobj + 0x0Cu) == 0u) continue; /* world object inactive/despawned */

        int32_t pwx = (int32_t)MEM32(wobj + 0x2Cu) >> 16;
        int32_t pwy = (int32_t)MEM32(wobj + 0x30u) >> 16;
        if (pwx <= 0 || pwx >= 16384 || pwy <= 0 || pwy >= 16384) {
            if (!obj_where_ro(g_pline[i], &pwx, &pwy)) continue;
        }
        float d = hypotf((float)pwx - ax, (float)pwy - ay);
        if (d < best_any_d) { best_any_d = d; best_any_x = pwx; best_any_y = pwy; have_any = 1; }
        if (phone_has_active_trigger(i, pwx, pwy) && d < best_act_d) {
            best_act_d = d; best_act_x = pwx; best_act_y = pwy; have_act = 1;
        }
    }

    if (!have_act && !have_any) return 0;
    int32_t tx = have_act ? best_act_x : best_any_x;
    int32_t ty = have_act ? best_act_y : best_any_y;
    float td   = have_act ? best_act_d : best_any_d;

    /* Already cleanly targeting a live ringing phone on open sidewalk? Leave untouched */
    if (td <= 36.0f && !joyride_map_is_solid_wall((int)(ax / 64.0f), (int)(ay / 64.0f), 255))
        return 0;

    /* Snap dead-phone / building-center idle arrow onto the live ringing phone's accessible sidewalk */
    int target_in_wall = joyride_map_is_solid_wall((int)(ax / 64.0f), (int)(ay / 64.0f), 255);
    int on_dead_phone = 0;
    for (int i = 0; i < g_np; i++) {
        if (!phone_gone(i)) continue;
        int32_t dwx = 0, dwy = 0;
        if (obj_where_ro(g_pline[i], &dwx, &dwy) && hypotf((float)dwx - ax, (float)dwy - ay) <= 72.0f) {
            on_dead_phone = 1;
            break;
        }
    }
    if (td <= 512.0f || target_in_wall || on_dead_phone) {
        snap_phone_to_sidewalk(tx, ty, wx_io, wy_io);
        return 1;
    }
    return 0;
}

static void city_free(city_t *c) {
    free(c->cmds), free(c->objs), free(c->cars);
    c->cmds = c->objs = NULL, c->cars = NULL;
}
static int city_alloc(city_t *c) {
    city_free(c);
    memset(c->proc, 0, sizeof c->proc);
    memset(c->trig, 0, sizeof c->trig);
    c->cmds = calloc(CMDBYTES ? CMDBYTES : 1, 1);
    c->objs = calloc((size_t)(g_nobj ? g_nobj : 1) * 32u, 1);
    c->cars = calloc(g_nobj ? g_nobj : 1, sizeof *c->cars);
    return c->cmds && c->objs && c->cars;
}
static void city_copy(city_t *to, const city_t *from) {
    memcpy(to->proc, from->proc, PROCBYTES), memcpy(to->trig, from->trig, TRIGBYTES);
    memcpy(to->cmds, from->cmds, CMDBYTES), memcpy(to->objs, from->objs, (size_t)g_nobj * 32u);
    memcpy(to->cars, from->cars, (size_t)g_nobj * sizeof *to->cars);
}

static uint32_t car_at(int32_t id) { return CARS + (uint32_t)id * CARSIZE; }
/* there and not wrecked (0x43E870, IS_GOAL_DEAD's: gone, or 100 damage) */
static int car_alive(int32_t id) {
    uint32_t c = car_at(id);
    return (int16_t)MEM16(c + 8) != -1 && 100 - (int16_t)MEM16(c + 0xFC) > 0;
}
/* where a script object is (0x43E680), in its units: 64 a block */
static void obj_where(int32_t line, int32_t *x, int32_t *y, int32_t *z, int32_t *rot) {
    uint32_t a[5] = { (uint32_t)line, 0x676610, 0x676614, 0x676618, 0x67660C };
    hle_call_guest(0x43E680, 5, a);
    *x = (int32_t)MEM32(0x676610), *y = (int32_t)MEM32(0x676614), *z = (int32_t)MEM32(0x676618);
    *rot = (int32_t)MEM32(0x67660C);
}

static void city_take(city_t *c) {
    if (!c->objs) return;
    take_script(c->proc, c->cmds);
    for (uint32_t i = 0; i < TRIGBYTES; i++) c->trig[i] = MEM8(TRIGS + i);
    for (uint32_t i = 0; i < g_nobj * 32u; i++) c->objs[i] = MEM8(OBJS + i);
    for (uint32_t o = 0; o < g_nobj; o++) {
        uint32_t a = OBJS + o * 32u;
        int32_t id = (int32_t)MEM32(a + 4);
        c->cars[o].ok = 0;
        if ((int32_t)MEM32(a) != T_CAR || id < 0 || id >= 1024 || g_oline[o] < 0 || !car_alive(id)) continue;
        int32_t x, y, z, rot;
        obj_where(g_oline[o], &x, &y, &z, &rot);
        c->cars[o] = (carinfo_t){ 1, (int16_t)MEM16(car_at(id) + 0x22), x >> 6, y >> 6, rot };
    }
}

/* the script's running processes (which of the 32), for "still" */
static uint32_t proc_sig(void) {
    uint32_t sig = 2166136261u;
    for (uint32_t i = 0; i < 32; i++) sig = (sig ^ MEM16(0x6761C0 + 2 * i)) * 16777619u;
    return sig;
}
static uint32_t g_snap_sig;          /* the processes running then */
static uint64_t g_cp_t;              /* when (ms) */
#define REFRESH_MS 30000             /* the script's opening, or a pass's tidying up, over by then */
static int g_failed;                 /* a mission failed since: the checkpoint is the one before it */
static uint8_t g_cp_future[MAXOBJ];  /* unspawned FUTURE* mission objects at the checkpoint */
static int g_cp_future_armed;

static int is_future_obj_type(int32_t t) {
    return t == T_FUTURE || t == T_FUTUREPED || t == T_FUTUREDROP ||
           t == T_FUTURECAR || t == T_PARKED_PIXELS;
}

static void arm_cp_future(void) {
    for (uint32_t o = 0; o < g_nobj && o < MAXOBJ; o++)
        g_cp_future[o] = (uint8_t)is_future_obj_type((int32_t)MEM32(OBJS + o * 32u));
    g_cp_future_armed = 1;
}

static int cp_future_spawned(void) {
    if (!g_cp_future_armed) return 0;
    for (uint32_t o = 0; o < g_nobj && o < MAXOBJ; o++)
        if (g_cp_future[o] && !is_future_obj_type((int32_t)MEM32(OBJS + o * 32u)))
            return 1;
    return 0;
}

static void take_trigs(uint8_t *out) {
    for (uint32_t i = 0; i < NTRIG; i++) out[i] = (uint8_t)MEM32(TRIG_BASE + i * 32u);
}

static void checkpoint(int settle) {
    g_snap_sig = proc_sig(), g_failed = 0, g_cp_t = SDL_GetTicks();
    for (int i = 0; i < g_n; i++) {
        g_check[i].a = (int32_t)MEM32(g_obj[i] + 4), g_check[i].b = (int32_t)MEM32(g_obj[i] + 8);
        g_cprev_a[i] = g_check[i].a;
    }
    for (int i = 0; i < g_np; i++) g_pgone[i] = g_pprev[i] = (uint8_t)phone_gone(i);
    if (g_ccmd) take_script(g_cproc, g_ccmd);
    take_trigs(g_ctrig), g_have_ctrig = 1;
    memcpy(g_base, g_check, sizeof g_base), memcpy(g_bgone, g_pgone, sizeof g_bgone);
    city_take(&g_ccity); /* always snapshot pre-mission city so Pause-Menu Restart Mission works even if auto-retry is off */
    if (SDL_GetTicks() - g_level_t0 >= STARTUP_MIN_MS) arm_cp_future();
    g_started = 0;
    g_stage_active = 0;
    g_stage_cand_idx = -1;
    g_stage_committed_idx = -1;
    g_stage_cand_t0 = 0;
    g_death_banner_ms = 0;
    if (settle) g_settle = SDL_GetTicks() + SETTLE_MS, g_settle_base = 0;
}

/* the script at the checkpoint taken again, the counters and phones as
 * they were: the checkpoint's time (5 s after a level's start or a pass)
 * can be in the middle of the script's opening (its briefing, then the loop
 * that points at the phones started), and a city put back there runs it
 * again, a second loop pointing at the phones through the next job. Taken
 * once the processes running have kept still, and only while nothing has
 * happened since (no mission under way or failed, no counter or phone
 * changed) and soon after the checkpoint: the opening also disables
 * triggers, as a frenzy starting does, and a frenzy changes no counter */
static void refresh(void) {
    if (g_ccmd) take_script(g_cproc, g_ccmd);
    take_trigs(g_ctrig), g_have_ctrig = 1;
    city_take(&g_ccity);
    if (SDL_GetTicks() - g_level_t0 >= STARTUP_MIN_MS) arm_cp_future();
    g_snap_sig = proc_sig();
}

/* only the baseline: the city as a failure left it */
static void baseline(void) {
    for (int i = 0; i < g_n; i++) {
        g_base[i].a = (int32_t)MEM32(g_obj[i] + 4), g_base[i].b = (int32_t)MEM32(g_obj[i] + 8);
        g_cprev_a[i] = g_base[i].a;
    }
    for (int i = 0; i < g_np; i++) g_bgone[i] = g_pprev[i] = (uint8_t)phone_gone(i);
    if (SDL_GetTicks() - g_level_t0 >= STARTUP_MIN_MS) arm_cp_future();
}

/* ---- saving ---------------------------------------------------------------- */

/* a level is under way (it started, no menu shown since), of one's own */
int joyride_savegame_can_save(void) {
    return !g_menus && joyride_net_driveby() < 0 && (int32_t)MEM32(0x6B3E28) > 0;
}

/* seconds since the mission under way started, or -1 if none */
int joyride_savegame_mission_secs(void) {
    return g_started ? (int)((SDL_GetTicks() - g_started) / 1000) : -1;
}

static int write_save(char *msg, size_t n, const char *what) {
    save_t s;
    memset(&s, 0, sizeof s);
    memcpy(s.magic, MAGIC, 4);
    s.version = VERSION;
    s.section = (int32_t)MEM32(0x6B3E28);
    guest_str(0x6B3E88, s.map, sizeof s.map);
    uint32_t r = rec();
    guest_str(r + 0xCC, s.name, sizeof s.name);
    s.score = (int32_t)MEM32(r + 0xDC), s.multiplier = (int32_t)MEM32(r + 0xE0);
    for (uint32_t i = 0; i < sizeof s.digits; i++) s.digits[i] = MEM8(r + 0x10C + i);
    for (uint32_t i = 0; i < 4; i++) s.ammo[i] = MEM8(r + 0x140 + i);
    s.weapon = MEM32(r + 0x148);
    s.ncount = (uint32_t)g_n;

    char path[4200], tmp[4300];
    mkdir(g_dir, 0755);
    path_of(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    int32_t gone[MAXPHONE];
    uint32_t ngone = 0;
    for (int i = 0; i < g_np; i++)
        if (g_pgone[i]) gone[ngone++] = g_pline[i];
    uint32_t ncmd = g_ccmd ? g_ncmd : 0;
    int ok = f && fwrite(&s, sizeof s, 1, f) == 1 && fwrite(g_check, sizeof *g_check, (size_t)g_n, f) == (size_t)g_n &&
             fwrite(&ngone, 4, 1, f) == 1 && fwrite(gone, 4, ngone, f) == ngone &&
             fwrite(&ncmd, 4, 1, f) == 1 && (!ncmd || (fwrite(g_cproc, 1, PROCBYTES, f) == PROCBYTES &&
                                                       fwrite(g_ccmd, 24, ncmd, f) == ncmd &&
                                                       fwrite(&g_nkick, 4, 1, f) == 1 &&
                                                       fwrite(g_ccmd + ncmd * 24u, 32, g_nkick, f) == g_nkick));
    if (ok) {
        uint8_t ext[8] = {
            'J', 'R', 'F', 'B', 1,
            joyride_gta1_firebomb_ammo(-1),
            (uint8_t)(joyride_gta1_active_weapon(-1, NULL) == JOYRIDE_WPN_FIREBOMB ? 1 : 0),
            0
        };
        if (fwrite(ext, 1, sizeof ext, f) != sizeof ext) ok = 0;
    }
    if (ok && ncmd && g_have_ctrig) {
        uint8_t tr_hdr[8] = {
            'J', 'R', 'T', 'R', 1, 0,
            (uint8_t)(NTRIG & 0xFFu), (uint8_t)(NTRIG >> 8)
        };
        if (fwrite(tr_hdr, 1, sizeof tr_hdr, f) != sizeof tr_hdr ||
            fwrite(g_ctrig, 1, NTRIG, f) != NTRIG)
            ok = 0;
    }
    if (f && fclose(f)) ok = 0;
    if (!ok || rename(tmp, path)) {
        snprintf(msg, n, "Save failed: %s", strerror(errno));
        remove(tmp);
        return 0;
    }
    int left = -1;
    for (int i = 0; i < g_n; i++)
        if ((int32_t)MEM32(g_obj[i]) == T_MISSIONS) left = left < 0 ? g_check[i].a : left + g_check[i].a;
    snprintf(msg, n, "Saved: %d points", s.score);
    slog("%s %s: %s, section %d, %d points x%d, %d counters (missions left %d), %u phones taken\n", what,
            path, s.name, s.section, s.score, s.multiplier, g_n, left, ngone);
    return 1;
}

int joyride_savegame_save(char *msg, size_t n) {
    if (!joyride_savegame_can_save()) { snprintf(msg, n, "Cannot save here"); return 0; }
    return write_save(msg, n, g_started ? "saved (the mission under way not kept)" : "saved");
}

/* ---- retrying ------------------------------------------------------------------- */

/* the two texts of a failure, as the level's language has them (0x47D9A0,
 * by key: the keys' strings are in the game, 0x4B3734 "2501", 0x4B3724
 * "2504"), letters and digits only: the message is copied as it is shown */
static void squeeze(const char *in, char *out, size_t n) {
    size_t j = 0;
    for (; *in && j + 1 < n; in++)
        if ((*in >= 'A' && *in <= 'Z') || (*in >= 'a' && *in <= 'z') || (*in >= '0' && *in <= '9')) out[j++] = *in;
    out[j] = 0;
}
static void fail_texts(void) {
    static const uint32_t key[2] = { 0x4B3734, 0x4B3724 };
    for (int i = 0; i < 2; i++) {
        uint32_t a = key[i];
        uint32_t p = hle_call_guest(0x47D9A0, 1, &a);
        char t[64] = "";
        if (p) guest_str(p, t, sizeof t);
        squeeze(t, g_failtxt[i], sizeof g_failtxt[i]);
    }
}
/* the message is cut into its lines where it is kept (a 0 between them:
 * "MISSION", "FAILED!"), and what follows is an older one's: read past the
 * cuts and compare the start */
static int fail_shown(void) {
    if (!MEM8(0x785102)) return 0;
    char t[44], q[48];
    for (uint32_t i = 0; i + 1 < sizeof t; i++) t[i] = MEM8(0x77EC80 + i) ? (char)MEM8(0x77EC80 + i) : ' ';
    t[sizeof t - 1] = 0;
    squeeze(t, q, sizeof q);
    for (int i = 0; i < 2; i++)
        if (g_failtxt[i][0] && !strncmp(q, g_failtxt[i], strlen(g_failtxt[i]))) return 1;
    return 0;
}

static int del_car(int32_t id) {
    uint32_t a = (uint32_t)id;
    hle_call_guest(0x43CE60, 1, &a);                      /* off the mission's cars */
    a = (uint32_t)id;
    return (uint8_t)hle_call_guest(0x4773A0, 1, &a);      /* 0: someone in it, left */
}
static void del_ped(int32_t id) {
    int32_t st = (int32_t)MEM32(PEDS + (uint32_t)id * 0x100u + 0x70);
    if (st == 0xC || st == 0x17) return;                  /* dead: the body stays */
    uint32_t a = (uint32_t)id;
    hle_call_guest(0x477320, 1, &a);
    a = (uint32_t)id;
    hle_call_guest(0x41A250, 1, &a);
    int32_t n = (int32_t)MEM32(0x6B3B80);                 /* off the mission's people, as KILL_PED */
    for (int32_t i = 0; i < n && i < 160; i++)
        if ((int32_t)MEM32(0x676390u + 4u * (uint32_t)i) == id) {
            for (int32_t k = i; k + 1 < n; k++) MEM32(0x676390u + 4u * (uint32_t)k) = MEM32(0x676394u + 4u * (uint32_t)k);
            MEM32(0x676390u + 4u * (uint32_t)(n - 1)) = 0xFFFFFFFFu;
            MEM32(0x6B3B80) = (uint32_t)(n - 1);
            break;
        }
}
/* a car where the script first put it, as PARKED_ON does */
static int32_t make_car(int32_t line, const carinfo_t *ci, int32_t bz) {
    int32_t x = ci->bx * 64, y = ci->by * 64, z = bz * 64;
    uint32_t a[6] = { (uint32_t)ci->bx, (uint32_t)ci->by, (uint32_t)bz, (uint32_t)(int32_t)ci->model, (uint32_t)ci->rot, 0 };
    int32_t id = (int16_t)hle_call_guest(0x475840, 6, a);
    if (id < 0) return -1;
    uint32_t b[6] = { (uint32_t)(x + 32), (uint32_t)(y + 32), (uint32_t)z, (uint32_t)id, (uint32_t)(int32_t)ci->model, (uint32_t)ci->rot };
    hle_call_guest(0x4770A0, 6, b);
    MEM16(car_at(id) + 0x134) = (uint16_t)line;
    MEM8(car_at(id) + 0x139) = 0;
    return id;
}

static void restore_city_snapshot(city_t *r, int manual_restart) {
    int cars = 0, peds = 0, made = 0, kept = 0;
    static int32_t gone[1024];
    int ngone = 0;
    /* what the mission made: away */
    for (uint32_t o = 0; o < g_nobj; o++) {
        uint32_t a = OBJS + o * 32u;
        int32_t t = (int32_t)MEM32(a), id = (int32_t)MEM32(a + 4);
        int32_t ot, oid;                                  /* the object before the mission */
        memcpy(&ot, r->objs + o * 32u, 4), memcpy(&oid, r->objs + o * 32u + 4, 4);
        if (id < 0 || (t == ot && id == oid)) continue;
        int seen = 0;
        for (int k = 0; k < ngone; k++) seen |= gone[k] == (t << 16 | id);
        if (seen) continue;
        if (t == T_CAR && id < 1024) { if (del_car(id)) cars++; }
        else if (t == T_PED && id < 512) del_ped(id), peds++;
        else continue;
        if (ngone < 1024) gone[ngone++] = t << 16 | id;
    }
    /* the cars from before: wrecked or moved, made again */
    static uint8_t again[MAXOBJ];
    memset(again, 0, sizeof again);
    for (uint32_t o = 0; o < g_nobj; o++) {
        const carinfo_t *ci = &r->cars[o];
        if (!ci->ok) continue;
        int32_t oid;
        memcpy(&oid, r->objs + o * 32u + 4, 4);
        int32_t x, y, z, rot;
        int alive = car_alive(oid);
        if (!alive) { again[o] = 1; continue; }           /* a wreck is left to the game */
        /* someone in it (+2 the driver, -1 none: the player who started a
         * job by getting in, or a frenzy): theirs to keep as it is, an
         * ordinary car now (+0x134 -1, as traffic, and off the mission's
         * cars), or the trigger would go off again at once; a new one
         * where it stood */
        if ((int16_t)MEM16(car_at(oid) + 2) >= 0) {
            uint32_t arg = (uint32_t)oid;
            hle_call_guest(0x43CE60, 1, &arg);
            if (MEM16(car_at(oid) + 0x134) != 0xFFFF) kept++;
            MEM16(car_at(oid) + 0x134) = 0xFFFF;
            again[o] = 1;
            continue;
        }
        obj_where(g_oline[o], &x, &y, &z, &rot);
        if (x >> 6 == ci->bx && y >> 6 == ci->by) continue;   /* where it was */
        if (del_car(oid)) again[o] = 1;
    }
    /* the script as it was */
    for (uint32_t i = 0; i < g_nobj * 32u; i++) MEM8(OBJS + i) = r->objs[i];
    for (uint32_t i = 0; i < TRIGBYTES; i++) MEM8(TRIGS + i) = r->trig[i];
    put_script(r->proc, r->cmds);
    apply_timer_scale(-1, (joyride_cfg.timer_2x && joyride_net_driveby() < 0) ? 1 : 0);
    /* not in the old one's place in the cars: what burns there (a wreck's
     * fire) is the place's, and would burn on the new car. Its +0x139 set
     * keeps the game's search for a free one (0x407AB0) off it */
    static int32_t held[MAXOBJ];
    int nheld = 0;
    for (uint32_t o = 0; o < g_nobj; o++) {
        int32_t oid;
        memcpy(&oid, r->objs + o * 32u + 4, 4);
        if (again[o] && oid >= 0 && oid < 1024 && !MEM8(car_at(oid) + 0x139))
            MEM8(car_at(oid) + 0x139) = 1, held[nheld++] = oid;
    }
    for (uint32_t o = 0; o < g_nobj; o++) {
        if (!again[o]) continue;
        uint32_t a = OBJS + o * 32u;
        int32_t oid, id = -2;
        memcpy(&oid, r->objs + o * 32u + 4, 4);
        for (uint32_t e = 0; e < o && id == -2; e++) {      /* one car for all the objects it was */
            int32_t eid;
            memcpy(&eid, r->objs + e * 32u + 4, 4);
            if (again[e] && eid == oid) id = (int32_t)MEM32(OBJS + e * 32u + 4);
        }
        if (id == -2) {
            id = make_car(g_oline[o], &r->cars[o], (int32_t)MEM32(a + 0x18));
            if (id >= 0) made++;
        }
        MEM32(a + 4) = (uint32_t)id;
    }
    for (int k = 0; k < nheld; k++) MEM8(car_at(held[k]) + 0x139) = 0;
    g_retry = 0;
    if (!manual_restart && g_stage_active && g_scity.objs) {
        /* Mid-mission sub-phone stage retry: keep chapter checkpoint (g_check/g_ccity) intact for disk saves */
        memcpy(g_base, g_check, sizeof g_base);
        memcpy(g_bgone, g_pgone, sizeof g_bgone);
        g_failed = 0;
        g_settle = 0;
        g_death_banner_ms = 0;
        g_stage_cand_idx = -1;
        g_stage_cand_t0 = 0;
        if (!g_started) g_started = SDL_GetTicks() ? SDL_GetTicks() : 1;
        for (int i = 0; i < g_np; i++) g_pprev[i] = (uint8_t)phone_gone(i);
        for (int i = 0; i < g_n; i++) g_cprev_a[i] = (int32_t)MEM32(g_obj[i] + 4);
        city_take(&g_scity);
        g_last_phone_wx = g_stage_wx;
        g_last_phone_wy = g_stage_wy;
        g_last_phone_wz = g_stage_wz;
        g_have_last_phone = 1;
        slog("retry: stage sub-phone checkpoint restored (%d cars and %d people taken away, %d cars made again, %d kept)\n",
             cars, peds, made, kept);
        joyride_retry_ready_notify(g_stage_wx, g_stage_wy, g_stage_wz);
    } else {
        checkpoint(1);
        slog("%s: pre-mission city restored (%d cars and %d people taken away, %d cars made again, %d kept)\n",
             manual_restart ? "restart mission" : "retry", cars, peds, made, kept);
        if (!manual_restart)
            joyride_retry_ready_notify(g_have_last_phone ? g_last_phone_wx : -1, g_last_phone_wy, g_last_phone_wz);
    }
}

static void retry_now(void) {
    restore_city_snapshot(&g_rcity, 0);
}

int joyride_savegame_restart_mission(char *msg, size_t n) {
    if (joyride_game != 1 || g_menus || !MEM8(0x502F34u) || joyride_net_driveby() >= 0) {
        if (msg && n > 0) snprintf(msg, n, "Mission restart unavailable here");
        return 0;
    }
    if (!g_started || !g_ccity.objs) {
        if (msg && n > 0) snprintf(msg, n, "No active mission to restart");
        return 0;
    }

    /* Eject player on foot first so any temporary mission-spawned car they were driving despawns cleanly */
    uint32_t pr = rec();
    if (MEM32(pr + 0xA4u) != 2u) {
        uint32_t cid = MEM32(pr + 0xA8u) & 0xFFFFu;
        if (cid < 1024u) {
            uint32_t car_va = car_at((int32_t)cid);
            hle_call_guest(0x44F510u, 1, &car_va);
        }
    }

    /* Clear active mission banners, subtitles, belt-pager timers, Kill Frenzy timers, and arrows */
    MEM8(0x785102u) = 0;
    MEM8(0x784740u) = 0;
    MEM8(0x77E7A4u) = 0;
    MEM8(0x7846B8u) = 0;
    MEM8(0x7850F4u) = 0;
    for (uint32_t slot = 0; slot < 10u; slot++) {
        uint32_t base = 0x77F280u + slot * 0x4E0u;
        MEM32(base + 0x4D0u) = 0u;
        MEM16(base + 0x4D8u) = 0u;
    }
    uint32_t pi = MEM32(0x74F83Cu) & 3u;
    MEM16(0x74F2F6u + pi * 444u) = 0u;
    MEM16(0x74F2F8u + pi * 444u) = 0u;
    if (MEM32(0x784234u) != 0u) hle_call_guest(0x481A00u, 0, NULL);
    MEM32(0x78472Cu) = 0u;

    int32_t warp_wx = g_have_init_phone ? g_init_phone_wx : (g_have_last_phone ? g_last_phone_wx : 0);
    int32_t warp_wy = g_have_init_phone ? g_init_phone_wy : (g_have_last_phone ? g_last_phone_wy : 0);
    int32_t warp_wz = g_have_init_phone ? g_init_phone_wz : (g_have_last_phone ? g_last_phone_wz : 255);

    city_copy(&g_rcity, &g_ccity);
    g_stage_active = 0;
    g_stage_cand_idx = g_stage_committed_idx = -1;
    g_stage_cand_t0 = 0;
    restore_city_snapshot(&g_rcity, 1);
    joyride_guidance_on_mission_reset();

    /* Ensure restored payphone triggers are enabled so the contract rings immediately */
    for (uint32_t tid = 0; tid < NTRIG; tid++) {
        uint32_t tva = TRIG_BASE + tid * 32u;
        if (MEM32(tva + 4u) != 12u) continue;
        uint32_t st = MEM32(tva);
        if (st == 3u || st == 4u) {
            uint32_t u = tid;
            hle_call_guest(0x474D10u, 1, &u);
        }
    }

    int warped = 0;
    if (warp_wx > 0 && warp_wy > 0) {
        g_last_phone_wx = warp_wx;
        g_last_phone_wy = warp_wy;
        g_last_phone_wz = warp_wz;
        g_have_last_phone = 1;
        warped = joyride_taxi_warp_gta1(warp_wx, warp_wy);
    }
    if (msg && n > 0) {
        snprintf(msg, n, "%s", warped ? "Mission restarted — answer payphone"
                                      : "Mission restarted from pre-job checkpoint");
    }
    return 1;
}

int joyride_savegame_last_phone(int32_t *wx, int32_t *wy, int32_t *wz) {
    if (!g_have_last_phone) return 0;
    if (wx) *wx = g_last_phone_wx;
    if (wy) *wy = g_last_phone_wy;
    if (wz) *wz = g_last_phone_wz;
    return 1;
}

int joyride_taxi_warp_gta1(int32_t target_wx, int32_t target_wy) {
    if (joyride_game != 1 || !joyride_savegame_can_save() || MEM8(0x785102u)) return 0;
    if (target_wx <= 0 || target_wy <= 0) return 0;
    uint32_t r = rec();
    if (MEM32(r + 0xA4u) != 2u) {
        uint32_t cid = MEM32(r + 0xA8u) & 0xFFFFu;
        if (cid >= 1024u) return 0;
        uint32_t car_va = car_at((int32_t)cid);
        hle_call_guest(0x44F510u, 1, &car_va);
        if (MEM32(r + 0xA4u) != 2u) return 0;
    }
    uint32_t pid = MEM32(r + 0xA8u) & 0xFFFFu;
    if (pid >= 512u) return 0;
    uint32_t ped_va = PEDS + pid * 0x100u;
    int wx = target_wx, wy = target_wy, wz = 255;
    joyride_map_nearest_safe_curb(target_wx >> 6, target_wy >> 6, &wx, &wy, &wz);
    if (wx < 128) wx = 128; if (wx > 16256) wx = 16256;
    if (wy < 128) wy = 128; if (wy > 16256) wy = 16256;
    uint32_t u_args[2] = { ped_va, ped_va + 0x90u };
    hle_call_guest(0x436E30u, 2, u_args);
    MEM32(ped_va + 0x90u) = (uint32_t)(wx << 16);
    MEM32(ped_va + 0x94u) = (uint32_t)(wy << 16);
    MEM32(ped_va + 0x98u) = (uint32_t)(wz << 16);
    MEM32(ped_va + 0x9Cu) = (uint32_t)(wz << 16);
    MEM16(ped_va + 0x50u) = 0;
    MEM16(ped_va + 0x02u) = 0;
    MEM16(ped_va + 0x04u) = 0;
    MEM16(ped_va + 0x06u) = 0;
    {
        float tx = (float)((target_wx & ~63) + 32) - (float)wx;
        float ty = (float)((target_wy & ~63) + 32) - (float)wy;
        if (fabsf(tx) > 1.0f || fabsf(ty) > 1.0f) {
            int ang = (int)lrintf(atan2f(tx, ty) * 1024.0f / (2.0f * (float)M_PI)) & 0x3FF;
            MEM16(ped_va + 0xA8u) = (uint16_t)ang;
        }
    }
    uint32_t l_args[6] = { 1u, pid, ped_va, ped_va + 0x90u, (uint32_t)(wx << 16), (uint32_t)(wy << 16) };
    hle_call_guest(0x436C30u, 6, l_args);
    MEM32(r + 0x1Cu) = (uint32_t)wx;
    MEM32(r + 0x20u) = (uint32_t)wy;
    slog("taxi warp: ped %u to (%d,%d,%d)\n", pid, wx, wy, wz);
    return 1;
}

/* ---- loading ----------------------------------------------------------------- */

static int apply_saved_counters(const counter_t *cnt, uint32_t ncnt) {
    int put = 0;
    for (uint32_t k = 0; k < ncnt; k++) {
        counter_t c = cnt[k];
        if (c.line < 0 || (uint32_t)c.line >= NLINES) continue;
        int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)c.line);
        if (o < 0 || (uint32_t)o >= MAXOBJ) continue;
        uint32_t a = OBJS + (uint32_t)o * 32u;
        if (!is_counter((int32_t)MEM32(a))) continue;        /* the script changed: not this counter */
        MEM32(a + 4u) = (uint32_t)c.a;
        MEM32(a + 8u) = (uint32_t)c.b;
        put++;
    }
    return put;
}

static int apply_saved_phones(const int32_t *gone, uint32_t ngone) {
    int taken = 0;
    for (uint32_t k = 0; k < ngone; k++) {
        int32_t line = gone[k];
        if (line < 0 || (uint32_t)line >= NLINES) continue;
        int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)line);
        if (o < 0 || (uint32_t)o >= MAXOBJ) continue;
        uint32_t a = OBJS + (uint32_t)o * 32u;
        if ((int32_t)MEM32(a) != T_TELEPHONE) continue;
        MEM32(a + 4u) = 0xFFFFFFFFu;                          /* as the game does: the booth stays in the city */
        taken++;
    }
    return taken;
}

static int is_door_enable_type(int32_t t) {
    return t == 9 || t == 17 || t == 31 || t == 33 || t == 35 || t == 40 || t == 52;
}

static void enable_obj_line(int32_t line) {
    if (line < 0 || (uint32_t)line >= NLINES) return;
    int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)line);
    if (o < 0 || (uint32_t)o >= MAXOBJ) return;
    uint32_t obj_va = OBJS + (uint32_t)o * 32u;
    int32_t t = (int32_t)MEM32(obj_va);
    hle_call_guest(0x43E4F0u, 1, &obj_va);
    if (!is_door_enable_type(t)) {
        int32_t tid = (int32_t)MEM32(obj_va + 4u);
        if (tid >= 0 && (uint32_t)tid < NTRIG) {
            uint32_t u = (uint32_t)tid;
            hle_call_guest(0x474D10u, 1, &u);
        }
    }
}

static void build_trig_lines(int32_t trig_line[NTRIG]) {
    for (uint32_t i = 0; i < NTRIG; i++) trig_line[i] = -1;
    for (uint32_t c = 0; c < g_ncmd && c < MAXCMD; c++) {
        uint16_t op = MEM16(CMDS + c * 24u);
        if (op != OP_ENABLE && op != OP_DISABLE) continue;
        int32_t line = (int32_t)MEM32(CMDS + c * 24u + 4u);
        if (line < 0 || (uint32_t)line >= NLINES) continue;
        int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)line);
        if (o < 0 || (uint32_t)o >= MAXOBJ) continue;
        uint32_t obj_va = OBJS + (uint32_t)o * 32u;
        int32_t t = (int32_t)MEM32(obj_va);
        if (is_door_enable_type(t)) continue;
        int32_t tid = (int32_t)MEM32(obj_va + 4u);
        if (tid >= 0 && (uint32_t)tid < NTRIG && trig_line[tid] < 0)
            trig_line[tid] = line;
    }
    for (uint32_t line = 0; line < NLINES; line++) {
        int32_t o = (int16_t)MEM16(LINES + 2u * line);
        if (o < 0 || (uint32_t)o >= MAXOBJ) continue;
        uint32_t obj_va = OBJS + (uint32_t)o * 32u;
        int32_t t = (int32_t)MEM32(obj_va);
        if (t != 8 && t != 32 && t != 34 && t != 39) continue;
        int32_t tid = (int32_t)MEM32(obj_va + 4u);
        if (tid >= 0 && (uint32_t)tid < NTRIG && trig_line[tid] < 0)
            trig_line[tid] = (int32_t)line;
    }
}

static void scan_active_proc_arrows(int *any_arrow_out, int32_t arrow_phones[64], int *nphones_out) {
    int any_arrow = 0;
    int nphones = 0;
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0) continue;
        uint32_t c0 = MEM16(0x676620u + p * 2u);
        if (c0 >= g_ncmd) continue;
        uint32_t q[64], vis[64];
        int qh = 0, qt = 0, nvis = 0, steps = 0;
        q[qt++] = c0;
        vis[nvis++] = c0;
        while (qh < qt && steps < 48) {
            uint32_t u = q[qh++];
            steps++;
            uint16_t op = MEM16(CMDS + u * 24u);
            if (op == 17u) continue;                          /* DONOWT: idle sentinel */
            int32_t a1 = (int32_t)MEM32(CMDS + u * 24u + 4u);
            int32_t a2 = (int32_t)MEM32(CMDS + u * 24u + 8u);
            int32_t a3 = (int32_t)MEM32(CMDS + u * 24u + 12u);

            if (op >= OP_ARROW && op <= 30u) {
                any_arrow = 1;
                if (op == OP_ARROW && a1 >= 0 && (uint32_t)a1 < NLINES) {
                    int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)a1);
                    if (o >= 0 && (uint32_t)o < MAXOBJ &&
                        (int32_t)MEM32(OBJS + (uint32_t)o * 32u) == T_TELEPHONE) {
                        int dup = 0;
                        for (int k = 0; k < nphones; k++)
                            if (arrow_phones[k] == a1) { dup = 1; break; }
                        if (!dup && nphones < 64) arrow_phones[nphones++] = a1;
                    }
                }
            }

            int32_t edges[2] = { -1, -1 };
            int ne = 0;
            if (a2 == 0 && u + 1u < g_ncmd) edges[ne++] = (int32_t)(u + 1u);
            else if (a2 > 0) edges[ne++] = cmd_of_line(a2);

            if (op == OP_COMPARE || op == OP_CHECK_CAR || op == OP_IS_PED_IN_CAR ||
                op == OP_IS_GOAL_DEAD || op == OP_GENERAL_ONSCREEN || op == OP_FRENZY_CHECK ||
                op == OP_IS_POWERUP_DONE) {
                if (a3 == 0 && u + 1u < g_ncmd) edges[ne++] = (int32_t)(u + 1u);
                else if (a3 > 0) edges[ne++] = cmd_of_line(a3);
            }

            for (int e = 0; e < ne; e++) {
                int32_t v = edges[e];
                if (v < 0 || (uint32_t)v >= g_ncmd) continue;
                int seen = 0;
                for (int k = 0; k < nvis; k++)
                    if (vis[k] == (uint32_t)v) { seen = 1; break; }
                if (!seen && qt < 64 && nvis < 64) {
                    vis[nvis++] = (uint32_t)v;
                    q[qt++] = (uint32_t)v;
                }
            }
        }
    }
    *any_arrow_out = any_arrow;
    *nphones_out = nphones;
}

static int phone_taken(const int32_t *gone, uint32_t ngone, int32_t line) {
    for (uint32_t k = 0; k < ngone; k++)
        if (gone[k] == line) return 1;
    return 0;
}

/* Re-enable consumed MPHONES triggers (and their PHONE_TOGG triggers) for the
 * phones still in the city. With only_available, skip phones whose job was
 * already taken (listed in gone), so a saved trigger table that still marks an
 * available phone as consumed gets repaired instead of leaving the job
 * permanently unavailable. */
static void heal_phone_triggers(int32_t trig_line[NTRIG], int32_t arrow_phones[64], int nphones,
                               int only_available, const int32_t *gone, uint32_t ngone) {
    for (uint32_t tid = 0; tid < NTRIG; tid++) {
        uint32_t tva = TRIG_BASE + tid * 32u;
        if (MEM32(tva + 4u) != 12u) continue;             /* MPHONES */
        int matched = 0;
        int32_t mphone_ln = (int32_t)MEM32(tva + 8u);
        int32_t mc = cmd_of_line(mphone_ln);
        int32_t first_ln = -1, first_obj = -1, cnt = 0;
        if (mc >= 0 && MEM16(CMDS + (uint32_t)mc * 24u) == OP_MPHONE) {
            first_ln = (int32_t)MEM32(CMDS + (uint32_t)mc * 24u + 4u);
            cnt = (int32_t)MEM32(CMDS + (uint32_t)mc * 24u + 12u);
            if (first_ln >= 0 && (uint32_t)first_ln < NLINES)
                first_obj = (int16_t)MEM16(LINES + 2u * (uint32_t)first_ln);
        }
        int32_t tx = (int32_t)MEM8(tva + 0x10u);
        int32_t ty = (int32_t)MEM8(tva + 0x11u);
        int32_t rad = (int32_t)MEM32(tva + 0x14u);
        int32_t lim = (rad + 2 > 5) ? (rad + 2) : 5;

        for (int k = 0; k < nphones && !matched; k++) {
            int32_t pl = arrow_phones[k];
            if (only_available && phone_taken(gone, ngone, pl)) continue;
            if (cnt >= 1 && cnt <= 16) {
                if (pl >= first_ln && pl < first_ln + cnt) { matched = 1; break; }
                int32_t po = (int16_t)MEM16(LINES + 2u * (uint32_t)pl);
                if (first_obj >= 0 && po >= first_obj && po < first_obj + cnt) { matched = 1; break; }
            }
            int32_t pwx = 0, pwy = 0;
            if (obj_where_ro(pl, &pwx, &pwy)) {
                if (abs((pwx >> 6) - tx) <= lim && abs((pwy >> 6) - ty) <= lim)
                    matched = 1;
            }
        }
        if (!matched) continue;

        int healed = 0;
        uint32_t cur = MEM32(tva);
        if (cur == 3u || cur == 4u) {
            if (trig_line[tid] >= 0) enable_obj_line(trig_line[tid]);
            else {
                uint32_t u = tid;
                hle_call_guest(0x474D10u, 1, &u);
            }
            healed = 1;
        }
        for (uint32_t togg = 0; togg < NTRIG; togg++) {
            uint32_t gva = TRIG_BASE + togg * 32u;
            if (MEM32(gva + 4u) != 13u) continue;         /* PHONE_TOGG */
            if (MEM32(gva + 8u) != tid) continue;
            uint32_t gcur = MEM32(gva);
            if (gcur == 3u || gcur == 4u) {
                if (trig_line[togg] >= 0) enable_obj_line(trig_line[togg]);
                else {
                    uint32_t u = togg;
                    hle_call_guest(0x474D10u, 1, &u);
                }
                healed = 1;
            }
        }
        if (healed) slog("healed payphone hub trigger %u (line %d)%s\n", tid, trig_line[tid],
                         only_available ? " [available phone]" : "");
    }
}

static int is_unspawned_future_line(int32_t line) {
    if (line < 0 || (uint32_t)line >= NLINES) return 0;
    int32_t o = (int16_t)MEM16(LINES + 2u * (uint32_t)line);
    if (o < 0 || (uint32_t)o >= MAXOBJ) return 0;
    return is_future_obj_type((int32_t)MEM32(OBJS + (uint32_t)o * 32u));
}

static int is_spawner_op(uint16_t op) {
    return op == OP_MAKEOBJ || op == OP_DROP_ON || op == OP_PED_ON ||
           op == OP_CAR_ON || op == OP_PARKED_ON || op == OP_PIXEL_CAR_ON ||
           op == OP_PARKED_PIXELS_ON;
}

static int is_entity_wait_op(uint16_t op) {
    switch (op) {
    case OP_LOCATE_STOPPED:
    case OP_DESTROY:
    case OP_STEAL:
    case OP_OBTAIN:
    case OP_GOTO:
    case OP_ESCORT:
    case OP_WAIT_FOR_PED:
    case OP_PED_BACK:
    case OP_ARROWPED:
    case OP_ARROWCAR:
    case OP_CHECK_PEDBACK:
    case OP_PED_OUT_OF_CAR:
    case OP_GET_DRIVER_INFO:
    case OP_CHECK_CAR:
    case OP_IS_PED_IN_CAR:
    case OP_IS_GOAL_DEAD:
    case OP_LOCATE:
    case OP_IS_PED_ARRESTED:
    case OP_IS_PED_STUNNED:
        return 1;
    default:
        return 0;
    }
}

static int is_stage_intro_op(uint16_t op) {
    if (is_spawner_op(op)) return 1;
    switch (op) {
    case OP_SURVIVE:
    case OP_DUMMYON:
    case OP_SENDTO:
    case OP_BRIEF:
    case OP_DISABLE:
    case OP_ENABLE:
    case OP_ARROW:
    case OP_LOCK_DOOR:
    case OP_UNLOCK_DOOR:
    case OP_ARROW_OFF:
    case OP_P_BRIEF:
    case OP_PED_SENDTO:
    case OP_ARROWPED:
    case OP_ARROWCAR:
    case OP_REMAP_PED:
    case OP_REMAP_CAR:
    case OP_POWERUP_ON:
    case OP_P_BRIEF_TIMED:
    case OP_CHANGE_PED_TYPE:
    case OP_DOOR_ON:
    case OP_OPEN_DOOR:
    case OP_CLOSE_DOOR:
    case OP_DUMMY_DRIVE_ON:
    case OP_KICKSTART:
    case OP_NEXT_KICK:
    case OP_SPEECH_BRIEF:
    case OP_MOBILE_BRIEF:
    case OP_SET_NO_COLLIDE:
    case OP_PED_WEAPON:
    case OP_PED_POLICE:
    case OP_SET_PED_SPEED:
        return 1;
    default:
        return 0;
    }
}

static int cmd_flows_into(uint32_t prev, uint32_t target) {
    int32_t a2 = (int32_t)MEM32(CMDS + prev * 24u + 8u);
    return (a2 == 0 && prev + 1u == target) ||
           (a2 > 0 && cmd_of_line(a2) == (int32_t)target);
}

/* Heal saves that captured a chained mission process after its spawner
 * (PARKED_ON/CAR_ON/PED_ON/MAKEOBJ/...) already ran: because .sav files do not
 * store OBJS, the target remains unspawned FUTURE* on reload and the process
 * stalls forever. Rewind the process to the start of its contiguous stage-intro
 * block and clean up any side processes kicked off inside that block so GTA 1
 * replays the briefings, spawners, watchdogs, and objective arrow cleanly. */
static int heal_unspawned_stage_procs(void) {
    int healed = 0;
    for (uint32_t p = 0; p < 32u; p++) {
        if (MEM16(0x6761C0u + p * 2u) == 0) continue;
        uint32_t c0 = MEM16(0x676620u + p * 2u);
        if (c0 >= g_ncmd) continue;

        uint32_t cw = c0;
        int32_t tline = -1;
        for (int step = 0; step < 8 && cw < g_ncmd; step++) {
            uint16_t op = MEM16(CMDS + cw * 24u);
            int32_t a1 = (int32_t)MEM32(CMDS + cw * 24u + 4u);
            if (is_entity_wait_op(op) && is_unspawned_future_line(a1)) {
                tline = a1;
                break;
            }
            if (!is_stage_intro_op(op)) break;
            int32_t a2 = (int32_t)MEM32(CMDS + cw * 24u + 8u);
            int32_t nxt = (a2 == 0) ? (int32_t)(cw + 1u) : cmd_of_line(a2);
            if (nxt < 0 || (uint32_t)nxt >= g_ncmd || (uint32_t)nxt == cw) break;
            cw = (uint32_t)nxt;
        }
        if (tline < 0) continue;

        int32_t c_spawn = -1;
        uint32_t cur = c0;
        for (int back = 0; back < 32 && cur > 0; back++) {
            uint32_t prev = cur - 1u;
            if (!cmd_flows_into(prev, cur)) break;
            uint16_t pop = MEM16(CMDS + prev * 24u);
            if (!is_stage_intro_op(pop)) break;
            cur = prev;
            if (is_spawner_op(pop) && (int32_t)MEM32(CMDS + cur * 24u + 4u) == tline) {
                c_spawn = (int32_t)cur;
                break;
            }
        }
        if (c_spawn < 0) continue;

        uint32_t c_start = (uint32_t)c_spawn;
        for (int back = 0; back < 32 && c_start > 0; back++) {
            uint32_t prev = c_start - 1u;
            if ((int32_t)MEM32(CMDS + prev * 24u + 8u) != 0) break;
            if (!is_stage_intro_op(MEM16(CMDS + prev * 24u))) break;
            c_start = prev;
        }

        for (uint32_t ck = c_start; ck <= c0 && ck < g_ncmd; ck++) {
            uint16_t kop = MEM16(CMDS + ck * 24u);
            if (kop == OP_KICKSTART || kop == OP_NEXT_KICK) {
                int32_t target_cmd = cmd_of_line((int32_t)MEM32(CMDS + ck * 24u + 4u));
                if (target_cmd >= 0) {
                    for (uint32_t cp = 4u; cp < 32u; cp++) {
                        if (cp == p || MEM16(0x6761C0u + cp * 2u) == 0) continue;
                        if (MEM16(0x676620u + cp * 2u) == (uint32_t)target_cmd) {
                            uint32_t u = cp;
                            hle_call_guest(0x43E2B0u, 1, &u);
                        }
                    }
                }
            }
            if (kop == OP_KICKSTART) {
                uint32_t kva = kick_obj(ck);
                if (kva != 0 && MEM32(kva) == (uint32_t)T_KICK_OBJ) {
                    static const uint32_t koffs[4] = { 0x10u, 0x14u, 0x18u, 0x04u };
                    for (int k = 0; k < 4; k++) {
                        int32_t cp = (int32_t)MEM32(kva + koffs[k]);
                        if (cp >= 4 && cp < 32 && (uint32_t)cp != p &&
                            MEM16(0x6761C0u + (uint32_t)cp * 2u) != 0) {
                            uint32_t u = (uint32_t)cp;
                            hle_call_guest(0x43E2B0u, 1, &u);
                        }
                    }
                    for (uint32_t i = 0; i < 32u; i += 4u) MEM32(kva + i) = 0xFFFFFFFFu;
                }
                MEM32(CMDS + ck * 24u + 0x10u) = 0xFFFFFFFFu;
                MEM32(CMDS + ck * 24u + 0x14u) = 0xFFFFFFFFu;
            }
        }
        for (uint32_t cs = c_start; cs <= cw && cs < g_ncmd; cs++) {
            if (MEM16(CMDS + cs * 24u) == OP_SURVIVE)
                MEM32(CMDS + cs * 24u + 0x0Cu) = 0u;
        }

        MEM16(0x676620u + p * 2u) = (uint16_t)c_start;
        MEM16(0x6560B8u + p * 2u) = 1u;
        MEM16(0x676280u + p * 2u) = 0u;
        slog("healed mid-chain mission process %u: rewound cmd %u -> %u for unspawned object line %d\n",
             p, c0, c_start, tline);
        healed++;
    }
    return healed;
}

static void restore_or_heal_triggers(void) {
    int32_t trig_line[NTRIG];
    build_trig_lines(trig_line);

    int any_arrow = 0, nphones = 0;
    int32_t arrow_phones[64];
    scan_active_proc_arrows(&any_arrow, arrow_phones, &nphones);

    if (g_pend_have_trig) {
        int changed = 0;
        for (uint32_t tid = 0; tid < NTRIG; tid++) {
            uint32_t tva = TRIG_BASE + tid * 32u;
            uint32_t cur = MEM32(tva);
            uint32_t ttype = MEM32(tva + 4u);
            if (cur == 0u && ttype == 0u && MEM32(tva + 8u) == 0u && MEM32(tva + 0x10u) == 0u)
                continue;
            uint8_t want = g_pend_trig[tid];
            if (want == 4u) {
                if (cur != 4u) {
                    uint32_t u = tid;
                    hle_call_guest(0x474D70u, 1, &u);
                    changed++;
                }
            } else if (want == 3u && ttype != 12u) {
                if (cur != 3u) {
                    MEM32(tva) = 3u;
                    changed++;
                }
            } else {
                if (cur == 3u || cur == 4u) {
                    if (trig_line[tid] >= 0) enable_obj_line(trig_line[tid]);
                    else {
                        uint32_t u = tid;
                        hle_call_guest(0x474D10u, 1, &u);
                    }
                    changed++;
                }
            }
        }
        slog("restored %d trigger states from save\n", changed);
        /* the saved trigger table can still mark an available phone as consumed;
         * repair those so the job can be taken again after a reload */
        heal_phone_triggers(trig_line, arrow_phones, nphones, 1, g_pend_gone, g_pend_ngone);
    } else {
        for (uint32_t tid = 0; tid < NTRIG; tid++) {
            uint32_t tva = TRIG_BASE + tid * 32u;
            if (MEM32(tva + 4u) != 12u) continue;             /* MPHONES */
            int matched = 0;
            int32_t mphone_ln = (int32_t)MEM32(tva + 8u);
            int32_t mc = cmd_of_line(mphone_ln);
            int32_t first_ln = -1, first_obj = -1, cnt = 0;
            if (mc >= 0 && MEM16(CMDS + (uint32_t)mc * 24u) == OP_MPHONE) {
                first_ln = (int32_t)MEM32(CMDS + (uint32_t)mc * 24u + 4u);
                cnt = (int32_t)MEM32(CMDS + (uint32_t)mc * 24u + 12u);
                if (first_ln >= 0 && (uint32_t)first_ln < NLINES)
                    first_obj = (int16_t)MEM16(LINES + 2u * (uint32_t)first_ln);
            }
            int32_t tx = (int32_t)MEM8(tva + 0x10u);
            int32_t ty = (int32_t)MEM8(tva + 0x11u);
            int32_t rad = (int32_t)MEM32(tva + 0x14u);
            int32_t lim = (rad + 2 > 5) ? (rad + 2) : 5;

            for (int k = 0; k < nphones && !matched; k++) {
                int32_t pl = arrow_phones[k];
                if (cnt >= 1 && cnt <= 16) {
                    if (pl >= first_ln && pl < first_ln + cnt) { matched = 1; break; }
                    int32_t po = (int16_t)MEM16(LINES + 2u * (uint32_t)pl);
                    if (first_obj >= 0 && po >= first_obj && po < first_obj + cnt) { matched = 1; break; }
                }
                int32_t pwx = 0, pwy = 0;
                if (obj_where_ro(pl, &pwx, &pwy)) {
                    if (abs((pwx >> 6) - tx) <= lim && abs((pwy >> 6) - ty) <= lim)
                        matched = 1;
                }
            }
            if (!matched) continue;

            int healed = 0;
            uint32_t cur = MEM32(tva);
            if (cur == 3u || cur == 4u) {
                if (trig_line[tid] >= 0) enable_obj_line(trig_line[tid]);
                else {
                    uint32_t u = tid;
                    hle_call_guest(0x474D10u, 1, &u);
                }
                healed = 1;
            }
            for (uint32_t togg = 0; togg < NTRIG; togg++) {
                uint32_t gva = TRIG_BASE + togg * 32u;
                if (MEM32(gva + 4u) != 13u) continue;         /* PHONE_TOGG */
                if (MEM32(gva + 8u) != tid) continue;
                uint32_t gcur = MEM32(gva);
                if (gcur == 3u || gcur == 4u) {
                    if (trig_line[togg] >= 0) enable_obj_line(trig_line[togg]);
                    else {
                        uint32_t u = togg;
                        hle_call_guest(0x474D10u, 1, &u);
                    }
                    healed = 1;
                }
            }
            if (healed) slog("healed payphone hub trigger %u (line %d)\n", tid, trig_line[tid]);
        }
    }

    if (!any_arrow && MEM32(0x784234u) != 0u)
        hle_call_guest(0x481A00u, 0, NULL);
}

/* the save for this character and level, put back over the level just
 * started */
static void load(void) {
    if (joyride_net_driveby() >= 0 || (int32_t)MEM32(0x6B3E28) <= 0) return;
    g_pend_ncount = 0;
    g_pend_ngone = 0;
    g_pend_have_trig = 0;
    char path[4200];
    path_of(path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    save_t s;
    memset(&s, 0, sizeof s);
    size_t v1 = sizeof s - sizeof s.ncount;               /* a version 1 file ends before ncount */
    int ok = fread(&s, 1, sizeof s, f) >= v1;
    char map[32];
    guest_str(0x6B3E88, map, sizeof map);
    if (!ok || memcmp(s.magic, MAGIC, 4) || s.version < 1 || s.version > VERSION ||
        s.section != (int32_t)MEM32(0x6B3E28) || strncmp(s.map, map, sizeof map)) {
        slog("%s: not this level's, left alone\n", path);
        fclose(f);
        return;
    }
    uint32_t r = rec();
    MEM32(r + 0xDC) = (uint32_t)s.score, MEM32(r + 0xE0) = (uint32_t)s.multiplier;
    for (uint32_t i = 0; i < sizeof s.digits; i++) MEM8(r + 0x10C + i) = s.digits[i];
    for (uint32_t i = 0; i < 4; i++) MEM8(r + 0x140 + i) = s.ammo[i];
    MEM32(r + 0x148) = s.weapon;
    joyride_gta1_set_firebomb(-1, 0u, 0);
    int put = 0;
    /* mission progress only from a save that has all of it (version 4): the
     * counters and phones without the processes left the script waiting on
     * a job already taken, and no job came */
    if (s.version >= 4) {
        for (uint32_t k = 0; k < s.ncount; k++) {
            counter_t c;
            if (fread(&c, sizeof c, 1, f) != 1) break;
            if (g_pend_ncount < MAXCOUNT) g_pend_count[g_pend_ncount++] = c;
        }
        put = apply_saved_counters(g_pend_count, g_pend_ncount);
    }
    int taken = 0;
    uint32_t ngone = 0;
    if (s.version >= 4 && fread(&ngone, 4, 1, f) == 1) {  /* the phones whose jobs were taken: out of the city */
        for (uint32_t k = 0; k < ngone; k++) {
            int32_t line;
            if (fread(&line, 4, 1, f) != 1) break;
            if (line >= 0 && (uint32_t)line < NLINES && g_pend_ngone < MAXPHONE)
                g_pend_gone[g_pend_ngone++] = line;
        }
        taken = apply_saved_phones(g_pend_gone, g_pend_ngone);
    }
    int procs = 0;
    uint32_t ncmd = 0;
    if (s.version >= 4 && fread(&ncmd, 4, 1, f) == 1 && ncmd && ncmd == count_cmds()) {
        uint8_t *proc = malloc(PROCBYTES), *cmds = malloc(CMDBYTES);
        if (proc && cmds && fread(proc, 1, PROCBYTES, f) == PROCBYTES && fread(cmds, 24, ncmd, f) == ncmd) {
            uint32_t nkick = 0;
            g_pend_nokick = !(s.version >= 5 && fread(&nkick, 4, 1, f) == 1 && nkick == g_nkick &&
                              fread(cmds + ncmd * 24u, 32, nkick, f) == nkick);
            g_pend_proc = proc, g_pend_cmd = cmds, proc = cmds = NULL;   /* put back once the start-up is over */
            procs = 1;
        }
        free(proc), free(cmds);
    }
    {
        uint8_t ext[8];
        while (fread(ext, 1, sizeof ext, f) == sizeof ext) {
            if (!memcmp(ext, "JRFB", 4) && ext[4] == 1) {
                joyride_gta1_set_firebomb(-1, ext[5], ext[6]);
            } else if (!memcmp(ext, "JRTR", 4) && ext[4] == 1) {
                uint32_t len = (uint32_t)ext[6] | ((uint32_t)ext[7] << 8);
                if (len == NTRIG && fread(g_pend_trig, 1, NTRIG, f) == NTRIG)
                    g_pend_have_trig = 1;
                else if (len > 0)
                    fseek(f, (long)len, SEEK_CUR);
            } else {
                break;
            }
        }
    }
    fclose(f);
    slog("loaded %s: %d points x%d, %d counters, %d phones taken, processes %s%s\n", path, s.score,
            s.multiplier, put, taken, procs ? "to put back after the start-up" : "not in the save",
            g_pend_have_trig ? ", triggers saved" : "");
}

/* ---- each step ---------------------------------------------------------------- */

void joyride_savegame_menus(void) { g_menus = 1; }

void joyride_savegame_step(void) {
    if (g_menus) {                                        /* the first step of a level */
        g_menus = 0;
        g_ncmd = count_cmds();
        find_kicks();
        free(g_ccmd);
        g_ccmd = g_ncmd ? malloc(CMDBYTES) : NULL;
        free(g_pend_proc), free(g_pend_cmd);
        g_pend_proc = g_pend_cmd = NULL;
        g_have_ctrig = 0;
        g_pend_ncount = 0;
        g_pend_ngone = 0;
        g_pend_have_trig = 0;
        g_level_t0 = g_stable_t0 = SDL_GetTicks(), g_stable_sig = 0;
        g_nobj = 0;
        for (uint32_t line = 0; line < NLINES; line++) {
            int32_t o = (int16_t)MEM16(LINES + 2 * line);
            if (o >= 0 && (uint32_t)o < MAXOBJ && (uint32_t)o + 1 > g_nobj) g_nobj = (uint32_t)o + 1;
        }
        free(g_oline);
        g_oline = malloc((size_t)(g_nobj ? g_nobj : 1) * sizeof *g_oline);
        for (uint32_t o = 0; g_oline && o < g_nobj; o++) g_oline[o] = -1;
        for (uint32_t line = 0; g_oline && line < NLINES; line++) {
            int32_t o = (int16_t)MEM16(LINES + 2 * line);
            if (o >= 0 && (uint32_t)o < g_nobj && g_oline[o] < 0) g_oline[o] = (int32_t)line;
        }
        if (!g_oline || !city_alloc(&g_ccity) || !city_alloc(&g_rcity) ||
            !city_alloc(&g_scity) || !city_alloc(&g_scity_cand)) {
            city_free(&g_ccity), city_free(&g_rcity), city_free(&g_scity), city_free(&g_scity_cand);
        }
        g_retry = g_fail_on = 0;
        g_have_last_phone = 0;
        g_have_init_phone = 0;
        g_stage_active = 0;
        g_stage_cand_idx = g_stage_committed_idx = -1;
        g_stage_cand_t0 = 0;
        g_death_banner_ms = 0;
        g_cp_future_armed = 0;
        fail_texts();
        classify_timed_cmds();
        g_applied_2x = -1;
        apply_timer_scale(-1, (joyride_cfg.timer_2x && joyride_net_driveby() < 0) ? 1 : 0);
        load();
        find_counters();
        checkpoint(1);
        return;
    }
    if (joyride_net_driveby() >= 0 || (int32_t)MEM32(0x6B3E28) <= 0) return;
    uint32_t sig = proc_sig();
    uint64_t now = SDL_GetTicks();
    if (sig != g_stable_sig) g_stable_sig = sig, g_stable_t0 = now;
    int still = now - g_stable_t0 >= STARTUP_STILL_MS;
    if (g_pend_proc) {                                    /* the save's processes, once the start-up is over */
        if (now - g_level_t0 < STARTUP_MIN_MS || now - g_stable_t0 < STARTUP_STILL_MS) return;
        if (g_pend_nokick)                                /* the start-up's lists, as they are */
            for (uint32_t k = 0; k < g_nkick; k++) {
                uint32_t a = kick_obj(g_kcmd[k]);
                for (uint32_t i = 0; i < 32; i++) g_pend_cmd[g_ncmd * 24u + k * 32u + i] = a ? MEM8(a + i) : 0xFF;
            }
        put_script(g_pend_proc, g_pend_cmd);
        apply_saved_counters(g_pend_count, g_pend_ncount);
        apply_saved_phones(g_pend_gone, g_pend_ngone);
        int healed_stage = heal_unspawned_stage_procs();
        restore_or_heal_triggers();
        g_pend_ncount = 0;
        g_pend_ngone = 0;
        g_pend_have_trig = 0;
        free(g_pend_proc), free(g_pend_cmd);
        g_pend_proc = g_pend_cmd = NULL;
        apply_timer_scale(-1, (joyride_cfg.timer_2x && joyride_net_driveby() < 0) ? 1 : 0);
        checkpoint(healed_stage ? 0 : 1);
        if (healed_stage) g_started = now ? now : 1;
        slog("processes put back\n");
        return;
    }
    {
        int want_2x = (joyride_cfg.timer_2x && joyride_net_driveby() < 0) ? 1 : 0;
        if (want_2x != g_applied_2x && g_ncmd > 0) apply_timer_scale(g_applied_2x, want_2x);
        /* Pre-ring SURVIVE arrival fast-forward: if player arrives within 3 blocks (192 px)
         * of the target phone or drop-off, ring / activate immediately instead of waiting! */
        int32_t pwx = 0, pwy = 0;
        if (g_ncmd > 0 && player_pos_ro(&pwx, &pwy, NULL, NULL)) {
            for (uint32_t p = 0; p < 32u; p++) {
                if (MEM16(0x6761C0u + p * 2u) == 0) continue;
                uint32_t c = MEM16(0x676620u + p * 2u);
                if (c + 2u >= g_ncmd || !(g_cmd_tflags[c] & TF_PRE_RING)) continue;
                if (MEM16(CMDS + c * 24u) != OP_SURVIVE) continue;
                int32_t rem = (int32_t)MEM32(CMDS + c * 24u + 0x0Cu);
                if (rem <= 8) continue;
                int32_t tline = (int32_t)MEM32(CMDS + (c + 2u) * 24u + 0x04u);
                int32_t twx = 0, twy = 0;
                if (obj_where_ro(tline, &twx, &twy) &&
                    hypotf((float)(twx - pwx), (float)(twy - pwy)) <= 192.0f) {
                    MEM32(CMDS + c * 24u + 0x0Cu) = 8u;
                }
            }
        }
    }
    int fail = fail_shown();
    if (g_retry && !fail && !g_fail_on && joyride_cfg.retry && g_rcity.objs &&
        now - g_fail_t >= RETRY_MIN_MS && still) {        /* the failed mission, back */
        retry_now();
        return;
    }
    if (g_started && MEM8(0x785102u)) {
        char btxt[48];
        for (uint32_t i = 0; i < 44u; i++) {
            uint8_t ch = MEM8(0x77EC80u + i);
            btxt[i] = ch ? (char)toupper((unsigned char)ch) : ' ';
        }
        btxt[44] = 0;
        if (strstr(btxt, "WAST") || strstr(btxt, "BUST")) g_death_banner_ms = now;
    }
    int passed = 0, changed = 0, silent_fail = 0;
    for (int i = 0; i < g_n; i++) {
        int32_t a = (int32_t)MEM32(g_obj[i] + 4), b = (int32_t)MEM32(g_obj[i] + 8), t = (int32_t)MEM32(g_obj[i]);
        if (a != g_base[i].a || b != g_base[i].b) changed = 1;
        if ((t == T_MISSIONS || t == T_SECRETS) && a < g_base[i].a) passed = 1;
        if (g_started && !g_retry && !fail && !g_fail_on && t == T_COUNTER &&
            g_death_banner_ms && (now - g_death_banner_ms <= 12000u) &&
            g_cprev_a[i] > g_check[i].a && a == g_check[i].a)
            silent_fail = 1;
        g_cprev_a[i] = a;
    }
    if (passed) silent_fail = 0;
    if ((fail && !g_fail_on) || silent_fail) {            /* "MISSION FAILED!" or silent Wasted/Busted fail */
        g_death_banner_ms = 0;
        if (joyride_cfg.retry && g_ccity.objs) {
            const city_t *src = (g_stage_active && g_scity.objs) ? &g_scity : &g_ccity;
            city_copy(&g_rcity, src);
            g_retry = 1, g_fail_t = now;
        } else {
            g_stage_active = 0;
            g_stage_committed_idx = -1;
        }
        g_stage_cand_idx = -1;
        g_stage_cand_t0 = 0;
        g_failed = 1;
        g_started = 0;                                    /* nothing under way; the checkpoint stays */
        baseline();
        g_settle = SDL_GetTicks() + FAIL_SETTLE_MS, g_settle_base = 1;
        slog("a mission %s%s\n", silent_fail ? "ended after wasted/busted" : "failed",
             g_retry ? (g_stage_active ? ": stage sub-phone checkpoint will be restored once script tidies up"
                                       : ": it is put back once the script has tidied up")
                     : "");
        g_fail_on = fail;
        return;
    }
    g_fail_on = fail;
    int took = 0;                                         /* a job's phone taken out: a mission starting */
    for (int i = 0; i < g_np; i++) {
        int gone = phone_gone(i);
        if (gone != g_bgone[i]) {
            changed = 1;
            if (gone) took = 1;
        }
        if (gone && !g_pprev[i]) {                        /* rising edge: newly answered phone this step */
            int32_t px = 0, py = 0, pz = 0, prot = 0;
            obj_where(g_pline[i], &px, &py, &pz, &prot);
            if (px > 0 && py > 0) {
                g_last_phone_wx = px, g_last_phone_wy = py, g_last_phone_wz = pz;
                g_have_last_phone = 1;
                if (!g_started) {
                    g_init_phone_wx = px, g_init_phone_wy = py, g_init_phone_wz = pz;
                    g_have_init_phone = 1;
                }
            }
            if (g_started && i == g_stage_cand_idx && g_stage_committed_idx != i &&
                joyride_cfg.retry && g_scity.objs && g_scity_cand.objs) {
                city_copy(&g_scity, &g_scity_cand);
                g_stage_active = 1;
                g_stage_committed_idx = i;
                g_stage_wx = g_stage_cand_wx;
                g_stage_wy = g_stage_cand_wy;
                g_stage_wz = g_stage_cand_wz;
                g_last_phone_wx = g_stage_wx;
                g_last_phone_wy = g_stage_wy;
                g_last_phone_wz = g_stage_wz;
                g_have_last_phone = 1;
                slog("stage checkpoint (answered): sub-phone line %d at (%d,%d)\n",
                     g_pline[i], g_stage_wx >> 6, g_stage_wy >> 6);
            }
        }
        g_pprev[i] = (uint8_t)gone;
    }
    if (g_started && !g_retry && !fail && !g_fail_on && !passed) {
        /* Detect mid-mission sub-phone stage (e.g. ARROW 72 -> ANSWER 72) and checkpoint before it is answered */
        int arrow_phone = -1;
        if (MEM32(0x784234u) != 0u && MEM32(0x784744u) == 1u) {
            int32_t ax = (int32_t)MEM32(0x78474Cu) >> 16;
            int32_t ay = (int32_t)MEM32(0x784750u) >> 16;
            for (int i = 0; i < g_np; i++) {
                if (phone_gone(i)) continue;
                int32_t pbx = (int32_t)MEM32(g_pobj[i] + 0x10u) * 64 + 32;
                int32_t pby = (int32_t)MEM32(g_pobj[i] + 0x14u) * 64 + 32;
                if (abs(pbx - ax) <= 96 && abs(pby - ay) <= 96) {
                    arrow_phone = i;
                    break;
                }
            }
        }
        if (arrow_phone >= 0) {
            if (arrow_phone != g_stage_cand_idx) {
                int32_t px = 0, py = 0, pz = 0, prot = 0;
                obj_where(g_pline[arrow_phone], &px, &py, &pz, &prot);
                if (px > 0 && py > 0) {
                    if (joyride_cfg.retry && g_scity_cand.objs) city_take(&g_scity_cand);
                    g_stage_cand_idx = arrow_phone;
                    g_stage_cand_t0 = now;
                    g_stage_cand_wx = px;
                    g_stage_cand_wy = py;
                    g_stage_cand_wz = pz;
                }
            } else if (now - g_stage_cand_t0 >= 750u && g_stage_committed_idx != arrow_phone) {
                if (joyride_cfg.retry && g_scity.objs && g_scity_cand.objs)
                    city_copy(&g_scity, &g_scity_cand);
                g_stage_active = 1;
                g_stage_committed_idx = arrow_phone;
                g_stage_wx = g_stage_cand_wx;
                g_stage_wy = g_stage_cand_wy;
                g_stage_wz = g_stage_cand_wz;
                g_last_phone_wx = g_stage_wx;
                g_last_phone_wy = g_stage_wy;
                g_last_phone_wz = g_stage_wz;
                g_have_last_phone = 1;
                slog("stage checkpoint: sub-phone line %d at (%d,%d)\n",
                     g_pline[arrow_phone], g_stage_wx >> 6, g_stage_wy >> 6);
            }
        } else {
            g_stage_cand_idx = -1;
            g_stage_cand_t0 = 0;
        }
    }
    if (!passed && !g_started && !g_failed && !g_settle_base && cp_future_spawned()) {
        changed = 1;
        g_settle = 0;
    }
    if (g_settle && !g_started && SDL_GetTicks() >= g_settle && !took) {   /* settled: the checkpoint as it is now */
        if (g_settle_base) baseline();
        else checkpoint(0);
        g_settle = 0;
        return;
    }
    if (!passed && !changed && !g_started && !g_failed && !g_settle && still && sig != g_snap_sig &&
        now - g_cp_t < REFRESH_MS)
        refresh();                                        /* the script still since the checkpoint */
    if (passed) {                                         /* a mission passed: the new checkpoint */
        checkpoint(1);
        g_retry = 0;
        slog("a mission passed: checkpoint\n");
    } else if (changed && !g_started && SDL_GetTicks() < g_settle && !took) {   /* (a phone taken is never the script's tidying: a
                                                                             * job right after a pass started then) */
        if (g_settle_base) baseline();                    /* the failure's tidying up */
        else checkpoint(0);                               /* the script settling: still the checkpoint */
    } else if (changed && !g_started) {                   /* a mission starts: saved as it was */
        g_started = SDL_GetTicks() ? SDL_GetTicks() : 1;
        g_retry = 0;
        g_stage_active = 0;
        g_stage_cand_idx = g_stage_committed_idx = -1;
        g_stage_cand_t0 = 0;
        g_death_banner_ms = 0;
        char msg[64];
        write_save(msg, sizeof msg, "autosaved (a mission starts)");
    }
}

/* for the L4 report (debug.c): where saving and retrying stand, and what they did */
void joyride_savegame_report(FILE *f) {
    uint64_t now = SDL_GetTicks();
    fprintf(f, "SAVING AND RETRY (now %.1f s)\n", now / 1000.0);
    fprintf(f, "mission under way: %s; failed since the checkpoint: %d; retry waiting: %d (failed %.1f s ago); settling: %s%s\n",
            g_started ? "yes" : "no", g_failed, g_retry, g_fail_t ? (now - g_fail_t) / 1000.0 : -1.0,
            g_settle ? (g_settle_base ? "after a failure" : "after a checkpoint") : "no", g_pend_proc ? "; a save's processes to put back" : "");
    fprintf(f, "checkpoint %.1f s ago; counters:", (now - g_cp_t) / 1000.0);
    for (int i = 0; i < g_n; i++)
        fprintf(f, " %d=%d/%d", g_check[i].line, (int32_t)MEM32(g_obj[i] + 4), g_check[i].a);
    fprintf(f, " (line=now/checkpoint)\nphones taken:");
    for (int i = 0; i < g_np; i++) if (phone_gone(i)) fprintf(f, " %d%s", g_pline[i], g_pgone[i] ? "" : "(not at the checkpoint)");
    fprintf(f, "\n");
    unsigned n = g_nlog < NLOG ? g_nlog : NLOG;
    for (unsigned i = g_nlog - n; i != g_nlog; i++) fprintf(f, "  %s\n", g_log[i % NLOG]);
    fprintf(f, "\n");
}
