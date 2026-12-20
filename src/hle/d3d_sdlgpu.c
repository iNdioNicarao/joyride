/*
 * d3d_sdlgpu.c - Direct3D's drawing on the GPU through SDL_GPU, at the
 * screen's resolution: the renderer pcrecomp's d3d_gpu.h describes, in place
 * of its software rasteriser (d3d_raster.c). GTA2 draws everything through
 * Direct3D 6 (its lifted d3ddll.dll), in screen space: the same triangles,
 * drawn into a texture as big as the window, are the game at any
 * resolution. Its Metal counterpart (d3d_metal.m) showed the way; the
 * shading is the same (shaders/d3d.frag).
 *
 * A surface Direct3D draws into gets a texture at the output scale (its
 * `gpu` record: struct gs). The surface's memory is then the CPU's layer:
 * when the GPU last agreed with it, a copy was kept, and before the GPU
 * draws into it or shows it whatever the CPU changed since goes up (scaled)
 * over the GPU's picture. Nothing comes back down: GTA2 locks its back
 * buffer twice a frame and writes nothing (measured: 0 pixels, in play and
 * in the menus), so a frame stays at full resolution. What the CPU does
 * write over the GPU's picture (the credits' text, blitted every frame) is
 * told apart by blanking the memory first (blank()). A flip swaps the
 * textures with the pixels, and the presenter shows the front's
 * (joyride_d3d_picture).
 *
 * A texture surface gets a BGRA texture of d3d_raster.c's ARGB cache (which
 * d3d.c brings up to date for every draw) and one of its colour-key map,
 * sent up again when the surface changes.
 *
 * Triangles collect in a batch for one target, in runs of one state;
 * they go out (a copy pass, then a render pass) at the end of a scene,
 * before DirectDraw touches a surface, at a flip, or when the target
 * changes.
 *
 * Not here yet: the z-buffer (GTA2 has none), lines (none either).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "win32hle.h"
#include "ddraw_int.h"
#include "d3d_gpu.h"
#include "joyride_hle.h"

#ifndef JOYRIDE_GPU_FILTER                                  /* built without glslc/MSL: no shaders, no GPU Direct3D */
int joyride_d3d_gpu_enable(SDL_GPUDevice *dev) { (void)dev; return 0; }
void joyride_d3d_scale(float s) { (void)s; }
SDL_GPUTexture *joyride_d3d_picture(SDL_GPUCommandBuffer *cmd, int *w, int *h) { (void)cmd; (void)w; (void)h; return NULL; }
#else
#ifdef __APPLE__
#include "shaders_msl.h"
#else
static const uint32_t k_d3d_vs[] =
#include "d3d.vert.h"
;
static const uint32_t k_d3d_fs[] =
#include "d3d.frag.h"
;
#endif

typedef struct { float p[4], dif[4], spec[4], uv[4]; } gvert;
typedef struct { int32_t a[4], b[4], c[4], d[4]; float tf[4], fogc[4]; } guni;

typedef struct gs {
    /* as a target */
    SDL_GPUTexture *tex;
    int tw, th;                     /* its size: the surface's, scaled */
    uint8_t *mem;                   /* the surface's memory when the GPU last agreed with it */
    int mem_pitch, mem_rows;
    int mem_lo, mem_hi;             /* mem's rows kept; the others BLANK */
    int drawn;                      /* the GPU drew into it since its memory was last blanked */
    /* as a texture */
    SDL_GPUTexture *ttex, *ktex;
    uint32_t ttex_gen;
    int ttw, tth;
    int ttex_src_w, ttex_src_h;
} gs;

static SDL_GPUDevice *g_dev;
static SDL_GPUGraphicsPipeline *g_pipe[2][14][14];      /* [blend][src][dst]; [0][0][0]: no blending */
static SDL_GPUSampler *g_samp;
static SDL_GPUTexture *g_white, *g_nokey;               /* for a draw without a texture */
static int g_tried, g_ok;

/* the batch */
#define MAXV 196608
typedef struct { surf_t *tex; guni u; int pipe_b, pipe_s, pipe_d; SDL_Rect sc; int first, count; } seg;
#define MAXSEG 8192
static gvert g_v[MAXV];
static int g_nv;
static seg g_seg[MAXSEG];
static int g_nseg;
static surf_t *g_target;                                /* the batch's */
static surf_t *g_front;                                 /* the last flip's front */

static int g_out_w = 1920, g_out_h = 1080;              /* the output's size: a surface is drawn to fit it */
static float g_scale = 1.0f;                            /* the target being drawn: output pixels a surface pixel */

static float fit(const surf_t *s) {
    float k = (float)g_out_w / (float)s->w < (float)g_out_h / (float)s->h ? (float)g_out_w / (float)s->w : (float)g_out_h / (float)s->h;
    return k < 1 ? 1 : k > 8 ? 8 : k;
}

/* ---- set-up ---- */
static SDL_GPUBlendFactor factor(int f) {
    switch (f) {
    case 1: return SDL_GPU_BLENDFACTOR_ZERO;
    case 3: return SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case 4: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 5: case 12: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case 6: case 13: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case 8: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return SDL_GPU_BLENDFACTOR_DST_COLOR;
    case 10: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 11: return SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    default: return SDL_GPU_BLENDFACTOR_ONE;
    }
}

