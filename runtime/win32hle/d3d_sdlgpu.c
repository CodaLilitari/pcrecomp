/*
 * d3d_sdlgpu.c - Direct3D's enhanced picture on the graphics card, through
 * SDL3's GPU interface: what d3d.c draws a second time at the host's size
 * (hle_d3d_render_size) goes there instead of to d3d_raster.c. The game's own
 * picture stays the software's, so the CPU's drawing over it is found as
 * before, and nothing on the card is ever read back for the game.
 *
 * A frame is kept as a list: triangles, gathered into draws of one state,
 * clears, and the CPU's pictures. finish() sends it off in one command
 * buffer: first all that goes up (vertices, textures, pictures), then one
 * pass that draws the list in its order. The target keeps its pixels from
 * frame to frame, as the software one does, with 8 bits a channel where the
 * game's has 5 or 6. The fragment shader (sdlgpu/draw.frag) is d3d_raster.c's
 * shade(), so both draw alike; blending and the depth test are the card's.
 *
 * Textures are read texel by texel, as the software does, or smooth: with
 * mipmaps and the card's own filter (hle_d3d_texture_smooth), and so are the
 * host's own pictures in their place (hle_d3d_texture_picture).
 *
 * With antialiasing the target has 2, 4 or 8 samples a pixel. The CPU's
 * pictures between batches cover whole pixels of it, and its picture of the
 * end, over the finished one, has all its pixels of one size: mixed where two
 * meet inside a pixel (sdlgpu/pixels.frag).
 *
 * The shaders are SPIR-V, built by sdlgpu/spv.sh, so SDL uses Vulkan, on
 * Linux and Windows. screen.c makes its renderer on the same device and shows
 * the finished texture as it is. HLE_GPU_DEBUG=1 turns on the validation
 * layer, if installed; HLE_GPU_ANY=1 lets a software Vulkan draw.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "d3d_gpu.h"
#include "hle_sdl.h"

const d3d_enh_t *hle_d3d_enh;
static int g_smooth;                                     /* every texture with mipmaps, not only the host's pictures */
void hle_d3d_texture_smooth(int on) { g_smooth = on != 0; }

#if !HLE_SDL_GPU
int hle_d3d_enhanced_gpu(int samples) {
    if (samples < 1) return 0;                           /* the software it is */
    fprintf(stderr, "[gpu] not built in (it needs SDL 3.4): the enhanced picture is drawn in software\n");
    return -1;
}
struct SDL_GPUDevice *hle_sdlgpu_device(void) { return NULL; }
#else
#include "d3d_sdlgpu_spv.h"

#define FORMAT SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM      /* 0xAARRGGBB in memory, as d3d_raster.c's textures */

static SDL_GPUDevice *g_dev;
static SDL_GPUShader *g_vs, *g_fs_draw, *g_fs_pixels;
static SDL_GPUSampler *g_sampler;
static SDL_GPUSampler *g_filter[2][2];                   /* a smooth texture's, by wrap_u and wrap_v */
static SDL_GPUTexture *g_white, *g_nokey;                /* bound when a draw has no texture, or no key */
static SDL_GPUSampleCount g_samples = SDL_GPU_SAMPLECOUNT_1, g_asked = SDL_GPU_SAMPLECOUNT_1;   /* the target's, and the next one's */

struct SDL_GPUDevice *hle_sdlgpu_device(void) { return g_dev; }

/* ---- the target ---- */
static int g_w, g_h;                                     /* 0: not open */
static SDL_GPUTexture *g_color, *g_depth;                /* what is drawn into, and kept */
static SDL_GPUTexture *g_out;                            /* a copy with one sample a pixel, for the layer */
static SDL_GPUTexture *g_over, *g_layer;                 /* the CPU's and the host's, over the finished picture */
static struct { int w, h, x_off, mid_w; } g_over_at;     /* the first one's; mid_w 0: none in this frame */
static SDL_GPUTexture *g_show;                           /* the finished picture: g_color or g_out */
static int g_fresh;                                      /* g_color has not been cleared yet */
static int g_depth_fresh;
static int g_use_z;                                      /* a draw asked for depth: the pass has g_depth */

/* ---- a frame, as kept ---- */
typedef struct { float p[4], dif[4], spec[4], uv[2]; } gv_t;                        /* draw.vert's inputs */
typedef struct { int32_t a[4], b[4], c[4], d[4]; float tf[4], fogc[4]; } gu_t;      /* draw.frag's U */
typedef struct { int32_t at[4], sz[4], part[4]; } gp_t;                             /* pixels.frag's U */
typedef struct { uint8_t pixels, line, nocolor, blend, src, dst, ztest, zwrite, zfunc; } pkey_t;
typedef struct {
    pkey_t k;
    SDL_GPUTexture *tx, *key;
    SDL_GPUSampler *filter;                              /* a smooth texture's; NULL: read as texels */
    SDL_Rect clip;
    uint32_t first, count;                               /* its vertices */
    union { gu_t draw; gp_t pixels; } u;
} cmd_t;
/* On its way up: px, or at in g_stage, or in a buffer of its own. mips: the levels under it come from it. */
typedef struct { SDL_GPUTexture *tx; const void *px; size_t at; int x, y, w, h, bpp; bool cycle, mips; SDL_GPUTransferBuffer *own; } up_t;

static gv_t *g_vert;   static size_t g_nvert, g_capvert;
static cmd_t *g_cmd;   static size_t g_ncmd, g_capcmd;
static up_t *g_up;     static size_t g_nup, g_capup;
static uint8_t *g_stage; static size_t g_nstage, g_capstage;
static SDL_GPUTexture **g_junk; static size_t g_njunk, g_capjunk;    /* to let go once the frame is sent */
static unsigned g_frame = 1;
static rstate_t g_last;                                  /* the state of the last command, a draw's */
static int g_last_ok;

