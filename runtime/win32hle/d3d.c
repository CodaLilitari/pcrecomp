/*
 * d3d.c - Direct3D as DirectX 6 has it (IDirect3D3, IDirect3DDevice3 and
 * their viewports, materials, textures and vertex buffers), drawn in
 * software by d3d_raster.c into the DirectDraw surfaces of ddraw.c. And, for
 * a host that sets hle_d3d_dx3, as DirectX 2 and 3 had it: IDirect3D,
 * IDirect3DDevice (made from a surface) and IDirect3DTexture, drawing with
 * execute buffers (the "DirectX 2 and 3" part below).
 *
 * One device is offered, a "HAL" with hardware rasterisation as a 1999 game
 * expects to find, and texture formats 565, 1555, 4444 and 8888. Vertices
 * come pre-transformed (D3DFVF_XYZRHW) or not (D3DFVF_XYZ: world, view and
 * projection applied here, without lighting); triangles go to the
 * rasteriser in screen space.
 *
 * HLE_D3DTRACE=1 prints every call.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "ddraw_int.h"
#include "d3d_raster.h"
#include "d3d_gpu.h"

#define D3D_OK              0u
#define DDERR_INVALIDPARAMS 0x80070057u
#define E_NOINTERFACE       0x80004002u
#define D3DERR_NOTFOUND     0x887602A0u   /* DDERR_NOTFOUND */

static int g_trace = -1;
static int trace(void) { if (g_trace < 0) g_trace = getenv("HLE_D3DTRACE") != NULL; return g_trace; }
#define T(...) do { if (trace()) fprintf(stderr, "[d3d] " __VA_ARGS__); } while (0)

static uint32_t g_vt_d3d, g_vt_dev, g_vt_vp, g_vt_tex, g_vt_mat, g_vt_vb, g_vt_light;
static uint32_t g_d3d;                                   /* the one IDirect3D3 */
static uint32_t g_vt_d3d1, g_vt_dev1, g_vt_tex1, g_vt_mat1, g_vt_eb;
static uint32_t g_d3d1;                                  /* the one IDirect3D (DirectX 2 and 3) */
/* DirectX 2 and 3's Direct3D, served when a host sets this: IDirectDraw then
 * reports DDCAPS_3D, and the shade caps gain flat RGB and flat fog. */
int hle_d3d_dx3;

/* The renderer: a GPU's (d3d_gpu.h), else the software rasteriser. */
const d3d_gpu_t *hle_d3d_gpu;
static void flush(void) { if (hle_d3d_gpu) hle_d3d_gpu->sync(); else d3d_raster_flush(); }
static const d3d_enh_t *g_enh_pass;                      /* emitting the enhanced picture's triangles, for this one */
/* While set, the game's own batch marks there (enh_since) the pixels its
 * triangles may touch, an edge of theirs in the scaled target's finer pixels
 * too: all that their corners span. */
static uint8_t *g_enh_mark;
static void enh_mark(const rstate_t *st, const rvert_t *a, const rvert_t *b, const rvert_t *c) {
    float l = fminf(a->x, fminf(b->x, c->x)), r = fmaxf(a->x, fmaxf(b->x, c->x));
    float t = fminf(a->y, fminf(b->y, c->y)), o = fmaxf(a->y, fmaxf(b->y, c->y));
    if (!(l < (float)st->clip_r && r >= (float)st->clip_l && t < (float)st->clip_b && o >= (float)st->clip_t)) return;
    int x0 = l > (float)st->clip_l ? (int)l : st->clip_l, x1 = r < (float)st->clip_r - 1 ? (int)r + 1 : st->clip_r;
    int y0 = t > (float)st->clip_t ? (int)t : st->clip_t, y1 = o < (float)st->clip_b - 1 ? (int)o + 1 : st->clip_b;
    for (int y = y0; y < y1; y++) memset(g_enh_mark + (size_t)y * (size_t)st->target->w + x0, 1, (size_t)(x1 - x0));
}
static void tri(const rstate_t *st, const rvert_t *a, const rvert_t *b, const rvert_t *c) {
    if (g_enh_mark) enh_mark(st, a, b, c);
    if (g_enh_pass) g_enh_pass->triangle(st, a, b, c); else if (hle_d3d_gpu) hle_d3d_gpu->triangle(st, a, b, c); else d3d_raster_submit_triangle(st, a, b, c);
}
static void line(const rstate_t *st, const rvert_t *a, const rvert_t *b) {
    if (g_enh_mark) enh_mark(st, a, b, b);
    if (g_enh_pass) g_enh_pass->line(st, a, b); else if (hle_d3d_gpu) hle_d3d_gpu->line(st, a, b); else d3d_raster_submit_line(st, a, b);
}

/* Enhanced rendering, ahead of its block by the drawing: the size a host
 * asked for (0: off), Hor+ widescreen flag, optional post-composite hook,
 * the vertex transform of the pass being emitted, and the pieces clear() /
 * Release() mirror into the scaled target. */
static int g_enh_w, g_enh_h, g_enh_wide;
static hle_d3d_composite_fn g_enh_composite_hook;
static hle_d3d_layer_fn g_enh_layer_hook;
static float g_vscale_x = 1, g_vscale_y = 1, g_voff_x = 0;   /* vertex() applies them; identity outside the scaled pass */
struct d3ddev_s;
static void enh_clear_rect(struct d3ddev_s *d, surf_t *t, int l, int tp, int r, int b, uint32_t flags, uint32_t argb, float z);
static void enh_after_clear(struct d3ddev_s *d, surf_t *t);
static void enh_release(struct d3ddev_s *d);

/* ---- the device ---- */
#define NRS 256
#define NTSS 32
typedef struct d3ddev_s {
    uint32_t self, target;                               /* the render target's surface object */
    uint32_t rs[NRS];
    uint32_t tss[2][NTSS];
    uint32_t tex[2];                                     /* IDirect3DTexture2 objects */
    uint32_t viewport;                                   /* current IDirect3DViewport3 */
    float world[16], view[16], proj[16];
    int scene;
    uint32_t prims, tris;
    uint8_t *tlv;                                        /* DirectX 3: the processed vertices (D3DTLVERTEX), host memory */
    uint32_t ntlv;
    /* Enhanced rendering (hle_d3d_render_size): the batches again, into a
     * bigger target of our own. enh_e is the target as this layer last
     * left it, so what differs from it is the CPU's drawing. */
    surf_t *enh_t;                                       /* the target enh_s shadows */
    surf_t *enh_s, *enh_z;                               /* the scaled target and its z-buffer */
    uint8_t *enh_e;                                      /* enh_t's pixels as the layer left them */
    uint8_t *enh_mask;                                   /* enh_t's size: 1 where CPU drew 2D over 3D */
    uint8_t *enh_since;                                  /* enh_t's size: 1 where 3D may have drawn in this frame since the CPU did */
    uint8_t *enh_want;                                   /* a row of enh_t's: what to paint (enh_row) */
    int enh_fresh;                                       /* enh_e is current (else the next sync paints all) */
    int enh_drew;                                        /* the layer drew since enh_e was taken */
    int enh_frame_3d;                                    /* any 3D draw or clear ran since the last Flip */
    int enh_wide;                                        /* g_enh_wide when enh_s was made */
    int enh_cpu;                                         /* DirectDraw touched enh_t since the last sync: the CPU may have drawn */
    int enh_view[4];                                     /* where 3D drew or cleared in enh_t since the last Flip (left, top, right, bottom) */
    uint32_t *enh_c;                                     /* the composite, XRGB8888 at the render size */
    unsigned enh_seq;                                    /* the Flips composed */
    /* Drawn by the card (hle_d3d_enh): enh_s and enh_z have no pixels here,
     * and enh_c is the card's picture, read back only when asked for. */
    const d3d_enh_t *enh_card;                           /* whose target it is; NULL: d3d_raster.c's */
    uint32_t *enh_ov;                                    /* enh_t's size: the CPU's drawing that the card's target lacks */
    int enh_owed[4];                                     /* ...and where in it that is; right 0: nowhere */
    uint32_t *enh_over;                                  /* enh_t's size: what the card lays over its finished picture */
    uint32_t *enh_layer;                                 /* the host's layer (hle_d3d_layer_hook) */
    unsigned enh_read;                                   /* the enh_seq that enh_c holds */
} d3ddev_t;
typedef struct {
    uint32_t self, device;
    int x, y, w, h;
    float cx, cy, cw, ch, minz, maxz;                    /* the clip volume (D3DVIEWPORT2) */
    uint32_t background;                                 /* a material handle */
} vp_t;
typedef struct { uint32_t self, surface; } tex_t;
typedef struct { uint32_t self; float diffuse[4]; } mat_t;
typedef struct { uint32_t self, fvf, count, size; uint8_t *data; } vb_t;

#define DEV(o) ((d3ddev_t *)hle_ptr(MEM32((o) + 8)))
#define VP(o)  ((vp_t *)hle_ptr(MEM32((o) + 8)))
#define TEX(o) ((tex_t *)hle_ptr(MEM32((o) + 8)))
#define MAT(o) ((mat_t *)hle_ptr(MEM32((o) + 8)))
#define VB(o)  ((vb_t *)hle_ptr(MEM32((o) + 8)))

static uint32_t new_obj(uint32_t vt, uint32_t state) {
    uint32_t o = hle_com_new(vt, 12);
    MEM32(o + 8) = state;
    return o;
}
static void identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
static float fl(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

/* ---- the device description: a HAL with hardware rasterisation ---- */
static void put_primcaps(uint32_t p) {
    MEM32(p) = 56;
    MEM32(p + 4) = 0x00000002u | 0x00000004u | 0x00000008u | 0x00000010u;   /* MASKZ, LINEPATTERNREP, CULLNONE/CW/CCW */
    MEM32(p + 8) = 0x00000001u | 0x00000010u | 0x00000020u | 0x00000080u | 0x00000100u | 0x00002000u
                 | 0x00004000u | 0x00100000u | 0x00200000u;               /* DITHER ZTEST SUBPIXEL FOGVERTEX FOGTABLE LODBIAS ZBIAS WFOG ZFOG */
    MEM32(p + 12) = 0xFF;                                                     /* every z compare */
    MEM32(p + 16) = 0x1FFF, MEM32(p + 20) = 0x1FFF;                          /* every blend */
    MEM32(p + 24) = 0xFF;                                                     /* every alpha compare */
    MEM32(p + 28) = 0x00000008u | 0x00000200u | 0x00004000u | 0x00080000u;  /* gouraud RGB, specular, alpha, fog */
    if (hle_d3d_dx3) MEM32(p + 28) |= 0x00000002u | 0x00040000u;             /* flat RGB, flat fog: DirectX 3 games ask */
    MEM32(p + 32) = 0x00000001u | 0x00000002u | 0x00000004u | 0x00000008u | 0x00000040u;   /* PERSPECTIVE POW2 ALPHA TRANSPARENCY SQUAREONLY */
    MEM32(p + 36) = 0x0303033Fu;                                             /* nearest, linear, mipmaps */
    MEM32(p + 40) = 0xFF;                                                     /* every legacy texture blend */
    MEM32(p + 44) = 0x0F;                                                     /* wrap, mirror, clamp, border */
}
static void put_devdesc(uint32_t d, int hal) {
    uint32_t size = MEM32(d) ? MEM32(d) : 252;
    if (size > 252) size = 252;
    memset(hle_ptr(d + 4), 0, size - 4);
    if (!hal) return;                                    /* the HEL: nothing in software, the HAL does it all */
    MEM32(d + 4) = 0x7FF;                                /* every field valid */
    MEM32(d + 8) = 2;                                    /* D3DCOLOR_RGB */
    MEM32(d + 12) = 0x00000001u | 0x00000010u | 0x00000040u | 0x00000100u | 0x00000200u | 0x00000400u
                  | 0x00000800u | 0x00002000u | 0x00080000u;                 /* float TL, system/video memory, drawprimitive(2), HW raster */
    MEM32(d + 16) = 8, MEM32(d + 20) = 1;               /* transform caps: clip */
    MEM32(d + 24) = 1;                                   /* bClipping */
    MEM32(d + 28) = 16, MEM32(d + 32) = 7, MEM32(d + 36) = 2, MEM32(d + 40) = 8;   /* lighting caps */
    put_primcaps(d + 44);
    put_primcaps(d + 100);
    MEM32(d + 156) = 0x00000400u | 0x00000100u;          /* DDBD_16, DDBD_32 */
    MEM32(d + 160) = 0x00000400u;                        /* a 16-bit z-buffer */
    MEM32(d + 164) = 0, MEM32(d + 168) = 65535;
    if (size >= 252) {
        MEM32(d + 172) = 1, MEM32(d + 176) = 1, MEM32(d + 180) = 2048, MEM32(d + 184) = 2048;
        MEM32(d + 204) = 2048, MEM32(d + 208) = 2048, MEM32(d + 212) = 1;
        float gb[4] = { -2048, -2048, 2048, 2048 };
        memcpy(hle_ptr(d + 216), gb, 16);
        MEM32(d + 240) = 0x00080001u;                    /* FVF: one texture coordinate set, do not strip elements */
        MEM32(d + 244) = 0x0001FFFFu;                    /* the common texture ops */
        MEM16(d + 248) = 2, MEM16(d + 250) = 1;          /* blend stages, simultaneous textures */
    }
}

/* ---- pixel formats offered ---- */
static void put_pixfmt(uint32_t pf, uint32_t flags, int bits, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    memset(hle_ptr(pf), 0, 32);
    MEM32(pf) = 32, MEM32(pf + 4) = flags, MEM32(pf + 12) = (uint32_t)bits;
    MEM32(pf + 16) = r, MEM32(pf + 20) = g, MEM32(pf + 24) = b, MEM32(pf + 28) = a;
}

/* ---- IDirect3D3 ---- */
static void d3_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0xBB223240u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }
    char s[40];
    hle_guid_string((const uint8_t *)APTR(1), s);
    T("IDirect3D3::QueryInterface %s: not served\n", s);
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void d3_Release(void) { uint32_t n = MEM32(A32(0) + 4) ? --MEM32(A32(0) + 4) : 0; RET(n, 1); }
static const uint8_t IID_HAL[16] = { 0xE0, 0x3D, 0xE6, 0x84, 0xAA, 0x46, 0xCF, 0x11, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E };
static const uint8_t IID_RGB[16] = { 0x60, 0x5C, 0x66, 0xA4, 0x73, 0x26, 0xCF, 0x11, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56 };
/* Windows lists the software "RGB Emulation" device before the HAL, and a
 * game may count on that order: GTA2's d3ddll.dll asks for "the second
 * device its callback accepted", which on any Windows is the HAL. So two
 * are enumerated, as there: RGB Emulation (a HEL description, an empty HAL
 * one), then the HAL. Both create the same device here. */