static SDL_GPUGraphicsPipeline *pipeline(int blend, int s, int d) {
    if (!blend) s = d = 0;
    if (s < 0 || s > 13) s = 2;
    if (d < 0 || d > 13) d = 1;
    if (g_pipe[blend][s][d]) return g_pipe[blend][s][d];
#ifdef __APPLE__
    SDL_GPUShaderCreateInfo vi = { .code_size = strlen(k_msl_d3d_vs), .code = (const Uint8 *)k_msl_d3d_vs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_VERTEX,
                                   .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo fi = { .code_size = strlen(k_msl_d3d_fs), .code = (const Uint8 *)k_msl_d3d_fs, .entrypoint = "main0",
                                   .format = SDL_GPU_SHADERFORMAT_MSL, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 2, .num_uniform_buffers = 1 };
#else
    SDL_GPUShaderCreateInfo vi = { .code_size = sizeof k_d3d_vs, .code = (const Uint8 *)k_d3d_vs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_VERTEX,
                                   .num_storage_buffers = 1, .num_uniform_buffers = 1 };
    SDL_GPUShaderCreateInfo fi = { .code_size = sizeof k_d3d_fs, .code = (const Uint8 *)k_d3d_fs, .entrypoint = "main",
                                   .format = SDL_GPU_SHADERFORMAT_SPIRV, .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
                                   .num_samplers = 2, .num_uniform_buffers = 1 };
#endif
    SDL_GPUShader *vs = SDL_CreateGPUShader(g_dev, &vi), *fs = SDL_CreateGPUShader(g_dev, &fi);
    if (vs && fs) {
        SDL_GPUBlendFactor sf = factor(s), df = factor(d);
        if (s == 12) df = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;        /* BOTHSRCALPHA */
        if (s == 13) df = SDL_GPU_BLENDFACTOR_SRC_ALPHA;                  /* BOTHINVSRCALPHA */
        SDL_GPUColorTargetDescription ct = {
            .format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
            .blend_state = { .enable_blend = blend != 0,
                             .src_color_blendfactor = sf, .dst_color_blendfactor = df, .color_blend_op = SDL_GPU_BLENDOP_ADD,
                             .src_alpha_blendfactor = sf, .dst_alpha_blendfactor = df, .alpha_blend_op = SDL_GPU_BLENDOP_ADD } };
        SDL_GPUGraphicsPipelineCreateInfo pi = {
            .vertex_shader = vs, .fragment_shader = fs,
            .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
            .rasterizer_state = { .cull_mode = SDL_GPU_CULLMODE_NONE },
            .target_info = { .color_target_descriptions = &ct, .num_color_targets = 1 } };
        g_pipe[blend][s][d] = SDL_CreateGPUGraphicsPipeline(g_dev, &pi);
    }
    if (vs) SDL_ReleaseGPUShader(g_dev, vs);
    if (fs) SDL_ReleaseGPUShader(g_dev, fs);
    return g_pipe[blend][s][d];
}

static SDL_GPUTexture *tex2d(SDL_GPUTextureFormat f, int w, int h, SDL_GPUTextureUsageFlags usage) {
    SDL_GPUTextureCreateInfo ti = { .type = SDL_GPU_TEXTURETYPE_2D, .format = f, .usage = usage,
                                    .width = (Uint32)w, .height = (Uint32)h, .layer_count_or_depth = 1, .num_levels = 1 };
    return SDL_CreateGPUTexture(g_dev, &ti);
}

/* one texel of each, for a draw without a texture */
static void small_textures(SDL_GPUCopyPass *cp, SDL_GPUTransferBuffer *tb, uint32_t off) {
    SDL_GPUTextureTransferInfo s1 = { .transfer_buffer = tb, .offset = off, .pixels_per_row = 1, .rows_per_layer = 1 };
    SDL_GPUTextureRegion d1 = { .texture = g_white, .w = 1, .h = 1, .d = 1 };
    SDL_UploadToGPUTexture(cp, &s1, &d1, false);
    SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = tb, .offset = off + 4, .pixels_per_row = 1, .rows_per_layer = 1 };
    SDL_GPUTextureRegion d2 = { .texture = g_nokey, .w = 1, .h = 1, .d = 1 };
    SDL_UploadToGPUTexture(cp, &s2, &d2, false);
}

/* ---- the scale ---- */
void joyride_d3d_output(int w, int h) { if (w > 0 && h > 0) g_out_w = w, g_out_h = h; }

static gs *rec(surf_t *s) {
    if (!s->gpu) s->gpu = calloc(1, sizeof(gs));
    return (gs *)s->gpu;
}

/* ---- the batch going out ---- */
/* A target's memory as the GPU last agreed with it: g->mem, of which only
 * rows [lo, hi) are kept; the rest are known to be BLANK (below). At a big
 * size (16 MB at 4K) every pass over all of it counts, and the game touches
 * its screen a few times a frame. */
#define BLANK 0xF83Eu                                       /* 565: a magenta no picture has */
static uint16_t *g_blank_row;                               /* a row of BLANK, as wide as the widest */
static int g_blank_w;
static const uint16_t *blank_row(int w) {
    if (w > g_blank_w) {
        uint16_t *n = realloc(g_blank_row, (size_t)w * 2);
        if (!n) return NULL;
        g_blank_row = n, g_blank_w = w;
        for (int x = 0; x < w; x++) g_blank_row[x] = BLANK;
    }
    return g_blank_row;
}