#define ROOM(v, n, cap, more) do { \
    if ((n) + (more) > (cap)) { \
        (cap) = ((n) + (more)) * 3 / 2 + 64; \
        (v) = realloc((v), (cap) * sizeof *(v)); \
        if (!(v)) hle_fatal("no memory for a frame's drawing"); \
    } } while (0)

static void later(SDL_GPUTexture *t) {
    if (!t) return;
    ROOM(g_junk, g_njunk, g_capjunk, 1);
    g_junk[g_njunk++] = t;
}
static SDL_GPUTexture *texture_new(SDL_GPUTextureFormat f, SDL_GPUTextureUsageFlags use, int w, int h, SDL_GPUSampleCount n) {
    SDL_GPUTextureCreateInfo c = { SDL_GPU_TEXTURETYPE_2D, f, use, (Uint32)w, (Uint32)h, 1, 1, n, 0 };
    SDL_GPUTexture *t = SDL_CreateGPUTexture(g_dev, &c);
    if (!t) fprintf(stderr, "[gpu] a %dx%d texture: %s\n", w, h, SDL_GetError());
    return t;
}
static SDL_GPUTexture *texture_mipped(int w, int h) {
    int levels = 1;
    while ((w > h ? w : h) >> levels) levels++;
    SDL_GPUTextureCreateInfo c = { SDL_GPU_TEXTURETYPE_2D, FORMAT, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                                   (Uint32)w, (Uint32)h, 1, (Uint32)levels, SDL_GPU_SAMPLECOUNT_1, 0 };
    SDL_GPUTexture *t = SDL_CreateGPUTexture(g_dev, &c);
    if (!t) fprintf(stderr, "[gpu] a %dx%d texture with mipmaps: %s\n", w, h, SDL_GetError());
    return t;
}
/* Pixels on their way up, rows of w together: copied here, now. */
static uint8_t *stage(SDL_GPUTexture *t, int x, int y, int w, int h, int bpp, bool cycle) {
    size_t n = ((size_t)w * (size_t)h * (size_t)bpp + 15) & ~(size_t)15;
    ROOM(g_stage, g_nstage, g_capstage, n);
    ROOM(g_up, g_nup, g_capup, 1);
    g_up[g_nup++] = (up_t){ t, NULL, g_nstage, x, y, w, h, bpp, cycle, false, NULL };
    g_nstage += n;
    return g_stage + g_nstage - n;
}
/* A picture of the host's, copied now too, and into a buffer that goes when
 * the frame is sent: a level's worth of them is more than g_xfer should keep.
 * by_alpha: its colours multiplied by the alpha. */
static void picture_up(SDL_GPUTexture *t, const uint32_t *px, int w, int h, bool cycle, int by_alpha) {
    size_t n = (size_t)w * (size_t)h * 4;
    SDL_GPUTransferBufferCreateInfo c = { SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, (Uint32)n, 0 };
    SDL_GPUTransferBuffer *b = SDL_CreateGPUTransferBuffer(g_dev, &c);
    uint32_t *m = b ? (uint32_t *)SDL_MapGPUTransferBuffer(g_dev, b, false) : NULL;
    if (!m) {
        fprintf(stderr, "[gpu] a %dx%d picture could not be sent: %s\n", w, h, SDL_GetError());
        if (b) SDL_ReleaseGPUTransferBuffer(g_dev, b);
        return;
    }
    if (!by_alpha) memcpy(m, px, n);
    else for (size_t i = 0; i < n / 4; i++) {
        uint32_t p = px[i], a = p >> 24, rb = (p & 0xFF00FF) * a + 0x800080, g = (p >> 8 & 0xFF) * a + 0x80;
        rb = (rb + (rb >> 8 & 0xFF00FF)) >> 8 & 0xFF00FF, g = (g + (g >> 8)) & 0xFF00;      /* each / 255, rounded */
        m[i] = a << 24 | rb | g;
    }
    SDL_UnmapGPUTransferBuffer(g_dev, b);
    ROOM(g_up, g_nup, g_capup, 1);
    g_up[g_nup++] = (up_t){ t, NULL, 0, 0, 0, w, h, 4, cycle, w > 1 || h > 1, b };
}

/* ---- textures ----
 * d3d_raster.c's ARGB copy of a surface goes up when it is first drawn with,
 * and again when it has changed: over the old one, or beside it when this
 * frame has drawn with that already. A smooth one goes up with its keyed
 * texels (its holes) as transparent black, which is what the filter is to blend
 * with. A host's picture in the game's place goes up as it is, or, for a draw
 * that adds the texture's colour whole and takes from what is behind by the
 * alpha (by_alpha), already multiplied, as the game's own is. */
