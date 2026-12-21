/*
 * hle_path_joyride.c - Windows paths on a POSIX file system, with joyride's
 * non-destructive mods/<profile>/ folder overlay and PNG texture lookup.
 *
 * Based on external/pcrecomp/runtime/win32hle/hle_path.c so the submodule stays
 * untouched. Lookup priority for reads under the game install:
 *   1. ~/.local/share/joyride/mods/<profile>/ (exact relative path, stripped
 *      GTADATA/ or data/ path, or flat filename drop), when joyride_cfg.mods=1
 *   2. ~/.local/share/joyride/overlay[-<profile>]/ (game writes, saves, registry)
 *   3. The original game install directory
 *
 * Writes always go to overlay[-<profile>]/ and never modify either the game
 * install or the player's mods/ folder.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>

#include "win32hle.h"
#include "joyride_hle.h"

static char *g_drive[26];

void hle_set_drive(char letter, const char *host_root) {
    int i = (letter | 0x20) - 'a';
    if (i < 0 || i >= 26) return;
    free(g_drive[i]);
    g_drive[i] = host_root ? realpath(host_root, NULL) : NULL;
}

static const char *drive_root(int i) {
    if (g_drive[i]) return g_drive[i];
    return i == 'z' - 'a' ? "" : NULL;          /* Z: is the host's root */
}

static int at_or_under(const char *path, const char *root) {
    size_t len = strlen(root);
    if (strncmp(path, root, len)) return 0;
    if (len == 1 && root[0] == '/') return path[0] == '/';
    return path[len] == '/' || path[len] == 0;
}

/* ---- directory listings, kept ---- */
#define DIR_CACHE 32
typedef struct { char *name; int is_dir; } dent_t;
static struct { char *dir; dent_t *ents; int n; unsigned gen; } g_dc[DIR_CACHE];
static int g_dc_next;
static unsigned g_path_gen = 1;
static pthread_mutex_t g_dc_lock = PTHREAD_MUTEX_INITIALIZER;
void hle_path_changed(void) { __sync_fetch_and_add(&g_path_gen, 1); }

static void dc_drop(int i) {
    for (int k = 0; k < g_dc[i].n; k++) free(g_dc[i].ents[k].name);
    free(g_dc[i].ents), free(g_dc[i].dir);
    g_dc[i].ents = NULL, g_dc[i].dir = NULL, g_dc[i].n = 0;
}

static int dir_find(const char *dir, const char *want, char *name, size_t n, int *is_dir) {
    unsigned gen = g_path_gen;
    pthread_mutex_lock(&g_dc_lock);
    int slot = -1;
    for (int i = 0; i < DIR_CACHE; i++)
        if (g_dc[i].dir && !strcmp(g_dc[i].dir, dir)) { slot = i; break; }
    if (slot >= 0 && g_dc[slot].gen != gen) { dc_drop(slot); slot = -1; }
    if (slot < 0) {
        slot = g_dc_next, g_dc_next = (g_dc_next + 1) % DIR_CACHE;
        dc_drop(slot);
        int cap = 64, cnt = 0;
        dent_t *ents = (dent_t *)malloc(sizeof *ents * (size_t)cap);
        DIR *d = opendir(dir);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (cnt == cap) ents = (dent_t *)realloc(ents, sizeof *ents * (size_t)(cap *= 2));
            ents[cnt].name = strdup(e->d_name);
            int t = e->d_type == DT_DIR ? 1 : e->d_type == DT_UNKNOWN ? -1 : 0;
            if (t < 0) {
                char full[1024];
                struct stat st;
                snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
                t = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
            }
            ents[cnt++].is_dir = t;
        }
        if (d) closedir(d);
        g_dc[slot].dir = strdup(dir), g_dc[slot].ents = ents, g_dc[slot].n = cnt, g_dc[slot].gen = gen;
    }
    int found = 0;
    for (int k = 0; k < g_dc[slot].n && !found; k++)
        if (!strcasecmp(g_dc[slot].ents[k].name, want)) {
            snprintf(name, n, "%s", g_dc[slot].ents[k].name);
            if (is_dir) *is_dir = g_dc[slot].ents[k].is_dir;
            found = 1;
        }
    pthread_mutex_unlock(&g_dc_lock);
    return found;
}

