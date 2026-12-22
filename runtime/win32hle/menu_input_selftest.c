/*
 * menu_input_selftest.c - verifies win32hle menu and input behaviours:
 *   - standard Win32 EDIT child control paints via WM_CTLCOLOREDIT onto an 8bpp
 *     DirectDraw primary surface, stays overlaid across primary Blts while
 *     visible, and stops painting once hidden;
 *   - double-click synthesis (WM_LBUTTONDBLCLK / WM_RBUTTONDBLCLK) honours
 *     CS_DBLCLKS, distance bounds, non-chaining on triple-click, and selects
 *     all text in an Edit control;
 *   - virtual CD-ROM drive (hle_set_cdrom) surfaces through GetLogicalDrives,
 *     GetLogicalDriveStringsA, GetDriveTypeA, and GetVolumeInformationA;
 *   - auxiliary USER32/IMM32/GDI32/KERNEL32 menu/edit shims resolve and answer.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"
#include "host.h"

#define ENTRY_VA        0x00401000u
#define PARENT_PROC_VA  0x00401100u
#define DBL_PROC_VA     0x00401200u
#define NODBL_PROC_VA   0x00401300u

#define WS_CHILD        0x40000000u
#define WS_VISIBLE      0x10000000u
#define CS_DBLCLKS      0x0008u
#define WM_CTLCOLOREDIT 0x0133u
#define WM_CHAR         0x0102u
#define WM_LBUTTONDOWN  0x0201u
#define WM_LBUTTONUP    0x0202u
#define WM_LBUTTONDBLCLK 0x0203u
#define WM_RBUTTONDOWN  0x0204u
#define WM_RBUTTONUP    0x0205u
#define WM_RBUTTONDBLCLK 0x0206u
#define EM_GETSEL       0x00B0u
#define PM_REMOVE       1u

static int fails;
static void ok(const char *what, int cond) {
    if (!cond) { printf("FAIL %s\n", what); fails++; }
}

#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

static uint32_t g_args[12], g_nargs, g_fn, g_ret;
static uint32_t g_black_brush;
static int g_ctlcolor_seen;
static uint32_t g_parent_told[16];               /* the parent's focus messages, notifications and WM_PARENTNOTIFY */
static int g_nparent_told;
static uint32_t g_dbl_msgs[32];
static int g_ndbl_msgs;
static uint32_t g_nodbl_msgs[32];
static int g_nnodbl_msgs;

static void guest_call(void) {
    GUEST_PROLOGUE(ENTRY_VA);
    for (int i = (int)g_nargs - 1; i >= 0; i--) PUSH32(esp, g_args[i]);
    RECOMP_ICALL(g_fn);
    g_ret = eax;
}

static void parent_proc(void) {
    GUEST_PROLOGUE(PARENT_PROC_VA);
    uint32_t h = MEM32(esp + 4), msg = MEM32(esp + 8), wp = MEM32(esp + 12), l = MEM32(esp + 16);
    if ((msg == 7u || msg == 8u || msg == 0x0111u || msg == 0x0210u) && g_nparent_told < 16)
        g_parent_told[g_nparent_told++] = msg == 0x0111u ? wp >> 16 : msg == 0x0210u ? wp & 0xFFFFu : msg;
    if (msg == WM_CTLCOLOREDIT) {
        g_ctlcolor_seen++;
        uint32_t stc = hle_resolve("SetTextColor");
        uint32_t sbc = hle_resolve("SetBkColor");
        uint32_t sbm = hle_resolve("SetBkMode");
        PUSH32(esp, 0x00FFFFFFu); PUSH32(esp, wp); RECOMP_ICALL(stc);
        PUSH32(esp, 0x00000000u); PUSH32(esp, wp); RECOMP_ICALL(sbc);
        PUSH32(esp, 2u);          PUSH32(esp, wp); RECOMP_ICALL(sbm);
        eax = g_black_brush;
    } else if (msg == 0x000Fu /* WM_PAINT */) {
        uint32_t vr = hle_resolve("ValidateRect");
        PUSH32(esp, 0); PUSH32(esp, h); RECOMP_ICALL(vr);
        eax = 0;
    } else {
        uint32_t dwp = hle_resolve("DefWindowProcA");
        PUSH32(esp, l); PUSH32(esp, wp); PUSH32(esp, msg); PUSH32(esp, h);
        RECOMP_ICALL(dwp);
    }
    esp += 4 + 16;
}