typedef struct { SDL_GPUTexture *tx, *key; uint32_t gen; int w, h, smooth, holes, by_alpha; const uint32_t *pic; unsigned frame; } tex_t;   /* a surf_t's gpu */
static tex_t *texture_of(surf_t *s, int by_alpha) {
    tex_t *t = (tex_t *)s->gpu;
    if (!t) s->gpu = t = (tex_t *)calloc(1, sizeof *t);
    if (!t) hle_fatal("no memory for a texture's record");
    int w = s->pic ? s->pic_w : s->w, h = s->pic ? s->pic_h : s->h, smooth = g_smooth || s->pic;
    by_alpha = by_alpha && s->pic;
    if (smooth && (!t->tx || !t->smooth || t->gen != s->argb_gen || t->pic != s->pic || t->w != w || t->h != h || t->by_alpha != by_alpha)) {
        bool over = t->tx && t->smooth && t->w == w && t->h == h && t->frame != g_frame;
        if (!over) {
            later(t->tx), later(t->key);
            t->tx = texture_mipped(w, h), t->key = NULL;
        }
        if (t->tx && s->pic) picture_up(t->tx, s->pic, w, h, over, by_alpha);
        else if (t->tx) {
            uint32_t *px = (uint32_t *)(void *)stage(t->tx, 0, 0, w, h, 4, over);
            for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[i] = s->keyed[i] ? 0 : s->argb[i];
            g_up[g_nup - 1].mips = w > 1 || h > 1;
        }
        t->gen = s->argb_gen, t->w = w, t->h = h, t->smooth = 1, t->pic = s->pic, t->by_alpha = by_alpha;
        t->holes = memchr(s->keyed, 1, (size_t)s->w * (size_t)s->h) != NULL;
    } else if (!smooth && (!t->tx || t->smooth || t->gen != s->argb_gen || t->w != s->w || t->h != s->h)) {
        size_t n = (size_t)s->w * (size_t)s->h;
        int keyed = memchr(s->keyed, 1, n) != NULL;
        bool over = t->tx && !t->smooth && t->w == s->w && t->h == s->h && t->frame != g_frame && !t->key == !keyed;
        if (!over) {
            later(t->tx), later(t->key);
            t->tx = texture_new(FORMAT, SDL_GPU_TEXTUREUSAGE_SAMPLER, s->w, s->h, SDL_GPU_SAMPLECOUNT_1);
            t->key = keyed ? texture_new(SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER, s->w, s->h, SDL_GPU_SAMPLECOUNT_1) : NULL;
        }
        if (t->tx) memcpy(stage(t->tx, 0, 0, s->w, s->h, 4, over), s->argb, n * 4);
        if (t->key) {
            uint8_t *k = stage(t->key, 0, 0, s->w, s->h, 1, over);
            for (size_t i = 0; i < n; i++) k[i] = s->keyed[i] ? 255 : 0;
        }
        t->gen = s->argb_gen, t->w = s->w, t->h = s->h, t->smooth = 0, t->pic = NULL, t->by_alpha = 0;
    }
    t->frame = g_frame;
    return t;
}
static void (*g_prev_free)(surf_t *s);
static void surface_gone(surf_t *s) {
    tex_t *t = (tex_t *)s->gpu;
    if (t) later(t->tx), later(t->key), free(t), s->gpu = NULL;
    if (g_prev_free) g_prev_free(s);
}

/* ---- the drawing, kept ---- */
static cmd_t *command(void) {
    ROOM(g_cmd, g_ncmd, g_capcmd, 1);
    cmd_t *c = &g_cmd[g_ncmd++];
    memset(c, 0, sizeof *c);
    c->first = (uint32_t)g_nvert;
    g_last_ok = 0;
    return c;
}
static void vertex(float x, float y, float z, float rhw, const float dif[4], const float spec[4], float u, float v) {
    ROOM(g_vert, g_nvert, g_capvert, 1);
    gv_t *g = &g_vert[g_nvert++];
    *g = (gv_t){ { x, y, z, rhw }, { dif[0], dif[1], dif[2], dif[3] }, { spec[0], spec[1], spec[2], spec[3] }, { u, v } };
    g_cmd[g_ncmd - 1].count++;
}
static void rect(int l, int t, int r, int b, float z, const float col[4]) {
    static const float none[4];
    const int x[6] = { l, r, l, l, r, r }, y[6] = { t, t, b, b, t, b };
    for (int i = 0; i < 6; i++) vertex((float)x[i], (float)y[i], z, 1, col, none, 0, 0);
}
static int in_target(SDL_Rect *c, int l, int t, int r, int b) {
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > g_w) r = g_w;
    if (b > g_h) b = g_h;
    *c = (SDL_Rect){ l, t, r - l, b - t };
    return r > l && b > t;
}
static void e_clear(int l, int t, int r, int b, uint32_t flags, uint32_t argb, float z) {
    SDL_Rect clip;
    if (!g_w || !(flags & 3) || !in_target(&clip, l, t, r, b)) return;
    float col[4] = { (float)(argb >> 16 & 0xFF) / 255.f, (float)(argb >> 8 & 0xFF) / 255.f, (float)(argb & 0xFF) / 255.f, 1 };
    cmd_t *c = command();
    c->clip = clip;
    c->k.nocolor = !(flags & 1);
    if (flags & 2) c->k.ztest = c->k.zwrite = 1, c->k.zfunc = 8, g_use_z = 1;
    rect(clip.x, clip.y, clip.x + clip.w, clip.y + clip.h, z > 0 ? (z < 1 ? z : 1) : 0, col);
}
/* The command a primitive goes into: the last, when nothing has changed. */
static int draw_with(const rstate_t *st, int line) {
    if (g_last_ok && g_cmd[g_ncmd - 1].k.line == line && !memcmp(&g_last, st, sizeof *st) &&
        (!st->tex || ((tex_t *)st->tex->gpu)->gen == st->tex->argb_gen)) return 1;
    SDL_Rect clip;
    if (!in_target(&clip, st->clip_l, st->clip_t, st->clip_r, st->clip_b)) return 0;
    tex_t *t = st->tex ? texture_of(st->tex, st->blend && st->srcblend == 2) : NULL;
    cmd_t *c = command();
    c->clip = clip;
    if (t) c->tx = t->tx, c->key = t->key;
    if (t && t->smooth) c->filter = g_filter[st->wrap_u != 0][st->wrap_v != 0];
    pkey_t *k = &c->k;
    k->line = (uint8_t)line;
    if (st->blend) {
        k->blend = 1, k->src = (uint8_t)st->srcblend, k->dst = (uint8_t)st->dstblend;
        if (k->src == 12) k->src = 5, k->dst = 6;        /* BOTHSRCALPHA */
        if (k->src == 13) k->src = 6, k->dst = 5;        /* BOTHINVSRCALPHA */
    }
    if (st->zbuf && st->zenable) k->ztest = 1, k->zwrite = st->zwrite != 0, k->zfunc = (uint8_t)st->zfunc, g_use_z = 1;
    c->u.draw = (gu_t){
        { t && t->tx, st->colorkey && t && (t->smooth ? t->holes : t->key != NULL), st->bilinear, st->wrap_u },
        { st->wrap_v, st->colorop, st->colorarg1, st->colorarg2 },
        { st->alphaop, st->alphaarg1, st->alphaarg2, st->alphatest },
        { st->alphafunc, st->specular, st->fog, t && t->smooth },
        { st->tfactor[0], st->tfactor[1], st->tfactor[2], st->tfactor[3] },
        { st->fog_r, st->fog_g, st->fog_b, st->alpharef } };
    g_last = *st, g_last_ok = 1;
    return 1;
}
/* v's place, with c's colours (another's when the shading is flat). */
static void corner(const rvert_t *v, const rvert_t *c) {
    float q = v->rhw > 0 && isfinite(v->rhw) ? v->rhw : 1.0f;       /* as d3d_raster.c; and within reach of a float's w */
    if (q < 1e-6f) q = 1e-6f;
    if (q > 1e6f) q = 1e6f;
    float dif[4] = { c->r, c->g, c->b, c->a }, spec[4] = { c->sr, c->sg, c->sb, v->fog };
    vertex(v->x, v->y, v->z > 0 ? (v->z < 1 ? v->z : 1) : 0, q, dif, spec,
           isfinite(v->u) && fabsf(v->u) < 1e6f ? v->u : 0, isfinite(v->v) && fabsf(v->v) < 1e6f ? v->v : 0);
}
static int finite2(const rvert_t *v) { return isfinite(v->x) && isfinite(v->y); }
static void e_triangle(const rstate_t *st, const rvert_t *a, const rvert_t *b, const rvert_t *c) {
    if (!g_w || !finite2(a) || !finite2(b) || !finite2(c)) return;
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0 || !isfinite(area)) return;
    if ((st->cull == 2 && area > 0) || (st->cull == 3 && area < 0)) return;
    if (!draw_with(st, 0)) return;
    corner(a, a), corner(b, st->flat ? a : b), corner(c, st->flat ? a : c);
}
static void e_line(const rstate_t *st, const rvert_t *a, const rvert_t *b) {
    if (!g_w || !finite2(a) || !finite2(b) || !draw_with(st, 1)) return;
    corner(a, a), corner(b, b);
}

