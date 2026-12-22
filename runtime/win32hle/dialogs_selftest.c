/*
 * dialogs_selftest.c - the windows a host draws (ui_paint.c) behave as
 * Windows' do towards the program behind them: message boxes, Enter and
 * Escape in a dialog, a modeless property sheet's end (MFC's modal one waits
 * for it), the menu bar's lists, drawing beneath a dialog, the modifier keys
 * of a message, window properties. All of it is what Hellbender's Settings,
 * lobby, file dialogs and menus ask for.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"
#include "ui_internal.h"

#define ENTRY_VA    0x00401000u
#define MAINPROC_VA 0x00401100u
#define DLGPROC_VA  0x00401200u
#define PAGEPROC_VA 0x00401300u
#define PAGEWND_VA  0x00401400u
#define TIMER_VA    0x00401500u

#define WS_CHILD    0x40000000u
#define WS_VISIBLE  0x10000000u
#define WS_POPUP    0x80000000u
#define WS_CAPTION  0x00C00000u
#define WS_DISABLED 0x08000000u
#define WS_TABSTOP  0x00010000u
#define WM_KEYDOWN  0x0100u
#define WM_CHAR     0x0102u
#define WM_COMMAND  0x0111u
#define WM_NOTIFY   0x004Eu
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define VK_TAB     0x09u
#define VK_RETURN  0x0Du
#define VK_SHIFT   0x10u
#define VK_CONTROL 0x11u
#define VK_ESCAPE  0x1Bu
#define PSN_APPLY     ((uint32_t)-202)
#define PSN_WIZFINISH ((uint32_t)-208)
#define PSM_PRESSBUTTON        0x0471u
#define PSM_GETCURRENTPAGEHWND 0x0476u
#define FACE 0xC0C0C0u

#define W 640
#define H 480
static uint32_t g_fb[W * H];
static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL: %s\n", what); fails++; } }

#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

static uint32_t g_args[12], g_nargs, g_fn, g_ret;
static uint32_t VA_DefWindowProcA;
static uint32_t g_cmd, g_cmd_from, g_ncmd;               /* the last WM_COMMAND a window or dialog of ours had */
static uint32_t g_page_says, g_finish, g_apply;          /* the page's answer, and how often it was asked */
static int g_timer_ran;

/* One stdcall into a shim with g_args, as the lifted code makes it. */
static void guest_call(void) {
    GUEST_PROLOGUE(ENTRY_VA);
    for (int i = (int)g_nargs - 1; i >= 0; i--) PUSH32(esp, g_args[i]);
    RECOMP_ICALL(g_fn);
    g_ret = eax;
}
static void main_wndproc(void) {
    GUEST_PROLOGUE(MAINPROC_VA);
    uint32_t hwnd = MEM32(esp + 4), msg = MEM32(esp + 8), wp = MEM32(esp + 12), lp = MEM32(esp + 16);
    if (msg == WM_COMMAND) g_cmd = wp & 0xFFFFu, g_cmd_from = lp, g_ncmd++;
    PUSH32(esp, lp); PUSH32(esp, wp); PUSH32(esp, msg); PUSH32(esp, hwnd);
    RECOMP_ICALL(VA_DefWindowProcA);
    esp += 4 + 16;
}
static void dlg_proc(void) {
    GUEST_PROLOGUE(DLGPROC_VA);
    uint32_t msg = MEM32(esp + 8), wp = MEM32(esp + 12), lp = MEM32(esp + 16);
    eax = msg == WM_COMMAND;
    if (eax) g_cmd = wp, g_cmd_from = lp, g_ncmd++;
    esp += 4 + 16;
}
static void page_proc(void) {                            /* a page's dialog procedure: has nothing to say */
    GUEST_PROLOGUE(PAGEPROC_VA);
    eax = 0;
    esp += 4 + 16;
}
static void page_wndproc(void) {                         /* and MFC's over it: its return value is the answer */
    GUEST_PROLOGUE(PAGEWND_VA);
    uint32_t msg = MEM32(esp + 8), lp = MEM32(esp + 16);
    eax = 0;
    if (msg == WM_NOTIFY && MEM32(lp + 8) == PSN_WIZFINISH) g_finish++, eax = g_page_says;
    if (msg == WM_NOTIFY && MEM32(lp + 8) == PSN_APPLY) g_apply++, eax = g_page_says;
    esp += 4 + 16;
}
static void timer_proc(void) {
    GUEST_PROLOGUE(TIMER_VA);
    g_timer_ran++;
    esp += 4 + 16;
}
const recomp_dispatch_entry_t recomp_dispatch_table[] = {
    { ENTRY_VA, guest_call }, { MAINPROC_VA, main_wndproc }, { DLGPROC_VA, dlg_proc },
    { PAGEPROC_VA, page_proc }, { PAGEWND_VA, page_wndproc }, { TIMER_VA, timer_proc },
};
const uint32_t recomp_dispatch_count = 6;