static void d3_EnumDevices(void) {                       /* (this, callback, ctx) */
    static uint32_t guid[2], name[2];
    if (!guid[0]) {
        guid[0] = hle_va(hle_alloc(16)), memcpy(hle_ptr(guid[0]), IID_RGB, 16);
        guid[1] = hle_va(hle_alloc(16)), memcpy(hle_ptr(guid[1]), IID_HAL, 16);
        name[0] = hle_guest_strdup("RGB Emulation"), name[1] = hle_guest_strdup("Direct3D HAL");
    }
    T("EnumDevices -> 0x%08X\n", A32(1));
    for (int i = 0; i < 2; i++) {
        uint32_t mark = hle_scratch_mark(), hal = hle_scratch(252), hel = hle_scratch(252);
        MEM32(hal) = MEM32(hel) = 252;
        put_devdesc(hal, i == 1);
        put_devdesc(hel, i == 0);
        if (i == 0) MEM32(hel + 12) &= ~0x00080000u;     /* RGB Emulation: no hardware rasterisation */
        uint32_t a[6] = { guid[i], name[i], name[i], hal, hel, A32(2) };
        uint32_t more = hle_call_guest(A32(1), 6, a);
        hle_scratch_release(mark);
        if (!more) break;                                /* D3DENUMRET_CANCEL */
    }
    RET(D3D_OK, 3);
}
static void d3_FindDevice(void) {                        /* (this, search, result) */
    uint32_t r = A32(2);
    if (!r) RET(DDERR_INVALIDPARAMS, 3);
    memcpy(hle_ptr(r + 4), IID_HAL, 16);
    MEM32(r + 20) = 252, put_devdesc(r + 20, 1);
    MEM32(r + 20 + 252) = 252, put_devdesc(r + 20 + 252, 0);
    RET(D3D_OK, 3);
}
static void dev_reset(d3ddev_t *d) {
    memset(d->rs, 0, sizeof d->rs);
    memset(d->tss, 0, sizeof d->tss);
    d->rs[7] = 1;                                        /* ZENABLE: on with a z-buffer */
    d->rs[8] = 3, d->rs[9] = 2;                          /* FILLMODE solid, SHADEMODE gouraud */
    d->rs[14] = 1;                                       /* ZWRITEENABLE */
    d->rs[17] = 1, d->rs[18] = 1;                        /* TEXTUREMAG, TEXTUREMIN: nearest */
    d->rs[19] = 2, d->rs[20] = 1;                        /* SRCBLEND one, DESTBLEND zero */
    d->rs[22] = 3;                                       /* CULLMODE ccw */
    d->rs[23] = 4;                                       /* ZFUNC lessequal */
    d->rs[25] = 8;                                       /* ALPHAFUNC always */
    d->rs[44] = d->rs[45] = 1;                           /* TEXTUREADDRESSU/V wrap */
    d->rs[137] = 1;                                      /* LIGHTING */
    for (int s = 0; s < 2; s++) {
        d->tss[s][1] = s == 0 ? 4 : 1;                   /* COLOROP: modulate, then disable */
        d->tss[s][2] = 2, d->tss[s][3] = 1;              /* COLORARG1 texture, COLORARG2 current */
        d->tss[s][4] = s == 0 ? 2 : 1;                   /* ALPHAOP: select arg1 */
        d->tss[s][5] = 2, d->tss[s][6] = 1;
        d->tss[s][13] = d->tss[s][14] = 1;               /* ADDRESSU/V wrap */
        d->tss[s][16] = d->tss[s][17] = d->tss[s][18] = 1;   /* MAG/MIN point, MIP none */
    }
    identity(d->world), identity(d->view), identity(d->proj);
}
static void d3_CreateDevice(void) {                      /* (this, guid, surface, &device, outer) */
    d3ddev_t *d = (d3ddev_t *)hle_alloc(sizeof *d);
    dev_reset(d);
    d->target = A32(2);
    if (A32(2)) MEM32(A32(2) + 4)++;
    surf_t *t = hle_dd_surf(A32(2));
    if (t && !t->zbuf) d->rs[7] = 0;
    uint32_t o = new_obj(g_vt_dev, hle_va(d));
    d->self = o;
    if (!hle_d3d_gpu) hle_dd_access_hook = d3d_raster_flush;   /* DirectDraw touching any surface: draw what is queued first */
    T("CreateDevice on 0x%08X (%dx%d, z-buffer %s) -> 0x%08X\n", A32(2), t ? t->w : 0, t ? t->h : 0,
      t && t->zbuf ? "yes" : "no", o);
    fprintf(stderr, "[d3d] CreateDevice %dx%d%s\n", t ? t->w : 0, t ? t->h : 0, t && t->zbuf ? " with a z-buffer" : "");
    MEM32(A32(3)) = o;
    RET(D3D_OK, 5);
}
static void d3_CreateViewport(void) {                    /* (this, &vp, outer) */
    vp_t *v = (vp_t *)hle_alloc(sizeof *v);
    v->cx = -1, v->cy = 1, v->cw = 2, v->ch = 2, v->maxz = 1;
    uint32_t o = new_obj(g_vt_vp, hle_va(v));
    v->self = o;
    MEM32(A32(1)) = o;
    RET(D3D_OK, 3);
}
static void d3_CreateMaterial(void) {
    mat_t *m = (mat_t *)hle_alloc(sizeof *m);
    uint32_t o = new_obj(g_vt_mat, hle_va(m));
    m->self = o;
    MEM32(A32(1)) = o;
    RET(D3D_OK, 3);
}
static void d3_CreateLight(void) { MEM32(A32(1)) = new_obj(g_vt_light, 0); RET(D3D_OK, 3); }
static uint32_t fvf_size(uint32_t fvf) {
    uint32_t n = 0;
    switch (fvf & 0x00E) {
    case 0x002: n = 12; break;                           /* XYZ */
    case 0x004: n = 16; break;                           /* XYZRHW */
    case 0x006: n = 16; break; case 0x008: n = 20; break; case 0x00A: n = 24; break;
    case 0x00C: n = 28; break; case 0x00E: n = 32; break;
    }
    if (fvf & 0x010) n += 12;                            /* NORMAL */
    if (fvf & 0x020) n += 4;                             /* RESERVED1 */
    if (fvf & 0x040) n += 4;                             /* DIFFUSE */
    if (fvf & 0x080) n += 4;                             /* SPECULAR */
    n += 8u * ((fvf >> 8) & 0xF);                        /* two floats a texture coordinate set */
    return n;
}
static void d3_CreateVertexBuffer(void) {                /* (this, &desc, &vb, flags, outer) */
    uint32_t desc = A32(1);
    vb_t *v = (vb_t *)hle_alloc(sizeof *v);
    v->fvf = MEM32(desc + 8), v->count = MEM32(desc + 12);
    v->size = fvf_size(v->fvf) * v->count;
    v->data = (uint8_t *)hle_alloc(v->size + 16);
    uint32_t o = new_obj(g_vt_vb, hle_va(v));
    v->self = o;
    MEM32(A32(2)) = o;
    RET(D3D_OK, 5);
}
static void d3_EnumZBufferFormats(void) {                /* (this, guid, callback, ctx) */
    uint32_t mark = hle_scratch_mark(), pf = hle_scratch(32);
    put_pixfmt(pf, 0x400, 16, 0, 0xFFFF, 0, 0);          /* DDPF_ZBUFFER, 16 bits */
    uint32_t a[2] = { pf, A32(3) };
    hle_call_guest(A32(2), 2, a);
    hle_scratch_release(mark);
    RET(D3D_OK, 4);
}
static void d3_EvictManagedTextures(void) { RET(D3D_OK, 1); }

/* ---- textures: a surface's other face ---- */
#define MAX_TEX 4096
static uint32_t g_tex_surf[MAX_TEX], g_tex_obj[MAX_TEX];
static int g_ntex;
/* The texture face of a surface, one for each interface's table (vt):
 * IDirect3DTexture2's, or IDirect3DTexture's (DirectX 2 and 3). */
static uint32_t texture_for(uint32_t surface, uint32_t vt) {
    for (int i = 0; i < g_ntex; i++)
        if (g_tex_surf[i] == surface && MEM32(g_tex_obj[i]) == vt) { MEM32(g_tex_obj[i] + 4)++; return g_tex_obj[i]; }
    tex_t *t = (tex_t *)hle_alloc(sizeof *t);
    t->surface = surface;
    uint32_t o = new_obj(vt, hle_va(t));
    t->self = o;
    MEM32(surface + 4)++;                                /* the texture holds its surface */
    if (g_ntex < MAX_TEX) g_tex_surf[g_ntex] = surface, g_tex_obj[g_ntex++] = o;
    return o;
}
static void tx_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) {
        tex_t *t = TEX(self);
        for (int i = 0; i < g_ntex; i++) if (g_tex_obj[i] == self) { g_tex_obj[i] = g_tex_obj[--g_ntex]; g_tex_surf[i] = g_tex_surf[g_ntex]; break; }
        uint32_t s = t->surface;
        hle_free(t);
        hle_com_free(self);
        if (MEM32(s + 4) > 1) MEM32(s + 4)--;            /* the hold on the surface; the game's own Release frees it */
    }
    RET(n, 1);
}
static void tx_QueryInterface(void) {                    /* the texture, or the surface it is */
    tex_t *t = TEX(A32(0));
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0x93281502u || d1 == 0x2CDCD9E0u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }   /* Texture2, Texture */
    if (d1 == 0 || d1 == 0x6C14DB81u || d1 == 0x57805885u || d1 == 0xDA044E00u || d1 == 0x0B2B8630u) {
        MEM32(A32(2)) = t->surface; MEM32(t->surface + 4)++; RET(D3D_OK, 3);
    }
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void tx_GetHandle(void) { if (A32(2)) MEM32(A32(2)) = A32(0); RET(D3D_OK, 3); }   /* the handle is the object */
static void tx_PaletteChanged(void) { RET(D3D_OK, 3); }
void (*hle_d3d_texture_load_hook)(uint32_t surface);
void hle_d3d_texture_picture(uint32_t surface, const uint32_t *argb, int w, int h) {
    surf_t *s = hle_dd_surf(surface);
    if (!s || (argb && (w < 1 || h < 1))) return;
    flush();                                             /* what is drawn already has the old one */
    s->pic = argb, s->pic_w = argb ? w : 0, s->pic_h = argb ? h : 0;
    s->gen++;
}
static void tx_Load(void) {                              /* (this, source texture): copy its pixels, every level */
    flush();
    surf_t *d = hle_dd_surf(TEX(A32(0))->surface), *s = A32(1) ? hle_dd_surf(TEX(A32(1))->surface) : NULL;
    for (; d && s; d = d->mip, s = s->mip) {
        int rows = d->h < s->h ? d->h : s->h, bytes = (d->w < s->w ? d->w : s->w) * (d->bpp / 8);
        for (int y = 0; y < rows; y++)
            memcpy(d->px + (size_t)y * (size_t)d->pitch, s->px + (size_t)y * (size_t)s->pitch, (size_t)bytes);
        d->ck_src = s->ck_src, d->ck_lo = s->ck_lo, d->ck_hi = s->ck_hi;
        d->gen++;
        if (s->palette && !d->palette) d->palette = s->palette, MEM32(s->palette + 4)++;
        d->pic = NULL;
    }
    if (hle_d3d_texture_load_hook) hle_d3d_texture_load_hook(TEX(A32(0))->surface);
    RET(D3D_OK, 2);
}
/* IDirectDrawSurface::QueryInterface's answer for IID_IDirect3DTexture2,
 * and IDirectDraw's for IID_IDirect3D3 (ddraw.c). */
uint32_t hle_d3d_surface_query(uint32_t surface, const uint8_t *iid);
uint32_t hle_d3d_query(const uint8_t *iid);

/* ---- materials and lights ---- */
static void mt_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { hle_free(MAT(self)); hle_com_free(self); }
    RET(n, 1);
}
static void mt_SetMaterial(void) {                       /* D3DMATERIAL: size, then diffuse r, g, b, a */
    mat_t *m = MAT(A32(0));
    for (int i = 0; i < 4; i++) m->diffuse[i] = fl(MEM32(A32(1) + 4 + 4 * (uint32_t)i));
    RET(D3D_OK, 2);
}
static void mt_GetMaterial(void) {
    mat_t *m = MAT(A32(0));
    for (int i = 0; i < 4; i++) memcpy(hle_ptr(A32(1) + 4 + 4 * (uint32_t)i), &m->diffuse[i], 4);
    RET(D3D_OK, 2);
}
static void mt_GetHandle(void) { if (A32(2)) MEM32(A32(2)) = A32(0); RET(D3D_OK, 3); }
static void lt_Release(void) { uint32_t self = A32(0), n = --MEM32(self + 4); if (!n) hle_com_free(self); RET(n, 1); }
static void ok1(void) { RET(D3D_OK, 1); }
static void ok2(void) { RET(D3D_OK, 2); }
static void ok3(void) { RET(D3D_OK, 3); }
static void ok4(void) { RET(D3D_OK, 4); }
static void ok5(void) { RET(D3D_OK, 5); }

