/*
 * dplayx_selftest.c - end-to-end TCP/IP DirectPlay selftest for win32hle.
 *
 * Exercises both local COM/version/lobby checks and a real two-process TCP/IP
 * session over 127.0.0.1 on an ephemeral port:
 *   - DirectPlayCreate (#1), DirectPlayEnumerateA (#2), DirectPlayLobbyCreateA (#4),
 *     CoCreateInstance(CLSID_DirectPlay), clean QueryInterface across v1 and v4A
 *   - dplayx.dll (5.3) and kernel32.dll (5.1) file versions
 *   - Lobby: not-lobbied check, WaitForConnectionSettings stack balance,
 *     CreateCompoundAddress (SP + DPAID_INet + DPAID_INetPort), EnumAddress
 *   - Host <-> Joiner over TCP + UDP discovery on 127.0.0.1:
 *     EnumConnections, InitializeConnection, Open(CREATE), EnumSessions,
 *     Open(JOIN), EnumPlayers, CreatePlayer + hEvent signaling,
 *     DPSYS_CREATEPLAYERORGROUP (name + player data), GetPlayerName/Data,
 *     Send/Receive both ways (unicast + DPID_ALLPLAYERS), GetMessageCount,
 *     SetSessionDesc/GetSessionDesc + DPSYS_SETSESSIONDESC,
 *     IDirectPlay::EnableNewPlayers(FALSE), DestroyPlayer +
 *     DPSYS_DESTROYPLAYERORGROUP, Close.
 */
#define RECOMP_GENERATED_CODE
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <unistd.h>
#else
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#endif
#include "win32hle.h"

#define VA_HOST        0x00401000u
#define VA_JOINER      0x00401100u
#define VA_CB_SP       0x00402000u
#define VA_CB_CONN     0x00402100u
#define VA_CB_ADDR     0x00402200u
#define VA_CB_SESS     0x00402300u
#define VA_CB_PLAYER   0x00402400u

static int fails;
static void ok(const char *w, int c) { if (!c) { printf("FAIL %s\n", w); fflush(stdout); fails++; } }

#define GUEST_PROLOGUE(va) \
    uint32_t _cf = 0; uint32_t _flag_k = FK_NONE; uint32_t _flag_a = 0, _flag_b = 0; RECOMP_ENTER(va)

/* 32-bit guest structs */
typedef struct { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; } g_guid_t;
typedef struct { uint32_t dwSize, dwFlags, shortName, longName; } g_dpname_t;
typedef struct {
    uint32_t dwSize, dwFlags;
    g_guid_t guidInstance, guidApplication;
    uint32_t dwMaxPlayers, dwCurrentPlayers, name, password;
    uint32_t r1, r2, u1, u2, u3, u4;
} g_sd_t;
typedef struct { g_guid_t type; uint32_t size, data; } g_elem_t;

