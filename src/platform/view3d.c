/*
 * joyride - 3dSen-style 3D Third-Person Chase & First-Person perspective
 * renderer for GTA 1 / London 1969 / London 1961 (exploratory branch).
 *
 * Reuses 100% existing in-memory GTA 1 assets:
 *   - Live .CMP 3D city columns, blocks, animated tiles & slopes (0x5C1C1C,
 *     0x5C2C70, 0x5C0BFC, 0x4B0C88) with canonical 64x64 pages (0x78C110)
 *     and pre-shaded palettes (0x5BFBF8..0x5BFC04, 0x5C1C48).
 *   - Live active world sprites from all 6 level BSTs (0x774EC8[0..5]) and
 *     attached child sprites (+0x50), interpolated at 60+ FPS via smooth.c,
 *     extruded into 3dSen-style 3D voxel vehicles, 3D pixel-relief upright
 *     pedestrians, crates, bobbing pickups, projectiles, and 1st-person
 *     hood / voxel weapon viewmodels.
 *
 * Coordinate convention:
 *   wx, wy in [0, 16384): +X East, +Y South, -Y North (block = 64 units)
 *   z_up = 256.0f - z_guest: +Z Sky (street = 0, water = -64, max roof = +256)
 *   heading angle a in rad: fwd = (sin a, cos a), physical right = (-cos a, sin a)
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "joyride_hle.h"

_Static_assert(sizeof(joyride_v3d_vert_t) == 48, "joyride_v3d_vert_t must be 48 bytes");

#define V3D_ZNEAR       3.5f
#define V3D_ZFAR        3200.0f
#define V3D_CHUNK_SZ    8
#define V3D_CHUNKS_SIDE (256 / V3D_CHUNK_SZ) /* 32 */
#define V3D_CHUNK_COUNT (V3D_CHUNKS_SIDE * V3D_CHUNKS_SIDE)
#define V3D_VIEW_BLOCKS 44

static inline int valid_va(uint32_t va) {
    return va >= 0x10000u && va < 0x7F000000u;
}

static inline float wrap_pi(float a) {
    while (a >  (float)M_PI) a -= 6.28318530718f;
    while (a <= -(float)M_PI) a += 6.28318530718f;
    return a;
}

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

/* ---- public mode controls ------------------------------------------------ */

int joyride_view3d_active(void) {
    return joyride_game == 1 &&
           joyride_cfg.view3d > JOYRIDE_VIEW_CLASSIC &&
           joyride_hwrender &&
           joyride_screen_hwrender() &&
           MEM8(0x502F34u) != 0 &&
           MEM32(0x504CB8u) == 32u &&
           !joyride_movie_playing();
}

/* ---- camera state -------------------------------------------------------- */

static int      g_cam_inited;
static float    g_cam_yaw;              /* base horizontal camera yaw (GTA1 rad: 0=+Y South) */
static float    g_yaw_offset;           /* right-stick / free-look offset (rad) */
static float    g_pitch_offset;         /* vertical look pitch offset (rad) */
static float    g_cam_pos[3];           /* world camera position (wx, wy, z_up) */
static float    g_cam_fwd[3];
static float    g_cam_right[3];
static float    g_cam_up[3];
static float    g_mvp[16];
static int      g_mvp_valid;
static uint64_t g_last_look_ms;
static uint64_t g_last_cam_ms;
static int      g_last_view_mode = -1;
static float    g_prev_px, g_prev_py;
static int      g_prev_pvalid;
static float    g_walk_phase;
static float    g_recoil;

void joyride_view3d_cycle(void) {
    if (joyride_game != 1) return;
    joyride_cfg.view3d = (joyride_cfg.view3d + 1) % JOYRIDE_VIEW_COUNT;
    g_yaw_offset = 0.0f;
    g_pitch_offset = 0.0f;
    g_cam_inited = 0;
    joyride_config_save();
    joyride_toast("Camera: %s", joyride_view3d_label(joyride_cfg.view3d));
    joyride_screen_refresh();
}

void joyride_view3d_look(float dyaw_rad, float dpitch_rad, int reset_behind) {
    if (reset_behind) {
        g_yaw_offset = 0.0f;
        g_pitch_offset = 0.0f;
        return;
    }
    if (fabsf(dyaw_rad) > 1e-4f || fabsf(dpitch_rad) > 1e-4f) {
        g_last_look_ms = SDL_GetTicks();
        uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
        int on_foot = (MEM32(rec + 0xA4u) == 2u);
        if (on_foot) {
            g_cam_yaw = wrap_pi(g_cam_yaw + dyaw_rad);
            g_yaw_offset = 0.0f;
        } else {
            g_yaw_offset = wrap_pi(g_yaw_offset + dyaw_rad);
            if (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST)
                g_yaw_offset = clampf(g_yaw_offset, -1.92f, 1.92f); /* +/-110 deg glance in car */
        }
        float pmin = (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST) ? -0.72f : -0.45f;
        float pmax = (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST) ?  0.82f :  0.55f;
        g_pitch_offset = clampf(g_pitch_offset + dpitch_rad, pmin, pmax);
    }
}

int joyride_view3d_yaw(float *yaw_rad_out) {
    if (!yaw_rad_out || !g_cam_inited) return 0;
    *yaw_rad_out = wrap_pi(g_cam_yaw + g_yaw_offset);
    return 1;
}

int joyride_view3d_project(float wx, float wy, float wz_guest, int sw, int sh, float *sx_out, float *sy_out) {
    if (!g_mvp_valid || !sx_out || !sy_out || sw <= 0 || sh <= 0) return 0;
    float z = 256.0f - wz_guest;
    float w = g_mvp[3] * wx + g_mvp[7] * wy + g_mvp[11] * z + g_mvp[15];
    if (w < V3D_ZNEAR) return 0;
    float cx = g_mvp[0] * wx + g_mvp[4] * wy + g_mvp[8]  * z + g_mvp[12];
    float cy = g_mvp[1] * wx + g_mvp[5] * wy + g_mvp[9]  * z + g_mvp[13];
    float ndc_x = cx / w;
    float ndc_y = cy / w;
    *sx_out = (ndc_x * 0.5f + 0.5f) * (float)sw;
    *sy_out = (0.5f - ndc_y * 0.5f) * (float)sh;
    return 1;
}

/* ---- dynamic vertex buffers for one frame -------------------------------- */

typedef struct {
    joyride_v3d_vert_t *v;
    int n, cap;
} vbuf_t;

static vbuf_t g_opaque_vb, g_blend_vb;

static int vb_reserve(vbuf_t *b, int extra) {
    if (b->n + extra <= b->cap) return 1;
    int nc = b->cap ? b->cap * 2 : 32768;
    while (nc < b->n + extra) nc *= 2;
    joyride_v3d_vert_t *nv = realloc(b->v, (size_t)nc * sizeof *nv);
    if (!nv) return 0;
    b->v = nv, b->cap = nc;
    return 1;
}

static inline void vb_quad(vbuf_t *b, const joyride_v3d_vert_t q[4]) {
    if (!vb_reserve(b, 6)) return;
    b->v[b->n++] = q[0];
    b->v[b->n++] = q[1];
    b->v[b->n++] = q[2];
    b->v[b->n++] = q[0];
    b->v[b->n++] = q[2];
    b->v[b->n++] = q[3];
}

/* ---- guest .CMP map helpers ---------------------------------------------- */

static inline uint32_t cmp_block_at(int bx, int by, int L,
                                    uint32_t col_base, uint32_t col_data, uint32_t blk_base) {
    if (bx < 0 || bx > 255 || by < 0 || by > 255 || L < 0 || L > 5) return 0;
    uint32_t col_off = MEM32(col_base + ((uint32_t)(by << 8) + (uint32_t)bx) * 4u);
    uint32_t col_va = col_data + col_off;
    if (!valid_va(col_va)) return 0;
    int top_L = (int)(int16_t)MEM16(col_va);
    if (L < top_L || top_L < 0 || top_L > 5) return 0;
    int bi = (int)(int16_t)MEM16(col_va + (uint32_t)(L - top_L) * 2u + 2u);
    if (bi < 0) return 0;
    uint32_t blk = blk_base + (uint32_t)bi * 8u;
    return valid_va(blk) ? blk : 0;
}

static int cmp_is_solid_at_world(float wx, float wy, float z_up,
                                 uint32_t col_base, uint32_t col_data, uint32_t blk_base) {
    int bx = (int)floorf(wx / 64.0f);
    int by = (int)floorf(wy / 64.0f);
    float zg = 256.0f - z_up;
    int L = (int)floorf(zg / 64.0f);
    if (bx < 0 || bx > 255 || by < 0 || by > 255) return 1;
    if (L < 0) return 0;
    if (L > 5) return 1;
    uint32_t blk = cmp_block_at(bx, by, L, col_base, col_data, blk_base);
    if (!blk) return 0;
    uint16_t tm = MEM16(blk);
    if ((int8_t)(tm & 0xFFu) < 0) return 0;        /* flat/transparent fence/awning */
    int slope_id = (tm >> 8) & 0x3Fu;
    if (slope_id != 0) {
        int dir = (int8_t)MEM8(0x4B0C88u + (uint32_t)slope_id * 3u);
        int N   = (int8_t)MEM8(0x4B0C89u + (uint32_t)slope_id * 3u);
        int k   = (int8_t)MEM8(0x4B0C8Au + (uint32_t)slope_id * 3u);
        if (dir >= 1 && dir <= 4 && N > 0) {
            float fx = (wx - (float)bx * 64.0f) / 64.0f;
            float fy = (wy - (float)by * 64.0f) / 64.0f;
            float t = (dir == 1) ? fy : (dir == 2) ? (1.0f - fy) : (dir == 3) ? fx : (1.0f - fx);
            float zg_surf = (float)L * 64.0f + ((float)k + t) * (64.0f / (float)N);
            return zg > zg_surf + 2.0f;
        }
    }
    return (MEM8(blk + 3u) || MEM8(blk + 4u) || MEM8(blk + 5u) || MEM8(blk + 6u) || MEM8(blk + 7u));
}

/* ---- 8x8 chunk-cached 3D city geometry ----------------------------------- */

typedef struct {
    float x, y, z;
    float u, v;
    uint16_t tlo_x, tlo_y, thi_x, thi_y;
    uint32_t page_va, pal_va;
    uint32_t mode;
    float shade;
} chunk_vert_t;

typedef struct {
    chunk_vert_t *v;
    int n, cap;
    uint64_t hash;
    int valid;
} city_chunk_t;

static city_chunk_t g_chunks[V3D_CHUNK_COUNT];
static char g_chunk_city[64];
static uint32_t g_chunk_tile_base;
static uint32_t g_chunk_blk_base;

static void invalidate_all_chunks(void) {
    for (int i = 0; i < V3D_CHUNK_COUNT; i++) g_chunks[i].valid = 0;
}

static void chunk_push_tri(city_chunk_t *ch, const chunk_vert_t *a,
                           const chunk_vert_t *b, const chunk_vert_t *c) {
    if (ch->n + 3 > ch->cap) {
        int nc = ch->cap ? ch->cap * 2 : 1024;
        chunk_vert_t *nv = realloc(ch->v, (size_t)nc * sizeof *nv);
        if (!nv) return;
        ch->v = nv, ch->cap = nc;
    }
    ch->v[ch->n++] = *a;
    ch->v[ch->n++] = *b;
    ch->v[ch->n++] = *c;
}

static void chunk_push_quad(city_chunk_t *ch, const chunk_vert_t q[4]) {
    chunk_push_tri(ch, &q[0], &q[1], &q[2]);
    chunk_push_tri(ch, &q[0], &q[2], &q[3]);
}

static void fill_tile_uv_bounds(int tex_id, uint32_t tile_pages_base,
                                uint32_t *page_va_out, float *u0_out, float *v0_out,
                                uint16_t *tlo_x, uint16_t *tlo_y, uint16_t *thi_x, uint16_t *thi_y) {
    if (tex_id < 0) tex_id = 0;
    uint32_t pg = tile_pages_base + (((uint32_t)tex_id >> 4) << 16);
    int ox = (tex_id & 3) << 6;
    int oy = ((tex_id >> 2) & 3) << 6;
    *page_va_out = pg;
    *u0_out = (float)ox;
    *v0_out = (float)oy;
    *tlo_x = (uint16_t)ox;
    *tlo_y = (uint16_t)oy;
    *thi_x = (uint16_t)(ox + 63);
    *thi_y = (uint16_t)(oy + 63);
}

static int is_opaque_full_cube(uint32_t blk) {
    if (!blk) return 0;
    uint16_t tm = MEM16(blk);
    if ((int8_t)(tm & 0xFFu) < 0) return 0;       /* flat/transparent */
    if (((tm >> 8) & 0x3Fu) != 0) return 0;       /* slope */
    return MEM8(blk + 7u) != 0 && (MEM8(blk + 3u) || MEM8(blk + 4u) || MEM8(blk + 5u) || MEM8(blk + 6u));
}