/* ---- viewports ---- */
static void vp_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { hle_free(VP(self)); hle_com_free(self); }
    RET(n, 1);
}
static void vp_GetViewport2(void) {                      /* D3DVIEWPORT2 */
    vp_t *v = VP(A32(0));
    uint32_t p = A32(1);
    MEM32(p + 4) = (uint32_t)v->x, MEM32(p + 8) = (uint32_t)v->y, MEM32(p + 12) = (uint32_t)v->w, MEM32(p + 16) = (uint32_t)v->h;
    float f[6] = { v->cx, v->cy, v->cw, v->ch, v->minz, v->maxz };
    memcpy(hle_ptr(p + 20), f, 24);
    RET(D3D_OK, 2);
}
static void vp_SetViewport2(void) {
    vp_t *v = VP(A32(0));
    uint32_t p = A32(1);
    v->x = (int)MEM32(p + 4), v->y = (int)MEM32(p + 8), v->w = (int)MEM32(p + 12), v->h = (int)MEM32(p + 16);
    v->cx = fl(MEM32(p + 20)), v->cy = fl(MEM32(p + 24)), v->cw = fl(MEM32(p + 28)), v->ch = fl(MEM32(p + 32));
    v->minz = fl(MEM32(p + 36)), v->maxz = fl(MEM32(p + 40));
    if (v->maxz <= v->minz) v->minz = 0, v->maxz = 1;
    T("SetViewport2 %d,%d %dx%d z %.2f..%.2f\n", v->x, v->y, v->w, v->h, v->minz, v->maxz);
    RET(D3D_OK, 2);
}
static void vp_SetViewport(void) {                       /* D3DVIEWPORT: the old one, scale-based */
    vp_t *v = VP(A32(0));
    uint32_t p = A32(1);
    v->x = (int)MEM32(p + 4), v->y = (int)MEM32(p + 8), v->w = (int)MEM32(p + 12), v->h = (int)MEM32(p + 16);
    v->cx = -1, v->cy = 1, v->cw = 2, v->ch = 2;
    v->minz = fl(MEM32(p + 36)), v->maxz = fl(MEM32(p + 40));
    if (v->maxz <= v->minz) v->minz = 0, v->maxz = 1;
    RET(D3D_OK, 2);
}
static void vp_GetViewport(void) { vp_GetViewport2(); }
static void vp_SetBackground(void) { VP(A32(0))->background = A32(1); RET(D3D_OK, 2); }
static void vp_GetBackground(void) { if (A32(1)) MEM32(A32(1)) = VP(A32(0))->background; if (A32(2)) MEM32(A32(2)) = 1; RET(D3D_OK, 3); }
static void vp_GetBackgroundDepth(void) { if (A32(1)) MEM32(A32(1)) = 0; if (A32(2)) MEM32(A32(2)) = 0; RET(D3D_OK, 3); }
static void clear(vp_t *v, uint32_t nrects, uint32_t rects, uint32_t flags, uint32_t argb, float z) {
    if (!hle_d3d_gpu) flush();
    d3ddev_t *d = v->device ? DEV(v->device) : NULL;
    surf_t *t = d ? hle_dd_surf(d->target) : NULL;
    if (!t) return;
    for (uint32_t i = 0; i < (nrects ? nrects : 1); i++) {
        int l = v->x, tp = v->y, r = v->x + v->w, b = v->y + v->h;
        if (nrects && rects) l = (int)MEM32(rects + 16 * i), tp = (int)MEM32(rects + 16 * i + 4),
                             r = (int)MEM32(rects + 16 * i + 8), b = (int)MEM32(rects + 16 * i + 12);
        if (l < 0) l = 0;
        if (tp < 0) tp = 0;
        if (r > t->w) r = t->w;
        if (b > t->h) b = t->h;
        if (hle_d3d_gpu) {
            if (l < r && tp < b) hle_d3d_gpu->clear(t, l, tp, r, b, flags & 3, argb, z);
            continue;
        }
        if (flags & 1) {                                 /* D3DCLEAR_TARGET */
            uint32_t c = d3d_pack(t, (float)((argb >> 16) & 0xFF) / 255.f, (float)((argb >> 8) & 0xFF) / 255.f,
                                  (float)(argb & 0xFF) / 255.f, (float)(argb >> 24) / 255.f);
            for (int y = tp; y < b; y++)
                for (int x = l; x < r; x++) {
                    uint8_t *p = t->px + (size_t)y * (size_t)t->pitch;
                    if (t->bpp == 16) ((uint16_t *)p)[x] = (uint16_t)c; else if (t->bpp == 32) ((uint32_t *)p)[x] = c;
                }
        }
        if ((flags & 2) && t->zbuf) {                    /* D3DCLEAR_ZBUFFER */
            surf_t *zb = t->zbuf;
            uint16_t zv = (uint16_t)((z < 0 ? 0 : z > 1 ? 1 : z) * 65535.f);
            for (int y = tp; y < b && y < zb->h; y++)
                for (int x = l; x < r && x < zb->w; x++) ((uint16_t *)(zb->px + (size_t)y * (size_t)zb->pitch))[x] = zv;
        }
        enh_clear_rect(d, t, l, tp, r, b, flags, argb, z);   /* the scaled target clears with it */
    }
    enh_after_clear(d, t);
    if (!hle_d3d_gpu) hle_dd_mark(t);
}
static void vp_Clear(void) {                             /* (this, count, rects, flags): the background material */
    vp_t *v = VP(A32(0));
    uint32_t argb = 0;
    if (v->background) {
        mat_t *m = MAT(v->background);
        argb = (uint32_t)(m->diffuse[3] * 255) << 24 | (uint32_t)(m->diffuse[0] * 255) << 16 |
               (uint32_t)(m->diffuse[1] * 255) << 8 | (uint32_t)(m->diffuse[2] * 255);
    }
    clear(v, A32(1), A32(2), A32(3), argb, 1.0f);
    RET(D3D_OK, 4);
}
static void vp_Clear2(void) {                            /* (this, count, rects, flags, color, z, stencil) */
    clear(VP(A32(0)), A32(1), A32(2), A32(3), A32(4), fl(A32(5)));
    RET(D3D_OK, 7);
}
static void vp_NextLight(void) { if (A32(2)) MEM32(A32(2)) = 0; RET(D3DERR_NOTFOUND, 4); }

/* ---- the device's methods ---- */
static void dv_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0xB0AB3B60u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void dv_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { flush(); enh_release(DEV(self)); hle_free(DEV(self)); hle_com_free(self); }
    RET(n, 1);
}
static void dv_GetCaps(void) { if (A32(1)) put_devdesc(A32(1), 1); if (A32(2)) put_devdesc(A32(2), 0); RET(D3D_OK, 3); }
static void dv_GetStats(void) { RET(D3D_OK, 2); }
static void dv_AddViewport(void) {
    vp_t *v = VP(A32(1));
    v->device = A32(0);
    MEM32(A32(1) + 4)++;
    if (!DEV(A32(0))->viewport) DEV(A32(0))->viewport = A32(1);
    RET(D3D_OK, 2);
}
static void dv_DeleteViewport(void) { if (DEV(A32(0))->viewport == A32(1)) DEV(A32(0))->viewport = 0; RET(D3D_OK, 2); }
static void dv_NextViewport(void) { if (A32(2)) MEM32(A32(2)) = 0; RET(D3DERR_NOTFOUND, 4); }
static void dv_EnumTextureFormats(void) {                /* (this, callback, ctx) */
    static const uint32_t f[][6] = {
        { 0x40, 16, 0xF800, 0x07E0, 0x001F, 0 },                         /* RGB 565 */
        { 0x41, 16, 0x7C00, 0x03E0, 0x001F, 0x8000 },                   /* ARGB 1555 */
        { 0x41, 16, 0x0F00, 0x00F0, 0x000F, 0xF000 },                   /* ARGB 4444 */
        { 0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000u },              /* ARGB 8888 */
    };
    uint32_t mark = hle_scratch_mark(), pf = hle_scratch(32);
    for (int i = 0; i < 4; i++) {
        put_pixfmt(pf, f[i][0], (int)f[i][1], f[i][2], f[i][3], f[i][4], f[i][5]);
        uint32_t a[2] = { pf, A32(2) };
        if (!hle_call_guest(A32(1), 2, a)) break;        /* D3DENUMRET_CANCEL */
    }
    hle_scratch_release(mark);
    RET(D3D_OK, 3);
}
static void dv_BeginScene(void) { DEV(A32(0))->scene = 1; RET(D3D_OK, 1); }
static void dv_EndScene(void) {
    d3ddev_t *d = DEV(A32(0));
    d->scene = 0;
    if (hle_d3d_gpu) hle_d3d_gpu->end_scene(hle_dd_surf(d->target)); else d3d_raster_flush();
    static int fps = -1;
    static uint32_t t0, frames, tris0, dev;
    if (fps < 0) fps = getenv("HLE_D3DFPS") != NULL;
    if (fps) {                                           /* HLE_D3DFPS: scenes a second, every five */
        uint32_t now = hle_ticks_ms();
        if (d->self != dev) dev = d->self, t0 = 0, frames = 0;   /* counted per device */
        frames++;
        if (!t0) t0 = now, tris0 = d->tris;
        else if (now - t0 >= 5000) {
            fprintf(stderr, "[d3d] %.1f scenes/s, %u triangles a scene\n", frames * 1000.0 / (now - t0),
                    frames ? (d->tris - tris0) / frames : 0);
            t0 = now, frames = 0, tris0 = d->tris;
        }
    }
    surf_t *t = hle_dd_surf(d->target);
    if (t && !hle_d3d_gpu) hle_dd_mark(t);
    RET(D3D_OK, 1);
}
static void dv_GetDirect3D(void) { MEM32(A32(1)) = g_d3d; MEM32(g_d3d + 4)++; RET(D3D_OK, 2); }
static void dv_SetCurrentViewport(void) { DEV(A32(0))->viewport = A32(1); if (A32(1)) VP(A32(1))->device = A32(0); RET(D3D_OK, 2); }
static void dv_GetCurrentViewport(void) {
    uint32_t v = DEV(A32(0))->viewport;
    MEM32(A32(1)) = v;
    if (v) MEM32(v + 4)++;
    RET(v ? D3D_OK : D3DERR_NOTFOUND, 2);
}
static void dv_SetRenderTarget(void) {
    d3ddev_t *d = DEV(A32(0));
    flush();
    if (A32(1)) MEM32(A32(1) + 4)++;
    d->target = A32(1);
    RET(D3D_OK, 3);
}
static void dv_GetRenderTarget(void) { uint32_t t = DEV(A32(0))->target; MEM32(A32(1)) = t; if (t) MEM32(t + 4)++; RET(D3D_OK, 2); }
static void dv_GetRenderState(void) { uint32_t s = A32(1); MEM32(A32(2)) = s < NRS ? DEV(A32(0))->rs[s] : 0; RET(D3D_OK, 3); }
static void set_rs(d3ddev_t *d, uint32_t s, uint32_t v) {
    if (s < NRS) d->rs[s] = v;
    if (s == 1) d->tex[0] = v;                           /* TEXTUREHANDLE: the texture object */
    if (s == 21) {                                       /* TEXTUREMAPBLEND, as stage 0's operations */
        uint32_t *t = d->tss[0];
        switch (v) {
        case 1: case 7: t[1] = 2, t[2] = 2, t[4] = 2, t[5] = 2; break;          /* DECAL, COPY */
        case 2: t[1] = 4, t[2] = 2, t[3] = 0, t[4] = 2, t[5] = 2; break;       /* MODULATE */
        case 3: t[1] = 13, t[2] = 2, t[3] = 0, t[4] = 3, t[6] = 0; break;      /* DECALALPHA */
        case 4: t[1] = 4, t[2] = 2, t[3] = 0, t[4] = 4, t[5] = 2, t[6] = 0; break;   /* MODULATEALPHA */
        case 8: t[1] = 7, t[2] = 2, t[3] = 0, t[4] = 3, t[6] = 0; break;       /* ADD */
        }
    }
}
static void dv_SetRenderState(void) { set_rs(DEV(A32(0)), A32(1), A32(2)); RET(D3D_OK, 3); }
static void dv_GetLightState(void) { MEM32(A32(2)) = 0; RET(D3D_OK, 3); }
static float *transform(d3ddev_t *d, uint32_t type) {
    return type == 1 ? d->world : type == 2 ? d->view : type == 3 ? d->proj : NULL;
}
static void dv_SetTransform(void) {
    float *m = transform(DEV(A32(0)), A32(1));
    if (m) memcpy(m, APTR(2), 64);
    RET(D3D_OK, 3);
}
static void dv_GetTransform(void) {
    float *m = transform(DEV(A32(0)), A32(1));
    if (m) memcpy(APTR(2), m, 64);
    RET(D3D_OK, 3);
}
static void mul(const float *a, const float *b, float *out) {
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    memcpy(out, r, 64);
}
static void dv_MultiplyTransform(void) {
    float *m = transform(DEV(A32(0)), A32(1));
    if (m) mul((const float *)APTR(2), m, m);
    RET(D3D_OK, 3);
}
static void dv_GetTexture(void) {
    uint32_t t = A32(1) < 2 ? DEV(A32(0))->tex[A32(1)] : 0;
    MEM32(A32(2)) = t;
    if (t) MEM32(t + 4)++;
    RET(D3D_OK, 3);
}
static void dv_SetTexture(void) {
    if (A32(1) < 2) DEV(A32(0))->tex[A32(1)] = A32(2);
    RET(D3D_OK, 3);
}
static void dv_GetTextureStageState(void) {
    uint32_t st = A32(1), ty = A32(2);
    MEM32(A32(3)) = st < 2 && ty < NTSS ? DEV(A32(0))->tss[st][ty] : 0;
    RET(D3D_OK, 4);
}
static void dv_SetTextureStageState(void) {
    uint32_t st = A32(1), ty = A32(2);
    if (st < 2 && ty < NTSS) DEV(A32(0))->tss[st][ty] = A32(3);
    RET(D3D_OK, 4);
}
static void dv_ValidateDevice(void) { if (A32(1)) MEM32(A32(1)) = 1; RET(D3D_OK, 2); }
static void dv_ComputeSphereVisibility(void) {
    uint32_t n = A32(3), out = A32(5);
    for (uint32_t i = 0; i < n; i++) MEM32(out + 4 * i) = 0;          /* everything visible */
    RET(D3D_OK, 6);
}

