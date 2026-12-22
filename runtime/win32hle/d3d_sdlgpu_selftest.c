/* Selftest: the graphics card's enhanced picture (d3d_sdlgpu.c) against the
 * software rasteriser's: the same triangles, states, clears and pictures of
 * the CPU's into both, compared pixel by pixel. A software Vulkan will do
 * (Mesa's lavapipe); with none at all it says so and passes. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "d3d_gpu.h"
const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;
static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL: %s\n", what); fails++; } }

#define W 320
#define H 240
static uint32_t seed = 12345;
static uint32_t rnd(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }
static float frnd(float a, float b) { return a + (b - a) * (float)rnd(65536) / 65535.f; }

static surf_t target, depth, card_target, card_depth;
static surf_t tex[4];
static void surface(surf_t *s, int w, int h, int bpp, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    memset(s, 0, sizeof *s);
    s->w = w, s->h = h, s->bpp = bpp, s->pitch = w * bpp / 8, s->pf_flags = 0x40, s->gen = 1;
    s->px = s->own_px = (uint8_t *)calloc((size_t)s->pitch * (size_t)h, 1);
    s->rmask = r, s->gmask = g, s->bmask = b, s->amask = a;
}
/* Smooth pictures: a step between texels would hide how they are blended. */
static void paint(surf_t *s, int phase) {
    for (int y = 0; y < s->h; y++)
        for (int x = 0; x < s->w; x++) {
            float c[3] = { .5f + .5f * sinf((float)(x + phase) * .4f), .5f + .5f * cosf((float)(y - phase) * .3f), (float)(x + y) / (float)(s->w + s->h) };
            uint32_t v = d3d_pack(s, c[0], c[1], c[2], .5f + .5f * sinf((float)(x * y + phase) * .05f));
            if (s->ck_src && (x / 5 + y / 7) % 3 == 0) v = s->ck_lo;
            if (s->bpp == 16) ((uint16_t *)(void *)(s->px + y * s->pitch))[x] = (uint16_t)v;
            else ((uint32_t *)(void *)(s->px + y * s->pitch))[x] = v;
        }
    s->gen++;
}

static void begin_state(rstate_t *st) {
    memset(st, 0, sizeof *st);
    st->target = &target, st->clip_r = W, st->clip_b = H;
    st->colorop = 4, st->colorarg1 = 2, st->alphaop = 2, st->alphaarg1 = 2;
    st->cull = 1, st->zfunc = 4, st->alphafunc = 8, st->srcblend = 2, st->dstblend = 1;
}
static void both(const rstate_t *st, const rvert_t *v, int line) {
    rstate_t s = *st, c = *st;
    d3d_raster_prepare(&s);
    c.target = &card_target, c.zbuf = st->zbuf ? &card_depth : NULL;
    d3d_raster_prepare(&c);
    if (line) d3d_raster_line(&s, &v[0], &v[1]), hle_d3d_enh->line(&c, &v[0], &v[1]);
    else d3d_raster_triangle(&s, &v[0], &v[1], &v[2]), hle_d3d_enh->triangle(&c, &v[0], &v[1], &v[2]);
}
static void clear_both(int l, int t, int r, int b, uint32_t flags, uint32_t argb, float z) {
    for (int y = t; y < b; y++)
        for (int x = l; x < r; x++) {
            if (flags & 1) ((uint32_t *)(void *)(target.px + y * target.pitch))[x] = argb;
            if (flags & 2) ((uint16_t *)(void *)(depth.px + y * depth.pitch))[x] = (uint16_t)(z * 65535.f);
        }
    hle_d3d_enh->clear(l, t, r, b, flags, argb, z);
}
/* A picture that both have to the last bit. */
static void strips(void) { for (int i = 0; i < 16; i++) clear_both(i * W / 16, 0, (i + 1) * W / 16, H, 1, 0xFF000000u | rnd(1 << 24), 1); }
static rvert_t corner(void) {
    rvert_t v = { frnd(-20, W + 20), frnd(-20, H + 20), frnd(0, 1), frnd(.2f, 4), frnd(0, 1), frnd(0, 1), frnd(0, 1), frnd(0, 1),
                  frnd(0, .5f), frnd(0, .5f), frnd(0, .5f), frnd(0, 1), frnd(-1, 2), frnd(-1, 2) };
    return v;
}
static uint32_t got[W * H];
/* How many pixels are more than `step` apart in some channel. */
static int compare(int step, int *worst) {
    int n = 0;
    *worst = 0;
    if (!hle_d3d_enh->read(got)) { ok("the card's picture can be read", 0); return W * H; }
    for (int i = 0; i < W * H; i++) {
        uint32_t a = ((uint32_t *)(void *)target.px)[i], b = got[i];
        int d = 0;
        for (int s = 0; s < 24; s += 8) { int e = abs((int)(a >> s & 0xFF) - (int)(b >> s & 0xFF)); if (e > d) d = e; }
        n += d > step;
        if (d > *worst) *worst = d;
    }
    return n;
}
static void check(const char *what, int step, int allowed) {
    int worst, n;
    hle_d3d_enh->finish(NULL, NULL);
    n = compare(step, &worst);
    if (n > allowed) { printf("FAIL: %s: %d of %d pixels more than %d apart (allowed %d), the worst by %d\n", what, n, W * H, step, allowed, worst); fails++; }
    else if (getenv("HLE_TEST_VERBOSE")) printf("%s: %d pixels more than %d apart, the worst by %d\n", what, n, step, worst);
}
static void random_triangles(rstate_t *st, int n) { for (int i = 0; i < n; i++) { rvert_t v[3] = { corner(), corner(), corner() }; both(st, v, 0); } }