/* where a row differs from ref (or from BLANK, ref NULL): 0 if nowhere */
static int row_diff(const uint16_t *now, const uint16_t *ref, int w, int *l, int *r) {
    if (!ref && !(ref = blank_row(w))) return 0;
    if (!memcmp(now, ref, (size_t)w * 2)) return 0;
    int first = 0, last = w - 1;
    while (now[first] == ref[first]) first++;
    while (last > first && now[last] == ref[last]) last--;
    if (first < *l) *l = first;
    if (last > *r) *r = last;
    return 1;
}

static int mem_ok(const surf_t *s, const gs *g) { return g->mem && g->mem_pitch == s->w * 2 && g->mem_rows == s->h; }

/* what the CPU changed in a target's memory since the GPU last agreed with
 * it: the box of it, or 0 */
static int cpu_changes(surf_t *s, gs *g, int box[4]) {
    if (!s->px || s->bpp != 16) return 0;
    if (!mem_ok(s, g)) {
        box[0] = 0, box[1] = 0, box[2] = s->w, box[3] = s->h;    /* never compared: all of it */
        return 1;
    }
    int l = s->w, t = s->h, r = -1, b = -1;
    for (int y = 0; y < s->h; y++) {
        const uint16_t *now = (const uint16_t *)(s->px + (size_t)y * (size_t)s->pitch);
        const uint16_t *was = y >= g->mem_lo && y < g->mem_hi ? (const uint16_t *)(g->mem + (size_t)y * (size_t)g->mem_pitch) : NULL;
        if (!row_diff(now, was, s->w, &l, &r)) continue;
        if (y < t) t = y;
        b = y;
    }
    if (r < 0) return 0;
    box[0] = l, box[1] = t, box[2] = r + 1, box[3] = b + 1;
    return 1;
}

/* the memory agreed with again, after rows [t, b) changed */
static void remember(surf_t *s, gs *g, int t, int b) {
    int rowbytes = s->w * 2;
    if (!mem_ok(s, g)) {
        free(g->mem);
        g->mem = malloc((size_t)rowbytes * (size_t)s->h);
        g->mem_pitch = rowbytes, g->mem_rows = s->h;
        t = 0, b = s->h, g->mem_lo = g->mem_hi = 0;
    }
    if (g->mem_lo < g->mem_hi) {                            /* kept rows and these, as one run */
        const uint16_t *br = blank_row(s->w);
        for (int y = g->mem_hi; y < t; y++) memcpy(g->mem + (size_t)y * rowbytes, br, (size_t)rowbytes);
        for (int y = b; y < g->mem_lo; y++) memcpy(g->mem + (size_t)y * rowbytes, br, (size_t)rowbytes);
        if (g->mem_lo < t) t = g->mem_lo;
        if (g->mem_hi > b) b = g->mem_hi;
    }
    for (int y = t; y < b; y++) memcpy(g->mem + (size_t)y * (size_t)rowbytes, s->px + (size_t)y * (size_t)s->pitch, (size_t)rowbytes);
    g->mem_lo = t, g->mem_hi = b;
}