static uint32_t call(const char *name, int n, const uint32_t *a) {
    for (int i = 0; i < n; i++) g_args[i] = a[i];
    g_fn = hle_resolve(name), g_nargs = (uint32_t)n;
    if (!g_fn) { printf("FAIL: no %s\n", name); fails++; return 0; }
    mach_enter();
    guest_call();
    mach_leave();
    return g_ret;
}
#define CALL(name, ...) call(name, (int)(sizeof((uint32_t[]){ __VA_ARGS__ }) / 4), (uint32_t[]){ __VA_ARGS__ })
static uint32_t str(const char *s) { return hle_guest_strdup(s); }

/* The host's input, a step at a time: called whenever the guest looks for messages. */
static void (*g_script)(int step);
static int g_step;
static void pump(void) { if (g_script) g_script(++g_step); }
static void run(void (*script)(int)) { g_script = script, g_step = 0; }
static void tap(uint32_t vk) { hle_input_key(1, vk, 0); hle_input_key(0, vk, 0); }

static int is(int x, int y, uint32_t rgb) { return (g_fb[y * W + x] & 0xFFFFFFu) == rgb; }
static int g_seen;                                       /* the box was on the screen, its owner disabled, its menu bar shut */
static uint32_t g_main;
static void look(void) {
    int navy = 0;
    for (int i = 0; i < W * H; i++) navy += (g_fb[i] & 0xFFFFFFu) == 0x000080u;
    hle_input_mouse(WM_LBUTTONDOWN, 20, -10);            /* the menu bar lies above the picture */
    hle_input_mouse(WM_LBUTTONUP, 20, -10);
    g_seen = navy > 200 && is(W / 2, H / 2 - 12, FACE) && (hle_window_style(g_main) & WS_DISABLED) && !hle_ui_paint_menu_owner();
}
static void s_enter(int n)  { if (n == 3) look(); if (n == 4) tap(VK_RETURN); }
static void s_escape(int n) { if (n == 4) tap(VK_ESCAPE); }
static void s_tab(int n)    { if (n == 4) tap(VK_ESCAPE); if (n == 6) tap(VK_TAB); if (n == 8) tap(VK_RETURN); }
static uint32_t box(void (*script)(int), uint32_t type) {
    run(script);
    uint32_t r = CALL("MessageBoxA", g_main, str("Restore these settings?"), str("Hellbender"), type);
    run(NULL);
    return r;
}

static uint32_t window(const char *cls, uint32_t style, uint32_t parent, uint32_t id, int x, int y, int w, int h) {
    return CALL("CreateWindowExA", 0, str(cls), str("x"), style, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h, parent, id, 0, 0);
}
static uint32_t dialog(void) {
    uint32_t d = window("#32770", WS_POPUP | WS_CAPTION | WS_VISIBLE, g_main, 0, 200, 150, 240, 160);
    CALL("SetWindowLongA", d, 4 /* DWL_DLGPROC */, DLGPROC_VA);
    return d;
}
/* IsDialogMessage with a key: 1 when the dialog had a WM_COMMAND from it. */
static int key_in(uint32_t dlg, uint32_t vk) {
    uint32_t m = hle_va(hle_alloc(28));
    MEM32(m) = dlg, MEM32(m + 4) = WM_KEYDOWN, MEM32(m + 8) = vk;
    g_ncmd = 0, g_cmd = g_cmd_from = 0xDEADu;
    CALL("IsDialogMessageA", dlg, m);
    return (int)g_ncmd;
}

