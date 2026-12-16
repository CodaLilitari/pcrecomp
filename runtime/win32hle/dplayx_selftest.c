/*
 * dplayx_selftest.c - the local DirectPlay session and the served file
 * version, from a synthetic lifted guest: create by ordinal, QueryInterface
 * to the version-4 layout, caps and a player, no sessions; then read
 * dplayx.dll's file version the way a title's startup check does, and
 * kernel32.dll's; then the lobby: not lobbied, and a method that must pop
 * exactly its own arguments.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"

#define ENTRY_VA 0x00401000u

static int fails;
static void ok(const char *w, int c) { if (!c) { printf("FAIL %s\n", w); fails++; } }
#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

static uint32_t V_Create, V_LobbyCreate, V_VerSize, V_VerInfo, V_VerQuery;
static uint32_t g_out, g_caps, g_id, g_path, g_kpath, g_verblk, g_qout, g_qlen;
static int created, qi_swapped, caps_ok, player_ok, ver_ok, kver_ok, notlobbied, wait_balanced;

static void guest(void) {
    GUEST_PROLOGUE(ENTRY_VA);

    /* DirectPlayCreate(0, &out, 0) by ordinal */
    PUSH32(esp, 0); PUSH32(esp, g_out); PUSH32(esp, 0);
    RECOMP_ICALL(V_Create);
    uint32_t obj = MEM32(g_out);
    created = (eax == 0 && obj != 0);

    /* QueryInterface(obj, iid, &out): the vtable becomes the v4 layout */
    uint32_t vt1 = MEM32(obj);
    PUSH32(esp, g_out); PUSH32(esp, 0); PUSH32(esp, obj);
    RECOMP_ICALL(MEM32(vt1));
    qi_swapped = (eax == 0 && MEM32(g_out) == obj && MEM32(obj) != vt1);
    uint32_t vt = MEM32(obj);

    /* GetCaps(obj, caps, 0): slot 14 of IDirectPlay4 */
    MEM32(g_caps) = 40;                       /* dwSize the caller filled in */
    PUSH32(esp, 0); PUSH32(esp, g_caps); PUSH32(esp, obj);
    RECOMP_ICALL(MEM32(vt + 14 * 4));
    caps_ok = (eax == 0 && MEM32(g_caps) == 40);

    /* CreatePlayer(obj, &id, name, event, data, size, flags): slot 6 */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0);
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, g_id); PUSH32(esp, obj);
    RECOMP_ICALL(MEM32(vt + 6 * 4));
    player_ok = (eax == 0 && MEM32(g_id) == 1);

    /* Release(obj): slot 2 */
    PUSH32(esp, obj);
    RECOMP_ICALL(MEM32(vt + 2 * 4));

    /* the version check: size, block, root query */
    PUSH32(esp, 0); PUSH32(esp, g_path);
    RECOMP_ICALL(V_VerSize);
    uint32_t vs = eax;
    PUSH32(esp, g_verblk); PUSH32(esp, vs); PUSH32(esp, 0); PUSH32(esp, g_path);
    RECOMP_ICALL(V_VerInfo);
    uint32_t got = eax;
    static const char root_sub[2] = "\\";
    uint32_t sub = hle_guest_strdup(root_sub);
    PUSH32(esp, g_qlen); PUSH32(esp, g_qout); PUSH32(esp, sub); PUSH32(esp, g_verblk);
    RECOMP_ICALL(V_VerQuery);
    uint32_t *ffi = (uint32_t *)hle_ptr(MEM32(g_qout));
    ver_ok = (vs >= 92 && got == 1 && eax == 1 && ffi && ffi[0] == 0xFEEF04BDu &&
              (ffi[2] >> 16) == 5 && (ffi[2] & 0xFFFF) == 3 && MEM32(g_qlen) == 52);

    /* kernel32.dll answers as XP's own copy: 5.1 */
    PUSH32(esp, g_verblk); PUSH32(esp, vs); PUSH32(esp, 0); PUSH32(esp, g_kpath);
    RECOMP_ICALL(V_VerInfo);
    kver_ok = eax == 1 && MEM32(g_verblk + 40) == 0xFEEF04BDu && MEM32(g_verblk + 48) == ((5u << 16) | 1u);

    /* the lobby: not lobbied, and WaitForConnectionSettings(this, flags) pops its two */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, g_out); PUSH32(esp, 0);
    RECOMP_ICALL(V_LobbyCreate);
    uint32_t lb = MEM32(g_out), lvt = MEM32(lb);
    MEM32(g_qlen) = 123;
    PUSH32(esp, g_qlen); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, lb);
    RECOMP_ICALL(MEM32(lvt + 8 * 4));                    /* GetConnectionSettings */
    notlobbied = eax == 0x8877042Eu && MEM32(g_qlen) == 0;
    uint32_t before = esp;
    PUSH32(esp, 0); PUSH32(esp, lb);
    RECOMP_ICALL(MEM32(lvt + 18 * 4));                   /* WaitForConnectionSettings */
    wait_balanced = esp == before;

    eax = 0;
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = { { ENTRY_VA, guest } };
const uint32_t recomp_dispatch_count = 1;

int main(void) {
    g_out = hle_va(hle_alloc(4)), g_caps = hle_va(hle_alloc(64)), g_id = hle_va(hle_alloc(4));
    g_path = hle_guest_strdup("C:\\WINDOWS\\SYSTEM32\\dplayx.dll");
    g_kpath = hle_guest_strdup("kernel32.dll");
    g_verblk = hle_va(hle_alloc(256)), g_qout = hle_va(hle_alloc(4)), g_qlen = hle_va(hle_alloc(4));
    win32hle_register(win32hle_dplayx);
    win32hle_register(win32hle_advapi32);
    V_Create      = hle_resolve("dplayx.dll#1");
    V_LobbyCreate = hle_resolve("dplayx.dll#4");
    V_VerSize     = hle_resolve("GetFileVersionInfoSizeA");
    V_VerInfo     = hle_resolve("GetFileVersionInfoA");
    V_VerQuery    = hle_resolve("VerQueryValueA");
    ok("dplayx and version shims resolve", V_Create && V_LobbyCreate && V_VerSize && V_VerInfo && V_VerQuery);

    mach_enter();
    guest();
    mach_leave();

    ok("DirectPlayCreate by ordinal", created);
    ok("QueryInterface serves the v4 layout", qi_swapped);
    ok("GetCaps keeps dwSize", caps_ok);
    ok("CreatePlayer assigns id 1", player_ok);
    ok("dplayx.dll file version 5.3 served", ver_ok);
    ok("kernel32.dll file version 5.1 served", kver_ok);
    ok("the lobby says not lobbied", notlobbied);
    ok("WaitForConnectionSettings pops (this, flags)", wait_balanced);
    printf("dplayx_selftest: %s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