/* the target's GPU texture, at the scale, made if need be */
static int target_ready(surf_t *s, gs *g) {
    g_scale = fit(s);
    int tw = (int)lroundf((float)s->w * g_scale), th = (int)lroundf((float)s->h * g_scale);
    if (g->tex && g->tw == tw && g->th == th) return 1;
    if (g->tex) SDL_ReleaseGPUTexture(g_dev, g->tex);
    g->tex = tex2d(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, tw, th,
                   SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    g->tw = tw, g->th = th;
    free(g->mem), g->mem = NULL;                            /* new: all of the memory goes up */
    return g->tex != NULL;
}

/* A target's memory is blank (all BLANK) from when DirectDraw next touches it
 * after the GPU drew into it: whatever the CPU then writes differs from it,
 * even the very pixels it wrote the frame before (the menus' text, every
 * frame the same), which the GPU has since drawn over; and what it does not
 * write stays the GPU's. Only the written pixels go up. */
static void blank(surf_t *s, gs *g) {
    if (!s->px || s->bpp != 16) return;
    const uint16_t *br = blank_row(s->w);
    if (!br) return;
    for (int y = 0; y < s->h; y++) memcpy(s->px + (size_t)y * (size_t)s->pitch, br, (size_t)s->w * 2);
    if (!mem_ok(s, g)) remember(s, g, 0, s->h);
    g->mem_lo = g->mem_hi = 0;                              /* all of it BLANK */
    g->drawn = 0;
}

/* the CPU's changes to a target, up into its GPU texture (scaled, nearest),
 * all but the blank pixels */
static void upload_cpu(SDL_GPUCommandBuffer *cmd, surf_t *s, gs *g) {
    int box[4];
    if (!cpu_changes(s, g, box)) return;
    int w = box[2] - box[0], h = box[3] - box[1];
    SDL_GPUTexture *low = tex2d(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    SDL_GPUBufferCreateInfo vbi = { .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = (Uint32)(6 * sizeof(gvert)) };
    SDL_GPUBuffer *vb = low ? SDL_CreateGPUBuffer(g_dev, &vbi) : NULL;
    size_t pxb = (size_t)w * (size_t)h * 4;
    SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)(pxb + 6 * sizeof(gvert)) };
    SDL_GPUTransferBuffer *tb = vb ? SDL_CreateGPUTransferBuffer(g_dev, &bi) : NULL;
    uint8_t *map = tb ? SDL_MapGPUTransferBuffer(g_dev, tb, false) : NULL;
    SDL_GPUGraphicsPipeline *p = pipeline(0, 0, 0);
    if (map && p) {
        uint32_t *px = (uint32_t *)map;
        for (int y = 0; y < h; y++) {
            const uint16_t *row = (const uint16_t *)(s->px + (size_t)(box[1] + y) * (size_t)s->pitch) + box[0];
            for (int x = 0; x < w; x++) {
                uint16_t c = row[x];                        /* 565 */
                uint32_t r = (c >> 11) & 31, gr = (c >> 5) & 63, b = c & 31;
                px[y * w + x] = c == BLANK ? 0 : 0xFF000000u | (r * 255 / 31) << 16 | (gr * 255 / 63) << 8 | (b * 255 / 31);
            }
        }
        gvert q[6];                                         /* the box, in surface pixels */
        float xs[2] = { (float)box[0], (float)box[2] }, ys[2] = { (float)box[1], (float)box[3] };
        int ci[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };
        memset(q, 0, sizeof q);
        for (int i = 0; i < 6; i++) {
            q[i].p[0] = xs[ci[i][0]], q[i].p[1] = ys[ci[i][1]], q[i].p[3] = 1;
            q[i].dif[0] = q[i].dif[1] = q[i].dif[2] = q[i].dif[3] = 1;
            q[i].uv[0] = (float)ci[i][0], q[i].uv[1] = (float)ci[i][1];
        }
        memcpy(map + pxb, q, sizeof q);
        SDL_UnmapGPUTransferBuffer(g_dev, tb);
        SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureTransferInfo src = { .transfer_buffer = tb, .pixels_per_row = (Uint32)w, .rows_per_layer = (Uint32)h };
        SDL_GPUTextureRegion dst = { .texture = low, .w = (Uint32)w, .h = (Uint32)h, .d = 1 };
        SDL_UploadToGPUTexture(cp, &src, &dst, false);
        SDL_GPUTransferBufferLocation vsrc = { .transfer_buffer = tb, .offset = (Uint32)pxb };
        SDL_GPUBufferRegion vdst = { .buffer = vb, .size = (Uint32)sizeof q };
        SDL_UploadToGPUBuffer(cp, &vsrc, &vdst, false);
        SDL_EndGPUCopyPass(cp);
        /* drawn as a texture: texel for texel (nearest), the blank ones
         * (alpha 0) left out by the alpha test */
        SDL_GPUColorTargetInfo ct = { .texture = g->tex, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
        SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
        if (rp) {
            SDL_BindGPUGraphicsPipeline(rp, p);
            SDL_BindGPUVertexStorageBuffers(rp, 0, &vb, 1);
            float size[4] = { (float)s->w, (float)s->h, 0, 0 };
            SDL_PushGPUVertexUniformData(cmd, 0, size, sizeof size);
            SDL_GPUViewport vp = { 0, 0, (float)g->tw, (float)g->th, 0, 1 };
            SDL_SetGPUViewport(rp, &vp);
            SDL_Rect sc = { 0, 0, g->tw, g->th };
            SDL_SetGPUScissor(rp, &sc);
            SDL_GPUTextureSamplerBinding tbind[2] = { { .texture = low, .sampler = g_samp }, { .texture = g_nokey, .sampler = g_samp } };
            SDL_BindGPUFragmentSamplers(rp, 0, tbind, 2);
            guni u = { .a = { 1, 0, 0, 0 }, .b = { 0, 2, 2, 0 }, .c = { 2, 2, 0, 1 }, .d = { 5, 0, 0, 0 },
                       .fogc = { 0, 0, 0, 0 } };                /* select the texture; alpha > 0 */
            SDL_PushGPUFragmentUniformData(cmd, 0, &u, sizeof u);
            SDL_DrawGPUPrimitives(rp, 6, 1, 0, 0);
            SDL_EndGPURenderPass(rp);
        }
    } else if (map) SDL_UnmapGPUTransferBuffer(g_dev, tb);
    if (tb) SDL_ReleaseGPUTransferBuffer(g_dev, tb);
    if (vb) SDL_ReleaseGPUBuffer(g_dev, vb);
    if (low) SDL_ReleaseGPUTexture(g_dev, low);             /* released once the GPU is done with it */
    remember(s, g, box[1], box[3]);
}

/* ---- texture hashing, dumping & high-res PNG overrides ------------------- */
static int g_dump_mode = -1;
static uint64_t g_dump_seen[4096];

static uint64_t tex_hash64(const uint32_t *argb, const uint8_t *keyed, int w, int h) {
    uint64_t hash = 0xcbf29ce484222325ull;
    hash = (hash ^ (uint64_t)(uint32_t)w) * 0x100000001b3ull;
    hash = (hash ^ (uint64_t)(uint32_t)h) * 0x100000001b3ull;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        uint64_t v = keyed[i] ? 0u : ((uint64_t)(argb[i] & 0x00FFFFFFu) | 0x01000000ull);
        hash = (hash ^ v) * 0x100000001b3ull;
    }
    return hash ? hash : 1ull;
}