static uint32_t sheet(void) {                            /* a modeless sheet with one page, MFC's way */
    uint8_t *b = (uint8_t *)hle_alloc(64);
    uint32_t style = WS_CHILD | WS_VISIBLE;
    uint16_t cx = 180, cy = 100;
    memcpy(b, &style, 4), memcpy(b + 14, &cx, 2), memcpy(b + 16, &cy, 2);
    uint32_t psp = hle_va(hle_alloc(40)), psh = hle_va(hle_alloc(40)), arr = hle_va(hle_alloc(4));
    MEM32(psp) = 40, MEM32(psp + 4) = 1u /* PSP_DLGINDIRECT */, MEM32(psp + 12) = hle_va(b), MEM32(psp + 24) = PAGEPROC_VA;
    MEM32(arr) = CALL("CreatePropertySheetPageA", psp);
    MEM32(psh) = 40, MEM32(psh + 4) = 0x400u /* PSH_MODELESS */, MEM32(psh + 8) = g_main;
    MEM32(psh + 20) = str("Settings"), MEM32(psh + 24) = 1, MEM32(psh + 32) = arr;
    uint32_t s = CALL("PropertySheetA", psh);
    CALL("SetWindowLongA", CALL("SendMessageA", s, PSM_GETCURRENTPAGEHWND, 0, 0), (uint32_t)-4 /* GWL_WNDPROC */, PAGEWND_VA);
    g_finish = g_apply = 0;
    return s;
}
static int open_(uint32_t s) { return CALL("SendMessageA", s, PSM_GETCURRENTPAGEHWND, 0, 0) != 0; }

static void s_menu(int n) {
    if (n == 1) hle_input_mouse(WM_LBUTTONDOWN, 20, -10), hle_input_mouse(WM_LBUTTONUP, 20, -10);
    if (n == 40) tap(VK_ESCAPE);
}
static uint32_t read_message(uint32_t m, uint32_t want) {   /* messages, until one of these */
    for (int i = 0; i < 64 && CALL("PeekMessageA", m, 0, 0, 0, 1); i++) {
        if (MEM32(m + 4) == want) return 1;
        CALL("DispatchMessageA", m);
    }
    return 0;
}

