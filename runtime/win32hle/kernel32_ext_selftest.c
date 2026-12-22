/*
 * kernel32_ext_selftest.c - drives the file-I/O, Global*, and .ini shims from a
 * synthetic lifted guest: write a file and read it back, round-trip a Global
 * block, and write then read an .ini key. Headless, no game.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include "win32hle.h"

#define ENTRY_VA 0x00401000u
#define GENERIC_WRITE 0x40000000u
#define GENERIC_READ  0x80000000u
#define CREATE_ALWAYS 2u
#define OPEN_EXISTING 3u

static int fails;
static void ok(const char *w, int c) { if (!c) { printf("FAIL %s\n", w); fails++; } }
#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

static uint32_t V_Create, V_Read, V_Write, V_Close, V_GAlloc, V_GLock, V_GFree,
                V_WriteIni, V_GetIni, V_FindFirst, V_FindClose;

/* scratch guest memory (VAs, made in main) */
static uint32_t g_path, g_ini, g_sec, g_key, g_val, g_payload, g_readbuf, g_inibuf;
static uint32_t g_accent, g_pattern, g_found;
static uint32_t g_io;     /* bytes read/written out-param */

static int mem_eq;
static uint32_t g_global_ptr;
static int ini_ok;
static int accent_ok;

static void guest(void) {
    GUEST_PROLOGUE(ENTRY_VA);

    /* h = CreateFileA(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0) */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, CREATE_ALWAYS); PUSH32(esp, 0);
    PUSH32(esp, 0); PUSH32(esp, GENERIC_WRITE); PUSH32(esp, g_path);
    RECOMP_ICALL(V_Create);
    uint32_t h = eax;
    /* WriteFile(h, payload, 16, &io, 0) */
    PUSH32(esp, 0); PUSH32(esp, g_io); PUSH32(esp, 16);
    PUSH32(esp, g_payload); PUSH32(esp, h);
    RECOMP_ICALL(V_Write);
    PUSH32(esp, h); RECOMP_ICALL(V_Close);

    /* h = CreateFileA(path, GENERIC_READ, 0, 0, OPEN_EXISTING, 0, 0); ReadFile */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, OPEN_EXISTING); PUSH32(esp, 0);
    PUSH32(esp, 0); PUSH32(esp, GENERIC_READ); PUSH32(esp, g_path);
    RECOMP_ICALL(V_Create);
    h = eax;
    PUSH32(esp, 0); PUSH32(esp, g_io); PUSH32(esp, 16);
    PUSH32(esp, g_readbuf); PUSH32(esp, h);
    RECOMP_ICALL(V_Read);
    PUSH32(esp, h); RECOMP_ICALL(V_Close);
    mem_eq = (MEM32(g_io) == 16) && memcmp(hle_ptr(g_payload), hle_ptr(g_readbuf), 16) == 0;

    /* p = GlobalAlloc(GMEM_ZEROINIT, 32); GlobalLock(p); write; GlobalFree */
    PUSH32(esp, 32); PUSH32(esp, 0x40); RECOMP_ICALL(V_GAlloc);
    uint32_t p = eax;
    PUSH32(esp, p); RECOMP_ICALL(V_GLock);
    uint32_t locked = eax;
    MEM32(locked) = 0xABCD1234u;
    g_global_ptr = (p && locked == p && MEM32(p) == 0xABCD1234u);
    PUSH32(esp, p); RECOMP_ICALL(V_GFree);

    /* WritePrivateProfileStringA(sec,key,val,ini); GetPrivateProfileStringA back */
    PUSH32(esp, g_ini); PUSH32(esp, g_val);
    PUSH32(esp, g_key); PUSH32(esp, g_sec);
    RECOMP_ICALL(V_WriteIni);
    PUSH32(esp, g_ini); PUSH32(esp, 64);
    PUSH32(esp, g_inibuf); PUSH32(esp, 0 /*default*/);
    PUSH32(esp, g_key); PUSH32(esp, g_sec);
    RECOMP_ICALL(V_GetIni);
    ini_ok = strcmp((const char *)hle_ptr(g_inibuf), "1024") == 0;

    /* a name with an accent comes back from FindFirstFileA as it was written */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, CREATE_ALWAYS); PUSH32(esp, 0);
    PUSH32(esp, 0); PUSH32(esp, GENERIC_WRITE); PUSH32(esp, g_accent);
    RECOMP_ICALL(V_Create);
    PUSH32(esp, eax); RECOMP_ICALL(V_Close);
    PUSH32(esp, g_found); PUSH32(esp, g_pattern);
    RECOMP_ICALL(V_FindFirst);
    accent_ok = strcmp((const char *)hle_ptr(g_found + 44), "win32hle_k32_\xE9.dat") == 0;
    PUSH32(esp, eax); RECOMP_ICALL(V_FindClose);

    eax = 0;
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = { { ENTRY_VA, guest } };
const uint32_t recomp_dispatch_count = 1;

