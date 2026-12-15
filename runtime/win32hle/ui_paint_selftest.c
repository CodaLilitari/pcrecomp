/*
 * ui_paint_selftest.c - End-to-end verification of win32hle opt-in Win95 UI
 * painting, scoped window DCs, real owner-draw HDC, all 8 control classes +
 * msctls_updown32, ComboBox dropdown click, backdrop restore, COMCTL32
 * PropertySheetA, Menu Bar, and TrackPopupMenu.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "host.h"

#define ENTRY_VA      0x00401000u
#define MAINPROC_VA   0x00401100u
#define DLGPROC_VA    0x00401200u
#define PS0PROC_VA    0x00401300u
#define PS1PROC_VA    0x00401400u
#define SUBSTAT_VA    0x00401500u
#define PSPCB_VA      0x00401600u

#define WS_CHILD      0x40000000u
#define WS_VISIBLE    0x10000000u
#define WS_POPUP      0x80000000u
#define WS_CAPTION    0x00C00000u
#define WS_SYSMENU    0x00080000u
#define WS_TABSTOP    0x00010000u

#define WM_INITDIALOG    0x0110u
#define WM_COMMAND       0x0111u
#define WM_INITMENUPOPUP 0x0117u
#define WM_NOTIFY        0x004Eu
#define WM_DRAWITEM      0x002Bu
#define WM_MOUSEMOVE     0x0200u
#define WM_LBUTTONDOWN   0x0201u
#define WM_LBUTTONUP     0x0202u
#define WM_KEYDOWN       0x0100u

#define MF_CHECKED    0x0008u
#define MF_POPUP      0x0010u
#define MF_SEPARATOR  0x0800u
#define TPM_RETURNCMD 0x0100u

#define PSN_SETACTIVE  ((uint32_t)-200)
#define PSN_KILLACTIVE ((uint32_t)-201)
#define PSN_APPLY      ((uint32_t)-202)

#define W 640
#define H 480

static uint32_t g_fb[W * H];
static int fails;
static void ok(const char *what, int cond) {
    if (!cond) { printf("FAIL: %s\n", what); fails++; }
}

#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

static uint32_t g_args[12], g_nargs, g_fn, g_ret;

static uint32_t VA_RegisterClassA, VA_CreateWindowExA, VA_DestroyWindow, VA_SendMessageA;
static uint32_t VA_PeekMessageA, VA_DispatchMessageA, VA_CreateSolidBrush, VA_FillRect, VA_DeleteObject;
static uint32_t VA_DrawTextA, VA_ExtTextOutA, VA_SetBkColor;
static uint32_t VA_CreateMenu, VA_CreatePopupMenu, VA_AppendMenuA, VA_SetMenu, VA_TrackPopupMenu;
static uint32_t VA_CreatePropertySheetPageA, VA_PropertySheetA;
static uint32_t VA_DefWindowProcA, VA_GetStockObject, VA_SelectObject, VA_CreateBitmap;
static uint32_t VA_SetWindowLongA, VA_ShowWindow, VA_GetMenu, VA_SetTextColor;
static uint32_t VA_BeginPaint, VA_EndPaint, VA_IsDialogMessageA, VA_SetFocus, VA_GetFocus;

/* Observed guest events */
static int      g_od_calls;
static uint32_t g_od_last_hdc;
static int      g_initmenupopup_cnt;
static uint32_t g_last_cmd;
static int      g_ps0_init, g_ps0_setact, g_ps0_killact, g_ps0_apply;
static int      g_ps1_init, g_ps1_setact, g_ps1_killact, g_ps1_apply;
static int      g_dlg_closed;
static uint32_t g_dlg_last_btn_cmd;
static int      g_substat_paints;
static uint32_t g_mdi_act_prev, g_mdi_act_cur;
static int      g_pspcb_create, g_pspcb_release, g_pspcb_before_init;

static void guest_call(void) {
    GUEST_PROLOGUE(ENTRY_VA);
    for (int i = (int)g_nargs - 1; i >= 0; i--) PUSH32(esp, g_args[i]);
    RECOMP_ICALL(g_fn);
    g_ret = eax;
}

static void main_wndproc(void) {
    GUEST_PROLOGUE(MAINPROC_VA);
    uint32_t hwnd = MEM32(esp + 4), msg = MEM32(esp + 8), wp = MEM32(esp + 12), lp = MEM32(esp + 16);
    if (msg == WM_INITMENUPOPUP) g_initmenupopup_cnt++;
    if (msg == WM_COMMAND) g_last_cmd = wp & 0xFFFFu;
    if (msg == 0x0222u /* WM_MDIACTIVATE */) { g_mdi_act_prev = wp; g_mdi_act_cur = lp; }
    PUSH32(esp, lp); PUSH32(esp, wp); PUSH32(esp, msg); PUSH32(esp, hwnd);
    RECOMP_ICALL(VA_DefWindowProcA);
    esp += 4 + 16;
}

static void dlg_wndproc(void) {
    GUEST_PROLOGUE(DLGPROC_VA);
    uint32_t msg = MEM32(esp + 8), wp = MEM32(esp + 12), lp = MEM32(esp + 16);
    if (msg == WM_DRAWITEM && lp) {
        g_od_calls++;
        uint32_t hdc = MEM32(lp + 24);
        g_od_last_hdc = hdc;
        /* Paint vivid orange (COLORREF 0x000088FF -> RGB 0xFF8800) inside rcItem (lp + 28) */
        PUSH32(esp, 0x000088FFu);
        RECOMP_ICALL(VA_CreateSolidBrush);
        uint32_t br = eax;
        PUSH32(esp, br); PUSH32(esp, lp + 28); PUSH32(esp, hdc);
        RECOMP_ICALL(VA_FillRect);
        PUSH32(esp, br);
        RECOMP_ICALL(VA_DeleteObject);
        eax = 1;
    } else if (msg == WM_COMMAND && (wp & 0xFFFFu) == 2u) {
        g_dlg_closed = 1;
        eax = 1;
    } else if (msg == WM_COMMAND && ((wp >> 16) & 0xFFFFu) == 0u) {
        g_dlg_last_btn_cmd = wp & 0xFFFFu;
        eax = 1;
    } else {
        eax = 0;
    }
    esp += 4 + 16;
}

static void ps0_dlgproc(void) {
    GUEST_PROLOGUE(PS0PROC_VA);
    uint32_t msg = MEM32(esp + 8), lp = MEM32(esp + 16);
    if (msg == WM_INITDIALOG) { g_ps0_init++; eax = 1; }
    else if (msg == WM_NOTIFY && lp) {
        uint32_t code = MEM32(lp + 8);
        if (code == PSN_SETACTIVE) g_ps0_setact++;
        else if (code == PSN_KILLACTIVE) g_ps0_killact++;
        else if (code == PSN_APPLY) g_ps0_apply++;
        eax = 1;
    } else eax = 0;
    esp += 4 + 16;
}