void recomp_host_init(void);
int main(void) {
    recomp_host_init();
    hle_comctl32_ps_register();
    hle_gdi_window_surface((uint8_t *)g_fb, W, H, W * 4, 32);
    hle_set_screen_size(W, H);
    VA_DefWindowProcA = hle_resolve("DefWindowProcA");
    uint32_t wc = hle_va(hle_alloc(40));
    MEM32(wc + 4) = MAINPROC_VA, MEM32(wc + 36) = str("Game");
    CALL("RegisterClassA", wc);
    g_main = window("Game", WS_VISIBLE, 0, 0, 0, 0, W, H);
    uint32_t bar = call("CreateMenu", 0, NULL), list = call("CreatePopupMenu", 0, NULL);
    CALL("AppendMenuA", list, 0, 77, str("E&xit"));
    CALL("AppendMenuA", bar, 0x10 /* MF_POPUP */, list, str("&Game"));
    CALL("SetMenu", g_main, bar);

    /* window properties, by name in any case, gone with their window */
    ok("SetProp, GetProp, RemoveProp", CALL("SetPropA", g_main, str("Old Proc"), 7) && CALL("GetPropA", g_main, str("OLD PROC")) == 7 &&
       CALL("RemovePropA", g_main, str("old proc")) == 7 && CALL("GetPropA", g_main, str("Old Proc")) == 0);
    uint32_t a = window("Game", WS_POPUP, 0, 0, 0, 0, 50, 50);
    CALL("SetPropA", a, str("Old Proc"), 9);
    CALL("DestroyWindow", a);
    uint32_t b = window("Game", WS_POPUP, 0, 0, 0, 0, 50, 50);
    ok("a window's properties go with it", a == b && CALL("GetPropA", b, str("Old Proc")) == 0);

    /* a new top-level window is on top of the others, a new child under its siblings */
    uint32_t c = window("Game", WS_POPUP, 0, 0, 0, 0, 50, 50), k1 = window("Static", WS_CHILD, c, 1, 0, 0, 9, 9), k2 = window("Static", WS_CHILD, c, 2, 0, 0, 9, 9);
    ok("a new top-level window is on top", CALL("GetWindow", b, 3 /* GW_HWNDPREV */) == c);
    ok("a new child is under its siblings", CALL("GetWindow", c, 5 /* GW_CHILD */) == k1 && CALL("GetWindow", k1, 2 /* GW_HWNDNEXT */) == k2);
    ok("IsChild", CALL("IsChild", c, k1) == 1 && CALL("IsChild", k1, c) == 0 && CALL("IsChild", b, k1) == 0);
    CALL("DestroyWindow", c);
    CALL("DestroyWindow", b);

    /* a message box nobody would see is printed and has its first button */
    ok("no box without a host that draws", box(NULL, 4 /* MB_YESNO */) == 6 && box(NULL, 1 /* MB_OKCANCEL */) == 1);
    hle_ui_paint_enable(1);
    hle_set_pump_hook(pump);
    ok("Enter is the default button", box(s_enter, 1) == 1);
    ok("the box is drawn, over a disabled window with its menu bar", g_seen);
    ok("which MB_DEFBUTTON2 moves", box(s_enter, 0x101) == 2);
    ok("Escape is Cancel", box(s_escape, 1) == 2 && box(s_escape, 3 /* MB_YESNOCANCEL */) == 2);
    ok("Escape closes a box that says only OK", box(s_escape, 0) == 1);
    ok("Escape does nothing in one with neither, Tab goes to No", box(s_tab, 4) == 7);
    ok("the window behind is enabled again", !(hle_window_style(g_main) & WS_DISABLED));

    /* Enter and Escape */
    uint32_t d = dialog(), edit = window("Edit", WS_CHILD | WS_VISIBLE | WS_TABSTOP, d, 10, 8, 8, 90, 20);
    CALL("SetFocus", edit);
    ok("Enter without a button is IDOK from no window", key_in(d, VK_RETURN) == 1 && g_cmd == 1 && g_cmd_from == 0);
    uint32_t next = window("Button", WS_CHILD | WS_VISIBLE | 1u /* BS_DEFPUSHBUTTON */, d, 6313, 8, 40, 60, 20);
    ok("Enter is the default button, whatever its id", key_in(d, VK_RETURN) == 1 && g_cmd == 6313 && g_cmd_from == next);
    CALL("EnableWindow", next, 0);
    ok("a greyed out default button is not pressed, nor another for it", key_in(d, VK_RETURN) == 0);
    ok("Escape without a button is IDCANCEL from no window", key_in(d, VK_ESCAPE) == 1 && g_cmd == 2 && g_cmd_from == 0);
    uint32_t cancel = window("Button", WS_CHILD | WS_VISIBLE, d, 2, 80, 40, 60, 20);
    ok("Escape is the Cancel button", key_in(d, VK_ESCAPE) == 1 && g_cmd == 2 && g_cmd_from == cancel);
    CALL("EnableWindow", cancel, 0);
    ok("but not a greyed out one", key_in(d, VK_ESCAPE) == 0);

    /* the game's window draws while the dialog lies over it */
    hle_ui_paint_flush();
    ok("the dialog is drawn", is(320, 280, FACE));
    uint32_t dc = CALL("GetDC", g_main), rc = hle_va(hle_alloc(16)), red = CALL("CreateSolidBrush", 0x000000FFu);
    MEM32(rc + 8) = W, MEM32(rc + 12) = H;
    CALL("FillRect", dc, rc, red);
    hle_ui_paint_flush();
    ok("what the window beneath draws shows beside the dialog, and not over it", is(20, 20, 0xFF0000u) && is(320, 280, FACE));
    CALL("DestroyWindow", d);
    hle_ui_paint_flush();
    ok("and where the dialog was, once it is gone", is(320, 280, 0xFF0000u));
    CALL("ReleaseDC", g_main, dc);

    /* a property sheet: finished when Windows says so, by PSM_GETCURRENTPAGEHWND */
    uint32_t s = sheet();
    ok("a modeless sheet is open", open_(s));
    CALL("SendMessageA", s, WM_COMMAND, 2 /* IDCANCEL */, 0);
    ok("Cancel ends it", !open_(s));
    CALL("DestroyWindow", s);
    s = sheet(), g_page_says = 1;
    CALL("SendMessageA", s, PSM_PRESSBUTTON, 2 /* PSBTN_FINISH */, 0);
    CALL("SendMessageA", s, WM_COMMAND, 1 /* IDOK */, 0);
    ok("a page's window procedure keeps it open", open_(s) && g_finish == 1 && g_apply == 1);
    g_page_says = 0;
    CALL("SendMessageA", s, PSM_PRESSBUTTON, 2, 0);
    ok("Finish ends it", !open_(s) && g_finish == 2);
    CALL("DestroyWindow", s);
    s = sheet();
    CALL("SendMessageA", s, WM_COMMAND, 1, 0);
    ok("OK ends it", !open_(s) && g_apply == 1);
    CALL("DestroyWindow", s);

    /* an open list of the menu bar holds the program, its timers run on */
    uint32_t m = hle_va(hle_alloc(28));
    hle_ui_paint_flush();
    CALL("ValidateRect", g_main, 0);
    while (CALL("PeekMessageA", m, 0, 0, 0, 1)) CALL("DispatchMessageA", m);
    CALL("SetTimer", g_main, 5, 1, TIMER_VA);
    run(s_menu);
    CALL("PeekMessageA", m, 0, 0, 0, 0);
    ok("PeekMessage comes back when the list is closed", g_step >= 40 && !hle_ui_paint_menu_owner());
    ok("a timer's procedure ran meanwhile", g_timer_ran > 0);
    run(NULL);
    CALL("KillTimer", g_main, 5);

    /* the modifiers as they were when the key went down */
    uint32_t acc = hle_va(hle_alloc(16));
    MEM16(acc) = 0x8B /* FVIRTKEY | FNOINVERT | FCONTROL, the last */, MEM16(acc + 2) = 'S', MEM16(acc + 4) = 4711;
    CALL("SetFocus", g_main);
    CALL("ValidateRect", g_main, 0);
    while (CALL("PeekMessageA", m, 0, 0, 0, 1)) { }
    hle_input_key(1, VK_CONTROL, 0); tap('S'); hle_input_key(0, VK_CONTROL, 0);   /* all of it before the program looks */
    read_message(m, WM_KEYDOWN);
    ok("Ctrl itself is no shortcut", CALL("TranslateAcceleratorA", g_main, acc, m) == 0);
    read_message(m, WM_KEYDOWN), g_cmd = 0;
    ok("a quick Ctrl+S is one", MEM32(m + 8) == 'S' && CALL("TranslateAcceleratorA", g_main, acc, m) == 1 && g_cmd == 4711);
    hle_input_key(1, VK_SHIFT, 0); tap('A'); hle_input_key(0, VK_SHIFT, 0);
    read_message(m, WM_KEYDOWN), read_message(m, WM_KEYDOWN);
    CALL("TranslateMessage", m);
    ok("a quick Shift+A types A", read_message(m, WM_CHAR) && MEM32(m + 8) == 'A');

    /* small answers MFC's file dialogs ask for */
    uint32_t t = hle_va(hle_alloc(64));
    ok("GetFileTitle", CALL("GetFileTitleA", str("C:\\data\\saved.hel"), t, 64) == 0 && !strncmp((char *)hle_ptr(t), "saved", 5));
    ok("GetFileSecurity: not on this Windows", CALL("GetFileSecurityA", str("C:\\x"), 4, 0, 0, t) == 0 && call("GetLastError", 0, NULL) == 120);
    hle_module_register_synth("joy.cpl");
    ok("a module of the host's may be no .dll", CALL("LoadLibraryA", str("joy.cpl")) != 0 && CALL("LoadLibraryA", str("nojoy.cpl")) == 0);

    if (fails == 0) printf("dialogs_selftest: all checks passed\n");
    return fails != 0;
}