static int cached_stat(const char *path, int *is_dir) {
    const char *slash = strrchr(path, '/');
    if (!slash || !slash[1]) { struct stat st; int r = stat(path, &st) == 0; if (r && is_dir) *is_dir = S_ISDIR(st.st_mode); return r; }
    char dir[1024], name[512];
    size_t dl = (size_t)(slash - path);
    if (dl >= sizeof dir) return 0;
    memcpy(dir, path, dl), dir[dl] = 0;
    return dir_find(dl ? dir : "/", slash + 1, name, sizeof name, is_dir) && !strcmp(name, slash + 1);
}

static int join_component(char *out, size_t n, const char *anchor, const char *comp, size_t clen) {
    size_t len = strlen(out);
    if (clen == 1 && comp[0] == '.') return 1;
    if (clen == 2 && comp[0] == '.' && comp[1] == '.') {
        if (anchor) {
            size_t root_len = strlen(anchor);
            if (!at_or_under(out, anchor) || len <= root_len) {
                snprintf(out, n, "%s", anchor);
                return 1;
            }
            char *slash = strrchr(out, '/');
            if (!slash || (size_t)(slash - out) < root_len) snprintf(out, n, "%s", anchor);
            else if (slash == out) slash[1] = 0;
            else *slash = 0;
            if (!at_or_under(out, anchor)) snprintf(out, n, "%s", anchor);
            return 1;
        }
        if (!len || !strcmp(out, ".")) { snprintf(out, n, ".."); return 1; }
        char *slash = strrchr(out, '/');
        if (slash && strcmp(slash + 1, "..")) { if (slash == out) slash[1] = 0; else *slash = 0; return 1; }
        snprintf(out + len, n - len, "%s..", len && out[len - 1] != '/' ? "/" : "");
        return 1;
    }
    char want[512];
    if (clen >= sizeof want) clen = sizeof want - 1;
    memcpy(want, comp, clen), want[clen] = 0;
    const char *sep = len && out[len - 1] != '/' ? "/" : "";
    char name[512];
    int found = dir_find(len ? out : ".", want, name, sizeof name, NULL);
    snprintf(out + len, n - len, "%s%s", sep, found ? name : want);
    return found;
}

/* ---- overlays (writes & mods) -------------------------------------------- */

static char *g_overlay_base, *g_overlay;
static char *g_mods_base, *g_mods_root, *g_mods_dir;
static int g_mods_count;

void hle_set_overlay(const char *base, const char *overlay) {
    free(g_overlay_base), free(g_overlay);
    g_overlay_base = base && overlay ? realpath(base, NULL) : NULL;
    g_overlay = base && overlay ? realpath(overlay, NULL) : NULL;
    if (!g_overlay_base || !g_overlay) free(g_overlay_base), free(g_overlay), g_overlay_base = g_overlay = NULL;
}

static void mkdirs_local(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}

static int count_mod_files(const char *dir, int depth) {
    if (depth > 4) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int total = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (depth == 0 && (!strcasecmp(e->d_name, "README.txt") || !strcasecmp(e->d_name, "textures_dump"))) continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) total += count_mod_files(full, depth + 1);
        else if (S_ISREG(st.st_mode)) total++;
    }
    closedir(d);
    return total;
}