static int dump_seen_insert(uint64_t h) {
    uint32_t mask = 4095u, slot = (uint32_t)(h ^ (h >> 32)) & mask;
    for (uint32_t i = 0; i < 4096u; i++) {
        uint32_t idx = (slot + i) & mask;
        if (g_dump_seen[idx] == h) return 0;
        if (g_dump_seen[idx] == 0) { g_dump_seen[idx] = h; return 1; }
    }
    return 0;
}

static void maybe_dump_texture(uint64_t h64, const uint32_t *argb, const uint8_t *keyed, int w, int h) {
    if (g_dump_mode < 0) {
        const char *e = getenv("JOYRIDE_TEX_DUMP");
        g_dump_mode = (e && atoi(e) != 0) ? 1 : 0;
    }
    if (!g_dump_mode || !dump_seen_insert(h64)) return;
    const char *mdir = joyride_mods_dir();
    if (!mdir || !*mdir) return;
    char dir[4096], path[4200];
    snprintf(dir, sizeof dir, "%s/textures_dump", mdir);
    SDL_CreateDirectory(dir);
    snprintf(path, sizeof path, "%s/%016llx.png", dir, (unsigned long long)h64);
    size_t n = (size_t)w * (size_t)h;
    uint32_t *buf = malloc(n * 4);
    if (!buf) return;
    for (size_t i = 0; i < n; i++) buf[i] = keyed[i] ? 0u : (argb[i] | 0xFF000000u);
    SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_BGRA32, buf, w * 4);
    if (s) {
        SDL_SavePNG(s, path);
        SDL_DestroySurface(s);
    }
    free(buf);
}

/* a texture surface's GPU textures, up to date */
static void texture_up(SDL_GPUCopyPass *cp, surf_t *t, SDL_GPUTransferBuffer **tbs, int *ntb) {
    gs *g = rec(t);
    if (!t->argb || !t->keyed) return;
    if (g->ttex && g->ttex_gen == t->argb_gen && g->ttex_src_w == t->argb_w && g->ttex_src_h == t->argb_h) return;
    int src_w = t->argb_w, src_h = t->argb_h;
    int w = src_w, h = src_h;
    const uint32_t *src_px = t->argb;
    const uint8_t *src_key = t->keyed;
    uint32_t *ovr_px = NULL;
    uint8_t *ovr_key = NULL;

    if (joyride_cfg.mods || g_dump_mode != 0) {
        uint64_t h64 = tex_hash64(t->argb, t->keyed, src_w, src_h);
        maybe_dump_texture(h64, t->argb, t->keyed, src_w, src_h);
        char png_path[4096];
        if (joyride_cfg.mods && joyride_mods_texture_png(h64, png_path, sizeof png_path)) {
            SDL_Surface *s = SDL_LoadPNG(png_path);
            if (s) {
                SDL_Surface *c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_BGRA32);
                SDL_DestroySurface(s);
                if (c && c->w > 0 && c->h > 0 && c->w <= 4096 && c->h <= 4096) {
                    size_t n = (size_t)c->w * (size_t)c->h;
                    ovr_px = malloc(n * 4);
                    ovr_key = malloc(n);
                    if (ovr_px && ovr_key) {
                        for (int y = 0; y < c->h; y++) {
                            const uint32_t *row = (const uint32_t *)((const uint8_t *)c->pixels + (size_t)y * (size_t)c->pitch);
                            memcpy(ovr_px + (size_t)y * (size_t)c->w, row, (size_t)c->w * 4);
                            for (int x = 0; x < c->w; x++)
                                ovr_key[(size_t)y * (size_t)c->w + (size_t)x] = ((row[x] >> 24) < 128u) ? 1u : 0u;
                        }
                        w = c->w, h = c->h;
                        src_px = ovr_px, src_key = ovr_key;
                    } else {
                        free(ovr_px); ovr_px = NULL;
                        free(ovr_key); ovr_key = NULL;
                    }
                }
                if (c) SDL_DestroySurface(c);
            }
        }
    }

    if (!g->ttex || g->ttw != w || g->tth != h) {
        if (g->ttex) SDL_ReleaseGPUTexture(g_dev, g->ttex);
        if (g->ktex) SDL_ReleaseGPUTexture(g_dev, g->ktex);
        g->ttex = tex2d(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        g->ktex = tex2d(SDL_GPU_TEXTUREFORMAT_R8_UINT, w, h, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        g->ttw = w, g->tth = h;
    }
    if (!g->ttex || !g->ktex) { free(ovr_px); free(ovr_key); return; }
    SDL_GPUTransferBufferCreateInfo bi = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)((size_t)w * (size_t)h * 5) };
    SDL_GPUTransferBuffer *tb = SDL_CreateGPUTransferBuffer(g_dev, &bi);
    uint8_t *map = tb ? SDL_MapGPUTransferBuffer(g_dev, tb, false) : NULL;
    if (!map) { if (tb) SDL_ReleaseGPUTransferBuffer(g_dev, tb); free(ovr_px); free(ovr_key); return; }
    memcpy(map, src_px, (size_t)w * (size_t)h * 4);
    memcpy(map + (size_t)w * (size_t)h * 4, src_key, (size_t)w * (size_t)h);
    SDL_UnmapGPUTransferBuffer(g_dev, tb);
    free(ovr_px);
    free(ovr_key);
    SDL_GPUTextureTransferInfo s1 = { .transfer_buffer = tb, .pixels_per_row = (Uint32)w, .rows_per_layer = (Uint32)h };
    SDL_GPUTextureRegion d1 = { .texture = g->ttex, .w = (Uint32)w, .h = (Uint32)h, .d = 1 };
    SDL_UploadToGPUTexture(cp, &s1, &d1, false);
    SDL_GPUTextureTransferInfo s2 = { .transfer_buffer = tb, .offset = (Uint32)((size_t)w * (size_t)h * 4),
                                      .pixels_per_row = (Uint32)w, .rows_per_layer = (Uint32)h };
    SDL_GPUTextureRegion d2 = { .texture = g->ktex, .w = (Uint32)w, .h = (Uint32)h, .d = 1 };
    SDL_UploadToGPUTexture(cp, &s2, &d2, false);
    g->ttex_gen = t->argb_gen;
    g->ttex_src_w = src_w;
    g->ttex_src_h = src_h;
    tbs[(*ntb)++] = tb;
}