/* The part l, t, r, b of a picture w x h over the target, whose height it has
 * and mid_w of whose width, from x_off on: over whole pixels, or by area. */
static void lay(SDL_GPUTexture *tx, int w, int h, int l, int t, int r, int b, int x_off, int mid_w, bool whole) {
    SDL_Rect clip;                                       /* all that l, t, r and b scale to, a pixel's part too */
    if (!in_target(&clip, x_off + l * mid_w / w, t * g_h / h, x_off + (r * mid_w + w - 1) / w, (b * g_h + h - 1) / h)) return;
    cmd_t *c = command();
    c->k.pixels = 1, c->k.blend = 1, c->k.src = 2, c->k.dst = 6;     /* one, and one less the source's alpha */
    c->tx = tx, c->clip = clip;
    c->u.pixels = (gp_t){ { x_off, mid_w, g_h, whole }, { w, h, 0, 0 }, { l, t, r, b } };
    static const float none[4];
    rect(clip.x, clip.y, clip.x + clip.w, clip.y + clip.h, 0, none);
}
/* The CPU's pictures: a texture each, used again in the frames after. */
static struct { SDL_GPUTexture *tx; int w, h; } g_pic[16];
static int g_npic;                                       /* taken by this frame */
static void e_pixels(const uint32_t *argb, int w, int h, int l, int t, int r, int b, int x_off, int mid_w) {
    if (!g_w || l >= r || t >= b || mid_w <= 0) return;
    int i = g_npic < 16 ? g_npic++ : -1;
    SDL_GPUTexture *tx = i < 0 ? NULL : g_pic[i].tx;
    bool over = tx && g_pic[i].w == w && g_pic[i].h == h;
    if (!over) {
        later(tx);
        tx = texture_new(FORMAT, SDL_GPU_TEXTUREUSAGE_SAMPLER, w, h, SDL_GPU_SAMPLECOUNT_1);
        if (i < 0) later(tx);                            /* more in a frame than are kept */
        else g_pic[i].tx = tx, g_pic[i].w = w, g_pic[i].h = h;
    }
    if (!tx) return;
    uint32_t *up = (uint32_t *)(void *)stage(tx, l, t, r - l, b - t, 4, over);
    for (int y = t; y < b; y++) memcpy(up + (size_t)(y - t) * (size_t)(r - l), argb + (size_t)y * (size_t)w + l, (size_t)(r - l) * 4);
    lay(tx, w, h, l, t, r, b, x_off, mid_w, true);
}