void joyride_mods_init(const char *install_root, const char *data_dir, const char *profile) {
    free(g_mods_base); free(g_mods_root); free(g_mods_dir);
    g_mods_base = g_mods_root = g_mods_dir = NULL;
    g_mods_count = 0;
    if (!install_root || !data_dir) return;

    const char *prof = (profile && *profile && !strchr(profile, '/') && strcmp(profile, ".") && strcmp(profile, ".."))
                     ? profile : (joyride_game == 2 ? "gta2" : "gta1");

    char root_mods[1024], sub[1024], readme[1056];
    snprintf(root_mods, sizeof root_mods, "%s/mods", data_dir);
    mkdirs_local(root_mods);
    char global_radio[1056];
    snprintf(global_radio, sizeof global_radio, "%s/radio", root_mods);
    mkdirs_local(global_radio);
    static const char *const k_profiles[] = { "gta1", "london1969", "london1961", "gta2" };
    for (int i = 0; i < 4; i++) {
        snprintf(sub, sizeof sub, "%s/%s", root_mods, k_profiles[i]);
        mkdirs_local(sub);
    }
    snprintf(sub, sizeof sub, "%s/%s", root_mods, prof);
    mkdirs_local(sub);
    char texdir[1056], radiodir[1056];
    snprintf(texdir, sizeof texdir, "%s/textures", sub);
    mkdirs_local(texdir);
    snprintf(radiodir, sizeof radiodir, "%s/radio", sub);
    mkdirs_local(radiodir);

    snprintf(readme, sizeof readme, "%s/README.txt", root_mods);
    if (access(readme, F_OK) != 0) {
        FILE *f = fopen(readme, "w");
        if (f) {
            fputs(
                "Joyride Non-Destructive Mods Folder\n"
                "===================================\n\n"
                "Drop replacement game files into the matching subfolder:\n"
                "  mods/gta1/        Grand Theft Auto (1997)\n"
                "  mods/london1969/  GTA: London 1969\n"
                "  mods/london1961/  GTA: London 1961\n"
                "  mods/gta2/        Grand Theft Auto 2 (1999)\n\n"
                "Custom FM Radio Station:\n"
                "  Drop .mp3, .ogg, .flac, .m4a, or .wav songs into:\n"
                "    mods/<profile>/radio/   (profile-specific Custom FM)\n"
                "    mods/radio/             (shared Custom FM across profiles)\n"
                "  Then tune to Custom FM via L1/R1 or the [R3] Pager 3:FM tab in any car.\n\n"
                "Supported drop-in overrides (preserve subfolders OR drop directly in the profile folder):\n"
                "  - GTA 1 / London: STYLE001.G24..STYLE004.G24, NYC.CMP, SANB.CMP, MIAMI.CMP, UK.CMP,\n"
                "                    MISSION.INI, custom soundtrack WAVs\n"
                "  - GTA 2:          bil.sty, ste.sty, wil.sty, bil.gmp, ste.gmp, wil.gmp, *.scr, *.gxt,\n"
                "                    test1.seq, nyc.gci, etc.\n"
                "  - GTA 2 HD PNGs:  Place 32-bit RGBA PNG texture overrides in:\n"
                "                    mods/gta2/textures/<16-hex-hash>.png\n"
                "                    Run once with JOYRIDE_TEX_DUMP=1 to dump hashes to textures_dump/.\n\n"
                "Toggle mods on/off anytime from the F1 menu (Gameplay -> Mods folder).\n"
                "Original game installs are never modified.\n",
                f);
            fclose(f);
        }
    }
    char radio_readme[1088];
    snprintf(radio_readme, sizeof radio_readme, "%s/README.txt", global_radio);
    if (access(radio_readme, F_OK) != 0) {
        FILE *f = fopen(radio_readme, "w");
        if (f) {
            fputs(
                "Joyride Custom FM Radio\n"
                "=======================\n\n"
                "Drop .mp3, .ogg, .flac, .m4a, or .wav tracks here (or in mods/<profile>/radio/)\n"
                "to enable the selectable Custom FM station in cars and the [R3] Pager 3:FM tab.\n",
                f);
            fclose(f);
        }
    }

    g_mods_base = realpath(install_root, NULL);
    g_mods_root = realpath(root_mods, NULL);
    g_mods_dir = realpath(sub, NULL);
    if (!g_mods_base || !g_mods_dir) {
        free(g_mods_base); free(g_mods_root); free(g_mods_dir);
        g_mods_base = g_mods_root = g_mods_dir = NULL;
        return;
    }
    g_mods_count = count_mod_files(g_mods_dir, 0);
    hle_path_changed();
    fprintf(stderr, "[mods] %s (%d file%s, %s)\n", g_mods_dir, g_mods_count, g_mods_count == 1 ? "" : "s",
            joyride_cfg.mods ? "enabled" : "disabled");
}

const char *joyride_mods_dir(void) { return g_mods_dir ? g_mods_dir : ""; }
int joyride_mods_count(void) { return g_mods_count; }

int joyride_mods_radio_dirs(char out_dirs[2][1024]) {
    int n = 0;
    out_dirs[0][0] = 0;
    out_dirs[1][0] = 0;
    if (g_mods_dir && *g_mods_dir) {
        snprintf(out_dirs[n++], 1024, "%s/radio", g_mods_dir);
    }
    if (g_mods_root && *g_mods_root) {
        snprintf(out_dirs[n++], 1024, "%s/radio", g_mods_root);
    }
    return n;
}

static int mods_lookup_path(const char *rel, char *out, size_t n) {
    if (!g_mods_dir || !rel || !*rel) return 0;
    snprintf(out, n, "%s", g_mods_dir);
    const char *p = rel;
    int exists = 1;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        const char *e = p;
        while (*e && *e != '/' && *e != '\\') e++;
        if (e > p) exists = join_component(out, n, g_mods_dir, p, (size_t)(e - p)) && exists;
        p = e;
    }
    int is_dir = 0;
    return exists && cached_stat(out, &is_dir) && !is_dir;
}

