/*
 * joyride - the city map (Select on the controller, M on the keyboard).
 *
 * GTA has no map picture, so joyride draws one per city from the game's
 * own data, the first time it runs, and keeps it in
 * ~/.local/share/joyride/maps/<city>.bmp:
 *
 *   <city>.CMP  (as the mission script names it) 28-byte header (version, style number, ...; then the sizes
 *               of the route, object, column, block and nav sections), a
 *               256x256 table of column offsets, the columns (empty levels
 *               at the top, then that many fewer than 6 block numbers, from
 *               the bottom up) and the blocks (8 bytes: type bits, the
 *               lid's rotation in the top two; an extra byte, remap in
 *               bits 3-4 and flips in 5-6; then the left, right, top,
 *               bottom and lid tile numbers).
 *   STYLE00n.G24  64-byte header of section sizes; side, lid and aux tiles
 *               (64x64, 8-bit, 16 to a 256x256 page); the colour tables (256
 *               colours each, 64 to a 64 KB page, colour c of table k at
 *               c * 256 + k * 4, the same layout the game's renderer reads);
 *               the palette index (4 entries a tile) and the rest.
 *
 * Each of the 65536 cells is the lid of its topmost block with one (lid L
 * is tile sides + L), rotated and flipped as the block says, averaged down
 * to 8x8: a 2048x2048 picture.
 *
 * In play the map shows over the game at 70% (the presenter's map pass,
 * shaders/map.frag): the player as a bright blue dot (on foot the ped's
 * position, ped +0x90/+0x94; driving, the car's centre), the game's objective
 * arrows (0x784234, kind at 0x784744: a car or a person by id, or a
 * point; the red arrow at 0x785110 when 0x78472C is set) as bright red
 * dots. The current city is the map file the game loaded ([0x6B3E88]); the
 * cities built are those the mission script names (London's uk\\uk.cmp too).
 *
 * GTA2 (joyride_game 2): the levels data\test1.seq names (GMPFile, STYFile),
 * each map kept as maps-gta2/<gmp's name>.bmp, from
 *
 *   <level>.gmp  chunks ("GBMP", version; then 4-byte type, 4-byte size):
 *               DMAP, the map: 256x256 u32 column offsets (in words), the
 *               column words (height, offset; then a u32 block number for
 *               each level from offset up to height), the blocks (12 bytes:
 *               left, right, top, bottom, lid: a tile number in bits 0-9,
 *               flat (colour 0 see-through) in 12, flip in 13, rotation in
 *               14-15; arrows, slope).
 *   <style>.sty  chunks ("GBST"): TILE, 64x64 8-bit tiles 16 to a 256x256
 *               page; PPAL, the palettes, 64 to a 64 KB page (colour c of
 *               palette p at c * 256 + p % 64 * 4, BGRA); PALX, a tile's
 *               palette (tiles' palettes first).
 *
 * Each cell is its topmost lid, and through a flat one's see-through
 * pixels the lids under it. The level in play is the map file the game
 * loaded (its name at 0x5EC070); the player is the character's sprite
 * (+0x14, +0x18; 16.14 blocks) or, in a car, the camera's target (camera
 * +0x98, +0x9C); the dots are the game's arrows (17 at [0x672F40] + 0x1F18,
 * 0x7C each, pointing at +0x44, +0x48), those the game drew last frame.
 */
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

#define CELL 8
#define MAPPX (256 * CELL)

/* The cities: the map files the mission script names (", 22, nyc.cmp,";
 * London's "uk\\uk.cmp"), each map kept as its name made a file name
 * (nyc.bmp, uk_uk.bmp). */
#define MAXCITY 16
static char g_city[MAXCITY][64];
static int g_ncity;

static char g_root[4096], g_dir[4096];
static int g_open;
static float g_map_zoom = 1.0f;
static float g_map_cx = 0.5f, g_map_cy = 0.5f;
static int g_map_follow = 1;

/* ---- building -------------------------------------------------------------- */

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = len > 0 ? malloc((size_t)len) : NULL;
    if (d && fread(d, 1, (size_t)len, f) != (size_t)len) { free(d); d = NULL; }
    fclose(f);
    *n = d ? (size_t)len : 0;
    return d;
}

/* GTADATA/<name>, checking mods/<profile>/ first, whatever the case on disk */
static uint8_t *game_file(const char *name, size_t *n) {
    char path[4200], up[64], low[64], rel[96];
    size_t i = 0;
    for (; name[i] && i < sizeof up - 1; i++) {
        char c = name[i] == '\\' ? '/' : name[i];
        up[i] = (char)toupper((unsigned char)c), low[i] = (char)tolower((unsigned char)c);
    }
    up[i] = low[i] = 0;
    snprintf(rel, sizeof rel, "GTADATA/%s", low);
    if (joyride_mods_resolve(rel, path, sizeof path)) {
        uint8_t *md = slurp(path, n);
        if (md) return md;
    }
    snprintf(path, sizeof path, "%s/GTADATA/%s", g_root, up);
    uint8_t *d = slurp(path, n);
    if (!d) { snprintf(path, sizeof path, "%s/GTADATA/%s", g_root, low); d = slurp(path, n); }
    if (!d) { snprintf(path, sizeof path, "%s/gtadata/%s", g_root, low); d = slurp(path, n); }
    return d;
}

/* GTA2: data/<name>, checking mods/gta2/ first, whatever the case on disk */
static uint8_t *data_file(const char *name, size_t *n) {
    char path[4200], low[96], rel[112];
    size_t i = 0;
    for (; name[i] && i < sizeof low - 1; i++) low[i] = (char)tolower((unsigned char)(name[i] == '\\' ? '/' : name[i]));
    low[i] = 0;
    snprintf(rel, sizeof rel, "data/%s", low);
    if (joyride_mods_resolve(rel, path, sizeof path)) {
        uint8_t *md = slurp(path, n);
        if (md) return md;
    }
    snprintf(path, sizeof path, "%s/data/%s", g_root, low);
    uint8_t *d = slurp(path, n);
    if (d) return d;
    char dir[4200];                                       /* a listing: the name in any case */
    snprintf(dir, sizeof dir, "%s/data", g_root);
    DIR *dd = opendir(dir);
    struct dirent *e;
    while (dd && (e = readdir(dd)))
        if (!strcasecmp(e->d_name, low)) { snprintf(path, sizeof path, "%s/%s", dir, e->d_name); d = slurp(path, n); break; }
    if (dd) closedir(dd);
    return d;
}

static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static void write_bmp(const char *path, const uint8_t *rgb, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t row = (uint32_t)w * 3, size = 54 + row * (uint32_t)h;
    uint8_t hd[54] = { 'B', 'M' };
    memcpy(hd + 2, &size, 4);
    hd[10] = 54, hd[14] = 40;
    memcpy(hd + 18, &w, 4);
    int nh = -h;                                           /* top-down */
    memcpy(hd + 22, &nh, 4);
    hd[26] = 1, hd[28] = 24;
    fwrite(hd, 1, 54, f);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *p = rgb + ((size_t)y * w + x) * 3;
            uint8_t bgr[3] = { p[2], p[1], p[0] };
            fwrite(bgr, 1, 3, f);
        }
    fclose(f);
}

static uint8_t *read_bmp(const char *path) {               /* our own files only */
    size_t n;
    uint8_t *d = slurp(path, &n);
    if (!d || n != 54 + (size_t)MAPPX * MAPPX * 3 || d[0] != 'B') { free(d); return NULL; }
    uint8_t *rgba = malloc((size_t)MAPPX * MAPPX * 4);
    for (size_t i = 0; rgba && i < (size_t)MAPPX * MAPPX; i++) {
        const uint8_t *p = d + 54 + i * 3;
        rgba[4 * i] = p[0], rgba[4 * i + 1] = p[1], rgba[4 * i + 2] = p[2], rgba[4 * i + 3] = 255;   /* BGRA */
    }
    free(d);
    return rgba;
}

