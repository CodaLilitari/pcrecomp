/*
 * gdi_selftest.c - a GDI game's drawing path and a RIFF read, through the
 * shims as a guest calls them (hle_call_guest on their import VAs):
 *
 *   - a 16-bit 5-5-5 bottom-up DIB section, selected into a memory DC and
 *     BitBlt to a window DC, lands in the window surface the right way up
 *     and converted to 32-bit, and a clip region keeps a column out;
 *   - mmioDescend finds a RIFF form and a chunk in it, mmioRead reads it;
 *   - CreateFontA's width stretches its text as CreateFontIndirectA's lfWidth
 *     does (where a TrueType font is installed to measure);
 *   - text on an 8bpp surface DC lands in the palette index nearest its
 *     colour, and DrawTextA draws inside its rectangle only and measures
 *     with DT_CALCRECT (again where there is a TrueType font).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "win32hle.h"
#include "host.h"

static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL %s\n", what); fails++; } }
static uint32_t call(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }
#define A(p) hle_va(p)                               /* what the guest is handed lives in guest memory */

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

int main(void) {
    recomp_host_init();

    /* the screen: 4x2, 32-bit */
    static uint32_t screen[4 * 2];
    hle_gdi_window_surface((uint8_t *)screen, 4, 2, 16, 32);

    /* a 2x2 BI_RGB 16bpp DIB: bottom-up, so its first row in memory is the bottom one */
    uint8_t *bmi = (uint8_t *)hle_alloc(40);
    bmi[0] = 40, bmi[4] = 2, bmi[8] = 2, bmi[12] = 1, bmi[14] = 16;
    uint32_t *bits = (uint32_t *)hle_alloc(4);
    uint32_t a1[6] = { 0, A(bmi), 0, A(bits), 0, 0 };
    uint32_t dib = call("CreateDIBSection", 6, a1);
    ok("CreateDIBSection", dib && *bits);
    uint16_t *px = (uint16_t *)hle_ptr(*bits);         /* rows are 4 bytes: 2 pixels */
    px[0] = 0x7C00, px[1] = 0x03E0;                       /* bottom row: red, green */
    px[2] = 0x001F, px[3] = 0x7FFF;                       /* top row: blue, white */

    uint32_t z = 0;
    uint32_t mem = call("CreateCompatibleDC", 1, &z);
    uint32_t a2[2] = { mem, dib };
    call("SelectObject", 2, a2);
    uint32_t win = call("GetDC", 1, &z);
    uint32_t a3[9] = { win, 1, 0, 2, 2, mem, 0, 0, 0x00CC0020u };   /* SRCCOPY to (1,0) */
    call("BitBlt", 9, a3);
    ok("top row blue", screen[1] == 0x0000FF);
    ok("top row white", screen[2] == 0xFFFFFF);
    ok("bottom row red", screen[4 + 1] == 0xFF0000);
    ok("bottom row green", screen[4 + 2] == 0x00FF00);
    ok("left of the blit untouched", screen[0] == 0 && screen[4] == 0);

    /* clip to x < 2: the second column stays */
    memset(screen, 0, sizeof screen);
    uint32_t *rc = (uint32_t *)hle_alloc(16);
    rc[2] = rc[3] = 2;
    uint32_t rgn = call("CreateRectRgnIndirect", 1, (uint32_t[]){ A(rc) });
    call("SelectClipRgn", 2, (uint32_t[]){ win, rgn });
    call("BitBlt", 9, a3);
    ok("clipped: inside", screen[1] == 0x0000FF);
    ok("clipped: outside", screen[2] == 0);

    /* RIFF: "RIFF" n "WAVE" "fmt " 4 [1 2 3 4] "data" 2 [9 9] */
    static const uint8_t riff[] = { 'R','I','F','F', 26,0,0,0, 'W','A','V','E', 'f','m','t',' ', 4,0,0,0, 1,2,3,4,
                                    'd','a','t','a', 2,0,0,0, 9,9 };
    const char *td =
#ifdef _WIN32
        getenv("TEMP");
    if (!td || !*td) td = getenv("TMP");
    if (!td || !*td) td = getenv("TMPDIR");
#else
        getenv("TMPDIR");
    if (!td || !*td) td = getenv("TEMP");
    if (!td || !*td) td = getenv("TMP");
#endif
    if (!td || !*td) td = "/tmp";
    char wav_dir[384], wav_path[448];
    snprintf(wav_dir, sizeof wav_dir, "%s", td);
    for (char *c = wav_dir; *c; c++) if (*c == '\\') *c = '/';
    size_t wdl = strlen(wav_dir);
    while (wdl > 1 && wav_dir[wdl - 1] == '/') wav_dir[--wdl] = 0;
    snprintf(wav_path, sizeof wav_path, "%s/hle_selftest.wav", wav_dir);
    FILE *f = fopen(wav_path, "wb");
    ok("create wav fixture", f != NULL);
    if (f) { fwrite(riff, 1, sizeof riff, f); fclose(f); }
    hle_set_drive('T', wav_dir);
    uint32_t h = call("mmioOpenA", 3, (uint32_t[]){ hle_scratch_copy("T:\\hle_selftest.wav", 20), 0, 0 });
    ok("mmioOpenA", h != 0);
    uint32_t *form = (uint32_t *)hle_alloc(20), *ck = (uint32_t *)hle_alloc(20);
    form[2] = 0x45564157u;                               /* 'WAVE' */
    ok("descend RIFF WAVE", call("mmioDescend", 4, (uint32_t[]){ h, A(form), 0, 0x20 }) == 0);
    ck[0] = 0x61746164u;                                 /* 'data': past 'fmt ' */
    ok("find data", call("mmioDescend", 4, (uint32_t[]){ h, A(ck), A(form), 0x10 }) == 0 && ck[1] == 2);
    uint8_t *got = (uint8_t *)hle_alloc(4);
    ok("read data", call("mmioRead", 3, (uint32_t[]){ h, A(got), 4 }) == 2 && got[0] == 9 && got[1] == 9);
    call("mmioClose", 2, (uint32_t[]){ h, 0 });
    unlink(wav_path);
    hle_set_drive('T', NULL);

    /* a font's width: CreateFontA's as LOGFONT's lfWidth */
    {
        uint32_t dc = call("CreateCompatibleDC", 1, (uint32_t[]){ 0 });
        const char *face = "Arial";
        uint32_t fa = hle_scratch_copy(face, (uint32_t)strlen(face) + 1);
        uint32_t *sz = (uint32_t *)hle_alloc(8);
        uint32_t text = hle_scratch_copy("MMMM", 5);
        int cx[3];
        for (int i = 0; i < 3; i++) {
            uint32_t f;
            if (i < 2) {
                uint32_t a[14] = { (uint32_t)-20, i ? 20u : 0u, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, fa };
                f = call("CreateFontA", 14, a);
            } else {                                     /* LOGFONTA: height, width, ..., face at +28 */
                uint8_t *lf = (uint8_t *)hle_alloc(60);
                memset(lf, 0, 60);
                ((int32_t *)lf)[0] = -20, ((int32_t *)lf)[1] = 20, ((int32_t *)lf)[4] = 400;
                memcpy(lf + 28, face, strlen(face) + 1);
                f = call("CreateFontIndirectA", 1, (uint32_t[]){ A(lf) });
            }
            call("SelectObject", 2, (uint32_t[]){ dc, f });
            sz[0] = sz[1] = 0;
            call("GetTextExtentPoint32A", 4, (uint32_t[]){ dc, text, 4, A(sz) });
            cx[i] = (int)sz[0];
        }
        if (cx[0] > 0) {
            ok("CreateFontA's width widens its text", cx[1] > cx[0]);
            ok("...as CreateFontIndirectA's lfWidth does", cx[1] == cx[2]);
        } else {
            printf("(no TrueType font to measure: CreateFontA's width not checked)\n");
        }
    }

    /* text on an 8bpp surface, as a DirectDraw game draws its menus */
    {
        enum { W = 64, H = 32 };
        static uint8_t px8[W * H];
        static uint32_t pe[256];                         /* PALETTEENTRY: r, g, b, flags */
        for (int i = 0; i < 256; i++) pe[i] = (uint32_t)i * 0x010101u;   /* grey ramp */
        pe[7] = 0x0000FFFFu;                             /* index 7: yellow (r 255, g 255, b 0) */
        uint32_t dc = hle_gdi_surface_dc(px8, W, H, W, 8);
        hle_gdi_dc_palette(dc, pe);
        const char *face = "Arial";
        uint32_t fa = hle_scratch_copy(face, (uint32_t)strlen(face) + 1);
        uint32_t a[14] = { (uint32_t)-14, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, fa };
        call("SelectObject", 2, (uint32_t[]){ dc, call("CreateFontA", 14, a) });
        call("SetTextColor", 2, (uint32_t[]){ dc, 0x0000FFFFu });   /* COLORREF yellow */
        call("SetBkMode", 2, (uint32_t[]){ dc, 1 });                /* TRANSPARENT */
        uint32_t *sz = (uint32_t *)hle_alloc(8);
        uint32_t text = hle_scratch_copy("MM", 3);
        call("GetTextExtentPoint32A", 4, (uint32_t[]){ dc, text, 2, A(sz) });
        if (sz[0] > 0) {
            call("TextOutA", 5, (uint32_t[]){ dc, 2, 2, text, 2 });
            int ink = 0, other = 0;
            for (int i = 0; i < W * H; i++) ink += px8[i] == 7, other += px8[i] != 7 && px8[i] != 0;
            ok("TextOutA inks an 8bpp surface", ink > 0);
            ok("...in the palette index nearest its colour", other == 0);

            memset(px8, 0, sizeof px8);
            uint32_t *r = (uint32_t *)hle_alloc(16);
            r[0] = 20, r[1] = 4, r[2] = 60, r[3] = 28;
            uint32_t h = call("DrawTextA", 5, (uint32_t[]){ dc, hle_scratch_copy("&Go", 4), -1, A(r), 0x25 });   /* centred, one line, middle */
            int inside = 0, outside = 0;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++)
                    if (px8[y * W + x]) {
                        if (x >= 20 && x < 60 && y >= 4 && y < 28) inside++; else outside++;
                    }
            ok("DrawTextA draws in its rectangle", inside > 0 && outside == 0);
            ok("DrawTextA returns a height", h > 0);
            r[0] = 0, r[1] = 0, r[2] = 0, r[3] = 0;
            call("DrawTextA", 5, (uint32_t[]){ dc, hle_scratch_copy("Go", 3), -1, A(r), 0x420 });   /* DT_CALCRECT | DT_SINGLELINE */
            ok("DT_CALCRECT measures", r[2] > 0 && r[3] > 0);
        } else {
            printf("(no TrueType font: 8bpp text not checked)\n");
        }
        hle_gdi_release_dc(dc);
    }

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "ok", fails);
    return fails != 0;
}
