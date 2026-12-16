/*
 * d3d_dx3_selftest.c - Direct3D as DirectX 2 and 3 had it (d3d.c), through
 * the shims as a guest calls them: its own objects through their vtable
 * slots, DirectDraw's through their import names.
 *
 *   - off by default: no DDCAPS_3D, and IDirectDraw and a surface answer
 *     no DirectX 3 interface, so other games see no change;
 *   - with hle_d3d_dx3 set: DDCAPS_3D in the driver's caps (not the HEL's),
 *     IDirect3D, two devices enumerated with 172-byte descriptions (the HAL
 *     one with what Hellbender asks of a card), a device from the render
 *     target's QueryInterface, texture formats as DDSURFACEDESCs;
 *   - an execute buffer draws: PROCESSVERTICES copies transformed vertices,
 *     STATERENDER sets states, TRIANGLE draws, EXIT stops;
 *   - a texture through IDirect3DTexture: Load copies the pixels and the
 *     colour key, GetHandle gives the handle TEXTUREHANDLE takes, and
 *     colour keying starts on (COLORKEYENABLE turns it off);
 *   - a bad buffer draws nothing it should not: an instruction running past
 *     the end, a triangle naming vertices never processed;
 *   - a host's hook sees each buffer before it runs, and a second the
 *     drawn target as it ends; a texture handle gives its pixels and key,
 *     a device its state, and a value that is neither gives nothing;
 *   - enhanced rendering draws the batch again at the size a host asks
 *     for, the CPU's drawing over it, the game's surface untouched.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"
#include "host.h"
#include "ddraw_int.h"

static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL %s\n", what); fails++; } }
static uint32_t call(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }
static uint32_t vcall(int slot, int n, const uint32_t *a) { return hle_call_guest(MEM32(MEM32(a[0]) + 4u * (uint32_t)slot), n, a); }
#define A(p) hle_va(p)

/* IDirect3D, IDirect3DDevice, IDirect3DViewport, IDirect3DExecuteBuffer and
 * IDirect3DTexture: their vtable slots, as the DirectX 3 headers order them */
enum { D3_ENUMDEVICES = 4, D3_CREATEVIEWPORT = 7 };
enum { DV_RELEASE = 2, DV_CREATEEB = 6, DV_EXECUTE = 8, DV_ADDVIEWPORT = 9, DV_ENUMTEXFORMATS = 14,
       DV_BEGINSCENE = 19, DV_ENDSCENE = 20, DV_GETDIRECT3D = 21 };
enum { VP_SETVIEWPORT = 5 };
enum { EB_RELEASE = 2, EB_LOCK = 4, EB_UNLOCK = 5, EB_SETDATA = 6, EB_GETDATA = 7 };
enum { TX_GETHANDLE = 4, TX_LOAD = 6 };

static const uint8_t IID_D3D[16] = { 0x80, 0x00, 0xBA, 0x3B, 0x21, 0x24, 0xCF, 0x11, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56 };
static const uint8_t IID_TEX[16] = { 0xE0, 0xD9, 0xDC, 0x2C, 0xA0, 0x25, 0xCF, 0x11, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56 };
static const uint8_t IID_HAL[16] = { 0xE0, 0x3D, 0xE6, 0x84, 0xAA, 0x46, 0xCF, 0x11, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E };

/* ---- the guest's callbacks ---- */
#define CB_DEVICES 0x00410000u
#define CB_FORMATS 0x00410010u
static int g_ndev;
static uint8_t g_guid[2][16];
static uint32_t g_hal[2][43];                            /* the HAL descriptions, 172 bytes */
static void cb_devices(void) {                           /* (guid, description, name, hal, hel, ctx) */
    if (g_ndev < 2) {
        memcpy(g_guid[g_ndev], hle_ptr(A32(0)), 16);
        memcpy(g_hal[g_ndev], hle_ptr(A32(3)), 172);
    }
    g_ndev++;
    RET(1, 6);                                           /* D3DENUMRET_OK */
}
static int g_nfmt;
static uint32_t g_fmt_size[8], g_fmt_bits[8], g_fmt_alpha[8];
static void cb_formats(void) {                           /* (DDSURFACEDESC, ctx) */
    if (g_nfmt < 8) {
        uint32_t sd = A32(0);
        g_fmt_size[g_nfmt] = MEM32(sd), g_fmt_bits[g_nfmt] = MEM32(sd + 0x48 + 12);
        g_fmt_alpha[g_nfmt] = MEM32(sd + 0x48 + 28);
    }
    g_nfmt++;
    RET(1, 2);
}
const recomp_dispatch_entry_t recomp_dispatch_table[] = { { CB_DEVICES, cb_devices }, { CB_FORMATS, cb_formats } };
const uint32_t recomp_dispatch_count = 2;