/* ---- pipelines: one for each way of blending and testing ---- */
static struct { pkey_t k; int z; SDL_GPUGraphicsPipeline *p; } g_pipe[96];
static int g_npipe;
static SDL_GPUBlendFactor factor(int f) {
    switch (f) {
    case 1: return SDL_GPU_BLENDFACTOR_ZERO;
    case 3: return SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case 4: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case 6: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return SDL_GPU_BLENDFACTOR_ONE;              /* the game's target has no alpha: 1 */
    case 8: return SDL_GPU_BLENDFACTOR_ZERO;
    case 9: return SDL_GPU_BLENDFACTOR_DST_COLOR;
    case 10: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 11: return SDL_GPU_BLENDFACTOR_ZERO;            /* SRCALPHASAT: min(alpha, 1 - 1) */
    default: return SDL_GPU_BLENDFACTOR_ONE;
    }
}
static SDL_GPUGraphicsPipeline *pipeline(const pkey_t *k, int z, int plain) {   /* plain: the layer's pass, one sample and no depth */
    for (int i = 0; i < g_npipe; i++)
        if (g_pipe[i].z == (z | plain << 1) && !memcmp(&g_pipe[i].k, k, sizeof *k)) return g_pipe[i].p;
    static const SDL_GPUVertexAttribute at[4] = {
        { 0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gv_t, p) },
        { 1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gv_t, dif) },
        { 2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gv_t, spec) },
        { 3, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(gv_t, uv) } };
    static const SDL_GPUVertexBufferDescription vb = { 0, sizeof(gv_t), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0 };
    static const SDL_GPUCompareOp cmp[9] = { SDL_GPU_COMPAREOP_ALWAYS, SDL_GPU_COMPAREOP_NEVER, SDL_GPU_COMPAREOP_LESS, SDL_GPU_COMPAREOP_EQUAL,
        SDL_GPU_COMPAREOP_LESS_OR_EQUAL, SDL_GPU_COMPAREOP_GREATER, SDL_GPU_COMPAREOP_NOT_EQUAL, SDL_GPU_COMPAREOP_GREATER_OR_EQUAL, SDL_GPU_COMPAREOP_ALWAYS };
    SDL_GPUColorTargetDescription ct;
    SDL_zero(ct);
    ct.format = FORMAT;
    ct.blend_state.enable_color_write_mask = true;       /* its alpha stays 1 */
    ct.blend_state.color_write_mask = k->nocolor ? 0 : SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B;
    if (k->blend) {
        ct.blend_state.enable_blend = true;
        ct.blend_state.src_color_blendfactor = ct.blend_state.src_alpha_blendfactor = factor(k->src);
        ct.blend_state.dst_color_blendfactor = ct.blend_state.dst_alpha_blendfactor = factor(k->dst);
        ct.blend_state.color_blend_op = ct.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    }
    SDL_GPUGraphicsPipelineCreateInfo c;
    SDL_zero(c);
    c.vertex_shader = g_vs, c.fragment_shader = k->pixels ? g_fs_pixels : g_fs_draw;
    c.vertex_input_state = (SDL_GPUVertexInputState){ &vb, 1, at, 4 };
    c.primitive_type = k->line ? SDL_GPU_PRIMITIVETYPE_LINELIST : SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    c.rasterizer_state.enable_depth_clip = true;         /* every z is within 0 and 1 */
    c.multisample_state.sample_count = plain ? SDL_GPU_SAMPLECOUNT_1 : g_samples;
    if (k->ztest) {
        c.depth_stencil_state.enable_depth_test = true, c.depth_stencil_state.enable_depth_write = k->zwrite;
        c.depth_stencil_state.compare_op = cmp[k->zfunc < 9 ? k->zfunc : 8];
    }
    c.target_info.color_target_descriptions = &ct, c.target_info.num_color_targets = 1;
    if (z) c.target_info.has_depth_stencil_target = true, c.target_info.depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D16_UNORM;
    SDL_GPUGraphicsPipeline *p = SDL_CreateGPUGraphicsPipeline(g_dev, &c);
    if (!p) fprintf(stderr, "[gpu] a pipeline: %s\n", SDL_GetError());
    int i = g_npipe < 96 ? g_npipe++ : 95;               /* more than any game uses: the last slot turns over */
    if (g_pipe[i].p) SDL_ReleaseGPUGraphicsPipeline(g_dev, g_pipe[i].p);
    g_pipe[i].k = *k, g_pipe[i].z = z | plain << 1, g_pipe[i].p = p;
    return p;
}