static int mods_find_rel(const char *rel, char *out, size_t n) {
    if (!g_mods_dir || !g_mods_count || !rel || !*rel) return 0;
    while (*rel == '/' || *rel == '\\') rel++;
    if (!*rel) return 0;
    /* 1. Exact relative path inside mods/<profile>/ (e.g. GTADATA/STYLE001.G24) */
    if (mods_lookup_path(rel, out, n)) return 1;
    /* 2. Stripped leading GTADATA/ or data/ (e.g. UK/UK.CMP or STYLE001.G24) */
    const char *after = NULL;
    if (!strncasecmp(rel, "gtadata/", 8) || !strncasecmp(rel, "gtadata\\", 8)) after = rel + 8;
    else if (!strncasecmp(rel, "data/", 5) || !strncasecmp(rel, "data\\", 5)) after = rel + 5;
    if (after && *after && mods_lookup_path(after, out, n)) return 1;
    /* 3. Flat basename drop directly in mods/<profile>/ (e.g. STYLE001.G24, bil.sty, MISSION.INI) */
    const char *base = rel;
    for (const char *q = rel; *q; q++) if (*q == '/' || *q == '\\') base = q + 1;
    if (base != rel && *base && (!after || base != after) && mods_lookup_path(base, out, n)) return 1;
    return 0;
}

int joyride_mods_resolve(const char *rel_or_name, char *out, size_t n) {
    if (out && n) out[0] = 0;
    if (!joyride_cfg.mods || !g_mods_dir || !g_mods_count) return 0;
    return mods_find_rel(rel_or_name, out, n);
}

int joyride_mods_texture_png(uint64_t hash, char *out, size_t n) {
    if (out && n) out[0] = 0;
    if (!joyride_cfg.mods || !g_mods_dir || !g_mods_count) return 0;
    char dir[1024], want[32], found[256];
    int is_dir = 0;
    snprintf(dir, sizeof dir, "%s/textures", g_mods_dir);
    snprintf(want, sizeof want, "%016llx.png", (unsigned long long)hash);
    if (!dir_find(dir, want, found, sizeof found, &is_dir) || is_dir) return 0;
    snprintf(out, n, "%s/%s", dir, found);
    return 1;
}

static void absolute(const char *host, char *out, size_t n) {
    char cwd[768];
    if (host[0] == '/' || !getcwd(cwd, sizeof cwd)) snprintf(out, n, "%s", host);
    else snprintf(out, n, "%s/%s", cwd, strcmp(host, ".") ? host : "");
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
}

static int under(const char *path, const char *dir) {
    size_t l = strlen(dir);
    if (l == 1 && dir[0] == '/') return path[0] == '/';
    return !strncmp(path, dir, l) && (path[l] == '/' || !path[l]);
}

static int normalize_absolute(const char *path, char *out, size_t n) {
    if (!path || path[0] != '/' || !n) return 0;
    if (snprintf(out, n, "/") >= (int)n) return 0;
    const char *p = path;
    while (*p == '/') p++;
    while (*p) {
        const char *e = p;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - p);
        if (len == 1 && p[0] == '.') {
            /* skip */
        } else if (len == 2 && p[0] == '.' && p[1] == '.') {
            if (strcmp(out, "/")) {
                char *slash = strrchr(out, '/');
                if (!slash || slash == out) snprintf(out, n, "/");
                else *slash = 0;
            }
        } else if (len) {
            size_t used = strlen(out);
            int wrote = snprintf(out + used, n - used, "%s%.*s", used > 1 ? "/" : "", (int)len, p);
            if (wrote < 0 || (size_t)wrote >= n - used) return 0;
        }
        p = e;
        while (*p == '/') p++;
    }
    return 1;
}

int hle_overlay_of(const char *host, char *out, size_t n) {
    char abs[1024], normalized[1024];
    out[0] = 0;
    if (!g_overlay) return -1;
    absolute(host, abs, sizeof abs);
    if (!normalize_absolute(abs, normalized, sizeof normalized) ||
        under(normalized, g_overlay) || !under(normalized, g_overlay_base)) return -1;
    snprintf(out, n, "%s", g_overlay);
    const char *p = normalized + strlen(g_overlay_base);
    int exists = 1;
    while (*p) {
        while (*p == '/') p++;
        const char *e = p;
        while (*e && *e != '/') e++;
        if (e > p) exists = join_component(out, n, g_overlay, p, (size_t)(e - p)) && exists;
        p = e;
    }
    return exists;
}