/* ---- DirectDraw ---- */
static uint32_t g_dd;
static uint32_t iid(const uint8_t *g) { uint8_t *p = (uint8_t *)hle_alloc(16); memcpy(p, g, 16); return A(p); }
static uint32_t out4(void) { uint32_t *p = (uint32_t *)hle_alloc(4); *p = 0; return A(p); }
/* A 16-bit (565) surface: a 3D render target, or a texture. */
static uint32_t surface(int w, int h, uint32_t caps) {
    uint32_t *u = (uint32_t *)hle_alloc(108);
    memset(u, 0, 108);
    u[0] = 108, u[1] = 0x1 | 0x2 | 0x4 | 0x1000;          /* CAPS HEIGHT WIDTH PIXELFORMAT */
    u[2] = (uint32_t)h, u[3] = (uint32_t)w;
    u[18] = 32, u[19] = 0x40, u[21] = 16, u[22] = 0xF800, u[23] = 0x07E0, u[24] = 0x001F;
    u[26] = caps;
    uint32_t o = out4(), a[4] = { g_dd, A(u), o, 0 };
    ok("CreateSurface", call("IDirectDraw::CreateSurface", 4, a) == 0 && MEM32(o));
    return MEM32(o);
}
static uint32_t qi(uint32_t obj, const char *method, const uint8_t *g) {
    uint32_t o = out4(), a[3] = { obj, iid(g), o };
    return call(method, 3, a) == 0 ? MEM32(o) : 0;
}
static uint16_t *pixels(uint32_t s, int *pitch) { surf_t *t = hle_dd_surf(s); *pitch = t->pitch / 2; return (uint16_t *)t->px; }
static void fill(uint32_t s, uint16_t c) {
    surf_t *t = hle_dd_surf(s);
    for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) ((uint16_t *)(t->px + (size_t)y * (size_t)t->pitch))[x] = c;
}
static uint16_t at(uint32_t s, int x, int y) { int p; return pixels(s, &p)[y * p + x]; }