/* ---- sending a frame ---- */
static SDL_GPUBuffer *g_vb;            static size_t g_vb_size;
static SDL_GPUTransferBuffer *g_xfer;  static size_t g_xfer_size;
static void reset_frame(void) {
    for (size_t i = 0; i < g_njunk; i++) SDL_ReleaseGPUTexture(g_dev, g_junk[i]);
    for (size_t i = 0; i < g_nup; i++) if (g_up[i].own) SDL_ReleaseGPUTransferBuffer(g_dev, g_up[i].own);
    g_njunk = g_nvert = g_ncmd = g_nup = g_nstage = 0;
    g_npic = 0, g_last_ok = 0, g_over_at.mid_w = 0, g_frame++;
}
/* Everything on its way up, into one buffer, and from there by a copy pass. */
static int send_up(SDL_GPUCommandBuffer *cb) {
    size_t verts = (g_nvert * sizeof(gv_t) + 15) & ~(size_t)15, total = verts + g_nstage;
    for (size_t i = 0; i < g_nup; i++) if (g_up[i].px) g_up[i].at = total - verts, total += (size_t)g_up[i].w * (size_t)g_up[i].h * (size_t)g_up[i].bpp;
    if (!total && !g_nup) return 1;
    if (total > g_xfer_size) {
        if (g_xfer) SDL_ReleaseGPUTransferBuffer(g_dev, g_xfer);
        SDL_GPUTransferBufferCreateInfo c = { SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, (Uint32)(total * 3 / 2), 0 };
        g_xfer = SDL_CreateGPUTransferBuffer(g_dev, &c);
        g_xfer_size = g_xfer ? c.size : 0;
    }
    if (verts > g_vb_size) {
        if (g_vb) SDL_ReleaseGPUBuffer(g_dev, g_vb);
        SDL_GPUBufferCreateInfo c = { SDL_GPU_BUFFERUSAGE_VERTEX, (Uint32)(verts * 3 / 2), 0 };
        g_vb = SDL_CreateGPUBuffer(g_dev, &c);
        g_vb_size = g_vb ? c.size : 0;
    }
    if (total) {
        uint8_t *m = g_xfer ? (uint8_t *)SDL_MapGPUTransferBuffer(g_dev, g_xfer, true) : NULL;
        if (!m || (verts && !g_vb)) return 0;
        if (g_nvert) memcpy(m, g_vert, g_nvert * sizeof(gv_t));
        if (g_nstage) memcpy(m + verts, g_stage, g_nstage);
        for (size_t i = 0; i < g_nup; i++) if (g_up[i].px) memcpy(m + verts + g_up[i].at, g_up[i].px, (size_t)g_up[i].w * (size_t)g_up[i].h * (size_t)g_up[i].bpp);
        SDL_UnmapGPUTransferBuffer(g_dev, g_xfer);
    }
    SDL_GPUCopyPass *p = SDL_BeginGPUCopyPass(cb);
    if (g_nvert) {
        SDL_GPUTransferBufferLocation from = { g_xfer, 0 };
        SDL_GPUBufferRegion to = { g_vb, 0, (Uint32)(g_nvert * sizeof(gv_t)) };
        SDL_UploadToGPUBuffer(p, &from, &to, true);
    }
    for (size_t i = 0; i < g_nup; i++) {
        const up_t *u = &g_up[i];
        SDL_GPUTextureTransferInfo from = { u->own ? u->own : g_xfer, u->own ? 0 : (Uint32)(verts + u->at), (Uint32)u->w, (Uint32)u->h };
        SDL_GPUTextureRegion to = { u->tx, 0, 0, (Uint32)u->x, (Uint32)u->y, 0, (Uint32)u->w, (Uint32)u->h, 1 };
        SDL_UploadToGPUTexture(p, &from, &to, u->cycle);
    }
    SDL_EndGPUCopyPass(p);
    for (size_t i = 0; i < g_nup; i++) if (g_up[i].mips) SDL_GenerateMipmapsForGPUTexture(cb, g_up[i].tx);
    return 1;
}
static void run(SDL_GPURenderPass *p, SDL_GPUCommandBuffer *cb, const cmd_t *c, size_t n, int z, int plain) {
    SDL_GPUBufferBinding vb = { g_vb, 0 };
    SDL_GPUGraphicsPipeline *bound = NULL;
    SDL_Rect clip = { -1, 0, 0, 0 };
    SDL_BindGPUVertexBuffers(p, 0, &vb, 1);
    for (; n--; c++) {
        SDL_GPUGraphicsPipeline *want = c->count ? pipeline(&c->k, z, plain) : NULL;
        if (!want) continue;
        if (want != bound) SDL_BindGPUGraphicsPipeline(p, bound = want);
        if (memcmp(&clip, &c->clip, sizeof clip)) SDL_SetGPUScissor(p, &c->clip), clip = c->clip;
        SDL_GPUTextureSamplerBinding tx[2] = { { c->tx ? c->tx : g_white, c->filter ? c->filter : g_sampler }, { c->key ? c->key : g_nokey, g_sampler } };
        SDL_BindGPUFragmentSamplers(p, 0, tx, c->k.pixels ? 1 : 2);
        if (c->k.pixels) SDL_PushGPUFragmentUniformData(cb, 0, &c->u.pixels, sizeof c->u.pixels);
        else SDL_PushGPUFragmentUniformData(cb, 0, &c->u.draw, sizeof c->u.draw);
        SDL_DrawGPUPrimitives(p, c->count, 1, c->first, 0);
    }
}
/* The texture of a picture that goes over the finished one, brought up to date:
 * all of it when it is new, else the part that changed. */
static bool refresh(SDL_GPUTexture **tx, const uint32_t *px, int w, int h, int l, int t, int r, int b) {
    if (!*tx) {
        if (!(*tx = texture_new(FORMAT, SDL_GPU_TEXTUREUSAGE_SAMPLER, w, h, SDL_GPU_SAMPLECOUNT_1))) return false;
        l = t = 0, r = w, b = h;
    }
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > w) r = w;
    if (b > h) b = h;
    if (l >= r || t >= b) return true;
    if (r - l == w && b - t == h) {
        ROOM(g_up, g_nup, g_capup, 1);
        g_up[g_nup++] = (up_t){ *tx, px, 0, 0, 0, w, h, 4, true, false, NULL };
        return true;
    }
    size_t row = (size_t)(r - l) * 4;
    uint8_t *up = stage(*tx, l, t, r - l, b - t, 4, false);
    for (int y = t; y < b; y++) memcpy(up + (size_t)(y - t) * row, px + (size_t)y * (size_t)w + l, row);
    return true;
}
static void e_over(const uint32_t *argb, int w, int h, int l, int t, int r, int b, int x_off, int mid_w) {
    if (!g_w || mid_w <= 0) return;
    if (g_over && (g_over_at.w != w || g_over_at.h != h)) later(g_over), g_over = NULL;
    g_over_at.w = w, g_over_at.h = h, g_over_at.x_off = x_off;
    g_over_at.mid_w = refresh(&g_over, argb, w, h, l, t, r, b) ? mid_w : 0;
}
/* Off to the card, where no more than three frames are at a time. A window holds
 * the game back, but nothing does without one, in a replay or an agent's game:
 * with a card slower than the game, frames would pile up until no memory for
 * them was left. */