static void emit_wall_quad(city_chunk_t *ch, uint32_t tile_pages_base,
                           uint8_t tile, uint32_t pal_va, int flip_u, int keyed,
                           float x0, float y0, float z_t0, float z_b0,
                           float x1, float y1, float z_t1, float z_b1,
                           float v_t0, float v_b0, float v_t1, float v_b1,
                           float shade_top, float shade_bot) {
    if (!tile || !valid_va(pal_va)) return;
    if (z_t0 <= z_b0 + 0.05f && z_t1 <= z_b1 + 0.05f) return;
    int tex_id = (int)(int16_t)MEM16(0x775320u + (uint32_t)tile * 2u);
    if (tex_id < 0) return;
    uint32_t page_va;
    float u0, v0;
    uint16_t tlx, tly, thx, thy;
    fill_tile_uv_bounds(tex_id, tile_pages_base, &page_va, &u0, &v0, &tlx, &tly, &thx, &thy);
    if (!valid_va(page_va)) return;
    float ua = flip_u ? (u0 + 64.0f) : u0;
    float ub = flip_u ? u0 : (u0 + 64.0f);
    uint32_t mode = keyed ? JOYRIDE_V3D_KEYED : 0u;
    chunk_vert_t q[4] = {
        { x0, y0, z_t0, ua, v0 + v_t0, tlx, tly, thx, thy, page_va, pal_va & 0xFFFF00FFu, mode, shade_top },
        { x1, y1, z_t1, ub, v0 + v_t1, tlx, tly, thx, thy, page_va, pal_va & 0xFFFF00FFu, mode, shade_top },
        { x1, y1, z_b1, ub, v0 + v_b1, tlx, tly, thx, thy, page_va, pal_va & 0xFFFF00FFu, mode, shade_bot },
        { x0, y0, z_b0, ua, v0 + v_b0, tlx, tly, thx, thy, page_va, pal_va & 0xFFFF00FFu, mode, shade_bot },
    };
    chunk_push_quad(ch, q);
}

static uint64_t hash_chunk_blocks(int cx, int cy, uint32_t col_base, uint32_t col_data, uint32_t blk_base) {
    uint64_t h = 14695981039346656037ull;
    int bx0 = cx * V3D_CHUNK_SZ, by0 = cy * V3D_CHUNK_SZ;
    for (int by = by0; by < by0 + V3D_CHUNK_SZ; by++) {
        for (int bx = bx0; bx < bx0 + V3D_CHUNK_SZ; bx++) {
            uint32_t col_va = col_data + MEM32(col_base + ((uint32_t)(by << 8) + (uint32_t)bx) * 4u);
            if (!valid_va(col_va)) continue;
            int top_L = (int)(int16_t)MEM16(col_va);
            h = (h ^ (uint64_t)(uint16_t)top_L) * 1099511628211ull;
            if (top_L < 0 || top_L > 5) continue;
            for (int L = top_L; L <= 5; L++) {
                int bi = (int)(int16_t)MEM16(col_va + (uint32_t)(L - top_L) * 2u + 2u);
                if (bi < 0) continue;
                uint32_t blk = blk_base + (uint32_t)bi * 8u;
                if (!valid_va(blk)) continue;
                uint64_t w = (uint64_t)MEM32(blk) | ((uint64_t)MEM32(blk + 4u) << 32);
                h = (h ^ w) * 1099511628211ull;
            }
        }
    }
    return h;
}

