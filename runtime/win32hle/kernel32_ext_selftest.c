/*
 * kernel32_ext_selftest.c - drives the file-I/O, Global*, and .ini shims from a
 * synthetic lifted guest: write a file and read it back, round-trip a Global
 * block, and write then read an .ini key. Then the .ini writer as Windows's:
 * keys changed in place, added, deleted, sections by case and spaces, line
 * endings kept, the file not growing. Headless, no game.
 */
#define RECOMP_GENERATED_CODE
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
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
                V_WriteIni, V_GetIni;

/* scratch guest memory (VAs, made in main) */
static const char g_ini_host[] = "/tmp/win32hle_k32ext.ini";
static uint32_t g_path, g_ini, g_sec, g_key, g_val, g_payload, g_readbuf, g_inibuf;
static uint32_t g_io;     /* bytes read/written out-param */

static int mem_eq;
static uint32_t g_global_ptr;
static int ini_ok;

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

    eax = 0;
}

/* FindFirstFileA / FindNextFileA over a pattern: how many names, and the first. */
static uint32_t V_FindFirst, V_FindNext, V_FindClose, g_pattern, g_find;
static int g_found;
static char g_first[260];
static void find_guest(void) {
    GUEST_PROLOGUE(ENTRY_VA);
    g_found = 0, g_first[0] = 0;
    PUSH32(esp, g_find); PUSH32(esp, g_pattern);
    RECOMP_ICALL(V_FindFirst);
    uint32_t h = eax;
    if (h != 0xFFFFFFFFu) {
        snprintf(g_first, sizeof g_first, "%s", (const char *)hle_ptr(g_find + 44));
        for (;;) {
            g_found++;
            PUSH32(esp, g_find); PUSH32(esp, h);
            RECOMP_ICALL(V_FindNext);
            if (!eax) break;
        }
        PUSH32(esp, h); RECOMP_ICALL(V_FindClose);
    }
    eax = 0;
}
static int find_count(const char *pattern) {
    strcpy((char *)hle_ptr(g_pattern), pattern);
    mach_enter();
    find_guest();
    mach_leave();
    return g_found;
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = { { ENTRY_VA, guest } };
const uint32_t recomp_dispatch_count = 1;

/* a call of the guest's, the machine held across it */
static const char *ini_gs(uint32_t fn, uint32_t sec, uint32_t key, uint32_t def, uint32_t buf, uint32_t ini) {
    uint32_t a[6] = { sec, key, def, buf, 256, ini };
    mach_enter(); hle_call_guest(fn, 6, a); mach_leave();
    return (const char *)hle_ptr(buf);
}
static int ini_gi(uint32_t fn, uint32_t sec, uint32_t key, uint32_t def, uint32_t ini) {
    uint32_t a[4] = { sec, key, def, ini };
    mach_enter(); int v = (int)hle_call_guest(fn, 4, a); mach_leave();
    return v;
}

int main(void) {
    remove(g_ini_host);   /* the writer starts clean */
    static const uint8_t payload[16] = { 1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16 };
    g_path = hle_guest_strdup("/tmp/win32hle_k32ext.dat"), g_ini = hle_guest_strdup(g_ini_host);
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
    V_FindFirst = hle_resolve("FindFirstFileA"), V_FindNext = hle_resolve("FindNextFileA"), V_FindClose = hle_resolve("FindClose");
    g_pattern = hle_va(hle_alloc(260)), g_find = hle_va(hle_alloc(320));
    ok("all kernel32_ext shims resolve",
       V_Create && V_Read && V_Write && V_Close && V_GAlloc && V_GLock && V_GFree && V_WriteIni && V_GetIni);

    mach_enter();
    guest();
    mach_leave();

    ok("file write then read round-trips", mem_eq);
    ok("GlobalAlloc/Lock write-through",    g_global_ptr);
    ok(".ini write then read round-trips",  ini_ok);

    /* The .ini writer, call by call, as a game makes them. */
    {
        uint32_t wr = hle_resolve("WritePrivateProfileStringA"), gs = hle_resolve("GetPrivateProfileStringA"),
                 gi = hle_resolve("GetPrivateProfileIntA");
        uint32_t ini = g_ini, buf = hle_va(hle_alloc(256));
        #define S(x) hle_guest_strdup(x)
        #define WR(sec, key, val) do { uint32_t a_[4] = { (sec) ? S(sec) : 0, (key) ? S(key) : 0, (val) ? S(val) : 0, ini }; \
                                      mach_enter(); hle_call_guest(wr, 4, a_); mach_leave(); } while (0)
        #define GS(sec, key) ini_gs(gs, S(sec), S(key), S("-"), buf, ini)
        #define GI(sec, key, def) ini_gi(gi, S(sec), S(key), (uint32_t)(def), ini)
        FILE *f;
        char whole[2048];
        #define SLURP() (f = fopen(g_ini_host, "rb"), whole[fread(whole, 1, sizeof whole - 1, f)] = 0, fclose(f), whole)

        WR("video", "width", "1024");
        long size0 = (SLURP(), (long)strlen(whole));
        WR("video", "width", "1024");
        ok(".ini: the same value again leaves the file as it was", (long)strlen(SLURP()) == size0);
        WR("video", "width", "800");
        ok(".ini: a key changed in place", !strcmp(GS("video", "width"), "800") && strstr(SLURP(), "width=800") &&
           !strstr(whole, "1024"));
        WR("video", "height", "600");
        WR("audio", "volume", "5");
        ok(".ini: a key added, a section added", !strcmp(GS("video", "height"), "600") && GI("audio", "volume", 0) == 5);
        ok(".ini: the new key in its own section", strstr(SLURP(), "height=600") < strstr(whole, "[audio]"));
        WR("video", "height", NULL);
        ok(".ini: a key deleted", !strcmp(GS("video", "height"), "-") && !strstr(SLURP(), "height"));
        WR("audio", NULL, NULL);
        ok(".ini: a section deleted", GI("audio", "volume", 7) == 7 && !strstr(SLURP(), "audio"));

        /* a file as Windows tools write them: CRLF, spaces, a duplicate section */
        f = fopen(g_ini_host, "wb");
        fputs("[Sound]\r\nmusicFlag = 1\r\n\r\n [Graphics] \r\n gamePIXX=320\r\nname=\"two words\"\r\n\r\n"
              "[Sound]\r\nmusicFlag=0\r\n", f);
        fclose(f);
        ok(".ini: keys and sections read past their spaces", GI("sound", "MUSICFLAG", 9) == 1 && GI("Graphics", "gamePIXX", 0) == 320);
        ok(".ini: a quoted value read without its quotes", !strcmp(GS("Graphics", "name"), "two words"));
        WR("Sound", "musicFlag", "0");
        SLURP();
        ok(".ini: the first section of a name written, the second left", GI("Sound", "musicFlag", 9) == 0 &&
           strstr(whole, "musicFlag=0\r\n\r\n [Graphics]") && strstr(whole, "[Sound]\r\nmusicFlag=0\r\n") == strstr(whole, "[Sound]"));
        WR("Graphics", "gamePIXY", "400");
        ok(".ini: CRLF kept for an added key", strstr(SLURP(), "gamePIXX=320\r\nname=\"two words\"\r\ngamePIXY=400\r\n\r\n[Sound]") != NULL);
        long size1 = (long)strlen(whole);
        for (int i = 0; i < 20; i++) WR("Graphics", "gamePIXY", "400");
        ok(".ini: written again and again, the file does not grow", (long)strlen(SLURP()) == size1);
        #undef S
        #undef WR
        #undef GS
        #undef GI
        #undef SLURP
    }

    /* A mod's overlay: its file read instead of the game's, the game's where
     * it has none, writes into the overlay (the game's file copied first when
     * kept), and the game's files untouched. */
    {
        char p[1024], q[1024];
        FILE *f;
#ifdef _WIN32
        system("rd /s /q \\tmp\\hleov 2>nul & md \\tmp\\hleov\\game\\maps \\tmp\\hleov\\mod");
#else
        system("rm -rf /tmp/hleov && mkdir -p /tmp/hleov/game/maps /tmp/hleov/mod");
#endif
        /* Paths come back resolved (macOS's /tmp is /private/tmp), and a
         * case-insensitive disk (APFS) finds a file by the spelling asked. */
        char root[4096], want[4200];                      /* realpath's buffer is PATH_MAX (fortified glibc checks) */
        if (!realpath("/tmp/hleov", root)) snprintf(root, sizeof root, "/tmp/hleov");
        f = fopen("/tmp/hleov/game/rules.ini", "w"); fputs("base", f); fclose(f);
        f = fopen("/tmp/hleov/game/maps/a.map", "w"); fputs("map", f); fclose(f);
        f = fopen("/tmp/hleov/mod/RULES.INI", "w"); fputs("mod", f); fclose(f);
        hle_set_drive('C', "/tmp/hleov/game");
        hle_set_overlay("/tmp/hleov/game", "/tmp/hleov/mod");
        ok("overlay: the mod's file is read", hle_host_path("C:\\rules.ini", p, sizeof p) && strcasestr(p, "/mod/RULES.INI"));
        ok("overlay: the game's where the mod has none", hle_host_path("C:\\maps\\a.map", p, sizeof p) && strstr(p, "/game/maps/a.map"));
        hle_host_path_for_write("C:\\saves\\one.sav", p, sizeof p, 0);
        snprintf(want, sizeof want, "%s/mod/saves/one.sav", root);
        ok("overlay: a new file goes to the mod, its directory made", !strcmp(p, want) &&
           access("/tmp/hleov/mod/saves", F_OK) == 0);
        hle_host_path_for_write("C:\\maps\\a.map", p, sizeof p, 1);
        f = fopen(p, "r");
        ok("overlay: a kept file is copied into the mod first", f && fgets(q, sizeof q, f) && !strcmp(q, "map") &&
           strstr(p, "/mod/maps/a.map"));
        if (f) fclose(f);
        ok("overlay: the game's files untouched", access("/tmp/hleov/game/saves", F_OK) != 0);
        /* A folder only the overlay has (saves the game wrote) is listed,
         * and one both have lists a name in each once. */
        f = fopen("/tmp/hleov/mod/saves/one.sav", "w"); fputs("sav", f); fclose(f);
        ok("overlay: a folder only the mod has is listed",
           find_count("C:\\saves\\*.sav") == 1 && !strcmp(g_first, "one.sav"));
        ok("overlay: a name in both folders listed once", find_count("C:\\maps\\*.map") == 1);
        snprintf(want, sizeof want, "%s/game", root);
        ok("overlay: a directory stays the game's (the cwd)", hle_host_path("C:\\", p, sizeof p) && !strcmp(p, want));
        chdir("/tmp/hleov/game");
        ok("overlay: a name relative to the game's folder", hle_host_path("rules.ini", p, sizeof p) && strcasestr(p, "/mod/RULES.INI"));
        hle_set_overlay(NULL, NULL);
        ok("overlay off: the game's file again", hle_host_path("C:\\rules.ini", p, sizeof p) && strstr(p, "/game/rules.ini"));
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