/* ---- execute buffers ---- */
static uint32_t g_dev, g_vp, g_eb;
static int g_hooked;
static uint32_t g_hook_dev, g_hook_size, g_hook_verts;
static uint8_t g_hook_first;
static void on_execute(uint32_t device, const uint8_t *buffer, uint32_t size, const uint32_t *ed) {
    g_hooked++, g_hook_dev = device, g_hook_size = size, g_hook_verts = ed[2];
    g_hook_first = buffer[ed[3]];                        /* the first instruction's opcode */
}
static int g_done;
static uint32_t g_done_dev;
static uint16_t g_done_px;
static void on_done(uint32_t device) {                   /* the batch's picture, as a recorder takes it */
    hle_d3d_pixels_t pi;
    g_done++, g_done_dev = device;
    if (hle_d3d_target_pixels(device, &pi) && pi.bpp == 16)
        g_done_px = ((const uint16_t *)(pi.px + (size_t)3 * (size_t)pi.pitch))[3];
}
static uint8_t *g_w, *g_base;                            /* writing into the locked buffer */
static void ins(uint8_t op, uint8_t size, uint16_t count) { g_w[0] = op, g_w[1] = size, g_w[2] = (uint8_t)count, g_w[3] = (uint8_t)(count >> 8); g_w += 4; }
static void w32(uint32_t v) { memcpy(g_w, &v, 4); g_w += 4; }
static void w16(uint16_t v) { memcpy(g_w, &v, 2); g_w += 2; }
static void wf(float v) { memcpy(g_w, &v, 4); g_w += 4; }
static void tlv(float x, float y, uint32_t c, float u, float v) { wf(x), wf(y), wf(0.5f), wf(1), w32(c), w32(0xFF000000u), wf(u), wf(v); }
static void state(uint32_t s, uint32_t v) { w32(s), w32(v); }
static void begin(void) {
    uint32_t *desc = (uint32_t *)hle_alloc(20);
    memset(desc, 0, 20);
    desc[0] = 20;
    uint32_t a[2] = { g_eb, A(desc) };
    ok("Lock", vcall(EB_LOCK, 2, a) == 0 && desc[4] && desc[3] == 4096);
    g_w = g_base = (uint8_t *)hle_ptr(desc[4]);
    memset(g_base, 0, 4096);
}
/* The first `nverts` vertices written are the vertex data; the rest the instructions. */
static void run(uint32_t nverts) {
    uint32_t a1[1] = { g_eb };
    vcall(EB_UNLOCK, 1, a1);
    uint32_t *ed = (uint32_t *)hle_alloc(48);
    memset(ed, 0, 48);
    ed[0] = 48, ed[1] = 0, ed[2] = nverts, ed[3] = nverts * 32, ed[4] = (uint32_t)(g_w - g_base) - nverts * 32;
    uint32_t a2[2] = { g_eb, A(ed) };
    ok("SetExecuteData", vcall(EB_SETDATA, 2, a2) == 0);
    uint32_t a3[1] = { g_dev }, a4[4] = { g_dev, g_eb, g_vp, 0 };
    vcall(DV_BEGINSCENE, 1, a3);
    ok("Execute", vcall(DV_EXECUTE, 4, a4) == 0);
    vcall(DV_ENDSCENE, 1, a3);
}