static void rebuild_city_chunk(city_chunk_t *ch, int cx, int cy, uint64_t h,
                               uint32_t col_base, uint32_t col_data,
                               uint32_t blk_base, uint32_t tile_pages_base) {
    ch->n = 0;
    ch->hash = h;
    ch->valid = 1;
    int bx0 = cx * V3D_CHUNK_SZ, by0 = cy * V3D_CHUNK_SZ;
    for (int by = by0; by < by0 + V3D_CHUNK_SZ; by++) {
        for (int bx = bx0; bx < bx0 + V3D_CHUNK_SZ; bx++) {
            uint32_t col_va = col_data + MEM32(col_base + ((uint32_t)(by << 8) + (uint32_t)bx) * 4u);
            if (!valid_va(col_va)) continue;
            int top_L = (int)(int16_t)MEM16(col_va);
            if (top_L < 0 || top_L > 5) continue;
            float x0 = (float)bx * 64.0f, x1 = x0 + 64.0f;
            float y0 = (float)by * 64.0f, y1 = y0 + 64.0f;

            for (int L = top_L; L <= 5; L++) {
                int bi = (int)(int16_t)MEM16(col_va + (uint32_t)(L - top_L) * 2u + 2u);
                if (bi < 0) continue;
                uint32_t blk = blk_base + (uint32_t)bi * 8u;
                if (!valid_va(blk)) continue;

                uint16_t tm  = MEM16(blk);
                uint8_t  ext = MEM8(blk + 2u);
                uint8_t  sl  = MEM8(blk + 3u);
                uint8_t  sr  = MEM8(blk + 4u);
                uint8_t  st  = MEM8(blk + 5u);
                uint8_t  sb  = MEM8(blk + 6u);
                uint8_t  lid = MEM8(blk + 7u);
                if (!sl && !sr && !st && !sb && !lid) continue;

                int is_flat = ((int8_t)(tm & 0xFFu) < 0);
                int slope_id = (tm >> 8) & 0x3Fu;
                float z_top = 256.0f - (float)L * 64.0f;
                float z_bot = z_top - 64.0f;
                float z_nw = z_top, z_ne = z_top, z_se = z_top, z_sw = z_top;
                int sdir = 0;

                if (slope_id != 0) {
                    int dir = (int8_t)MEM8(0x4B0C88u + (uint32_t)slope_id * 3u);
                    int N   = (int8_t)MEM8(0x4B0C89u + (uint32_t)slope_id * 3u);
                    int k   = (int8_t)MEM8(0x4B0C8Au + (uint32_t)slope_id * 3u);
                    if (dir >= 1 && dir <= 4 && N > 0) {
                        sdir = dir;
                        float z_hi = z_top - ((float)k * 64.0f) / (float)N;
                        float z_lo = z_top - ((float)(k + 1) * 64.0f) / (float)N;
                        if (dir == 1)      { z_nw = z_ne = z_hi; z_sw = z_se = z_lo; }
                        else if (dir == 2) { z_sw = z_se = z_hi; z_nw = z_ne = z_lo; }
                        else if (dir == 3) { z_nw = z_sw = z_hi; z_ne = z_se = z_lo; }
                        else               { z_ne = z_se = z_hi; z_nw = z_sw = z_lo; }
                    }
                }

                float ao_bot = (L == 3) ? 0.80f : 0.90f; /* subtle street-contact AO at building base */

                /* Left wall (-X, West): from NW(x0,y0) to SW(x0,y1) */
                if (sl && sdir != 4) {
                    uint32_t nb = (!is_flat && !sdir) ? cmp_block_at(bx - 1, by, L, col_base, col_data, blk_base) : 0;
                    if (!(nb && is_opaque_full_cube(nb) && MEM8(nb + 4u) != 0)) {
                        uint32_t pal = MEM32(0x5BFC00u + (uint32_t)sl * 16u);
                        int flip_u = ((~ext) & 0x40u) != 0;
                        float vt0 = z_top - z_nw, vt1 = z_top - z_sw;
                        emit_wall_quad(ch, tile_pages_base, sl, pal, flip_u, is_flat,
                                       x0, y0, z_nw, z_bot, x0, y1, z_sw, z_bot,
                                       vt0, 64.0f, vt1, 64.0f, 0.78f, 0.78f * ao_bot);
                    }
                }
                /* Right wall (+X, East): from NE(x1,y0) to SE(x1,y1) */
                if (sr && sdir != 3) {
                    uint32_t nb = (!is_flat && !sdir) ? cmp_block_at(bx + 1, by, L, col_base, col_data, blk_base) : 0;
                    if (!(nb && is_opaque_full_cube(nb) && MEM8(nb + 3u) != 0)) {
                        uint32_t pal = MEM32(0x5BFC04u + (uint32_t)sr * 16u);
                        int flip_u = (ext & 0x40u) != 0;
                        float vt0 = z_top - z_ne, vt1 = z_top - z_se;
                        emit_wall_quad(ch, tile_pages_base, sr, pal, flip_u, is_flat,
                                       x1, y0, z_ne, z_bot, x1, y1, z_se, z_bot,
                                       vt0, 64.0f, vt1, 64.0f, 0.87f, 0.87f * ao_bot);
                    }
                }
                /* Top wall (-Y, North): from NW(x0,y0) to NE(x1,y0) */
                if (st && sdir != 2) {
                    uint32_t nb = (!is_flat && !sdir) ? cmp_block_at(bx, by - 1, L, col_base, col_data, blk_base) : 0;
                    if (!(nb && is_opaque_full_cube(nb) && MEM8(nb + 6u) != 0)) {
                        uint32_t pal = MEM32(0x5BFBF8u + (uint32_t)st * 16u);
                        int flip_u = (ext & 0x20u) != 0;
                        float vt0 = z_top - z_nw, vt1 = z_top - z_ne;
                        emit_wall_quad(ch, tile_pages_base, st, pal, flip_u, is_flat,
                                       x0, y0, z_nw, z_bot, x1, y0, z_ne, z_bot,
                                       vt0, 64.0f, vt1, 64.0f, 0.70f, 0.70f * ao_bot);
                    }
                }
                /* Bottom wall (+Y, South): from SW(x0,y1) to SE(x1,y1) */
                if (sb && sdir != 1) {
                    uint32_t nb = (!is_flat && !sdir) ? cmp_block_at(bx, by + 1, L, col_base, col_data, blk_base) : 0;
                    if (!(nb && is_opaque_full_cube(nb) && MEM8(nb + 5u) != 0)) {
                        uint32_t pal = MEM32(0x5BFBFCu + (uint32_t)sb * 16u);
                        int flip_u = ((~ext) & 0x20u) != 0;
                        float vt0 = z_top - z_sw, vt1 = z_top - z_se;
                        emit_wall_quad(ch, tile_pages_base, sb, pal, flip_u, is_flat,
                                       x0, y1, z_sw, z_bot, x1, y1, z_se, z_bot,
                                       vt0, 64.0f, vt1, 64.0f, 0.94f, 0.94f * ao_bot);
                    }
                }

                /* Lid (+Z roof / road / bridge / slope deck) */
                if (lid) {
                    int tex_id = (int)(int16_t)MEM16(0x7750D8u + (uint32_t)lid * 2u);
                    uint32_t remap = (ext >> 3) & 3u;
                    uint32_t pal = MEM32(0x5C1C48u + (uint32_t)(lid * 4u + remap) * 4u);
                    if (tex_id >= 0 && valid_va(pal)) {
                        uint32_t page_va;
                        float u0, v0;
                        uint16_t tlx, tly, thx, thy;
                        fill_tile_uv_bounds(tex_id, tile_pages_base, &page_va, &u0, &v0, &tlx, &tly, &thx, &thy);
                        if (valid_va(page_va)) {
                            static const float clu[4] = { 0.0f, 64.0f, 64.0f, 0.0f };
                            static const float clv[4] = { 0.0f, 0.0f, 64.0f, 64.0f };
                            float cxp[4] = { x0, x1, x1, x0 };
                            float cyp[4] = { y0, y0, y1, y1 };
                            float czp[4] = { z_nw, z_ne, z_se, z_sw };
                            int rot = (tm >> 14) & 3;
                            int fx = (ext & 0x40u) != 0;
                            int fy = (ext & 0x20u) != 0;
                            float lid_shade = sdir ? 0.96f : 1.0f;
                            uint32_t lmode = is_flat ? JOYRIDE_V3D_KEYED : 0u;
                            chunk_vert_t q[4];
                            for (int c = 0; c < 4; c++) {
                                float lu = fx ? (64.0f - clu[c]) : clu[c];
                                float lv = fy ? (64.0f - clv[c]) : clv[c];
                                for (int r = 0; r < rot; r++) {
                                    float tmp = lu;
                                    lu = 64.0f - lv;
                                    lv = tmp;
                                }
                                q[c] = (chunk_vert_t){
                                    cxp[c], cyp[c], czp[c], u0 + lu, v0 + lv,
                                    tlx, tly, thx, thy, page_va, pal & 0xFFFF00FFu, lmode, lid_shade
                                };
                            }
                            chunk_push_quad(ch, q);

                            /* Underside ceiling for elevated bridges, overpasses & awnings */
                            if (L < 4 && !sdir) {
                                uint32_t below = cmp_block_at(bx, by, L + 1, col_base, col_data, blk_base);
                                if (!is_opaque_full_cube(below)) {
                                    int thin = is_flat || (!sl && !sr && !st && !sb);
                                    float zu = thin ? (z_top - 3.0f) : z_bot;
                                    chunk_vert_t uq[4] = { q[0], q[3], q[2], q[1] };
                                    for (int c = 0; c < 4; c++) {
                                        uq[c].z = zu;
                                        uq[c].shade = 0.44f;
                                    }
                                    chunk_push_quad(ch, uq);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

/* ---- 3dSen-style 3D Voxel Sprite Mesh Generator + 256-slot LRU Cache ----- */

enum {
    V3D_MESH_CAR    = 1,
    V3D_MESH_HEAVY  = 2,
    V3D_MESH_BIKE   = 3,
    V3D_MESH_CRATE  = 4,
    V3D_MESH_RELIEF = 5   /* upright 3dSen pixel-extruded ped / pickup / prop */
};

typedef struct {
    float x, y, z;        /* local space: car: x=right(-du), y=fwd(dv), z=up; relief: x=right, y=depth, z=up */
    float u, v;           /* page texel coords */
    float shade;
} local_vert_t;

typedef struct {
    uint32_t tex_va;
    uint16_t w, h;
    uint8_t  kind;
    uint16_t tlo_x, tlo_y, thi_x, thi_y;
    float    half_w, half_l, off_x, off_y, roof_z;
    uint32_t stamp;
    local_vert_t *v;
    int n, cap;
} vox_mesh_t;

#define VOX_CACHE_SZ 256
static vox_mesh_t g_vox_cache[VOX_CACHE_SZ];
static uint32_t   g_vox_frame_stamp;

static void vox_push_quad(vox_mesh_t *m, const local_vert_t q[4]) {
    if (m->n + 6 > m->cap) {
        int nc = m->cap ? m->cap * 2 : 512;
        local_vert_t *nv = realloc(m->v, (size_t)nc * sizeof *nv);
        if (!nv) return;
        m->v = nv, m->cap = nc;
    }
    m->v[m->n++] = q[0]; m->v[m->n++] = q[1]; m->v[m->n++] = q[2];
    m->v[m->n++] = q[0]; m->v[m->n++] = q[2]; m->v[m->n++] = q[3];
}

static float vehicle_height_at(int kind, float nx, float ny) {
    /* nx in [-1, 1] across car width, ny in [-1, 1] rear(-1) -> front(+1) */
    float ax = fabsf(nx);
    if (kind == V3D_MESH_CRATE) {
        float edge = (ax > 0.88f || fabsf(ny) > 0.88f) ? 8.5f : 9.5f;
        return edge;
    }
    if (kind == V3D_MESH_HEAVY) {
        /* Bus / Truck / Train / Tram / Tank */
        float h = 18.5f;
        if (ax > 0.86f || fabsf(ny) > 0.93f) h = 16.0f;
        else if (ny > 0.78f) h = 14.5f; /* sloped front bus/truck cab windshield */
        return h;
    }
    if (kind == V3D_MESH_BIKE) {
        float h = 7.0f;
        if (ny > -0.35f && ny < 0.35f && ax < 0.65f) h = 10.5f;
        return h;
    }
    /* Standard Car / Police Cruiser / Taxi / Sports Car:
     * low-slung sculpted hood + sloped windshield + cabin roof + rear window + trunk */
    float h = 6.8f;
    if (ny > 0.84f)       h = 4.8f;  /* front bumper/nose bevel */
    else if (ny < -0.87f) h = 5.2f;  /* rear bumper bevel */
    else if (ax > 0.86f)  h = 5.6f;  /* lower side fenders */

    if (ax < 0.78f && ny > -0.48f && ny < 0.38f) {
        float cab = 12.8f;
        if (ny > 0.08f) {
            /* Sloped front windshield */
            float t = (0.38f - ny) / 0.30f;
            cab = 6.8f + t * 6.0f;
        } else if (ny < -0.22f) {
            /* Sloped rear window */
            float t = (ny + 0.48f) / 0.26f;
            cab = 6.8f + t * 6.0f;
        }
        if (ax > 0.64f) cab -= (ax - 0.64f) / 0.14f * 1.8f; /* curved cabin side glass */
        if (cab > h) h = cab;
    }
    /* Quantize into crisp 3dSen voxel tiers so greedy row-merge keeps poly count low */
    return floorf(h / 1.5f + 0.5f) * 1.5f;
}

static void build_voxel_heightfield_mesh(vox_mesh_t *m, uint32_t tex_va, int w, int h, uint8_t kind) {
    m->n = 0;
    uint32_t page_va = tex_va & ~0xFFFFu;
    int u0 = (int)(tex_va & 0xFFu);
    int v0 = (int)((tex_va >> 8) & 0xFFu);
    if (!valid_va(page_va) || w <= 0 || h <= 0 || u0 + w > 256 || v0 + h > 256) return;
    const uint8_t *pg = (const uint8_t *)hle_ptr(page_va);

    /* Downsample very large vehicle sprites (trains/buses) to 2x2 macro-voxels for speed */
    int step = (w * h > 2400) ? 2 : 1;
    int gw = (w + step - 1) / step;
    int gh = (h + step - 1) / step;
    if (gw > 128) gw = 128;
    if (gh > 128) gh = 128;

    static float hz[128 * 128];
    static uint8_t occ[128 * 128];
    int umin = gw, umax = -1, vmin = gh, vmax = -1;
    for (int gy = 0; gy < gh; gy++) {
        int sv = gy * step;
        for (int gx = 0; gx < gw; gx++) {
            int su = gx * step;
            uint8_t px = pg[((v0 + sv) << 8) + (u0 + su)];
            if (!px && step == 2) {
                if (su + 1 < w) px = pg[((v0 + sv) << 8) + (u0 + su + 1)];
                if (!px && sv + 1 < h) px = pg[((v0 + sv + 1) << 8) + (u0 + su)];
            }
            occ[gy * gw + gx] = px != 0;
            if (px) {
                if (gx < umin) umin = gx;
                if (gx > umax) umax = gx;
                if (gy < vmin) vmin = gy;
                if (gy > vmax) vmax = gy;
            }
        }
    }
    if (umax < umin || vmax < vmin) return;

    float inv_x = (umax > umin) ? 2.0f / (float)(umax - umin) : 1.0f;
    float inv_y = (vmax > vmin) ? 2.0f / (float)(vmax - vmin) : 1.0f;
    float cx = (float)w * 0.5f, cy = (float)h * 0.5f;
    float chassis_bot = (kind == V3D_MESH_CRATE) ? 0.0f : 2.2f;

    float x_lo = cx - (float)((umax + 1) * step > w ? w : (umax + 1) * step);
    float x_hi = cx - (float)(umin * step);
    float y_lo = (float)(vmin * step) - cy;
    float y_hi = (float)((vmax + 1) * step > h ? h : (vmax + 1) * step) - cy;
    m->half_w = 0.5f * (x_hi - x_lo);
    m->half_l = 0.5f * (y_hi - y_lo);
    m->off_x  = 0.5f * (x_hi + x_lo);
    m->off_y  = 0.5f * (y_hi + y_lo);
    m->roof_z = 0.0f;

    for (int gy = 0; gy < gh; gy++) {
        float ny = ((float)(gy - vmin) * inv_y) - 1.0f;
        for (int gx = 0; gx < gw; gx++) {
            if (!occ[gy * gw + gx]) { hz[gy * gw + gx] = 0.0f; continue; }
            float nx = ((float)(gx - umin) * inv_x) - 1.0f;
            float zval = vehicle_height_at(kind, nx, ny);
            hz[gy * gw + gx] = zval;
            if (zval > m->roof_z) m->roof_z = zval;
        }
    }

    /* 1. Greedy row-merged Top (+Z) voxel faces — keeps exact 1:1 sprite pixel art across roof/hood! */
    for (int gy = vmin; gy <= vmax; gy++) {
        float ly0 = (float)(gy * step) - cy;
        float ly1 = (float)((gy + 1) * step > h ? h : (gy + 1) * step) - cy;
        float tv0 = (float)(v0 + gy * step) + 0.5f;
        float tv1 = (float)(v0 + ((gy + 1) * step > h ? h : (gy + 1) * step)) - 0.5f;
        if (tv1 < tv0) tv1 = tv0;
        int gx = umin;
        while (gx <= umax) {
            float z = hz[gy * gw + gx];
            if (z <= 0.0f) { gx++; continue; }
            int xend = gx + 1;
            while (xend <= umax && hz[gy * gw + xend] == z) xend++;
            /* Local X = -du (since du = u - w/2, right = -du) */
            float lx0 = cx - (float)(gx * step);
            float lx1 = cx - (float)(xend * step > w ? w : xend * step);
            float tu0 = (float)(u0 + gx * step) + 0.5f;
            float tu1 = (float)(u0 + (xend * step > w ? w : xend * step)) - 0.5f;
            if (tu1 < tu0) tu1 = tu0;
            float top_sh = (z >= 18.0f) ? 1.04f : 0.96f;
            local_vert_t q[4] = {
                { lx0, ly0, z, tu0, tv0, top_sh },
                { lx1, ly0, z, tu1, tv0, top_sh },
                { lx1, ly1, z, tu1, tv1, top_sh },
                { lx0, ly1, z, tu0, tv1, top_sh },
            };
            vox_push_quad(m, q);
            gx = xend;
        }
    }

    /* 2. Side / Front / Rear / Windshield Step Faces (true 3dSen extruded voxel sides!) */
    for (int gy = vmin; gy <= vmax; gy++) {
        float ny = ((float)(gy - vmin) * inv_y) - 1.0f;
        float ly0 = (float)(gy * step) - cy;
        float ly1 = (float)((gy + 1) * step > h ? h : (gy + 1) * step) - cy;
        float tv = (float)(v0 + gy * step) + 0.5f * (float)step;
        if (tv > (float)(v0 + h) - 0.5f) tv = (float)(v0 + h) - 0.5f;
        for (int gx = umin; gx <= umax; gx++) {
            float z = hz[gy * gw + gx];
            if (z <= 0.0f) continue;
            float nx = ((float)(gx - umin) * inv_x) - 1.0f;
            float lx0 = cx - (float)(gx * step);
            float lx1 = cx - (float)((gx + 1) * step > w ? w : (gx + 1) * step);
            float tu = (float)(u0 + gx * step) + 0.5f * (float)step;
            if (tu > (float)(u0 + w) - 0.5f) tu = (float)(u0 + w) - 0.5f;

            /* Wheel-well arch tire touch-down on outer left/right flanks */
            int wheel_zone = (kind != V3D_MESH_CRATE) && (fabsf(nx) > 0.72f) &&
                             (fabsf(fabsf(ny) - 0.56f) < 0.18f);
            float bot_ext = wheel_zone ? 0.0f : chassis_bot;
            float side_bot_mul = wheel_zone ? 0.36f : 0.72f;

            /* -u neighbor (lx0 side = car right flank) */
            float zn = (gx > 0) ? hz[gy * gw + (gx - 1)] : 0.0f;
            if (z > zn + 0.1f) {
                float zb = (zn > 0.0f) ? zn : bot_ext;
                float sh = (zn > 0.0f) ? 0.78f : 0.84f;
                local_vert_t q[4] = {
                    { lx0, ly0, z,  tu, tv, sh },
                    { lx0, ly1, z,  tu, tv, sh },
                    { lx0, ly1, zb, tu, tv, sh * side_bot_mul },
                    { lx0, ly0, zb, tu, tv, sh * side_bot_mul },
                };
                vox_push_quad(m, q);
            }
            /* +u neighbor (lx1 side = car left flank) */
            zn = (gx + 1 < gw) ? hz[gy * gw + (gx + 1)] : 0.0f;
            if (z > zn + 0.1f) {
                float zb = (zn > 0.0f) ? zn : bot_ext;
                float sh = (zn > 0.0f) ? 0.72f : 0.76f;
                local_vert_t q[4] = {
                    { lx1, ly1, z,  tu, tv, sh },
                    { lx1, ly0, z,  tu, tv, sh },
                    { lx1, ly0, zb, tu, tv, sh * side_bot_mul },
                    { lx1, ly1, zb, tu, tv, sh * side_bot_mul },
                };
                vox_push_quad(m, q);
            }
            /* -v neighbor (ly0 side = rear bumper / rear window) */
            zn = (gy > 0) ? hz[(gy - 1) * gw + gx] : 0.0f;
            if (z > zn + 0.1f) {
                float zb = (zn > 0.0f) ? zn : chassis_bot;
                float sh = 0.70f;
                local_vert_t q[4] = {
                    { lx1, ly0, z,  tu, tv, sh },
                    { lx0, ly0, z,  tu, tv, sh },
                    { lx0, ly0, zb, tu, tv, sh * 0.74f },
                    { lx1, ly0, zb, tu, tv, sh * 0.74f },
                };
                vox_push_quad(m, q);
            }
            /* +v neighbor (ly1 side = front bumper / windshield) */
            zn = (gy + 1 < gh) ? hz[(gy + 1) * gw + gx] : 0.0f;
            if (z > zn + 0.1f) {
                float zb = (zn > 0.0f) ? zn : chassis_bot;
                float sh = 0.90f;
                local_vert_t q[4] = {
                    { lx0, ly1, z,  tu, tv, sh },
                    { lx1, ly1, z,  tu, tv, sh },
                    { lx1, ly1, zb, tu, tv, sh * 0.76f },
                    { lx0, ly1, zb, tu, tv, sh * 0.76f },
                };
                vox_push_quad(m, q);
            }
        }
    }
}

/* 3dSen upright pixel-relief extrusion for pedestrians, pickups & street props:
 * front + back sprite planes separated by 3D depth thickness, plus extruded
 * 3D perimeter edge ribbons around every opaque silhouette boundary. */
static void build_voxel_relief_mesh(vox_mesh_t *m, uint32_t tex_va, int w, int h) {
    m->n = 0;
    uint32_t page_va = tex_va & ~0xFFFFu;
    int u0 = (int)(tex_va & 0xFFu);
    int v0 = (int)((tex_va >> 8) & 0xFFu);
    if (!valid_va(page_va) || w <= 0 || h <= 0 || u0 + w > 256 || v0 + h > 256) return;
    const uint8_t *pg = (const uint8_t *)hle_ptr(page_va);

    int umin = w, umax = -1, vmin = h, vmax = -1;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = pg + ((v0 + y) << 8) + u0;
        for (int x = 0; x < w; x++) {
            if (row[x]) {
                if (x < umin) umin = x;
                if (x > umax) umax = x;
                if (y < vmin) vmin = y;
                if (y > vmax) vmax = y;
            }
        }
    }
    if (umax < umin || vmax < vmin) return;

    /* Normalized local coords: x in [-0.5, +0.5], z in [0, 1] (feet=0, head=1), y in [-0.5, +0.5] depth.
     * In GTA 1 sprite sheets, v = vmax is head/top and v = vmin is feet/bottom. */
    float bw = (float)(umax - umin + 1);
    float bh = (float)(vmax - vmin + 1);
    float fu0 = (float)(u0 + umin), fu1 = (float)(u0 + umax + 1);
    float fv0 = (float)(v0 + vmin), fv1 = (float)(v0 + vmax + 1);

    /* Front face (y = +0.5) and Back face (y = -0.5) */
    local_vert_t fq[4] = {
        { -0.5f, +0.5f, 1.0f, fu0, fv1, 1.00f },
        { +0.5f, +0.5f, 1.0f, fu1, fv1, 1.00f },
        { +0.5f, +0.5f, 0.0f, fu1, fv0, 0.90f },
        { -0.5f, +0.5f, 0.0f, fu0, fv0, 0.90f },
    };
    vox_push_quad(m, fq);
    local_vert_t bq[4] = {
        { +0.5f, -0.5f, 1.0f, fu1, fv1, 0.84f },
        { -0.5f, -0.5f, 1.0f, fu0, fv1, 0.84f },
        { -0.5f, -0.5f, 0.0f, fu0, fv0, 0.76f },
        { +0.5f, -0.5f, 0.0f, fu1, fv0, 0.76f },
    };
    vox_push_quad(m, bq);

    /* Extruded 3D pixel edge walls along the opaque silhouette */
    for (int y = vmin; y <= vmax; y++) {
        float z_lo = (float)(y - vmin) / bh;
        float z_hi = (float)(y - vmin + 1) / bh;
        float tv = (float)(v0 + y) + 0.5f;
        for (int x = umin; x <= umax; x++) {
            if (!pg[((v0 + y) << 8) + (u0 + x)]) continue;
            float x_l = (float)(x - umin) / bw - 0.5f;
            float x_r = (float)(x - umin + 1) / bw - 0.5f;
            float tu = (float)(u0 + x) + 0.5f;
            if (x == umin || !pg[((v0 + y) << 8) + (u0 + x - 1)]) {
                local_vert_t q[4] = {
                    { x_l, -0.5f, z_hi, tu, tv, 0.72f },
                    { x_l, +0.5f, z_hi, tu, tv, 0.72f },
                    { x_l, +0.5f, z_lo, tu, tv, 0.68f },
                    { x_l, -0.5f, z_lo, tu, tv, 0.68f },
                };
                vox_push_quad(m, q);
            }
            if (x == umax || !pg[((v0 + y) << 8) + (u0 + x + 1)]) {
                local_vert_t q[4] = {
                    { x_r, +0.5f, z_hi, tu, tv, 0.82f },
                    { x_r, -0.5f, z_hi, tu, tv, 0.82f },
                    { x_r, -0.5f, z_lo, tu, tv, 0.78f },
                    { x_r, +0.5f, z_lo, tu, tv, 0.78f },
                };
                vox_push_quad(m, q);
            }
            if (y == vmax || !pg[((v0 + y + 1) << 8) + (u0 + x)]) {
                local_vert_t q[4] = {
                    { x_l, -0.5f, z_hi, tu, tv, 0.96f },
                    { x_r, -0.5f, z_hi, tu, tv, 0.96f },
                    { x_r, +0.5f, z_hi, tu, tv, 0.96f },
                    { x_l, +0.5f, z_hi, tu, tv, 0.96f },
                };
                vox_push_quad(m, q);
            }
            if (y == vmin || !pg[((v0 + y - 1) << 8) + (u0 + x)]) {
                local_vert_t q[4] = {
                    { x_l, +0.5f, z_lo, tu, tv, 0.56f },
                    { x_r, +0.5f, z_lo, tu, tv, 0.56f },
                    { x_r, -0.5f, z_lo, tu, tv, 0.56f },
                    { x_l, -0.5f, z_lo, tu, tv, 0.56f },
                };
                vox_push_quad(m, q);
            }
        }
    }
}

static const vox_mesh_t *get_voxel_mesh(uint32_t tex_va, int w, int h, uint8_t kind) {
    int free_i = -1, lru_i = 0;
    uint32_t lru_s = ~0u;
    for (int i = 0; i < VOX_CACHE_SZ; i++) {
        vox_mesh_t *m = &g_vox_cache[i];
        if (m->tex_va == tex_va && m->w == (uint16_t)w && m->h == (uint16_t)h && m->kind == kind) {
            m->stamp = g_vox_frame_stamp;
            return m;
        }
        if (!m->tex_va && free_i < 0) free_i = i;
        if (m->stamp < lru_s) { lru_s = m->stamp; lru_i = i; }
    }
    int slot = free_i >= 0 ? free_i : lru_i;
    vox_mesh_t *m = &g_vox_cache[slot];
    m->tex_va = tex_va;
    m->w = (uint16_t)w;
    m->h = (uint16_t)h;
    m->kind = kind;
    m->stamp = g_vox_frame_stamp;
    int u0 = (int)(tex_va & 0xFFu), v0 = (int)((tex_va >> 8) & 0xFFu);
    m->tlo_x = (uint16_t)u0;
    m->tlo_y = (uint16_t)v0;
    m->thi_x = (uint16_t)(u0 + (w > 0 ? w - 1 : 0));
    m->thi_y = (uint16_t)(v0 + (h > 0 ? h - 1 : 0));
    if (kind == V3D_MESH_RELIEF) build_voxel_relief_mesh(m, tex_va, w, h);
    else build_voxel_heightfield_mesh(m, tex_va, w, h, kind);
    return m;
}

/* ---- sprite palette lookup (pure read-only port of sub_004385E0) --------- */

static uint32_t resolve_sprite_pal(uint32_t spr_va, uint32_t desc_va) {
    uint32_t pal_idx_tbl = MEM32(0x77552Cu);
    uint32_t clut_base   = MEM32(0x7750CCu);
    if (!valid_va(pal_idx_tbl) || !valid_va(clut_base)) return 0;
    uint16_t base_clut = MEM16(desc_va + 6u);
    uint8_t  remap     = MEM8(spr_va + 0x10u);
    uint16_t rbase     = MEM16(spr_va + 0x12u);
    int idx = (remap == 0) ? (int)(int16_t)(MEM32(0x77531Cu) + base_clut)
                           : (int)(int16_t)((uint16_t)remap + rbase - 1u);
    if (idx < 0 || idx > 32767) return 0;
    uint32_t idx_va = pal_idx_tbl + (uint32_t)idx * 2u;
    if (!valid_va(idx_va)) return 0;
    int clut = (int)(int16_t)MEM16(idx_va);
    if (clut < 0) return 0;
    uint32_t pal_va = clut_base + (uint32_t)(((clut & ~0x3F) << 8) + (clut & 0x3F)) * 4u;
    return valid_va(pal_va) ? pal_va : 0;
}

static void emit_untex_box(vbuf_t *b, float cx, float cy, float cz,
                           const float rx[3], const float ry[3], const float rz[3],
                           float hx, float hy, float hz,
                           uint32_t rgba, uint32_t mode, float alpha) {
    /* 8 corners in world space */
    float p[8][3];
    for (int i = 0; i < 8; i++) {
        float sx = (i & 1) ? hx : -hx;
        float sy = (i & 2) ? hy : -hy;
        float sz = (i & 4) ? hz : -hz;
        p[i][0] = cx + rx[0] * sx + ry[0] * sy + rz[0] * sz;
        p[i][1] = cy + rx[1] * sx + ry[1] * sy + rz[1] * sz;
        p[i][2] = cz + rx[2] * sx + ry[2] * sy + rz[2] * sz;
    }
    static const int f[6][4] = {
        { 4, 5, 7, 6 }, /* +Z top */
        { 0, 2, 3, 1 }, /* -Z bot */
        { 2, 6, 7, 3 }, /* +Y front */
        { 0, 1, 5, 4 }, /* -Y back */
        { 1, 3, 7, 5 }, /* +X right */
        { 0, 4, 6, 2 }, /* -X left */
    };
    static const float sh[6] = { 1.05f, 0.55f, 0.90f, 0.72f, 0.85f, 0.76f };
    for (int k = 0; k < 6; k++) {
        joyride_v3d_vert_t q[4];
        for (int c = 0; c < 4; c++) {
            int vi = f[k][c];
            q[c] = (joyride_v3d_vert_t){
                p[vi][0], p[vi][1], p[vi][2], 0.0f, 0.0f, 0, 0, 0, 0,
                0u, rgba, mode | JOYRIDE_V3D_UNTEX, sh[k], alpha
            };
        }
        vb_quad(b, q);
    }
}

static void emit_ground_shadow(float wx, float wy, float z_up, float rx, float ry,
                               float sin_a, float cos_a, float alpha) {
    float fx = sin_a, fy = cos_a;
    float rvx = -fy, rvy = fx;
    float zs = z_up + 0.30f;
    uint32_t col = pack_rgba(6, 8, 14, 255);
    uint32_t smode = JOYRIDE_V3D_UNTEX | JOYRIDE_V3D_BLEND | JOYRIDE_V3D_EMISSIVE;
    joyride_v3d_vert_t q[4] = {
        { wx - rvx * rx - fx * ry, wy - rvy * rx - fy * ry, zs, 0, 0, 0, 0, 0, 0, 0, col, smode, 1.0f, alpha },
        { wx + rvx * rx - fx * ry, wy + rvy * rx - fy * ry, zs, 0, 0, 0, 0, 0, 0, 0, col, smode, 1.0f, alpha },
        { wx + rvx * rx + fx * ry, wy + rvy * rx + fy * ry, zs, 0, 0, 0, 0, 0, 0, 0, col, smode, 1.0f, alpha },
        { wx - rvx * rx + fx * ry, wy - rvy * rx + fy * ry, zs, 0, 0, 0, 0, 0, 0, 0, col, smode, 1.0f, alpha },
    };
    vb_quad(&g_blend_vb, q);
}

static void emit_flat_sprite_quad(vbuf_t *dst, float wx, float wy, float z_up, float ang_rad,
                                  int w, int h, uint32_t tex_va, uint32_t page_slot, uint32_t pal_slot,
                                  uint32_t mode, float shade, float alpha) {
    float fx = sinf(ang_rad), fy = cosf(ang_rad);
    float rx = -fy, ry = fx;
    float hw = (float)w * 0.5f, hh = (float)h * 0.5f;
    int u0 = (int)(tex_va & 0xFFu), v0 = (int)((tex_va >> 8) & 0xFFu);
    uint16_t tlx = (uint16_t)u0, tly = (uint16_t)v0;
    uint16_t thx = (uint16_t)(u0 + (w > 0 ? w - 1 : 0)), thy = (uint16_t)(v0 + (h > 0 ? h - 1 : 0));
    /* u0 -> -du = +right, u0+w -> -right; v0 -> -fwd, v0+h -> +fwd */
    joyride_v3d_vert_t q[4] = {
        { wx + rx * hw - fx * hh, wy + ry * hw - fy * hh, z_up, (float)u0,     (float)v0,     tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
        { wx - rx * hw - fx * hh, wy - ry * hw - fy * hh, z_up, (float)(u0+w), (float)v0,     tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
        { wx - rx * hw + fx * hh, wy - ry * hw + fy * hh, z_up, (float)(u0+w), (float)(v0+h), tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
        { wx + rx * hw + fx * hh, wy + ry * hw + fy * hh, z_up, (float)u0,     (float)(v0+h), tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
    };
    vb_quad(dst, q);
}

static void emit_upright_billboard(vbuf_t *dst, float wx, float wy, float z_base,
                                   float world_w, float world_h, uint32_t tex_va, int w, int h,
                                   uint32_t page_slot, uint32_t pal_slot, uint32_t mode, float shade, float alpha) {
    float rx = g_cam_right[0] * (world_w * 0.5f);
    float ry = g_cam_right[1] * (world_w * 0.5f);
    int u0 = (int)(tex_va & 0xFFu), v0 = (int)((tex_va >> 8) & 0xFFu);
    uint16_t tlx = (uint16_t)u0, tly = (uint16_t)v0;
    uint16_t thx = (uint16_t)(u0 + (w > 0 ? w - 1 : 0)), thy = (uint16_t)(v0 + (h > 0 ? h - 1 : 0));
    joyride_v3d_vert_t q[4] = {
        { wx - rx, wy - ry, z_base + world_h, (float)u0,     (float)v0,     tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
        { wx + rx, wy + ry, z_base + world_h, (float)(u0+w), (float)v0,     tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
        { wx + rx, wy + ry, z_base,           (float)(u0+w), (float)(v0+h), tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
        { wx - rx, wy - ry, z_base,           (float)u0,     (float)(v0+h), tlx, tly, thx, thy, page_slot, pal_slot, mode, shade, alpha },
    };
    vb_quad(dst, q);
}

static void emit_voxel_instance(const vox_mesh_t *m, float wx, float wy, float z_up,
                                float sin_a, float cos_a, uint32_t page_slot, uint32_t pal_slot,
                                float shade_mul) {
    if (!m || m->n <= 0) return;
    if (!vb_reserve(&g_opaque_vb, m->n)) return;
    float fx = sin_a, fy = cos_a;
    float rx = -fy, ry = fx;
    joyride_v3d_vert_t *out = g_opaque_vb.v + g_opaque_vb.n;
    for (int i = 0; i < m->n; i++) {
        const local_vert_t *lv = &m->v[i];
        out[i] = (joyride_v3d_vert_t){
            wx + rx * lv->x + fx * lv->y,
            wy + ry * lv->x + fy * lv->y,
            z_up + lv->z,
            lv->u, lv->v,
            m->tlo_x, m->tlo_y, m->thi_x, m->thi_y,
            page_slot, pal_slot, JOYRIDE_V3D_KEYED,
            lv->shade * shade_mul, 1.0f
        };
    }
    g_opaque_vb.n += m->n;
}

static void emit_relief_instance(const vox_mesh_t *m, float wx, float wy, float z_base,
                                 float world_w, float world_h, float depth_thick,
                                 float rvx, float rvy, float fvx, float fvy,
                                 uint32_t page_slot, uint32_t pal_slot, uint32_t mode) {
    if (!m || m->n <= 0) return;
    if (!vb_reserve(&g_opaque_vb, m->n)) return;
    joyride_v3d_vert_t *out = g_opaque_vb.v + g_opaque_vb.n;
    for (int i = 0; i < m->n; i++) {
        const local_vert_t *lv = &m->v[i];
        float lx = lv->x * world_w;
        float ly = lv->y * depth_thick;
        out[i] = (joyride_v3d_vert_t){
            wx + rvx * lx + fvx * ly,
            wy + rvy * lx + fvy * ly,
            z_base + lv->z * world_h,
            lv->u, lv->v,
            m->tlo_x, m->tlo_y, m->thi_x, m->thi_y,
            page_slot, pal_slot, mode | JOYRIDE_V3D_KEYED,
            lv->shade, 1.0f
        };
    }
    g_opaque_vb.n += m->n;
}

/* ---- 3D dynamic lighting collector (Dusk / Night) ------------------------ */

static void add_v3d_light(joyride_v3d_fs_ubo_t *ubo, float x, float y, float z, float rad,
                          float r, float g, float b, float intensity) {
    int n = (int)ubo->fog_prm[3];
    if (n >= JOYRIDE_V3D_MAX_LIGHTS) return;
    joyride_v3d_light_t *L = &ubo->lights[n];
    L->pos_rad[0] = x; L->pos_rad[1] = y; L->pos_rad[2] = z; L->pos_rad[3] = rad;
    L->col_int[0] = r; L->col_int[1] = g; L->col_int[2] = b; L->col_int[3] = intensity;
    ubo->fog_prm[3] = (float)(n + 1);
}

/* ---- 1st-person 3dSen voxel weapon viewmodel ----------------------------- */

static void emit_fps_weapon_viewmodel(uint32_t rec, uint64_t now_ms) {
    uint8_t ammo = 0;
    uint32_t wpn = joyride_gta1_active_weapon(-1, &ammo);
    if (wpn == 0u || ammo == 0u) return;

    /* Recoil decay + firing impulse (guest action word / fire key check) */
    int firing = (MEM8(rec + 0x17Fu) != 0) || (MEM8(rec + 0x17Au) != 0);
    if (firing && g_recoil < 0.25f) g_recoil = 1.0f;
    g_recoil *= 0.80f;
    if (g_recoil < 0.01f) g_recoil = 0.0f;

    float bob_x = sinf(g_walk_phase) * 0.26f;
    float bob_y = fabsf(cosf(g_walk_phase)) * 0.22f;
    float kick_z = g_recoil * 1.15f;
    float kick_up = g_recoil * 0.35f;

    /* Weapon anchor in world space using camera basis */
    float ox = +4.4f + bob_x;
    float oy = -3.7f - bob_y + kick_up;
    float oz = +9.2f - kick_z;
    float wx = g_cam_pos[0] + g_cam_right[0] * ox + g_cam_up[0] * oy + g_cam_fwd[0] * oz;
    float wy = g_cam_pos[1] + g_cam_right[1] * ox + g_cam_up[1] * oy + g_cam_fwd[1] * oz;
    float wz = g_cam_pos[2] + g_cam_right[2] * ox + g_cam_up[2] * oy + g_cam_fwd[2] * oz;

    if (wpn == 1u) {
        /* Pistol: dark gunmetal slide + grip */
        emit_untex_box(&g_opaque_vb, wx, wy, wz, g_cam_right, g_cam_fwd, g_cam_up,
                       0.55f, 2.3f, 0.55f, pack_rgba(58, 64, 74, 255), 0, 1.0f);
        emit_untex_box(&g_opaque_vb,
                       wx - g_cam_fwd[0] * 1.4f - g_cam_up[0] * 1.1f,
                       wy - g_cam_fwd[1] * 1.4f - g_cam_up[1] * 1.1f,
                       wz - g_cam_fwd[2] * 1.4f - g_cam_up[2] * 1.1f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       0.45f, 0.65f, 1.05f, pack_rgba(38, 34, 34, 255), 0, 1.0f);
    } else if (wpn == 2u) {
        /* Machine Gun (SMG): boxy receiver + barrel + stick magazine */
        emit_untex_box(&g_opaque_vb, wx, wy, wz, g_cam_right, g_cam_fwd, g_cam_up,
                       0.70f, 3.0f, 0.72f, pack_rgba(44, 48, 56, 255), 0, 1.0f);
        emit_untex_box(&g_opaque_vb,
                       wx + g_cam_fwd[0] * 3.4f, wy + g_cam_fwd[1] * 3.4f, wz + g_cam_fwd[2] * 3.4f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       0.28f, 1.35f, 0.28f, pack_rgba(82, 88, 96, 255), 0, 1.0f);
        emit_untex_box(&g_opaque_vb,
                       wx + g_cam_fwd[0] * 0.5f - g_cam_up[0] * 1.4f,
                       wy + g_cam_fwd[1] * 0.5f - g_cam_up[1] * 1.4f,
                       wz + g_cam_fwd[2] * 0.5f - g_cam_up[2] * 1.4f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       0.32f, 0.45f, 1.25f, pack_rgba(30, 32, 36, 255), 0, 1.0f);
    } else if (wpn == 3u) {
        /* Rocket Launcher: olive tube + yellow sight band */
        emit_untex_box(&g_opaque_vb, wx, wy, wz, g_cam_right, g_cam_fwd, g_cam_up,
                       1.05f, 4.6f, 1.05f, pack_rgba(68, 86, 54, 255), 0, 1.0f);
        emit_untex_box(&g_opaque_vb,
                       wx + g_cam_fwd[0] * 4.2f, wy + g_cam_fwd[1] * 4.2f, wz + g_cam_fwd[2] * 4.2f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       1.20f, 0.40f, 1.20f, pack_rgba(225, 190, 45, 255), 0, 1.0f);
    } else if (wpn == 4u) {
        /* Flamethrower: red fuel canister + steel nozzle + glowing pilot flame */
        emit_untex_box(&g_opaque_vb, wx, wy, wz, g_cam_right, g_cam_fwd, g_cam_up,
                       0.85f, 3.2f, 0.85f, pack_rgba(185, 42, 32, 255), 0, 1.0f);
        emit_untex_box(&g_opaque_vb,
                       wx + g_cam_fwd[0] * 3.8f, wy + g_cam_fwd[1] * 3.8f, wz + g_cam_fwd[2] * 3.8f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       0.35f, 1.4f, 0.35f, pack_rgba(130, 134, 140, 255), 0, 1.0f);
        float fl = 0.45f + 0.16f * sinf((float)now_ms * 0.035f);
        emit_untex_box(&g_blend_vb,
                       wx + g_cam_fwd[0] * 5.2f + g_cam_up[0] * 0.35f,
                       wy + g_cam_fwd[1] * 5.2f + g_cam_up[1] * 0.35f,
                       wz + g_cam_fwd[2] * 5.2f + g_cam_up[2] * 0.35f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       fl, fl, fl * 1.4f, pack_rgba(255, 165, 35, 255), JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.90f);
    } else if (wpn == JOYRIDE_WPN_FIREBOMB) {
        /* Molotov Cocktail: amber bottle + flickering lit wick */
        emit_untex_box(&g_opaque_vb, wx, wy, wz - g_cam_up[2] * 0.3f, g_cam_right, g_cam_fwd, g_cam_up,
                       0.72f, 0.72f, 1.45f, pack_rgba(165, 92, 28, 255), 0, 1.0f);
        float fl = 0.48f + 0.18f * sinf((float)now_ms * 0.045f);
        emit_untex_box(&g_blend_vb,
                       wx + g_cam_up[0] * 1.85f, wy + g_cam_up[1] * 1.85f, wz + g_cam_up[2] * 1.85f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       fl, fl, fl * 1.6f, pack_rgba(255, 185, 40, 255), JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.92f);
    }

    if (g_recoil > 0.55f && wpn <= 3u) {
        float mf = 0.95f * g_recoil;
        emit_untex_box(&g_blend_vb,
                       wx + g_cam_fwd[0] * 4.2f, wy + g_cam_fwd[1] * 4.2f, wz + g_cam_fwd[2] * 4.2f,
                       g_cam_right, g_cam_fwd, g_cam_up,
                       mf, mf, mf, pack_rgba(255, 230, 120, 255), JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.85f);
    }
}

/* ---- active world sprite traversal & 3dSen extrusion --------------------- */

typedef struct {
    uint32_t player_ped_spr;
    uint32_t player_car_spr;
    int      is_first_person;
    int      lighting_mode;
    uint64_t now_ms;
    float    cam_x, cam_y, cam_z;
    float    fwd_x, fwd_y;
    joyride_v3d_fs_ubo_t *fs_ubo;
} spr_ctx_t;

static void emit_one_sprite(const spr_ctx_t *ctx, uint32_t spr_va,
                            float wx, float wy, float wz_guest, float ang_rad,
                            int is_child, int parent_is_car) {
    if (!valid_va(spr_va)) return;
    uint32_t desc = MEM32(spr_va + 0x48u);
    if (!valid_va(desc)) return;
    int w = (int)MEM8(desc + 0u);
    int h = (int)MEM8(desc + 1u);
    if (w <= 0 || h <= 0 || w > 255 || h > 255) return;

    /* Distance & frustum cull */
    float dx = wx - ctx->cam_x, dy = wy - ctx->cam_y;
    float dist2 = dx * dx + dy * dy;
    if (dist2 > (V3D_ZFAR * 0.92f) * (V3D_ZFAR * 0.92f)) return;
    float z_up = 256.0f - wz_guest;
    if (dist2 > 220.0f * 220.0f) {
        float dot_f = dx * ctx->fwd_x + dy * ctx->fwd_y;
        if (dot_f < -120.0f) return;
    }

    /* Hide player's own on-foot ped in 1st-person so it doesn't clip the lens */
    if (ctx->is_first_person && spr_va == ctx->player_ped_spr) return;

    uint32_t tex_va = MEM32(desc + 8u);
    if (!valid_va(tex_va)) return;
    uint32_t pal_va = resolve_sprite_pal(spr_va, desc);
    if (!pal_va) return;

    uint32_t page_slot = joyride_tex_page_slot(tex_va & ~0xFFFFu);
    uint32_t pal_slot  = joyride_tex_pal_slot(pal_va & 0xFFFF00FFu);
    int translucent = (MEM8(spr_va + 0x14u) != 0);

    /* Identify inline entity pool */
    int is_car = 0, is_ped = 0, ped_dead = 0;
    uint32_t car_va = 0;
    if (!is_child) {
        if (spr_va >= 0x4BE248u && spr_va < 0x4BE248u + 400u * 688u && ((spr_va - 0x4BE248u) % 688u) == 0x250u) {
            is_car = 1;
            car_va = spr_va - 0x250u;
        } else if (spr_va >= 0x7284E0u && spr_va < 0x7284E0u + 512u * 256u && ((spr_va - 0x7284E0u) % 256u) == 0x90u) {
            is_ped = 1;
            uint32_t ped_va = spr_va - 0x90u;
            uint32_t pst = MEM32(ped_va + 0x70u);
            ped_dead = (MEM8(ped_va + 0x49u) == 0u || pst == 0xCu || pst == 0x17u);
        }
    }

    float sin_a = sinf(ang_rad), cos_a = cosf(ang_rad);

    /* 1. Translucent ground shadow / skid / glass sprite */
    if (translucent) {
        emit_flat_sprite_quad(&g_blend_vb, wx, wy, z_up + 0.35f, ang_rad, w, h, tex_va,
                              page_slot, pal_slot, JOYRIDE_V3D_KEYED | JOYRIDE_V3D_BLEND, 0.85f, 0.50f);
        return;
    }

    /* 2. Attached child sprites (tank turret, cop lightbars, flames on cars, doors) */
    if (is_child) {
        if (parent_is_car) {
            /* Raise child onto car roof (z_up is already elevated by -lz; add roof offset if flat) */
            float cz = z_up + 12.8f;
            if (w >= 14 && h >= 14) {
                const vox_mesh_t *m = get_voxel_mesh(tex_va, w, h, V3D_MESH_CRATE);
                emit_voxel_instance(m, wx, wy, cz - 4.5f, sin_a, cos_a, page_slot, pal_slot, 1.0f);
            } else {
                emit_upright_billboard(&g_blend_vb, wx, wy, cz, (float)w * 1.15f, (float)h * 1.15f,
                                       tex_va, w, h, page_slot, pal_slot,
                                       JOYRIDE_V3D_KEYED | JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 1.0f, 0.92f);
            }
            return;
        }
        emit_upright_billboard(&g_blend_vb, wx, wy, z_up + 6.0f, (float)w * 1.1f, (float)h * 1.1f,
                               tex_va, w, h, page_slot, pal_slot,
                               JOYRIDE_V3D_KEYED | JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 1.0f, 0.90f);
        return;
    }

    /* 3. Vehicles (3dSen voxel-extruded 3D cars, bikes, buses, trucks, tanks, trains, trams!) */
    if (is_car || (!is_ped && ((w >= 18 && h >= 36) || (w >= 36 && h >= 18)))) {
        int is_tank = (is_car && MEM16(car_va + 0x22u) == 0x25u);
        uint8_t kind = (h >= 70 || is_tank) ? V3D_MESH_HEAVY
                     : (w <= 18)            ? V3D_MESH_BIKE
                                            : V3D_MESH_CAR;
        const vox_mesh_t *m = get_voxel_mesh(tex_va, w, h, kind);
        float z_car = z_up;
        emit_voxel_instance(m, wx, wy, z_car, sin_a, cos_a, page_slot, pal_slot, 1.0f);

        float fx = sin_a, fy = cos_a, rx = -fy, ry = fx;
        float bw = (m && m->half_w > 1.0f) ? m->half_w : (float)w * 0.32f;
        float bl = (m && m->half_l > 1.0f) ? m->half_l : (float)h * 0.42f;
        float bcx = wx + rx * (m ? m->off_x : 0.0f) + fx * (m ? m->off_y : 0.0f);
        float bcy = wy + ry * (m ? m->off_x : 0.0f) + fy * (m ? m->off_y : 0.0f);
        emit_ground_shadow(bcx, bcy, z_up, bw + 1.4f, bl + 1.4f, sin_a, cos_a, 0.46f);

        /* 3dSen dark rubber voxel wheels tucked flush under front/rear wheel wells */
        if (dist2 < 1200.0f * 1200.0f) {
            float r3[3] = { rx, ry, 0.0f }, f3[3] = { fx, fy, 0.0f }, u3[3] = { 0.0f, 0.0f, 1.0f };
            float w_off_x = (kind == V3D_MESH_BIKE) ? 0.0f : fmaxf(bw - 0.6f, 2.0f);
            float w_off_y = bl * 0.56f;
            float w_rad = (kind == V3D_MESH_HEAVY) ? 3.2f : 2.3f;
            float w_thk = (kind == V3D_MESH_BIKE) ? 1.4f : 1.5f;
            uint32_t tire_col = pack_rgba(22, 24, 28, 255);
            for (int ay = -1; ay <= 1; ay += 2) {
                if (kind == V3D_MESH_BIKE) {
                    emit_untex_box(&g_opaque_vb, bcx + fx * (w_off_y * (float)ay), bcy + fy * (w_off_y * (float)ay),
                                   z_car + w_rad, r3, f3, u3, w_thk, w_rad, w_rad, tire_col, 0, 1.0f);
                } else {
                    for (int ax = -1; ax <= 1; ax += 2) {
                        emit_untex_box(&g_opaque_vb,
                                       bcx + rx * (w_off_x * (float)ax) + fx * (w_off_y * (float)ay),
                                       bcy + ry * (w_off_x * (float)ax) + fy * (w_off_y * (float)ay),
                                       z_car + w_rad, r3, f3, u3, w_thk, w_rad, w_rad, tire_col, 0, 1.0f);
                    }
                }
            }
        }

        /* Emissive 3D headlights, taillights & flashing police siren strobes */
        if (is_car && dist2 < 1400.0f * 1400.0f) {
            float hw = bw * 0.68f, hh = bl + 0.30f;
            float fz = z_car + 4.5f;
            int has_siren = (MEM16(car_va + 0xEEu) != 0);
            if (ctx->lighting_mode > JOYRIDE_LIGHT_DAY || has_siren) {
                float r3[3] = { rx, ry, 0.0f }, f3[3] = { fx, fy, 0.0f }, u3[3] = { 0.0f, 0.0f, 1.0f };
                if (ctx->lighting_mode > JOYRIDE_LIGHT_DAY) {
                    /* Warm front headlights */
                    for (int s = -1; s <= 1; s += 2) {
                        emit_untex_box(&g_blend_vb,
                                       bcx + fx * hh + rx * (hw * (float)s),
                                       bcy + fy * hh + ry * (hw * (float)s),
                                       fz, r3, f3, u3, 1.7f, 0.8f, 1.1f,
                                       pack_rgba(255, 245, 200, 255), JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.94f);
                        /* Red rear taillights */
                        emit_untex_box(&g_blend_vb,
                                       bcx - fx * hh + rx * (hw * (float)s),
                                       bcy - fy * hh + ry * (hw * (float)s),
                                       fz, r3, f3, u3, 1.6f, 0.8f, 1.0f,
                                       pack_rgba(255, 38, 28, 255), JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.92f);
                    }
                    if (dist2 < 900.0f * 900.0f) {
                        float hint = (ctx->lighting_mode == JOYRIDE_LIGHT_NIGHT) ? 1.10f : 0.65f;
                        add_v3d_light(ctx->fs_ubo,
                                      bcx + fx * (hh + 42.0f), bcy + fy * (hh + 42.0f), z_up + 10.0f,
                                      185.0f, 1.0f, 0.93f, 0.72f, hint);
                        if (spr_va == ctx->player_car_spr) {
                            add_v3d_light(ctx->fs_ubo,
                                          bcx + fx * (hh + 125.0f), bcy + fy * (hh + 125.0f), z_up + 12.0f,
                                          230.0f, 1.0f, 0.92f, 0.70f, hint * 0.85f);
                        }
                    }
                }
                if (has_siren) {
                    int ph = (int)((ctx->now_ms / 110u) & 1u);
                    float rz_top = z_car + ((m && m->roof_z > 1.0f) ? (m->roof_z + 1.0f) : 13.8f);
                    emit_untex_box(&g_blend_vb,
                                   bcx + rx * 4.2f, bcy + ry * 4.2f, rz_top, r3, f3, u3, 2.8f, 2.0f, 1.6f,
                                   ph ? pack_rgba(255, 35, 35, 255) : pack_rgba(40, 110, 255, 255),
                                   JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.95f);
                    emit_untex_box(&g_blend_vb,
                                   bcx - rx * 4.2f, bcy - ry * 4.2f, rz_top, r3, f3, u3, 2.8f, 2.0f, 1.6f,
                                   ph ? pack_rgba(40, 110, 255, 255) : pack_rgba(255, 35, 35, 255),
                                   JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.95f);
                    if (dist2 < 1000.0f * 1000.0f) {
                        add_v3d_light(ctx->fs_ubo, bcx, bcy, rz_top + 6.0f, 210.0f,
                                      ph ? 1.0f : 0.18f, 0.22f, ph ? 0.18f : 1.0f, 1.15f);
                    }
                }
            }
        }
        return;
    }

    /* 4. Pedestrians (3dSen 3D pixel-relief upright figures when alive, flat on asphalt when dead) */
    if (is_ped) {
        if (ped_dead) {
            emit_flat_sprite_quad(&g_opaque_vb, wx, wy, z_up + 0.65f, ang_rad, w, h, tex_va,
                                  page_slot, pal_slot, JOYRIDE_V3D_KEYED, 0.85f, 1.0f);
            return;
        }
        const vox_mesh_t *m = get_voxel_mesh(tex_va, w, h, V3D_MESH_RELIEF);
        float pw_world = clampf((float)w * 1.15f, 14.0f, 24.0f);
        float ph_world = clampf((float)h * 1.25f, 18.0f, 24.0f);
        /* Face camera horizontally while preserving chunky 3.2-unit 3dSen extruded depth */
        emit_relief_instance(m, wx, wy, z_up, pw_world, ph_world, 3.4f,
                             g_cam_right[0], g_cam_right[1], -ctx->fwd_x, -ctx->fwd_y,
                             page_slot, pal_slot, 0u);
        emit_ground_shadow(wx, wy, z_up, pw_world * 0.36f, pw_world * 0.28f, 0.0f, 1.0f, 0.38f);
        return;
    }

    /* 5. Street props, crates, pickups, projectiles, fire & explosions */
    if (w >= 14 && w <= 34 && h >= 14 && h <= 34 && abs(w - h) <= 6 && z_up < 8.0f && z_up > -8.0f) {
        /* Solid street crate / box / phone booth base */
        const vox_mesh_t *m = get_voxel_mesh(tex_va, w, h, V3D_MESH_CRATE);
        emit_voxel_instance(m, wx, wy, z_up, sin_a, cos_a, page_slot, pal_slot, 1.0f);
        emit_ground_shadow(wx, wy, z_up, (float)w * 0.52f, (float)h * 0.52f, sin_a, cos_a, 0.34f);
    } else if (w <= 22 && h <= 22 && z_up >= -4.0f && z_up <= 18.0f) {
        /* Bobbing 3dSen extruded arcade pickup / street hydrant / bollard */
        const vox_mesh_t *m = get_voxel_mesh(tex_va, w, h, V3D_MESH_RELIEF);
        float bob = 2.0f + 1.5f * sinf((float)ctx->now_ms * 0.005f + wx * 0.03f);
        float spin = (float)ctx->now_ms * 0.0022f + (wx + wy) * 0.01f;
        float srx = cosf(spin), sry = sinf(spin);
        float sfx = -sry, sfy = srx;
        emit_relief_instance(m, wx, wy, z_up + bob, (float)w * 1.15f, (float)h * 1.15f, 3.0f,
                             srx, sry, sfx, sfy, page_slot, pal_slot, 0u);
        emit_ground_shadow(wx, wy, z_up, (float)w * 0.36f, (float)w * 0.36f, 0.0f, 1.0f, 0.30f);
    } else {
        /* Explosions, fire plumes, smoke, rockets, large effects -> glowing upright billboard */
        float sz_w = clampf((float)w * 1.25f, 10.0f, 72.0f);
        float sz_h = clampf((float)h * 1.25f, 10.0f, 72.0f);
        emit_upright_billboard(&g_blend_vb, wx, wy, z_up, sz_w, sz_h, tex_va, w, h,
                               page_slot, pal_slot,
                               JOYRIDE_V3D_KEYED | JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 1.05f, 0.92f);
        if (w >= 20 && ctx->lighting_mode > JOYRIDE_LIGHT_DAY && dist2 < 1100.0f * 1100.0f) {
            add_v3d_light(ctx->fs_ubo, wx, wy, z_up + sz_h * 0.45f, 200.0f, 1.0f, 0.52f, 0.14f, 1.25f);
        }
    }
}

static void traverse_sprite_bst(const spr_ctx_t *ctx, uint32_t root_node) {
    if (!valid_va(root_node)) return;
    uint32_t stack[512];
    int sp = 0, visited = 0;
    uint32_t cur = root_node;
    while ((valid_va(cur) || sp > 0) && visited < 2048) {
        while (valid_va(cur) && sp < 512) {
            stack[sp++] = cur;
            cur = MEM32(cur + 8u);
        }
        if (sp <= 0) break;
        uint32_t node = stack[--sp];
        visited++;
        uint32_t spr_va = MEM32(node + 0u);
        if (valid_va(spr_va)) {
            float xyz[3], ang_rad = 0.0f;
            if (!joyride_smooth_sprite_pose(spr_va, xyz, &ang_rad)) {
                xyz[0] = (float)(int32_t)MEM32(spr_va + 0u) / 65536.0f;
                xyz[1] = (float)(int32_t)MEM32(spr_va + 4u) / 65536.0f;
                xyz[2] = (float)(int32_t)MEM32(spr_va + 8u) / 65536.0f;
                ang_rad = (float)(MEM16(spr_va + 0x18u) & 0x3FFu) * (6.28318530718f / 1024.0f);
            }
            int is_car = (spr_va >= 0x4BE248u && spr_va < 0x4BE248u + 400u * 688u &&
                          ((spr_va - 0x4BE248u) % 688u) == 0x250u);
            emit_one_sprite(ctx, spr_va, xyz[0], xyz[1], xyz[2], ang_rad, 0, is_car);

            /* Attached child sprites (+0x50), matching sub_0047C050 transform */
            uint32_t child = MEM32(spr_va + 0x50u);
            float pa_s = sinf(ang_rad), pa_c = cosf(ang_rad);
            for (int ci = 0; ci < 16 && valid_va(child); ci++) {
                float lx = (float)(int32_t)MEM32(child + 0u) / 65536.0f;
                float ly = (float)(int32_t)MEM32(child + 4u) / 65536.0f;
                float lz = (float)(int32_t)MEM32(child + 8u) / 65536.0f;
                float la = (float)(MEM16(child + 0x18u) & 0x3FFu) * (6.28318530718f / 1024.0f);
                float cwx = xyz[0] + (lx * pa_c - ly * pa_s);
                float cwy = xyz[1] - (ly * pa_c + lx * pa_s);
                float cwz = xyz[2] - lz;
                emit_one_sprite(ctx, child, cwx, cwy, cwz, wrap_pi(ang_rad + la), 1, is_car);
                child = MEM32(child + 0x50u);
            }
        }
        cur = MEM32(node + 0x0Cu);
    }
}

/* ---- main per-frame 3D scene builder ------------------------------------- */

int joyride_view3d_build(int sw, int sh,
                         const joyride_v3d_vert_t **opaque_out, int *n_opaque_out,
                         const joyride_v3d_vert_t **blend_out,  int *n_blend_out,
                         float mvp_col_major[16], joyride_v3d_fs_ubo_t *fs_ubo) {
    if (!joyride_view3d_active() || sw <= 0 || sh <= 0) return 0;

    uint32_t col_base        = MEM32(0x5C1C1Cu);
    uint32_t col_data        = MEM32(0x5C2C70u);
    uint32_t blk_base        = MEM32(0x5C0BFCu);
    uint32_t tile_pages_base = MEM32(0x78C110u);
    if (!valid_va(col_base) || !valid_va(col_data) || !valid_va(blk_base) || !valid_va(tile_pages_base))
        return 0;

    /* Detect city / map / pointer reload and invalidate chunk & voxel caches */
    char city_now[64] = { 0 };
    for (int i = 0; i < 63; i++) {
        city_now[i] = (char)MEM8(0x6B3E88u + (uint32_t)i);
        if (!city_now[i]) break;
    }
    if (strcmp(city_now, g_chunk_city) != 0 ||
        tile_pages_base != g_chunk_tile_base ||
        blk_base != g_chunk_blk_base) {
        snprintf(g_chunk_city, sizeof g_chunk_city, "%s", city_now);
        g_chunk_tile_base = tile_pages_base;
        g_chunk_blk_base  = blk_base;
        invalidate_all_chunks();
        for (int i = 0; i < VOX_CACHE_SZ; i++) g_vox_cache[i].tex_va = 0;
        g_cam_inited = 0;
    }

    uint64_t now_ms = SDL_GetTicks();
    float dt = g_last_cam_ms ? (float)(now_ms - g_last_cam_ms) * 0.001f : 0.016f;
    if (dt < 0.001f) dt = 0.001f;
    if (dt > 0.10f)  dt = 0.10f;
    g_last_cam_ms = now_ms;
    g_vox_frame_stamp++;

    /* 1. Read 60-FPS interpolated player position & heading */
    uint32_t rec = 0x74F160u + (MEM32(0x74F83Cu) & 3u) * 444u;
    uint32_t pstate = MEM32(rec + 0xA4u);
    uint32_t pid = MEM32(rec + 0xA8u) & 0xFFFFu;
    int on_foot = (pstate == 2u);
    uint32_t player_ped_spr = (on_foot && pid < 512u)  ? (0x7284E0u + pid * 256u + 0x90u)  : 0u;
    uint32_t player_car_spr = (!on_foot && pid < 400u) ? (0x4BE248u + pid * 688u + 0x250u) : 0u;
    uint32_t focus_spr = on_foot ? player_ped_spr : player_car_spr;

    float pxyz[3] = { 0.0f, 0.0f, 255.0f };
    float p_ang = 0.0f;
    if (focus_spr && joyride_smooth_sprite_pose(focus_spr, pxyz, &p_ang)) {
        /* 60-FPS interpolated pose ready */
    } else if (player_ped_spr) {
        pxyz[0] = (float)(int32_t)MEM32(player_ped_spr + 0u) / 65536.0f;
        pxyz[1] = (float)(int32_t)MEM32(player_ped_spr + 4u) / 65536.0f;
        pxyz[2] = (float)(int32_t)MEM32(player_ped_spr + 8u) / 65536.0f;
        p_ang   = (float)(MEM16(player_ped_spr + 0x18u) & 0x3FFu) * (6.28318530718f / 1024.0f);
    } else if (player_car_spr) {
        pxyz[0] = (float)(int32_t)MEM32(player_car_spr + 0u) / 65536.0f;
        pxyz[1] = (float)(int32_t)MEM32(player_car_spr + 4u) / 65536.0f;
        pxyz[2] = (float)(int32_t)MEM32(player_car_spr + 8u) / 65536.0f;
        p_ang   = (float)(MEM16(player_car_spr + 0x18u) & 0x3FFu) * (6.28318530718f / 1024.0f);
    } else {
        pxyz[0] = (float)(int32_t)MEM32(rec + 0x1Cu);
        pxyz[1] = (float)(int32_t)MEM32(rec + 0x20u);
        pxyz[2] = 255.0f;
        p_ang   = 0.0f;
    }

    float px = pxyz[0], py = pxyz[1], pz_up = 256.0f - pxyz[2];
    float speed = g_prev_pvalid ? hypotf(px - g_prev_px, py - g_prev_py) / dt : 0.0f;
    if (speed > 2000.0f) speed = 0.0f;
    if (on_foot && speed > 18.0f) g_walk_phase += dt * 11.5f;
    g_prev_px = px; g_prev_py = py; g_prev_pvalid = 1;

    /* 2. Update 3rd-Person Chase / 1st-Person Street & Hood Camera */
    int is_first = (joyride_cfg.view3d == JOYRIDE_VIEW_FIRST);
    if (!g_cam_inited || g_last_view_mode != joyride_cfg.view3d) {
        g_cam_yaw = p_ang;
        g_yaw_offset = 0.0f;
        g_pitch_offset = 0.0f;
        g_cam_inited = 1;
        g_last_view_mode = joyride_cfg.view3d;
    }

    float view_yaw = 0.0f, view_pitch = 0.0f;
    float des_cam[3];

    if (on_foot) {
        /* On foot: yaw stays stable under right-stick control (gently follows heading if keyboard-only) */
        if (now_ms - g_last_look_ms > 2000u && !joyride_pad_connected()) {
            float d = wrap_pi(p_ang - g_cam_yaw);
            g_cam_yaw = wrap_pi(g_cam_yaw + d * clampf(dt * 7.5f, 0.0f, 1.0f));
        }
        view_yaw = wrap_pi(g_cam_yaw + g_yaw_offset);
        if (is_first) {
            view_pitch = clampf(g_pitch_offset, -0.72f, 0.82f);
            float fx = sinf(view_yaw), fy = cosf(view_yaw);
            des_cam[0] = px + fx * 3.5f;
            des_cam[1] = py + fy * 3.5f;
            des_cam[2] = pz_up + 20.5f + sinf(g_walk_phase * 2.0f) * (speed > 20.0f ? 0.55f : 0.0f);
        } else {
            float zf = clampf(1.0f / joyride_zoom_level(), 0.65f, 1.65f);
            view_pitch = clampf(-0.22f + g_pitch_offset, -0.75f, 0.45f);
            float fx = sinf(view_yaw), fy = cosf(view_yaw);
            float dist = 68.0f * zf;
            float cam_h = 28.0f * zf;
            float anchor[3] = { px, py, pz_up + 15.0f };
            des_cam[0] = anchor[0] - fx * dist;
            des_cam[1] = anchor[1] - fy * dist;
            des_cam[2] = anchor[2] + cam_h;
            /* Wall-collision raycast pull-in */
            for (int s = 1; s <= 12; s++) {
                float t = (float)s / 12.0f;
                float tx = anchor[0] + (des_cam[0] - anchor[0]) * t;
                float ty = anchor[1] + (des_cam[1] - anchor[1]) * t;
                float tz = anchor[2] + (des_cam[2] - anchor[2]) * t;
                if (cmp_is_solid_at_world(tx, ty, tz, col_base, col_data, blk_base)) {
                    float safe_t = ((float)(s - 1) / 12.0f);
                    if (safe_t < 0.22f) safe_t = 0.22f;
                    des_cam[0] = anchor[0] + (des_cam[0] - anchor[0]) * safe_t;
                    des_cam[1] = anchor[1] + (des_cam[1] - anchor[1]) * safe_t;
                    des_cam[2] = anchor[2] + (des_cam[2] - anchor[2]) * safe_t;
                    break;
                }
            }
        }
    } else {
        /* Driving: spring-damped chase camera or dashboard/hood mount */
        float yaw_slew = is_first ? 16.0f : (speed > 25.0f ? 7.2f : 4.2f);
        float d = wrap_pi(p_ang - g_cam_yaw);
        g_cam_yaw = wrap_pi(g_cam_yaw + d * clampf(dt * yaw_slew, 0.0f, 1.0f));
        if (now_ms - g_last_look_ms > (is_first ? 450u : 1100u) && (speed > 22.0f || is_first)) {
            float rec_rate = is_first ? 7.5f : 3.5f;
            g_yaw_offset *= expf(-dt * rec_rate);
            g_pitch_offset *= expf(-dt * rec_rate);
            if (fabsf(g_yaw_offset) < 0.004f) g_yaw_offset = 0.0f;
            if (fabsf(g_pitch_offset) < 0.004f) g_pitch_offset = 0.0f;
        }
        view_yaw = wrap_pi(g_cam_yaw + g_yaw_offset);
        if (is_first) {
            /* Hood / Roofline cam: dynamically perched above the active vehicle's actual roof_z
             * and slightly forward near the windshield so the 3dSen voxel hood shows in lower frame */
            float roof_z = 12.8f, half_l = 22.0f;
            if (player_car_spr) {
                uint32_t dsc = MEM32(player_car_spr + 0x48u);
                if (valid_va(dsc)) {
                    int cw = (int)MEM8(dsc + 0u), ch = (int)MEM8(dsc + 1u);
                    uint32_t tva = MEM32(dsc + 8u);
                    int is_tk = (pid < 400u && MEM16(0x4BE248u + pid * 688u + 0x22u) == 0x25u);
                    uint8_t ckind = (ch >= 70 || is_tk) ? V3D_MESH_HEAVY
                                  : (cw <= 18)          ? V3D_MESH_BIKE
                                                        : V3D_MESH_CAR;
                    if (valid_va(tva)) {
                        const vox_mesh_t *cm = get_voxel_mesh(tva, cw, ch, ckind);
                        if (cm && cm->roof_z > 1.0f) {
                            roof_z = cm->roof_z;
                            if (cm->half_l > 4.0f) half_l = cm->half_l;
                        }
                    }
                }
            }
            float eye_z = roof_z + 2.8f;
            float cfx = sinf(p_ang), cfy = cosf(p_ang);
            view_pitch = clampf(-0.08f + g_pitch_offset, -0.50f, 0.55f);
            des_cam[0] = px + cfx * (half_l * 0.22f);
            des_cam[1] = py + cfy * (half_l * 0.22f);
            des_cam[2] = pz_up + eye_z;
        } else {
            float zf = clampf(1.0f / joyride_zoom_level(), 0.65f, 1.65f);
            float spd_pull = clampf(speed / 450.0f, 0.0f, 1.0f) * 22.0f;
            float dist = (102.0f + spd_pull) * zf;
            float cam_h = (34.0f + spd_pull * 0.25f) * zf;
            view_pitch = clampf(-0.24f + g_pitch_offset, -0.72f, 0.42f);
            float fx = sinf(view_yaw), fy = cosf(view_yaw);
            float anchor[3] = { px, py, pz_up + 13.0f };
            des_cam[0] = anchor[0] - fx * dist;
            des_cam[1] = anchor[1] - fy * dist;
            des_cam[2] = anchor[2] + cam_h;
            for (int s = 1; s <= 12; s++) {
                float t = (float)s / 12.0f;
                float tx = anchor[0] + (des_cam[0] - anchor[0]) * t;
                float ty = anchor[1] + (des_cam[1] - anchor[1]) * t;
                float tz = anchor[2] + (des_cam[2] - anchor[2]) * t;
                if (cmp_is_solid_at_world(tx, ty, tz, col_base, col_data, blk_base)) {
                    float safe_t = ((float)(s - 1) / 12.0f);
                    if (safe_t < 0.24f) safe_t = 0.24f;
                    des_cam[0] = anchor[0] + (des_cam[0] - anchor[0]) * safe_t;
                    des_cam[1] = anchor[1] + (des_cam[1] - anchor[1]) * safe_t;
                    des_cam[2] = anchor[2] + (des_cam[2] - anchor[2]) * safe_t;
                    break;
                }
            }
        }
    }

    g_cam_pos[0] = des_cam[0];
    g_cam_pos[1] = des_cam[1];
    g_cam_pos[2] = des_cam[2];

    /* 3. Build Camera Orthonormal Basis & Metal Perspective Matrix */
    float fx = sinf(view_yaw), fy = cosf(view_yaw);
    float cp = cosf(view_pitch), sp = sinf(view_pitch);
    g_cam_fwd[0]   = fx * cp;  g_cam_fwd[1]   = fy * cp;  g_cam_fwd[2]   = sp;
    g_cam_right[0] = -fy;      g_cam_right[1] = fx;       g_cam_right[2] = 0.0f;
    g_cam_up[0]    = -fx * sp; g_cam_up[1]    = -fy * sp; g_cam_up[2]    = cp;

    float aspect = (float)sw / (float)sh;
    float fov_y = is_first ? (68.0f * (float)M_PI / 180.0f) : (58.0f * (float)M_PI / 180.0f);
    float f = 1.0f / tanf(0.5f * fov_y);
    float sx = f / aspect, sy = f;
    float A = V3D_ZFAR / (V3D_ZFAR - V3D_ZNEAR);
    float B = -(V3D_ZNEAR * V3D_ZFAR) / (V3D_ZFAR - V3D_ZNEAR);

    float tx = -(g_cam_right[0] * g_cam_pos[0] + g_cam_right[1] * g_cam_pos[1] + g_cam_right[2] * g_cam_pos[2]);
    float ty = -(g_cam_up[0]    * g_cam_pos[0] + g_cam_up[1]    * g_cam_pos[1] + g_cam_up[2]    * g_cam_pos[2]);
    float tz = -(g_cam_fwd[0]   * g_cam_pos[0] + g_cam_fwd[1]   * g_cam_pos[1] + g_cam_fwd[2]   * g_cam_pos[2]);

    /* Column-major 4x4 matrix matching Metal float4x4 * float4(x, y, z, 1) */
    g_mvp[0]  = sx * g_cam_right[0]; g_mvp[4]  = sx * g_cam_right[1]; g_mvp[8]  = sx * g_cam_right[2]; g_mvp[12] = sx * tx;
    g_mvp[1]  = sy * g_cam_up[0];    g_mvp[5]  = sy * g_cam_up[1];    g_mvp[9]  = sy * g_cam_up[2];    g_mvp[13] = sy * ty;
    g_mvp[2]  = A  * g_cam_fwd[0];   g_mvp[6]  = A  * g_cam_fwd[1];   g_mvp[10] = A  * g_cam_fwd[2];   g_mvp[14] = A  * tz + B;
    g_mvp[3]  = g_cam_fwd[0];        g_mvp[7]  = g_cam_fwd[1];        g_mvp[11] = g_cam_fwd[2];        g_mvp[15] = tz;
    g_mvp_valid = 1;
    memcpy(mvp_col_major, g_mvp, sizeof g_mvp);

    /* 4. Atmospheric Sky & Fog Uniforms (Day / Dusk / Night) */
    memset(fs_ubo, 0, sizeof *fs_ubo);
    int lmode = joyride_cfg.lighting;
    if (lmode == JOYRIDE_LIGHT_NIGHT) {
        fs_ubo->sky_top[0] = 0.03f; fs_ubo->sky_top[1] = 0.05f; fs_ubo->sky_top[2] = 0.14f; fs_ubo->sky_top[3] = 2.0f;
        fs_ubo->sky_hor[0] = 0.10f; fs_ubo->sky_hor[1] = 0.13f; fs_ubo->sky_hor[2] = 0.25f; fs_ubo->sky_hor[3] = (float)now_ms * 0.001f;
        fs_ubo->cam_pos[3] = 0.42f;
    } else if (lmode == JOYRIDE_LIGHT_DUSK) {
        fs_ubo->sky_top[0] = 0.22f; fs_ubo->sky_top[1] = 0.19f; fs_ubo->sky_top[2] = 0.42f; fs_ubo->sky_top[3] = 1.0f;
        fs_ubo->sky_hor[0] = 0.86f; fs_ubo->sky_hor[1] = 0.46f; fs_ubo->sky_hor[2] = 0.34f; fs_ubo->sky_hor[3] = (float)now_ms * 0.001f;
        fs_ubo->cam_pos[3] = 0.72f;
    } else {
        fs_ubo->sky_top[0] = 0.24f; fs_ubo->sky_top[1] = 0.56f; fs_ubo->sky_top[2] = 0.90f; fs_ubo->sky_top[3] = 0.0f;
        fs_ubo->sky_hor[0] = 0.68f; fs_ubo->sky_hor[1] = 0.82f; fs_ubo->sky_hor[2] = 0.95f; fs_ubo->sky_hor[3] = (float)now_ms * 0.001f;
        fs_ubo->cam_pos[3] = 1.00f;
    }
    fs_ubo->fog_prm[0] = 1450.0f;
    fs_ubo->fog_prm[1] = 2850.0f;
    fs_ubo->fog_prm[2] = joyride_texfilter ? (float)joyride_cfg.filter : 0.0f;
    fs_ubo->fog_prm[3] = 0.0f;
    fs_ubo->cam_pos[0] = g_cam_pos[0];
    fs_ubo->cam_pos[1] = g_cam_pos[1];
    fs_ubo->cam_pos[2] = g_cam_pos[2];

    if (lmode > JOYRIDE_LIGHT_DAY) {
        add_v3d_light(fs_ubo, px, py, pz_up + 22.0f, 195.0f, 1.0f, 0.90f, 0.72f,
                      lmode == JOYRIDE_LIGHT_NIGHT ? 0.62f : 0.42f);
    }

    /* 5. Gather Frustum-Culled 8x8 City Chunks */
    g_opaque_vb.n = 0;
    g_blend_vb.n  = 0;

    int cam_bx = (int)floorf(g_cam_pos[0] / 64.0f);
    int cam_by = (int)floorf(g_cam_pos[1] / 64.0f);
    int cmin_x = (cam_bx - V3D_VIEW_BLOCKS) / V3D_CHUNK_SZ;
    int cmax_x = (cam_bx + V3D_VIEW_BLOCKS) / V3D_CHUNK_SZ;
    int cmin_y = (cam_by - V3D_VIEW_BLOCKS) / V3D_CHUNK_SZ;
    int cmax_y = (cam_by + V3D_VIEW_BLOCKS) / V3D_CHUNK_SZ;
    if (cmin_x < 0) cmin_x = 0;
    if (cmax_x >= V3D_CHUNKS_SIDE) cmax_x = V3D_CHUNKS_SIDE - 1;
    if (cmin_y < 0) cmin_y = 0;
    if (cmax_y >= V3D_CHUNKS_SIDE) cmax_y = V3D_CHUNKS_SIDE - 1;

    uint32_t last_pva = ~0u, last_ps = 0, last_palva = ~0u, last_pals = 0;
    float max_dist = (float)(V3D_VIEW_BLOCKS + V3D_CHUNK_SZ) * 64.0f;

    for (int cy = cmin_y; cy <= cmax_y; cy++) {
        float ch_cy = ((float)cy + 0.5f) * (float)(V3D_CHUNK_SZ * 64);
        for (int cx = cmin_x; cx <= cmax_x; cx++) {
            float ch_cx = ((float)cx + 0.5f) * (float)(V3D_CHUNK_SZ * 64);
            float dx = ch_cx - g_cam_pos[0], dy = ch_cy - g_cam_pos[1];
            float d2 = dx * dx + dy * dy;
            if (d2 > max_dist * max_dist) continue;
            /* Coarse horizontal frustum cull with generous chunk-radius margin (365 units) */
            float dot_f = dx * fx + dy * fy;
            if (dot_f < -420.0f) continue;
            if (dot_f > 420.0f) {
                float side = fabsf(dx * g_cam_right[0] + dy * g_cam_right[1]);
                if (side > dot_f * (aspect * 1.12f) + 460.0f) continue;
            }

            city_chunk_t *ch = &g_chunks[cy * V3D_CHUNKS_SIDE + cx];
            uint64_t h = hash_chunk_blocks(cx, cy, col_base, col_data, blk_base);
            if (!ch->valid || ch->hash != h) {
                rebuild_city_chunk(ch, cx, cy, h, col_base, col_data, blk_base, tile_pages_base);
            }
            if (ch->n <= 0 || !vb_reserve(&g_opaque_vb, ch->n)) continue;

            joyride_v3d_vert_t *dst = g_opaque_vb.v + g_opaque_vb.n;
            const chunk_vert_t *src = ch->v;
            int cnt = ch->n;
            for (int i = 0; i < cnt; i++) {
                uint32_t pva = src[i].page_va;
                uint32_t palva = src[i].pal_va;
                uint32_t ps = (pva == last_pva) ? last_ps : (last_pva = pva, last_ps = joyride_tex_page_slot(pva));
                uint32_t pls = (palva == last_palva) ? last_pals : (last_palva = palva, last_pals = joyride_tex_pal_slot(palva));
                dst[i] = (joyride_v3d_vert_t){
                    src[i].x, src[i].y, src[i].z,
                    src[i].u, src[i].v,
                    src[i].tlo_x, src[i].tlo_y, src[i].thi_x, src[i].thi_y,
                    ps, pls, src[i].mode, src[i].shade, 1.0f
                };
            }
            g_opaque_vb.n += cnt;
        }
    }

    /* 6. Horizon Ocean Plane beneath coastlines at z_up = -64.4f */
    {
        uint32_t water_col = (lmode == JOYRIDE_LIGHT_NIGHT) ? pack_rgba(14, 28, 52, 255)
                           : (lmode == JOYRIDE_LIGHT_DUSK)  ? pack_rgba(44, 58, 92, 255)
                                                            : pack_rgba(32, 92, 148, 255);
        float hr = V3D_ZFAR * 0.96f;
        float wz = -64.4f;
        joyride_v3d_vert_t wq[4] = {
            { g_cam_pos[0] - hr, g_cam_pos[1] - hr, wz, 0, 0, 0, 0, 0, 0, 0, water_col, JOYRIDE_V3D_UNTEX, 1.0f, 1.0f },
            { g_cam_pos[0] + hr, g_cam_pos[1] - hr, wz, 0, 0, 0, 0, 0, 0, 0, water_col, JOYRIDE_V3D_UNTEX, 1.0f, 1.0f },
            { g_cam_pos[0] + hr, g_cam_pos[1] + hr, wz, 0, 0, 0, 0, 0, 0, 0, water_col, JOYRIDE_V3D_UNTEX, 1.0f, 1.0f },
            { g_cam_pos[0] - hr, g_cam_pos[1] + hr, wz, 0, 0, 0, 0, 0, 0, 0, water_col, JOYRIDE_V3D_UNTEX, 1.0f, 1.0f },
        };
        vb_quad(&g_opaque_vb, wq);
    }

    /* 7. Traverse Active World Sprite BSTs (Levels 5..0) for 3dSen Voxel Entities */
    spr_ctx_t sctx = {
        .player_ped_spr = player_ped_spr,
        .player_car_spr = player_car_spr,
        .is_first_person = is_first,
        .lighting_mode = lmode,
        .now_ms = now_ms,
        .cam_x = g_cam_pos[0], .cam_y = g_cam_pos[1], .cam_z = g_cam_pos[2],
        .fwd_x = fx, .fwd_y = fy,
        .fs_ubo = fs_ubo,
    };
    for (int L = 5; L >= 0; L--) {
        uint32_t tree = MEM32(0x774EC8u + (uint32_t)L * 4u);
        if (!valid_va(tree)) continue;
        uint32_t root = MEM32(tree + 0x0Cu);
        if (valid_va(root)) traverse_sprite_bst(&sctx, root);
    }

    /* 8. Flying 3D Firebombs / Molotovs (from gta1_plus.c) */
    {
        joyride_firebomb_vis_t fb[8];
        int nf = joyride_gta1_flying_firebombs(fb, 8);
        float rx3[3] = { g_cam_right[0], g_cam_right[1], 0.0f };
        float ry3[3] = { fx, fy, 0.0f };
        float rz3[3] = { 0.0f, 0.0f, 1.0f };
        for (int i = 0; i < nf; i++) {
            float bz = (256.0f - fb[i].wz) + fb[i].lift_px * 1.4f + 4.0f;
            emit_untex_box(&g_blend_vb, fb[i].wx, fb[i].wy, bz, rx3, ry3, rz3,
                           3.5f, 3.5f, 4.5f, pack_rgba(255, 145, 25, 255),
                           JOYRIDE_V3D_EMISSIVE | JOYRIDE_V3D_BLEND, 0.95f);
            add_v3d_light(fs_ubo, fb[i].wx, fb[i].wy, bz, 150.0f, 1.0f, 0.55f, 0.12f, 1.1f);
        }
    }

    /* 9. 1st-Person 3dSen Voxel Weapon Viewmodel */
    if (is_first && on_foot) {
        emit_fps_weapon_viewmodel(rec, now_ms);
    }

    *opaque_out   = g_opaque_vb.v;
    *n_opaque_out = g_opaque_vb.n;
    *blend_out    = g_blend_vb.v;
    *n_blend_out  = g_blend_vb.n;
    return 1;
}