/* ---- drawing ---- */
static void state_of(d3ddev_t *d, rstate_t *st) {
    memset(st, 0, sizeof *st);
    surf_t *t = hle_dd_surf(d->target);
    st->target = t;
    st->zbuf = t ? t->zbuf : NULL;
    vp_t *v = d->viewport ? VP(d->viewport) : NULL;
    st->clip_l = v ? v->x : 0, st->clip_t = v ? v->y : 0;
    st->clip_r = v ? v->x + v->w : (t ? t->w : 0), st->clip_b = v ? v->y + v->h : (t ? t->h : 0);
    if (st->clip_l < 0) st->clip_l = 0;
    if (st->clip_t < 0) st->clip_t = 0;
    if (t && st->clip_r > t->w) st->clip_r = t->w;
    if (t && st->clip_b > t->h) st->clip_b = t->h;
    if (st->clip_r <= st->clip_l || st->clip_b <= st->clip_t) st->clip_l = st->clip_t = 0, st->clip_r = t ? t->w : 0, st->clip_b = t ? t->h : 0;
    uint32_t *rs = d->rs, *ts = d->tss[0];
    st->zenable = rs[7] != 0, st->zwrite = rs[14] != 0, st->zfunc = (int)rs[23];
    st->alphatest = rs[15] != 0, st->alphafunc = (int)rs[25], st->alpharef = (float)(rs[24] & 0xFF);
    st->blend = rs[27] != 0, st->srcblend = (int)rs[19], st->dstblend = (int)rs[20];
    st->colorkey = rs[41] != 0;
    st->fog = rs[28] != 0;
    st->fog_r = (float)((rs[34] >> 16) & 0xFF) / 255.f, st->fog_g = (float)((rs[34] >> 8) & 0xFF) / 255.f;
    st->fog_b = (float)(rs[34] & 0xFF) / 255.f;
    st->specular = rs[29] != 0;
    st->flat = rs[9] == 1;
    st->cull = (int)rs[22];
    st->bilinear = ts[16] == 2 || ts[16] == 3 || rs[17] == 2;
    st->wrap_u = ts[13] == 1, st->wrap_v = ts[14] == 1;
    st->colorop = (int)ts[1], st->colorarg1 = (int)ts[2], st->colorarg2 = (int)ts[3];
    st->alphaop = (int)ts[4], st->alphaarg1 = (int)ts[5], st->alphaarg2 = (int)ts[6];
    uint32_t tf = rs[60];                                /* TEXTUREFACTOR */
    st->tfactor[0] = (float)((tf >> 16) & 0xFF) / 255.f, st->tfactor[1] = (float)((tf >> 8) & 0xFF) / 255.f;
    st->tfactor[2] = (float)(tf & 0xFF) / 255.f, st->tfactor[3] = (float)(tf >> 24) / 255.f;
    uint32_t tex = d->tex[0];
    st->tex = tex ? hle_dd_surf(TEX(tex)->surface) : NULL;
    if (st->tex && (st->tex->w <= 0 || st->tex->h <= 0 || !st->tex->px)) st->tex = NULL;
    d3d_raster_prepare(st);
}
/* One vertex of any FVF to screen space. 0 if it is behind the eye. */
static int vertex(d3ddev_t *d, const float *mvp, uint32_t fvf, const uint8_t *p, rvert_t *o) {
    float x, y, z, rhw;
    const float *f = (const float *)(const void *)p;
    uint32_t off;
    if ((fvf & 0x00E) == 0x004) {                        /* XYZRHW: screen space already */
        x = f[0], y = f[1], z = f[2], rhw = f[3], off = 16;
    } else {
        float in[4] = { f[0], f[1], f[2], 1 }, c[4];
        for (int j = 0; j < 4; j++) c[j] = in[0] * mvp[j] + in[1] * mvp[4 + j] + in[2] * mvp[8 + j] + in[3] * mvp[12 + j];
        if (c[3] <= 1e-6f) return 0;
        vp_t *v = d->viewport ? VP(d->viewport) : NULL;
        float vx = v ? (float)v->x : 0, vy = v ? (float)v->y : 0, vw = v ? (float)v->w : 640, vh = v ? (float)v->h : 480;
        float cx = v ? v->cx : -1, cy = v ? v->cy : 1, cw = v ? v->cw : 2, ch = v ? v->ch : 2;
        float minz = v ? v->minz : 0, maxz = v ? v->maxz : 1;
        rhw = 1.0f / c[3];
        float nx = c[0] * rhw, ny = c[1] * rhw, nz = c[2] * rhw;
        x = vx + (nx - cx) / cw * vw;
        y = vy + (cy - ny) / ch * vh;
        z = minz + nz * (maxz - minz);
        off = fvf_size(fvf & 0x00E);
    }
    if (fvf & 0x010) off += 12;
    if (fvf & 0x020) off += 4;
    uint32_t dif = 0xFFFFFFFFu, spec = 0xFF000000u;
    if (fvf & 0x040) memcpy(&dif, p + off, 4), off += 4;
    if (fvf & 0x080) memcpy(&spec, p + off, 4), off += 4;
    float u = 0, vv = 0;
    if ((fvf >> 8) & 0xF) memcpy(&u, p + off, 4), memcpy(&vv, p + off + 4, 4);
    o->x = x, o->y = y, o->z = z, o->rhw = rhw;
    o->r = (float)((dif >> 16) & 0xFF) / 255.f, o->g = (float)((dif >> 8) & 0xFF) / 255.f;
    o->b = (float)(dif & 0xFF) / 255.f, o->a = (float)(dif >> 24) / 255.f;
    o->sr = (float)((spec >> 16) & 0xFF) / 255.f, o->sg = (float)((spec >> 8) & 0xFF) / 255.f;
    o->sb = (float)(spec & 0xFF) / 255.f, o->fog = (float)(spec >> 24) / 255.f;
    o->u = u, o->v = vv;
    o->x = o->x * g_vscale_x + g_voff_x, o->y *= g_vscale_y;   /* the enhanced pass's transform; identity otherwise */
    return 1;
}
/* ---- enhanced rendering: the batches again, at the host's size ---- */
static d3ddev_t *g_enh_dev;                              /* the device the composite comes from */
static surf_t *enh_surf_new(int w, int h, int bpp, const surf_t *like, int pixels) {
    surf_t *s = (surf_t *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->w = w, s->h = h, s->bpp = bpp, s->pitch = w * (bpp / 8);
    if (pixels) s->own_px = s->px = (uint8_t *)calloc((size_t)s->pitch * (size_t)h, 1);
    if (pixels && !s->px) { free(s); return NULL; }
    if (like) s->rmask = like->rmask, s->gmask = like->gmask, s->bmask = like->bmask, s->amask = like->amask;
    return s;
}
static void enh_surf_free(surf_t *s) { if (s) { free(s->own_px); free(s); } }
/* Uniform scale and centred 4:3 placement when Hor+ widescreen is active and
 * the enhanced target is wider than the game's; otherwise full-target scale. */
static int enh_geom(const surf_t *t, const surf_t *s, float *kx, float *ky, int *x_off, int *mid_w) {
    if (g_enh_wide && (int64_t)s->w * (int64_t)t->h > (int64_t)t->w * (int64_t)s->h) {
        float sc = (float)s->h / (float)t->h;
        int mw = (int)((float)t->w * sc + 0.5f);
        if (mw > s->w) mw = s->w;
        if (mw < 1) mw = 1;
        int xo = (s->w - mw) / 2;
        if (kx) *kx = sc;
        if (ky) *ky = sc;
        if (x_off) *x_off = xo;
        if (mid_w) *mid_w = mw;
        return 1;
    }
    if (kx) *kx = (float)s->w / (float)t->w;
    if (ky) *ky = (float)s->h / (float)t->h;
    if (x_off) *x_off = 0;
    if (mid_w) *mid_w = s->w;
    return 0;
}
static void enh_clear_wings(const d3ddev_t *d, int x_off, int mid_w) {
    surf_t *s = d->enh_s;
    if (!s || x_off <= 0) return;
    int rx = x_off + mid_w, bpp = s->bpp / 8;
    if (d->enh_card) {
        d->enh_card->clear(0, 0, x_off, s->h, 1, 0xFF000000u, 0), d->enh_card->clear(rx, 0, s->w, s->h, 1, 0xFF000000u, 0);
        return;
    }
    size_t lb = (size_t)x_off * (size_t)bpp;
    size_t rb = rx < s->w ? (size_t)(s->w - rx) * (size_t)bpp : 0;
    for (int y = 0; y < s->h; y++) {
        uint8_t *row = s->px + (size_t)y * (size_t)s->pitch;
        if (lb) memset(row, 0, lb);
        if (rb) memset(row + (size_t)rx * (size_t)bpp, 0, rb);
    }
}
static void enh_release(d3ddev_t *d) {
    if (!d) return;
    if (g_enh_dev == d) g_enh_dev = NULL;
    if (d->enh_card) d->enh_card->close(), d->enh_card = NULL;
    enh_surf_free(d->enh_s), enh_surf_free(d->enh_z);
    free(d->enh_e), free(d->enh_mask), free(d->enh_c), free(d->enh_ov), free(d->enh_over), free(d->enh_since), free(d->enh_want), free(d->enh_layer);
    d->enh_t = NULL, d->enh_s = d->enh_z = NULL;
    d->enh_e = d->enh_mask = d->enh_since = d->enh_want = NULL, d->enh_c = d->enh_ov = d->enh_over = d->enh_layer = NULL;
    d->enh_fresh = d->enh_drew = d->enh_frame_3d = d->enh_wide = d->enh_cpu = 0, d->enh_seq = 0;
}
/* The scaled target for this device and target surface, made or remade when
 * either changes. 0: enhanced rendering is off, or not for this surface. */
static int enh_ensure(d3ddev_t *d, surf_t *t) {
    if (!g_enh_w || !g_enh_h || hle_d3d_gpu || !t || !t->px || t->w <= 0 || t->h <= 0) return 0;
    if (t->bpp != 16 && t->bpp != 32) return 0;
    if (d->enh_t == t && d->enh_s && d->enh_s->w == g_enh_w && d->enh_s->h == g_enh_h &&
        d->enh_s->bpp == t->bpp && d->enh_wide == g_enh_wide && d->enh_card == hle_d3d_enh &&
        (!hle_d3d_enh || hle_d3d_enh->current())) return 1;
    flush();
    enh_release(d);
    if (hle_d3d_enh && !hle_d3d_enh->open(g_enh_w, g_enh_h)) {
        fprintf(stderr, "[d3d] the card has no room for a picture of %dx%d: drawing it in software\n", g_enh_w, g_enh_h);
        hle_d3d_enh = NULL;
    }
    d->enh_card = hle_d3d_enh;
    d->enh_s = enh_surf_new(g_enh_w, g_enh_h, t->bpp, t, d->enh_card == NULL);
    d->enh_z = enh_surf_new(g_enh_w, g_enh_h, 16, NULL, d->enh_card == NULL);
    d->enh_e = (uint8_t *)malloc((size_t)t->pitch * (size_t)t->h);
    d->enh_mask = (uint8_t *)calloc((size_t)t->w * (size_t)t->h, 1);
    d->enh_since = (uint8_t *)calloc((size_t)t->w * (size_t)t->h, 1), d->enh_want = (uint8_t *)calloc((size_t)t->w, 1);
    if (d->enh_card) d->enh_ov = (uint32_t *)calloc((size_t)t->w * (size_t)t->h, 4), d->enh_over = (uint32_t *)calloc((size_t)t->w * (size_t)t->h, 4);
    else d->enh_c = (uint32_t *)malloc((size_t)g_enh_w * (size_t)g_enh_h * 4);
    d->enh_t = (d->enh_s && d->enh_z && d->enh_e && d->enh_mask && d->enh_since && d->enh_want && (d->enh_c || (d->enh_ov && d->enh_over))) ? t : NULL;
    d->enh_fresh = 0, d->enh_drew = 0, d->enh_frame_3d = 0, d->enh_cpu = 0, d->enh_seq = 0;
    memset(d->enh_view, 0, sizeof d->enh_view), memset(d->enh_owed, 0, sizeof d->enh_owed);
    d->enh_wide = g_enh_wide;
    if (d->enh_t) g_enh_dev = d;
    return d->enh_t != NULL;
}
/* enh_e becomes the target as it now stands: everything in it is in the
 * scaled target too. */
static void enh_ack(d3ddev_t *d) {
    surf_t *t = d->enh_t;
    for (int y = 0; y < t->h; y++) memcpy(d->enh_e + (size_t)y * (size_t)t->pitch, t->px + (size_t)y * (size_t)t->pitch, (size_t)t->pitch);
    d->enh_fresh = 1, d->enh_drew = 0;
}
/* Only DirectDraw lets the CPU at the target (Lock, Blt, BltFast, GetDC:
 * ddraw.c's TOUCH, after it has flushed the queue). So the baseline is taken
 * there, once the layer has drawn since the last one, and the next batch or
 * Flip compares against it: once per pass of the CPU's, not per polygon. */
static void (*g_enh_prev_touch)(surf_t *s);
static void enh_touch(surf_t *s) {
    if (g_enh_prev_touch) g_enh_prev_touch(s);
    d3ddev_t *d = g_enh_dev;
    if (!d || !d->enh_t || d->enh_t != s) return;
    if (d->enh_drew) enh_ack(d);
    d->enh_cpu = 1;
}
/* A pixel of a surface in 0xFFRRGGBB. */
static int enh_is565(const surf_t *s) { return s->bpp == 16 && s->rmask == 0xF800 && s->gmask == 0x07E0 && s->bmask == 0x001F; }
static inline uint32_t enh_565(uint32_t v) {
    uint32_t r = v >> 11, g = v >> 5 & 63, b = v & 31;
    return 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}
static uint32_t enh_xrgb(const surf_t *s, int x, int y) {
    const uint8_t *p = s->px + (size_t)y * (size_t)s->pitch;
    if (enh_is565(s)) return enh_565(((const uint16_t *)p)[x]);
    if (s->bpp == 32 && s->rmask == 0x00FF0000 && s->gmask == 0x0000FF00 && s->bmask == 0x000000FF) return ((const uint32_t *)p)[x] | 0xFF000000u;
    float o[4];
    d3d_texel(s, x, y, o, NULL);
    return 0xFF000000u | (uint32_t)(o[0] * 255 + .5f) << 16 | (uint32_t)(o[1] * 255 + .5f) << 8 | (uint32_t)(o[2] * 255 + .5f);
}
/* A rectangle grown to hold another; one with nothing in it has right 0. */
static void enh_grow(int *o, int l, int t, int r, int b) {
    if (l >= r || t >= b) return;
    if (!o[2]) { o[0] = l, o[1] = t, o[2] = r, o[3] = b; return; }
    if (l < o[0]) o[0] = l;
    if (t < o[1]) o[1] = t;
    if (r > o[2]) o[2] = r;
    if (b > o[3]) o[3] = b;
}
/* The card's target gets what enh_row kept for it: before anything draws or
 * clears there. What the CPU draws after a frame's last batch waits here for
 * the next frame, because this one shows it over the picture (enh_top), and
 * wants the 3D under it whole. */
static void enh_settle(d3ddev_t *d) {
    int *o = d->enh_owed, w = d->enh_t->w, x_off, mid_w;
    if (!d->enh_card || !o[2]) return;
    enh_geom(d->enh_t, d->enh_s, NULL, NULL, &x_off, &mid_w);
    d->enh_card->pixels(d->enh_ov, w, d->enh_t->h, o[0], o[1], o[2], o[3], x_off, mid_w);
    for (int y = o[1]; y < o[3]; y++) memset(d->enh_ov + (size_t)y * (size_t)w + o[0], 0, (size_t)(o[2] - o[0]) * 4);
    memset(o, 0, sizeof d->enh_owed);
}
/* A row of src's pixels, those in enh_want, into the scaled target (centred in
 * [x_off, x_off + mid_w) when Hor+ is active), each over the rectangle it
 * scales to; the card's gets them by enh_settle. */
static void enh_row(d3ddev_t *d, const surf_t *src, int y, int x_off, int mid_w) {
    const surf_t *t = d->enh_t, *s = d->enh_s;
    const uint8_t *want = d->enh_want, *sp = src->px + (size_t)y * (size_t)src->pitch;
    uint8_t *since = d->enh_since + (size_t)y * (size_t)t->w;
    if (d->enh_ov) {
        uint32_t *op = d->enh_ov + (size_t)y * (size_t)t->w;
        int is565 = enh_is565(src), l = t->w, r = 0;
        for (int x = 0; x < t->w; x++) {
            if (!want[x]) continue;
            op[x] = is565 ? enh_565(((const uint16_t *)sp)[x]) : enh_xrgb(src, x, y), since[x] = 0;
            if (x < l) l = x;
            r = x + 1;
        }
        enh_grow(d->enh_owed, l, y, r, y + 1);
        return;
    }
    int y0 = y * s->h / t->h, y1 = (y + 1) * s->h / t->h;
    if (y1 <= y0) y1 = y0 + 1;
    for (int x = 0; x < t->w; x++) {
        if (!want[x]) continue;
        since[x] = 0;
        uint32_t v = t->bpp == 16 ? ((const uint16_t *)sp)[x] : ((const uint32_t *)sp)[x];
        int x0 = x_off + x * mid_w / t->w, x1 = x_off + (x + 1) * mid_w / t->w;
        if (x1 <= x0) x1 = x0 + 1;
        for (int yy = y0; yy < y1 && yy < s->h; yy++) {
            uint8_t *dp = s->px + (size_t)yy * (size_t)s->pitch;
            for (int xx = x0; xx < x1 && xx < s->w; xx++)
                if (s->bpp == 16) ((uint16_t *)dp)[xx] = (uint16_t)v; else ((uint32_t *)dp)[xx] = v;
        }
    }
}
/* Which pixels of a row of a and b are not the same, into enh_want: any? */
static int enh_differ(d3ddev_t *d, const uint8_t *a, const uint8_t *b) {
    int w = d->enh_t->w, any = 0;
    if (!memcmp(a, b, (size_t)w * (size_t)(d->enh_t->bpp / 8))) { memset(d->enh_want, 0, (size_t)w); return 0; }
    if (d->enh_t->bpp == 16) for (int x = 0; x < w; x++) any |= d->enh_want[x] = ((const uint16_t *)a)[x] != ((const uint16_t *)b)[x];
    else for (int x = 0; x < w; x++) any |= d->enh_want[x] = ((const uint32_t *)a)[x] != ((const uint32_t *)b)[x];
    return any;
}
static int enh_alike(const surf_t *a, const surf_t *b) { return a && b && a->px && b->px && a->w == b->w && a->h == b->h && a->bpp == b->bpp; }
/* What in src (the target, or the front a Flip just made of it) is not as
 * the layer left it is the CPU's drawing: paint it into the scaled target.
 * force_all paints every pixel (pure-2D Flip). */
static void enh_sync(d3ddev_t *d, surf_t *src, int force_all) {
    surf_t *t = d->enh_t;
    if (!enh_alike(src, t)) return;
    int x_off, mid_w, all = force_all || !d->enh_fresh;
    enh_geom(t, d->enh_s, NULL, NULL, &x_off, &mid_w);
    uint8_t mval = (uint8_t)(d->enh_frame_3d ? 1 : 0);
    if (all) memset(d->enh_want, 1, (size_t)t->w);
    for (int y = 0; y < t->h; y++) {
        if (!all) {
            uint8_t *mp = d->enh_mask + (size_t)y * (size_t)t->w;
            if (!enh_differ(d, src->px + (size_t)y * (size_t)src->pitch, d->enh_e + (size_t)y * (size_t)t->pitch)) continue;
            for (int x = 0; x < t->w; x++) if (d->enh_want[x]) mp[x] = mval;
        }
        enh_row(d, src, y, x_off, mid_w);
    }
    if (!d->enh_fresh) enh_ack(d);
}
/* After a Flip the CPU goes on in another buffer, with an older frame in it,
 * and the scaled target, which has the newest, must have what that has: else
 * what the CPU finds in place already, and so does not change, would stay the
 * newer frame's (a compass needle's last place). So does what an edge of the
 * 3D may have touched of the CPU's drawing in the finer pixels only: the game's
 * own picture has nothing there for the CPU to paint over (the needle's
 * trail). The next frame's 3D goes over it all. */
static void enh_turn(d3ddev_t *d, const surf_t *front, const surf_t *back) {
    const surf_t *t = d->enh_t;
    int x_off, mid_w;
    if (!enh_alike(front, back)) return;
    enh_geom(t, d->enh_s, NULL, NULL, &x_off, &mid_w);
    for (int y = 0; y < t->h; y++) {
        const uint8_t *m = d->enh_mask + (size_t)y * (size_t)t->w;
        uint8_t *since = d->enh_since + (size_t)y * (size_t)t->w;
        int any = enh_differ(d, front->px + (size_t)y * (size_t)front->pitch, back->px + (size_t)y * (size_t)back->pitch);
        for (int x = 0; x < t->w; x++) any |= d->enh_want[x] |= since[x] & m[x];
        if (any) enh_row(d, back, y, x_off, mid_w);
        memset(since, 0, (size_t)t->w);
    }
}
/* What the card lays over its finished picture (d3d_enh_t's over): the CPU's
 * drawing as the frame ends. That is all outside the 3D's view, and in it what
 * the CPU drew over the 3D, but where more of the frame's 3D may have come over
 * that again (a ship on a map): there, as in all the rest, the target has the
 * picture. */
static void enh_top(d3ddev_t *d, const surf_t *src, int x_off, int mid_w) {
    const surf_t *t = d->enh_t;
    const int *v = d->enh_view;
    if (!enh_alike(src, t)) return;
    int is565 = enh_is565(src), c[4] = { 0 };
    for (int y = 0; y < t->h; y++) {
        const uint8_t *m = d->enh_mask + (size_t)y * (size_t)t->w, *s = d->enh_since + (size_t)y * (size_t)t->w;
        const uint16_t *p16 = (const uint16_t *)(const void *)(src->px + (size_t)y * (size_t)src->pitch);
        uint32_t *o = d->enh_over + (size_t)y * (size_t)t->w;
        int in = y >= v[1] && y < v[3], l = t->w, r = 0;
        for (int x = 0; x < t->w; x++) {
            uint32_t a = 0;
            if ((m[x] && !s[x]) || !in || x < v[0] || x >= v[2]) a = is565 ? enh_565(p16[x]) : enh_xrgb(src, x, y);
            if (a == o[x]) continue;
            o[x] = a;
            if (x < l) l = x;
            r = x + 1;
        }
        enh_grow(c, l, y, r, y + 1);
    }
    d->enh_card->over(d->enh_over, t->w, t->h, c[0], c[1], c[2], c[3], x_off, mid_w);
}
/* The card's frame is done: the host's layer over it, and off it goes. */
static const surf_t *g_enh_game;
static uint32_t enh_game_pixel(int x, int y) {
    const surf_t *s = g_enh_game;
    return x < 0 || y < 0 || x >= s->w || y >= s->h ? 0xFF000000u : enh_xrgb(s, x, y);
}
static void enh_send(d3ddev_t *d, const surf_t *src, int x_off, int mid_w) {
    surf_t *s = d->enh_s, *t = d->enh_t;
    enh_top(d, src, x_off, mid_w);
    int layer = 0, painted[4] = { 0, 0, s->w, s->h };
    if (g_enh_layer_hook && !d->enh_layer) d->enh_layer = (uint32_t *)calloc((size_t)s->w * (size_t)s->h, 4);
    if (g_enh_layer_hook && d->enh_layer) {
        const uint8_t *mask = d->enh_frame_3d ? d->enh_mask : NULL;
        g_enh_game = src;
        layer = g_enh_layer_hook(d->enh_layer, s->w, s->h, x_off, mid_w, enh_game_pixel, mask, mask ? t->w : 0, mask ? t->h : 0, painted);
    }
    d->enh_card->finish(layer ? d->enh_layer : NULL, layer == 2 ? painted : NULL);
}
static void enh_build(d3ddev_t *d, surf_t *src) {
    surf_t *s = d->enh_s, *t = d->enh_t;
    int x_off, mid_w;
    int wide = enh_geom(t, s, NULL, NULL, &x_off, &mid_w);
    if (wide && !d->enh_frame_3d) {
        /* Pure-2D Flip frame (title, menus, briefings): black pillars beside
         * the centred 4:3 picture so no stale 3D wing pixels linger. */
        enh_clear_wings(d, x_off, mid_w);
        if (d->enh_mask) memset(d->enh_mask, 0, (size_t)t->w * (size_t)t->h);
        enh_sync(d, src, 1);
        d->enh_cpu = 0;
    } else if (d->enh_cpu || !d->enh_fresh) {
        enh_sync(d, src, 0);
        d->enh_cpu = 0;
    }
    if (d->enh_card) { enh_send(d, src, x_off, mid_w), d->enh_seq++; return; }
    int fast565 = s->bpp == 16 && s->rmask == 0xF800 && s->gmask == 0x07E0 && s->bmask == 0x001F;
    int fast32 = s->bpp == 32 && s->rmask == 0x00FF0000 && s->gmask == 0x0000FF00 && s->bmask == 0x000000FF;
    for (int y = 0; y < s->h; y++) {
        const uint8_t *sp = s->px + (size_t)y * (size_t)s->pitch;
        uint32_t *dp = d->enh_c + (size_t)y * (size_t)s->w;
        for (int x = 0; x < s->w; x++) {
            if (fast565) {
                uint32_t v = ((const uint16_t *)sp)[x], r = v >> 11, g = v >> 5 & 63, b = v & 31;
                dp[x] = 0xFF000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
            } else if (fast32) {
                dp[x] = ((const uint32_t *)sp)[x] | 0xFF000000u;
            } else {
                float o[4];
                d3d_texel(s, x, y, o, NULL);
                dp[x] = 0xFF000000u | (uint32_t)(o[0] * 255 + .5f) << 16 | (uint32_t)(o[1] * 255 + .5f) << 8 | (uint32_t)(o[2] * 255 + .5f);
            }
        }
    }
    if (g_enh_composite_hook) {
        const uint8_t *mask = d->enh_frame_3d ? d->enh_mask : NULL;
        g_enh_composite_hook(d->enh_c, s->w, s->h, x_off, mid_w, mask, mask ? t->w : 0, mask ? t->h : 0);
    }
    d->enh_seq++;
}
static void enh_clear_rect(d3ddev_t *d, surf_t *t, int l, int tp, int r, int b, uint32_t flags, uint32_t argb, float z) {
    if (!enh_ensure(d, t)) return;
    surf_t *s = d->enh_s, *zb = d->enh_z;
    int x_off, mid_w;
    int wide = enh_geom(t, s, NULL, NULL, &x_off, &mid_w);
    int sl, sr;
    if (wide) {
        sl = l <= 0 ? 0 : x_off + l * mid_w / t->w;
        sr = r >= t->w ? s->w : x_off + (r * mid_w + t->w - 1) / t->w;
    } else {
        sl = l * s->w / t->w;
        sr = (r * s->w + t->w - 1) / t->w;
    }
    int st = tp * s->h / t->h, sb = (b * s->h + t->h - 1) / t->h;
    if (sl < 0) sl = 0;
    if (st < 0) st = 0;
    if (sr > s->w) sr = s->w;
    if (sb > s->h) sb = s->h;
    if (flags & 1) enh_grow(d->enh_view, l, tp, r, b);
    if ((flags & 1) && d->enh_mask && r > l) {
        for (int y = tp; y < b && y < t->h; y++)
            memset(d->enh_mask + (size_t)y * (size_t)t->w + l, 0, (size_t)(r - l));
    }
    if (d->enh_card) { enh_settle(d), d->enh_card->clear(sl, st, sr, sb, flags & 3, argb, z); return; }
    if (flags & 1) {
        uint32_t c = d3d_pack(s, (float)((argb >> 16) & 0xFF) / 255.f, (float)((argb >> 8) & 0xFF) / 255.f,
                              (float)(argb & 0xFF) / 255.f, (float)(argb >> 24) / 255.f);
        for (int y = st; y < sb; y++)
            for (int x = sl; x < sr; x++) {
                if (s->bpp == 16) ((uint16_t *)(s->px + (size_t)y * (size_t)s->pitch))[x] = (uint16_t)c;
                else ((uint32_t *)(s->px + (size_t)y * (size_t)s->pitch))[x] = c;
            }
    }
    if (flags & 2) {
        uint16_t zv = (uint16_t)((z < 0 ? 0 : z > 1 ? 1 : z) * 65535.f);
        for (int y = st; y < sb; y++)
            for (int x = sl; x < sr; x++) ((uint16_t *)(zb->px + (size_t)y * (size_t)zb->pitch))[x] = zv;
    }
}
static void enh_after_clear(d3ddev_t *d, surf_t *t) { if (d && d->enh_t == t) d->enh_drew = 1, d->enh_frame_3d = 1; }
static void (*g_enh_prev_flip)(surf_t *front, surf_t *back);
static void enh_flip(surf_t *front, surf_t *back) {
    d3ddev_t *d = g_enh_dev;
    if (d && d->enh_t && d->enh_t == back && front) {
        enh_build(d, front);                             /* front holds the finished frame */
        enh_turn(d, front, back);                        /* back holds the old front now: the new baseline */
        enh_ack(d);
        d->enh_cpu = 0;
        d->enh_frame_3d = 0;
        memset(d->enh_view, 0, sizeof d->enh_view);
        int x_off, mid_w;
        if (enh_geom(d->enh_t, d->enh_s, NULL, NULL, &x_off, &mid_w))
            enh_clear_wings(d, x_off, mid_w);            /* start the next frame with clean wings */
    }
    if (g_enh_prev_flip) g_enh_prev_flip(front, back);
}
static int enh_picture(const uint32_t **px, int *w, int *h) { return hle_d3d_enhanced_frame(px, w, h, NULL); }
static int enh_texture(void **texture, int *w, int *h) {
    d3ddev_t *d = g_enh_dev;
    if (!d || !d->enh_card || !hle_d3d_enhanced_frame(NULL, w, h, NULL)) return 0;
    return (*texture = d->enh_card->texture()) != NULL;
}
int hle_d3d_enhanced_frame(const uint32_t **px, int *w, int *h, unsigned *seq) {
    d3ddev_t *d = g_enh_dev;
    if (!g_enh_w || !g_enh_h || !d || !d->enh_t) return 0;
    if (!d->enh_seq) flush(), enh_build(d, d->enh_t);    /* no Flip yet: compose what stands */
    if (px && d->enh_card && (!d->enh_c || d->enh_read != d->enh_seq)) {
        if (!d->enh_c) d->enh_c = (uint32_t *)malloc((size_t)d->enh_s->w * (size_t)d->enh_s->h * 4);
        if (!d->enh_c || !d->enh_card->read(d->enh_c)) return 0;
        d->enh_read = d->enh_seq;
    }
    if (px) *px = d->enh_c;
    if (w) *w = d->enh_s->w;
    if (h) *h = d->enh_s->h;
    if (seq) *seq = d->enh_seq;
    return 1;
}
void hle_d3d_render_size(int w, int h) {
    if (w <= 0 || h <= 0) w = h = 0;
    g_enh_w = w, g_enh_h = h;
    if (w) {
        if (hle_dd_flip_hook != enh_flip) g_enh_prev_flip = hle_dd_flip_hook, hle_dd_flip_hook = enh_flip;
        if (hle_dd_sync_hook != enh_touch) g_enh_prev_touch = hle_dd_sync_hook, hle_dd_sync_hook = enh_touch;
        hle_screen_picture_hook = enh_picture, hle_screen_texture_hook = enh_texture;
    } else if (hle_screen_picture_hook == enh_picture) {
        hle_screen_picture_hook = NULL, hle_screen_texture_hook = NULL;
    }
}
void hle_d3d_render_wide(int on) { g_enh_wide = on != 0; }
void hle_d3d_composite_hook(hle_d3d_composite_fn fn) { g_enh_composite_hook = fn; }
void hle_d3d_layer_hook(hle_d3d_layer_fn fn) { g_enh_layer_hook = fn; }

/* Emit `count` vertices (or `nidx` of them through 16-bit indices) as a
 * primitive type -- 1 points, 2 lines, 3 a strip of lines, 4 triangles, 5 a
 * strip, 6 a fan -- into a state; the triangles emitted. */
static uint32_t emit_prims(d3ddev_t *d, rstate_t *st, uint32_t type, uint32_t fvf, const uint8_t *verts,
                           const uint16_t *idx, uint32_t n, uint32_t stride, const float *mvp) {
    uint32_t tris = 0;
#define V(i, out) vertex(d, mvp, fvf, verts + (size_t)stride * (size_t)(idx ? idx[i] : (i)), out)
    rvert_t a, b, c;
    switch (type) {
    case 4:
        for (uint32_t i = 0; i + 2 < n; i += 3)
            if (V(i, &a) && V(i + 1, &b) && V(i + 2, &c)) tri(st, &a, &b, &c), tris++;
        break;
    case 5:
        for (uint32_t i = 0; i + 2 < n; i++)
            if (V(i, &a) && V(i + 1, &b) && V(i + 2, &c)) {
                if (i & 1) tri(st, &b, &a, &c); else tri(st, &a, &b, &c);
                tris++;
            }
        break;
    case 6:
        if (n >= 3 && V(0, &a))
            for (uint32_t i = 1; i + 1 < n; i++)
                if (V(i, &b) && V(i + 1, &c)) tri(st, &a, &b, &c), tris++;
        break;
    case 2:
        for (uint32_t i = 0; i + 1 < n; i += 2) if (V(i, &a) && V(i + 1, &b)) line(st, &a, &b);
        break;
    case 3:
        for (uint32_t i = 0; i + 1 < n; i++) if (V(i, &a) && V(i + 1, &b)) line(st, &a, &b);
        break;
    case 1:
        for (uint32_t i = 0; i < n; i++) if (V(i, &a)) line(st, &a, &a);
        break;
    }
#undef V
    return tris;
}
static void draw(d3ddev_t *d, uint32_t type, uint32_t fvf, const uint8_t *verts, uint32_t nverts,
                 const uint16_t *idx, uint32_t nidx) {
    rstate_t st;
    state_of(d, &st);
    if (!st.target || !verts) return;
    uint32_t stride = fvf_size(fvf), n = idx ? nidx : nverts;
    if (!stride || n > 1u << 20) return;
    float vm[16], mvp[16];
    mul(d->world, d->view, vm);
    mul(vm, d->proj, mvp);
    d->prims++;
    int enh = enh_ensure(d, st.target);
    if (enh && (d->enh_cpu || !d->enh_fresh)) {          /* the CPU's work first: the batch draws over it */
        flush(), enh_sync(d, st.target, 0), enh_ack(d);
        d->enh_cpu = 0;
    }
    if (enh) enh_settle(d), enh_grow(d->enh_view, st.clip_l, st.clip_t, st.clip_r, st.clip_b);
    if (enh && (!st.blend || (st.srcblend == 2 && st.dstblend == 1))) st.d3d_mask = d->enh_mask;
    g_enh_mark = enh ? d->enh_since : NULL;
    d->tris += emit_prims(d, &st, type, fvf, verts, idx, n, stride, mvp);
    g_enh_mark = NULL;
    if (!hle_d3d_gpu) hle_dd_mark(st.target);
    if (enh) {
        /* The same primitives into the scaled target, queued beside the
         * game's: the rasteriser keeps each command's state, target and all,
         * and a band of rows has one writer in each target. */
        float kx, ky;
        int x_off, mid_w;
        int wide = enh_geom(st.target, d->enh_s, &kx, &ky, &x_off, &mid_w);
        rstate_t st2 = st;
        st2.target = d->enh_s, st2.zbuf = st.zbuf ? d->enh_z : NULL, st2.d3d_mask = NULL;
        if (wide) {
            vp_t *v = d->viewport ? VP(d->viewport) : NULL;
            if (!v || v->w <= 0 || v->h <= 0) {
                st2.clip_l = 0, st2.clip_r = d->enh_s->w;
                st2.clip_t = 0, st2.clip_b = d->enh_s->h;
            } else {
                st2.clip_l = v->x <= 0 ? 0 : x_off + (int)((float)v->x * kx);
                st2.clip_r = v->x + v->w >= st.target->w ? d->enh_s->w : x_off + (int)((float)(v->x + v->w) * kx + .5f);
                st2.clip_t = (int)((float)st.clip_t * ky);
                st2.clip_b = (int)((float)st.clip_b * ky + .5f);
            }
        } else {
            st2.clip_l = (int)(st.clip_l * kx), st2.clip_t = (int)(st.clip_t * ky);
            st2.clip_r = (int)(st.clip_r * kx + .5f), st2.clip_b = (int)(st.clip_b * ky + .5f);
        }
        if (st2.clip_l < 0) st2.clip_l = 0;
        if (st2.clip_t < 0) st2.clip_t = 0;
        if (st2.clip_r > d->enh_s->w) st2.clip_r = d->enh_s->w;
        if (st2.clip_b > d->enh_s->h) st2.clip_b = d->enh_s->h;
        if (st2.clip_r <= st2.clip_l || st2.clip_b <= st2.clip_t)
            st2.clip_l = st2.clip_t = 0, st2.clip_r = d->enh_s->w, st2.clip_b = d->enh_s->h;
        d3d_raster_prepare(&st2);
        g_vscale_x = kx, g_vscale_y = ky, g_voff_x = (float)x_off, g_enh_pass = d->enh_card;
        emit_prims(d, &st2, type, fvf, verts, idx, n, stride, mvp);
        g_vscale_x = g_vscale_y = 1, g_voff_x = 0, g_enh_pass = NULL;
        d->enh_drew = 1;
        d->enh_frame_3d = 1;
    }
}
static void dv_DrawPrimitive(void) {                     /* (this, type, fvf, verts, count, flags) */
    draw(DEV(A32(0)), A32(1), A32(2), (const uint8_t *)APTR(3), A32(4), NULL, 0);
    RET(D3D_OK, 6);
}
static void dv_DrawIndexedPrimitive(void) {              /* (this, type, fvf, verts, nverts, idx, nidx, flags) */
    draw(DEV(A32(0)), A32(1), A32(2), (const uint8_t *)APTR(3), A32(4), (const uint16_t *)APTR(5), A32(6));
    RET(D3D_OK, 8);
}
static void dv_DrawPrimitiveVB(void) {                   /* (this, type, vb, start, count, flags) */
    vb_t *v = VB(A32(2));
    draw(DEV(A32(0)), A32(1), v->fvf, v->data + (size_t)fvf_size(v->fvf) * A32(3), A32(4), NULL, 0);
    RET(D3D_OK, 6);
}
static void dv_DrawIndexedPrimitiveVB(void) {            /* (this, type, vb, idx, nidx, flags) */
    vb_t *v = VB(A32(2));
    draw(DEV(A32(0)), A32(1), v->fvf, v->data, v->count, (const uint16_t *)APTR(3), A32(4));
    RET(D3D_OK, 6);
}
static void dv_unsupported6(void) { T("a strided draw: not drawn\n"); RET(D3D_OK, 6); }
static void dv_unsupported8(void) { T("a strided indexed draw: not drawn\n"); RET(D3D_OK, 8); }
/* Begin/Vertex/End: the vertices gathered, then drawn as one primitive. */
static uint8_t g_imm[65536];
static uint32_t g_imm_n, g_imm_type, g_imm_fvf;
static void dv_Begin(void) { g_imm_type = A32(1), g_imm_fvf = A32(2), g_imm_n = 0; RET(D3D_OK, 4); }
static void dv_BeginIndexed(void) { RET(D3D_OK, 6); }
static void dv_Vertex(void) {
    uint32_t sz = fvf_size(g_imm_fvf);
    if ((g_imm_n + 1) * sz <= sizeof g_imm) memcpy(g_imm + g_imm_n++ * sz, APTR(1), sz);
    RET(D3D_OK, 2);
}
static void dv_End(void) { draw(DEV(A32(0)), g_imm_type, g_imm_fvf, g_imm, g_imm_n, NULL, 0); RET(D3D_OK, 2); }

/* ---- vertex buffers ---- */
static void vb_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { vb_t *v = VB(self); hle_free(v->data); hle_free(v); hle_com_free(self); }
    RET(n, 1);
}
static void vb_Lock(void) {                              /* (this, flags, &ptr, &size) */
    vb_t *v = VB(A32(0));
    if (A32(2)) MEM32(A32(2)) = hle_va(v->data);
    if (A32(3)) MEM32(A32(3)) = v->size;
    RET(D3D_OK, 4);
}
static void vb_GetVertexBufferDesc(void) {
    vb_t *v = VB(A32(0));
    uint32_t p = A32(1);
    MEM32(p + 4) = 0, MEM32(p + 8) = v->fvf, MEM32(p + 12) = v->count;
    RET(D3D_OK, 2);
}