static bool submit(SDL_GPUCommandBuffer *cb) {
    static SDL_GPUFence *sent[3];
    static unsigned n;
    SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cb), **oldest = &sent[n++ % 3];
    if (*oldest) SDL_WaitForGPUFences(g_dev, true, oldest, 1), SDL_ReleaseGPUFence(g_dev, *oldest);
    *oldest = f;
    return f != NULL;
}
static void e_finish(const uint32_t *layer, const int *painted) {
    if (!g_w) return;
    static const int same[4];
    const int *p4 = painted ? painted : same;
    const char *how = hle_screen_settings(NULL, NULL);
    size_t drawn = g_ncmd;                               /* what goes over the picture comes after */
    if (g_over_at.mid_w) lay(g_over, g_over_at.w, g_over_at.h, 0, 0, g_over_at.w, g_over_at.h, g_over_at.x_off, g_over_at.mid_w, how && !strcmp(how, "nearest"));
    if (layer && refresh(&g_layer, layer, g_w, g_h, p4[0], p4[1], p4[2], p4[3])) lay(g_layer, g_w, g_h, 0, 0, g_w, g_h, 0, g_w, true);
    size_t over = g_ncmd - drawn;
    if (g_use_z && !g_depth) g_depth = texture_new(SDL_GPU_TEXTUREFORMAT_D16_UNORM, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, g_w, g_h, g_samples), g_depth_fresh = 1;
    int msaa = g_samples != SDL_GPU_SAMPLECOUNT_1, z = g_use_z && g_depth;
    SDL_GPUCommandBuffer *cb = SDL_AcquireGPUCommandBuffer(g_dev);
    static int said;
    if (!cb || !send_up(cb)) {
        if (!said++) fprintf(stderr, "[gpu] a frame could not be sent: %s\n", SDL_GetError());
        if (cb) SDL_SubmitGPUCommandBuffer(cb);
        reset_frame();
        return;
    }
    float size[4] = { (float)g_w, (float)g_h, 0, 0 };
    SDL_PushGPUVertexUniformData(cb, 0, size, sizeof size);
    SDL_GPUColorTargetInfo ct;
    SDL_zero(ct);
    ct.texture = g_color, ct.clear_color = (SDL_FColor){ 0, 0, 0, 1 };
    ct.load_op = g_fresh ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
    ct.store_op = msaa ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_STORE;
    if (msaa) ct.resolve_texture = g_out, ct.cycle_resolve_texture = true;
    SDL_GPUDepthStencilTargetInfo dt;
    SDL_zero(dt);
    dt.texture = g_depth, dt.clear_depth = 1, dt.store_op = SDL_GPU_STOREOP_STORE;
    dt.load_op = g_depth_fresh ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
    dt.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE, dt.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    SDL_GPURenderPass *p = SDL_BeginGPURenderPass(cb, &ct, 1, z ? &dt : NULL);
    if (p) {
        if (drawn) run(p, cb, g_cmd, drawn, z, 0);
        SDL_EndGPURenderPass(p);
        g_fresh = 0;
        if (z) g_depth_fresh = 0;
    }
    g_show = msaa ? g_out : g_color;
    if (over) {                                          /* over a copy: the target itself goes on without it */
        if (!msaa) {
            SDL_GPUCopyPass *c = SDL_BeginGPUCopyPass(cb);
            SDL_GPUTextureLocation from = { g_color, 0, 0, 0, 0, 0 }, to = { g_out, 0, 0, 0, 0, 0 };
            SDL_CopyGPUTextureToTexture(c, &from, &to, (Uint32)g_w, (Uint32)g_h, 1, true);
            SDL_EndGPUCopyPass(c);
        }
        SDL_zero(ct);
        ct.texture = g_out, ct.load_op = SDL_GPU_LOADOP_LOAD, ct.store_op = SDL_GPU_STOREOP_STORE;
        if ((p = SDL_BeginGPURenderPass(cb, &ct, 1, NULL))) {
            run(p, cb, g_cmd + drawn, over, 0, 1);
            SDL_EndGPURenderPass(p);
        }
        g_show = g_out;
    }
    if (!submit(cb) && !said++) fprintf(stderr, "[gpu] a frame was refused: %s\n", SDL_GetError());
    reset_frame();
}
static void *e_texture(void) { return g_w ? g_show : NULL; }
static int e_read(uint32_t *xrgb) {
    if (!g_w || !g_show) return 0;
    SDL_GPUTransferBufferCreateInfo c = { SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, (Uint32)g_w * (Uint32)g_h * 4u, 0 };
    SDL_GPUTransferBuffer *b = SDL_CreateGPUTransferBuffer(g_dev, &c);
    SDL_GPUCommandBuffer *cb = b ? SDL_AcquireGPUCommandBuffer(g_dev) : NULL;
    int ok = 0;
    if (cb) {
        SDL_GPUCopyPass *p = SDL_BeginGPUCopyPass(cb);
        SDL_GPUTextureRegion from = { g_show, 0, 0, 0, 0, 0, (Uint32)g_w, (Uint32)g_h, 1 };
        SDL_GPUTextureTransferInfo to = { b, 0, (Uint32)g_w, (Uint32)g_h };
        SDL_DownloadFromGPUTexture(p, &from, &to);
        SDL_EndGPUCopyPass(p);
        SDL_GPUFence *f = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
        if (f) {
            SDL_WaitForGPUFences(g_dev, true, &f, 1);
            SDL_ReleaseGPUFence(g_dev, f);
            const uint32_t *m = (const uint32_t *)SDL_MapGPUTransferBuffer(g_dev, b, false);
            if (m) {
                for (size_t i = 0, n = (size_t)g_w * (size_t)g_h; i < n; i++) xrgb[i] = m[i] | 0xFF000000u;
                SDL_UnmapGPUTransferBuffer(g_dev, b);
                ok = 1;
            }
        }
    }
    if (b) SDL_ReleaseGPUTransferBuffer(g_dev, b);
    return ok;
}

/* ---- opening and closing ---- */
static void e_close(void) {
    if (g_w) reset_frame();
    SDL_GPUTexture **t[] = { &g_color, &g_depth, &g_out, &g_layer, &g_over };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) if (*t[i]) SDL_ReleaseGPUTexture(g_dev, *t[i]), *t[i] = NULL;
    g_show = NULL, g_w = g_h = 0;
}
static int e_open(int w, int h) {
    e_close();
    if (g_samples != g_asked) {
        for (int i = 0; i < g_npipe; i++) if (g_pipe[i].p) SDL_ReleaseGPUGraphicsPipeline(g_dev, g_pipe[i].p), g_pipe[i].p = NULL;
        g_npipe = 0, g_samples = g_asked;
    }
    int msaa = g_samples != SDL_GPU_SAMPLECOUNT_1;
    g_color = texture_new(FORMAT, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | (msaa ? 0 : SDL_GPU_TEXTUREUSAGE_SAMPLER), w, h, g_samples);
    g_out = texture_new(FORMAT, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, w, h, SDL_GPU_SAMPLECOUNT_1);
    if (!g_color || !g_out) { e_close(); return 0; }
    g_w = w, g_h = h, g_fresh = 1;
    static int blank;
    if (!blank++) memset(stage(g_white, 0, 0, 1, 1, 4, false), 0xFF, 4), memset(stage(g_nokey, 0, 0, 1, 1, 1, false), 0, 1);
    return 1;
}
static int e_current(void) { return g_w && g_samples == g_asked; }
static const d3d_enh_t k_sdlgpu = { "sdlgpu", e_open, e_close, e_clear, e_triangle, e_line, e_pixels, e_over, e_finish, e_texture, e_read, e_current };

