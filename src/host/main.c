/*
 * joyride - host entry point.
 *
 *   joyride [--strict] <game install dir>
 *
 * GTA (and London): the install dir is the folder holding WINO/ and
 * GTADATA/ (Steam or the Rockstar Classics release). GTA2: the folder
 * holding gta2.exe and data/. Which game is the one whose lifted code is
 * linked in (only GTA2's has d3ddll.dll's, at 0x00E01000). The original
 * executable is read from it at start-up for its data sections; its code
 * is the lifted C linked into us. Nothing in the install is modified:
 * files the game writes (saves, config) go to an overlay directory under
 * the user's data dir.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_messagebox.h>

#include "win32hle.h"
#include "host.h"
#include "joyride_hle.h"

#define EXE_NAME "Grand Theft Auto.exe"
#define GTA2_EXE "gta2.exe"

int joyride_game = 1;

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int find_entry_ci(const char *dir, const char *want, int want_dir, char *out, size_t out_n) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcasecmp(de->d_name, want)) {
            char cand[PATH_MAX];
            snprintf(cand, sizeof cand, "%s/%s", dir, de->d_name);
            struct stat st;
            if (stat(cand, &st) == 0 && (want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))) {
                if (out && out_n) snprintf(out, out_n, "%s", cand);
                closedir(d);
                return 1;
            }
        }
    }
    closedir(d);
    return 0;
}

static int is_valid_gta1_dir(const char *dir) {
    char wino[PATH_MAX];
    if (!dir || !*dir || !is_dir(dir)) return 0;
    if (!find_entry_ci(dir, "WINO", 1, wino, sizeof wino)) return 0;
    if (!find_entry_ci(wino, EXE_NAME, 0, NULL, 0)) return 0;
    return find_entry_ci(dir, "GTADATA", 1, NULL, 0);
}

static int is_valid_gta2_dir(const char *dir) {
    if (!dir || !*dir || !is_dir(dir)) return 0;
    return find_entry_ci(dir, GTA2_EXE, 0, NULL, 0) && find_entry_ci(dir, "data", 1, NULL, 0);
}

static int read_trimmed_line(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(out, (int)n, f)) { fclose(f); return 0; }
    fclose(f);
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' || isspace((unsigned char)out[len - 1])))
        out[--len] = '\0';
    return len > 0;
}

static int resolve_game_install_dir(const char *datadir, const char *profile, int is_gta2, char *out, size_t n) {
    char cand[PATH_MAX], loc[PATH_MAX];
    if (is_gta2 || !strcmp(profile, "gta2")) {
        snprintf(loc, sizeof loc, "%s/games/gta2/location", datadir);
        if (read_trimmed_line(loc, cand, sizeof cand) && is_valid_gta2_dir(cand)) {
            snprintf(out, n, "%s", cand);
            return 1;
        }
        snprintf(cand, sizeof cand, "%s/games/gta2/install", datadir);
        if (is_valid_gta2_dir(cand)) { snprintf(out, n, "%s", cand); return 1; }
        snprintf(cand, sizeof cand, "%s/games/gta2", datadir);
        if (is_valid_gta2_dir(cand)) { snprintf(out, n, "%s", cand); return 1; }
        return 0;
    }
    if (!strcmp(profile, "london1969") || !strcmp(profile, "london1961")) {
        snprintf(cand, sizeof cand, "%s/games/%s/play", datadir, profile);
        if (is_valid_gta1_dir(cand)) { snprintf(out, n, "%s", cand); return 1; }
        return 0;
    }
    snprintf(cand, sizeof cand, "%s/games/gta1/install", datadir);
    if (is_valid_gta1_dir(cand)) { snprintf(out, n, "%s", cand); return 1; }
    snprintf(loc, sizeof loc, "%s/games/gta1/location", datadir);
    if (read_trimmed_line(loc, cand, sizeof cand) && is_valid_gta1_dir(cand)) {
        snprintf(out, n, "%s", cand);
        return 1;
    }
    return 0;
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
        "usage: %s [options] [<game install dir>]\n"
        "options:\n"
        "  --game <gta1|london1969|london1961|gta2>  Select game profile\n"
        "  --data-dir <path>                         Override Enhanced Joyride data directory\n"
        "  --config <path>                           Override enhanced-joyride.cfg path\n"
        "  --fullscreen | --windowed                 Override fullscreen mode for this run\n"
        "  --no-intro                                Skip intro movie\n"
        "  --strict                                  Strict guest boot checks\n"
        "  -h, --help                                Show this help\n",
        argv0);
}

static void mkdirs(const char *path) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}

#define HKLM 0x80000002u
#define GTA_KEY "SOFTWARE\\DMA Design\\Grand Theft Auto"

/* Defaults for what GTA Settings.exe would write, used only before the
 * game has saved a registry of its own in the overlay. */