/* ---- the vtables ---- */
/* ---- DirectX 2 and 3 ----
 * IDirect3D from IDirectDraw::QueryInterface, a device from the render
 * target surface's QueryInterface with the device's GUID, textures from a
 * surface's QueryInterface, and drawing by execute buffers: a block of
 * vertices and a list of instructions, run by IDirect3DDevice::Execute.
 * Served when a host sets hle_d3d_dx3. The device, viewport and texture
 * state is the DirectX 6 code's; only the faces differ. */

typedef struct { uint32_t self, size, data; uint32_t ed[12]; } eb_t;   /* data: the buffer (guest); ed: D3DEXECUTEDATA */
#define EB(o) ((eb_t *)hle_ptr(MEM32((o) + 8)))
#define TLV_MAX 65536u                                   /* processed vertices a device keeps */
static int g_dx3_said;                                   /* once-only notes, by bit */
/* A host's look at each batch (a recorder, a redraw elsewhere): the execute
 * buffer as the game wrote it and its D3DEXECUTEDATA, before it runs. */
void (*hle_d3d_execute_hook)(uint32_t device, const uint8_t *buffer, uint32_t size, const uint32_t *execute_data);
void (*hle_d3d_execute_done_hook)(uint32_t device);
/* The device behind an object a host hands back, or NULL: either device
 * face's table (DirectX 6's, DirectX 3's), never a guess from the value. */