static void ps1_dlgproc(void) {
    GUEST_PROLOGUE(PS1PROC_VA);
    uint32_t msg = MEM32(esp + 8), lp = MEM32(esp + 16);
    if (msg == WM_INITDIALOG) { g_ps1_init++; eax = 1; }
    else if (msg == WM_NOTIFY && lp) {
        uint32_t code = MEM32(lp + 8);
        if (code == PSN_SETACTIVE) g_ps1_setact++;
        else if (code == PSN_KILLACTIVE) g_ps1_killact++;
        else if (code == PSN_APPLY) g_ps1_apply++;
        eax = 1;
    } else eax = 0;
    esp += 4 + 16;
}

static void substat_wndproc(void) {
    GUEST_PROLOGUE(SUBSTAT_VA);
    uint32_t hwnd = MEM32(esp + 4), msg = MEM32(esp + 8), wp = MEM32(esp + 12), lp = MEM32(esp + 16);
    if (msg == 0x000Fu /* WM_PAINT */) {
        g_substat_paints++;
        uint32_t ps = hle_va(hle_alloc(64));
        PUSH32(esp, ps); PUSH32(esp, hwnd);
        RECOMP_ICALL(VA_BeginPaint);
        uint32_t hdc = eax;
        uint32_t r = hle_va(hle_alloc(16));
        MEM32(r) = 0; MEM32(r + 4) = 0; MEM32(r + 8) = 80; MEM32(r + 12) = 18;
        /* Paint pure cyan (COLORREF 0x00FFFF00 -> RGB 0x00FFFF) so default black text would be caught */
        PUSH32(esp, 0x00FFFF00u);
        RECOMP_ICALL(VA_CreateSolidBrush);
        uint32_t br = eax;
        PUSH32(esp, br); PUSH32(esp, r); PUSH32(esp, hdc);
        RECOMP_ICALL(VA_FillRect);
        PUSH32(esp, br);
        RECOMP_ICALL(VA_DeleteObject);
        PUSH32(esp, ps); PUSH32(esp, hwnd);
        RECOMP_ICALL(VA_EndPaint);
        eax = 0;
    } else {
        PUSH32(esp, lp); PUSH32(esp, wp); PUSH32(esp, msg); PUSH32(esp, hwnd);
        RECOMP_ICALL(VA_DefWindowProcA);
    }
    esp += 4 + 16;
}

static void psp_callback(void) {
    GUEST_PROLOGUE(PSPCB_VA);
    uint32_t umsg = MEM32(esp + 8);
    if (umsg == 2u /* PSPCB_CREATE */) {
        g_pspcb_create++;
        if (g_ps0_init == 0) g_pspcb_before_init = 1;
        eax = 1;
    } else if (umsg == 1u /* PSPCB_RELEASE */) {
        g_pspcb_release++;
        eax = 1;
    } else {
        eax = 1;
    }
    esp += 4 + 12;
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = {
    { ENTRY_VA,    guest_call },
    { MAINPROC_VA, main_wndproc },
    { DLGPROC_VA,  dlg_wndproc },
    { PS0PROC_VA,  ps0_dlgproc },
    { PS1PROC_VA,  ps1_dlgproc },
    { SUBSTAT_VA,  substat_wndproc },
    { PSPCB_VA,    psp_callback },
};
const uint32_t recomp_dispatch_count = 7;

static uint32_t call(uint32_t fn, int n, const uint32_t *a) {
    for (int i = 0; i < n; i++) g_args[i] = a[i];
    g_fn = fn; g_nargs = (uint32_t)n;
    mach_enter();
    guest_call();
    mach_leave();
    return g_ret;
}

static void drain_msgs(void) {
    uint32_t msg = hle_va(hle_alloc(28));
    for (int k = 0; k < 64; k++) {
        if (!call(VA_PeekMessageA, 5, (uint32_t[]){ msg, 0, 0, 0, 1u })) break;
        if (MEM32(msg + 4) == 0x000Fu) break;            /* stop on synthetic WM_PAINT */
        call(VA_DispatchMessageA, 1, (uint32_t[]){ msg });
    }
    hle_free(hle_ptr(msg));
}

/* Build a minimal standard DLGTEMPLATE in guest memory (0 controls, w x h DLU, UTF-16 title). */
static uint32_t make_dlg_tmpl(int w_dlu, int h_dlu, const char *title) {
    uint8_t *b = (uint8_t *)hle_alloc(256);
    uint32_t style = WS_CHILD | WS_VISIBLE;
    memcpy(b + 0, &style, 4);
    uint16_t cnt = 0, x = 0, y = 0, cx = (uint16_t)w_dlu, cy = (uint16_t)h_dlu;
    memcpy(b + 8, &cnt, 2); memcpy(b + 10, &x, 2); memcpy(b + 12, &y, 2);
    memcpy(b + 14, &cx, 2); memcpy(b + 16, &cy, 2);
    /* menu = 0, class = 0, title = UTF-16 */
    int p = 18;
    b[p++] = 0; b[p++] = 0;                              /* menu */
    b[p++] = 0; b[p++] = 0;                              /* class */
    for (int i = 0; title[i]; i++) { b[p++] = (uint8_t)title[i]; b[p++] = 0; }
    b[p++] = 0; b[p++] = 0;
    return hle_va(b);
}

static void fill_bg(uint32_t rgb) {
    for (int i = 0; i < W * H; i++) g_fb[i] = rgb;
}

static int has_color_in_rect(int l, int t, int r, int b, uint32_t rgb) {
    for (int y = t; y < b; y++)
        for (int x = l; x < r; x++)
            if (x >= 0 && y >= 0 && x < W && y < H && (g_fb[y * W + x] & 0xFFFFFFu) == (rgb & 0xFFFFFFu))
                return 1;
    return 0;
}

static void dump_ppm(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; i++) {
        uint8_t p[3] = { (uint8_t)(g_fb[i] >> 16), (uint8_t)(g_fb[i] >> 8), (uint8_t)g_fb[i] };
        fwrite(p, 1, 3, f);
    }
    fclose(f);
}

/* Scripted pump for modal TrackPopupMenu click test */
static int g_tpm_tick, g_tpm_x, g_tpm_y;
static void tpm_pump(void) {
    g_tpm_tick++;
    if (g_tpm_tick == 2) hle_input_mouse(WM_MOUSEMOVE, g_tpm_x, g_tpm_y);
    if (g_tpm_tick == 3) hle_input_mouse(WM_LBUTTONDOWN, g_tpm_x, g_tpm_y);
    if (g_tpm_tick == 4) hle_input_mouse(WM_LBUTTONUP, g_tpm_x, g_tpm_y);
}