static const g_guid_t kCLSID_DP  = { 0xD1EB6D20u, 0x8923u, 0x11D0u, { 0x9D, 0x97, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB } };
static const g_guid_t kIID_DP1   = { 0x5454E9A0u, 0xDB65u, 0x11CEu, { 0x92, 0x1C, 0x00, 0xAA, 0x00, 0x6C, 0x49, 0x72 } };
static const g_guid_t kIID_DP4A  = { 0x0AB1C531u, 0x4745u, 0x11D1u, { 0xA7, 0xA1, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC } };
static const g_guid_t kTCPIP     = { 0x36E95EE0u, 0x8577u, 0x11CFu, { 0x96, 0x0C, 0x00, 0x80, 0xC7, 0x53, 0x4E, 0x82 } };
static const g_guid_t kDPAID_SP  = { 0x07D916C0u, 0xE0AFu, 0x11CFu, { 0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const g_guid_t kDPAID_Net = { 0xC4A54DA0u, 0xE0AFu, 0x11CFu, { 0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const g_guid_t kDPAID_Prt = { 0xE4524541u, 0x8EA5u, 0x11D1u, { 0x8A, 0x96, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11 } };
static const g_guid_t kAppGuid   = { 0x7E57DA7Au, 0x1234u, 0x4321u, { 0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87 } };

static uint32_t V_Create, V_EnumA, V_LobbyCreate, V_CoCreate;
static uint32_t V_VerSize, V_VerInfo, V_VerQuery;
static uint32_t V_CreateEvent, V_WaitSingle, V_Sleep;

static const char *g_self_path;
static uint16_t    g_port;

/* Callback state */
static int      cb_sp_count, cb_conn_count, cb_addr_chunks, cb_addr_inet_ok, cb_addr_port_ok;
static int      cb_sess_found, cb_players_seen;
static g_sd_t   cb_found_sd;
static uint32_t cb_seen_player_id;

/* Test result flags */
static int t_ver, t_kver, t_notlobbied, t_wait_bal, t_qi_clean, t_sp_enum, t_conn_enum, t_compound_addr;
static int t_host_open, t_host_player, t_host_got_joiner, t_host_msg_count, t_host_got_pongs;
static int t_host_setdesc, t_host_got_destroy, t_host_event;
static int t_join_found, t_join_open, t_join_enum_host, t_join_player, t_join_got_pings;
static int t_join_got_sdesc, t_join_closed_gone, t_join_event, t_join_child_ok;

/* ---- Guest stdcall callbacks ---- */

static void cb_enum_sp(void) { /* (guid, desc, maj, min, ctx) -> 5 args */
    GUEST_PROLOGUE(VA_CB_SP);
    uint32_t g = MEM32(esp + 4), d = MEM32(esp + 8);
    if (g && memcmp(hle_ptr(g), &kTCPIP, 16) == 0 && d && strstr((const char *)hle_ptr(d), "TCP/IP"))
        cb_sp_count++;
    eax = 1;
    esp += 4 + 5 * 4;
}

static void cb_enum_conn(void) { /* (sp, conn, size, name, flags, ctx) -> 6 args */
    GUEST_PROLOGUE(VA_CB_CONN);
    uint32_t sp = MEM32(esp + 4), conn = MEM32(esp + 8), sz = MEM32(esp + 12);
    if (sp && memcmp(hle_ptr(sp), &kTCPIP, 16) == 0 && conn && sz >= 60)
        cb_conn_count++;
    eax = 0;
    esp += 4 + 6 * 4;
}

static void cb_enum_addr(void) { /* (type, size, data, ctx) -> 4 args */
    GUEST_PROLOGUE(VA_CB_ADDR);
    uint32_t type = MEM32(esp + 4), sz = MEM32(esp + 8), data = MEM32(esp + 12);
    cb_addr_chunks++;
    if (type && data && memcmp(hle_ptr(type), &kDPAID_Net, 16) == 0) {
        if (sz >= 9 && strcmp((const char *)hle_ptr(data), "127.0.0.1") == 0) cb_addr_inet_ok = 1;
    }
    if (type && data && memcmp(hle_ptr(type), &kDPAID_Prt, 16) == 0 && sz >= 2) {
        uint16_t p = 0;
        memcpy(&p, hle_ptr(data), 2);
        if (p == g_port) cb_addr_port_ok = 1;
    }
    eax = 1;
    esp += 4 + 4 * 4;
}

static void cb_enum_sess(void) { /* (sd, &timeout, flags, ctx) -> 4 args */
    GUEST_PROLOGUE(VA_CB_SESS);
    uint32_t sd_va = MEM32(esp + 4), flags = MEM32(esp + 12);
    if (flags & 1u) { eax = 0; esp += 4 + 4 * 4; return; }
    if (sd_va) {
        g_sd_t sd;
        memcpy(&sd, hle_ptr(sd_va), sizeof sd);
        if (sd.name && strcmp((const char *)hle_ptr(sd.name), "SelftestSession") == 0) {
            cb_found_sd = sd;
            cb_sess_found++;
        }
    }
    eax = 1;
    esp += 4 + 4 * 4;
}

static void cb_enum_players(void) { /* (id, type, name, flags, ctx) -> 5 args */
    GUEST_PROLOGUE(VA_CB_PLAYER);
    uint32_t id = MEM32(esp + 4), nm_va = MEM32(esp + 12);
    if (id && nm_va) {
        g_dpname_t nm;
        memcpy(&nm, hle_ptr(nm_va), sizeof nm);
        if (nm.shortName && strcmp((const char *)hle_ptr(nm.shortName), "HostPlayer") == 0) {
            cb_players_seen++;
            cb_seen_player_id = id;
        }
    }
    eax = 1;
    esp += 4 + 5 * 4;
}

/* ---- Helpers for calling guest COM methods inside lifted functions ---- */

static uint32_t guest_alloc_copy(const void *src, uint32_t n) {
    void *p = hle_alloc(n);
    if (src && n) memcpy(p, src, n);
    return hle_va(p);
}

static uint32_t build_compound_addr_guest(uint32_t lb, uint32_t *out_size) {
    uint32_t lvt = MEM32(lb);
    uint32_t sp_va = guest_alloc_copy(&kTCPIP, 16);
    uint32_t ip_va = hle_guest_strdup("127.0.0.1");
    uint32_t prt_va = guest_alloc_copy(&g_port, 2);

    g_elem_t elems[3];
    elems[0].type = kDPAID_SP;  elems[0].size = 16; elems[0].data = sp_va;
    elems[1].type = kDPAID_Net; elems[1].size = 10; elems[1].data = ip_va;
    elems[2].type = kDPAID_Prt; elems[2].size = 2;  elems[2].data = prt_va;
    uint32_t elems_va = guest_alloc_copy(elems, sizeof elems);
    uint32_t sz_va = hle_va(hle_alloc(4));
    uint32_t buf_va = hle_va(hle_alloc(256));
    MEM32(sz_va) = 256;

    /* IDirectPlayLobby2::CreateCompoundAddress (slot 14) */
    uint32_t args[5] = { lb, elems_va, 3, buf_va, sz_va };
    uint32_t hr = hle_call_guest(MEM32(lvt + 14 * 4), 5, args);
    if (hr != 0) return 0;
    *out_size = MEM32(sz_va);
    return buf_va;
}

static int wait_recv_guest(uint32_t dp, uint32_t ev, uint32_t *from_out, uint32_t *to_out,
                           uint32_t buf_va, uint32_t cap, uint32_t *size_out, uint32_t ms,
                           int *event_fired_out) {
    uint32_t vt = MEM32(dp);
    uint32_t from_va = hle_va(hle_alloc(4));
    uint32_t to_va = hle_va(hle_alloc(4));
    uint32_t sz_va = hle_va(hle_alloc(4));
    uint32_t end = hle_ticks_ms() + ms;
    int got = 0;

    while ((int32_t)(end - hle_ticks_ms()) > 0) {
        MEM32(sz_va) = cap;
        uint32_t rargs[6] = { dp, from_va, to_va, 1 /* DPRECEIVE_ALL */, buf_va, sz_va };
        uint32_t hr = hle_call_guest(MEM32(vt + 25 * 4), 6, rargs);
        if (hr == 0) {
            *from_out = MEM32(from_va);
            *to_out = MEM32(to_va);
            *size_out = MEM32(sz_va);
            got = 1;
            break;
        }
        if (ev) {
            uint32_t wargs[2] = { ev, 20 };
            if (hle_call_guest(V_WaitSingle, 2, wargs) == 0 && event_fired_out) *event_fired_out = 1;
        } else {
            uint32_t sargs[1] = { 10 };
            hle_call_guest(V_Sleep, 1, sargs);
        }
    }
    hle_free(hle_ptr(from_va));
    hle_free(hle_ptr(to_va));
    hle_free(hle_ptr(sz_va));
    return got;
}

#ifdef _WIN32
static HANDLE spawn_joiner(const char *self, uint16_t port) {
    char cmd[1024];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    snprintf(cmd, sizeof cmd, "\"%s\" join %u", self, (unsigned)port);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return NULL;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}
static int wait_joiner(HANDLE h) {
    if (!h) return 0;
    DWORD code = 1;
    if (WaitForSingleObject(h, 30000) != WAIT_OBJECT_0) { TerminateProcess(h, 1); CloseHandle(h); return 0; }
    GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return code == 0;
}
#else
static pid_t spawn_joiner(const char *self, uint16_t port) {
    char pstr[16];
    snprintf(pstr, sizeof pstr, "%u", (unsigned)port);
    pid_t pid = fork();
    if (pid == 0) {
        execl(self, self, "join", pstr, (char *)NULL);
        _exit(127);
    }
    return pid;
}
static int wait_joiner(pid_t pid) {
    if (pid <= 0) return 0;
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif

static uint16_t pick_ephemeral_port(void) {
#ifdef _WIN32
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 47801;
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 47801;
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    uint16_t port = 47801;
    if (bind(s, (struct sockaddr *)&a, sizeof a) == 0) {
#ifdef _WIN32
        int l = sizeof a;
#else
        socklen_t l = sizeof a;
#endif
        if (getsockname(s, (struct sockaddr *)&a, &l) == 0) port = ntohs(a.sin_port);
    }
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
    return port ? port : 47801;
}

/* ---- Host guest entry ---- */

static void guest_host(void) {
    GUEST_PROLOGUE(VA_HOST);
    uint32_t out_va = hle_va(hle_alloc(4));
    uint32_t iid_dp4a = guest_alloc_copy(&kIID_DP4A, 16);
    uint32_t iid_dp1  = guest_alloc_copy(&kIID_DP1, 16);
    uint32_t clsid_dp = guest_alloc_copy(&kCLSID_DP, 16);
    uint32_t app_va   = guest_alloc_copy(&kAppGuid, 16);

    /* 1. Version checks (dplayx 5.3 + kernel32 5.1) */
    uint32_t g_path = hle_guest_strdup("C:\\WINDOWS\\SYSTEM32\\dplayx.dll");
    uint32_t g_kpath = hle_guest_strdup("kernel32.dll");
    uint32_t g_verblk = hle_va(hle_alloc(256)), g_qout = hle_va(hle_alloc(4)), g_qlen = hle_va(hle_alloc(4));
    PUSH32(esp, 0); PUSH32(esp, g_path);
    RECOMP_ICALL(V_VerSize);
    uint32_t vs = eax;
    PUSH32(esp, g_verblk); PUSH32(esp, vs); PUSH32(esp, 0); PUSH32(esp, g_path);
    RECOMP_ICALL(V_VerInfo);
    uint32_t got = eax;
    uint32_t sub = hle_guest_strdup("\\");
    PUSH32(esp, g_qlen); PUSH32(esp, g_qout); PUSH32(esp, sub); PUSH32(esp, g_verblk);
    RECOMP_ICALL(V_VerQuery);
    uint32_t *ffi = (uint32_t *)hle_ptr(MEM32(g_qout));
    t_ver = (vs >= 92 && got == 1 && eax == 1 && ffi && ffi[0] == 0xFEEF04BDu &&
             (ffi[2] >> 16) == 5 && (ffi[2] & 0xFFFF) == 3 && MEM32(g_qlen) == 52);

    PUSH32(esp, g_verblk); PUSH32(esp, vs); PUSH32(esp, 0); PUSH32(esp, g_kpath);
    RECOMP_ICALL(V_VerInfo);
    t_kver = (eax == 1 && MEM32(g_verblk + 40) == 0xFEEF04BDu && MEM32(g_verblk + 48) == ((5u << 16) | 1u));

    /* 2. Lobby: not-lobbied, WaitForConnectionSettings stack balance, CreateCompoundAddress, EnumAddress */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, out_va); PUSH32(esp, 0);
    RECOMP_ICALL(V_LobbyCreate);
    uint32_t lb = MEM32(out_va), lvt = MEM32(lb);
    MEM32(g_qlen) = 123;
    PUSH32(esp, g_qlen); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, lb);
    RECOMP_ICALL(MEM32(lvt + 8 * 4)); /* GetConnectionSettings */
    t_notlobbied = (eax == 0x8877042Eu && MEM32(g_qlen) == 0);

    uint32_t before = esp;
    PUSH32(esp, 0); PUSH32(esp, lb);
    RECOMP_ICALL(MEM32(lvt + 18 * 4)); /* WaitForConnectionSettings */
    t_wait_bal = (esp == before);

    uint32_t addr_size = 0;
    uint32_t addr_va = build_compound_addr_guest(lb, &addr_size);
    if (addr_va && addr_size > 24) {
        uint32_t eargs[5] = { lb, VA_CB_ADDR, addr_va, addr_size, 0 };
        uint32_t ehr = hle_call_guest(MEM32(lvt + 5 * 4), 5, eargs); /* EnumAddress */
        t_compound_addr = (ehr == 0 && cb_addr_chunks == 4 && cb_addr_inet_ok && cb_addr_port_ok);
    }

    /* 3. DirectPlayEnumerateA */
    PUSH32(esp, 0); PUSH32(esp, VA_CB_SP);
    RECOMP_ICALL(V_EnumA);
    t_sp_enum = (eax == 0 && cb_sp_count == 1);

    /* 4. CoCreateInstance(CLSID_DirectPlay, IID_IDirectPlay4A) + clean QI to v1 */
    PUSH32(esp, out_va); PUSH32(esp, iid_dp4a); PUSH32(esp, 1); PUSH32(esp, 0); PUSH32(esp, clsid_dp);
    RECOMP_ICALL(V_CoCreate);
    uint32_t dp4 = MEM32(out_va);
    uint32_t vt4 = dp4 ? MEM32(dp4) : 0;

    uint32_t dp1_out = hle_va(hle_alloc(4));
    if (dp4) {
        PUSH32(esp, dp1_out); PUSH32(esp, iid_dp1); PUSH32(esp, dp4);
        RECOMP_ICALL(MEM32(vt4));
        uint32_t dp1 = MEM32(dp1_out);
        t_qi_clean = (eax == 0 && dp1 != 0 && dp1 != dp4 && MEM32(dp4) == vt4 && MEM32(dp1) != vt4);
    }
    if (!dp4) { eax = 1; return; }

    /* 5. EnumConnections + InitializeConnection (compound address with custom port) */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, VA_CB_CONN); PUSH32(esp, app_va); PUSH32(esp, dp4);
    RECOMP_ICALL(MEM32(vt4 + 35 * 4));
    t_conn_enum = (eax == 0 && cb_conn_count == 1);

    PUSH32(esp, 0); PUSH32(esp, addr_va); PUSH32(esp, dp4);
    RECOMP_ICALL(MEM32(vt4 + 38 * 4)); /* InitializeConnection */

    /* 6. Open(DPOPEN_CREATE) */
    g_sd_t sd;
    memset(&sd, 0, sizeof sd);
    sd.dwSize = sizeof sd;
    sd.guidApplication = kAppGuid;
    sd.dwMaxPlayers = 4;
    sd.name = hle_guest_strdup("SelftestSession");
    uint32_t sd_va = guest_alloc_copy(&sd, sizeof sd);
    PUSH32(esp, 2 /* DPOPEN_CREATE */); PUSH32(esp, sd_va); PUSH32(esp, dp4);
    RECOMP_ICALL(MEM32(vt4 + 24 * 4));
    t_host_open = (eax == 0);
    if (!t_host_open) { eax = 1; return; }

    /* 7. CreateEvent + CreatePlayer("HostPlayer", ev, "hdata", 6) */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0);
    RECOMP_ICALL(V_CreateEvent);
    uint32_t ev = eax;

    g_dpname_t pnm = { sizeof pnm, 0, hle_guest_strdup("HostPlayer"), hle_guest_strdup("HostFormal") };
    uint32_t pnm_va = guest_alloc_copy(&pnm, sizeof pnm);
    uint32_t hdata_va = guest_alloc_copy("hdata", 6);
    uint32_t me_va = hle_va(hle_alloc(4));
    PUSH32(esp, 0); PUSH32(esp, 6); PUSH32(esp, hdata_va); PUSH32(esp, ev); PUSH32(esp, pnm_va); PUSH32(esp, me_va); PUSH32(esp, dp4);
    RECOMP_ICALL(MEM32(vt4 + 6 * 4));
    uint32_t me = MEM32(me_va);
    t_host_player = (eax == 0 && me != 0);

    /* 8. Spawn joiner process */
#ifdef _WIN32
    HANDLE child = spawn_joiner(g_self_path, g_port);
#else
    pid_t child = spawn_joiner(g_self_path, g_port);
#endif

    /* 9. Wait for DPSYS_CREATEPLAYERORGROUP from joiner */
    uint32_t buf_va = hle_va(hle_alloc(1024));
    uint32_t from = 0, to = 0, sz = 0, joiner_id = 0;
    uint32_t deadline = hle_ticks_ms() + 10000;
    while ((int32_t)(deadline - hle_ticks_ms()) > 0) {
        if (!wait_recv_guest(dp4, ev, &from, &to, buf_va, 1024, &sz, 2000, &t_host_event)) continue;
        if (from == 0 && sz >= 48 && MEM32(buf_va) == 0x0003u) {
            uint32_t pdata_va = MEM32(buf_va + 16);
            uint32_t pdata_sz = MEM32(buf_va + 20);
            uint32_t sname_va = MEM32(buf_va + 32);
            if (sname_va && strcmp((const char *)hle_ptr(sname_va), "JoinPlayer") == 0 &&
                pdata_va && pdata_sz == 6 && memcmp(hle_ptr(pdata_va), "jdata", 6) == 0) {
                joiner_id = MEM32(buf_va + 8);
                t_host_got_joiner = 1;
                break;
            }
        }
    }

    if (t_host_got_joiner) {
        /* 10. Send unicast + DPID_ALLPLAYERS broadcast */
        uint32_t m1_va = guest_alloc_copy("ping-uni", 9);
        uint32_t m2_va = guest_alloc_copy("ping-all", 9);
        uint32_t s1[6] = { dp4, me, joiner_id, 0, m1_va, 9 };
        uint32_t s2[6] = { dp4, me, 0 /* DPID_ALLPLAYERS */, 0, m2_va, 9 };
        hle_call_guest(MEM32(vt4 + 26 * 4), 6, s1);
        hle_call_guest(MEM32(vt4 + 26 * 4), 6, s2);

        /* Wait for joiner's two replies: "pong-uni" and "pong-all" */
        int got_uni = 0, got_all = 0;
        uint32_t cnt_va = hle_va(hle_alloc(4));
        uint32_t qn_va = hle_va(hle_alloc(4)), qb_va = hle_va(hle_alloc(4));
        deadline = hle_ticks_ms() + 10000;
        while ((!got_uni || !got_all) && (int32_t)(deadline - hle_ticks_ms()) > 0) {
            /* Poll GetMessageCount & GetMessageQueue before Receive consumes the queued reply */
            uint32_t wargs[2] = { ev, 50 };
            if (hle_call_guest(V_WaitSingle, 2, wargs) == 0) t_host_event = 1;
            uint32_t mc[3] = { dp4, me, cnt_va };
            uint32_t mq[6] = { dp4, 0, me, 2 /* DPMESSAGEQUEUE_RECEIVE */, qn_va, qb_va };
            if (hle_call_guest(MEM32(vt4 + 17 * 4), 3, mc) == 0 && MEM32(cnt_va) > 0 &&
                hle_call_guest(MEM32(vt4 + 50 * 4), 6, mq) == 0 && MEM32(qn_va) > 0 && MEM32(qb_va) > 0)
                t_host_msg_count = 1;

            if (!wait_recv_guest(dp4, ev, &from, &to, buf_va, 1024, &sz, 200, &t_host_event)) continue;
            if (from == joiner_id && sz == 9 && memcmp(hle_ptr(buf_va), "pong-uni", 9) == 0) got_uni = 1;
            if (from == joiner_id && sz == 9 && memcmp(hle_ptr(buf_va), "pong-all", 9) == 0) got_all = 1;
        }
        hle_free(hle_ptr(cnt_va));
        hle_free(hle_ptr(qn_va));
        hle_free(hle_ptr(qb_va));
        t_host_got_pongs = (got_uni && got_all);

        /* 11. Disable new players via v1 interface, then GetSessionDesc + SetSessionDesc(u1=0x12345678) */
        uint32_t dp1 = MEM32(dp1_out);
        uint32_t vt1 = MEM32(dp1);
        uint32_t en_args[2] = { dp1, 0 /* FALSE */ };
        hle_call_guest(MEM32(vt1 + 10 * 4), 2, en_args);

        uint32_t dsz_va = hle_va(hle_alloc(4));
        MEM32(dsz_va) = 1024;
        uint32_t gd[3] = { dp4, buf_va, dsz_va };
        if (hle_call_guest(MEM32(vt4 + 22 * 4), 3, gd) == 0) {
            MEM32(buf_va + 0x40) = 0x12345678u; /* dwUser1 */
            uint32_t sd_args[3] = { dp4, buf_va, 0 };
            if (hle_call_guest(MEM32(vt4 + 31 * 4), 3, sd_args) == 0) t_host_setdesc = 1;
        }

        /* 12. Wait for DPSYS_DESTROYPLAYERORGROUP from joiner */
        deadline = hle_ticks_ms() + 10000;
        while ((int32_t)(deadline - hle_ticks_ms()) > 0) {
            if (!wait_recv_guest(dp4, ev, &from, &to, buf_va, 1024, &sz, 2000, &t_host_event)) continue;
            if (from == 0 && sz >= 52 && MEM32(buf_va) == 0x0005u && MEM32(buf_va + 8) == joiner_id) {
                t_host_got_destroy = 1;
                break;
            }
        }
    }

    t_join_child_ok = wait_joiner(child);

    /* Close session */
    uint32_t cl[1] = { dp4 };
    hle_call_guest(MEM32(vt4 + 4 * 4), 1, cl);
    eax = 0;
}

/* ---- Joiner guest entry ---- */

static void guest_joiner(void) {
    GUEST_PROLOGUE(VA_JOINER);
    uint32_t out_va = hle_va(hle_alloc(4));
    uint32_t iid_dp4a = guest_alloc_copy(&kIID_DP4A, 16);

    /* Create lobby + compound address pointing at 127.0.0.1:g_port */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, out_va); PUSH32(esp, 0);
    RECOMP_ICALL(V_LobbyCreate);
    uint32_t lb = MEM32(out_va);
    uint32_t addr_size = 0;
    uint32_t addr_va = build_compound_addr_guest(lb, &addr_size);

    /* DirectPlayCreate (#1) -> QueryInterface(IID_IDirectPlay4A) */
    PUSH32(esp, 0); PUSH32(esp, out_va); PUSH32(esp, 0);
    RECOMP_ICALL(V_Create);
    uint32_t dp1 = MEM32(out_va), vt1 = MEM32(dp1);
    PUSH32(esp, out_va); PUSH32(esp, iid_dp4a); PUSH32(esp, dp1);
    RECOMP_ICALL(MEM32(vt1));
    uint32_t dp4 = MEM32(out_va), vt4 = MEM32(dp4);

    /* InitializeConnection with compound address */
    PUSH32(esp, 0); PUSH32(esp, addr_va); PUSH32(esp, dp4);
    RECOMP_ICALL(MEM32(vt4 + 38 * 4));

    /* EnumSessions to discover host */
    g_sd_t want;
    memset(&want, 0, sizeof want);
    want.dwSize = sizeof want;
    want.guidApplication = kAppGuid;
    uint32_t want_va = guest_alloc_copy(&want, sizeof want);
    for (int tries = 0; tries < 10 && !cb_sess_found; tries++) {
        uint32_t es[6] = { dp4, want_va, 300, VA_CB_SESS, 0, 1 /* AVAILABLE */ };
        hle_call_guest(MEM32(vt4 + 13 * 4), 6, es);
    }
    t_join_found = (cb_sess_found > 0);
    if (!t_join_found) { eax = 1; return; }

    /* Open(DPOPEN_JOIN) */
    uint32_t found_va = guest_alloc_copy(&cb_found_sd, sizeof cb_found_sd);
    uint32_t op[3] = { dp4, found_va, 1 /* DPOPEN_JOIN */ };
    t_join_open = (hle_call_guest(MEM32(vt4 + 24 * 4), 3, op) == 0);
    if (!t_join_open) { eax = 1; return; }

    /* EnumPlayers: host's player must already be visible from W_WELCOME */
    uint32_t ep[5] = { dp4, 0, VA_CB_PLAYER, 0, 0 };
    hle_call_guest(MEM32(vt4 + 12 * 4), 5, ep);
    t_join_enum_host = (cb_players_seen == 1 && cb_seen_player_id != 0);

    /* CreateEvent + CreatePlayer("JoinPlayer", ev, "jdata", 6) */
    PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0); PUSH32(esp, 0);
    RECOMP_ICALL(V_CreateEvent);
    uint32_t ev = eax;

    g_dpname_t pnm = { sizeof pnm, 0, hle_guest_strdup("JoinPlayer"), hle_guest_strdup("JoinFormal") };
    uint32_t pnm_va = guest_alloc_copy(&pnm, sizeof pnm);
    uint32_t jdata_va = guest_alloc_copy("jdata", 6);
    uint32_t me_va = hle_va(hle_alloc(4));
    uint32_t cp[7] = { dp4, me_va, pnm_va, ev, jdata_va, 6, 0 };
    t_join_player = (hle_call_guest(MEM32(vt4 + 6 * 4), 7, cp) == 0 && MEM32(me_va) != 0);
    uint32_t me = MEM32(me_va);

    /* Wait for host's "ping-uni" and "ping-all" */
    uint32_t buf_va = hle_va(hle_alloc(1024));
    uint32_t from = 0, to = 0, sz = 0, host_id = 0;
    int got_uni = 0, got_all = 0;
    uint32_t deadline = hle_ticks_ms() + 10000;
    while ((!got_uni || !got_all) && (int32_t)(deadline - hle_ticks_ms()) > 0) {
        if (!wait_recv_guest(dp4, ev, &from, &to, buf_va, 1024, &sz, 1000, &t_join_event)) continue;
        if (from && sz == 9 && memcmp(hle_ptr(buf_va), "ping-uni", 9) == 0) { got_uni = 1; host_id = from; }
        if (from && sz == 9 && memcmp(hle_ptr(buf_va), "ping-all", 9) == 0) { got_all = 1; host_id = from; }
    }
    t_join_got_pings = (got_uni && got_all && host_id != 0);

    if (t_join_got_pings) {
        /* Reply unicast + DPID_ALLPLAYERS */
        uint32_t r1_va = guest_alloc_copy("pong-uni", 9);
        uint32_t r2_va = guest_alloc_copy("pong-all", 9);
        uint32_t s1[6] = { dp4, me, host_id, 0, r1_va, 9 };
        uint32_t s2[6] = { dp4, me, 0, 0, r2_va, 9 };
        hle_call_guest(MEM32(vt4 + 26 * 4), 6, s1);
        hle_call_guest(MEM32(vt4 + 26 * 4), 6, s2);

        /* Wait for DPSYS_SETSESSIONDESC with dwUser1 == 0x12345678 */
        deadline = hle_ticks_ms() + 10000;
        while ((int32_t)(deadline - hle_ticks_ms()) > 0) {
            if (!wait_recv_guest(dp4, ev, &from, &to, buf_va, 1024, &sz, 1000, &t_join_event)) continue;
            if (from == 0 && sz >= 84 && MEM32(buf_va) == 0x0104u && MEM32(buf_va + 4 + 0x40) == 0x12345678u) {
                /* Also confirm GetSessionDesc returns the updated u1 */
                uint32_t dsz_va = hle_va(hle_alloc(4));
                MEM32(dsz_va) = 1024;
                uint32_t gd[3] = { dp4, buf_va, dsz_va };
                if (hle_call_guest(MEM32(vt4 + 22 * 4), 3, gd) == 0 && MEM32(buf_va + 0x40) == 0x12345678u)
                    t_join_got_sdesc = 1;
                break;
            }
        }

        /* Confirm closed session is no longer returned by EnumSessions(AVAILABLE) */
        for (int tries = 0; tries < 5; tries++) {
            cb_sess_found = 0;
            uint32_t es[6] = { dp4, want_va, 200, VA_CB_SESS, 0, 1 /* AVAILABLE */ };
            hle_call_guest(MEM32(vt4 + 13 * 4), 6, es);
            if (!cb_sess_found) break;
        }
        t_join_closed_gone = (cb_sess_found == 0);
    }

    /* DestroyPlayer + Close */
    uint32_t dp_args[2] = { dp4, me };
    hle_call_guest(MEM32(vt4 + 9 * 4), 2, dp_args);
    uint32_t sargs[1] = { 100 };
    hle_call_guest(V_Sleep, 1, sargs);
    uint32_t cl[1] = { dp4 };
    hle_call_guest(MEM32(vt4 + 4 * 4), 1, cl);
    eax = 0;
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = {
    { VA_HOST,      guest_host },
    { VA_JOINER,    guest_joiner },
    { VA_CB_SP,     cb_enum_sp },
    { VA_CB_CONN,   cb_enum_conn },
    { VA_CB_ADDR,   cb_enum_addr },
    { VA_CB_SESS,   cb_enum_sess },
    { VA_CB_PLAYER, cb_enum_players },
};
const uint32_t recomp_dispatch_count = (uint32_t)(sizeof recomp_dispatch_table / sizeof recomp_dispatch_table[0]);

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_self_path = argv[0];

    win32hle_register(win32hle_kernel32);
    win32hle_register(win32hle_ole32);
    win32hle_register(win32hle_dplayx);
    win32hle_register(win32hle_advapi32);

    V_Create      = hle_resolve("dplayx.dll#1");
    V_EnumA       = hle_resolve("dplayx.dll#2");
    V_LobbyCreate = hle_resolve("dplayx.dll#4");
    V_CoCreate    = hle_resolve("CoCreateInstance");
    V_VerSize     = hle_resolve("GetFileVersionInfoSizeA");
    V_VerInfo     = hle_resolve("GetFileVersionInfoA");
    V_VerQuery    = hle_resolve("VerQueryValueA");
    V_CreateEvent = hle_resolve("CreateEventA");
    V_WaitSingle  = hle_resolve("WaitForSingleObject");
    V_Sleep       = hle_resolve("Sleep");

    if (argc >= 3 && strcmp(argv[1], "join") == 0) {
        g_port = (uint16_t)atoi(argv[2]);
        mach_enter();
        guest_joiner();
        mach_leave();
        ok("joiner: EnumSessions found host", t_join_found);
        ok("joiner: Open(DPOPEN_JOIN) connected", t_join_open);
        ok("joiner: EnumPlayers saw host player", t_join_enum_host);
        ok("joiner: CreatePlayer succeeded", t_join_player);
        ok("joiner: received unicast + DPID_ALLPLAYERS", t_join_got_pings);
        ok("joiner: hEvent signaled on receive", t_join_event);
        ok("joiner: received DPSYS_SETSESSIONDESC + GetSessionDesc", t_join_got_sdesc);
        ok("joiner: closed session hidden from EnumSessions(AVAILABLE)", t_join_closed_gone);
        return fails != 0;
    }

    g_port = pick_ephemeral_port();
    ok("dplayx, ole32, kernel32, version shims resolve",
       V_Create && V_EnumA && V_LobbyCreate && V_CoCreate &&
       V_VerSize && V_VerInfo && V_VerQuery && V_CreateEvent && V_WaitSingle && V_Sleep);

    mach_enter();
    guest_host();
    mach_leave();

    ok("dplayx.dll file version 5.3 served", t_ver);
    ok("kernel32.dll file version 5.1 served", t_kver);
    ok("lobby says not lobbied", t_notlobbied);
    ok("WaitForConnectionSettings pops (this, flags)", t_wait_bal);
    ok("CreateCompoundAddress + EnumAddress round-trip IP & port", t_compound_addr);
    ok("DirectPlayEnumerateA advertises DPSPGUID_TCPIP", t_sp_enum);
    ok("CoCreateInstance + QueryInterface preserves vtable per interface", t_qi_clean);
    ok("EnumConnections advertises DPSPGUID_TCPIP", t_conn_enum);
    ok("host: Open(DPOPEN_CREATE) bound TCP/UDP", t_host_open);
    ok("host: CreatePlayer succeeded", t_host_player);
    ok("host: received DPSYS_CREATEPLAYERORGROUP with name & data", t_host_got_joiner);
    ok("host: hEvent signaled on incoming message", t_host_event);
    ok("host: GetMessageCount saw queued message", t_host_msg_count);
    ok("host: received unicast + DPID_ALLPLAYERS replies", t_host_got_pongs);
    ok("host: EnableNewPlayers(FALSE) + SetSessionDesc succeeded", t_host_setdesc);
    ok("host: received DPSYS_DESTROYPLAYERORGROUP", t_host_got_destroy);
    ok("joiner child process passed all checks", t_join_child_ok);

    printf("dplayx_selftest: %s\n", fails ? "FAIL" : "PASS");
    return fails != 0;
}