static void flush_into(SDL_GPUCommandBuffer *cmd) {
    surf_t *t = g_target;
    if (!t || !g_nseg) { g_nv = g_nseg = 0; return; }
    gs *g = rec(t);
    if (!target_ready(t, g)) { g_nv = g_nseg = 0; return; }
    upload_cpu(cmd, t, g);                                  /* what the CPU drew, under this */
    /* the vertices and the textures, up */
    SDL_GPUBufferCreateInfo vb = { .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = (Uint32)(g_nv * sizeof(gvert)) };
    SDL_GPUBuffer *buf = SDL_CreateGPUBuffer(g_dev, &vb);
    SDL_GPUTransferBufferCreateInfo ti = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = (Uint32)(g_nv * sizeof(gvert) + 8) };
    SDL_GPUTransferBuffer *tb = buf ? SDL_CreateGPUTransferBuffer(g_dev, &ti) : NULL;
    uint8_t *map = tb ? SDL_MapGPUTransferBuffer(g_dev, tb, false) : NULL;
    if (!map) {
        if (tb) SDL_ReleaseGPUTransferBuffer(g_dev, tb);
        if (buf) SDL_ReleaseGPUBuffer(g_dev, buf);
        g_nv = g_nseg = 0;
        return;
    }
    memcpy(map, g_v, (size_t)g_nv * sizeof(gvert));
    const uint32_t white = 0xFFFFFFFFu, nokey = 0;
    memcpy(map + g_nv * sizeof(gvert), &white, 4);
    memcpy(map + g_nv * sizeof(gvert) + 4, &nokey, 4);
    SDL_UnmapGPUTransferBuffer(g_dev, tb);
    SDL_GPUTransferBuffer *tbs[MAXSEG];
    int ntb = 0;
    SDL_GPUCopyPass *cp = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTransferBufferLocation src = { .transfer_buffer = tb };
    SDL_GPUBufferRegion dst = { .buffer = buf, .size = (Uint32)(g_nv * sizeof(gvert)) };
    SDL_UploadToGPUBuffer(cp, &src, &dst, false);
    small_textures(cp, tb, (uint32_t)(g_nv * sizeof(gvert)));
    for (int i = 0; i < g_nseg; i++) if (g_seg[i].tex) texture_up(cp, g_seg[i].tex, tbs, &ntb);
    SDL_EndGPUCopyPass(cp);
    /* the draws */
    SDL_GPUColorTargetInfo ct = { .texture = g->tex, .load_op = SDL_GPU_LOADOP_LOAD, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *rp = SDL_BeginGPURenderPass(cmd, &ct, 1, NULL);
    if (rp) {
        SDL_BindGPUVertexStorageBuffers(rp, 0, &buf, 1);
        float size[4] = { (float)t->w, (float)t->h, 0, 0 };
        SDL_PushGPUVertexUniformData(cmd, 0, size, sizeof size);
        SDL_GPUViewport vp = { 0, 0, (float)g->tw, (float)g->th, 0, 1 };
        SDL_SetGPUViewport(rp, &vp);
        for (int i = 0; i < g_nseg; i++) {
            seg *sg = &g_seg[i];
            SDL_GPUGraphicsPipeline *p = pipeline(sg->pipe_b, sg->pipe_s, sg->pipe_d);
            if (!p) continue;
            SDL_BindGPUGraphicsPipeline(rp, p);
            gs *tg = sg->tex ? (gs *)sg->tex->gpu : NULL;
            int has = tg && tg->ttex && tg->ktex;
            SDL_GPUTextureSamplerBinding tbind[2] = {
                { .texture = has ? tg->ttex : g_white, .sampler = g_samp },
                { .texture = has ? tg->ktex : g_nokey, .sampler = g_samp } };
            SDL_BindGPUFragmentSamplers(rp, 0, tbind, 2);
            guni u = sg->u;
            if (!has) u.a[0] = 0;
            SDL_PushGPUFragmentUniformData(cmd, 0, &u, sizeof u);
            SDL_Rect sc = { sg->sc.x * g->tw / t->w, sg->sc.y * g->th / t->h,
                            (sg->sc.x + sg->sc.w) * g->tw / t->w - sg->sc.x * g->tw / t->w,
                            (sg->sc.y + sg->sc.h) * g->th / t->h - sg->sc.y * g->th / t->h };
            SDL_SetGPUScissor(rp, &sc);
            SDL_DrawGPUPrimitives(rp, (Uint32)sg->count, 1, (Uint32)sg->first, 0);
        }
        SDL_EndGPURenderPass(rp);
        g->drawn = 1;
    }
    SDL_ReleaseGPUTransferBuffer(g_dev, tb);
    for (int i = 0; i < ntb; i++) SDL_ReleaseGPUTransferBuffer(g_dev, tbs[i]);
    SDL_ReleaseGPUBuffer(g_dev, buf);
    g_nv = g_nseg = 0;
}