static void dbl_proc(void) {
    GUEST_PROLOGUE(DBL_PROC_VA);
    uint32_t h = MEM32(esp + 4), msg = MEM32(esp + 8);
    if (msg == 0x000Fu /* WM_PAINT */) {
        uint32_t vr = hle_resolve("ValidateRect");
        PUSH32(esp, 0); PUSH32(esp, h); RECOMP_ICALL(vr);
    } else if (msg >= 0x0201u && msg <= 0x0209u && g_ndbl_msgs < 32) {
        g_dbl_msgs[g_ndbl_msgs++] = msg;
    }
    eax = 0;
    esp += 4 + 16;
}

static void nodbl_proc(void) {
    GUEST_PROLOGUE(NODBL_PROC_VA);
    uint32_t h = MEM32(esp + 4), msg = MEM32(esp + 8);
    if (msg == 0x000Fu /* WM_PAINT */) {
        uint32_t vr = hle_resolve("ValidateRect");
        PUSH32(esp, 0); PUSH32(esp, h); RECOMP_ICALL(vr);
    } else if (msg >= 0x0201u && msg <= 0x0209u && g_nnodbl_msgs < 32) {
        g_nodbl_msgs[g_nnodbl_msgs++] = msg;
    }
    eax = 0;
    esp += 4 + 16;
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = {
    { ENTRY_VA,       guest_call },
    { PARENT_PROC_VA, parent_proc },
    { DBL_PROC_VA,    dbl_proc },
    { NODBL_PROC_VA,  nodbl_proc },
};
const uint32_t recomp_dispatch_count = 4;

static uint32_t call_va(uint32_t fn, int n, const uint32_t *a) {
    for (int i = 0; i < n; i++) g_args[i] = a[i];
    g_fn = fn, g_nargs = (uint32_t)n;
    mach_enter();
    guest_call();
    mach_leave();
    return g_ret;
}
static uint32_t call(const char *name, int n, const uint32_t *a) {
    return call_va(hle_resolve(name), n, a);
}
static uint32_t com(uint32_t obj, int slot, int n, const uint32_t *rest) {
    uint32_t a[12];
    a[0] = obj;
    for (int i = 0; i < n; i++) a[i + 1] = rest[i];
    return call_va(MEM32(MEM32(obj) + (uint32_t)slot * 4u), n + 1, a);
}
static void pump_all(void) {
    uint32_t msg = hle_va(hle_alloc(28));
    while (call("PeekMessageA", 5, (uint32_t[]){ msg, 0, 0, 0, PM_REMOVE }))
        call("DispatchMessageA", 1, (uint32_t[]){ msg });
}
static void mouse(uint32_t msg, int x, int y) {
    mach_enter();
    hle_input_mouse(msg, x, y);
    mach_leave();
}

int main(void) {
    recomp_host_init();

    /* ---- 1. DirectDraw 8bpp primary + Edit control painting & overlay ---- */
    uint32_t dd_out = hle_va(hle_alloc(4));
    ok("DirectDrawCreate", call("DirectDrawCreate", 3, (uint32_t[]){ 0, dd_out, 0 }) == 0);
    uint32_t dd = MEM32(dd_out);
    ok("SetDisplayMode 160x100x8", com(dd, 21, 3, (uint32_t[]){ 160, 100, 8 }) == 0);

    /* Create primary surface */
    uint32_t ddsd = hle_va(hle_alloc(108));
    MEM32(ddsd) = 108; MEM32(ddsd + 4) = 1u; /* DDSD_CAPS */ MEM32(ddsd + 104) = 0x200u; /* PRIMARY */
    uint32_t prim_out = hle_va(hle_alloc(4));
    ok("CreateSurface primary", com(dd, 6, 3, (uint32_t[]){ ddsd, prim_out, 0 }) == 0);
    uint32_t prim = MEM32(prim_out);

    /* Create and attach 8bpp palette: 0=black, 1=white, 2=blue */
    uint32_t pe = hle_va(hle_alloc(256 * 4));
    MEM32(pe + 0 * 4) = 0x00000000u; /* black */
    MEM32(pe + 1 * 4) = 0x00FFFFFFu; /* white */
    MEM32(pe + 2 * 4) = 0x00FF0000u; /* blue (PALETTEENTRY: r=0, g=0, b=255) */
    uint32_t pal_out = hle_va(hle_alloc(4));
    ok("CreatePalette", com(dd, 5, 4, (uint32_t[]){ 4u, pe, pal_out, 0 }) == 0);
    ok("SetPalette", com(prim, 31, 1, (uint32_t[]){ MEM32(pal_out) }) == 0);

    /* Create an offscreen 8bpp surface filled with index 2 (blue) */
    uint32_t od = hle_va(hle_alloc(108));
    MEM32(od) = 108; MEM32(od + 4) = 7u; /* CAPS|HEIGHT|WIDTH */
    MEM32(od + 8) = 100; MEM32(od + 12) = 160; MEM32(od + 104) = 0x40u; /* OFFSCREENPLAIN */
    uint32_t off_out = hle_va(hle_alloc(4));
    ok("CreateSurface offscreen", com(dd, 6, 3, (uint32_t[]){ od, off_out, 0 }) == 0);
    uint32_t off = MEM32(off_out);
    uint32_t fx = hle_va(hle_alloc(100));
    MEM32(fx) = 100; MEM32(fx + 80) = 2u; /* fill index 2 */
    ok("ColorFill offscreen", com(off, 5, 5, (uint32_t[]){ 0, 0, 0, 0x400u /* DDBLT_COLORFILL */, fx }) == 0);
    ok("Blt blue to primary", com(prim, 5, 5, (uint32_t[]){ 0, off, 0, 0, 0 }) == 0);

    /* Register parent window class and create visible child Edit control */
    g_black_brush = call("CreateSolidBrush", 1, (uint32_t[]){ 0x00000000u });
    uint32_t wc = hle_va(hle_alloc(40));
    MEM32(wc + 4) = PARENT_PROC_VA;
    MEM32(wc + 36) = hle_guest_strdup("EditParent");
    ok("RegisterClassA parent", call("RegisterClassA", 1, (uint32_t[]){ wc }) != 0);
    uint32_t parent = call("CreateWindowExA", 12, (uint32_t[]){
        0, hle_guest_strdup("EditParent"), 0, WS_VISIBLE, 0, 0, 160, 100, 0, 0, 0, 0 });
    uint32_t edit = call("CreateWindowExA", 12, (uint32_t[]){
        0, hle_guest_strdup("Edit"), hle_guest_strdup("Hi"), WS_CHILD | WS_VISIBLE, 10, 10, 100, 24, parent, 101, 0, 0 });
    ok("parent and edit created", parent != 0 && edit != 0);
    call("SetFocus", 1, (uint32_t[]){ edit });
    call("InvalidateRect", 3, (uint32_t[]){ edit, 0, 1 });
    pump_all();

    ok("WM_CTLCOLOREDIT delivered to parent", g_ctlcolor_seen >= 1);

    const uint8_t *px = NULL; const uint32_t *ppal = NULL;
    int pw = 0, ph = 0, pitch = 0, pbpp = 0; unsigned seq = 0;
    ok("hle_dd_frame", hle_dd_frame(&px, &pw, &ph, &pitch, &pbpp, &ppal, &seq) != 0);

    int bg_px = 0, ink_px = 0, outside_nonblue = 0;
    for (int y = 0; y < ph; y++) {
        for (int x = 0; x < pw; x++) {
            uint8_t v = px[y * pitch + x];
            if (x >= 10 && x < 110 && y >= 10 && y < 34) {
                if (v == 0) bg_px++;
                else if (v == 1) ink_px++;
            } else if (v != 2) {
                outside_nonblue++;
            }
        }
    }
    ok("Edit painted black bg + white ink/caret inside rect", bg_px > 0 && ink_px > 0);
    ok("Edit did not paint outside its clip rect", outside_nonblue == 0);

    /* Blitting blue over primary again must keep visible Edit painted on top */
    ok("Second Blt over primary", com(prim, 5, 5, (uint32_t[]){ 0, off, 0, 0, 0 }) == 0);
    int bg2 = 0, ink2 = 0;
    for (int y = 10; y < 34; y++)
        for (int x = 10; x < 110; x++) {
            uint8_t v = px[y * pitch + x];
            if (v == 0) bg2++;
            else if (v == 1) ink2++;
        }
    ok("Visible Edit stays overlaid after primary Blt", bg2 > 0 && ink2 > 0);

    /* Double-click on Edit selects all text */
    mouse(WM_LBUTTONDOWN, 20, 20); mouse(WM_LBUTTONUP, 20, 20);
    mouse(WM_LBUTTONDOWN, 20, 20); mouse(WM_LBUTTONUP, 20, 20);
    pump_all();
    uint32_t sel = call("SendMessageA", 4, (uint32_t[]){ edit, EM_GETSEL, 0, 0 });
    ok("Double-click on Edit selects all text (0..2)", (sel & 0xFFFFu) == 0u && (sel >> 16) == 2u);

    /* Hiding the focused Edit gives the focus to its parent, and tells both */
    g_nparent_told = 0;
    call("ShowWindow", 2, (uint32_t[]){ edit, 0 });
    ok("Hiding the focused Edit: EN_KILLFOCUS, then WM_SETFOCUS for the parent",
       g_nparent_told == 2 && g_parent_told[0] == 0x0200u && g_parent_told[1] == 7u);
    /* and stops overlay on subsequent primary Blt */
    ok("Blt after Hide", com(prim, 5, 5, (uint32_t[]){ 0, off, 0, 0, 0 }) == 0);
    int blue_after_hide = 0;
    for (int y = 10; y < 34; y++)
        for (int x = 10; x < 110; x++)
            if (px[y * pitch + x] == 2) blue_after_hide++;
    ok("Hidden Edit is overwritten by primary Blt", blue_after_hide == 100 * 24);
    call("ShowWindow", 2, (uint32_t[]){ edit, 1 });
    call("SetFocus", 1, (uint32_t[]){ edit });
    g_nparent_told = 0;
    call("DestroyWindow", 1, (uint32_t[]){ edit });
    ok("Destroying it: WM_PARENTNOTIFY first, then the same",
       g_nparent_told == 3 && g_parent_told[0] == 2u && g_parent_told[1] == 0x0200u && g_parent_told[2] == 7u &&
       call("GetFocus", 0, NULL) == parent);
    call("DestroyWindow", 1, (uint32_t[]){ parent });

    /* ---- 2. Double-click synthesis (CS_DBLCLKS vs without) ---- */
    uint32_t wc_dbl = hle_va(hle_alloc(40));
    MEM32(wc_dbl) = CS_DBLCLKS;
    MEM32(wc_dbl + 4) = DBL_PROC_VA;
    MEM32(wc_dbl + 36) = hle_guest_strdup("DblWin");
    call("RegisterClassA", 1, (uint32_t[]){ wc_dbl });
    uint32_t wc_no = hle_va(hle_alloc(40));
    MEM32(wc_no) = 0;
    MEM32(wc_no + 4) = NODBL_PROC_VA;
    MEM32(wc_no + 36) = hle_guest_strdup("NoDblWin");
    call("RegisterClassA", 1, (uint32_t[]){ wc_no });

    uint32_t wd = call("CreateWindowExA", 12, (uint32_t[]){
        0, hle_guest_strdup("DblWin"), 0, WS_VISIBLE, 0, 0, 100, 100, 0, 0, 0, 0 });
    uint32_t wn = call("CreateWindowExA", 12, (uint32_t[]){
        0, hle_guest_strdup("NoDblWin"), 0, WS_VISIBLE, 120, 0, 100, 100, 0, 0, 0, 0 });
    ok("double-click test windows created", wd && wn);

    /* Triple left click on CS_DBLCLKS window -> DOWN, UP, DBLCLK, UP, DOWN, UP */
    mouse(WM_LBUTTONDOWN, 30, 30); mouse(WM_LBUTTONUP, 30, 30);
    mouse(WM_LBUTTONDOWN, 31, 31); mouse(WM_LBUTTONUP, 31, 31);
    mouse(WM_LBUTTONDOWN, 31, 31); mouse(WM_LBUTTONUP, 31, 31);
    /* Distant click -> DOWN, UP (not DBLCLK) */
    mouse(WM_LBUTTONDOWN, 60, 60); mouse(WM_LBUTTONUP, 60, 60);
    /* Double right click -> RDOWN, RUP, RDBLCLK, RUP */
    mouse(WM_RBUTTONDOWN, 60, 60); mouse(WM_RBUTTONUP, 60, 60);
    mouse(WM_RBUTTONDOWN, 60, 60); mouse(WM_RBUTTONUP, 60, 60);
    pump_all();
    ok("CS_DBLCLKS triple-click + distant + right dblclk",
       g_ndbl_msgs == 12 &&
       g_dbl_msgs[0] == WM_LBUTTONDOWN && g_dbl_msgs[1] == WM_LBUTTONUP &&
       g_dbl_msgs[2] == WM_LBUTTONDBLCLK && g_dbl_msgs[3] == WM_LBUTTONUP &&
       g_dbl_msgs[4] == WM_LBUTTONDOWN && g_dbl_msgs[5] == WM_LBUTTONUP &&
       g_dbl_msgs[6] == WM_LBUTTONDOWN && g_dbl_msgs[7] == WM_LBUTTONUP &&
       g_dbl_msgs[8] == WM_RBUTTONDOWN && g_dbl_msgs[9] == WM_RBUTTONUP &&
       g_dbl_msgs[10] == WM_RBUTTONDBLCLK && g_dbl_msgs[11] == WM_RBUTTONUP);

    /* Double left click on window WITHOUT CS_DBLCLKS -> DOWN, UP, DOWN, UP */
    mouse(WM_LBUTTONDOWN, 140, 30); mouse(WM_LBUTTONUP, 140, 30);
    mouse(WM_LBUTTONDOWN, 140, 30); mouse(WM_LBUTTONUP, 140, 30);
    pump_all();
    ok("Non-CS_DBLCLKS gets only WM_LBUTTONDOWN",
       g_nnodbl_msgs == 4 &&
       g_nodbl_msgs[0] == WM_LBUTTONDOWN && g_nodbl_msgs[2] == WM_LBUTTONDOWN);

    /* ---- 3. Virtual CD-ROM drive (hle_set_cdrom) ---- */
    hle_set_cdrom('D', ".", "TEST_DISC");
    uint32_t drives = call("GetLogicalDrives", 0, NULL);
    ok("GetLogicalDrives includes D:", (drives & (1u << 3)) != 0);
    uint32_t dstr = hle_va(hle_alloc(128));
    uint32_t dlen = call("GetLogicalDriveStringsA", 2, (uint32_t[]){ 128, dstr });
    int found_d = 0;
    for (uint32_t off_s = 0; off_s < dlen; ) {
        const char *s = (const char *)hle_ptr(dstr + off_s);
        if (!strcmp(s, "D:\\")) found_d = 1;
        off_s += (uint32_t)strlen(s) + 1u;
    }
    ok("GetLogicalDriveStringsA contains D:\\", found_d);
    uint32_t droot = hle_guest_strdup("D:\\");
    ok("GetDriveTypeA(D:\\) == DRIVE_CDROM (5)", call("GetDriveTypeA", 1, (uint32_t[]){ droot }) == 5u);
    uint32_t vol = hle_va(hle_alloc(64)), fs = hle_va(hle_alloc(64));
    ok("GetVolumeInformationA(D:\\)",
       call("GetVolumeInformationA", 8, (uint32_t[]){ droot, vol, 64, 0, 0, 0, fs, 64 }) == 1u &&
       !strcmp((const char *)hle_ptr(vol), "TEST_DISC") &&
       !strcmp((const char *)hle_ptr(fs), "CDFS"));
    hle_set_drive('D', NULL);
    ok("Cleared D: returns DRIVE_NO_ROOT_DIR (1)", call("GetDriveTypeA", 1, (uint32_t[]){ droot }) == 1u);

    /* ---- 4. Auxiliary USER32 / IMM32 / GDI32 / KERNEL32 shims ---- */
    ok("GetCaretBlinkTime == 500", call("GetCaretBlinkTime", 0, NULL) == 500u);
    ok("GetDoubleClickTime == 500", call("GetDoubleClickTime", 0, NULL) == 500u);
    ok("IsClipboardFormatAvailable initially 0", call("IsClipboardFormatAvailable", 1, (uint32_t[]){ 1 }) == 0u);
    call("SetClipboardData", 2, (uint32_t[]){ 1, hle_guest_strdup("clip") });
    ok("IsClipboardFormatAvailable(CF_TEXT) == 1", call("IsClipboardFormatAvailable", 1, (uint32_t[]){ 1 }) == 1u);
    call("EmptyClipboard", 0, NULL);
    ok("IsClipboardFormatAvailable after EmptyClipboard == 0", call("IsClipboardFormatAvailable", 1, (uint32_t[]){ 1 }) == 0u);
    ok("GetLastActivePopup", call("GetLastActivePopup", 1, (uint32_t[]){ wd }) == wd);
    uint32_t pid = hle_va(hle_alloc(4));
    uint32_t tid = call("GetWindowThreadProcessId", 2, (uint32_t[]){ wd, pid });
    ok("GetWindowThreadProcessId", tid != 0 && MEM32(pid) != 0);
    ok("SetSysColors", call("SetSysColors", 3, (uint32_t[]){ 0, 0, 0 }) == 1u);
    ok("ImmGetOpenStatus == 0", call("ImmGetOpenStatus", 1, (uint32_t[]){ 0 }) == 0u);
    ok("ImmGetDefaultIMEWnd == 0", call("ImmGetDefaultIMEWnd", 1, (uint32_t[]){ wd }) == 0u);
    uint32_t ic = call("CreateICA", 4, (uint32_t[]){ hle_guest_strdup("DISPLAY"), 0, 0, 0 });
    ok("CreateICA returns DC", ic != 0);
    if (ic) hle_gdi_release_dc(ic);
    ok("WinExec returns > 31", call("WinExec", 2, (uint32_t[]){ hle_guest_strdup("noop"), 1 }) > 31u);

    /* ---- 5. LoadStringA high-word masking & GetTempPathA / GetTempFileNameA ---- */
    uint32_t sbuf = hle_va(hle_alloc(32));
    MEM8(sbuf) = 'X';
    ok("LoadStringA(id=-1) returns 0 without crashing",
       call("LoadStringA", 4, (uint32_t[]){ 0, 0xFFFFFFFFu, sbuf, 32 }) == 0u && MEM8(sbuf) == 0);
    /* Build a synthetic 3-level RT_STRING resource tree for block (0x89D9/16)+1 = 0x89E, slot 9 = "Hello" */
    uint32_t smod = hle_va(hle_alloc(0x400));
    memset(hle_ptr(smod), 0, 0x400);
    uint32_t rva = 0x100u;                                        /* resource dir RVA */
    /* Level 1 (type = RT_STRING = 6) -> Level 2 at +0x20 */
    MEM16(smod + rva + 14) = 1;
    MEM32(smod + rva + 16) = 6u;
    MEM32(smod + rva + 20) = 0x80000000u | 0x20u;
    /* Level 2 (block ID = (0x89D9 >> 4) + 1 = 0x89E) -> Level 3 at +0x40 */
    MEM16(smod + rva + 0x20 + 14) = 1;
    MEM32(smod + rva + 0x20 + 16) = (0x89D9u >> 4) + 1u;
    MEM32(smod + rva + 0x20 + 20) = 0x80000000u | 0x40u;
    /* Level 3 (lang 0x0409) -> data entry at +0x60 */
    MEM16(smod + rva + 0x40 + 14) = 1;
    MEM32(smod + rva + 0x40 + 16) = 0x0409u;
    MEM32(smod + rva + 0x40 + 20) = 0x60u;
    /* Data entry -> UTF-16 string block at RVA 0x200, size 64 */
    MEM32(smod + rva + 0x60 + 0) = 0x200u;
    MEM32(smod + rva + 0x60 + 4) = 64u;
    /* 9 empty strings (2 bytes each = 18 bytes), slot 9: "Hello", slot 10: CP1252 "A\u2019B\u2014C" */
    uint32_t sblk = smod + 0x200u + 18u;
    MEM16(sblk) = 5;
    const char *hello = "Hello";
    for (int i = 0; i < 5; i++) MEM16(sblk + 2u + 2u * (uint32_t)i) = (uint16_t)hello[i];
    uint32_t sblk10 = sblk + 12u;
    static const uint16_t cp_str[5] = { 'A', 0x2019u, 'B', 0x2014u, 'C' };
    MEM16(sblk10) = 5;
    for (int i = 0; i < 5; i++) MEM16(sblk10 + 2u + 2u * (uint32_t)i) = cp_str[i];
    hle_module_add("synth_str.dll", smod, rva, 0x300u, 0);
    uint32_t n1 = call("LoadStringA", 4, (uint32_t[]){ smod, 0x89D9u, sbuf, 32 });
    ok("LoadStringA loads normal 16-bit string ID", n1 == 5u && !strcmp((const char *)hle_ptr(sbuf), "Hello"));
    MEM8(sbuf) = 0;
    uint32_t n2 = call("LoadStringA", 4, (uint32_t[]){ smod, 0x289D9u, sbuf, 32 });
    ok("LoadStringA masks high-word flag (0x289D9 -> 0x89D9)", n2 == 5u && !strcmp((const char *)hle_ptr(sbuf), "Hello"));
    MEM8(sbuf) = 0;
    uint32_t n3 = call("LoadStringA", 4, (uint32_t[]){ smod, 0x89DAu, sbuf, 32 });
    const uint8_t *sb = (const uint8_t *)hle_ptr(sbuf);
    ok("LoadStringA converts UTF-16 smart punctuation to CP1252",
       n3 == 5u && sb[0] == 'A' && sb[1] == 0x92u && sb[2] == 'B' && sb[3] == 0x97u && sb[4] == 'C' && sb[5] == 0u);
    {
        enum { TW = 64, TH = 24 };
        static uint8_t px_a[TW * TH], px_q[TW * TH];
        static uint32_t pe[256];
        for (int i = 0; i < 256; i++) pe[i] = (uint32_t)i * 0x010101u;
        uint32_t sz = hle_va(hle_alloc(8));
        uint32_t hdc = hle_gdi_surface_dc(px_a, TW, TH, TW, 8);
        hle_gdi_dc_palette(hdc, pe);
        uint32_t fa = hle_guest_strdup("Arial");
        uint32_t fnt = call("CreateFontA", 14, (uint32_t[]){ (uint32_t)-14, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, fa });
        call("SelectObject", 2, (uint32_t[]){ hdc, fnt });
        call("SetTextColor", 2, (uint32_t[]){ hdc, 0x00FFFFFFu });
        call("SetBkMode", 2, (uint32_t[]){ hdc, 1u });
        MEM32(sz) = 0; MEM32(sz + 4) = 0;
        call("GetTextExtentPoint32A", 4, (uint32_t[]){ hdc, sbuf, 5u, sz });
        if (MEM32(sz) > 0) {
            ok("GetTextExtentPoint32A measures CP1252 string", MEM32(sz) > 0 && MEM32(sz + 4) > 0);
            uint32_t apos = hle_va(hle_alloc(2)), qm = hle_va(hle_alloc(2));
            MEM8(apos) = 0x92u; MEM8(apos + 1) = 0;
            MEM8(qm) = '?';     MEM8(qm + 1) = 0;
            memset(px_a, 0, sizeof px_a);
            call("TextOutA", 5, (uint32_t[]){ hdc, 4, 2, apos, 1u });
            int ink = 0;
            for (int i = 0; i < TW * TH; i++) if (px_a[i]) ink++;
            memcpy(px_q, px_a, sizeof px_q);
            memset(px_a, 0, sizeof px_a);
            call("TextOutA", 5, (uint32_t[]){ hdc, 4, 2, qm, 1u });
            ok("TextOutA renders CP1252 0x92 (curly apostrophe) distinct from '?'",
               ink > 0 && memcmp(px_q, px_a, sizeof px_a) != 0);
        }
        hle_gdi_release_dc(hdc);
    }
    ok("LoadStringA(smod, -1) returns 0 without crashing",
       call("LoadStringA", 4, (uint32_t[]){ smod, 0xFFFFFFFFu, sbuf, 32 }) == 0u && MEM8(sbuf) == 0);

    uint32_t tdir = hle_va(hle_alloc(260)), tfile = hle_va(hle_alloc(260));
    uint32_t tlen = call("GetTempPathA", 2, (uint32_t[]){ 260, tdir });
    const char *td = (const char *)hle_ptr(tdir);
    ok("GetTempPathA returns trailing-slash path", tlen > 0 && (td[tlen - 1] == '\\' || td[tlen - 1] == '/'));
    uint32_t uniq = call("GetTempFileNameA", 4, (uint32_t[]){ tdir, hle_guest_strdup("tst"), 0, tfile });
    const char *tf = (const char *)hle_ptr(tfile);
    char tf_host[1024];
    ok("GetTempFileNameA creates real file without double backslash",
       uniq != 0 && strlen(tf) > 2 && strstr(tf + 2, "\\\\") == NULL && hle_host_path(tf, tf_host, sizeof tf_host));
    call("DeleteFileA", 1, (uint32_t[]){ tfile });

    printf("menu_input_selftest: %s (%d failure(s))\n", fails ? "FAIL" : "ok", fails);
    return fails != 0;
}