static d3ddev_t *dev_of(uint32_t device) {
    if (!device || (MEM32(device) != g_vt_dev && MEM32(device) != g_vt_dev1)) return NULL;
    return DEV(device);
}
static int pixels_of(surf_t *s, hle_d3d_pixels_t *out) {
    if (!s || !s->px || !out) return 0;
    out->px = s->px;
    out->w = s->w, out->h = s->h, out->pitch = s->pitch, out->bpp = s->bpp;
    out->rmask = s->rmask, out->gmask = s->gmask, out->bmask = s->bmask, out->amask = s->amask;
    out->ck_src = s->ck_src, out->ck_lo = s->ck_lo, out->ck_hi = s->ck_hi;
    out->gen = s->gen;
    out->surface = s->self;
    return 1;
}
int hle_d3d_texture_pixels(uint32_t handle, hle_d3d_pixels_t *out) {
    if (!handle || !out) return 0;
    int live = 0;
    for (int i = 0; i < g_ntex; i++) if (g_tex_obj[i] == handle) { live = 1; break; }
    if (!live) return 0;                                 /* released, or never a texture: TEX() would read freed memory */
    flush();
    return pixels_of(hle_dd_surf(TEX(handle)->surface), out);
}
int hle_d3d_target_pixels(uint32_t device, hle_d3d_pixels_t *out) {
    d3ddev_t *d = dev_of(device);
    if (!d) return 0;
    flush();
    return pixels_of(hle_dd_surf(d->target), out);
}
int hle_d3d_state(uint32_t device, hle_d3d_state_t *out) {
    d3ddev_t *d = dev_of(device);
    if (!d || !out) return 0;
    memcpy(out->rs, d->rs, sizeof out->rs);
    memcpy(out->tss, d->tss, sizeof out->tss);
    out->tex[0] = d->tex[0], out->tex[1] = d->tex[1];
    out->target = d->target;
    vp_t *v = d->viewport ? VP(d->viewport) : NULL;
    out->vp_x = v ? v->x : 0, out->vp_y = v ? v->y : 0, out->vp_w = v ? v->w : 0, out->vp_h = v ? v->h : 0;
    out->vp_cx = v ? v->cx : -1, out->vp_cy = v ? v->cy : 1, out->vp_cw = v ? v->cw : 2, out->vp_ch = v ? v->ch : 2;
    out->vp_minz = v ? v->minz : 0, out->vp_maxz = v ? v->maxz : 1;
    out->tlv = d->tlv, out->ntlv = d->ntlv;
    return 1;
}
static void dx3_note(int bit, const char *what) {
    if (!(g_dx3_said & bit)) { g_dx3_said |= bit; fprintf(stderr, "[d3d] DirectX 3: %s\n", what); }
}