static void flush(void) {
    if (!g_nseg) { g_nv = 0; return; }
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(g_dev);
    if (!cmd) { g_nv = g_nseg = 0; return; }
    flush_into(cmd);
    SDL_SubmitGPUCommandBuffer(cmd);
}

/* ---- the batch filling ---- */
static void put(const rvert_t *v) {
    gvert *o = &g_v[g_nv++];
    o->p[0] = v->x, o->p[1] = v->y, o->p[2] = v->z, o->p[3] = v->rhw;
    o->dif[0] = v->r, o->dif[1] = v->g, o->dif[2] = v->b, o->dif[3] = v->a;
    o->spec[0] = v->sr, o->spec[1] = v->sg, o->spec[2] = v->sb, o->spec[3] = v->fog;
    o->uv[0] = v->u, o->uv[1] = v->v, o->uv[2] = 0, o->uv[3] = 0;
}

static seg *segment_for(surf_t *target, surf_t *tex, const guni *u, int blend, int s, int d, SDL_Rect sc) {
    if (target != g_target) { flush(); g_target = target; }
    if (g_nv + 6 > MAXV || g_nseg >= MAXSEG) flush(), g_target = target;
    seg *last = g_nseg ? &g_seg[g_nseg - 1] : NULL;
    if (last && last->tex == tex && last->pipe_b == blend && last->pipe_s == s && last->pipe_d == d &&
        !memcmp(&last->u, u, sizeof *u) && !memcmp(&last->sc, &sc, sizeof sc) && last->first + last->count == g_nv)
        return last;
    seg *n = &g_seg[g_nseg++];
    n->tex = tex, n->u = *u, n->pipe_b = blend, n->pipe_s = s, n->pipe_d = d, n->sc = sc;
    n->first = g_nv, n->count = 0;
    return n;
}

static void g_triangle(const rstate_t *st, const rvert_t *a, const rvert_t *b, const rvert_t *c) {
    if (!st->target) return;
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0 || !isfinite(area)) return;
    if (st->cull == 2 && area > 0) return;
    if (st->cull == 3 && area < 0) return;
    guni u = { .a = { st->tex != NULL, st->colorkey && st->tex && st->tex->ck_src, joyride_cfg.filter, st->wrap_u },   /* 0 sharp, 1 bilinear, 2 Sharp-HD, 3 xBR */
               .b = { st->wrap_v, st->colorop, st->colorarg1, st->colorarg2 },
               .c = { st->alphaop, st->alphaarg1, st->alphaarg2, st->alphatest },
               .d = { st->alphafunc, st->specular, st->fog, 0 },
               .tf = { st->tfactor[0], st->tfactor[1], st->tfactor[2], st->tfactor[3] },
               .fogc = { st->fog_r, st->fog_g, st->fog_b, st->alpharef } };
    if (st->flat) {                                         /* flat shading: the first vertex's colours */
        rvert_t bb = *b, cc = *c;
        bb.r = cc.r = a->r, bb.g = cc.g = a->g, bb.b = cc.b = a->b, bb.a = cc.a = a->a;
        bb.sr = cc.sr = a->sr, bb.sg = cc.sg = a->sg, bb.sb = cc.sb = a->sb;
        SDL_Rect sc = { st->clip_l, st->clip_t, st->clip_r - st->clip_l, st->clip_b - st->clip_t };
        seg *sg = segment_for(st->target, st->tex, &u, st->blend, st->srcblend, st->dstblend, sc);
        put(a), put(&bb), put(&cc), sg->count += 3;
        return;
    }
    SDL_Rect sc = { st->clip_l, st->clip_t, st->clip_r - st->clip_l, st->clip_b - st->clip_t };
    seg *sg = segment_for(st->target, st->tex, &u, st->blend, st->srcblend, st->dstblend, sc);
    put(a), put(b), put(c), sg->count += 3;
}

static void g_line(const rstate_t *st, const rvert_t *a, const rvert_t *b) {
    (void)st; (void)a; (void)b;                             /* GTA2 draws none */
}