int main(void) {
    recomp_host_init();
    hle_comctl32_ps_register();
    hle_gdi_window_surface((uint8_t *)g_fb, W, H, W * 4, 32);
    hle_set_screen_size(W, H);
    hle_ui_paint_enable(1);

    VA_RegisterClassA           = hle_resolve("RegisterClassA");
    VA_CreateWindowExA          = hle_resolve("CreateWindowExA");
    VA_DestroyWindow            = hle_resolve("DestroyWindow");
    VA_SendMessageA             = hle_resolve("SendMessageA");
    VA_PeekMessageA             = hle_resolve("PeekMessageA");
    VA_DispatchMessageA         = hle_resolve("DispatchMessageA");
    VA_CreateSolidBrush         = hle_resolve("CreateSolidBrush");
    VA_FillRect                 = hle_resolve("FillRect");
    VA_DeleteObject             = hle_resolve("DeleteObject");
    VA_DrawTextA                = hle_resolve("DrawTextA");
    VA_ExtTextOutA              = hle_resolve("ExtTextOutA");
    VA_SetBkColor               = hle_resolve("SetBkColor");
    VA_CreateMenu               = hle_resolve("CreateMenu");
    VA_CreatePopupMenu          = hle_resolve("CreatePopupMenu");
    VA_AppendMenuA              = hle_resolve("AppendMenuA");
    VA_SetMenu                  = hle_resolve("SetMenu");
    VA_TrackPopupMenu           = hle_resolve("TrackPopupMenu");
    VA_CreatePropertySheetPageA = hle_resolve("CreatePropertySheetPageA");
    VA_PropertySheetA           = hle_resolve("PropertySheetA");
    VA_DefWindowProcA           = hle_resolve("DefWindowProcA");
    VA_GetStockObject           = hle_resolve("GetStockObject");
    VA_SelectObject             = hle_resolve("SelectObject");
    VA_CreateBitmap             = hle_resolve("CreateBitmap");
    VA_SetWindowLongA           = hle_resolve("SetWindowLongA");
    VA_ShowWindow               = hle_resolve("ShowWindow");
    VA_GetMenu                  = hle_resolve("GetMenu");
    VA_SetTextColor             = hle_resolve("SetTextColor");
    VA_BeginPaint               = hle_resolve("BeginPaint");
    VA_EndPaint                 = hle_resolve("EndPaint");
    VA_IsDialogMessageA         = hle_resolve("IsDialogMessageA");
    VA_SetFocus                 = hle_resolve("SetFocus");
    VA_GetFocus                 = hle_resolve("GetFocus");
    ok("all required shims resolve", VA_DrawTextA && VA_ExtTextOutA && VA_PropertySheetA && VA_TrackPopupMenu);

    /* 1. Scoped window DC origin & clip + ExtTextOutA(ETO_OPAQUE) + DrawTextA */
    fill_bg(0x00112233u);
    uint32_t sdc = hle_gdi_window_dc_for(100, 80, 120, 40);
    ok("window_dc_for succeeds", sdc != 0);
    call(VA_SetBkColor, 2, (uint32_t[]){ sdc, 0x0000FF00u });  /* green */
    uint32_t rc = hle_va(hle_alloc(16));
    MEM32(rc) = 0; MEM32(rc + 4) = 0; MEM32(rc + 8) = 200; MEM32(rc + 12) = 100; /* exceeds clip! */
    call(VA_ExtTextOutA, 8, (uint32_t[]){ sdc, 4, 4, 2u /* ETO_OPAQUE */, rc, 0, 0, 0 });
    ok("ExtTextOutA painted inside clipped window", (g_fb[90 * W + 110] & 0xFFFFFFu) == 0x0000FF00u);
    ok("ExtTextOutA clipped outside window right edge", (g_fb[90 * W + 225] & 0xFFFFFFu) == 0x00112233u);
    ok("ExtTextOutA clipped outside window top edge", (g_fb[75 * W + 110] & 0xFFFFFFu) == 0x00112233u);
    /* DrawTextA real rasterization + DT_CALCRECT */
    MEM32(rc) = 4; MEM32(rc + 4) = 4; MEM32(rc + 8) = 116; MEM32(rc + 12) = 36;
    uint32_t dtxt = hle_guest_strdup("&Hellbender");
    uint32_t h_calc = call(VA_DrawTextA, 5, (uint32_t[]){ sdc, dtxt, 0xFFFFFFFFu, rc, 0x0420u /* CALCRECT|SINGLELINE */ });
    ok("DrawTextA DT_CALCRECT updates right/bottom", h_calc >= 10 && (int)MEM32(rc + 8) > 30);
    MEM32(rc) = 4; MEM32(rc + 4) = 4; MEM32(rc + 8) = 116; MEM32(rc + 12) = 36;
    call(VA_DrawTextA, 5, (uint32_t[]){ sdc, dtxt, 0xFFFFFFFFu, rc, 0x0024u /* VCENTER|SINGLELINE */ });
    ok("DrawTextA drew black text glyphs over green", has_color_in_rect(104, 84, 200, 116, 0x000000u));
    hle_gdi_window_dc_release(sdc);

    /* 2. Register main window + attach Win95 Menu Bar with nested submenu */
    uint32_t wc = hle_va(hle_alloc(40));
    MEM32(wc + 4) = MAINPROC_VA;
    MEM32(wc + 36) = hle_guest_strdup("hb_main");
    call(VA_RegisterClassA, 1, (uint32_t[]){ wc });
    uint32_t main_hwnd = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("hb_main"), hle_guest_strdup("Hellbender"), WS_VISIBLE,
        0, 0, W, H, 0, 0, 0, 0 });
    uint32_t hbar = call(VA_CreateMenu, 0, NULL);
    uint32_t hgame = call(VA_CreatePopupMenu, 0, NULL);
    call(VA_AppendMenuA, 4, (uint32_t[]){ hgame, 0u, 101u, hle_guest_strdup("&New Game\tF2") });
    call(VA_AppendMenuA, 4, (uint32_t[]){ hgame, MF_SEPARATOR, 0u, 0u });
    call(VA_AppendMenuA, 4, (uint32_t[]){ hgame, 0u, 102u, hle_guest_strdup("E&xit") });
    uint32_t hview = call(VA_CreatePopupMenu, 0, NULL);
    uint32_t hpilot = call(VA_CreatePopupMenu, 0, NULL);
    call(VA_AppendMenuA, 4, (uint32_t[]){ hpilot, MF_CHECKED, 201u, hle_guest_strdup("&Cockpit") });
    call(VA_AppendMenuA, 4, (uint32_t[]){ hview, MF_POPUP, hpilot, hle_guest_strdup("&Pilot View") });
    call(VA_AppendMenuA, 4, (uint32_t[]){ hbar, MF_POPUP, hgame, hle_guest_strdup("&Game") });
    call(VA_AppendMenuA, 4, (uint32_t[]){ hbar, MF_POPUP, hview, hle_guest_strdup("&View") });
    call(VA_SetMenu, 2, (uint32_t[]){ main_hwnd, hbar });
    ok("menu bar height is 20px", hle_ui_paint_menu_bar_height() == 20);

    /* 3. Dialog with ALL 8 controls + msctls_updown32 + Owner-Draw + Backdrop Save/Restore */
    fill_bg(0x00226688u);
    uint32_t dlg = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("#32770"), hle_guest_strdup("Quick Configuration"),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        80, 60, 480, 340, main_hwnd, 0, 0, 0 });
    call(hle_resolve("SetWindowLongA"), 3, (uint32_t[]){ dlg, 4u /* DWL_DLGPROC */, DLGPROC_VA });

    /* Owner-draw button */
    uint32_t odb = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Button"), hle_guest_strdup("OD"), WS_CHILD | WS_VISIBLE | 0xBu,
        16, 14, 120, 32, dlg, 300, 0, 0 });
    /* GroupBox + CheckBox + RadioButton + PushButton */
    call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Button"), hle_guest_strdup("Options"), WS_CHILD | WS_VISIBLE | 7u,
        150, 10, 310, 86, dlg, 301, 0, 0 });
    uint32_t chk = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Button"), hle_guest_strdup("Show &Videos"), WS_CHILD | WS_VISIBLE | 3u,
        164, 30, 130, 18, dlg, 302, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ chk, 0xF1u, 1, 0 });
    uint32_t rad = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Button"), hle_guest_strdup("&CD Music"), WS_CHILD | WS_VISIBLE | 9u,
        164, 54, 130, 18, dlg, 303, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ rad, 0xF1u, 1, 0 });
    call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Button"), hle_guest_strdup("&Begin Mission"), WS_CHILD | WS_VISIBLE | 1u /* DEFPUSH */,
        340, 296, 120, 28, dlg, 1, 0, 0 });
    /* Static text + Static bitmap */
    call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Static"), hle_guest_strdup("Pilot Name:"), WS_CHILD | WS_VISIBLE,
        16, 60, 100, 18, dlg, 304, 0, 0 });
    uint32_t bmp_px[16 * 16];
    for (int i = 0; i < 256; i++) bmp_px[i] = 0x00FF00FFu;
    uint32_t hbmp = hle_gdi_make_dib(16, 16, 32, (uint8_t *)bmp_px, 1, NULL, 0, 0);
    uint32_t st_bmp = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Static"), 0, WS_CHILD | WS_VISIBLE | 0xEu /* SS_BITMAP */,
        320, 30, 24, 24, dlg, 305, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ st_bmp, 0x0172u /* STM_SETIMAGE */, 0, hbmp });
    /* Edit + UpDown buddy */
    uint32_t ed = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Edit"), hle_guest_strdup("5"), WS_CHILD | WS_VISIBLE | WS_TABSTOP,
        16, 80, 80, 22, dlg, 306, 0, 0 });
    uint32_t ud = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("msctls_updown32"), 0, WS_CHILD | WS_VISIBLE | 0x12u /* AUTOBUDDY|SETBUDDYINT */,
        98, 80, 18, 22, dlg, 307, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ ud, 0x046Fu /* UDM_SETRANGE32 */, 0, 10 });
    call(VA_SendMessageA, 4, (uint32_t[]){ ud, 0x0471u /* UDM_SETPOS32 */, 0, 5 });
    /* ListBox */
    uint32_t lb = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("ListBox"), 0, WS_CHILD | WS_VISIBLE | 1u,
        16, 114, 180, 76, dlg, 308, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ lb, 0x0180u, 0, hle_guest_strdup("Hellbender") });
    call(VA_SendMessageA, 4, (uint32_t[]){ lb, 0x0180u, 0, hle_guest_strdup("War Hammer") });
    call(VA_SendMessageA, 4, (uint32_t[]){ lb, 0x0186u, 1, 0 });
    /* ComboBox */
    uint32_t cb = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("ComboBox"), 0, WS_CHILD | WS_VISIBLE | 3u /* DROPDOWNLIST */,
        220, 114, 180, 110, dlg, 309, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x0143u, 0, hle_guest_strdup("Keyboard") });
    call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x0143u, 0, hle_guest_strdup("Joystick") });
    call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x0143u, 0, hle_guest_strdup("Mouse") });
    call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x014Eu, 0, 0 });
    /* Trackbar + Progress */
    uint32_t tb = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("msctls_trackbar32"), 0, WS_CHILD | WS_VISIBLE,
        16, 206, 180, 28, dlg, 310, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ tb, 0x0405u, 1, 40 });
    uint32_t pb = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("msctls_progress32"), 0, WS_CHILD | WS_VISIBLE,
        16, 248, 180, 20, dlg, 311, 0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ pb, 0x0402u, 60, 0 });
    (void)odb;

    hle_ui_paint_flush();
    ok("owner-draw received real HDC (not 0x0DC00001)", g_od_calls > 0 && g_od_last_hdc != 0x0DC00001u && g_od_last_hdc != 0);
    ok("owner-draw button painted vivid orange on screen", has_color_in_rect(96, 74, 216, 106, 0xFF8800u));
    ok("dialog title bar painted classic navy #000080", has_color_in_rect(80, 40, 560, 60, 0x000080u));
    ok("SS_BITMAP painted magenta DIB", has_color_in_rect(400, 90, 424, 114, 0xFF00FFu));
    ok("progress bar painted navy fill", has_color_in_rect(96, 308, 220, 328, 0x000080u));

    /* Click UpDown upper half -> pos 5 -> 6 and buddy Edit text == "6" */
    mach_enter();
    hle_input_mouse(WM_LBUTTONDOWN, 80 + 98 + 9, 60 + 80 + 4);
    hle_input_mouse(WM_LBUTTONUP,   80 + 98 + 9, 60 + 80 + 4);
    mach_leave();
    drain_msgs();
    uint32_t ud_pos = call(VA_SendMessageA, 4, (uint32_t[]){ ud, 0x0472u /* UDM_GETPOS32 */, 0, 0 });
    uint32_t ed_buf = hle_va(hle_alloc(32));
    call(VA_SendMessageA, 4, (uint32_t[]){ ed, 0x000Du /* WM_GETTEXT */, 32, ed_buf });
    ok("UpDown click incremented pos to 6 and synced buddy Edit", ud_pos == 6 && strcmp((char *)hle_ptr(ed_buf), "6") == 0);

    /* Click ComboBox to open dropdown, then click row 1 ("Joystick") */
    mach_enter();
    hle_input_mouse(WM_LBUTTONDOWN, 80 + 220 + 170, 60 + 114 + 10);
    hle_input_mouse(WM_LBUTTONUP,   80 + 220 + 170, 60 + 114 + 10);
    mach_leave();
    drain_msgs();
    hle_ui_paint_flush();
    ok("ComboBox opened dropdown", call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x0157u, 0, 0 }) == 1);
    const char *ppm = getenv("UI_SELFTEST_PPM");
    if (ppm && *ppm) dump_ppm(ppm);
    mach_enter();
    hle_input_mouse(WM_LBUTTONDOWN, 80 + 220 + 30, 60 + 114 + 21 + 2 + 18); /* row 1 */
    hle_input_mouse(WM_LBUTTONUP,   80 + 220 + 30, 60 + 114 + 21 + 2 + 18);
    mach_leave();
    drain_msgs();
    hle_ui_paint_flush();
    ok("ComboBox dropdown click selected item 1 and closed",
       call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x0147u, 0, 0 }) == 1 &&
       call(VA_SendMessageA, 4, (uint32_t[]){ cb, 0x0157u, 0, 0 }) == 0);

    /* Trackbar Right key increments pos */
    call(VA_SendMessageA, 4, (uint32_t[]){ tb, WM_KEYDOWN, 0x27u /* VK_RIGHT */, 0 });
    ok("Trackbar VK_RIGHT incremented pos to 41", call(VA_SendMessageA, 4, (uint32_t[]){ tb, 0x0400u, 0, 0 }) == 41);

    /* Click dialog [X] close button -> SC_CLOSE -> WM_CLOSE -> destroys dialog & restores teal backdrop! */
    mach_enter();
    hle_input_mouse(WM_LBUTTONDOWN, 80 + 480 - 10, 60 - 10);
    mach_leave();
    drain_msgs();
    call(VA_DestroyWindow, 1, (uint32_t[]){ dlg });
    hle_ui_paint_flush();
    ok("closing dialog restored exact teal backdrop (zero ghosting)",
       (g_fb[150 * W + 200] & 0xFFFFFFu) == 0x00226688u &&
       (g_fb[45 * W + 150] & 0xFFFFFFu) == 0x00226688u);

    /* 4. Menu Bar non-overlap (dedicated top 20px band) + click + WM_INITMENUPOPUP + WM_COMMAND */
    {
        /* Verify client surface rows 0..19 are untouched (teal 0x00226688) and
         * hle_ui_present_frame returns W x (H + 20) with Win95 bar on top. */
        int top_intact = 1;
        for (int y = 0; y < 20 && top_intact; y++)
            for (int x = 0; x < W; x++)
                if ((g_fb[y * W + x] & 0xFFFFFFu) != 0x00226688u) { top_intact = 0; break; }
        ok("Menu Bar does NOT overwrite top 20px of client surface", top_intact);
        const uint8_t *ppx = NULL; int pw = 0, ph = 0, ppitch = 0, pbpp = 0; unsigned pseq = 0;
        int got = hle_ui_present_frame(&ppx, &pw, &ph, &ppitch, &pbpp, &pseq);
        const uint32_t *p32 = (const uint32_t *)ppx;
        ok("hle_ui_present_frame prepends 20px bar above client picture",
           got && pw == W && ph == H + 20 && ppx &&
           (p32[10 * W + (W - 10)] & 0xFFFFFFu) == 0x00C0C0C0u &&
           (p32[20 * W + 10] & 0xFFFFFFu) == 0x00226688u);
    }
    g_last_cmd = 0; g_initmenupopup_cnt = 0;
    mach_enter();
    hle_input_mouse(WM_LBUTTONDOWN, 20, -10);            /* "&Game" on dedicated top bar (sy in [-20, 0)) */
    hle_input_mouse(WM_LBUTTONUP,   20, -10);
    mach_leave();
    hle_ui_paint_flush();
    ok("clicking Menu Bar fired WM_INITMENUPOPUP", g_initmenupopup_cnt >= 1);
    mach_enter();
    hle_input_mouse(WM_MOUSEMOVE,   30, 10);             /* "&New Game\tF2" (client y=0..20, flush under bar) */
    hle_input_mouse(WM_LBUTTONDOWN, 30, 10);
    hle_input_mouse(WM_LBUTTONUP,   30, 10);
    mach_leave();
    drain_msgs();
    ok("clicking Menu Bar item posted WM_COMMAND 101", g_last_cmd == 101u);
    {
        int restored = 1;
        for (int y = 0; y < 20 && restored; y++)
            for (int x = 0; x < 200; x++)
                if ((g_fb[y * W + x] & 0xFFFFFFu) != 0x00226688u) { restored = 0; break; }
        ok("closing Menu Bar dropdown restored client top 20px cleanly", restored);
    }

    /* 5. TrackPopupMenu with TPM_RETURNCMD */
    hle_set_pump_hook(tpm_pump);
    g_tpm_tick = 0; g_tpm_x = 120; g_tpm_y = 112;
    uint32_t picked = call(VA_TrackPopupMenu, 7, (uint32_t[]){ hgame, TPM_RETURNCMD, 100, 100, 0, main_hwnd, 0 });
    hle_set_pump_hook(NULL);
    ok("TrackPopupMenu(TPM_RETURNCMD) returned item 101", picked == 101u);

    /* 6. COMCTL32 PropertySheetA (modeless 2-tab test: PSPCB_CREATE/RELEASE, tab click, PSM_*, OK apply, clean backdrop) */
    fill_bg(0x00113355u);
    hle_ui_paint_invalidate();
    hle_ui_paint_flush();
    uint32_t tmpl0 = make_dlg_tmpl(180, 100, "Game");
    uint32_t tmpl1 = make_dlg_tmpl(180, 100, "Graphics");
    uint32_t psp0 = hle_va(hle_alloc(40)), psp1 = hle_va(hle_alloc(40));
    MEM32(psp0) = 40; MEM32(psp0 + 4) = 1u | 0x80u /* PSP_DLGINDIRECT | PSP_USECALLBACK */;
    MEM32(psp0 + 12) = tmpl0; MEM32(psp0 + 24) = PS0PROC_VA; MEM32(psp0 + 32) = PSPCB_VA;
    MEM32(psp1) = 40; MEM32(psp1 + 4) = 1u /* PSP_DLGINDIRECT */; MEM32(psp1 + 12) = tmpl1; MEM32(psp1 + 24) = PS1PROC_VA;
    uint32_t hp0 = call(VA_CreatePropertySheetPageA, 1, (uint32_t[]){ psp0 });
    uint32_t hp1 = call(VA_CreatePropertySheetPageA, 1, (uint32_t[]){ psp1 });
    uint32_t parr = hle_va(hle_alloc(8));
    MEM32(parr) = hp0; MEM32(parr + 4) = hp1;
    uint32_t psh = hle_va(hle_alloc(40));
    MEM32(psh) = 40; MEM32(psh + 4) = 0x0400u /* PSH_MODELESS */;
    MEM32(psh + 8) = main_hwnd; MEM32(psh + 20) = hle_guest_strdup("Settings");
    MEM32(psh + 24) = 2; MEM32(psh + 28) = 0; MEM32(psh + 32) = parr;
    uint32_t sheet = call(VA_PropertySheetA, 1, (uint32_t[]){ psh });
    ok("PropertySheetA fired PSPCB_CREATE before WM_INITDIALOG", g_pspcb_create == 1 && g_pspcb_before_init == 1);
    ok("PropertySheetA created sheet & activated page 0", sheet != 0 && g_ps0_init == 1 && g_ps0_setact == 1);
    /* Out-of-band WM_PAINT before flush must NOT pollute saved backdrop */
    call(VA_SendMessageA, 4, (uint32_t[]){ sheet, 0x000Fu /* WM_PAINT */, 0, 0 });
    hle_ui_paint_flush();
    uint32_t cur0 = call(VA_SendMessageA, 4, (uint32_t[]){ sheet, 0x0476u /* PSM_GETCURRENTPAGEHWND */, 0, 0 });
    ok("PSM_GETCURRENTPAGEHWND returns valid page 0 HWND", cur0 != 0 && hle_is_window(cur0));
    call(VA_SendMessageA, 4, (uint32_t[]){ sheet, 0x0465u /* PSM_SETCURSEL */, 1, 0 });
    ok("PSM_SETCURSEL 1 sent PSN_KILLACTIVE(0) and PSN_SETACTIVE(1)",
       g_ps0_killact == 1 && g_ps1_init == 1 && g_ps1_setact == 1);
    /* Ctrl+Tab wraps page 1 -> page 0, and Ctrl+Shift+Tab wraps page 0 -> page 1 */
    {
        uint32_t kmsg = hle_va(hle_alloc(28));
        memset(hle_ptr(kmsg), 0, 28);
        MEM32(kmsg + 0) = sheet;
        MEM32(kmsg + 4) = WM_KEYDOWN;
        MEM32(kmsg + 8) = 0x09u; /* VK_TAB */
        hle_input_key_state(0x11u /* VK_CONTROL */, 1);
        hle_input_key_state(0x10u /* VK_SHIFT */, 0);
        uint32_t handled1 = call(VA_IsDialogMessageA, 2, (uint32_t[]){ sheet, kmsg });
        uint32_t p_after_ctab = call(VA_SendMessageA, 4, (uint32_t[]){ sheet, 0x0476u, 0, 0 });
        ok("PropertySheet Ctrl+Tab wrapped page 1 -> page 0 with PSN_KILLACTIVE/SETACTIVE",
           handled1 == 1 && p_after_ctab == cur0 && g_ps1_killact == 1 && g_ps0_setact == 2);
        hle_input_key_state(0x10u /* VK_SHIFT */, 1);
        uint32_t handled2 = call(VA_IsDialogMessageA, 2, (uint32_t[]){ sheet, kmsg });
        uint32_t p_after_cstab = call(VA_SendMessageA, 4, (uint32_t[]){ sheet, 0x0476u, 0, 0 });
        hle_input_key_state(0x10u /* VK_SHIFT */, 0);
        hle_input_key_state(0x11u /* VK_CONTROL */, 0);
        ok("PropertySheet Ctrl+Shift+Tab wrapped page 0 -> page 1 with PSN_KILLACTIVE/SETACTIVE",
           handled2 == 1 && p_after_cstab != cur0 && g_ps0_killact == 2 && g_ps1_setact == 2);
    }
    call(VA_SendMessageA, 4, (uint32_t[]){ sheet, 0x0468u /* PSM_CHANGED */, cur0, 0 });
    call(VA_SendMessageA, 4, (uint32_t[]){ sheet, WM_COMMAND, 1u /* IDOK */, 0 });
    ok("PropertySheet OK sent PSN_APPLY to both pages", g_ps0_apply == 1 && g_ps1_apply == 1);
    call(VA_DestroyWindow, 1, (uint32_t[]){ sheet });
    hle_ui_paint_flush();
    ok("PropertySheet destroy fired PSPCB_RELEASE", g_pspcb_release == 1);
    int orphan_px = 0;
    for (int y = 40; y < H - 10; y++)
        for (int x = 10; x < W - 10; x++)
            if ((g_fb[y * W + x] & 0xFFFFFFu) != 0x00113355u) orphan_px++;
    ok("closing PropertySheet left zero orphaned tab/frame pixels on backdrop", orphan_px == 0);

    /* 7. Regression tests for live shakeout Defects #1-#6 */
    /* Defect #1: WM_MDIACTIVATE forwarding + WM_MDISETMENU & WM_MDIREFRESHMENU */
    uint32_t mdi = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("MDICLIENT"), hle_guest_strdup(""),
        WS_CHILD | WS_VISIBLE, 0, 20, W, H - 20, main_hwnd, 0, 0, 0 });
    uint32_t mdi_c1 = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("hb_main"), hle_guest_strdup("Doc1"),
        WS_CHILD | WS_VISIBLE, 0, 0, 320, 240, mdi, 0, 0, 0 });
    uint32_t mdi_c2 = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("hb_main"), hle_guest_strdup("Doc2"),
        WS_CHILD | WS_VISIBLE, 0, 0, 320, 240, mdi, 0, 0, 0 });
    g_mdi_act_prev = 0xDEADBEEFu; g_mdi_act_cur = 0;
    call(VA_SendMessageA, 4, (uint32_t[]){ mdi, 0x0222u /* WM_MDIACTIVATE */, mdi_c2, 0 });
    ok("WM_MDIACTIVATE forwarded (prev=0, cur=child) and updated WM_MDIGETACTIVE",
       g_mdi_act_prev == 0 && g_mdi_act_cur == mdi_c2 &&
       call(VA_SendMessageA, 4, (uint32_t[]){ mdi, 0x0229u /* WM_MDIGETACTIVE */, 0, 0 }) == mdi_c2);
    call(VA_SendMessageA, 4, (uint32_t[]){ mdi, 0x0222u /* WM_MDIACTIVATE */, mdi_c1, 0 });
    ok("WM_MDIACTIVATE switched active child (prev=c2, cur=c1)",
       g_mdi_act_prev == mdi_c2 && g_mdi_act_cur == mdi_c1 &&
       call(VA_SendMessageA, 4, (uint32_t[]){ mdi, 0x0229u /* WM_MDIGETACTIVE */, 0, 0 }) == mdi_c1);
    uint32_t hbar2 = call(VA_CreateMenu, 0, NULL);
    call(VA_AppendMenuA, 4, (uint32_t[]){ hbar2, MF_POPUP, hgame, hle_guest_strdup("&Options") });
    uint32_t old_menu = call(VA_SendMessageA, 4, (uint32_t[]){ mdi, 0x0230u /* WM_MDISETMENU */, hbar2, 0 });
    ok("WM_MDISETMENU returned previous menu & switched frame menu",
       old_menu == hbar && call(VA_GetMenu, 1, (uint32_t[]){ main_hwnd }) == hbar2);
    ok("WM_MDIREFRESHMENU returns active frame menu",
       call(VA_SendMessageA, 4, (uint32_t[]){ mdi, 0x0234u /* WM_MDIREFRESHMENU */, 0, 0 }) == hbar2);
    call(VA_DestroyWindow, 1, (uint32_t[]){ mdi_c1 });
    call(VA_DestroyWindow, 1, (uint32_t[]){ mdi_c2 });
    call(VA_DestroyWindow, 1, (uint32_t[]){ mdi });

    /* Defect #2: Edit and ListBox do NOT return DLGC_WANTTAB (0x2), allowing Tab nav */
    uint32_t d2 = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("#32770"), hle_guest_strdup("TabTest"),
        WS_POPUP | WS_VISIBLE | WS_CAPTION, 100, 100, 260, 140, main_hwnd, 0, 0, 0 });
    uint32_t e2 = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Edit"), hle_guest_strdup("abc"),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 10, 10, 100, 22, d2, 701, 0, 0 });
    uint32_t l2 = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("ListBox"), hle_guest_strdup(""),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 10, 40, 100, 60, d2, 702, 0, 0 });
    uint32_t ec = call(VA_SendMessageA, 4, (uint32_t[]){ e2, 0x0087u /* WM_GETDLGCODE */, 0x09u, 0 });
    uint32_t lc = call(VA_SendMessageA, 4, (uint32_t[]){ l2, 0x0087u /* WM_GETDLGCODE */, 0x09u, 0 });
    ok("Edit & ListBox WM_GETDLGCODE omit DLGC_WANTTAB (0x2)", (ec & 2u) == 0 && (lc & 2u) == 0);

    /* Defect #4: Subclassed Static dispatches custom WM_PAINT and does NOT overdraw raw text */
    uint32_t st2 = call(VA_CreateWindowExA, 12, (uint32_t[]){
        0, hle_guest_strdup("Static"), hle_guest_strdup("&Difficulty#15,290,150,305"),
        WS_CHILD | WS_VISIBLE, 120, 10, 80, 18, d2, 703, 0, 0 });
    call(VA_SetWindowLongA, 3, (uint32_t[]){ st2, (uint32_t)-4 /* GWL_WNDPROC */, SUBSTAT_VA });
    g_substat_paints = 0;
    hle_ui_paint_invalidate();
    hle_ui_paint_flush();
    int black_leak = 0;
    for (int y = 100 + 10; y < 100 + 28; y++)
        for (int x = 100 + 120; x < 100 + 200; x++)
            if ((g_fb[y * W + x] & 0xFFFFFFu) == 0x00000000u) black_leak++;
    ok("Subclassed Static ran custom WM_PAINT without leaking raw text",
       g_substat_paints >= 1 && (g_fb[(100 + 18) * W + (100 + 150)] & 0xFFFFFFu) == 0x0000FFFFu && black_leak == 0);
    call(VA_DestroyWindow, 1, (uint32_t[]){ d2 });

    /* Defect #3: Stock objects are immortal against DeleteObject, and window DCs reject GO_BITMAP SelectObject */
    uint32_t wb = call(VA_GetStockObject, 1, (uint32_t[]){ 0 /* WHITE_BRUSH */ });
    call(VA_DeleteObject, 1, (uint32_t[]){ wb });
    uint32_t bmp8 = call(VA_CreateBitmap, 5, (uint32_t[]){ 16, 16, 1, 8, 0 });
    ok("DeleteObject(WHITE_BRUSH) did not free stock handle for reuse", bmp8 != wb);
    uint32_t wdc = hle_gdi_window_dc_for(40, 260, 140, 24);
    uint32_t custom_br = call(VA_CreateSolidBrush, 1, (uint32_t[]){ 0x00FFFFFFu });
    uint32_t prev_br = call(VA_SelectObject, 2, (uint32_t[]){ wdc, custom_br });
    call(VA_SelectObject, 2, (uint32_t[]){ wdc, prev_br });
    uint32_t bad_bmp_sel = call(VA_SelectObject, 2, (uint32_t[]){ wdc, bmp8 });
    ok("SelectObject(windowDC, hBitmap) rejected cleanly", bad_bmp_sel == 0);
    MEM32(rc) = 0; MEM32(rc + 4) = 0; MEM32(rc + 8) = 140; MEM32(rc + 12) = 24;
    call(VA_FillRect, 3, (uint32_t[]){ wdc, rc, custom_br });
    call(VA_SetTextColor, 2, (uint32_t[]){ wdc, 0x00FF0000u }); /* blue */
    call(VA_SetBkColor, 2, (uint32_t[]){ wdc, 0x00FFFFFFu });
    call(VA_DrawTextA, 5, (uint32_t[]){ wdc, hle_guest_strdup("Keyboard"), 8, rc, 0x34u });
    int blue_px = 0;
    for (int y = 260; y < 284; y++)
        for (int x = 40; x < 180; x++)
            if ((g_fb[y * W + x] & 0x0000FFu) > 0xA0u && (g_fb[y * W + x] & 0xFF0000u) < 0x400000u) blue_px++;
    ok("Owner-draw ComboBox blue text renders after stock brush restore", blue_px > 20);
    call(VA_DeleteObject, 1, (uint32_t[]){ custom_br });
    call(VA_DeleteObject, 1, (uint32_t[]){ bmp8 });
    hle_gdi_window_dc_release(wdc);

    /* Defect #5: Menu Bar hidden when main frame is hidden (and present_frame is full-bleed W x H) */
    call(VA_ShowWindow, 2, (uint32_t[]){ main_hwnd, 0 /* SW_HIDE */ });
    {
        const uint8_t *ppx = NULL; int pw = 0, ph = 0, ppitch = 0, pbpp = 0;
        hle_ui_present_frame(&ppx, &pw, &ph, &ppitch, &pbpp, NULL);
        ok("Menu Bar height is 0 and present_frame is W x H when main frame is hidden",
           hle_ui_paint_menu_bar_height() == 0 && pw == W && ph == H);
    }
    call(VA_ShowWindow, 2, (uint32_t[]){ main_hwnd, 5 /* SW_SHOW */ });
    ok("Menu Bar height is 20 when main frame is visible", hle_ui_paint_menu_bar_height() == 20);

    /* Dialog radio-button arrow keys (VK_UP/VK_LEFT/VK_DOWN/VK_RIGHT) scoped to WS_GROUP */
    {
        uint32_t rdlg = call(VA_CreateWindowExA, 12, (uint32_t[]){
            0, hle_guest_strdup("#32770"), hle_guest_strdup("RadioTest"),
            WS_POPUP | WS_VISIBLE | WS_CAPTION, 100, 100, 260, 160, main_hwnd, 0, 0, 0 });
        call(VA_SetWindowLongA, 3, (uint32_t[]){ rdlg, 4u /* DWL_DLGPROC */, DLGPROC_VA });
        uint32_t r1 = call(VA_CreateWindowExA, 12, (uint32_t[]){
            0, hle_guest_strdup("Button"), hle_guest_strdup("CD"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | 0x00020000u /* WS_GROUP */ | 9u /* BS_AUTORADIOBUTTON */,
            10, 10, 100, 18, rdlg, 801, 0, 0 });
        uint32_t r2 = call(VA_CreateWindowExA, 12, (uint32_t[]){
            0, hle_guest_strdup("Button"), hle_guest_strdup("Synth"),
            WS_CHILD | WS_VISIBLE | 9u,
            10, 32, 100, 18, rdlg, 802, 0, 0 });
        uint32_t r3 = call(VA_CreateWindowExA, 12, (uint32_t[]){
            0, hle_guest_strdup("Button"), hle_guest_strdup("Off"),
            WS_CHILD | WS_VISIBLE | 9u,
            10, 54, 100, 18, rdlg, 803, 0, 0 });
        /* Second independent WS_GROUP radio pair */
        uint32_t g2a = call(VA_CreateWindowExA, 12, (uint32_t[]){
            0, hle_guest_strdup("Button"), hle_guest_strdup("Host"),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | 0x00020000u /* WS_GROUP */ | 9u,
            130, 10, 100, 18, rdlg, 811, 0, 0 });
        uint32_t g2b = call(VA_CreateWindowExA, 12, (uint32_t[]){
            0, hle_guest_strdup("Button"), hle_guest_strdup("Join"),
            WS_CHILD | WS_VISIBLE | 9u,
            130, 32, 100, 18, rdlg, 812, 0, 0 });
        call(VA_SendMessageA, 4, (uint32_t[]){ r1, 0xF1u, 1, 0 });
        call(VA_SendMessageA, 4, (uint32_t[]){ g2a, 0xF1u, 1, 0 });
        call(VA_SetFocus, 1, (uint32_t[]){ r1 });
        uint32_t kmsg = hle_va(hle_alloc(28));
        memset(hle_ptr(kmsg), 0, 28);
        MEM32(kmsg + 0) = r1; MEM32(kmsg + 4) = WM_KEYDOWN; MEM32(kmsg + 8) = 0x28u; /* VK_DOWN */
        g_dlg_last_btn_cmd = 0;
        call(VA_IsDialogMessageA, 2, (uint32_t[]){ rdlg, kmsg });
        ok("Radio VK_DOWN moved focus/check r1->r2, fired BN_CLICKED, kept group2 intact",
           call(VA_GetFocus, 0, NULL) == r2 &&
           call(VA_SendMessageA, 4, (uint32_t[]){ r1, 0xF0u, 0, 0 }) == 0 &&
           call(VA_SendMessageA, 4, (uint32_t[]){ r2, 0xF0u, 0, 0 }) == 1 &&
           call(VA_SendMessageA, 4, (uint32_t[]){ g2a, 0xF0u, 0, 0 }) == 1 &&
           g_dlg_last_btn_cmd == 802u);
        /* VK_RIGHT r2 -> r3, then VK_DOWN wraps r3 -> r1 */
        MEM32(kmsg + 0) = r2; MEM32(kmsg + 8) = 0x27u; /* VK_RIGHT */
        call(VA_IsDialogMessageA, 2, (uint32_t[]){ rdlg, kmsg });
        ok("Radio VK_RIGHT moved focus/check r2->r3",
           call(VA_GetFocus, 0, NULL) == r3 && call(VA_SendMessageA, 4, (uint32_t[]){ r3, 0xF0u, 0, 0 }) == 1 &&
           g_dlg_last_btn_cmd == 803u);
        MEM32(kmsg + 0) = r3; MEM32(kmsg + 8) = 0x28u; /* VK_DOWN wraps to r1 */
        call(VA_IsDialogMessageA, 2, (uint32_t[]){ rdlg, kmsg });
        ok("Radio VK_DOWN wrapped r3->r1 within WS_GROUP",
           call(VA_GetFocus, 0, NULL) == r1 && call(VA_SendMessageA, 4, (uint32_t[]){ r1, 0xF0u, 0, 0 }) == 1 &&
           call(VA_SendMessageA, 4, (uint32_t[]){ r3, 0xF0u, 0, 0 }) == 0 && g_dlg_last_btn_cmd == 801u);
        /* VK_UP wraps r1 -> r3, then VK_LEFT r3 -> r2 */
        MEM32(kmsg + 0) = r1; MEM32(kmsg + 8) = 0x26u; /* VK_UP wraps to r3 */
        call(VA_IsDialogMessageA, 2, (uint32_t[]){ rdlg, kmsg });
        ok("Radio VK_UP wrapped r1->r3 within WS_GROUP",
           call(VA_GetFocus, 0, NULL) == r3 && call(VA_SendMessageA, 4, (uint32_t[]){ r3, 0xF0u, 0, 0 }) == 1);
        MEM32(kmsg + 0) = r3; MEM32(kmsg + 8) = 0x25u; /* VK_LEFT -> r2 */
        call(VA_IsDialogMessageA, 2, (uint32_t[]){ rdlg, kmsg });
        ok("Radio VK_LEFT moved r3->r2 and left group2 untouched",
           call(VA_GetFocus, 0, NULL) == r2 && call(VA_SendMessageA, 4, (uint32_t[]){ r2, 0xF0u, 0, 0 }) == 1 &&
           call(VA_SendMessageA, 4, (uint32_t[]){ g2a, 0xF0u, 0, 0 }) == 1 &&
           call(VA_SendMessageA, 4, (uint32_t[]){ g2b, 0xF0u, 0, 0 }) == 0);
        call(VA_DestroyWindow, 1, (uint32_t[]){ rdlg });
    }

    /* Defect #6: '\\t' expands to spaces (no tofu box pixels in trailing tab area) */
    uint32_t tdc = hle_gdi_window_dc_for(40, 300, 180, 22);
    uint32_t wbr = call(VA_CreateSolidBrush, 1, (uint32_t[]){ 0x00FFFFFFu });
    MEM32(rc) = 0; MEM32(rc + 4) = 0; MEM32(rc + 8) = 180; MEM32(rc + 12) = 22;
    call(VA_FillRect, 3, (uint32_t[]){ tdc, rc, wbr });
    call(VA_SetTextColor, 2, (uint32_t[]){ tdc, 0x00000000u });
    call(VA_SetBkColor, 2, (uint32_t[]){ tdc, 0x00FFFFFFu });
    call(VA_DrawTextA, 5, (uint32_t[]){ tdc, hle_guest_strdup("\t\t"), 2, rc, 0x0824u /* SINGLELINE|VCENTER|NOPREFIX */ });
    int tofu_px = 0;
    for (int y = 300; y < 322; y++)
        for (int x = 40; x < 220; x++)
            if ((g_fb[y * W + x] & 0xFFFFFFu) != 0x00FFFFFFu) tofu_px++;
    ok("Tab characters expand to spaces with zero tofu-box pixels", tofu_px == 0);
    call(VA_DeleteObject, 1, (uint32_t[]){ wbr });
    hle_gdi_window_dc_release(tdc);

    /* Regression: FindResourceA on synthetic system DLL (e.g. MFC _AfxGetPropSheetFont -> COMCTL32) must not SIGSEGV */
    uint32_t VA_LoadLibraryA  = hle_resolve("LoadLibraryA");
    uint32_t VA_FindResourceA = hle_resolve("FindResourceA");
    uint32_t hcomctl = call(VA_LoadLibraryA, 1, (uint32_t[]){ hle_guest_strdup("comctl32.dll") });
    uint32_t hr_sys  = call(VA_FindResourceA, 3, (uint32_t[]){ hcomctl, 1006u, 5u /* RT_DIALOG */ });
    ok("FindResourceA on synthetic comctl32.dll returns 0 without crashing", hcomctl != 0 && hr_sys == 0);

    if (fails == 0) printf("ui_paint_selftest: all checks passed\n");
    return fails != 0;
}