int main(void) {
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
    char tb[256], dat_host[320], ini_host[320];
    snprintf(tb, sizeof tb, "%s", td);
    for (char *c = tb; *c; c++) if (*c == '\\') *c = '/';
    size_t tbl = strlen(tb);
    while (tbl > 1 && tb[tbl - 1] == '/') tb[--tbl] = 0;
    snprintf(dat_host, sizeof dat_host, "%s/win32hle_k32ext.dat", tb);
    snprintf(ini_host, sizeof ini_host, "%s/win32hle_k32ext.ini", tb);
    remove(ini_host);   /* the append-writer starts clean */
    static const uint8_t payload[16] = { 1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16 };
    hle_set_drive('T', tb);
    g_path = hle_guest_strdup("T:\\win32hle_k32ext.dat"), g_ini = hle_guest_strdup("T:\\win32hle_k32ext.ini");
    g_accent = hle_guest_strdup("T:\\win32hle_k32_\xE9.dat"), g_pattern = hle_guest_strdup("T:\\win32hle_k32_?.dat");
    g_found = hle_va(hle_alloc(320));
    g_sec = hle_guest_strdup("video"), g_key = hle_guest_strdup("width"), g_val = hle_guest_strdup("1024");
    g_payload = hle_va(hle_alloc(16)), memcpy(hle_ptr(g_payload), payload, 16);
    g_readbuf = hle_va(hle_alloc(16)), g_inibuf = hle_va(hle_alloc(64)), g_io = hle_va(hle_alloc(4));
    win32hle_register(win32hle_kernel32);
    win32hle_register(win32hle_kernel32_ext);
    V_Create   = hle_resolve("CreateFileA");
    V_Read     = hle_resolve("ReadFile");
    V_Write    = hle_resolve("WriteFile");
    V_Close    = hle_resolve("CloseHandle");
    V_GAlloc   = hle_resolve("GlobalAlloc");
    V_GLock    = hle_resolve("GlobalLock");
    V_GFree    = hle_resolve("GlobalFree");
    V_WriteIni = hle_resolve("WritePrivateProfileStringA");
    V_GetIni   = hle_resolve("GetPrivateProfileStringA");
    V_FindFirst = hle_resolve("FindFirstFileA");
    V_FindClose = hle_resolve("FindClose");
    ok("all kernel32_ext shims resolve",
       V_Create && V_Read && V_Write && V_Close && V_GAlloc && V_GLock && V_GFree && V_WriteIni && V_GetIni &&
       V_FindFirst && V_FindClose);

    mach_enter();
    guest();
    mach_leave();

    ok("file write then read round-trips", mem_eq);
    ok("GlobalAlloc/Lock write-through",    g_global_ptr);
    ok(".ini write then read round-trips",  ini_ok);
    ok("an accented name comes back as written", accent_ok);
    {
        char host[1024];
        hle_host_path((const char *)hle_ptr(g_accent), host, sizeof host);
        remove(host);
    }

    /* A mod's overlay: its file read instead of the game's, the game's where
     * it has none, writes into the overlay (the game's file copied first when
     * kept), and the game's files untouched. */
    {
        char p[1024], q[1024], orig_cwd[1024];
        int has_cwd = getcwd(orig_cwd, sizeof orig_cwd) != NULL;
        FILE *f;
        char ov_tmpl[320];
        snprintf(ov_tmpl, sizeof ov_tmpl, "%s/hleov-XXXXXX", tb);
        char *ov_root = mkdtemp(ov_tmpl);
        ok("overlay: temp dir created", ov_root != NULL);
        char game_dir[400], maps_dir[420], mod_dir[400], mod_saves[420], mod_maps[420], game_saves[420];
        char f_rules[440], f_map[440], f_mod_rules[440], f_mod_save[440], f_mod_map[440];
        snprintf(game_dir, sizeof game_dir, "%s/game", ov_root ? ov_root : tb);
        snprintf(maps_dir, sizeof maps_dir, "%s/maps", game_dir);
        snprintf(mod_dir, sizeof mod_dir, "%s/mod", ov_root ? ov_root : tb);
        snprintf(mod_saves, sizeof mod_saves, "%s/saves", mod_dir);
        snprintf(mod_maps, sizeof mod_maps, "%s/maps", mod_dir);
        snprintf(game_saves, sizeof game_saves, "%s/saves", game_dir);
        snprintf(f_rules, sizeof f_rules, "%s/rules.ini", game_dir);
        snprintf(f_map, sizeof f_map, "%s/a.map", maps_dir);
        snprintf(f_mod_rules, sizeof f_mod_rules, "%s/RULES.INI", mod_dir);
        snprintf(f_mod_save, sizeof f_mod_save, "%s/one.sav", mod_saves);
        snprintf(f_mod_map, sizeof f_mod_map, "%s/a.map", mod_maps);
        mkdir(game_dir, 0700);
        mkdir(maps_dir, 0700);
        mkdir(mod_dir, 0700);
        /* Paths come back resolved (macOS's /tmp is /private/tmp), and a
         * case-insensitive disk (APFS/NTFS) finds a file by the spelling asked. */
        char root[4096], want[4200];                      /* realpath's buffer is PATH_MAX (fortified glibc checks) */
        if (!ov_root || !realpath(ov_root, root)) snprintf(root, sizeof root, "%s", ov_root ? ov_root : tb);
        f = fopen(f_rules, "w"); if (f) { fputs("base", f); fclose(f); }
        f = fopen(f_map, "w"); if (f) { fputs("map", f); fclose(f); }
        f = fopen(f_mod_rules, "w"); if (f) { fputs("mod", f); fclose(f); }
        hle_set_drive('C', game_dir);
        hle_set_overlay(game_dir, mod_dir);
        ok("overlay: the mod's file is read", hle_host_path("C:\\rules.ini", p, sizeof p) && strcasestr(p, "/mod/RULES.INI"));
        ok("overlay: the game's where the mod has none", hle_host_path("C:\\maps\\a.map", p, sizeof p) && strstr(p, "/game/maps/a.map"));
        hle_host_path_for_write("C:\\saves\\one.sav", p, sizeof p, 0);
        snprintf(want, sizeof want, "%s/mod/saves/one.sav", root);
        ok("overlay: a new file goes to the mod, its directory made", !strcmp(p, want) &&
           access(mod_saves, F_OK) == 0);
        hle_host_path_for_write("C:\\maps\\a.map", p, sizeof p, 1);
        f = fopen(p, "r");
        ok("overlay: a kept file is copied into the mod first", f && fgets(q, sizeof q, f) && !strcmp(q, "map") &&
           strstr(p, "/mod/maps/a.map"));
        if (f) fclose(f);
        ok("overlay: the game's files untouched", access(game_saves, F_OK) != 0);
        snprintf(want, sizeof want, "%s/game", root);
        ok("overlay: a directory stays the game's (the cwd)", hle_host_path("C:\\", p, sizeof p) && !strcmp(p, want));
        ok("overlay: chdir into game dir", chdir(game_dir) == 0);
        ok("overlay: a name relative to the game's folder", hle_host_path("rules.ini", p, sizeof p) && strcasestr(p, "/mod/RULES.INI"));
        hle_set_overlay(NULL, NULL);
        ok("overlay off: the game's file again", hle_host_path("C:\\rules.ini", p, sizeof p) && strstr(p, "/game/rules.ini"));
        if (has_cwd) ok("overlay: restore cwd", chdir(orig_cwd) == 0);
        hle_set_drive('C', NULL);
        hle_set_drive('T', NULL);
        remove(f_mod_save); remove(f_mod_map); remove(f_mod_rules);
        remove(f_map); remove(f_rules);
        rmdir(mod_saves); rmdir(mod_maps); rmdir(mod_dir);
        rmdir(maps_dir); rmdir(game_dir);
        if (ov_root) rmdir(ov_root);
        remove(dat_host); remove(ini_host);
    }

    /* The guest's printf: arguments read from guest memory, and a spec of 19
     * flags, a 10-digit * width and ll stays inside its buffer (under ASan
     * this overflowed it). */
    {
        char out[64];
        uint32_t a = hle_va(hle_alloc(16));
        MEM32(a) = 42, MEM32(a + 4) = hle_guest_strdup("ok");
        hle_guest_format(out, sizeof out, "%04d %s", a);
        ok("guest format: %04d %s", !strcmp(out, "0042 ok"));
        MEM32(a) = (uint32_t)-100000000, MEM32(a + 4) = 7, MEM32(a + 8) = 0;
        hle_guest_format(out, sizeof out, "%-------------------*lld", a);
        ok("guest format: a long spec stays in its buffer", out[0] == '7');
    }

    if (fails == 0) printf("kernel32_ext_selftest: all checks passed\n");
    return fails != 0;
}