static int mods_of_host(const char *host, char *out, size_t n) {
    if (!joyride_cfg.mods || !g_mods_dir || !g_mods_base || !g_mods_count) return 0;
    char abs[1024], normalized[1024];
    absolute(host, abs, sizeof abs);
    if (!normalize_absolute(abs, normalized, sizeof normalized) ||
        under(normalized, g_mods_dir) || !under(normalized, g_mods_base)) return 0;
    const char *rel = normalized + strlen(g_mods_base);
    while (*rel == '/') rel++;
    if (!*rel) return 0;
    return mods_find_rel(rel, out, n);
}

static int host_path_plain(const char *guest, char *out, size_t n);

int hle_host_path_for_write(const char *guest, char *out, size_t n, int keep) {
    char base[1024], ov[1024];
    int exists_plain = host_path_plain(guest, base, sizeof base);
    if (hle_overlay_of(base, ov, sizeof ov) < 0) {
        snprintf(out, n, "%s", base);
        return exists_plain;
    }
    char src[1024];
    int exists = hle_host_path(guest, src, sizeof src);
    for (char *s = ov + strlen(g_overlay); *s && (s = strchr(s + 1, '/')); ) {
        *s = 0;
        mkdir(ov, 0755);
        *s = '/';
    }
    if (keep && exists && strcmp(src, ov) != 0) {
        FILE *in = fopen(src, "rb"), *to = in ? fopen(ov, "wb") : NULL;
        char buf[65536];
        size_t r;
        while (to && (r = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, r, to);
        if (in) fclose(in);
        if (to) fclose(to);
    }
    hle_path_changed();
    snprintf(out, n, "%s", ov);
    return keep && exists;
}

int hle_host_path(const char *guest, char *out, size_t n) {
    int exists = host_path_plain(guest, out, n);
    char alt[1024];
    if (mods_of_host(out, alt, sizeof alt)) {
        snprintf(out, n, "%s", alt);
        return 1;
    }
    int is_dir = 0;
    if (g_overlay && hle_overlay_of(out, alt, sizeof alt) == 1 && cached_stat(alt, &is_dir) && !is_dir) {
        snprintf(out, n, "%s", alt);
        return 1;
    }
    return exists;
}

int hle_host_path_base(const char *guest, char *out, size_t n) { return host_path_plain(guest, out, n); }

static int host_path_plain(const char *guest, char *out, size_t n) {
    out[0] = 0;
    if (!guest) return 0;
    const char *p = guest;
    const char *anchor = NULL;
    if (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':') {
        const char *root = drive_root((p[0] | 0x20) - 'a');
        if (!root) return 0;
        anchor = *root ? root : "/";
        snprintf(out, n, "%s", anchor);
        p += 2;
        while (*p == '\\' || *p == '/') p++;
    } else if (*p == '\\' || *p == '/') {
        const char *root = drive_root(2);
        anchor = root && *root ? root : "/";
        snprintf(out, n, "%s", anchor);
        while (*p == '\\' || *p == '/') p++;
    }
    while (*p) {
        const char *e = p;
        while (*e && *e != '\\' && *e != '/') e++;
        if (e > p) join_component(out, n, anchor, p, (size_t)(e - p));
        p = e;
        while (*p == '\\' || *p == '/') p++;
    }
    if (!out[0]) snprintf(out, n, ".");
    return cached_stat(out, NULL);
}

void hle_guest_path(const char *host, char *out, size_t n) {
    char abs[1024];
    if (host[0] != '/') {
        char cwd[768];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(abs, sizeof abs, "%s/%s", cwd, host);
    } else {
        snprintf(abs, sizeof abs, "%s", host);
    }
    char *real = realpath(abs, NULL);
    const char *h = real ? real : abs;
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < 26; i++) {
        const char *r = g_drive[i];
        size_t l = r ? strlen(r) : 0;
        if (r && !strncmp(h, r, l) && (h[l] == '/' || !h[l]) && l >= best_len) best = i, best_len = l;
    }
    const char *rest = best >= 0 ? h + best_len : h;
    snprintf(out, n, "%c:%s", best >= 0 ? 'A' + best : 'Z', *rest ? "" : "\\");
    size_t k = strlen(out);
    for (; *rest && k + 1 < n; rest++) out[k++] = *rest == '/' ? '\\' : *rest;
    out[k] = 0;
    free(real);
}