/* GTA2's: what "gta2 manager.exe" writes (videoname, rendername: the DLLs
 * it draws with, lifted with it) before the game first runs. */
#define GTA2_KEY "SOFTWARE\\DMA Design Ltd\\GTA2"
static void gta2_seed_registry(void) {
    hle_reg_set_string(HKLM, GTA2_KEY "\\Screen", "videoname", "dmavideo.dll");
    hle_reg_set_string(HKLM, GTA2_KEY "\\Screen", "rendername", "d3ddll.dll");
}

static void joyride_seed_registry(void) {
    hle_reg_set_dword(HKLM, GTA_KEY, "Language", 0);           /* English */
    /* "Control 0".."Control 9": DirectInput scan codes (>0xFF: joystick),
     * the defaults GTA Settings.exe ships with: left, right, up, down,
     * space, enter, left ctrl, X, Z, tab. */
    static const uint32_t keys[10] = {0xCB, 0xCD, 0xC8, 0xD0, 0x39,
                                      0x1C, 0x1D, 0x2D, 0x2C, 0x0F};
    for (int i = 0; i < 10; i++) {
        char name[16];
        snprintf(name, sizeof name, "Control %d", i);
        hle_reg_set_dword(HKLM, GTA_KEY "\\Controls", name, keys[i]);
    }
}

/* ---- developer switches ------------------------------------------------
 * JOYRIDE_DUMP=<dir>        save the shown frame as <dir>/frame_NNNN.ppm, once a second
 *                           (JOYRIDE_DUMP_EVERY_MS=<ms> changes the interval; 0 = every frame,
 *                           JOYRIDE_DUMP_FROM=<s> starts at that time)
 * JOYRIDE_QUIT_AFTER=<sec>  exit after that many seconds (scripted runs) */
static const char *g_dump_dir;
static uint32_t g_quit_after_ms, g_start_ms;

/* JOYRIDE_KEYS="4:RETURN,6.5:DOWN,10:UP:3": press a key at each time in
 * seconds and release it 120 ms later, or after the given seconds. */
/* by SDL scancode: the keys go where the keyboard's go (overlay, then game) */
static const struct { const char *name; int sdl; } KEYNAMES[] = {
    {"RETURN", 40}, {"ESCAPE", 41}, {"SPACE", 44}, {"UP", 82}, {"DOWN", 81}, {"LEFT", 80}, {"RIGHT", 79},
    {"CTRL", 224}, {"TAB", 43}, {"Z", 29}, {"X", 27}, {"F1", 58}, {"F4", 61}, {"F5", 62}, {"F6", 63},
    {"F8", 65}, {"F9", 66}, {"F10", 67}, {"F12", 69},
};
#define MAX_SCRIPT 64
static struct { uint32_t at_ms, hold_ms; int sdl, state; } g_script[MAX_SCRIPT];
static int g_script_n;

static void parse_keys(const char *spec) {
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok && g_script_n < MAX_SCRIPT; tok = strtok(NULL, ",")) {
        char *colon = strchr(tok, ':');
        if (!colon) continue;
        *colon = 0;
        uint32_t hold = 120;                               /* "t:KEY:seconds" holds the key */
        char *dur = strchr(colon + 1, ':');
        if (dur) { *dur = 0; hold = (uint32_t)(atof(dur + 1) * 1000.0); }
        int sdl = 0;
        for (size_t k = 0; k < sizeof KEYNAMES / sizeof KEYNAMES[0]; k++)
            if (!strcasecmp(colon + 1, KEYNAMES[k].name)) sdl = KEYNAMES[k].sdl;
        if (!sdl) sdl = (int)SDL_GetScancodeFromName(colon + 1);     /* any other: SDL's name ("P", "F1") */
        if (sdl) {
            g_script[g_script_n].at_ms = (uint32_t)(atof(tok) * 1000.0);
            g_script[g_script_n].sdl = sdl;
            g_script[g_script_n].hold_ms = hold;
            g_script_n++;
        }
    }
}

static void run_script(uint32_t t) {
    for (int i = 0; i < g_script_n; i++) {
        if (g_script[i].state == 0 && t >= g_script[i].at_ms) {
            fprintf(stderr, "[joyride] t=%.1fs key %d\n", t / 1000.0, g_script[i].sdl);
            g_script[i].state = 1;
            joyride_screen_key(g_script[i].sdl, 1);
        } else if (g_script[i].state == 1 && t >= g_script[i].at_ms + g_script[i].hold_ms) {
            g_script[i].state = 2;
            joyride_screen_key(g_script[i].sdl, 0);
        }
    }
}