static SDL_GPUShader *shader(const uint32_t *code, size_t size, SDL_GPUShaderStage stage, Uint32 samplers) {
    SDL_GPUShaderCreateInfo c;
    SDL_zero(c);
    c.code = (const Uint8 *)code, c.code_size = size, c.entrypoint = "main", c.format = SDL_GPU_SHADERFORMAT_SPIRV;
    c.stage = stage, c.num_samplers = samplers, c.num_uniform_buffers = 1;
    return SDL_CreateGPUShader(g_dev, &c);
}
int hle_d3d_enhanced_gpu(int samples) {
    if (samples < 1) { hle_d3d_enh = NULL; return 0; }
    if (!g_dev) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "[gpu] %s: drawing in software\n", SDL_GetError()); return -1; }
        SDL_PropertiesID p = SDL_CreateProperties();
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, getenv("HLE_GPU_DEBUG") != NULL);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_VERBOSE_BOOLEAN, getenv("HLE_GPU_DEBUG") != NULL);
        /* A Vulkan that is itself software is slower than d3d_raster.c. */
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_REQUIRE_HARDWARE_ACCELERATION_BOOLEAN, getenv("HLE_GPU_ANY") == NULL);
        /* None of these is used, here or by SDL's renderer: more cards will do.
         * Samples along a slant are asked for, and done without where there are none. */
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, false);
        SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
        int slant = 1;
        for (; !g_dev && slant >= 0; slant--) {
            SDL_SetBooleanProperty(p, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, slant != 0);
            g_dev = SDL_CreateGPUDeviceWithProperties(p);
        }
        slant++;                                         /* the one it was made with */
        SDL_DestroyProperties(p);
        if (!g_dev) { fprintf(stderr, "[gpu] no graphics card for it (%s): drawing in software\n", SDL_GetError()); return -1; }
        SDL_GPUSamplerCreateInfo sc;
        SDL_zero(sc);                                    /* nearest; the shaders read texels, none at an edge */
        sc.address_mode_u = sc.address_mode_v = sc.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        g_sampler = SDL_CreateGPUSampler(g_dev, &sc);
        sc.min_filter = sc.mag_filter = SDL_GPU_FILTER_LINEAR, sc.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        sc.max_lod = 16, sc.enable_anisotropy = slant != 0, sc.max_anisotropy = slant ? 16 : 1;
        for (int i = 0; i < 4; i++) {
            sc.address_mode_u = i & 2 ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
            sc.address_mode_v = i & 1 ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
            g_filter[i >> 1][i & 1] = SDL_CreateGPUSampler(g_dev, &sc);
        }
        g_vs = shader(spv_gpu_draw_vert, sizeof spv_gpu_draw_vert, SDL_GPU_SHADERSTAGE_VERTEX, 0);
        g_fs_draw = shader(spv_gpu_draw_frag, sizeof spv_gpu_draw_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 2);
        g_fs_pixels = shader(spv_gpu_pixels_frag, sizeof spv_gpu_pixels_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 1);
        g_white = texture_new(FORMAT, SDL_GPU_TEXTUREUSAGE_SAMPLER, 1, 1, SDL_GPU_SAMPLECOUNT_1);
        g_nokey = texture_new(SDL_GPU_TEXTUREFORMAT_R8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER, 1, 1, SDL_GPU_SAMPLECOUNT_1);
        if (!g_sampler || !g_filter[0][0] || !g_filter[0][1] || !g_filter[1][0] || !g_filter[1][1] || !g_vs || !g_fs_draw || !g_fs_pixels || !g_white || !g_nokey) {
            fprintf(stderr, "[gpu] %s: drawing in software\n", SDL_GetError());
            SDL_DestroyGPUDevice(g_dev);
            g_dev = NULL;
            return -1;
        }
        g_prev_free = hle_dd_free_hook, hle_dd_free_hook = surface_gone;
    }
    /* As many samples as asked for, or the next fewer the card has. */
    SDL_GPUSampleCount n = samples >= 8 ? SDL_GPU_SAMPLECOUNT_8 : samples >= 4 ? SDL_GPU_SAMPLECOUNT_4 : samples >= 2 ? SDL_GPU_SAMPLECOUNT_2 : SDL_GPU_SAMPLECOUNT_1;
    while (n != SDL_GPU_SAMPLECOUNT_1 && !SDL_GPUTextureSupportsSampleCount(g_dev, FORMAT, n)) n = (SDL_GPUSampleCount)(n - 1);
    g_asked = n;                                         /* the target is made again for it (current()) */
    hle_d3d_enh = &k_sdlgpu;
    SDL_PropertiesID q = SDL_GetGPUDeviceProperties(g_dev);
    fprintf(stderr, "[gpu] %s, %s %s, %d sample%s a pixel\n", SDL_GetStringProperty(q, SDL_PROP_GPU_DEVICE_NAME_STRING, "?"),
            SDL_GetGPUDeviceDriver(g_dev), SDL_GetStringProperty(q, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, ""),
            1 << (int)n, n == SDL_GPU_SAMPLECOUNT_1 ? "" : "s");
    return 0;
}
#endif /* HLE_SDL_GPU */