static uint32_t device1_for(uint32_t surface) {
    d3ddev_t *d = (d3ddev_t *)hle_alloc(sizeof *d);
    dev_reset(d);
    d->rs[41] = 1;                                       /* COLORKEYENABLE starts on for these devices, as on Windows (Wine's ddraw1 tests) */
    d->target = surface;
    MEM32(surface + 4)++;
    surf_t *t = hle_dd_surf(surface);
    if (t && !t->zbuf) d->rs[7] = 0;
    uint32_t o = new_obj(g_vt_dev1, hle_va(d));
    d->self = o;
    if (!hle_d3d_gpu) hle_dd_access_hook = d3d_raster_flush;
    fprintf(stderr, "[d3d] DirectX 3 device %dx%d%s\n", t ? t->w : 0, t ? t->h : 0, t && t->zbuf ? " with a z-buffer" : "");
    return o;
}

/* IDirect3D */
static void d31_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0x3BBA0080u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
/* As d3_EnumDevices, with DirectX 3's 172-byte descriptions. */
static void d31_EnumDevices(void) {                      /* (this, callback, ctx) */
    static uint32_t guid[2], name[2];
    if (!guid[0]) {
        guid[0] = hle_va(hle_alloc(16)), memcpy(hle_ptr(guid[0]), IID_RGB, 16);
        guid[1] = hle_va(hle_alloc(16)), memcpy(hle_ptr(guid[1]), IID_HAL, 16);
        name[0] = hle_guest_strdup("RGB Emulation"), name[1] = hle_guest_strdup("Direct3D HAL");
    }
    for (int i = 0; i < 2; i++) {
        uint32_t mark = hle_scratch_mark(), hal = hle_scratch(172), hel = hle_scratch(172);
        MEM32(hal) = MEM32(hel) = 172;
        put_devdesc(hal, i == 1);
        put_devdesc(hel, i == 0);
        if (i == 0) MEM32(hel + 12) &= ~0x00080000u;
        uint32_t a[6] = { guid[i], name[i], name[i], hal, hel, A32(2) };
        uint32_t more = hle_call_guest(A32(1), 6, a);
        hle_scratch_release(mark);
        if (!more) break;
    }
    RET(D3D_OK, 3);
}
static void d31_FindDevice(void) {                       /* (this, search, result): D3DFINDDEVICERESULT with 172-byte descriptions */
    uint32_t r = A32(2);
    if (!r) RET(DDERR_INVALIDPARAMS, 3);
    memcpy(hle_ptr(r + 4), IID_HAL, 16);
    MEM32(r + 20) = 172, put_devdesc(r + 20, 1);
    MEM32(r + 20 + 172) = 172, put_devdesc(r + 20 + 172, 0);
    RET(D3D_OK, 3);
}
static void d31_CreateMaterial(void) {
    mat_t *m = (mat_t *)hle_alloc(sizeof *m);
    uint32_t o = new_obj(g_vt_mat1, hle_va(m));
    m->self = o;
    MEM32(A32(1)) = o;
    RET(D3D_OK, 3);
}

/* IDirect3DDevice */
static void dv1_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0x64108800u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }   /* IDirect3DDevice */
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void dv1_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { flush(); enh_release(DEV(self)); free(DEV(self)->tlv); hle_free(DEV(self)); hle_com_free(self); }
    RET(n, 1);
}
static void dv1_GetDirect3D(void) { MEM32(A32(1)) = g_d3d1; MEM32(g_d3d1 + 4)++; RET(D3D_OK, 2); }
/* Formats as DDSURFACEDESCs, the pixel format at +0x48, as DirectX 3 hands them. */
static void dv1_EnumTextureFormats(void) {               /* (this, callback, ctx) */
    static const uint32_t f[][6] = {
        { 0x40, 16, 0xF800, 0x07E0, 0x001F, 0 },                         /* RGB 565 */
        { 0x41, 16, 0x7C00, 0x03E0, 0x001F, 0x8000 },                   /* ARGB 1555 */
        { 0x41, 16, 0x0F00, 0x00F0, 0x000F, 0xF000 },                   /* ARGB 4444 */
        { 0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000u },              /* ARGB 8888 */
    };
    uint32_t mark = hle_scratch_mark(), sd = hle_scratch(108);
    for (int i = 0; i < 4; i++) {
        memset(hle_ptr(sd), 0, 108);
        MEM32(sd) = 108, MEM32(sd + 4) = 0x00001001u;    /* DDSD_CAPS | DDSD_PIXELFORMAT */
        put_pixfmt(sd + 0x48, f[i][0], (int)f[i][1], f[i][2], f[i][3], f[i][4], f[i][5]);
        MEM32(sd + 0x68) = 0x00001000u;                  /* DDSCAPS_TEXTURE */
        uint32_t a[2] = { sd, A32(2) };
        if (!hle_call_guest(A32(1), 2, a)) break;
    }
    hle_scratch_release(mark);
    RET(D3D_OK, 3);
}
static void dv1_CreateMatrix(void) { static uint32_t next = 1; if (A32(1)) MEM32(A32(1)) = next++; RET(D3D_OK, 2); }

/* IDirect3DExecuteBuffer */
static void dv1_CreateExecuteBuffer(void) {              /* (this, &D3DEXECUTEBUFFERDESC, &out, outer) */
    uint32_t desc = A32(1), size = desc ? MEM32(desc + 12) : 0;
    if (!size || size > (64u << 20)) RET(DDERR_INVALIDPARAMS, 4);
    eb_t *e = (eb_t *)hle_alloc(sizeof *e);
    e->size = size;
    e->data = hle_va(hle_alloc(size));
    uint32_t o = new_obj(g_vt_eb, hle_va(e));
    e->self = o;
    T("CreateExecuteBuffer %u bytes -> 0x%08X\n", size, o);
    MEM32(A32(2)) = o;
    RET(D3D_OK, 4);
}
static void eb_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { eb_t *e = EB(self); hle_free(hle_ptr(e->data)); hle_free(e); hle_com_free(self); }
    RET(n, 1);
}
static void eb_Lock(void) {                              /* (this, &D3DEXECUTEBUFFERDESC) */
    eb_t *e = EB(A32(0));
    uint32_t d = A32(1);
    if (d) MEM32(d + 4) |= 0x1u | 0x4u, MEM32(d + 12) = e->size, MEM32(d + 16) = e->data;   /* D3DDEB_BUFSIZE, D3DDEB_LPDATA */
    RET(D3D_OK, 2);
}
static void eb_SetExecuteData(void) {                    /* (this, &D3DEXECUTEDATA) */
    eb_t *e = EB(A32(0));
    uint32_t n = A32(1) ? MEM32(A32(1)) : 0;
    if (n > sizeof e->ed) n = sizeof e->ed;
    memset(e->ed, 0, sizeof e->ed);
    if (n) memcpy(e->ed, hle_ptr(A32(1)), n);
    RET(D3D_OK, 2);
}
static void eb_GetExecuteData(void) {
    eb_t *e = EB(A32(0));
    uint32_t n = A32(1) ? MEM32(A32(1)) : 0;
    if (n > sizeof e->ed) n = sizeof e->ed;
    if (n > 4) memcpy((uint8_t *)hle_ptr(A32(1)) + 4, (const uint8_t *)e->ed + 4, n - 4);
    RET(D3D_OK, 2);
}

/* IDirect3DDevice::Execute: the instructions in order. The vertices come
 * transformed and lit (D3DTLVERTEX): PROCESSVERTICES with COPY puts them in
 * the device's array, TRIANGLE draws from it with the states STATERENDER
 * set. Transforming and lighting (D3DVERTEX, D3DLVERTEX) are not done. */
static void dv1_Execute(void) {                          /* (this, execute buffer, viewport, flags) */
    d3ddev_t *d = DEV(A32(0));
    eb_t *e = A32(1) ? EB(A32(1)) : NULL;
    if (!e) RET(DDERR_INVALIDPARAMS, 4);
    if (A32(2)) d->viewport = A32(2), VP(A32(2))->device = A32(0);
    if (!d->tlv) d->tlv = (uint8_t *)calloc(TLV_MAX, 32);
    const uint8_t *buf = (const uint8_t *)hle_ptr(e->data);
    if (hle_d3d_execute_hook) hle_d3d_execute_hook(A32(0), buf, e->size, e->ed);
    uint32_t voff = e->ed[1], vcount = e->ed[2], ioff = e->ed[3], ilen = e->ed[4];
    if (voff > e->size || (uint64_t)voff + (uint64_t)vcount * 32u > e->size) vcount = 0;
    if (ioff > e->size || (uint64_t)ioff + ilen > e->size) ilen = 0;
    const uint8_t *p = buf + ioff, *end = buf + ioff + ilen;
    static uint16_t idx[3 * 65536];
    uint32_t copied = 0, states = 0, tris = 0;
    while (p + 4 <= end) {
        uint8_t op = p[0], sz = p[1];
        uint16_t cnt = (uint16_t)(p[2] | p[3] << 8);
        const uint8_t *q = p + 4;
        p = q + (size_t)sz * cnt;
        if (p > end) break;
        if (op == 11) break;                             /* D3DOP_EXIT */
        switch (op) {
        case 9:                                          /* D3DOP_PROCESSVERTICES */
            for (uint32_t k = 0; k < cnt; k++, q += sz) {
                uint32_t flags, n;
                uint16_t start, dest;
                memcpy(&flags, q, 4), memcpy(&start, q + 4, 2), memcpy(&dest, q + 6, 2), memcpy(&n, q + 8, 4);
                if ((flags & 7u) != 2u) dx3_note(1, "PROCESSVERTICES to transform or light: copied as they are");
                if ((uint32_t)start + n > vcount || (uint32_t)dest + n > TLV_MAX) continue;
                memcpy(d->tlv + (size_t)dest * 32u, buf + voff + (size_t)start * 32u, (size_t)n * 32u);
                if ((uint32_t)dest + n > d->ntlv) d->ntlv = (uint32_t)dest + n;
                copied += n;
            }
            break;
        case 8:                                          /* D3DOP_STATERENDER */
            for (uint32_t k = 0; k < cnt; k++, q += sz) {
                uint32_t s, v;
                memcpy(&s, q, 4), memcpy(&v, q + 4, 4);
                set_rs(d, s, v);
            }
            states += cnt;
            break;
        case 3: {                                        /* D3DOP_TRIANGLE: wV1, wV2, wV3, wFlags */
            uint32_t n = 0;
            for (uint32_t k = 0; k < cnt; k++, q += sz) {
                uint16_t a, b, c;
                memcpy(&a, q, 2), memcpy(&b, q + 2, 2), memcpy(&c, q + 4, 2);
                if (a >= d->ntlv || b >= d->ntlv || c >= d->ntlv) continue;
                idx[n++] = a, idx[n++] = b, idx[n++] = c;
            }
            if (n) draw(d, 4, 0x1C4u, d->tlv, d->ntlv, idx, n);   /* XYZRHW, DIFFUSE, SPECULAR, TEX1 */
            tris += n / 3;
            break;
        }
        case 14: break;                                  /* D3DOP_SETSTATUS */
        case 4: case 5: case 6: case 7:                  /* the matrices, transform and light states */
            dx3_note(2, "matrices and transform or light states: ignored (vertices come transformed)");
            break;
        default: {
            char what[64];
            snprintf(what, sizeof what, "instruction %u: not run", op);
            dx3_note(4, what);
        }
        }
    }
    T("Execute: %u vertices copied, %u states, %u triangles\n", copied, states, tris);
    if (hle_d3d_execute_done_hook) { flush(); hle_d3d_execute_done_hook(A32(0)); }
    RET(D3D_OK, 4);
}

