/*
 * mfcexit_selftest.c - what an MFC app's way out needs. CFrameWnd::OnClose
 * hides the app first (CWinApp::HideApplication: ShowWindow, then
 * ShowOwnedPopups(FALSE)), then closes each document: CDocument::
 * OnCloseDocument takes down each view's frame with CMDIChildWnd::
 * DestroyWindow, which sends WM_MDIDESTROY to the MDI client, and it sends it
 * again for as long as the view is there. Hellbender, quit by its close box
 * or Game > Exit, aborted on the first and then spun on the second.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"

#define ENTRY_VA 0x00401000u
#define WS_CHILD 0x40000000u
#define WS_POPUP 0x80000000u
#define WS_VISIBLE 0x10000000u
#define WM_MDICREATE 0x0220u
#define WM_MDIDESTROY 0x0221u
#define WM_MDIGETACTIVE 0x0229u

static int fails;
static void ok(const char *w, int c) { if (!c) { printf("FAIL %s\n", w); fails++; } }

#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

static uint32_t VA_CreateWindowExA, VA_ShowWindow, VA_ShowOwnedPopups, VA_IsWindowVisible, VA_IsWindow, VA_SendMessageA;
static uint32_t g_args[12], g_nargs, g_fn, g_ret;

/* One stdcall into a shim with g_args, as the lifted code makes it. */
static void guest_call(void) {
    GUEST_PROLOGUE(ENTRY_VA);
    for (int i = (int)g_nargs - 1; i >= 0; i--) PUSH32(esp, g_args[i]);
    RECOMP_ICALL(g_fn);
    g_ret = eax;
}
const recomp_dispatch_entry_t recomp_dispatch_table[] = { { ENTRY_VA, guest_call } };
const uint32_t recomp_dispatch_count = 1;

static uint32_t call(uint32_t fn, int n, const uint32_t *a) {
    for (int i = 0; i < n; i++) g_args[i] = a[i];
    g_fn = fn, g_nargs = (uint32_t)n;
    mach_enter();
    guest_call();
    mach_leave();
    return g_ret;
}
static uint32_t guest_str(const char *s) {
    char *p = hle_alloc((uint32_t)strlen(s) + 1);
    strcpy(p, s);
    return hle_va(p);
}
static uint32_t create(uint32_t cls, uint32_t style, uint32_t parent, uint32_t id) {
    return call(VA_CreateWindowExA, 12, (uint32_t[]){ 0, cls, 0, style, 0, 0, 100, 100, parent, id, 0, 0 });
}
static int shown(uint32_t h) { return (int)call(VA_IsWindowVisible, 1, (uint32_t[]){ h }); }
static uint32_t send(uint32_t h, uint32_t m, uint32_t w, uint32_t l) {
    return call(VA_SendMessageA, 4, (uint32_t[]){ h, m, w, l });
}

int main(void) {
    win32hle_register(win32hle_user32);
    VA_CreateWindowExA = hle_resolve("CreateWindowExA");
    VA_ShowWindow = hle_resolve("ShowWindow");
    VA_ShowOwnedPopups = hle_resolve("ShowOwnedPopups");
    VA_IsWindowVisible = hle_resolve("IsWindowVisible");
    VA_IsWindow = hle_resolve("IsWindow");
    VA_SendMessageA = hle_resolve("SendMessageA");
    ok("the shims resolve", VA_CreateWindowExA && VA_ShowWindow && VA_ShowOwnedPopups && VA_IsWindowVisible &&
                            VA_IsWindow && VA_SendMessageA);
    uint32_t stat = guest_str("Static"), mdi = guest_str("MDICLIENT");

    /* ShowOwnedPopups: what the owner owns goes, and only that comes back. */
    uint32_t owner = create(stat, WS_VISIBLE, 0, 0);
    uint32_t pop = create(stat, WS_POPUP | WS_VISIBLE, owner, 0);
    uint32_t hidden = create(stat, WS_POPUP | WS_VISIBLE, owner, 0);
    uint32_t other = create(stat, WS_POPUP | WS_VISIBLE, 0, 0);
    ok("windows created", owner && pop && hidden && other);
    call(VA_ShowWindow, 2, (uint32_t[]){ hidden, 0 /* SW_HIDE */ });
    ok("ShowOwnedPopups(FALSE) answers TRUE", call(VA_ShowOwnedPopups, 2, (uint32_t[]){ owner, 0 }) == 1);
    ok("an owned popup is hidden", !shown(pop));
    ok("the owner and a window it does not own are not", shown(owner) && shown(other));
    ok("ShowOwnedPopups(TRUE) answers TRUE", call(VA_ShowOwnedPopups, 2, (uint32_t[]){ owner, 1 }) == 1);
    ok("the popup it hid is back", shown(pop));
    ok("one hidden by ShowWindow stays hidden", !shown(hidden));
    ok("no window, no answer", call(VA_ShowOwnedPopups, 2, (uint32_t[]){ 0x0BADF00Du, 0 }) == 0);

    /* WM_MDIDESTROY: the MDI client destroys the child it names, and only one of its own. */
    uint32_t frame = create(stat, WS_VISIBLE, 0, 0);
    uint32_t client = create(mdi, WS_CHILD | WS_VISIBLE, frame, 1);
    uint32_t sibling = create(stat, WS_CHILD | WS_VISIBLE, frame, 2);
    uint32_t *cs = hle_alloc(36);                        /* MDICREATESTRUCTA */
    memset(cs, 0, 36);
    cs[0] = stat, cs[1] = guest_str(""), cs[5] = 200, cs[6] = 150;   /* class, title; cx, cy */
    uint32_t child = send(client, WM_MDICREATE, 0, hle_va(cs));
    ok("an MDI child", client && sibling && child && send(client, WM_MDIGETACTIVE, 0, 0) == child);
    ok("WM_MDIDESTROY answers 0", send(client, WM_MDIDESTROY, child, 0) == 0);
    ok("the child is gone", !call(VA_IsWindow, 1, (uint32_t[]){ child }));
    ok("and no child is active", send(client, WM_MDIGETACTIVE, 0, 0) == 0);
    send(client, WM_MDIDESTROY, sibling, 0);
    ok("a window that is not its child stays", call(VA_IsWindow, 1, (uint32_t[]){ sibling }));

    if (fails == 0) printf("mfcexit_selftest: all checks passed\n");
    return fails != 0;
}