int main(void) {
#ifdef _WIN32                                            /* the dummy driver has no Vulkan */
    setenv("SDL_VIDEO_DRIVER", "windows", 1);
#else
    setenv("SDL_VIDEO_DRIVER", "offscreen", 1);
#endif
    setenv("HLE_GPU_ANY", "1", 0);
    if (hle_d3d_enhanced_gpu(1) != 0) { printf("d3d_sdlgpu_selftest: no Vulkan here, nothing checked\n"); return 0; }
    ok("in use", hle_d3d_enh && hle_sdlgpu_device());
    surface(&target, W, H, 32, 0xFF0000, 0xFF00, 0xFF, 0);
    surface(&depth, W, H, 16, 0, 0, 0, 0);
    surface(&card_target, W, H, 32, 0xFF0000, 0xFF00, 0xFF, 0);
    surface(&card_depth, W, H, 16, 0, 0, 0, 0);
    surface(&tex[0], 64, 64, 16, 0xF800, 0x07E0, 0x001F, 0);                     /* 565, keyed */
    tex[0].ck_src = 1, tex[0].ck_lo = tex[0].ck_hi = 0xF81F;
    surface(&tex[1], 32, 64, 16, 0x0F00, 0x00F0, 0x000F, 0xF000);                /* 4444 */
    surface(&tex[2], 128, 32, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000u);          /* 8888 */
    surface(&tex[3], 16, 16, 16, 0x7C00, 0x03E0, 0x001F, 0x8000);                /* 1555 */
    for (int i = 0; i < 4; i++) paint(&tex[i], i);
    ok("a target", hle_d3d_enh->open(W, H));
    rstate_t st;
    int one = W * H / 1000;                              /* a pixel in a thousand: on an edge, or a rounding the other way */

    begin_state(&st);
    clear_both(0, 0, W, H, 3, 0xFF204060u, 1);
    check("a clear", 0, 0);
    clear_both(30, 40, 100, 90, 1, 0xFFFF8000u, 1);
    check("a clear of a part, over what was there", 0, 0);
    random_triangles(&st, 12);
    check("shaded triangles", 1, one);
    st.flat = 1;
    random_triangles(&st, 12);
    check("flat ones", 1, one);
    st.flat = 0, st.cull = 2;
    random_triangles(&st, 12);
    st.cull = 3;
    random_triangles(&st, 12);
    check("culling, both ways", 1, one);
    st.cull = 1, st.clip_l = 50, st.clip_t = 60, st.clip_r = 200, st.clip_b = 150;
    random_triangles(&st, 12);
    check("a viewport", 1, one);

    /* A grid of triangles that share their corners: each pixel once, no gaps. */
    begin_state(&st);
    clear_both(0, 0, W, H, 1, 0xFF000000u, 1);
    st.blend = 1, st.srcblend = 2, st.dstblend = 2;      /* added, so a pixel drawn twice shows */
    {
        static rvert_t g[9][12];
        for (int y = 0; y < 9; y++) for (int x = 0; x < 12; x++) {
            g[y][x] = corner();
            g[y][x].x = (float)x * 30.3f - 7 + frnd(-9, 9), g[y][x].y = (float)y * 31.7f - 5 + frnd(-9, 9);
            g[y][x].r = g[y][x].g = g[y][x].b = .25f;
        }
        for (int y = 0; y < 8; y++) for (int x = 0; x < 11; x++) {
            rvert_t a[3] = { g[y][x], g[y][x + 1], g[y + 1][x] }, b[3] = { g[y][x + 1], g[y + 1][x + 1], g[y + 1][x] };
            both(&st, a, 0), both(&st, b, 0);
        }
        hle_d3d_enh->finish(NULL, NULL);
        int gaps = 0, twice = 0, worst;
        compare(1, &worst);
        for (int y = 30; y < H - 30; y++) for (int x = 40; x < W - 40; x++) { uint32_t v = got[y * W + x] & 0xFF; gaps += v < 32, twice += v > 96; }
        ok("a mesh has no gaps", gaps == 0);
        ok("and no pixel twice", twice == 0);
    }

    begin_state(&st);
    for (int t = 0; t < 4; t++)
        for (int mode = 0; mode < 4; mode++) {
            char what[64];
            clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
            st.tex = &tex[t], st.bilinear = mode & 1, st.wrap_u = st.wrap_v = mode >> 1, st.colorkey = t == 0;
            random_triangles(&st, 10);
            snprintf(what, sizeof what, "texture %d, %s, %s", t, mode & 1 ? "linear" : "nearest", mode & 2 ? "wrapped" : "clamped");
            /* Nearest: where the texel changes, a rounding shows as a whole texel. */
            check(what, 3, mode & 1 ? 4 * one : 12 * one);
        }
    st.tex = &tex[1], st.bilinear = 1, st.colorkey = 0;
    static const int ops[] = { 2, 3, 4, 5, 6, 7, 8, 10, 11 };
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
        char what[64];
        clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
        st.colorop = st.alphaop = ops[i], st.colorarg1 = 2, st.colorarg2 = 3, st.alphaarg1 = 2, st.alphaarg2 = 0;
        st.tfactor[0] = .3f, st.tfactor[1] = .6f, st.tfactor[2] = .8f, st.tfactor[3] = .5f;
        random_triangles(&st, 8);
        st.colorarg1 = 0x12, st.colorarg2 = 0x20;        /* the complement, and the alpha for all three */
        random_triangles(&st, 8);
        snprintf(what, sizeof what, "stage operation %d", ops[i]);
        check(what, 8, 4 * one);
    }
    begin_state(&st);
    st.tex = &tex[2], st.bilinear = 1, st.alphaarg1 = 2;
    clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
    st.fog = 1, st.fog_r = .1f, st.fog_g = .5f, st.fog_b = .9f, st.specular = 1;
    random_triangles(&st, 12);
    check("fog and specular", 3, 4 * one);
    st.fog = st.specular = 0, st.alphatest = 1, st.alpharef = 128;
    for (st.alphafunc = 1; st.alphafunc <= 8; st.alphafunc++) random_triangles(&st, 3);
    check("alpha tests", 3, 8 * one);
    st.alphatest = 0, st.blend = 1;
    for (int s = 1; s <= 13; s++)
        for (int d = 1; d <= 10; d++) {
            char what[64];
            clear_both(0, 0, W, H, 1, 0xFF6090C0u, 1);
            st.srcblend = s, st.dstblend = d;
            random_triangles(&st, 3);
            snprintf(what, sizeof what, "blend %d, %d", s, d);
            check(what, 4, 4 * one);
        }
    st.blend = 0, st.zbuf = &depth, st.zenable = st.zwrite = 1;
    for (st.zfunc = 1; st.zfunc <= 8; st.zfunc++) {
        char what[64];
        clear_both(0, 0, W, H, 3, 0xFF6090C0u, st.zfunc == 5 || st.zfunc == 7 ? 0 : 1);
        random_triangles(&st, 8);
        snprintf(what, sizeof what, "depth test %d", st.zfunc);
        check(what, 3, 8 * one);
    }
    st.zfunc = 4;
    clear_both(0, 0, W, H, 3, 0xFF6090C0u, 1);
    random_triangles(&st, 5);
    st.zwrite = 0;
    random_triangles(&st, 5);
    clear_both(60, 50, 260, 190, 2, 0, 1);               /* the depth alone */
    st.zwrite = 1;
    random_triangles(&st, 5);
    check("depth unwritten, and cleared alone", 3, 8 * one);

    /* A texture that changes while a frame is drawn: each triangle has it as it was. */
    begin_state(&st);
    clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
    st.tex = &tex[2], st.bilinear = 1, st.colorop = 2;
    for (int i = 0; i < 6; i++) {
        paint(&tex[2], 10 * i);
        rvert_t v[3] = { corner(), corner(), corner() };
        v[0].x = (float)i * 50, v[0].y = 20, v[1].x = v[0].x + 48, v[1].y = 40, v[2].x = v[0].x + 10, v[2].y = 220;
        both(&st, v, 0);
    }
    check("a texture that changes in a frame", 3, 4 * one);
    paint(&tex[2], 77);
    random_triangles(&st, 4);
    check("and between frames", 3, 4 * one);

    /* Smooth textures. Near, the card's filter and the software's are one. */
    begin_state(&st);
    st.bilinear = 1;
    hle_d3d_texture_smooth(1);
    for (int t = 0; t < 4; t++)
        for (int wrap = 0; wrap < 2; wrap++) {
            char what[64];
            clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
            st.tex = &tex[t], st.wrap_u = st.wrap_v = wrap, st.colorkey = t == 0;
            for (int i = 0; i < 10; i++) {
                rvert_t v[3] = { corner(), corner(), corner() };
                for (int k = 0; k < 3; k++) v[k].rhw = 1, v[k].u = v[k].u * .1f + .9f * (float)wrap, v[k].v *= .1f;
                float area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[1].y - v[0].y) * (v[2].x - v[0].x);
                if (fabsf(area) > 9000) both(&st, v, 0);         /* none so thin that it takes a smaller level */
            }
            snprintf(what, sizeof what, "smooth texture %d, near, %s", t, wrap ? "wrapped" : "clamped");
            check(what, 6, 4 * one);
        }
    {
        /* Far away: a board of single black and white texels is grey, everywhere. */
        static surf_t board;
        surface(&board, 64, 64, 32, 0xFF0000, 0xFF00, 0xFF, 0);
        for (int i = 0; i < 64 * 64; i++) ((uint32_t *)(void *)board.px)[i] = (i ^ i / 64) & 1 ? 0xFFFFFFu : 0;
        begin_state(&st);
        st.tex = &board, st.bilinear = 1;
        static const int at[6][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
        rvert_t v[6];
        for (int i = 0; i < 6; i++)
            v[i] = (rvert_t){ 100.f + 9.f * (float)at[i][0], 100.f + 9.f * (float)at[i][1], 0, 1, 1, 1, 1, 1, 0, 0, 0, 1, (float)at[i][0], (float)at[i][1] };
        int grey[2] = { 0, 0 };
        for (int smooth = 0; smooth < 2; smooth++) {
            hle_d3d_texture_smooth(smooth);
            clear_both(0, 0, W, H, 1, 0xFF000000u, 1);
            both(&st, v, 0), both(&st, v + 3, 0);
            hle_d3d_enh->finish(NULL, NULL);
            hle_d3d_enh->read(got);
            for (int y = 100; y < 109; y++) for (int x = 100; x < 109; x++) { int g = (int)(got[y * W + x] & 0xFF); grey[smooth] += g > 112 && g < 144; }
        }
        ok("a board far away is grey when smooth", grey[1] == 81);
        ok("and flickers when not", grey[0] < 60);

        /* A picture of the host's in its place, smooth without the setting. */
        static uint32_t pic[200 * 100];
        hle_d3d_texture_smooth(0);
        for (int i = 0; i < 200 * 100; i++) pic[i] = 0xFF2060A0u;
        board.pic = pic, board.pic_w = 200, board.pic_h = 100, board.gen++;
        clear_both(0, 0, W, H, 1, 0xFF000000u, 1);
        both(&st, v, 0), both(&st, v + 3, 0);
        for (int i = 0; i < 200 * 100; i++) pic[i] = 0xFFFFFFFFu;     /* the host is done with it, before the frame is */
        hle_d3d_enh->finish(NULL, NULL), hle_d3d_enh->read(got);
        ok("the host's picture in a texture's place", (got[104 * W + 104] & 0xFFFFFF) == 0x2060A0u);
        ok("while the software keeps the game's", (((uint32_t *)(void *)target.px)[104 * W + 104] & 0xFFFFFF) != 0x2060A0u);
        static const uint32_t dot = 0xFF80FF20u;             /* the smallest there is, with no smaller ones under it */
        board.pic = &dot, board.pic_w = board.pic_h = 1, board.gen++;
        both(&st, v, 0), both(&st, v + 3, 0);
        hle_d3d_enh->finish(NULL, NULL), hle_d3d_enh->read(got);
        ok("one of a single pixel", (got[104 * W + 104] & 0xFFFFFF) == 0x80FF20u);
        static uint32_t glass[4] = { 0x80200000u, 0x80200000u, 0x80200000u, 0x80200000u };   /* half there, a dark red */
        board.pic = glass, board.pic_w = board.pic_h = 2, board.gen++;
        st.blend = 1, st.srcblend = 2, st.dstblend = 6;
        clear_both(0, 0, W, H, 1, 0xFF6090C0u, 1);
        both(&st, v, 0), both(&st, v + 3, 0);
        hle_d3d_enh->finish(NULL, NULL), hle_d3d_enh->read(got);
        uint32_t p = got[104 * W + 104];
        ok("one with an alpha", abs((int)(p >> 16 & 0xFF) - 0x40) < 3 && abs((int)(p >> 8 & 0xFF) - 0x48) < 3 && abs((int)(p & 0xFF) - 0x60) < 3);
        clear_both(0, 0, W, H, 1, 0xFF6090C0u, 1);
        both(&st, v, 0), both(&st, v + 3, 0);            /* and in the same frame, beside it: by the source's alpha, and solid */
        for (int i = 0; i < 6; i++) v[i].x += 20;
        st.srcblend = 5;
        both(&st, v, 0), both(&st, v + 3, 0);
        for (int i = 0; i < 6; i++) v[i].x += 20;
        st.blend = 0;
        both(&st, v, 0), both(&st, v + 3, 0);
        for (int i = 0; i < 6; i++) v[i].x -= 40;
        hle_d3d_enh->finish(NULL, NULL), hle_d3d_enh->read(got);
        p = got[104 * W + 124];
        ok("the same by the source's alpha", got[104 * W + 104] == got[104 * W + 105] && abs((int)(p >> 16 & 0xFF) - 0x40) < 3 && abs((int)(p & 0xFF) - 0x60) < 3);
        ok("and solid: its colours, whatever the alpha", (got[104 * W + 144] & 0xFFFFFF) == 0x200000u && (got[104 * W + 104] >> 16 & 0xFF) > 0x3C);
        board.pic = NULL, board.gen++;
        clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
        both(&st, v, 0), both(&st, v + 3, 0);
        check("and the game's own again", 3, 12 * one);
    }

    /* The CPU's drawing over it, scaled, by whole target pixels: here at 5 : 2 and off centre. */
    {
        enum { PW = 100, PH = 96 };
        static uint32_t pic[PW * PH];
        int x_off = 35, mid_w = 250;
        strips();
        for (int y = 10; y < 79; y++) for (int x = 5; x < 89; x++) pic[y * PW + x] = rnd(3) ? 0xFF000000u | rnd(1 << 24) : 0;
        for (int y = 0; y < PH; y++)
            for (int x = 0; x < PW; x++) {
                if (!pic[y * PW + x]) continue;
                for (int yy = y * H / PH; yy < (y + 1) * H / PH; yy++)
                    for (int xx = x_off + x * mid_w / PW; xx < x_off + (x + 1) * mid_w / PW; xx++)
                        ((uint32_t *)(void *)(target.px + yy * target.pitch))[xx] = pic[y * PW + x];
            }
        hle_d3d_enh->pixels(pic, PW, PH, 5, 10, 89, 79, x_off, mid_w);
        check("the CPU's picture", 1, 0);
        random_triangles(&st, 2);
        hle_d3d_enh->pixels(pic, PW, PH, 0, 0, 0, 0, x_off, mid_w);   /* nothing */
        check("and triangles over it", 3, 4 * one);
    }
    /* Its picture of the frame's end goes over the finished one, for that frame: here at 5 : 2 and off centre too, but by
     * area, mixed where two of its pixels, or one and what is under it, meet inside one. */
    {
        enum { PW = 100, PH = 96 };
        static uint32_t pic[PW * PH], under[W * H], first[W * H];
        int x_off = 35, mid_w = 250;
        for (int i = 0; i < PW * PH; i++) pic[i] = rnd(3) ? 0xFF000000u | rnd(1 << 24) : 0;
        strips();
        memcpy(under, target.px, sizeof under);
        for (int turn = 0; turn < 3; turn++) {
            int whole = turn == 2, part = turn == 1;         /* all of it; a part changed; and as the screen's `nearest` has it */
            hle_screen_scale(whole ? "nearest" : "sharp");
            if (part) for (int y = 11; y < 40; y++) for (int x = 23; x < 61; x++) pic[y * PW + x] = rnd(2) ? 0xFF000000u | rnd(1 << 24) : 0;
            for (int yy = 0; yy < H; yy++)
                for (int xx = x_off; xx < x_off + mid_w; xx++) {
                    uint32_t *at = (uint32_t *)(void *)(target.px + yy * target.pitch) + xx;
                    double sum[4] = { 0 }, l = (double)(xx - x_off) * PW / mid_w, r = (double)(xx - x_off + 1) * PW / mid_w, t = (double)yy * PH / H, b = (double)(yy + 1) * PH / H;
                    for (int y = (int)(t + 1e-9); y < PH && y < b - 1e-9; y++)
                        for (int x = (int)(l + 1e-9); x < PW && x < r - 1e-9; x++) {
                            uint32_t c = pic[y * PW + x];
                            double share = (fmin(r, x + 1) - fmax(l, x)) * (fmin(b, y + 1) - fmax(t, y)) / ((r - l) * (b - t));
                            if (whole) share = x + 1 >= r - 1e-9 && y + 1 >= b - 1e-9;        /* the last that it touches */
                            if (c) sum[0] += share * (c >> 16 & 0xFF), sum[1] += share * (c >> 8 & 0xFF), sum[2] += share * (c & 0xFF), sum[3] += share;
                        }
                    for (int k = 0; k < 3; k++) sum[k] += (1 - sum[3]) * (*at >> (16 - 8 * k) & 0xFF) + .5;
                    *at = 0xFF000000u | (uint32_t)sum[0] << 16 | (uint32_t)sum[1] << 8 | (uint32_t)sum[2];
                }
            hle_d3d_enh->over(pic, PW, PH, part ? 23 : 0, part ? 11 : 0, part ? 61 : turn ? 0 : PW, part ? 40 : turn ? 0 : PH, x_off, mid_w);
            check(whole ? "the last picture over it, by whole pixels" : part ? "the last picture with a part changed" : "the last picture over it, by area", 2, 0);
            memcpy(target.px, under, sizeof under);
        }
        check("and gone with the frame", 0, 0);
        /* A scale that is a whole number, 3 to 1 here, has nothing to mix. */
        for (int whole = 1; whole >= 0; whole--) {
            hle_screen_scale(whole ? "nearest" : "sharp");
            hle_d3d_enh->over(pic, PW, H / 3, 0, 0, PW, H / 3, 10, 3 * PW);
            hle_d3d_enh->finish(NULL, NULL);
            ok("the picture at a whole multiple can be read", hle_d3d_enh->read(whole ? first : got));
        }
        ok("at a whole multiple both ways are one", !memcmp(first, got, sizeof got) && memcmp(got, under, sizeof got));
    }
    /* A layer goes over the finished picture for that frame, and leaves the target alone. */
    {
        static uint32_t layer[W * H];
        int worst, over = 0, under = 0;
        for (int y = 0; y < 20; y++) for (int x = 0; x < W; x++) layer[y * W + x] = 0xFF123456u;
        static const int all[4] = { 0, 0, W, H }, part[4] = { 40, 5, 60, 10 };
        hle_d3d_enh->finish(layer, all);
        ok("the layer's picture can be read", hle_d3d_enh->read(got));
        for (int i = 0; i < W * H; i++) {
            if (i < 20 * W) over += got[i] == 0xFF123456u;
            else under += got[i] == 0xFF123456u;
        }
        ok("the layer is over the picture, where it has any", over == 20 * W && under == 0);
        hle_d3d_enh->finish(layer, NULL);
        ok("and again without painting it", hle_d3d_enh->read(got) && got[5] == 0xFF123456u);
        for (int y = 0; y < 20; y++) for (int x = 0; x < W; x++) layer[y * W + x] = 0xFF654321u;
        hle_d3d_enh->finish(layer, part);
        ok("a part of it painted again", hle_d3d_enh->read(got));
        for (int y = over = 0; y < 20; y++)
            for (int x = 0; x < W; x++) over += got[y * W + x] == (x >= 40 && x < 60 && y >= 5 && y < 10 ? 0xFF654321u : 0xFF123456u);
        ok("only that part is new", over == 20 * W);
        hle_d3d_enh->finish(NULL, NULL);
        ok("and gone the frame after", compare(3, &worst) <= 4 * one);
    }
    /* Many frames, with everything in them: the pools and buffers go round. */
    st.blend = 1, st.srcblend = 5, st.dstblend = 6;
    for (int f = 0; f < 60; f++) {
        paint(&tex[f % 4], f);
        for (int t = 0; t < 4; t++) st.tex = &tex[t], random_triangles(&st, f % 7 + 1);
        hle_d3d_enh->finish(NULL, NULL);
    }
    clear_both(0, 0, W, H, 1, 0xFF405060u, 1);
    st.blend = 0, st.tex = &tex[1];
    random_triangles(&st, 5);
    check("after sixty frames", 3, 4 * one);

    /* Antialiased: the same inside, blended along the edges. */
    ok("antialiasing", hle_d3d_enhanced_gpu(4) == 0);
    ok("which wants another target", !hle_d3d_enh->current() && hle_d3d_enh->open(W, H) && hle_d3d_enh->current());
    begin_state(&st);
    clear_both(0, 0, W, H, 1, 0xFF000000u, 1);
    rvert_t v[3] = { corner(), corner(), corner() };
    for (int i = 0; i < 3; i++) v[i].r = v[i].g = v[i].b = 1, v[i].rhw = 1;
    v[0].x = 20, v[0].y = 20, v[1].x = 300, v[1].y = 60, v[2].x = 60, v[2].y = 220;
    both(&st, v, 0);
    hle_d3d_enh->finish(NULL, NULL);
    int worst, off = compare(0, &worst), between = 0;
    for (int i = 0; i < W * H; i++) between += (got[i] & 0xFF) > 0 && (got[i] & 0xFF) < 0xFF;
    ok("only the edges differ", off < 3 * (W + H));
    if (getenv("HLE_TEST_VERBOSE")) printf("antialiased: %d pixels between black and white, %d not the software's\n", between, off);
    hle_d3d_enh->close();
    ok("closed", hle_d3d_enh->texture() == NULL);
    ok("and off", hle_d3d_enhanced_gpu(0) == 0 && !hle_d3d_enh && hle_sdlgpu_device());
    if (fails == 0) printf("d3d_sdlgpu_selftest: all checks passed\n");
    return fails != 0;
}