static void vtables(void) {
    if (g_vt_d3d) return;
    static const win32hle_shim d3[] = {
        { "IDirect3D3::QueryInterface", d3_QueryInterface }, { "IDirect3D3::AddRef", hle_com_AddRef },
        { "IDirect3D3::Release", d3_Release }, { "IDirect3D3::EnumDevices", d3_EnumDevices },
        { "IDirect3D3::CreateLight", d3_CreateLight }, { "IDirect3D3::CreateMaterial", d3_CreateMaterial },
        { "IDirect3D3::CreateViewport", d3_CreateViewport }, { "IDirect3D3::FindDevice", d3_FindDevice },
        { "IDirect3D3::CreateDevice", d3_CreateDevice }, { "IDirect3D3::CreateVertexBuffer", d3_CreateVertexBuffer },
        { "IDirect3D3::EnumZBufferFormats", d3_EnumZBufferFormats },
        { "IDirect3D3::EvictManagedTextures", d3_EvictManagedTextures }, { 0, 0 } };
    static const win32hle_shim dv[] = {
        { "IDirect3DDevice3::QueryInterface", dv_QueryInterface }, { "IDirect3DDevice3::AddRef", hle_com_AddRef },
        { "IDirect3DDevice3::Release", dv_Release }, { "IDirect3DDevice3::GetCaps", dv_GetCaps },
        { "IDirect3DDevice3::GetStats", dv_GetStats }, { "IDirect3DDevice3::AddViewport", dv_AddViewport },
        { "IDirect3DDevice3::DeleteViewport", dv_DeleteViewport }, { "IDirect3DDevice3::NextViewport", dv_NextViewport },
        { "IDirect3DDevice3::EnumTextureFormats", dv_EnumTextureFormats },
        { "IDirect3DDevice3::BeginScene", dv_BeginScene }, { "IDirect3DDevice3::EndScene", dv_EndScene },
        { "IDirect3DDevice3::GetDirect3D", dv_GetDirect3D },
        { "IDirect3DDevice3::SetCurrentViewport", dv_SetCurrentViewport },
        { "IDirect3DDevice3::GetCurrentViewport", dv_GetCurrentViewport },
        { "IDirect3DDevice3::SetRenderTarget", dv_SetRenderTarget },
        { "IDirect3DDevice3::GetRenderTarget", dv_GetRenderTarget },
        { "IDirect3DDevice3::Begin", dv_Begin }, { "IDirect3DDevice3::BeginIndexed", dv_BeginIndexed },
        { "IDirect3DDevice3::Vertex", dv_Vertex }, { "IDirect3DDevice3::Index", ok2 },
        { "IDirect3DDevice3::End", dv_End },
        { "IDirect3DDevice3::GetRenderState", dv_GetRenderState }, { "IDirect3DDevice3::SetRenderState", dv_SetRenderState },
        { "IDirect3DDevice3::GetLightState", dv_GetLightState }, { "IDirect3DDevice3::SetLightState", ok3 },
        { "IDirect3DDevice3::SetTransform", dv_SetTransform }, { "IDirect3DDevice3::GetTransform", dv_GetTransform },
        { "IDirect3DDevice3::MultiplyTransform", dv_MultiplyTransform },
        { "IDirect3DDevice3::DrawPrimitive", dv_DrawPrimitive },
        { "IDirect3DDevice3::DrawIndexedPrimitive", dv_DrawIndexedPrimitive },
        { "IDirect3DDevice3::SetClipStatus", ok2 }, { "IDirect3DDevice3::GetClipStatus", ok2 },
        { "IDirect3DDevice3::DrawPrimitiveStrided", dv_unsupported6 },
        { "IDirect3DDevice3::DrawIndexedPrimitiveStrided", dv_unsupported8 },
        { "IDirect3DDevice3::DrawPrimitiveVB", dv_DrawPrimitiveVB },
        { "IDirect3DDevice3::DrawIndexedPrimitiveVB", dv_DrawIndexedPrimitiveVB },
        { "IDirect3DDevice3::ComputeSphereVisibility", dv_ComputeSphereVisibility },
        { "IDirect3DDevice3::GetTexture", dv_GetTexture }, { "IDirect3DDevice3::SetTexture", dv_SetTexture },
        { "IDirect3DDevice3::GetTextureStageState", dv_GetTextureStageState },
        { "IDirect3DDevice3::SetTextureStageState", dv_SetTextureStageState },
        { "IDirect3DDevice3::ValidateDevice", dv_ValidateDevice }, { 0, 0 } };
    static const win32hle_shim vp[] = {
        { "IDirect3DViewport3::QueryInterface", hle_com_QueryInterface }, { "IDirect3DViewport3::AddRef", hle_com_AddRef },
        { "IDirect3DViewport3::Release", vp_Release }, { "IDirect3DViewport3::Initialize", ok2 },
        { "IDirect3DViewport3::GetViewport", vp_GetViewport }, { "IDirect3DViewport3::SetViewport", vp_SetViewport },
        { "IDirect3DViewport3::TransformVertices", ok5 }, { "IDirect3DViewport3::LightElements", ok3 },
        { "IDirect3DViewport3::SetBackground", vp_SetBackground }, { "IDirect3DViewport3::GetBackground", vp_GetBackground },
        { "IDirect3DViewport3::SetBackgroundDepth", ok2 },
        { "IDirect3DViewport3::GetBackgroundDepth", vp_GetBackgroundDepth },
        { "IDirect3DViewport3::Clear", vp_Clear }, { "IDirect3DViewport3::AddLight", ok2 },
        { "IDirect3DViewport3::DeleteLight", ok2 }, { "IDirect3DViewport3::NextLight", vp_NextLight },
        { "IDirect3DViewport3::GetViewport2", vp_GetViewport2 }, { "IDirect3DViewport3::SetViewport2", vp_SetViewport2 },
        { "IDirect3DViewport3::SetBackgroundDepth2", ok2 },
        { "IDirect3DViewport3::GetBackgroundDepth2", vp_GetBackgroundDepth },
        { "IDirect3DViewport3::Clear2", vp_Clear2 }, { 0, 0 } };
    static const win32hle_shim d31[] = {
        { "IDirect3D::QueryInterface", d31_QueryInterface }, { "IDirect3D::AddRef", hle_com_AddRef },
        { "IDirect3D::Release", d3_Release }, { "IDirect3D::Initialize", ok2 },
        { "IDirect3D::EnumDevices", d31_EnumDevices }, { "IDirect3D::CreateLight", d3_CreateLight },
        { "IDirect3D::CreateMaterial", d31_CreateMaterial }, { "IDirect3D::CreateViewport", d3_CreateViewport },
        { "IDirect3D::FindDevice", d31_FindDevice }, { 0, 0 } };
    static const win32hle_shim dv1[] = {
        { "IDirect3DDevice::QueryInterface", dv1_QueryInterface }, { "IDirect3DDevice::AddRef", hle_com_AddRef },
        { "IDirect3DDevice::Release", dv1_Release }, { "IDirect3DDevice::Initialize", ok4 },
        { "IDirect3DDevice::GetCaps", dv_GetCaps }, { "IDirect3DDevice::SwapTextureHandles", ok3 },
        { "IDirect3DDevice::CreateExecuteBuffer", dv1_CreateExecuteBuffer }, { "IDirect3DDevice::GetStats", dv_GetStats },
        { "IDirect3DDevice::Execute", dv1_Execute }, { "IDirect3DDevice::AddViewport", dv_AddViewport },
        { "IDirect3DDevice::DeleteViewport", dv_DeleteViewport }, { "IDirect3DDevice::NextViewport", dv_NextViewport },
        { "IDirect3DDevice::Pick", ok5 }, { "IDirect3DDevice::GetPickRecords", ok3 },
        { "IDirect3DDevice::EnumTextureFormats", dv1_EnumTextureFormats },
        { "IDirect3DDevice::CreateMatrix", dv1_CreateMatrix }, { "IDirect3DDevice::SetMatrix", ok3 },
        { "IDirect3DDevice::GetMatrix", ok3 }, { "IDirect3DDevice::DeleteMatrix", ok2 },
        { "IDirect3DDevice::BeginScene", dv_BeginScene }, { "IDirect3DDevice::EndScene", dv_EndScene },
        { "IDirect3DDevice::GetDirect3D", dv1_GetDirect3D }, { 0, 0 } };
    static const win32hle_shim tx1[] = {
        { "IDirect3DTexture::QueryInterface", tx_QueryInterface }, { "IDirect3DTexture::AddRef", hle_com_AddRef },
        { "IDirect3DTexture::Release", tx_Release }, { "IDirect3DTexture::Initialize", ok3 },
        { "IDirect3DTexture::GetHandle", tx_GetHandle }, { "IDirect3DTexture::PaletteChanged", tx_PaletteChanged },
        { "IDirect3DTexture::Load", tx_Load }, { "IDirect3DTexture::Unload", ok1 }, { 0, 0 } };
    static const win32hle_shim mt1[] = {
        { "IDirect3DMaterial::QueryInterface", hle_com_QueryInterface }, { "IDirect3DMaterial::AddRef", hle_com_AddRef },
        { "IDirect3DMaterial::Release", mt_Release }, { "IDirect3DMaterial::Initialize", ok2 },
        { "IDirect3DMaterial::SetMaterial", mt_SetMaterial }, { "IDirect3DMaterial::GetMaterial", mt_GetMaterial },
        { "IDirect3DMaterial::GetHandle", mt_GetHandle }, { "IDirect3DMaterial::Reserve", ok1 },
        { "IDirect3DMaterial::Unreserve", ok1 }, { 0, 0 } };
    static const win32hle_shim eb[] = {
        { "IDirect3DExecuteBuffer::QueryInterface", hle_com_QueryInterface },
        { "IDirect3DExecuteBuffer::AddRef", hle_com_AddRef }, { "IDirect3DExecuteBuffer::Release", eb_Release },
        { "IDirect3DExecuteBuffer::Initialize", ok3 }, { "IDirect3DExecuteBuffer::Lock", eb_Lock },
        { "IDirect3DExecuteBuffer::Unlock", ok1 }, { "IDirect3DExecuteBuffer::SetExecuteData", eb_SetExecuteData },
        { "IDirect3DExecuteBuffer::GetExecuteData", eb_GetExecuteData }, { "IDirect3DExecuteBuffer::Validate", ok5 },
        { "IDirect3DExecuteBuffer::Optimize", ok2 }, { 0, 0 } };
    static const win32hle_shim tx[] = {
        { "IDirect3DTexture2::QueryInterface", tx_QueryInterface }, { "IDirect3DTexture2::AddRef", hle_com_AddRef },
        { "IDirect3DTexture2::Release", tx_Release }, { "IDirect3DTexture2::GetHandle", tx_GetHandle },
        { "IDirect3DTexture2::PaletteChanged", tx_PaletteChanged }, { "IDirect3DTexture2::Load", tx_Load }, { 0, 0 } };
    static const win32hle_shim mt[] = {
        { "IDirect3DMaterial3::QueryInterface", hle_com_QueryInterface }, { "IDirect3DMaterial3::AddRef", hle_com_AddRef },
        { "IDirect3DMaterial3::Release", mt_Release }, { "IDirect3DMaterial3::SetMaterial", mt_SetMaterial },
        { "IDirect3DMaterial3::GetMaterial", mt_GetMaterial }, { "IDirect3DMaterial3::GetHandle", mt_GetHandle }, { 0, 0 } };
    static const win32hle_shim lt[] = {
        { "IDirect3DLight::QueryInterface", hle_com_QueryInterface }, { "IDirect3DLight::AddRef", hle_com_AddRef },
        { "IDirect3DLight::Release", lt_Release }, { "IDirect3DLight::Initialize", ok2 },
        { "IDirect3DLight::SetLight", ok2 }, { "IDirect3DLight::GetLight", ok2 }, { 0, 0 } };
    static const win32hle_shim vb[] = {
        { "IDirect3DVertexBuffer::QueryInterface", hle_com_QueryInterface }, { "IDirect3DVertexBuffer::AddRef", hle_com_AddRef },
        { "IDirect3DVertexBuffer::Release", vb_Release }, { "IDirect3DVertexBuffer::Lock", vb_Lock },
        { "IDirect3DVertexBuffer::Unlock", ok1 }, { "IDirect3DVertexBuffer::ProcessVertices", ok1 },
        { "IDirect3DVertexBuffer::GetVertexBufferDesc", vb_GetVertexBufferDesc },
        { "IDirect3DVertexBuffer::Optimize", ok3 }, { 0, 0 } };
    g_vt_d3d = hle_com_vtable(d3);
    g_vt_dev = hle_com_vtable(dv);
    g_vt_vp = hle_com_vtable(vp);
    g_vt_tex = hle_com_vtable(tx);
    g_vt_mat = hle_com_vtable(mt);
    g_vt_light = hle_com_vtable(lt);
    g_vt_vb = hle_com_vtable(vb);
    g_d3d = hle_com_new(g_vt_d3d, 12);
    MEM32(g_d3d + 4) = 0;
    g_vt_d3d1 = hle_com_vtable(d31);
    g_vt_dev1 = hle_com_vtable(dv1);
    g_vt_tex1 = hle_com_vtable(tx1);
    g_vt_mat1 = hle_com_vtable(mt1);
    g_vt_eb = hle_com_vtable(eb);
    g_d3d1 = hle_com_new(g_vt_d3d1, 12);
    MEM32(g_d3d1 + 4) = 0;
}

uint32_t hle_d3d_query(const uint8_t *iid) {
    uint32_t d1;
    memcpy(&d1, iid, 4);
    if (d1 == 0x3BBA0080u && hle_d3d_dx3) {             /* IDirect3D: DirectX 2 and 3 */
        vtables();
        MEM32(g_d3d1 + 4)++;
        T("IDirect3D -> 0x%08X\n", g_d3d1);
        return g_d3d1;
    }
    if (d1 != 0xBB223240u) return 0;                     /* IDirect3D3 */
    vtables();
    MEM32(g_d3d + 4)++;
    T("IDirect3D3 -> 0x%08X\n", g_d3d);
    return g_d3d;
}
uint32_t hle_d3d_surface_query(uint32_t surface, const uint8_t *iid) {
    uint32_t d1;
    memcpy(&d1, iid, 4);
    if (hle_d3d_dx3 && (!memcmp(iid, IID_HAL, 16) || !memcmp(iid, IID_RGB, 16))) {   /* a DirectX 3 device on the surface */
        vtables();
        return device1_for(surface);
    }
    if (d1 == 0x2CDCD9E0u && hle_d3d_dx3) { vtables(); return texture_for(surface, g_vt_tex1); }   /* IDirect3DTexture */
    if (d1 != 0x93281502u) return 0;                     /* IDirect3DTexture2 */
    vtables();
    return texture_for(surface, g_vt_tex);
}