static int build(const char *city, const char *out) {
    char name[32];
    size_t cn, sn;
    uint8_t *cmp = game_file(city, &cn);
    if (!cmp || cn < 28 + 262144) { free(cmp); return 0; }
    snprintf(name, sizeof name, "style%03u.g24", cmp[4]);
    uint8_t *sty = game_file(name, &sn);
    if (!sty || sn < 64) { free(cmp); free(sty); return 0; }

    uint32_t col_size = u32(cmp + 16), blk_size = u32(cmp + 20);
    const uint8_t *base = cmp + 28, *cols = base + 262144, *blks = cols + col_size;
    uint32_t h[16];
    for (int i = 0; i < 16; i++) h[i] = u32(sty + 4 * i);
    uint32_t nside = h[1] / 4096, ntiles = (h[1] + h[2] + h[3]) / 4096;
    /* from the end: the palette index and what follows it; the colour
     * tables, padded to 64 KB, end where the index begins (an 8 KB block
     * comes between the tiles and the tables: reading them from just after
     * the tiles gave London's map other tiles' colours) */
    size_t rest = (size_t)h[10] + h[11] + h[12] + h[13] + h[14] + h[15];
    size_t pal0 = sn - rest;
    size_t cluts = ((size_t)h[5] + 0xFFFF) & ~(size_t)0xFFFF;
    size_t clut0 = pal0 > cluts ? pal0 - cluts : 0;
    if ((size_t)(blks - cmp) + blk_size > cn || clut0 < 64 + (size_t)h[1] + h[2] + h[3] || pal0 + h[10] > sn) { free(cmp); free(sty); return 0; }

    uint8_t *rgb = calloc((size_t)MAPPX * MAPPX, 3);
    uint8_t *top_h = calloc(256u * 256u, 1);
    for (int cy = 0; cy < 256; cy++)
        for (int cx = 0; cx < 256; cx++) {
            uint32_t off = u32(base + 4 * (cy * 256 + cx));
            if (off + 2 > col_size) continue;
            const uint8_t *c = cols + off;
            int empty = u16(c), n = 6 - empty;
            for (int k = n - 1; k >= 0; k--) {
                if ((size_t)(c + 2 + 2 * k + 2 - cols) > col_size) break;
                uint32_t bi = u16(c + 2 + 2 * k);
                if ((size_t)bi * 8 + 8 > blk_size) continue;
                if (blks[bi * 8 + 7]) { top_h[cy * 256 + cx] = (uint8_t)(k + 1); break; }
            }
        }
    for (int cy = 0; cy < 256; cy++)
        for (int cx = 0; cx < 256; cx++) {
            uint32_t off = u32(base + 4 * (cy * 256 + cx));
            if (off + 2 > col_size) continue;
            const uint8_t *c = cols + off;
            int empty = u16(c), n = 6 - empty;
            const uint8_t *b = NULL;
            for (int k = n - 1; k >= 0; k--) {                /* from the top down */
                if ((size_t)(c + 2 + 2 * k + 2 - cols) > col_size) break;
                uint32_t bi = u16(c + 2 + 2 * k);
                if ((size_t)bi * 8 + 8 > blk_size) continue;
                if (blks[bi * 8 + 7]) { b = blks + bi * 8; break; }
            }
            if (!b) continue;
            uint8_t ch = top_h[cy * 256 + cx];
            int sh_n = cy > 0 && top_h[(cy - 1) * 256 + cx] > ch;
            int sh_w = cx > 0 && top_h[cy * 256 + (cx - 1)] > ch;
            int sh_s = cy < 255 && top_h[(cy + 1) * 256 + cx] > ch;
            uint32_t tile = nside + b[7], tm = u16(b), ext = b[2];
            if (tile >= ntiles || tile * 4 + 3 >= h[10] / 2) continue;
            uint32_t clut = u16(sty + pal0 + 2 * (tile * 4 + ((ext >> 3) & 3)));
            size_t cl = clut0 + (size_t)(clut / 64) * 65536 + (clut % 64) * 4;
            const uint8_t *px = sty + 64 + (size_t)(tile / 16) * 65536 + ((tile % 16) / 4) * 64 * 256 + (tile % 4) * 64;
            int rot = tm >> 14, flipx = ext & 0x40, flipy = ext & 0x20;
            for (int oy = 0; oy < CELL; oy++)
                for (int ox = 0; ox < CELL; ox++) {
                    unsigned r = 0, g = 0, bl = 0;
                    for (int sy = 0; sy < 64 / CELL; sy++)
                        for (int sx = 0; sx < 64 / CELL; sx++) {
                            int u = ox * (64 / CELL) + sx, v = oy * (64 / CELL) + sy, t;
                            /* the cell's (u, v) in the tile: undo the flips, then the rotation */
                            if (flipx) u = 63 - u;
                            if (flipy) v = 63 - v;
                            for (int k = 0; k < rot; k++) t = u, u = 63 - v, v = t;
                            uint8_t i = px[v * 256 + u];
                            if (cl + (size_t)i * 256 + 2 >= sn) continue;
                            const uint8_t *col = sty + cl + (size_t)i * 256;
                            bl += col[0], g += col[1], r += col[2];
                        }
                    int cnt = (64 / CELL) * (64 / CELL);
                    unsigned rr = r / cnt, gg = g / cnt, bb = bl / cnt;
                    /* Subtle directional elevation AO / drop shadow on lower streets beside bridges/towers */
                    int ao = 256;
                    if (sh_n && oy < 4) ao = (ao * (182 + oy * 18)) >> 8;
                    if (sh_w && ox < 4) ao = (ao * (190 + ox * 16)) >> 8;
                    if (sh_s && oy >= CELL - 2) ao = (ao * 232) >> 8;
                    uint8_t *o = rgb + (((size_t)cy * CELL + oy) * MAPPX + (size_t)cx * CELL + ox) * 3;
                    o[0] = (uint8_t)((rr * (unsigned)ao) >> 8);
                    o[1] = (uint8_t)((gg * (unsigned)ao) >> 8);
                    o[2] = (uint8_t)((bb * (unsigned)ao) >> 8);
                }
        }
    write_bmp(out, rgb, MAPPX, MAPPX);
    free(top_h), free(rgb), free(cmp), free(sty);
    return 1;
}

/* ---- GTA2 ---- */
/* a chunk of a GBMP / GBST file: its data and size, or NULL */
static const uint8_t *chunk(const uint8_t *d, size_t n, const char *type, uint32_t *size) {
    for (size_t i = 6; i + 8 <= n;) {
        uint32_t len = u32(d + i + 4);
        if ((size_t)len > n - i - 8) return NULL;
        if (!memcmp(d + i, type, 4)) { *size = len; return d + i + 8; }
        i += 8 + (size_t)len;
    }
    return NULL;
}

static int build2(const char *gmpname, const char *styname, const char *out) {
    size_t gn, sn;
    uint8_t *gmp = data_file(gmpname, &gn), *sty = data_file(styname, &sn);
    uint32_t dsz = 0, tsz = 0, psz = 0, xsz = 0;
    const uint8_t *dm = gmp && gn > 6 && !memcmp(gmp, "GBMP", 4) ? chunk(gmp, gn, "DMAP", &dsz) : NULL;
    const uint8_t *tiles = sty && sn > 6 && !memcmp(sty, "GBST", 4) ? chunk(sty, sn, "TILE", &tsz) : NULL;
    const uint8_t *ppal = tiles ? chunk(sty, sn, "PPAL", &psz) : NULL, *palx = tiles ? chunk(sty, sn, "PALX", &xsz) : NULL;
    if (!dm || dsz < 262148 + 4 || !tiles || !ppal || !palx) { free(gmp), free(sty); return 0; }
    uint32_t cw = u32(dm + 262144);
    if ((size_t)cw * 4 + 262148 + 4 > dsz) { free(gmp), free(sty); return 0; }
    const uint8_t *cols = dm + 262148;
    uint32_t nb = u32(cols + (size_t)cw * 4);
    const uint8_t *blks = cols + (size_t)cw * 4 + 4;
    if ((size_t)(blks - dm) + (size_t)nb * 12 > dsz) { free(gmp), free(sty); return 0; }
    uint32_t ntiles = tsz / 4096;

    uint8_t *rgb = calloc((size_t)MAPPX * MAPPX, 3);
    uint8_t *top_h = calloc(256u * 256u, 1);
    for (int cy = 0; cy < 256; cy++)
        for (int cx = 0; cx < 256; cx++) {
            uint32_t o = u32(dm + 4 * (cy * 256 + cx));
            if (o >= cw) continue;
            uint32_t w0 = u32(cols + 4 * (size_t)o);
            top_h[cy * 256 + cx] = (uint8_t)(w0 & 0xFF);
        }
    for (int cy = 0; cy < 256; cy++)
        for (int cx = 0; cx < 256; cx++) {
            uint32_t o = u32(dm + 4 * (cy * 256 + cx));
            if (o >= cw) continue;
            uint32_t w0 = u32(cols + 4 * (size_t)o);
            int height = w0 & 0xFF, off = (w0 >> 8) & 0xFF;
            int sh_n = cy > 0 && top_h[(cy - 1) * 256 + cx] > height;
            int sh_w = cx > 0 && top_h[cy * 256 + (cx - 1)] > height;
            uint16_t lids[8];
            int nl = 0;
            for (int z = height - 1; z >= off && nl < 8; z--) {          /* from the top down, through flat ones */
                if (o + 1 + (uint32_t)(z - off) >= cw) continue;
                uint32_t bi = u32(cols + 4 * (size_t)(o + 1 + (uint32_t)(z - off)));
                if (bi >= nb) continue;
                uint16_t lid = u16(blks + (size_t)bi * 12 + 8);
                if (!(lid & 0x3FF) || (lid & 0x3FF) >= ntiles || (lid & 0x3FF) >= xsz / 2) continue;
                lids[nl++] = lid;
                if (!(lid & 0x1000)) break;
            }
            if (!nl) continue;
            for (int oy = 0; oy < CELL; oy++)
                for (int ox = 0; ox < CELL; ox++) {
                    unsigned r = 0, g = 0, bl = 0, cnt = 0;
                    for (int sy = 0; sy < 64 / CELL; sy++)
                        for (int sx = 0; sx < 64 / CELL; sx++)
                            for (int k = 0; k < nl; k++) {
                                uint16_t lid = lids[k];
                                uint32_t t = lid & 0x3FF;
                                int u = ox * (64 / CELL) + sx, v = oy * (64 / CELL) + sy, tmp;
                                if (lid & 0x2000) u = 63 - u;
                                for (int q = 0; q < ((lid >> 14) & 3); q++) tmp = u, u = 63 - v, v = tmp;
                                uint8_t i = tiles[(size_t)(t / 16) * 65536 + ((t % 16) / 4 * 64 + (size_t)v) * 256 + (t % 4) * 64 + (size_t)u];
                                if (!i && (lid & 0x1000)) continue;          /* see-through: the lid under it */
                                uint32_t p = u16(palx + 2 * t);
                                size_t c = (size_t)(p / 64) * 65536 + (size_t)i * 256 + (p % 64) * 4;
                                if (c + 3 > psz) break;
                                bl += ppal[c], g += ppal[c + 1], r += ppal[c + 2], cnt++;
                                break;
                            }
                    uint8_t *o3 = rgb + (((size_t)cy * CELL + oy) * MAPPX + (size_t)cx * CELL + ox) * 3;
                    if (cnt) {
                        int ao = 256;
                        if (sh_n && oy < 4) ao = (ao * (186 + oy * 17)) >> 8;
                        if (sh_w && ox < 4) ao = (ao * (194 + ox * 15)) >> 8;
                        o3[0] = (uint8_t)(((r / cnt) * (unsigned)ao) >> 8);
                        o3[1] = (uint8_t)(((g / cnt) * (unsigned)ao) >> 8);
                        o3[2] = (uint8_t)(((bl / cnt) * (unsigned)ao) >> 8);
                    }
                }
        }
    write_bmp(out, rgb, MAPPX, MAPPX);
    free(top_h), free(rgb), free(gmp), free(sty);
    return 1;
}