static void g_clear(surf_t *target, int l, int t, int r, int b, uint32_t flags, uint32_t argb, float z) {
    (void)z;
    if (!(flags & 1) || !target) return;
    guni u = { .d = { 0, 0, 0, 1 } };
    SDL_Rect sc = { l, t, r - l, b - t };
    seg *sg = segment_for(target, NULL, &u, 0, 0, 0, sc);
    rvert_t v[4];
    memset(v, 0, sizeof v);
    float cx[4] = { (float)l, (float)r, (float)r, (float)l }, cy[4] = { (float)t, (float)t, (float)b, (float)b };
    for (int i = 0; i < 4; i++) {
        v[i].x = cx[i], v[i].y = cy[i], v[i].rhw = 1;
        v[i].r = (float)((argb >> 16) & 0xFF) / 255.f, v[i].g = (float)((argb >> 8) & 0xFF) / 255.f;
        v[i].b = (float)(argb & 0xFF) / 255.f, v[i].a = (float)(argb >> 24) / 255.f;
    }
    put(&v[0]), put(&v[1]), put(&v[2]), put(&v[0]), put(&v[2]), put(&v[3]);
    sg->count += 6;
}

static void g_end_scene(surf_t *target) { (void)target; flush(); }
static void g_sync(void) { flush(); }

static const d3d_gpu_t k_backend = { "SDL_GPU", g_triangle, g_line, g_clear, g_end_scene, g_sync };

/* ---- DirectDraw's side ---- */
static void on_touch(surf_t *s) {                           /* DirectDraw about to use it (Lock, Blt...) */
    flush();                                                /* what the CPU drew went up, under the GPU's */
    gs *g = (gs *)s->gpu;
    if (g && g->tex && g->drawn) blank(s, g);               /* nothing comes down: from here, what it writes */
}
static void on_flip(surf_t *front, surf_t *back) {          /* pixels swapped: the GPU's pictures too */
    flush();
    gs *f = rec(front), *b = rec(back), t = *f;
    f->tex = b->tex, f->tw = b->tw, f->th = b->th, f->mem = b->mem, f->mem_pitch = b->mem_pitch, f->mem_rows = b->mem_rows, f->drawn = b->drawn;
    f->mem_lo = b->mem_lo, f->mem_hi = b->mem_hi;
    b->tex = t.tex, b->tw = t.tw, b->th = t.th, b->mem = t.mem, b->mem_pitch = t.mem_pitch, b->mem_rows = t.mem_rows, b->drawn = t.drawn;
    b->mem_lo = t.mem_lo, b->mem_hi = t.mem_hi;
    g_front = front;
}
static void on_free(surf_t *s) {
    if (g_target == s) flush(), g_target = NULL;
    for (int i = 0; i < g_nseg; i++) if (g_seg[i].tex == s) { flush(); break; }
    gs *g = (gs *)s->gpu;
    if (!g) return;
    if (g->tex) SDL_ReleaseGPUTexture(g_dev, g->tex);
    if (g->ttex) SDL_ReleaseGPUTexture(g_dev, g->ttex);
    if (g->ktex) SDL_ReleaseGPUTexture(g_dev, g->ktex);
    free(g->mem);
    free(g);
    s->gpu = NULL;
    if (g_front == s) g_front = NULL;
}

/* the presenter (screen_sdl3.c): the front's GPU picture, with what the CPU
 * drew since; NULL when there is none (the movie, before the first 3D frame) */
SDL_GPUTexture *joyride_d3d_picture(SDL_GPUCommandBuffer *cmd, int *w, int *h) {
    if (!g_ok || !g_front || !g_front->gpu) return NULL;
    gs *g = (gs *)g_front->gpu;
    if (!g->tex) return NULL;
    flush();
    int ww, wh;                                             /* the window's size: the targets', from the next frame */
    joyride_screen_pixels(&ww, &wh);
    joyride_d3d_output(ww, wh);
    upload_cpu(cmd, g_front, g);
    *w = g->tw, *h = g->th;
    return g->tex;
}

/* switch it on, with the screen's device; 0 if it cannot be */
int joyride_d3d_gpu_enable(SDL_GPUDevice *dev) {
    if (g_tried) return g_ok;
    g_tried = 1;
    g_dev = dev;
#ifdef __APPLE__
    if (!g_dev || !(SDL_GetGPUShaderFormats(g_dev) & SDL_GPU_SHADERFORMAT_MSL)) return 0;
#else
    if (!g_dev || !(SDL_GetGPUShaderFormats(g_dev) & SDL_GPU_SHADERFORMAT_SPIRV)) return 0;
#endif
    if (!pipeline(0, 0, 0)) { fprintf(stderr, "[d3d-gpu] no pipeline: %s\n", SDL_GetError()); return 0; }
    SDL_GPUSamplerCreateInfo si = { .min_filter = SDL_GPU_FILTER_NEAREST, .mag_filter = SDL_GPU_FILTER_NEAREST,
                                    .address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
                                    .address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
                                    .address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE };
    g_samp = SDL_CreateGPUSampler(g_dev, &si);
    g_white = tex2d(SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, 1, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    g_nokey = tex2d(SDL_GPU_TEXTUREFORMAT_R8_UINT, 1, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    if (!g_samp || !g_white || !g_nokey) return 0;
    hle_d3d_gpu = &k_backend;
    hle_dd_sync_hook = on_touch;
    hle_dd_flip_hook = on_flip;
    hle_dd_free_hook = on_free;
    g_ok = 1;
    fprintf(stderr, "[d3d-gpu] Direct3D on the GPU (SDL_GPU), drawn to fit %dx%d\n", g_out_w, g_out_h);
    return 1;
}
#endif