/* JOYRIDE_MEMSNAP="<dir>:<from_s>:<count>": from that time on, save the
 * game's .data/.bss (0x4AB000..0x791000) at each of <count> frames, for
 * finding variables by how they change. */
static char g_snap_dir[PATH_MAX];
static uint32_t g_snap_from_ms;
static int g_snap_left;

static void mem_snapshot(uint32_t t) {
    if (g_snap_left <= 0 || t < g_snap_from_ms) return;
    static int n, skip;
    if (skip-- > 0) return;                                             /* JOYRIDE_MEMSNAP_EVERY=<frames> apart */
    skip = getenv("JOYRIDE_MEMSNAP_EVERY") ? atoi(getenv("JOYRIDE_MEMSNAP_EVERY")) - 1 : 0;
    char path[PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/mem_%04d.bin", g_snap_dir, n++);
    FILE *f = fopen(path, "wb");
    uint32_t lo = joyride_game == 2 ? 0x57C000u : 0x4AB000u, hi = joyride_game == 2 ? 0x678000u : 0x791000u;   /* GTA2: .data, .bss */
    const char *rg = getenv("JOYRIDE_MEMSNAP_RANGE");                 /* "<lo>-<hi>": another range (the heap) */
    if (rg) { char *e; uint32_t l = (uint32_t)strtoul(rg, &e, 0); if (*e == '-') lo = l, hi = (uint32_t)strtoul(e + 1, NULL, 0); }
    if (f) { fwrite(hle_ptr(lo), 1, hi - lo, f); fclose(f); }
    g_snap_left--;
}

/* JOYRIDE_POKE="<addr>:<value>[,...]": write those words at every frame
 * (finding what a variable does), from JOYRIDE_POKE_FROM=<s> until
 * JOYRIDE_POKE_UNTIL=<s> */
static void pokes(void) {
    static int n = -1;
    static uint32_t at[8], val[8];
    if (n < 0) {
        n = 0;
        const char *e = getenv("JOYRIDE_POKE");
        while (e && *e && n < 8) {
            char *end;
            at[n] = (uint32_t)strtoul(e, &end, 0);
            if (*end != ':') break;
            val[n++] = (uint32_t)strtoul(end + 1, &end, 0);
            e = *end == ',' ? end + 1 : end;
        }
    }
    static uint32_t from = UINT32_MAX;                                  /* JOYRIDE_POKE_FROM=<s>: not before (the heap's addresses) */
    if (from == UINT32_MAX) from = getenv("JOYRIDE_POKE_FROM") ? (uint32_t)(atof(getenv("JOYRIDE_POKE_FROM")) * 1000) : 0;
    if (hle_ticks_ms() - g_start_ms < from) return;
    static uint32_t until = UINT32_MAX;                                 /* JOYRIDE_POKE_UNTIL=<s>: and not after */
    if (until == UINT32_MAX) until = getenv("JOYRIDE_POKE_UNTIL") ? (uint32_t)(atof(getenv("JOYRIDE_POKE_UNTIL")) * 1000) : UINT32_MAX - 1;
    if (hle_ticks_ms() - g_start_ms > until) return;
    for (int i = 0; i < n; i++) MEM32(at[i]) = val[i];
}

static void frame_hook(const uint8_t *px, int w, int h, int pitch, int bpp) {
    uint32_t now = hle_ticks_ms();
    pokes();
    static int trapped;                                  /* JOYRIDE_TRAP_AT=<s>: stop there, for a debugger */
    if (!trapped && getenv("JOYRIDE_TRAP_AT") && now - g_start_ms >= (uint32_t)(atof(getenv("JOYRIDE_TRAP_AT")) * 1000)) {
        trapped = 1;
#ifdef SIGTRAP
        raise(SIGTRAP);
#else
        __builtin_trap();                                /* Windows: no SIGTRAP */
#endif
    }
    if (joyride_game == 2) joyride_gta2_log_frame();   /* JOYRIDE_GTA2_LOG (pad_gta2.c) */
    if (joyride_game == 2) {                         /* JOYRIDE_FPS=1: frames shown a second (GTA1's: ddraw_extra.c) */
        static int on = -1, n;
        static uint32_t t0;
        if (on < 0) on = getenv("JOYRIDE_FPS") && atoi(getenv("JOYRIDE_FPS"));
        if (on && ++n && now - t0 >= 5000) {
            static uint32_t s0;
            uint32_t st = MEM32(0x5E5BF8u);
            if (t0) fprintf(stderr, "[joyride] %.1f fps, %.1f steps a second\n", n * 1000.0 / (now - t0), (st - s0) * 1000.0 / (now - t0));
            t0 = now, n = 0, s0 = st;
        }
    }
    run_script(now - g_start_ms);
    mem_snapshot(now - g_start_ms);
    if (g_quit_after_ms && now - g_start_ms > g_quit_after_ms) {
        fprintf(stderr, "[joyride] JOYRIDE_QUIT_AFTER reached\n");
        joyride_dplay_shutdown();                    /* prints the session's message counts */
        _exit(0);
    }
    static uint32_t last;
    static int n;
    static int every = -1;
    if (every < 0) every = getenv("JOYRIDE_DUMP_EVERY_MS") ? atoi(getenv("JOYRIDE_DUMP_EVERY_MS")) : 1000;
    static int from_ms = -1;                         /* JOYRIDE_DUMP_FROM=<s>: start saving then */
    if (from_ms < 0) from_ms = getenv("JOYRIDE_DUMP_FROM") ? (int)(atof(getenv("JOYRIDE_DUMP_FROM")) * 1000) : 0;
    if (!g_dump_dir || now - g_start_ms < (uint32_t)from_ms || (last && now - last < (uint32_t)every)) return;
    last = now;
    const uint32_t *pal = NULL;
    const uint8_t *p2; int w2, h2, pitch2, bpp2; unsigned seq;
    if (bpp == 8) hle_dd_frame(&p2, &w2, &h2, &pitch2, &bpp2, &pal, &seq);
    uint32_t *shown = NULL;                          /* with the overlay drawn, when it is open */
    if (joyride_overlay_open() && bpp == 32 && (shown = malloc((size_t)w * (size_t)h * 4))) {
        for (int y = 0; y < h; y++) memcpy(shown + (size_t)y * (size_t)w, px + (size_t)y * (size_t)pitch, (size_t)w * 4);
        joyride_overlay_draw(shown, w, h);
        px = (const uint8_t *)shown, pitch = w * 4;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/frame_%04d.ppm", g_dump_dir, n++);
    FILE *f = fopen(path, "wb");
    if (!f) { free(shown); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++) {
        const uint8_t *row = px + (size_t)y * (size_t)pitch;
        for (int x = 0; x < w; x++) {
            uint8_t rgb[3] = {0, 0, 0};
            if (bpp == 16) {
                uint16_t c = (uint16_t)(row[2 * x] | row[2 * x + 1] << 8);
                rgb[0] = (uint8_t)((c >> 11 & 31) * 255 / 31);
                rgb[1] = (uint8_t)((c >> 5 & 63) * 255 / 63);
                rgb[2] = (uint8_t)((c & 31) * 255 / 31);
            } else if (bpp == 32 || bpp == 24) {
                const uint8_t *q = row + x * (bpp / 8);
                rgb[0] = q[2], rgb[1] = q[1], rgb[2] = q[0];
            } else if (bpp == 8 && pal) {
                uint32_t c = pal[row[x]];
                rgb[0] = (uint8_t)(c >> 16), rgb[1] = (uint8_t)(c >> 8), rgb[2] = (uint8_t)c;
            }
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
    free(shown);
}

static char g_cli_data_dir[PATH_MAX];
static char g_cli_config_path[PATH_MAX];

/* Resolve the canonical Enhanced Joyride data directory:
 *   1. --data-dir CLI flag or JOYRIDE_DATA_DIR env var
 *   2. macOS: $XDG_DATA_HOME/enhanced-joyride (if explicitly set), else
 *      $HOME/Library/Application Support/EnhancedJoyride
 *   3. Windows/Linux: $XDG_DATA_HOME/enhanced-joyride (or %LOCALAPPDATA%),
 *      else $HOME/.local/share/enhanced-joyride */
static void joyride_data_dir(char *out, size_t n) {
    const char *override = g_cli_data_dir[0] ? g_cli_data_dir : getenv("JOYRIDE_DATA_DIR");
    if (override && *override) {
        snprintf(out, n, "%s", override);
        return;
    }
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
#ifdef __APPLE__
    if (xdg && *xdg) snprintf(out, n, "%s/enhanced-joyride", xdg);
    else snprintf(out, n, "%s/Library/Application Support/EnhancedJoyride", home && *home ? home : ".");
#elif defined(_WIN32)
    if (!xdg || !*xdg) xdg = getenv("LOCALAPPDATA");
    if (xdg && *xdg) snprintf(out, n, "%s/enhanced-joyride", xdg);
    else snprintf(out, n, "%s/.local/share/enhanced-joyride", home && *home ? home : ".");
#else
    if (xdg && *xdg) snprintf(out, n, "%s/enhanced-joyride", xdg);
    else snprintf(out, n, "%s/.local/share/enhanced-joyride", home && *home ? home : ".");
#endif
}

static void joyride_config_path(char *out, size_t n, const char *datadir) {
    const char *override = g_cli_config_path[0] ? g_cli_config_path : getenv("JOYRIDE_CONFIG");
    if (override && *override) {
        snprintf(out, n, "%s", override);
        return;
    }
    snprintf(out, n, "%s/enhanced-joyride.cfg", datadir);
}

/* JOYRIDE_PROFILE=<name> (the launcher sets it for each game: London's
 * saves are not GTA's) gives the game its own overlay, overlay-<name>,
 * and its own city maps (map.c); the settings stay shared. */
static void overlay_dir(char *out, size_t n) {
    char datadir[PATH_MAX];
    joyride_data_dir(datadir, sizeof datadir);
    const char *p = getenv("JOYRIDE_PROFILE");
    if ((!p || !*p) && joyride_game == 2) p = "gta2";                /* GTA2's saves are not GTA's */
    char suffix[80] = "";
    if (p && *p && !strchr(p, '/') && strcmp(p, ".") && strcmp(p, "..")) snprintf(suffix, sizeof suffix, "-%.64s", p);
    snprintf(out, n, "%s/overlay%s", datadir, suffix);
}

static void dev_switches(void) {
    g_dump_dir = getenv("JOYRIDE_DUMP");
    if (g_dump_dir) mkdirs(g_dump_dir);
    if (getenv("JOYRIDE_QUIT_AFTER")) g_quit_after_ms = (uint32_t)atoi(getenv("JOYRIDE_QUIT_AFTER")) * 1000u;
    g_start_ms = hle_ticks_ms();
    if (getenv("JOYRIDE_KEYS")) parse_keys(getenv("JOYRIDE_KEYS"));
    hle_screen_frame_hook = frame_hook;
    if (getenv("JOYRIDE_MEMSNAP")) {
        char spec[PATH_MAX];
        snprintf(spec, sizeof spec, "%s", getenv("JOYRIDE_MEMSNAP"));
        char *a = strrchr(spec, ':');
        if (a) { *a = 0; g_snap_left = atoi(a + 1); }
        char *b = strrchr(spec, ':');
        if (b) { *b = 0; g_snap_from_ms = (uint32_t)(atof(b + 1) * 1000.0); }
        snprintf(g_snap_dir, sizeof g_snap_dir, "%s", spec);
        mkdirs(g_snap_dir);
    }
}

static void on_exit_cleanup(int code) {
    (void)code;
    joyride_pad_shutdown();
    joyride_dplay_shutdown();
}

/* GTA2: run from its folder (C:\gta2.exe, C:\data\...), drawing through its
 * own two DLLs, lifted with it (modules.c). */
static int gta2_main(const char *root, int strict) {
    char exe[PATH_MAX + 32], overlay[PATH_MAX], datadir[PATH_MAX + 8], cfgfile[PATH_MAX + 32], regfile[PATH_MAX + 32];
    snprintf(exe, sizeof exe, "%s/%s", root, GTA2_EXE);
    if (access(exe, R_OK) != 0) { fprintf(stderr, "joyride: %s has no %s\n", root, GTA2_EXE); return 66; }
    overlay_dir(overlay, sizeof overlay);
    mkdirs(overlay);
    hle_set_drive('C', root);
    hle_set_overlay(root, overlay);
    if (chdir(root) != 0) { perror(root); return 66; }
    hle_set_command_line("\"C:\\" GTA2_EXE "\"");

    joyride_lifted_dll("dmavideo.dll");
    joyride_lifted_dll("d3ddll.dll");
    win32hle_register(joyride_mem_guard); /* first registration of a name wins */
    win32hle_register(joyride_modules);   /* first registration of a name wins */
    win32hle_register(joyride_mss);       /* Miles, as GTA's, with GTA2's ADPCM streams */
    win32hle_register(joyride_dplay);
    joyride_gta2_init();                  /* before win32hle's: some of its names are GTA2's own here */
    recomp_host_init();
    hle_on_exit = on_exit_cleanup;

    dev_switches();
    int headless = getenv("JOYRIDE_HEADLESS") && atoi(getenv("JOYRIDE_HEADLESS"));
    if (hle_screen_open("Enhanced Joyride for Mac", 0, headless) != 0) {
        fprintf(stderr, "joyride: cannot open the screen\n");
        return 69;
    }
    joyride_data_dir(datadir, sizeof datadir);
    joyride_config_path(cfgfile, sizeof cfgfile, datadir);
    joyride_config_load(cfgfile);
    joyride_mods_init(root, datadir, "gta2");
    if (!joyride_cfg.vsync) joyride_screen_vsync(0);
    joyride_screen_scaling(joyride_cfg.scaling);
    if (joyride_cfg.fullscreen && !headless) joyride_screen_fullscreen(1);
    /* Direct3D on the GPU at the window's size (or JOYRIDE_GPU_DUMP_SIZE's,
     * headless); JOYRIDE_D3D=cpu, or the software renderer, keeps it on the CPU */
    const char *d3d = getenv("JOYRIDE_D3D");
    if (joyride_cfg.hwrender && !(d3d && !strcmp(d3d, "cpu"))) {
        int pw, ph;
        joyride_screen_pixels(&pw, &ph);
        const char *vs = getenv("JOYRIDE_GPU_DUMP_SIZE");
        if ((!pw || !ph) && !(vs && sscanf(vs, "%dx%d", &pw, &ph) == 2)) pw = 1920, ph = 1080;
        joyride_d3d_output(pw, ph);
        joyride_d3d_gpu_enable(joyride_screen_device());
    }

    snprintf(regfile, sizeof regfile, "%s/registry.txt", overlay);
    int fresh = access(regfile, F_OK) != 0;
    hle_reg_load(regfile);
    if (fresh) gta2_seed_registry();
    /* the screen size: joyride's (the desktop's unless set; 640x480 "as the
     * game has it"), GTA2's own each start. The game draws its city to any
     * size and shape (more of it, sideways, on a wider screen), its menus at
     * 640x480; a change in F1 is the next start's. */
    /* At most 1600 rows: d3ddll keeps a pointer a row in a table with room
     * for 1700 (0xE43F40, filled by 0xE02690 unchecked), and a taller screen
     * writes over its state (the menus' text, green and the chosen line
     * gone, after a game at 2160). Halved until it fits: the GPU renderer
     * draws it at the window's size all the same. */
    {
        uint32_t w = joyride_cfg.res_w ? (uint32_t)joyride_cfg.res_w : 640u;
        uint32_t h = joyride_cfg.res_w ? (uint32_t)joyride_cfg.res_h : 480u;
        while (h > 1600u) w = (w / 2u) & ~1u, h = (h / 2u) & ~1u;
        if (w != (uint32_t)joyride_cfg.res_w && joyride_cfg.res_w)
            fprintf(stderr, "[joyride] GTA2 draws at %ux%u (the game's limit), shown at %dx%d\n", w, h, joyride_cfg.res_w, joyride_cfg.res_h);
        hle_reg_set_dword(HKLM, GTA2_KEY "\\Screen", "full_width", w);
        hle_reg_set_dword(HKLM, GTA2_KEY "\\Screen", "full_height", h);
    }
    /* the language: one of the text files the install has (data/<letter>.gxt;
     * Steam's: English and Spanish), GTA2's own registry letter each start */
    {
        int n = 0;
        for (const char *c = "efgisj"; *c && n < 7; c++) {
            char gxt[PATH_MAX + 32];
            snprintf(gxt, sizeof gxt, "%s/data/%c.gxt", root, *c);
            if (access(gxt, R_OK) == 0) joyride_gta2_languages[n++] = *c;
        }
        joyride_gta2_languages[n] = 0;
        if (!n) joyride_gta2_languages[0] = 'e', joyride_gta2_languages[1] = 0;
        if (!strchr(joyride_gta2_languages, joyride_cfg.language)) joyride_cfg.language = joyride_gta2_languages[0];
        char lang[2] = { joyride_cfg.language, 0 };
        hle_reg_set_string(HKLM, GTA2_KEY "\\Option", "language", lang);
    }
    int rc = strict ? recomp_host_boot(exe) : recomp_host_boot_permissive(exe);
    if (rc) { fprintf(stderr, "joyride: boot failed (%d)\n", rc); return 70; }
    fprintf(stderr, "[joyride] GTA2: install %s, overlay %s\n", root, overlay);
    joyride_map_init(root, datadir);                     /* builds the levels' maps the first time (map.c) */
    return (int)recomp_host_run();
}

int main(int argc, char **argv) {
    int strict = 0;
    const char *pos_arg = NULL;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!strncmp(arg, "-psn_", 5)) {
            continue; /* macOS LaunchServices process serial number */
        } else if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(arg, "--strict")) {
            strict = 1;
        } else if (!strcmp(arg, "--fullscreen")) {
            setenv("JOYRIDE_FULLSCREEN", "1", 1);
        } else if (!strcmp(arg, "--windowed")) {
            setenv("JOYRIDE_FULLSCREEN", "0", 1);
        } else if (!strcmp(arg, "--no-intro")) {
            setenv("JOYRIDE_NO_INTRO", "1", 1);
        } else if ((!strcmp(arg, "--game") && i + 1 < argc) || !strncmp(arg, "--game=", 7)) {
            const char *g = !strcmp(arg, "--game") ? argv[++i] : arg + 7;
            if (!strcmp(g, "gta1")) {
                unsetenv("JOYRIDE_PROFILE");
            } else if (!strcmp(g, "london1969") || !strcmp(g, "london1961") || !strcmp(g, "gta2")) {
                setenv("JOYRIDE_PROFILE", g, 1);
            } else {
                fprintf(stderr, "enhanced-joyride: unknown --game value '%s' (expected gta1, london1969, london1961, or gta2)\n", g);
                return 64;
            }
        } else if ((!strcmp(arg, "--data-dir") && i + 1 < argc) || !strncmp(arg, "--data-dir=", 11)) {
            const char *d = !strcmp(arg, "--data-dir") ? argv[++i] : arg + 11;
            snprintf(g_cli_data_dir, sizeof g_cli_data_dir, "%s", d);
            setenv("JOYRIDE_DATA_DIR", d, 1);
        } else if ((!strcmp(arg, "--config") && i + 1 < argc) || !strncmp(arg, "--config=", 9)) {
            const char *c = !strcmp(arg, "--config") ? argv[++i] : arg + 9;
            snprintf(g_cli_config_path, sizeof g_cli_config_path, "%s", c);
            setenv("JOYRIDE_CONFIG", c, 1);
        } else if (arg[0] == '-') {
            fprintf(stderr, "enhanced-joyride: unknown option '%s'\n", arg);
            print_usage(argv[0]);
            return 64;
        } else if (!pos_arg) {
            pos_arg = arg;
        } else {
            print_usage(argv[0]);
            return 64;
        }
    }

    joyride_game = recomp_lookup(0x00E01000u) ? 2 : 1;                 /* d3ddll.dll's code is GTA2's */

    char auto_dir[PATH_MAX] = "";
    if (!pos_arg) {
        char datadir[PATH_MAX];
        joyride_data_dir(datadir, sizeof datadir);
        const char *prof = getenv("JOYRIDE_PROFILE");
        if (!prof || !*prof) prof = (joyride_game == 2) ? "gta2" : "gta1";
        if (!resolve_game_install_dir(datadir, prof, joyride_game == 2, auto_dir, sizeof auto_dir)) {
            char msg[1024];
            snprintf(msg, sizeof msg,
                "No prepared game data for '%s' was found in:\n  %s/games/%s/\n\n"
                "To set up your copy of Grand Theft Auto:\n"
                "  1. Use Easy Setup in Quiver Launcher, OR\n"
                "  2. Run from Terminal:\n"
                "     \"Enhanced Joyride.app/Contents/MacOS/enhanced-joyride-setup\" prepare --source <GTAINSTALLER.exe or Steam GTA folder>",
                prof, datadir, prof);
            fprintf(stderr, "enhanced-joyride: %s\n", msg);
            int headless = getenv("JOYRIDE_HEADLESS") && atoi(getenv("JOYRIDE_HEADLESS"));
            if (!headless) {
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION,
                    "Enhanced Joyride for Mac — Game Data Required", msg, NULL);
                return 0;
            }
            return 66;
        }
        pos_arg = auto_dir;
    }

    char root[PATH_MAX], wino[PATH_MAX], exe[PATH_MAX + 32], overlay[PATH_MAX];
    if (!realpath(pos_arg, root)) { perror(pos_arg); return 66; }
    if (joyride_game == 2) return gta2_main(root, strict);
    if (!find_entry_ci(root, "WINO", 1, wino, sizeof wino)) {
        fprintf(stderr, "joyride: %s has no WINO folder\n", root);
        return 66;
    }
    if (!find_entry_ci(wino, EXE_NAME, 0, exe, sizeof exe))
        snprintf(exe, sizeof exe, "%s/%s", wino, EXE_NAME);

    overlay_dir(overlay, sizeof overlay);
    mkdirs(overlay);

    /* SciTech MGL only tries its DirectDraw driver if ddraw.dll exists in
     * the system directory (GetSystemDirectoryA + FindFirstFileA). A
     * placeholder in the overlay satisfies the check; LoadLibraryA and
     * DirectDrawCreate are answered by the HLE layer, not by this file. */
    char sysdir[PATH_MAX + 32], marker[PATH_MAX + 64];
    snprintf(sysdir, sizeof sysdir, "%s/WINDOWS/SYSTEM32", overlay);
    mkdirs(sysdir);
    snprintf(marker, sizeof marker, "%s/ddraw.dll", sysdir);
    FILE *m = fopen(marker, "ab");
    if (m) fclose(m);

    /* C: is the install; the game runs from C:\WINO and reaches ..\GTADATA. */
    hle_set_drive('C', root);
    hle_set_overlay(root, overlay);
    if (chdir(wino) != 0) { perror(wino); return 66; }
    hle_set_command_line("\"C:\\WINO\\" EXE_NAME "\"");

    win32hle_register(joyride_mem_guard); /* first registration of a name wins */
    win32hle_register(joyride_mss);     /* first registration of a name wins */
    win32hle_register(joyride_smack);
    win32hle_register(joyride_ddraw);
    win32hle_register(joyride_dplay);
    recomp_host_init();
    hle_on_exit = on_exit_cleanup;

    dev_switches();
    /* JOYRIDE_HEADLESS=1: no window (scripted runs, CI). */
    int headless = getenv("JOYRIDE_HEADLESS") && atoi(getenv("JOYRIDE_HEADLESS"));
    if (hle_screen_open("Enhanced Joyride for Mac", 0, headless) != 0) {
        fprintf(stderr, "joyride: cannot open the screen\n");
        return 69;
    }

    /* Settings (the F1 overlay keeps them): enhanced-joyride.cfg inside the
     * data directory (or --config / JOYRIDE_CONFIG), then JOYRIDE_* overrides.
     * After the screen is up, for JOYRIDE_RES=desktop. */
    char datadir[PATH_MAX];
    char cfgfile[PATH_MAX + 32];
    joyride_data_dir(datadir, sizeof datadir);
    joyride_config_path(cfgfile, sizeof cfgfile, datadir);
    joyride_config_load(cfgfile);
    if (!joyride_cfg.vsync) joyride_screen_vsync(0);
    joyride_mods_init(root, datadir, getenv("JOYRIDE_PROFILE"));
    joyride_map_init(root, datadir);                     /* builds the city maps the first time */
    joyride_debug_init(datadir);
    joyride_backdrop_init(datadir);
    joyride_savegame_init(datadir);
    joyride_texfilter_set(joyride_cfg.filter != JOYRIDE_FILTER_SHARP);
    joyride_smooth = joyride_cfg.smooth;
    joyride_hwrender = joyride_cfg.hwrender;
    joyride_controls_modern = joyride_cfg.controls_modern;
    joyride_screen_scaling(joyride_cfg.scaling);
    if (joyride_cfg.fullscreen && !headless) joyride_screen_fullscreen(1);

    /* The registry persists in the overlay (win32hle writes it back on
     * change). GTA Settings.exe normally creates the game's key; seed it
     * with defaults the first time so the game starts without it. */
    char regfile[PATH_MAX + 32];
    snprintf(regfile, sizeof regfile, "%s/registry.txt", overlay);
    int fresh = access(regfile, F_OK) != 0;
    hle_reg_load(regfile);
    if (fresh) joyride_seed_registry();
    int rc = strict ? recomp_host_boot(exe) : recomp_host_boot_permissive(exe);
    if (rc) { fprintf(stderr, "joyride: boot failed (%d)\n", rc); return 70; }
    joyride_display_setup(joyride_cfg.res_w, joyride_cfg.res_h);

    /* The 2002 release ships with its intro movie switched off: the flag the
     * movie player checks (0x4AC06C, "skip the movie") starts at 1 in the
     * executable's data and nothing clears it, though MOVIE.SMK is still
     * installed. Clear it so the intro plays, unless JOYRIDE_NO_INTRO=1. */
    if (!(getenv("JOYRIDE_NO_INTRO") && atoi(getenv("JOYRIDE_NO_INTRO"))))
        MEM32(0x4AC06Cu) = 0;
    fprintf(stderr, "[joyride] install %s, overlay %s\n", root, overlay);
    return (int)recomp_host_run();
}