/* GTA2's levels: test1.seq's GMPFile and STYFile, each pair once */
static char g_sty[MAXCITY][64];
static void find_levels(void) {
    size_t n;
    uint8_t *seq = data_file("test1.seq", &n);
    g_ncity = 0;
    if (!seq) return;
    char *t = malloc(n + 1);
    memcpy(t, seq, n), t[n] = 0;
    free(seq);
    char gmp[64] = "";
    for (char *line = strtok(t, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char key[32], val[64];
        if (sscanf(line, " %31[A-Za-z] = %63s", key, val) != 2) continue;
        if (!strcasecmp(key, "GMPFile")) snprintf(gmp, sizeof gmp, "%s", val);
        else if (!strcasecmp(key, "STYFile") && gmp[0] && g_ncity < MAXCITY) {
            int seen = 0;
            for (int c = 0; c < g_ncity; c++) seen |= !strcasecmp(g_city[c], gmp);
            if (!seen) snprintf(g_city[g_ncity], sizeof g_city[0], "%s", gmp), snprintf(g_sty[g_ncity++], sizeof g_sty[0], "%s", val);
            gmp[0] = 0;
        }
    }
    free(t);
}

/* a map file's name as the picture's: lower case, folders joined by '_',
 * no ".cmp" ("uk\\uk.cmp" -> "uk_uk") */
static void city_key(const char *name, char *out, size_t n) {
    size_t j = 0;
    for (size_t i = 0; name[i] && j + 1 < n; i++) {
        char c = (char)tolower((unsigned char)name[i]);
        if (c == '.' && (!strncasecmp(name + i, ".cmp", 4) || !strncasecmp(name + i, ".gmp", 4))) break;
        out[j++] = c == '\\' || c == '/' ? '_' : isalnum((unsigned char)c) ? c : '_';
    }
    out[j] = 0;
}

/* the map files the mission script names, each once */
static void find_cities(void) {
    size_t n;
    uint8_t *ini = game_file("mission.ini", &n);
    g_ncity = 0;
    if (!ini) return;
    for (size_t i = 0; i + 4 < n && g_ncity < MAXCITY; i++) {
        if (tolower(ini[i]) != '.' || tolower(ini[i + 1]) != 'c' || tolower(ini[i + 2]) != 'm' || tolower(ini[i + 3]) != 'p') continue;
        size_t b = i;                                     /* back to the ", " before the name */
        while (b > 0 && ini[b - 1] != ' ' && ini[b - 1] != ',' && ini[b - 1] != '\n' && i - b < 48) b--;
        char name[64];
        size_t len = i + 4 - b;
        if (len >= sizeof name || len <= 4) continue;
        memcpy(name, ini + b, len), name[len] = 0;
        int seen = 0;
        for (int c = 0; c < g_ncity; c++) seen |= !strcasecmp(g_city[c], name);
        if (!seen) snprintf(g_city[g_ncity++], sizeof g_city[0], "%s", name);
    }
    free(ini);
}

/* The maps' format: maps made before it are made again (3: elevation AO shadows) */
#define MAP_FORMAT "3"
static void check_format(void) {
    char path[4200], have[16] = "";
    snprintf(path, sizeof path, "%s/format", g_dir);
    FILE *f = fopen(path, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (!strncmp(have, MAP_FORMAT, strlen(MAP_FORMAT))) return;
    const char *old[] = { "nyc", "sanb", "miami" };       /* format 1 made only these */
    for (int i = 0; i < 3; i++) {
        char p[4200];
        snprintf(p, sizeof p, "%s/%s.bmp", g_dir, old[i]);
        remove(p);
    }
    for (int i = 0; i < g_ncity; i++) {
        char p[4200], key[64];
        city_key(g_city[i], key, sizeof key);
        snprintf(p, sizeof p, "%s/%s.bmp", g_dir, key);
        remove(p);
    }
    if ((f = fopen(path, "w"))) { fputs(MAP_FORMAT "\n", f); fclose(f); }
}

static int mod_newer_than(const char *rel_a, const char *rel_b, time_t bmp_mtime) {
    char p[4200];
    struct stat st;
    if (rel_a && joyride_mods_resolve(rel_a, p, sizeof p) && stat(p, &st) == 0 && st.st_mtime > bmp_mtime) return 1;
    if (rel_b && joyride_mods_resolve(rel_b, p, sizeof p) && stat(p, &st) == 0 && st.st_mtime > bmp_mtime) return 1;
    return 0;
}

static void *build_all(void *arg) {
    (void)arg;
    if (joyride_game == 2) find_levels();
    else find_cities(), check_format();
    for (int i = 0; i < g_ncity; i++) {
        char path[4200], key[64];
        struct stat st;
        city_key(g_city[i], key, sizeof key);
        snprintf(path, sizeof path, "%s/%s.bmp", g_dir, key);
        if (stat(path, &st) == 0) {
            char ra[128], rb[128];
            if (joyride_game == 2) {
                snprintf(ra, sizeof ra, "data/%s", g_city[i]);
                snprintf(rb, sizeof rb, "data/%s", g_sty[i]);
                if (!mod_newer_than(ra, rb, st.st_mtime)) continue;
            } else {
                snprintf(ra, sizeof ra, "GTADATA/%s", g_city[i]);
                if (!mod_newer_than(ra, NULL, st.st_mtime)) continue;
            }
        }
        char tmp[4300];
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        if (joyride_game == 2 ? build2(g_city[i], g_sty[i], tmp) : build(g_city[i], tmp)) { rename(tmp, path); fprintf(stderr, "[map] built %s\n", path); }
        else fprintf(stderr, "[map] could not build the %s map\n", g_city[i]);
    }
    return NULL;
}

/* At start-up: build the maps not built yet, in the background. */
void joyride_map_init(const char *install_root, const char *data_dir) {
    snprintf(g_root, sizeof g_root, "%s", install_root);
    const char *prof = getenv("JOYRIDE_PROFILE");          /* a game of its own (main.c): its own maps */
    if (joyride_game == 2) snprintf(g_dir, sizeof g_dir, "%s/maps-gta2", data_dir);
    else if (prof && *prof && !strchr(prof, '/') && strcmp(prof, ".") && strcmp(prof, ".."))
        snprintf(g_dir, sizeof g_dir, "%s/maps-%.64s", data_dir, prof);
    else snprintf(g_dir, sizeof g_dir, "%s/maps", data_dir);
    mkdir(g_dir, 0755);
    pthread_t t;
    if (pthread_create(&t, NULL, build_all, NULL) == 0) pthread_detach(t);
}

/* ---- in play ------------------------------------------------------------- */

void joyride_map_toggle(void) {
    g_open = !g_open;
    if (g_open) {
        joyride_pager_close();
        g_map_zoom = 1.0f;
        g_map_follow = 1;
        float pl[2] = { 0.5f, 0.5f }, obj[1][2];
        joyride_map_dots(pl, obj, 1);
        if (pl[0] > 0.0f && pl[0] < 1.0f && pl[1] > 0.0f && pl[1] < 1.0f) {
            g_map_cx = pl[0], g_map_cy = pl[1];
        } else {
            g_map_cx = 0.5f, g_map_cy = 0.5f;
        }
    }
}
int joyride_map_open(void) { return g_open; }

static float clampf_map(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

int joyride_map_state(float view[3], int *follow, float *zoom) {
    if (g_map_zoom < 1.0f) g_map_zoom = 1.0f;
    if (g_map_zoom > 6.0f) g_map_zoom = 6.0f;
    float span = 1.0f / g_map_zoom;
    if (g_map_follow) {
        float pl[2] = { 0.5f, 0.5f }, obj[1][2];
        joyride_map_dots(pl, obj, 1);
        if (pl[0] > 0.0f && pl[0] < 1.0f && pl[1] > 0.0f && pl[1] < 1.0f)
            g_map_cx = pl[0], g_map_cy = pl[1];
    }
    float half = span * 0.5f;
    g_map_cx = clampf_map(g_map_cx, half, 1.0f - half);
    g_map_cy = clampf_map(g_map_cy, half, 1.0f - half);
    if (view) {
        view[0] = clampf_map(g_map_cx - half, 0.0f, 1.0f - span);
        view[1] = clampf_map(g_map_cy - half, 0.0f, 1.0f - span);
        view[2] = span;
    }
    if (follow) *follow = g_map_follow;
    if (zoom) *zoom = g_map_zoom;
    return g_open;
}

void joyride_map_control(float pan_x, float pan_y, float zoom_delta, int recenter) {
    if (!g_open) return;
    if (recenter) g_map_follow = 1;
    if (fabsf(zoom_delta) > 1e-4f) {
        g_map_zoom = clampf_map(g_map_zoom * (1.0f + zoom_delta), 1.0f, 6.0f);
    }
    if (fabsf(pan_x) > 1e-4f || fabsf(pan_y) > 1e-4f) {
        g_map_follow = 0;
        float span = 1.0f / g_map_zoom;
        float half = span * 0.5f;
        g_map_cx = clampf_map(g_map_cx + pan_x * span, half, 1.0f - half);
        g_map_cy = clampf_map(g_map_cy + pan_y * span, half, 1.0f - half);
    }
}

void joyride_map_wheel(float ticks) {
    joyride_map_control(0.0f, 0.0f, ticks * 0.18f, 0);
}


/* the city now: the map file the game loaded, as its picture's name */
static int city(char *key, size_t n) {
    char name[64] = { 0 };
    uint32_t at = joyride_game == 2 ? 0x5EC070u : 0x6B3E88u;      /* GTA2: "data\\wil.gmp" */
    for (int i = 0; i < 63; i++) {
        name[i] = (char)MEM8(at + (uint32_t)i);
        if (!name[i]) break;
    }
    if (!name[0]) return 0;
    const char *b = name;
    if (joyride_game == 2) for (const char *q = name; *q; q++) if (*q == '\\' || *q == '/') b = q + 1;
    city_key(b, key, n);
    return key[0] != 0;
}

const char *joyride_map_city_label(void) {
    char key[64];
    if (!city(key, sizeof key)) return "City Map";
    if (!strcmp(key, "nyc")) return "Liberty City";
    if (!strcmp(key, "sanb")) return "San Andreas";
    if (!strcmp(key, "miami")) return "Vice City";
    if (!strcmp(key, "uk_uk") || !strcmp(key, "uk")) return "London";
    if (!strcmp(key, "wil")) return "Downtown District";
    if (!strcmp(key, "ste")) return "Residential District";
    if (!strcmp(key, "bil")) return "Industrial District";
    return "City Map";
}

int joyride_player_heading(float *angle_rad) {
    if (!angle_rad) return 0;
    if (joyride_game == 2) {
        uint32_t pl = joyride_gta2_player();
        if (pl < 0x10000u || pl >= 0x7F000000u) return 0;
        uint32_t ped = MEM32(pl + 0x168u);
        uint32_t spr = (ped >= 0x10000u && ped < 0x7F000000u) ? MEM32(ped + 0x80u) : 0;
        uint32_t h = 0;
        if (spr >= 0x10000u && spr < 0x7F000000u && MEM32(spr + 8u) == ped) {
            h = MEM16(spr) % 1440u;
        } else {
            uint32_t car = MEM32(pl + 0x16Cu);
            uint32_t cspr = (car >= 0x10000u && car < 0x7F000000u) ? MEM32(car + 0x50u) : 0;
            if (cspr < 0x10000u || cspr >= 0x7F000000u) return 0;
            h = MEM16(cspr) % 1440u;
        }
        *angle_rad = (float)h * (6.28318530718f / 1440.0f);
        return 1;
    }
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    uint32_t st = MEM32(rec + 0xA4u), id = MEM32(rec + 0xA8u) & 0xFFFFu;
    uint32_t h = 0;
    if (st == 2) h = MEM16(0x7284E0u + id * 256u + 0xA8u) & 0x3FFu;
    else h = MEM16(0x4BE248u + id * 688u + 0x268u) & 0x3FFu;
    *angle_rad = (float)h * (6.28318530718f / 1024.0f);
    return 1;
}

/* The picture for the city in play (BGRA, MAPPX square; NULL if none yet):
 * `*id` changes when it does. */
const uint8_t *joyride_map_picture(int *size, int *id) {
    static char loaded[64];
    static int serial;
    static uint8_t *pic;
    char key[64];
    if (!city(key, sizeof key)) return NULL;
    if (strcmp(key, loaded)) {
        char path[4200];
        snprintf(path, sizeof path, "%s/%s.bmp", g_dir, key);
        uint8_t *p = read_bmp(path);
        if (!p) return NULL;                               /* still building */
        free(pic);
        pic = p, serial++;
        snprintf(loaded, sizeof loaded, "%s", key);
    }
    *size = MAPPX, *id = serial;
    return pic;
}

static int pos_ped(uint32_t id, float *x, float *y) {
    uint32_t p = 0x7284E0u + (id & 0xFFFF) * 256u;
    *x = (float)(int32_t)MEM32(p + 0x90) / 65536.0f, *y = (float)(int32_t)MEM32(p + 0x94) / 65536.0f;
    return 1;
}
/* cars: 688 bytes at 0x4BE248; the four corners' x at +0x38..+0x44 and
 * the centre's at +0x48, the corners' y at +0x4C..+0x58 and the centre's
 * at +0x5C (16.16, pixels) */
static int pos_car(uint32_t id, float *x, float *y) {
    uint32_t c = 0x4BE248u + (id & 0xFFFF) * 688u;
    *x = (float)(int32_t)MEM32(c + 0x48) / 65536.0f, *y = (float)(int32_t)MEM32(c + 0x5C) / 65536.0f;
    return 1;
}

/* Dots, in map units (0..1 across the city): the player's, then up to
 * `max` objectives. Returns how many objectives. */
static int gta2_dots(float player[2], float obj[][2], int max) {
    uint32_t pl = joyride_gta2_player(), cam = MEM32(0x5E3CC4u), x = 0, y = 0;
    uint32_t ped = pl >= 0x10000u ? MEM32(pl + 0x168) : 0, spr = ped >= 0x10000u ? MEM32(ped + 0x80) : 0;
    if (spr >= 0x10000u && MEM32(spr + 8) == ped) x = MEM32(spr + 0x14), y = MEM32(spr + 0x18);     /* on foot */
    else if (cam) x = MEM32(cam + 0x98), y = MEM32(cam + 0x9C);                                    /* in a car */
    player[0] = (float)(int32_t)x / 16384.0f / 256.0f, player[1] = (float)(int32_t)y / 16384.0f / 256.0f;
    uint32_t hud = MEM32(0x672F40u);
    int n = 0;
    for (int i = 0; hud >= 0x10000u && i < 17 && n < max; i++) {
        uint32_t a = hud + 0x1F18u + (uint32_t)i * 0x7Cu;
        int32_t ax = (int32_t)MEM32(a + 0x44), ay = (int32_t)MEM32(a + 0x48);
        if (!(joyride_gta2_arrows_shown() & (1u << i)) || (!ax && !ay)) continue;   /* the ones on screen (gta2.c) */
        obj[n][0] = (float)ax / 16384.0f / 256.0f, obj[n][1] = (float)ay / 16384.0f / 256.0f, n++;
    }
    return n;
}

int joyride_map_dots(float player[2], float obj[][2], int max) {
    if (joyride_game == 2) return gta2_dots(player, obj, max);
    uint32_t rec = 0x74F160u + MEM32(0x74F83C) * 444u;
    float x = 0, y = 0;
    uint32_t st = MEM32(rec + 0xA4), id = MEM32(rec + 0xA8);
    if (st == 2) pos_ped(id, &x, &y);
    else pos_car(id, &x, &y);
    player[0] = x / 16384.0f, player[1] = y / 16384.0f;
    int n = 0;
    if (MEM32(0x784234) && n < max) {
        uint32_t kind = MEM32(0x784744), oid = MEM16(0x784748);
        int ok = 1;
        if (kind == 0) ok = pos_car(oid, &x, &y);
        else if (kind == 3) ok = pos_ped(oid, &x, &y);
        else if (kind == 1) {
            x = (float)(int32_t)MEM32(0x78474C) / 65536.0f;
            y = (float)(int32_t)MEM32(0x784750) / 65536.0f;
            joyride_savegame_resolve_idle_phone(&x, &y);
        }
        else ok = 0;
        if (ok) obj[n][0] = x / 16384.0f, obj[n][1] = y / 16384.0f, n++;
    }
    if (MEM32(0x78472C) && n < max) {
        obj[n][0] = (float)(int32_t)MEM32(0x785110) / 65536.0f / 16384.0f;
        obj[n][1] = (float)(int32_t)MEM32(0x785114) / 65536.0f / 16384.0f;
        n++;
    }
    return n;
}

/* ---- live city block-column metadata (roof occlusion, wall raycast,
 *      drivable road grid, districts, shops & real-time A* GPS) ------------- */

#define MAX_DISTRICTS 48
#define MAX_SHOPS     64
#define MAX_GPS_PTS   32

static char g_geom_city[64];
static uint8_t g_col_lidmask[256][256];   /* GTA1: bit L (0=top..5=bot) has opaque lid; GTA2: bit z (0..7) */
static uint8_t g_col_wallmask[256][256];  /* bit L/z is a solid wall/building block */
static uint8_t g_road[256][256];          /* 0 impassable, 1 pavement/connector, 2 primary drivable road (2D summary) */
static uint8_t g_road_z[256][256];        /* GTA1 top-down level L (0..5) of road; GTA2 block z */
/* Task 7: 3D elevation-aware road graph indexed by (Z, Y, X) */
static uint8_t g_road3d[8][256][256];     /* 0 impassable, 1 pavement/connector, 2 primary road */
static uint8_t g_slope_dir[8][256][256];  /* 0 flat, 1=N(-Y) high, 2=S(+Y) high, 3=W(-X) high, 4=E(+X) high */
static uint8_t g_slope_top[8][256][256];  /* 1 if slope block is the high k==0 end transitioning to adjacent Z */
static uint8_t g_face_wall[8][256][256];  /* bit 0=N(-Y), 1=E(+X), 2=S(+Y), 3=W(-X) blocking wall/railing face */
static uint8_t g_edge_mask[8][256][256];  /* bit d (0=N,1=E,2=S,3=W) set if valid drivable 3D edge */
static uint8_t g_edge_dz[8][256][256][4]; /* destination Z level (0..7) for valid edge d */
static joyride_district_t g_districts[MAX_DISTRICTS];
static int g_ndistricts;
static joyride_shop_t g_shops[MAX_SHOPS];
static int g_nshops;
static int32_t g_shops_section = -999;
static int g_geom_ready;

static void save_shop_discovery(void) {
    if (!g_dir[0] || !g_geom_city[0] || g_nshops <= 0) return;
    char path[4200];
    snprintf(path, sizeof path, "%s/%s.shops", g_dir, g_geom_city);
    uint64_t mask = 0;
    for (int i = 0; i < g_nshops && i < 64; i++)
        if (g_shops[i].discovered) mask |= (1ull << i);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%llx\n", (unsigned long long)mask); fclose(f); }
}

static void load_shop_discovery(void) {
    if (!g_dir[0] || !g_geom_city[0] || g_nshops <= 0) return;
    char path[4200];
    snprintf(path, sizeof path, "%s/%s.shops", g_dir, g_geom_city);
    FILE *f = fopen(path, "r");
    if (!f) return;
    unsigned long long mask = 0;
    if (fscanf(f, "%llx", &mask) == 1) {
        for (int i = 0; i < g_nshops && i < 64; i++)
            if (mask & (1ull << i)) g_shops[i].discovered = 1;
    }
    fclose(f);
}

static void load_shops_for_section(void) {
    if (joyride_game == 2) { g_nshops = 0; return; }
    int32_t sec = (int32_t)MEM32(0x6B3E28u);
    if (sec <= 0 || sec == g_shops_section) return;
    g_shops_section = sec;
    g_nshops = 0;
    size_t n = 0;
    uint8_t *ini = game_file("mission.ini", &n);
    if (!ini || n < 16) { free(ini); return; }
    char *txt = malloc(n + 1);
    if (!txt) { free(ini); return; }
    memcpy(txt, ini, n);
    txt[n] = 0;
    free(ini);

    int in_sec = 0;
    for (char *line = strtok(txt, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            int s = 0;
            if (sscanf(p, "[%d]", &s) == 1) in_sec = (s == sec);
            continue;
        }
        if (!in_sec) continue;
        int id0, id1, ox, oy, oz;
        char kw[32] = "";
        if (sscanf(p, "%d %d (%d,%d,%d) %31s", &id0, &id1, &ox, &oy, &oz, kw) == 6) {
            int kind = -1;
            if (!strcasecmp(kw, "SPRAY")) kind = 0;
            else if (!strcasecmp(kw, "BOMBSHOP")) kind = 1;
            else if (!strcasecmp(kw, "CRANE")) kind = 2;
            if (kind < 0 || g_nshops >= MAX_SHOPS) continue;
            float u, v;
            if (ox >= 256 || oy >= 256) {
                u = (float)ox / 16384.0f;
                v = (float)oy / 16384.0f;
            } else {
                u = ((float)ox + 0.5f) / 256.0f;
                v = ((float)oy + 0.5f) / 256.0f;
            }
            if (u <= 0.0f || u >= 1.0f || v <= 0.0f || v >= 1.0f) continue;
            int dup = 0;
            for (int i = 0; i < g_nshops; i++) {
                if (g_shops[i].kind == kind && hypotf(g_shops[i].u - u, g_shops[i].v - v) < 3.5f / 256.0f) {
                    dup = 1; break;
                }
            }
            if (!dup) g_shops[g_nshops++] = (joyride_shop_t){ u, v, kind, 0 };
        }
    }
    free(txt);
    load_shop_discovery();
}

static int sdir_to_cardinal(int sdir) {
    /* Map GTA1/GTA2 slope direction (1=N, 2=S, 3=W, 4=E) to A* cardinal index (0=N, 1=E, 2=S, 3=W) */
    switch (sdir) {
    case 1: return 0; /* N (-Y) */
    case 2: return 2; /* S (+Y) */
    case 3: return 3; /* W (-X) */
    case 4: return 1; /* E (+X) */
    default: return -1;
    }
}

static void build_road3d_edges(int is_gta2) {
    static const int kdx[4] = { 0, 1, 0, -1 };
    static const int kdy[4] = { -1, 0, 1, 0 };
    static const int kopp[4] = { 2, 3, 0, 1 };
    int max_z = is_gta2 ? 8 : 6;
    int up_dz = is_gta2 ? +1 : -1; /* GTA1: smaller L is higher; GTA2: larger z is higher */

    memset(g_edge_mask, 0, sizeof g_edge_mask);
    memset(g_edge_dz, 0, sizeof g_edge_dz);

    for (int z = 0; z < max_z; z++) {
        for (int y = 0; y < 256; y++) {
            for (int x = 0; x < 256; x++) {
                if (g_road3d[z][y][x] == 0) continue;
                int sd = g_slope_dir[z][y][x];
                int stop = g_slope_top[z][y][x];
                int high_d = sdir_to_cardinal(sd);
                int low_d  = (high_d >= 0) ? kopp[high_d] : -1;
                uint8_t fw = g_face_wall[z][y][x];

                for (int d = 0; d < 4; d++) {
                    int nx = x + kdx[d], ny = y + kdy[d];
                    if (nx < 0 || nx > 255 || ny < 0 || ny > 255) continue;

                    /* Case 1: High end (k==0) of a ramp transitions to upper deck (z + up_dz) */
                    if (stop && d == high_d) {
                        int uz = z + up_dz;
                        if (uz >= 0 && uz < max_z && g_road3d[uz][ny][nx] > 0) {
                            if (!(g_face_wall[uz][ny][nx] & (1u << kopp[d]))) {
                                g_edge_mask[z][y][x] |= (uint8_t)(1u << d);
                                g_edge_dz[z][y][x][d] = (uint8_t)uz;
                                /* Bidirectional return edge descending from upper deck onto ramp */
                                g_edge_mask[uz][ny][nx] |= (uint8_t)(1u << kopp[d]);
                                g_edge_dz[uz][ny][nx][kopp[d]] = (uint8_t)z;
                            }
                        }
                        continue;
                    }

                    /* Case 2: Same-level connection on deck z (must clear walls/railings and ramp sides) */
                    if (g_road3d[z][ny][nx] == 0) continue;
                    if ((fw & (1u << d)) || (g_face_wall[z][ny][nx] & (1u << kopp[d]))) continue;

                    int nsd = g_slope_dir[z][ny][nx];
                    int nstop = g_slope_top[z][ny][nx];
                    if (sd != 0) {
                        if (d != high_d && d != low_d) {
                            /* Sideways step off a ramp: only allowed onto parallel lane of same ramp */
                            if (nsd != sd) continue;
                        } else if (d == high_d) {
                            /* Mid-ramp climbing step: must stay on matching ramp */
                            if (nsd != sd) continue;
                        }
                    }
                    if (nsd != 0) {
                        int nhigh = sdir_to_cardinal(nsd);
                        int nlow  = kopp[nhigh];
                        int enter_face = kopp[d];
                        if (enter_face != nhigh && enter_face != nlow) {
                            /* Sideways entry into a ramp embankment: only allowed from parallel ramp lane */
                            if (sd != nsd) continue;
                        }
                        if (nstop && enter_face == nhigh) {
                            /* Do not tunnel through the vertical back wall under a ramp's high lip */
                            continue;
                        }
                    }

                    g_edge_mask[z][y][x] |= (uint8_t)(1u << d);
                    g_edge_dz[z][y][x][d] = (uint8_t)z;
                }
            }
        }
    }
}

static void ensure_city_geom(void) {
    char raw_name[64] = { 0 }, key[64] = { 0 };
    uint32_t at = joyride_game == 2 ? 0x5EC070u : 0x6B3E88u;
    for (int i = 0; i < 63; i++) {
        raw_name[i] = (char)MEM8(at + (uint32_t)i);
        if (!raw_name[i]) break;
    }
    if (!raw_name[0]) return;
    const char *base_name = raw_name;
    if (joyride_game == 2)
        for (const char *q = raw_name; *q; q++) if (*q == '\\' || *q == '/') base_name = q + 1;
    city_key(base_name, key, sizeof key);
    if (!key[0]) return;
    if (g_geom_ready && !strcmp(key, g_geom_city)) {
        load_shops_for_section();
        return;
    }

    memset(g_col_lidmask, 0, sizeof g_col_lidmask);
    memset(g_col_wallmask, 0, sizeof g_col_wallmask);
    memset(g_road, 0, sizeof g_road);
    memset(g_road_z, 4, sizeof g_road_z);
    memset(g_road3d, 0, sizeof g_road3d);
    memset(g_slope_dir, 0, sizeof g_slope_dir);
    memset(g_slope_top, 0, sizeof g_slope_top);
    memset(g_face_wall, 0, sizeof g_face_wall);
    g_ndistricts = 0;
    g_nshops = 0;
    g_shops_section = -999;
    snprintf(g_geom_city, sizeof g_geom_city, "%s", key);
    g_geom_ready = 1;

    if (joyride_game == 2) {
        size_t gn = 0;
        uint8_t *gmp = data_file(base_name, &gn);
        uint32_t dsz = 0;
        const uint8_t *dm = gmp && gn > 6 && !memcmp(gmp, "GBMP", 4) ? chunk(gmp, gn, "DMAP", &dsz) : NULL;
        if (dm && dsz >= 262148 + 4) {
            uint32_t cw = u32(dm + 262144);
            if ((size_t)cw * 4 + 262148 + 4 <= dsz) {
                const uint8_t *cols = dm + 262148;
                uint32_t nb = u32(cols + (size_t)cw * 4);
                const uint8_t *blks = cols + (size_t)cw * 4 + 4;
                if ((size_t)(blks - dm) + (size_t)nb * 12 <= dsz) {
                    for (int cy = 0; cy < 256; cy++)
                        for (int cx = 0; cx < 256; cx++) {
                            uint32_t o = u32(dm + 4 * (cy * 256 + cx));
                            if (o >= cw) continue;
                            uint32_t w0 = u32(cols + 4 * (size_t)o);
                            int height = w0 & 0xFF, off = (w0 >> 8) & 0xFF;
                            uint8_t lm = 0, wm = 0, rd = 0, rz = 2;
                            for (int z = off; z < height && z < 8; z++) {
                                if (o + 1 + (uint32_t)(z - off) >= cw) continue;
                                uint32_t bi = u32(cols + 4 * (size_t)(o + 1 + (uint32_t)(z - off)));
                                if (bi >= nb) continue;
                                const uint8_t *b = blks + (size_t)bi * 12;
                                uint16_t lid = u16(b + 8);
                                if ((lid & 0x3FFu) && !(lid & 0x1000u)) lm |= (uint8_t)(1u << z);
                                int slope = (b[11] >> 2) & 0x3F;
                                int wl = (u16(b + 0) & 0x3FFu) != 0;
                                int wr = (u16(b + 2) & 0x3FFu) != 0;
                                int wt = (u16(b + 4) & 0x3FFu) != 0;
                                int wb = (u16(b + 6) & 0x3FFu) != 0;
                                int wall_any = wl || wr || wt || wb;
                                int sdir = 0, stop = 0;
                                if (slope >= 1 && slope <= 8) {
                                    sdir = (slope - 1) / 2 + 1;
                                    stop = ((slope & 1) == 0);
                                } else if (slope >= 9 && slope <= 40) {
                                    sdir = (slope - 9) / 8 + 1;
                                    stop = (((slope - 9) & 7) == 7);
                                } else if (slope >= 41 && slope <= 44) {
                                    sdir = slope - 40;
                                    stop = 1;
                                }
                                uint8_t fw = 0;
                                if (!sdir) {
                                    if (wt) fw |= 1u << 0;
                                    if (wr) fw |= 1u << 1;
                                    if (wb) fw |= 1u << 2;
                                    if (wl) fw |= 1u << 3;
                                }
                                g_face_wall[z][cy][cx] = fw;
                                if (b[10] & 0xFu) {
                                    rd = 2; rz = (uint8_t)z;
                                    g_road3d[z][cy][cx] = 2;
                                    g_slope_dir[z][cy][cx] = (uint8_t)sdir;
                                    g_slope_top[z][cy][cx] = (uint8_t)stop;
                                } else if (sdir && (lid & 0x3FFu)) {
                                    g_road3d[z][cy][cx] = 2;
                                    g_slope_dir[z][cy][cx] = (uint8_t)sdir;
                                    g_slope_top[z][cy][cx] = (uint8_t)stop;
                                    if (!rd) { rd = 2; rz = (uint8_t)z; }
                                } else if (wall_any && !slope) {
                                    wm |= (uint8_t)(1u << z);
                                } else if ((lid & 0x3FFu) && z <= 5 && !wall_any) {
                                    g_road3d[z][cy][cx] = 1;
                                    if (!rd && z <= 3) { rd = 1; rz = (uint8_t)z; }
                                }
                            }
                            g_col_lidmask[cy][cx] = lm;
                            g_col_wallmask[cy][cx] = wm;
                            g_road[cy][cx] = rd;
                            g_road_z[cy][cx] = rz;
                        }
                }
            }
        }
        free(gmp);
        build_road3d_edges(1);
        return;
    }

    size_t cn = 0;
    uint8_t *cmp = game_file(raw_name, &cn);
    if (!cmp || cn < 28 + 262144) { free(cmp); return; }
    uint32_t col_size = u32(cmp + 16), blk_size = u32(cmp + 20), nav_size = u32(cmp + 24);
    const uint8_t *base = cmp + 28, *cols = base + 262144, *blks = cols + col_size;
    int have_slope_tbl = (MEM8(0x4B0C88u + 3u) >= 1u && MEM8(0x4B0C88u + 3u) <= 4u);
    if ((size_t)(blks - cmp) + blk_size <= cn) {
        for (int cy = 0; cy < 256; cy++)
            for (int cx = 0; cx < 256; cx++) {
                uint32_t off = u32(base + 4 * (cy * 256 + cx));
                if (off + 2 > col_size) continue;
                const uint8_t *c = cols + off;
                int empty = u16(c), n = 6 - empty;
                uint8_t lm = 0, wm = 0, fm = 0, rd = 0, rz = 4;
                struct { int L, btype, arr, sides, lid, sdir, stop; uint8_t fw; } cb[6];
                int nb = 0;
                for (int k = 0; k < n && k < 6; k++) {
                    if ((size_t)(c + 2 + 2 * k + 2 - cols) > col_size) break;
                    uint32_t bi = u16(c + 2 + 2 * k);
                    if ((size_t)bi * 8 + 8 > blk_size) continue;
                    const uint8_t *b = blks + bi * 8;
                    int L = empty + k; /* 0 = roof top, 5 = bottom (matches 0x00438AE0..0x00438AF6) */
                    if (L < 0 || L > 5) continue;
                    uint16_t tm = u16(b);
                    int btype = (tm >> 4) & 7;
                    int arr = tm & 0xF;
                    int sid = (tm >> 8) & 0x3F;
                    int sdir = 0, stop = 0;
                    if (sid >= 1 && sid <= 52 && have_slope_tbl) {
                        int d0 = (int)(int8_t)MEM8(0x4B0C88u + (uint32_t)sid * 3u);
                        int n0 = (int)(int8_t)MEM8(0x4B0C89u + (uint32_t)sid * 3u);
                        int k0 = (int)(int8_t)MEM8(0x4B0C8Au + (uint32_t)sid * 3u);
                        if (d0 >= 1 && d0 <= 4 && n0 > 0) {
                            sdir = d0;
                            stop = (k0 == 0);
                        }
                    }
                    uint8_t fw = 0;
                    if (b[5] && sdir != 2) fw |= 1u << 0; /* N (-Y) */
                    if (b[4] && sdir != 3) fw |= 1u << 1; /* E (+X) */
                    if (b[6] && sdir != 1) fw |= 1u << 2; /* S (+Y) */
                    if (b[3] && sdir != 4) fw |= 1u << 3; /* W (-X) */
                    g_face_wall[L][cy][cx] = fw;

                    int sides = (b[3] || b[4] || b[5] || b[6]);
                    if (b[7] != 0) lm |= (uint8_t)(1u << L);
                    if (btype == 5 || (sides && !sdir)) wm |= (uint8_t)(1u << L);
                    if (btype == 4 || btype == 1) fm |= (uint8_t)(1u << L);
                    cb[nb].L = L; cb[nb].btype = btype; cb[nb].arr = arr;
                    cb[nb].sides = sides; cb[nb].lid = b[7];
                    cb[nb].sdir = sdir; cb[nb].stop = stop; cb[nb].fw = fw;
                    nb++;
                }
                for (int j = 0; j < nb; j++) {
                    int L = cb[j].L, btype = cb[j].btype;
                    if ((btype == 2 || cb[j].arr != 0) && btype != 1 && btype != 4 && btype != 5) {
                        /* Populate 3D road deck directly at driving air level L (preserves stacked overpasses/underpasses!) */
                        g_road3d[L][cy][cx] = 2;
                        g_slope_dir[L][cy][cx] = (uint8_t)cb[j].sdir;
                        g_slope_top[L][cy][cx] = (uint8_t)cb[j].stop;
                        rd = 2;
                        rz = (uint8_t)(L < 5 ? L + 1 : 5);
                    } else if (btype == 3 && !(fm & (1u << L)) && (!cb[j].sides || cb[j].sdir)) {
                        if (g_road3d[L][cy][cx] < 1) {
                            g_road3d[L][cy][cx] = 1;
                            g_slope_dir[L][cy][cx] = (uint8_t)cb[j].sdir;
                            g_slope_top[L][cy][cx] = (uint8_t)cb[j].stop;
                        }
                        if (!rd && !cb[j].sides && !(wm & (1u << L))) {
                            rd = 1;
                            rz = (uint8_t)(L < 5 ? L + 1 : 5);
                        }
                    } else if (btype == 0 && cb[j].lid != 0 && L >= 3 && L == empty) {
                        int al = L > 0 ? L - 1 : 0;
                        if (g_road3d[al][cy][cx] < 1 && !(wm & (1u << al)) && !(fm & (1u << al)))
                            g_road3d[al][cy][cx] = 1;
                        if (!rd) {
                            rd = 1;
                            rz = (uint8_t)L;
                        }
                    }
                }
                g_col_lidmask[cy][cx] = lm;
                g_col_wallmask[cy][cx] = wm;
                g_road[cy][cx] = rd;
                g_road_z[cy][cx] = rz;
            }
    }
    build_road3d_edges(0);
    /* Parse 35-byte .CMP nav district records at end of file */
    if (nav_size >= 35u && nav_size <= cn) {
        const uint8_t *nav = cmp + (cn - nav_size);
        uint32_t cnt = nav_size / 35u;
        for (uint32_t i = 0; i < cnt && g_ndistricts < MAX_DISTRICTS; i++) {
            const uint8_t *r = nav + i * 35u;
            int dx = r[0], dy = r[1], dw = r[2], dh = r[3];
            if (dw <= 2 || dh <= 2 || (dw >= 220 && dh >= 220)) continue;
            char nm[32];
            size_t j = 0;
            for (; j < 30 && r[5 + j]; j++) nm[j] = (char)r[5 + j];
            while (j > 0 && nm[j - 1] == ' ') j--;
            nm[j] = 0;
            if (j < 2) continue;
            joyride_district_t *d = &g_districts[g_ndistricts++];
            d->u = ((float)dx + (float)dw * 0.5f) / 256.0f;
            d->v = ((float)dy + (float)dh * 0.5f) / 256.0f;
            d->uw = (float)dw / 256.0f;
            d->vh = (float)dh / 256.0f;
            snprintf(d->name, sizeof d->name, "%s", nm);
        }
    }
    free(cmp);
    load_shops_for_section();
}

int joyride_map_districts(const joyride_district_t **out) {
    ensure_city_geom();
    if (out) *out = g_districts;
    return g_ndistricts;
}

int joyride_map_shops(const joyride_shop_t **out) {
    ensure_city_geom();
    if (out) *out = g_shops;
    return g_nshops;
}

void joyride_map_reveal_all_shops(void) {
    ensure_city_geom();
    for (int i = 0; i < g_nshops; i++) g_shops[i].discovered = 1;
    save_shop_discovery();
    joyride_toast("All %d city shops revealed on map", g_nshops);
}

int joyride_map_nearest_shop(int kind, float *u_out, float *v_out, float *dist_m_out) {
    ensure_city_geom();
    float pl[2] = { 0.5f, 0.5f }, obj[1][2];
    joyride_map_dots(pl, obj, 1);
    float best = 1e9f;
    int bi = -1;
    for (int i = 0; i < g_nshops; i++) {
        if (g_shops[i].kind != kind) continue;
        float d = hypotf(g_shops[i].u - pl[0], g_shops[i].v - pl[1]);
        if (d < best) best = d, bi = i;
    }
    if (bi < 0) return 0;
    g_shops[bi].discovered = 1;
    save_shop_discovery();
    if (u_out) *u_out = g_shops[bi].u;
    if (v_out) *v_out = g_shops[bi].v;
    if (dist_m_out) *dist_m_out = best * 256.0f * 5.0f;
    return 1;
}

int joyride_map_nearest_safe_curb(int bx, int by, int *wx_out, int *wy_out, int *wz_out) {
    ensure_city_geom();
    if (bx < 1) bx = 1; if (bx > 254) bx = 254;
    if (by < 1) by = 1; if (by > 254) by = 254;
    /* Prefer an open, connected drivable street curb (never a fenced park/alley pocket) */
    static const struct { int want_rd, rmin, rmax; } k_tiers[4] = {
        { 2, 1,  5 },  /* Tier 1: nearby open drivable street curb */
        { 1, 1,  6 },  /* Tier 2: nearby unobstructed open plaza/sidewalk */
        { 2, 6, 16 },  /* Tier 3: nearest street outside large compounds */
        { 1, 7, 16 },  /* Tier 4: extended open ground fallback */
    };
    static const int kdx[4] = { 0, 1, 0, -1 };
    static const int kdy[4] = { -1, 0, 1, 0 };
    for (int t = 0; t < 4; t++) {
        int want_rd = k_tiers[t].want_rd;
        int best_x = -1, best_y = -1, best_score = 0x3FFFFFFF;
        for (int rad = k_tiers[t].rmin; rad <= k_tiers[t].rmax; rad++) {
            for (int dy = -rad; dy <= rad; dy++) {
                for (int dx = -rad; dx <= rad; dx++) {
                    if (abs(dx) != rad && abs(dy) != rad) continue;
                    int nx = bx + dx, ny = by + dy;
                    if (nx < 1 || nx > 254 || ny < 1 || ny > 254) continue;
                    if (g_road[ny][nx] < want_rd) continue;
                    int rz = g_road_z[ny][nx];
                    int stand_L = joyride_game == 2 ? rz : (rz > 0 ? rz - 1 : 0);
                    if (stand_L >= 0 && stand_L < 8 && (g_col_wallmask[ny][nx] & (1u << stand_L))) continue;
                    int open_nb = 0, road2_nb = 0;
                    for (int d = 0; d < 4; d++) {
                        int mx = nx + kdx[d], my = ny + kdy[d];
                        int rnb = g_road[my][mx];
                        int nb_rz = g_road_z[my][mx];
                        int nb_L = joyride_game == 2 ? nb_rz : (nb_rz > 0 ? nb_rz - 1 : 0);
                        if (rnb >= 1 && !(nb_L >= 0 && nb_L < 8 && (g_col_wallmask[my][mx] & (1u << nb_L)))) {
                            open_nb++;
                            if (rnb == 2) road2_nb++;
                        }
                    }
                    if (open_nb < 2 || (want_rd == 2 && road2_nb < 1)) continue;
                    int score = (dx * dx + dy * dy) * 10 - road2_nb * 2 - open_nb;
                    if (score < best_score) {
                        best_score = score;
                        best_x = nx;
                        best_y = ny;
                    }
                }
            }
            if (best_x >= 0) {
                int L = g_road_z[best_y][best_x];
                if (wx_out) *wx_out = best_x * 64 + 32;
                if (wy_out) *wy_out = best_y * 64 + 32;
                if (wz_out) *wz_out = joyride_game == 2 ? L : (L >= 1 ? L * 64 - 1 : 63);
                return 1;
            }
        }
    }
    if (wx_out) *wx_out = bx * 64 + 32;
    if (wy_out) *wy_out = by * 64 + 32;
    if (wz_out) *wz_out = joyride_game == 2 ? 2 : 255;
    return 1;
}

/* ---- Real-time A* road GPS routing & custom map waypoint ----------------- */

static float g_wp_u, g_wp_v;
static int g_wp_active;
static char g_wp_label[48];
static float g_route[MAX_GPS_PTS][2];
static int g_nroute;
static joyride_turn_t g_turns[4];
static int g_nturns;
static int g_gps_last_sx = -1, g_gps_last_sy = -1, g_gps_last_sz = -1;
static int g_gps_last_gx = -1, g_gps_last_gy = -1, g_gps_last_gz = -1;
static uint64_t g_gps_last_ms;
static int g_gps_dirty = 1;

void joyride_gps_set_waypoint(float u, float v, const char *label) {
    g_wp_u = clampf_map(u, 0.005f, 0.995f);
    g_wp_v = clampf_map(v, 0.005f, 0.995f);
    g_wp_active = 1;
    snprintf(g_wp_label, sizeof g_wp_label, "%s", (label && *label) ? label : "Custom Pin");
    g_gps_dirty = 1;
}

void joyride_gps_clear_waypoint(void) {
    g_wp_active = 0;
    g_wp_label[0] = 0;
    g_gps_dirty = 1;
}

void joyride_gps_toggle_at_cursor(void) {
    if (g_wp_active && hypotf(g_wp_u - g_map_cx, g_wp_v - g_map_cy) < 0.025f) {
        joyride_gps_clear_waypoint();
        joyride_toast("GPS waypoint cleared");
    } else {
        joyride_gps_set_waypoint(g_map_cx, g_map_cy, "Map Pin");
        joyride_toast("GPS route set to pin");
    }
}

int joyride_gps_waypoint(float *u_out, float *v_out, char *label_out, size_t cap) {
    if (!g_wp_active) return 0;
    if (u_out) *u_out = g_wp_u;
    if (v_out) *v_out = g_wp_v;
    if (label_out && cap > 0) snprintf(label_out, cap, "%s", g_wp_label);
    return 1;
}

int joyride_gps_route(float pts[][2], int max_pts) {
    int n = g_nroute < max_pts ? g_nroute : max_pts;
    for (int i = 0; i < n; i++) pts[i][0] = g_route[i][0], pts[i][1] = g_route[i][1];
    return n;
}

int joyride_gps_turns(joyride_turn_t *out, int max_turns) {
    int n = g_nturns < max_turns ? g_nturns : max_turns;
    for (int i = 0; i < n; i++) out[i] = g_turns[i];
    return n;
}

static int gta1_wz_to_deck_z(float wz) {
    /* GTA1 street wz=255 -> driving air level L=3, overpass wz=191 -> L=2, trench wz=319 -> L=4 */
    if (wz < 1.0f || wz > 448.0f) return 3;
    int z = ((int)wz - 1) >> 6;
    if (z < 0) z = 0;
    if (z > 5) z = 5;
    return z;
}

static int current_player_deck_z(void) {
    if (joyride_game == 2) {
        uint32_t pl = joyride_gta2_player();
        uint32_t ped = pl >= 0x10000u ? MEM32(pl + 0x168u) : 0u;
        uint32_t spr = ped >= 0x10000u ? MEM32(ped + 0x80u) : 0u;
        int z = 2;
        if (spr >= 0x10000u && MEM32(spr + 8u) == ped) z = (int32_t)MEM32(spr + 0x1Cu) >> 14;
        else {
            uint32_t car = ped >= 0x10000u ? MEM32(ped + 0x16Cu) : 0u;
            uint32_t cspr = car >= 0x10000u ? MEM32(car + 0x50u) : 0u;
            if (cspr >= 0x10000u) z = (int32_t)MEM32(cspr + 0x1Cu) >> 14;
        }
        return z < 0 ? 0 : z > 7 ? 7 : z;
    }
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    uint32_t st = MEM32(rec + 0xA4u), id = MEM32(rec + 0xA8u) & 0xFFFFu;
    float wz = 255.0f;
    if (st == 2u && id < 512u) {
        wz = (float)(int32_t)MEM32(0x7284E0u + id * 256u + 0x98u) / 65536.0f;
    } else if (id < 1024u) {
        uint32_t c = 0x4BE248u + id * 688u;
        wz = (float)(int32_t)MEM32(c + 0x258u) / 65536.0f;
        if (wz < 1.0f || wz > 448.0f) wz = (float)(int32_t)MEM32(c + 0x70u) / 65536.0f;
    }
    return gta1_wz_to_deck_z(wz);
}

static int current_target_deck_z(int gx, int gy, int is_custom_wp) {
    int def_z = (joyride_game == 2) ? 2 : 3;
    if (joyride_game == 1 && !is_custom_wp) {
        float wz = 0.0f;
        if (MEM32(0x784234u) != 0u) {
            uint32_t k = MEM32(0x784744u), oid = MEM16(0x784748u);
            if (k == 0u && oid < 1024u) {
                uint32_t c = 0x4BE248u + oid * 688u;
                wz = (float)(int32_t)MEM32(c + 0x258u) / 65536.0f;
                if (wz < 1.0f || wz > 448.0f) wz = (float)(int32_t)MEM32(c + 0x70u) / 65536.0f;
            } else if (k == 3u && oid < 512u) {
                wz = (float)(int32_t)MEM32(0x7284E0u + oid * 256u + 0x98u) / 65536.0f;
            } else if (k == 1u) {
                wz = (float)(int32_t)MEM32(0x784754u) / 65536.0f;
            }
        } else if (MEM32(0x78472Cu) != 0u) {
            wz = (float)(int32_t)MEM32(0x785118u) / 65536.0f;
        }
        if (wz >= 1.0f && wz <= 448.0f) return gta1_wz_to_deck_z(wz);
    }
    if (gx >= 0 && gx <= 255 && gy >= 0 && gy <= 255) {
        int max_z = joyride_game == 2 ? 8 : 6;
        int best_z = -1, best_sc = 9999;
        for (int z = 0; z < max_z; z++) {
            uint8_t r = g_road3d[z][gy][gx];
            if (!r) continue;
            int sc = (r == 2 ? 0 : 20) + abs(z - def_z) * 4;
            if (sc < best_sc) { best_sc = sc; best_z = z; }
        }
        if (best_z >= 0) return best_z;
    }
    return def_z;
}

static int snap_to_road_3d(int bx, int by, int pref_z, int *ox, int *oy, int *oz) {
    int max_z = joyride_game == 2 ? 8 : 6;
    if (bx < 0) bx = 0; if (bx > 255) bx = 255;
    if (by < 0) by = 0; if (by > 255) by = 255;
    if (pref_z < 0) pref_z = 0; if (pref_z >= max_z) pref_z = max_z - 1;

    if (g_road3d[pref_z][by][bx] == 2 && g_edge_mask[pref_z][by][bx] != 0) {
        *ox = bx; *oy = by; *oz = pref_z;
        return 1;
    }

    /* Pass 1: strictly match the actual deck elevation pref_z first (keeps overpasses & underpasses separate) */
    int best_sc = 0x3FFFFFFF, best_x = bx, best_y = by, best_z = pref_z;
    for (int rad = 0; rad <= 12; rad++) {
        for (int dy = -rad; dy <= rad; dy++) {
            for (int dx = -rad; dx <= rad; dx++) {
                if (rad > 0 && abs(dx) != rad && abs(dy) != rad) continue;
                int nx = bx + dx, ny = by + dy;
                if (nx < 0 || nx > 255 || ny < 0 || ny > 255) continue;
                /* Check pref_z with zero elevation penalty, and other decks only with strong Z penalty */
                for (int z = 0; z < max_z; z++) {
                    uint8_t r = g_road3d[z][ny][nx];
                    if (r == 0 || g_edge_mask[z][ny][nx] == 0) continue;
                    int dz = abs(z - pref_z);
                    if (rad <= 4 && dz > 0 && best_sc < 400) continue;
                    int sc = (dx * dx + dy * dy) * 8 + dz * 260 + (r == 2 ? 0 : 48);
                    if (sc < best_sc) {
                        best_sc = sc;
                        best_x = nx; best_y = ny; best_z = z;
                    }
                }
            }
        }
        if (best_sc < 120 && rad >= 2) break;
    }
    if (best_sc < 0x3FFFFFFF) {
        *ox = best_x; *oy = best_y; *oz = best_z;
        return 1;
    }
    *ox = bx; *oy = by; *oz = pref_z;
    return 0;
}

/* Generation-stamped 3D (8 x 256 x 256 = 524,288 nodes) A* workspace (zero memset per run) */
static uint32_t g_ast_seen[524288];
static uint32_t g_ast_closed[524288];
static uint32_t g_ast_g[524288];
static uint32_t g_ast_par[524288];
static uint8_t  g_ast_dir[524288];
static uint32_t g_ast_gen = 1;
typedef struct { uint32_t f; uint32_t idx; } heap_node_t;
static heap_node_t g_heap[65536];

static inline uint32_t ast_key(int x, int y, int z) {
    return ((uint32_t)z << 16) | ((uint32_t)y << 8) | (uint32_t)x;
}

static void run_astar(int sx, int sy, int sz, int gx, int gy, int gz,
                      float pl_u, float pl_v, float tgt_u, float tgt_v) {
    g_nroute = 0;
    g_nturns = 0;
    int rsx, rsy, rsz, rgx, rgy, rgz;
    if (!snap_to_road_3d(sx, sy, sz, &rsx, &rsy, &rsz) ||
        !snap_to_road_3d(gx, gy, gz, &rgx, &rgy, &rgz)) return;
    if (rsx == rgx && rsy == rgy && rsz == rgz) return;

    if (++g_ast_gen == 0u) {
        memset(g_ast_seen, 0, sizeof g_ast_seen);
        memset(g_ast_closed, 0, sizeof g_ast_closed);
        g_ast_gen = 1u;
    }
    uint32_t gen = g_ast_gen;
    uint32_t start = ast_key(rsx, rsy, rsz);
    uint32_t goal  = ast_key(rgx, rgy, rgz);

    int hsz = 0;
    g_ast_seen[start] = gen;
    g_ast_g[start] = 0;
    g_ast_par[start] = start;
    g_ast_dir[start] = 4;
    g_heap[hsz++] = (heap_node_t){
        (uint32_t)(10 * (abs(rgx - rsx) + abs(rgy - rsy)) + 20 * abs(rgz - rsz)), start
    };

    static const int kdx[4] = { 0, 1, 0, -1 };
    static const int kdy[4] = { -1, 0, 1, 0 };
    int found = 0, expanded = 0;
    uint32_t best_node = start;
    int best_h = abs(rgx - rsx) + abs(rgy - rsy) + 6 * abs(rgz - rsz);

    while (hsz > 0 && expanded < 36000) {
        heap_node_t top = g_heap[0];
        g_heap[0] = g_heap[--hsz];
        int i = 0;
        for (;;) {
            int l = 2 * i + 1, r = l + 1, sm = i;
            if (l < hsz && g_heap[l].f < g_heap[sm].f) sm = l;
            if (r < hsz && g_heap[r].f < g_heap[sm].f) sm = r;
            if (sm == i) break;
            heap_node_t tmp = g_heap[i]; g_heap[i] = g_heap[sm]; g_heap[sm] = tmp;
            i = sm;
        }
        uint32_t u = top.idx;
        if (g_ast_closed[u] == gen) continue;
        g_ast_closed[u] = gen;
        expanded++;
        if (u == goal) { found = 1; best_node = u; break; }
        int ux = (int)(u & 255u), uy = (int)((u >> 8) & 255u), uz = (int)((u >> 16) & 7u);
        int hu = abs(rgx - ux) + abs(rgy - uy) + 6 * abs(rgz - uz);
        if (hu < best_h) { best_h = hu; best_node = u; }
        uint32_t gu = g_ast_g[u];
        uint8_t pdir = g_ast_dir[u];
        uint8_t emask = g_edge_mask[uz][uy][ux];
        for (int d = 0; d < 4; d++) {
            if (!(emask & (1u << d))) continue;
            int nx = ux + kdx[d], ny = uy + kdy[d];
            int nz = (int)g_edge_dz[uz][uy][ux][d];
            uint8_t rd = g_road3d[nz][ny][nx];
            if (rd == 0) continue;
            uint32_t v = ast_key(nx, ny, nz);
            if (g_ast_closed[v] == gen) continue;
            uint32_t step = (rd == 2 ? 10u : 34u)
                          + ((pdir < 4 && pdir != (uint8_t)d) ? 3u : 0u)
                          + ((nz != uz) ? 2u : 0u);
            uint32_t ng = gu + step;
            if (g_ast_seen[v] != gen || ng < g_ast_g[v]) {
                g_ast_seen[v] = gen;
                g_ast_g[v] = ng;
                g_ast_par[v] = u;
                g_ast_dir[v] = (uint8_t)d;
                uint32_t f = ng + (uint32_t)(10 * (abs(rgx - nx) + abs(rgy - ny)) + 20 * abs(rgz - nz));
                if (hsz < 65535) {
                    int c = hsz++;
                    g_heap[c] = (heap_node_t){ f, v };
                    while (c > 0) {
                        int p = (c - 1) >> 1;
                        if (g_heap[p].f <= g_heap[c].f) break;
                        heap_node_t tmp = g_heap[p]; g_heap[p] = g_heap[c]; g_heap[c] = tmp;
                        c = p;
                    }
                }
            }
        }
    }
    uint32_t end_node = found ? goal : best_node;
    if (end_node == start) return;

    /* Backtrack raw 3D cell path (reversed) */
    static uint32_t raw[1024];
    int nraw = 0;
    uint32_t cur = end_node;
    while (nraw < 1024) {
        raw[nraw++] = cur;
        if (cur == start) break;
        cur = g_ast_par[cur];
    }
    if (nraw < 2) return;

    /* Extract corner vertices from start -> goal */
    static float corners[256][2];
    int ncorn = 0;
    corners[ncorn][0] = pl_u;
    corners[ncorn][1] = pl_v;
    ncorn++;
    int prev_dx = 0, prev_dy = 0;
    float accum_dist = 0.0f;
    for (int i = nraw - 2; i >= 0 && ncorn < 254; i--) {
        int px0 = (int)(raw[i + 1] & 255u), py0 = (int)((raw[i + 1] >> 8) & 255u), pz0 = (int)((raw[i + 1] >> 16) & 7u);
        int cx  = (int)(raw[i] & 255u),     cy  = (int)((raw[i] >> 8) & 255u);
        int dx = cx - px0, dy = cy - py0;
        accum_dist += 1.0f;
        if ((prev_dx || prev_dy) && (dx != prev_dx || dy != prev_dy)) {
            corners[ncorn][0] = ((float)px0 + 0.5f) / 256.0f;
            corners[ncorn][1] = ((float)py0 + 0.5f) / 256.0f;
            ncorn++;
            if (g_nturns < 3 && accum_dist >= 1.5f && accum_dist <= 26.0f) {
                float turn_wz = (joyride_game == 2)
                    ? (float)pz0
                    : ((float)((pz0 + 1) * 64 - 1) - (g_slope_dir[pz0][py0][px0] ? 24.0f : 0.0f));
                g_turns[g_nturns++] = (joyride_turn_t){
                    (float)px0 + 0.5f, (float)py0 + 0.5f,
                    (float)prev_dx, (float)prev_dy,
                    (float)dx, (float)dy, accum_dist, turn_wz
                };
            }
        }
        prev_dx = dx;
        prev_dy = dy;
    }
    corners[ncorn][0] = tgt_u;
    corners[ncorn][1] = tgt_v;
    ncorn++;

    /* Fit into MAX_GPS_PTS (32) keeping start, turns near player, and goal */
    if (ncorn <= MAX_GPS_PTS) {
        for (int i = 0; i < ncorn; i++) g_route[i][0] = corners[i][0], g_route[i][1] = corners[i][1];
        g_nroute = ncorn;
    } else {
        g_route[0][0] = corners[0][0], g_route[0][1] = corners[0][1];
        int out_n = 1;
        for (int i = 1; i < MAX_GPS_PTS - 1; i++) {
            int idx = (i * (ncorn - 1)) / (MAX_GPS_PTS - 1);
            g_route[out_n][0] = corners[idx][0], g_route[out_n][1] = corners[idx][1];
            out_n++;
        }
        g_route[out_n][0] = corners[ncorn - 1][0], g_route[out_n][1] = corners[ncorn - 1][1];
        g_nroute = out_n + 1;
    }
}

void joyride_gps_step(void) {
    ensure_city_geom();
    if (!g_geom_ready) return;
    float pl[2] = { 0.5f, 0.5f }, obj[4][2];
    int nobj = joyride_map_dots(pl, obj, 4);

    /* Auto-discover nearby shops (within 16 blocks) */
    int newly_found = 0;
    for (int i = 0; i < g_nshops; i++) {
        if (g_shops[i].discovered) continue;
        float dblk = hypotf(g_shops[i].u - pl[0], g_shops[i].v - pl[1]) * 256.0f;
        if (dblk < 16.0f) {
            g_shops[i].discovered = 1;
            newly_found = 1;
            static const char *const k_sn[3] = { "Pay 'n' Spray", "Bomb Shop", "Export Crane" };
            joyride_toast("Map updated: %s discovered!", k_sn[g_shops[i].kind % 3]);
        }
    }
    if (newly_found) save_shop_discovery();

    /* Auto-clear custom waypoint when player arrives within 4 blocks */
    if (g_wp_active && hypotf(g_wp_u - pl[0], g_wp_v - pl[1]) * 256.0f < 4.0f) {
        joyride_gps_clear_waypoint();
        joyride_toast("Arrived at GPS destination");
    }

    float tgt_u = 0.0f, tgt_v = 0.0f;
    int has_tgt = 0;
    if (g_wp_active) {
        tgt_u = g_wp_u, tgt_v = g_wp_v, has_tgt = 1;
    } else if (nobj > 0) {
        tgt_u = obj[0][0], tgt_v = obj[0][1], has_tgt = 1;
    }
    if (!has_tgt) {
        g_nroute = 0;
        g_nturns = 0;
        return;
    }
    int sx = (int)(pl[0] * 256.0f), sy = (int)(pl[1] * 256.0f);
    int gx = (int)(tgt_u * 256.0f), gy = (int)(tgt_v * 256.0f);
    int sz = current_player_deck_z();
    int gz = current_target_deck_z(gx, gy, g_wp_active);
    uint64_t now = SDL_GetTicks();
    if (!g_gps_dirty && now - g_gps_last_ms < 320u &&
        abs(sx - g_gps_last_sx) < 2 && abs(sy - g_gps_last_sy) < 2 && sz == g_gps_last_sz &&
        abs(gx - g_gps_last_gx) < 2 && abs(gy - g_gps_last_gy) < 2 && gz == g_gps_last_gz) {
        if (g_nroute > 0) { g_route[0][0] = pl[0]; g_route[0][1] = pl[1]; }
        return;
    }
    g_gps_dirty = 0;
    g_gps_last_ms = now;
    g_gps_last_sx = sx; g_gps_last_sy = sy; g_gps_last_sz = sz;
    g_gps_last_gx = gx; g_gps_last_gy = gy; g_gps_last_gz = gz;
    run_astar(sx, sy, sz, gx, gy, gz, pl[0], pl[1], tgt_u, tgt_v);
}

int joyride_map_has_roof_above(int bx, int by, int player_z_px) {
    ensure_city_geom();
    if (!g_geom_ready || bx < 0 || bx > 255 || by < 0 || by > 255) return 0;
    uint8_t lm = g_col_lidmask[by][bx];
    if (!lm) return 0;
    if (joyride_game == 2) {
        int pz = player_z_px; /* GTA2 passes integer block Z (0..7) */
        for (int z = pz + 1; z < 8; z++)
            if (lm & (1u << z)) return 1;
        return 0;
    }
    /* GTA1: street z ~= 255 -> floor L = 4; smaller L is higher. Any lid at L < pl occludes player. */
    int pl = (player_z_px + 12) / 64;
    if (pl < 1) pl = 1;
    if (pl > 5) pl = 5;
    for (int L = 0; L < pl; L++)
        if (lm & (1u << L)) return 1;
    return 0;
}

int joyride_map_is_solid_wall(int bx, int by, int z_px) {
    ensure_city_geom();
    if (!g_geom_ready || bx < 0 || bx > 255 || by < 0 || by > 255) return 1;
    uint8_t wm = g_col_wallmask[by][bx];
    if (joyride_game == 2) {
        int pz = z_px < 0 ? 0 : z_px > 7 ? 7 : z_px;
        return (wm & (1u << pz)) != 0;
    }
    int L = (z_px + 32) / 64;
    if (L < 0) L = 0;
    if (L > 5) L = 5;
    /* Check wall at player's standing level (one level above the road tile beneath their feet) */
    int wl = L > 0 ? L - 1 : 0;
    return (wm & (1u << wl)) != 0;
}