int main(void) {
    recomp_host_init();
    uint32_t o = out4(), a0[3] = { 0, o, 0 };
    call("DirectDrawCreate", 3, a0);
    g_dd = MEM32(o);
    uint32_t *caps = (uint32_t *)hle_alloc(316 * 2);
    caps[0] = caps[79] = 316;
    uint32_t gc[3] = { g_dd, A(caps), A(caps + 79) };

    /* off by default */
    call("IDirectDraw::GetCaps", 3, gc);
    ok("no DDCAPS_3D by default", !(caps[1] & 1));
    ok("no IDirect3D by default", qi(g_dd, "IDirectDraw::QueryInterface", IID_D3D) == 0);
    uint32_t rt = surface(16, 16, 0x40 | 0x2000);       /* OFFSCREENPLAIN, 3DDEVICE */
    ok("no device by default", qi(rt, "IDirectDrawSurface::QueryInterface", IID_HAL) == 0);
    ok("no IDirect3DTexture by default", qi(rt, "IDirectDrawSurface::QueryInterface", IID_TEX) == 0);

    /* on: a 3D card */
    hle_d3d_dx3 = 1;
    caps[0] = caps[79] = 316;
    call("IDirectDraw::GetCaps", 3, gc);
    ok("DDCAPS_3D in the driver's caps", caps[1] & 1);
    ok("...and not the HEL's", !(caps[79 + 1] & 1));
    ok("DDSCAPS_3DDEVICE", caps[26] & 0x2000);
    uint32_t d3 = qi(g_dd, "IDirectDraw::QueryInterface", IID_D3D);
    ok("IDirect3D", d3 != 0);

    uint32_t ed[3] = { d3, CB_DEVICES, 0 };
    ok("EnumDevices", vcall(D3_ENUMDEVICES, 3, ed) == 0);
    ok("two devices", g_ndev == 2);
    ok("the second is the HAL", !memcmp(g_guid[1], IID_HAL, 16));
    const uint32_t *hal = g_hal[1];
    ok("172-byte descriptions", hal[0] == 172);
    ok("a colour model: hardware", hal[2] == 2);
    ok("no colour model in the first's HAL description", g_hal[0][2] == 0);
    ok("CULLNONE", hal[25 + 1] & 0x10);                  /* dpcTriCaps at 100: dwMiscCaps */
    ok("flat and Gouraud RGB", (hal[25 + 7] & 0xA) == 0xA);   /* dwShadeCaps */
    ok("perspective textures", hal[25 + 8] & 0x1);       /* dwTextureCaps */
    ok("vertex fog", hal[25 + 2] & 0x80);                /* dwRasterCaps */

    g_dev = qi(rt, "IDirectDrawSurface::QueryInterface", IID_HAL);
    ok("a device from the render target", g_dev != 0);
    uint32_t gd[2] = { g_dev, out4() };
    ok("GetDirect3D", vcall(DV_GETDIRECT3D, 2, gd) == 0 && MEM32(gd[1]) == d3);

    uint32_t tf[3] = { g_dev, CB_FORMATS, 0 };
    vcall(DV_ENUMTEXFORMATS, 3, tf);
    ok("texture formats", g_nfmt >= 2);
    ok("as DDSURFACEDESCs", g_fmt_size[0] == 108);
    int has1555 = 0;
    for (int i = 0; i < g_nfmt && i < 8; i++) if (g_fmt_bits[i] == 16 && g_fmt_alpha[i] == 0x8000) has1555 = 1;
    ok("a 16-bit format with one bit of alpha", has1555);

    uint32_t cv[3] = { d3, out4(), 0 };
    ok("CreateViewport", vcall(D3_CREATEVIEWPORT, 3, cv) == 0 && MEM32(cv[1]));
    g_vp = MEM32(cv[1]);
    uint32_t av[2] = { g_dev, g_vp };
    ok("AddViewport", vcall(DV_ADDVIEWPORT, 2, av) == 0);
    uint32_t *vd = (uint32_t *)hle_alloc(44);
    memset(vd, 0, 44);
    float one = 1;
    vd[0] = 44, vd[3] = 16, vd[4] = 16;
    memcpy(&vd[10], &one, 4);
    uint32_t sv[2] = { g_vp, A(vd) };
    ok("SetViewport", vcall(VP_SETVIEWPORT, 2, sv) == 0);

    uint32_t *ebd = (uint32_t *)hle_alloc(20);
    memset(ebd, 0, 20);
    ebd[0] = 20, ebd[1] = 1, ebd[3] = 4096;              /* D3DDEB_BUFSIZE */
    uint32_t ce[4] = { g_dev, A(ebd), out4(), 0 };
    ok("CreateExecuteBuffer", vcall(DV_CREATEEB, 4, ce) == 0 && MEM32(ce[2]));
    g_eb = MEM32(ce[2]);

    /* a flat red triangle over the top left half */
    hle_d3d_execute_hook = on_execute;
    hle_d3d_execute_done_hook = on_done;
    fill(rt, 0);
    begin();
    tlv(1, 1, 0xFFFF0000u, 0, 0), tlv(15, 1, 0xFFFF0000u, 0, 0), tlv(1, 15, 0xFFFF0000u, 0, 0), tlv(15, 15, 0xFFFF0000u, 0, 0);
    ins(9, 16, 1), w32(2), w16(0), w16(0), w32(4), w32(0);   /* PROCESSVERTICES: COPY 4 */
    ins(8, 8, 3), state(9, 1), state(22, 1), state(1, 0);    /* STATERENDER: flat, no culling, no texture */
    ins(3, 8, 1), w16(0), w16(1), w16(2), w16(0);            /* TRIANGLE: the top left half */
    ins(11, 0, 0);                                           /* EXIT */
    ins(3, 8, 1), w16(1), w16(3), w16(2), w16(0);            /* after EXIT, the bottom right half: never run */
    run(4);
    ok("the triangle is drawn", at(rt, 3, 3) == 0xF800);
    ok("...and nothing after EXIT", at(rt, 13, 13) == 0);
    ok("the hook saw the buffer", g_hooked == 1 && g_hook_dev == g_dev && g_hook_size == 4096 && g_hook_verts == 4 && g_hook_first == 9);
    ok("the done hook saw the drawn batch", g_done == 1 && g_done_dev == g_dev && g_done_px == 0xF800);
    hle_d3d_execute_hook = NULL;
    hle_d3d_execute_done_hook = NULL;
    uint32_t *back = (uint32_t *)hle_alloc(48);
    memset(back, 0, 48);
    back[0] = 48;
    uint32_t ge[2] = { g_eb, A(back) };
    ok("GetExecuteData", vcall(EB_GETDATA, 2, ge) == 0 && back[2] == 4 && back[3] == 128);

    /* a texture: Load copies its pixels and colour key; keying starts on */
    uint32_t src = surface(2, 2, 0x1000), dst = surface(2, 2, 0x1000);   /* DDSCAPS_TEXTURE */
    int p;
    uint16_t *tp = pixels(src, &p);
    tp[0] = 0x07E0, tp[1] = 0x001F, tp[p] = 0x001F, tp[p + 1] = 0x001F;   /* green (the key) top left, blue */
    uint32_t *ck = (uint32_t *)hle_alloc(8);
    ck[0] = ck[1] = 0x07E0;
    uint32_t sk[3] = { src, 0x8, A(ck) };                /* DDCKEY_SRCBLT */
    ok("SetColorKey", call("IDirectDrawSurface::SetColorKey", 3, sk) == 0);
    uint32_t st = qi(src, "IDirectDrawSurface::QueryInterface", IID_TEX), dt = qi(dst, "IDirectDrawSurface::QueryInterface", IID_TEX);
    ok("IDirect3DTexture", st && dt);
    uint32_t ld[2] = { dt, st };
    ok("Load", vcall(TX_LOAD, 2, ld) == 0);
    uint32_t gh[3] = { dt, g_dev, out4() };
    ok("GetHandle", vcall(TX_GETHANDLE, 3, gh) == 0 && MEM32(gh[2]));
    uint32_t handle = MEM32(gh[2]);
    for (int pass = 0; pass < 2; pass++) {
        fill(rt, 0x8410);                                /* grey */
        begin();
        tlv(0, 0, 0xFFFFFFFFu, 0, 0), tlv(8, 0, 0xFFFFFFFFu, 1, 0), tlv(0, 8, 0xFFFFFFFFu, 0, 1), tlv(8, 8, 0xFFFFFFFFu, 1, 1);
        ins(9, 16, 1), w32(2), w16(0), w16(0), w32(4), w32(0);
        if (pass == 0) ins(8, 8, 3), state(1, handle), state(21, 2), state(9, 2);   /* MODULATE, Gouraud */
        else ins(8, 8, 1), state(41, 0);                 /* COLORKEYENABLE off */
        ins(3, 8, 2), w16(0), w16(1), w16(2), w16(0), w16(1), w16(3), w16(2), w16(0);
        ins(11, 0, 0);
        run(4);
        ok("the texture is drawn", at(rt, 6, 6) == 0x001F && at(rt, 6, 2) == 0x001F);
        if (pass == 0) ok("its keyed texel is not (keying starts on)", at(rt, 2, 2) == 0x8410);
        else ok("...and is with COLORKEYENABLE off", at(rt, 2, 2) == 0x07E0);
    }

    /* for a recorder: a handle's pixels, a device's state, and refusal of
     * what is neither (handles are guest values: never trusted) */
    hle_d3d_pixels_t pi;
    ok("texture pixels from the handle", hle_d3d_texture_pixels(handle, &pi) && pi.w == 2 && pi.h == 2 && pi.bpp == 16 && pi.surface == dst);
    ok("...the loaded texels", ((const uint16_t *)pi.px)[0] == 0x07E0 && ((const uint16_t *)pi.px)[1] == 0x001F);
    ok("...and its colour key", pi.ck_src && pi.ck_lo == 0x07E0 && pi.ck_hi == 0x07E0);
    ok("a bad handle gives nothing", !hle_d3d_texture_pixels(0, &pi) && !hle_d3d_texture_pixels(0x12345u, &pi));
    hle_d3d_state_t ds;
    ok("device state", hle_d3d_state(g_dev, &ds) && ds.tex[0] == handle && ds.target == rt && ds.ntlv == 4 && ds.vp_w == 16);
    ok("...as it stands (keying off, wrap effective)", ds.rs[41] == 0 && ds.tss[0][13] == 1 && ds.tss[0][14] == 1);
    ok("...with the processed vertices", ds.tlv && ((const float *)(const void *)ds.tlv)[0] == 0.0f);
    ok("no state for a non-device", !hle_d3d_state(rt, &ds));
    ok("no target for a non-device", !hle_d3d_target_pixels(rt, &pi));

    /* enhanced rendering: the batch again at the size asked, the CPU's
     * drawing over it, the game's surface exactly as without it */
    const uint32_t *epx = NULL;
    int ew = 0, eh = 0;
    ok("no enhanced frame before a size is asked", !hle_d3d_enhanced_frame(&epx, &ew, &eh, NULL));
    hle_d3d_render_size(32, 32);
    fill(rt, 0);
    begin();
    tlv(1, 1, 0xFFFF0000u, 0, 0), tlv(15, 1, 0xFFFF0000u, 0, 0), tlv(1, 15, 0xFFFF0000u, 0, 0), tlv(15, 15, 0xFFFF0000u, 0, 0);
    ins(9, 16, 1), w32(2), w16(0), w16(0), w32(4), w32(0);
    ins(8, 8, 3), state(9, 1), state(22, 1), state(1, 0);
    ins(3, 8, 1), w16(0), w16(1), w16(2), w16(0);
    ins(11, 0, 0);
    run(4);
    ok("the game's picture is as it was", at(rt, 3, 3) == 0xF800 && at(rt, 13, 13) == 0);
    {                                                    /* one CPU pixel, after the batch, through Lock as a game writes */
        uint32_t *sd = (uint32_t *)hle_alloc(108);
        memset(sd, 0, 108);
        sd[0] = 108;
        uint32_t lk[5] = { rt, 0, A(sd), 1, 0 }, ul[2] = { rt, 0 };
        ok("Lock", call("IDirectDrawSurface::Lock", 5, lk) == 0 && sd[9]);
        ((uint16_t *)hle_ptr(sd[9] + 13u * sd[4]))[13] = 0x07E0;
        call("IDirectDrawSurface::Unlock", 2, ul);
    }
    ok("an enhanced frame at the asked size", hle_d3d_enhanced_frame(&epx, &ew, &eh, NULL) && ew == 32 && eh == 32);
    ok("the triangle drawn there too", epx[6 * 32 + 6] == 0xFFFF0000u && epx[7 * 32 + 7] == 0xFFFF0000u);
    ok("the CPU's pixel over it, scaled", epx[26 * 32 + 26] == 0xFF00FF00u && epx[27 * 32 + 27] == 0xFF00FF00u);
    ok("nothing where nothing was drawn", epx[20 * 32 + 20] == 0xFF000000u);
    hle_d3d_render_size(0, 0);

    /* a bad buffer: nothing past the end, no vertex never processed */
    fill(rt, 0);
    begin();
    tlv(1, 1, 0xFFFF0000u, 0, 0), tlv(15, 1, 0xFFFF0000u, 0, 0), tlv(1, 15, 0xFFFF0000u, 0, 0);
    ins(9, 16, 1), w32(2), w16(0), w16(0), w32(3), w32(0);
    ins(8, 8, 2), state(1, 0), state(9, 1);
    ins(3, 8, 1), w16(0), w16(1), w16(200), w16(0);      /* vertex 200 was never processed */
    ins(3, 8, 1000), w16(0), w16(1), w16(2), w16(0);     /* runs past the end */
    run(3);
    ok("a bad buffer draws nothing", at(rt, 3, 3) == 0);

    uint32_t rl[1] = { g_eb };
    ok("the execute buffer goes", vcall(EB_RELEASE, 1, rl) == 0);
    uint32_t rd[1] = { g_dev };
    vcall(DV_RELEASE, 1, rd);

    if (!fails) printf("ok\n");
    return fails != 0;
}
