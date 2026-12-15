/*
 * dplay1_selftest.c - End-to-end loopback selftest for the DirectPlay 1.0
 * Service Provider (dplay1_sp.c):
 *
 *   - Synthetic module loading for dpwsock.dll and dpsocket.dll via
 *     LoadLibraryA + GetProcAddress("CreateNewDirectPlay");
 *   - Exact __cdecl stack discipline on CreateNewDirectPlay and exact
 *     __stdcall stack pops across the 24-slot inner CImpIDirectPlay vtable;
 *   - Two simultaneous CImpIDirectPlay instances (Host + Joiner) on an
 *     ephemeral loopback TCP port (+ UDP port + 1):
 *       Host Open(CREATE) -> Host CreatePlayer("Vespera") ->
 *       Joiner EnumSessions discovers Host (verifying DP1 callback ABI) ->
 *       Joiner Open(OPEN) -> Joiner CreatePlayer("Pilot2") ->
 *       EnumPlayers + GetPlayerName (incl. DPERR_BUFFERTOOSMALL) ->
 *       Both receive DPSYS_ADDPLAYER (verifying DP1 0x58-byte layout) ->
 *       DPRECEIVE_PEEK + DPERR_BUFFERTOOSMALL + GetMessageCount +
 *       DPERR_NOMESSAGES ->
 *       Bidirectional unicast and DPID_ALLPLAYERS broadcast Send/Receive ->
 *       SetPlayerName propagation + EnableNewPlayers gating ->
 *       DestroyPlayer -> DPSYS_DELETEPLAYER -> Host Close ->
 *       DPSYS_SESSIONLOST -> Joiner Close -> Release to 0.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "win32hle.h"
#include "host.h"

#define DP_OK                    0x00000000u
#define DPERR_BUFFERTOOSMALL     0x8877001Eu
#define DPERR_CANTCREATEPLAYER   0x8877003Cu
#define DPERR_NOMESSAGES         0x887700BEu
#define DPERR_INVALIDPASSWORD    0x88770154u
#define DPOPEN_OPENSESSION       0x00000001u
#define DPOPEN_CREATESESSION     0x00000002u
#define DPESC_TIMEDOUT           0x00000001u
#define DPRECEIVE_ALL            0x00000001u
#define DPRECEIVE_TOPLAYER       0x00000002u
#define DPRECEIVE_PEEK           0x00000008u
#define DPCAPS_ISHOST            0x00000002u
#define DPSYS_ADDPLAYER          0x00000003u
#define DPSYS_DELETEPLAYER       0x00000005u
#define DPSYS_SESSIONLOST        0x00000031u

#define CB_ENUM_SESSIONS_VA      0x00410000u
#define CB_ENUM_PLAYERS_VA       0x00410010u

static int fails;
static void ok(const char *what, int cond) {
    if (!cond) {
        printf("FAIL: %s\n", what);
        fails++;
    }
}

/* ---- Guest callback stubs registered in recomp_dispatch_table ---- */
static int      g_sess_count;
static int      g_sess_timedout;
static uint32_t g_sess_ctx_seen;
static uint8_t  g_sess_desc[0x7C];

/* DirectPlay 1.0 LPDPENUMSESSIONSCALLBACK:
 * BOOL __stdcall cb(LPDPSESSIONDESC lpSDesc, LPVOID lpCtx, LPDWORD lpdwTimeout, DWORD dwFlags) */
static void guest_enum_sessions_cb(void) {
    uint32_t sd_va = A32(0);
    uint32_t ctx = A32(1);
    uint32_t flags = A32(3);
    g_sess_ctx_seen = ctx;
    if (flags == DPESC_TIMEDOUT) {
        g_sess_timedout++;
        RET(0, 4);
    }
    if (sd_va && g_sess_count == 0) {
        memcpy(g_sess_desc, hle_ptr(sd_va), sizeof g_sess_desc);
    }
    g_sess_count++;
    RET(1, 4);
}

static int      g_pl_count;
static uint32_t g_pl_ids[8];
static char     g_pl_short[8][20];
static char     g_pl_long[8][52];
static uint32_t g_pl_flags[8];
static uint32_t g_pl_ctx_seen;

/* DirectPlay 1.0 LPDPENUMPLAYERSCALLBACK:
 * BOOL __stdcall cb(DPID id, LPSTR friendly, LPSTR formal, DWORD flags, LPVOID ctx) */
static void guest_enum_players_cb(void) {
    uint32_t id = A32(0);
    const char *friendly = ASTR(1);
    const char *formal = ASTR(2);
    uint32_t flags = A32(3);
    uint32_t ctx = A32(4);
    g_pl_ctx_seen = ctx;
    if (g_pl_count < 8) {
        g_pl_ids[g_pl_count] = id;
        snprintf(g_pl_short[g_pl_count], sizeof g_pl_short[0], "%s", friendly ? friendly : "");
        snprintf(g_pl_long[g_pl_count], sizeof g_pl_long[0], "%s", formal ? formal : "");
        g_pl_flags[g_pl_count] = flags;
    }
    g_pl_count++;
    RET(1, 5);
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = {
    { CB_ENUM_SESSIONS_VA, guest_enum_sessions_cb },
    { CB_ENUM_PLAYERS_VA,  guest_enum_players_cb },
};
const uint32_t recomp_dispatch_count = 2;

/* Call a shim/vtable slot directly and assert the exact stack pop byte count. */
static uint32_t call_check_pop(uint32_t fn_va, int nargs, const uint32_t *args,
                               int expected_pop_args, const char *label) {
    mach_enter();
    recomp_func_t f = recomp_lookup_import(fn_va);
    if (!f) f = recomp_lookup(fn_va);
    ok(label, f != NULL);
    if (!f) { mach_leave(); return 0; }
    uint32_t esp0 = g_esp;
    for (int i = nargs - 1; i >= 0; i--) PUSH32(g_esp, args[i]);
    PUSH32(g_esp, RECOMP_RETADDR);
    uint32_t esp_entry = g_esp;
    f();
    uint32_t eax = g_eax;
    uint32_t popped = g_esp - esp_entry;
    uint32_t want = 4u + 4u * (uint32_t)expected_pop_args;
    if (popped != want) {
        printf("FAIL: %s stack pop=%u expected=%u\n", label, popped, want);
        fails++;
    }
    g_esp = esp0;
    mach_leave();
    return eax;
}

static uint32_t vcall(uint32_t obj, int slot, int nargs, const uint32_t *args, const char *label) {
    uint32_t vt = MEM32(obj);
    uint32_t fn = MEM32(vt + 4u * (uint32_t)slot);
    uint32_t all[8];
    all[0] = obj;
    for (int i = 0; i < nargs; i++) all[1 + i] = args[i];
    return call_check_pop(fn, nargs + 1, all, nargs + 1, label);
}

/* Find an ephemeral port P where both TCP P and UDP P+1 are free. */
static uint16_t pick_ephemeral_port(void) {
    for (int attempt = 0; attempt < 64; attempt++) {
        int ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ts < 0) return 0;
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (bind(ts, (struct sockaddr *)&a, sizeof a) != 0) { close(ts); continue; }
        socklen_t al = sizeof a;
        if (getsockname(ts, (struct sockaddr *)&a, &al) != 0) { close(ts); continue; }
        uint16_t p = ntohs(a.sin_port);
        if (p == 0 || p >= 65534) { close(ts); continue; }
        int us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (us < 0) { close(ts); continue; }
        struct sockaddr_in ua = a;
        ua.sin_port = htons((uint16_t)(p + 1u));
        int ok_udp = (bind(us, (struct sockaddr *)&ua, sizeof ua) == 0);
        close(us);
        close(ts);
        if (ok_udp) return p;
    }
    return 0;
}

static uint32_t wait_recv(uint32_t obj, uint32_t from_va, uint32_t to_va, uint32_t flags,
                          uint32_t buf_va, uint32_t sz_va, uint32_t cap, int timeout_ms) {
    for (int elapsed = 0; elapsed < timeout_ms; elapsed += 10) {
        MEM32(sz_va) = cap;
        uint32_t a[5] = { from_va, to_va, flags, buf_va, sz_va };
        uint32_t hr = vcall(obj, 18, 5, a, "Receive");
        if (hr != DPERR_NOMESSAGES) return hr;
        usleep(10000);
    }
    return DPERR_NOMESSAGES;
}

int main(void) {
    recomp_host_init();
    hle_dplay1_register();

    uint16_t port = pick_ephemeral_port();
    ok("picked ephemeral port pair", port != 0);
    if (!port) return 1;
    unsetenv("HB_MP_BIND");
    hle_dplay1_set_bind(NULL);
    hle_dplay1_set_config("127.0.0.1", port);

    /* 1. Verify synthetic module LoadLibraryA + GetProcAddress for dpwsock.dll and dpsocket.dll */
    uint32_t s_dpwsock = hle_guest_strdup(".\\system\\dpwsock.dll");
    uint32_t s_dpsock  = hle_guest_strdup(".\\system\\dpsocket.dll");
    uint32_t s_proc    = hle_guest_strdup("CreateNewDirectPlay");
    uint32_t ll_va = hle_resolve("LoadLibraryA");
    uint32_t gpa_va = hle_resolve("GetProcAddress");
    uint32_t h_wsock = hle_call_guest(ll_va, 1, &s_dpwsock);
    uint32_t h_sock  = hle_call_guest(ll_va, 1, &s_dpsock);
    ok("LoadLibraryA(dpwsock.dll) succeeds", h_wsock != 0);
    ok("LoadLibraryA(dpsocket.dll) succeeds", h_sock != 0);
    uint32_t gpa_a1[2] = { h_wsock, s_proc };
    uint32_t gpa_a2[2] = { h_sock, s_proc };
    uint32_t create_fn = hle_call_guest(gpa_va, 2, gpa_a1);
    uint32_t create_fn2 = hle_call_guest(gpa_va, 2, gpa_a2);
    ok("GetProcAddress(dpwsock, CreateNewDirectPlay)", create_fn != 0);
    ok("GetProcAddress(dpsocket, CreateNewDirectPlay)", create_fn2 == create_fn);

    /* 2. Instantiate Host and Joiner via __cdecl CreateNewDirectPlay (must pop 0 args!) */
    uint8_t *app_guid = (uint8_t *)hle_alloc(16);
    for (int i = 0; i < 16; i++) app_guid[i] = (uint8_t)(0xA0 + i);
    uint32_t guid_va = hle_va(app_guid);
    uint32_t host   = call_check_pop(create_fn, 1, &guid_va, 0, "CreateNewDirectPlay(host) cdecl");
    uint32_t joiner = call_check_pop(create_fn, 1, &guid_va, 0, "CreateNewDirectPlay(joiner) cdecl");
    ok("host and joiner distinct COM objects", host != 0 && joiner != 0 && host != joiner);

    /* 3. Host Open(DPOPEN_CREATESESSION) */
    uint8_t *host_sd = (uint8_t *)hle_alloc(0x7C);
    uint32_t host_sd_va = hle_va(host_sd);
    MEM32(host_sd_va + 0x00) = 0x7Cu;
    memcpy(host_sd + 0x04, app_guid, 16);
    MEM32(host_sd_va + 0x18) = 8u; /* dwMaxPlayers */
    MEM32(host_sd_va + 0x20) = DPOPEN_CREATESESSION;
    snprintf((char *)(host_sd + 0x24), 32, "Hellbender Arena");
    uint32_t open_a[2] = { host_sd_va, 0 };
    ok("Host Open(CREATE) == DP_OK", vcall(host, 17, 2, open_a, "Host Open") == DP_OK);
    uint32_t host_session_id = MEM32(host_sd_va + 0x14);
    ok("Host assigned non-zero dwSession", host_session_id != 0);
    {
        uint32_t listen_ip = 0; uint16_t listen_port = 0;
        ok("Default listen socket binds 127.0.0.1 (getsockname == 127.0.0.1)",
           hle_dplay1_get_listen_addr(&listen_ip, &listen_port) == 1 &&
           listen_ip == htonl(INADDR_LOOPBACK) && listen_port == port);
    }

    /* Verify Host GetCaps reports DPCAPS_ISHOST */
    uint8_t *caps = (uint8_t *)hle_alloc(0x1C);
    uint32_t caps_va = hle_va(caps);
    MEM32(caps_va) = 0x1Cu;
    ok("Host GetCaps == DP_OK", vcall(host, 12, 1, &caps_va, "Host GetCaps") == DP_OK);
    ok("Host GetCaps DPCAPS_ISHOST set", (MEM32(caps_va + 4) & DPCAPS_ISHOST) != 0);

    /* 4. Host CreatePlayer("Vespera", "Vespera Commander") */
    uint32_t host_pid_va = hle_va(hle_alloc(4));
    uint32_t host_ev_va  = hle_va(hle_alloc(4));
    uint32_t s_vesp_s = hle_guest_strdup("Vespera");
    uint32_t s_vesp_l = hle_guest_strdup("Vespera Commander");
    uint32_t cp_h[5] = { host_pid_va, s_vesp_s, s_vesp_l, host_ev_va, 1u };
    ok("Host CreatePlayer(Vespera) == DP_OK", vcall(host, 5, 5, cp_h, "Host CreatePlayer") == DP_OK);
    uint32_t host_pid = MEM32(host_pid_va);
    ok("Host player id non-zero and event created", host_pid != 0 && MEM32(host_ev_va) != 0);

    /* 5. Joiner EnumSessions discovers Host over UDP (port + 1) */
    uint8_t *enum_sd = (uint8_t *)hle_alloc(0x7C);
    uint32_t enum_sd_va = hle_va(enum_sd);
    MEM32(enum_sd_va + 0x00) = 0x7Cu;
    memcpy(enum_sd + 0x04, app_guid, 16);
    uint32_t es_a[5] = { enum_sd_va, 500u, CB_ENUM_SESSIONS_VA, 0x12345678u, 0x1u };
    ok("Joiner EnumSessions == DP_OK", vcall(joiner, 11, 5, es_a, "Joiner EnumSessions") == DP_OK);
    ok("Joiner discovered 1 session", g_sess_count == 1);
    ok("Joiner callback got DPESC_TIMEDOUT", g_sess_timedout == 1);
    ok("Joiner callback got exact context", g_sess_ctx_seen == 0x12345678u);
    uint32_t disc_sess_id = 0;
    memcpy(&disc_sess_id, g_sess_desc + 0x14, 4);
    ok("Discovered dwSession matches Host", disc_sess_id == host_session_id);
    ok("Discovered session name matches", strcmp((const char *)(g_sess_desc + 0x24), "Hellbender Arena") == 0);

    /* 6. Joiner Open(DPOPEN_OPENSESSION) using discovered session desc */
    uint8_t *join_sd = (uint8_t *)hle_alloc(0x7C);
    uint32_t join_sd_va = hle_va(join_sd);
    memcpy(join_sd, g_sess_desc, 0x7C);
    MEM32(join_sd_va + 0x20) = DPOPEN_OPENSESSION;
    uint32_t jopen_a[2] = { join_sd_va, 0 };
    ok("Joiner Open(OPEN) == DP_OK", vcall(joiner, 17, 2, jopen_a, "Joiner Open") == DP_OK);

    /* 7. Joiner CreatePlayer("Pilot2", "Pilot Two") */
    uint32_t join_pid_va = hle_va(hle_alloc(4));
    uint32_t join_ev_va  = hle_va(hle_alloc(4));
    uint32_t s_p2_s = hle_guest_strdup("Pilot2");
    uint32_t s_p2_l = hle_guest_strdup("Pilot Two");
    uint32_t cp_j[5] = { join_pid_va, s_p2_s, s_p2_l, join_ev_va, 1u };
    ok("Joiner CreatePlayer(Pilot2) == DP_OK", vcall(joiner, 5, 5, cp_j, "Joiner CreatePlayer") == DP_OK);
    uint32_t join_pid = MEM32(join_pid_va);
    ok("Joiner player id distinct from Host", join_pid != 0 && join_pid != host_pid);

    /* 8. Both Host and Joiner receive DPSYS_ADDPLAYER.
     * Pass host_pid_va / join_pid_va directly as lpidTo (matching Hellbender's
     * &g_myPlayerId pattern at 0x49b1e1) to verify system messages (m->to == 0)
     * NEVER clobber the caller's player ID! */
    uint32_t from_va = hle_va(hle_alloc(4));
    uint32_t sz_va   = hle_va(hle_alloc(4));
    uint8_t *buf     = (uint8_t *)hle_alloc(256);
    uint32_t buf_va  = hle_va(buf);

    /* Host receives DPSYS_ADDPLAYER for Pilot2 using &host_pid directly */
    uint32_t hr = wait_recv(host, from_va, host_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Host received DPSYS_ADDPLAYER", hr == DP_OK);
    ok("Host ADDPLAYER preserved &host_pid (not clobbered to 0)", MEM32(host_pid_va) == host_pid);
    ok("Host ADDPLAYER from==0, size==0x58", MEM32(from_va) == 0 && MEM32(sz_va) == 0x58u);
    ok("Host ADDPLAYER dwType==3, playerType==1, id==join_pid",
       MEM32(buf_va) == DPSYS_ADDPLAYER && MEM32(buf_va + 4) == 1u && MEM32(buf_va + 8) == join_pid);
    ok("Host ADDPLAYER shortName==Pilot2, longName==Pilot Two",
       strcmp((const char *)(buf + 0x40), "Pilot2") == 0 &&
       strcmp((const char *)(buf + 0x0C), "Pilot Two") == 0);

    /* Joiner receives DPSYS_ADDPLAYER for Vespera (with PEEK + BUFFERTOOSMALL verification first!) */
    uint32_t cnt_va = hle_va(hle_alloc(4));
    uint32_t mc_a[2] = { join_pid, cnt_va };
    ok("Joiner GetMessageCount == DP_OK", vcall(joiner, 13, 2, mc_a, "GetMessageCount") == DP_OK);
    ok("Joiner has >= 1 queued message", MEM32(cnt_va) >= 1u);

    MEM32(sz_va) = 4u;
    uint32_t small_a[5] = { from_va, join_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va };
    ok("Receive too-small returns DPERR_BUFFERTOOSMALL + required size",
       vcall(joiner, 18, 5, small_a, "Receive small") == DPERR_BUFFERTOOSMALL && MEM32(sz_va) == 0x58u);
    ok("Receive too-small preserved &join_pid", MEM32(join_pid_va) == join_pid);

    MEM32(sz_va) = 256u;
    uint32_t peek_a[5] = { from_va, join_pid_va, DPRECEIVE_TOPLAYER | DPRECEIVE_PEEK, buf_va, sz_va };
    ok("Receive PEEK succeeds", vcall(joiner, 18, 5, peek_a, "Receive peek") == DP_OK);
    ok("PEEK preserved &join_pid (not clobbered to 0)", MEM32(join_pid_va) == join_pid);
    ok("PEEK saw DPSYS_ADDPLAYER for Vespera",
       MEM32(buf_va) == DPSYS_ADDPLAYER && MEM32(buf_va + 8) == host_pid);

    /* Real consume after PEEK using &join_pid directly */
    hr = wait_recv(joiner, from_va, join_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Joiner consumed DPSYS_ADDPLAYER after PEEK", hr == DP_OK);
    ok("Joiner ADDPLAYER preserved &join_pid (not clobbered to 0)", MEM32(join_pid_va) == join_pid);
    ok("Joiner ADDPLAYER shortName==Vespera, longName==Vespera Commander",
       strcmp((const char *)(buf + 0x40), "Vespera") == 0 &&
       strcmp((const char *)(buf + 0x0C), "Vespera Commander") == 0);

    /* Queue is now empty -> DPERR_NOMESSAGES */
    MEM32(sz_va) = 256u;
    uint32_t empty_a[5] = { from_va, join_pid_va, DPRECEIVE_ALL, buf_va, sz_va };
    ok("Joiner Receive empty == DPERR_NOMESSAGES",
       vcall(joiner, 18, 5, empty_a, "Receive empty") == DPERR_NOMESSAGES);

    /* 9. EnumPlayers + GetPlayerName */
    g_pl_count = 0;
    uint32_t ep_a[4] = { host_session_id, CB_ENUM_PLAYERS_VA, 0xCAFEBABEu, 0 };
    ok("Joiner EnumPlayers == DP_OK", vcall(joiner, 10, 4, ep_a, "EnumPlayers") == DP_OK);
    ok("Joiner EnumPlayers found 2 players with Host first",
       g_pl_count == 2 && g_pl_ids[0] == host_pid && g_pl_ids[1] == join_pid &&
       strcmp(g_pl_short[0], "Vespera") == 0 && strcmp(g_pl_short[1], "Pilot2") == 0 &&
       g_pl_ctx_seen == 0xCAFEBABEu);

    uint32_t fbuf_va = hle_va(hle_alloc(32)), flen_va = hle_va(hle_alloc(4));
    uint32_t lbuf_va = hle_va(hle_alloc(64)), llen_va = hle_va(hle_alloc(4));
    MEM32(flen_va) = 32u;
    MEM32(llen_va) = 64u;
    uint32_t gpn_a[5] = { host_pid, fbuf_va, flen_va, lbuf_va, llen_va };
    ok("Joiner GetPlayerName(Vespera) == DP_OK",
       vcall(joiner, 15, 5, gpn_a, "GetPlayerName") == DP_OK &&
       strcmp((const char *)hle_ptr(fbuf_va), "Vespera") == 0 &&
       strcmp((const char *)hle_ptr(lbuf_va), "Vespera Commander") == 0);

    /* 10. Bidirectional Send/Receive using MEM32(host_pid_va) & MEM32(join_pid_va) directly
     * without restoring them (Hellbender regression check!). */
    const char *msg1 = "HELLO_FROM_VESPERA";
    uint32_t m1_va = hle_guest_strdup(msg1);
    uint32_t s1_a[5] = { MEM32(host_pid_va), MEM32(join_pid_va), 1u, m1_va, (uint32_t)strlen(msg1) + 1u };
    ok("Host unicast Send == DP_OK", vcall(host, 22, 5, s1_a, "Host Send unicast") == DP_OK);
    hr = wait_recv(joiner, from_va, join_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Joiner received Host unicast",
       hr == DP_OK && MEM32(from_va) == host_pid && MEM32(join_pid_va) == join_pid &&
       strcmp((const char *)buf, msg1) == 0);

    /* Unicast Joiner -> Host */
    const char *msg2 = "ACK_FROM_PILOT2";
    uint32_t m2_va = hle_guest_strdup(msg2);
    uint32_t s2_a[5] = { MEM32(join_pid_va), MEM32(host_pid_va), 1u, m2_va, (uint32_t)strlen(msg2) + 1u };
    ok("Joiner unicast Send == DP_OK", vcall(joiner, 22, 5, s2_a, "Joiner Send unicast") == DP_OK);
    hr = wait_recv(host, from_va, host_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Host received Joiner unicast",
       hr == DP_OK && MEM32(from_va) == join_pid && MEM32(host_pid_va) == host_pid &&
       strcmp((const char *)buf, msg2) == 0);

    /* Broadcast Host -> DPID_ALLPLAYERS (0) */
    const char *msg3 = "BROADCAST_HOST_LAUNCH";
    uint32_t m3_va = hle_guest_strdup(msg3);
    uint32_t s3_a[5] = { MEM32(host_pid_va), 0u, 4u, m3_va, (uint32_t)strlen(msg3) + 1u };
    ok("Host broadcast Send == DP_OK", vcall(host, 22, 5, s3_a, "Host Send bcast") == DP_OK);
    hr = wait_recv(joiner, from_va, join_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Joiner received Host broadcast",
       hr == DP_OK && MEM32(from_va) == host_pid && MEM32(join_pid_va) == join_pid &&
       strcmp((const char *)buf, msg3) == 0);
    /* Host should NOT receive its own broadcast */
    MEM32(sz_va) = 256u;
    uint32_t host_empty_a[5] = { from_va, host_pid_va, DPRECEIVE_ALL, buf_va, sz_va };
    ok("Host does not self-echo broadcast",
       vcall(host, 18, 5, host_empty_a, "Host no self-echo") == DPERR_NOMESSAGES);

    /* Broadcast Joiner -> DPID_ALLPLAYERS (0) */
    const char *msg4 = "BROADCAST_PILOT2_READY";
    uint32_t m4_va = hle_guest_strdup(msg4);
    uint32_t s4_a[5] = { MEM32(join_pid_va), 0u, 4u, m4_va, (uint32_t)strlen(msg4) + 1u };
    ok("Joiner broadcast Send == DP_OK", vcall(joiner, 22, 5, s4_a, "Joiner Send bcast") == DP_OK);
    hr = wait_recv(host, from_va, host_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Host received Joiner broadcast",
       hr == DP_OK && MEM32(from_va) == join_pid && MEM32(host_pid_va) == host_pid &&
       strcmp((const char *)buf, msg4) == 0);

    /* 11. SetPlayerName + EnableNewPlayers */
    uint32_t s_new_s = hle_guest_strdup("Ace2");
    uint32_t s_new_l = hle_guest_strdup("Ace Wingman");
    uint32_t spn_a[4] = { join_pid, s_new_s, s_new_l, 1u };
    ok("Joiner SetPlayerName == DP_OK", vcall(joiner, 23, 4, spn_a, "SetPlayerName") == DP_OK);
    int name_synced = 0;
    for (int i = 0; i < 100; i++) {
        MEM32(flen_va) = 32u;
        MEM32(llen_va) = 64u;
        uint32_t gpn2[5] = { join_pid, fbuf_va, flen_va, lbuf_va, llen_va };
        if (vcall(host, 15, 5, gpn2, "Host GetPlayerName") == DP_OK &&
            strcmp((const char *)hle_ptr(fbuf_va), "Ace2") == 0) {
            name_synced = 1;
            break;
        }
        usleep(10000);
    }
    ok("Host observed SetPlayerName update", name_synced);

    uint32_t en_off = 0u, en_on = 1u;
    ok("Host EnableNewPlayers(0) == DP_OK", vcall(host, 8, 1, &en_off, "EnableNewPlayers(0)") == DP_OK);
    uint32_t tmp_pid_va = hle_va(hle_alloc(4));
    uint32_t cp_deny[5] = { tmp_pid_va, s_new_s, s_new_l, 0, 1u };
    ok("Host CreatePlayer rejected while disabled",
       vcall(host, 5, 5, cp_deny, "CreatePlayer disabled") == DPERR_CANTCREATEPLAYER);
    ok("Host EnableNewPlayers(1) == DP_OK", vcall(host, 8, 1, &en_on, "EnableNewPlayers(1)") == DP_OK);

    /* 12. DestroyPlayer -> Host receives DPSYS_DELETEPLAYER (preserving &host_pid!) */
    uint32_t dp_a[2] = { join_pid, 1u };
    ok("Joiner DestroyPlayer == DP_OK", vcall(joiner, 7, 2, dp_a, "Joiner DestroyPlayer") == DP_OK);
    hr = wait_recv(host, from_va, host_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
    ok("Host received DPSYS_DELETEPLAYER",
       hr == DP_OK && MEM32(from_va) == 0 && MEM32(sz_va) == 8u &&
       MEM32(buf_va) == DPSYS_DELETEPLAYER && MEM32(buf_va + 4) == join_pid);
    ok("Host DELETEPLAYER preserved &host_pid", MEM32(host_pid_va) == host_pid);

    /* 13. Host Close -> Joiner receives DPSYS_SESSIONLOST (preserving &join_pid even under DPRECEIVE_ALL!) */
    uint32_t close_flag = 0u;
    ok("Host Close == DP_OK", vcall(host, 4, 1, &close_flag, "Host Close") == DP_OK);
    int got_lost = 0;
    for (int step = 0; step < 4; step++) {
        hr = wait_recv(joiner, from_va, join_pid_va, DPRECEIVE_ALL, buf_va, sz_va, 256, 2000);
        if (hr != DP_OK) break;
        ok("Joiner DPRECEIVE_ALL preserved &join_pid", MEM32(join_pid_va) == join_pid);
        if (MEM32(from_va) == 0 && MEM32(buf_va) == DPSYS_SESSIONLOST) {
            got_lost = 1;
            break;
        }
    }
    ok("Joiner received DPSYS_SESSIONLOST after Host Close", got_lost);

    ok("Joiner Close == DP_OK", vcall(joiner, 4, 1, &close_flag, "Joiner Close") == DP_OK);
    ok("Host Release == 0", vcall(host, 2, 0, NULL, "Host Release") == 0);
    ok("Joiner Release == 0", vcall(joiner, 2, 0, NULL, "Joiner Release") == 0);

    /* 14. Security hardening verification:
     *   (i)   DP1A discovery reply zeroes password; Open(JOIN) rejects bad/missing
     *         password with DPERR_INVALIDPASSWORD (0x88770154) and accepts match;
     *   (ii)  Host rejects spoofed from_id on DP1_W_DATA and DP1_W_DEL_PLAYER;
     *   (iii) Non-NUL-terminated wire strings are safely NUL-terminated;
     *   (iv)  Explicit opt-in hle_dplay1_set_bind("0.0.0.0") binds INADDR_ANY. */
    {
        uint16_t port2 = pick_ephemeral_port();
        ok("picked ephemeral port pair for security tests", port2 != 0);
        hle_dplay1_set_bind(NULL);
        hle_dplay1_set_config("127.0.0.1", port2);

        uint32_t shost   = call_check_pop(create_fn, 1, &guid_va, 0, "CreateNewDirectPlay(shost)");
        uint32_t sjoiner = call_check_pop(create_fn, 1, &guid_va, 0, "CreateNewDirectPlay(sjoiner)");
        ok("sec host and joiner created", shost != 0 && sjoiner != 0);

        memset(host_sd, 0, 0x7C);
        MEM32(host_sd_va + 0x00) = 0x7Cu;
        memcpy(host_sd + 0x04, app_guid, 16);
        MEM32(host_sd_va + 0x18) = 8u;
        MEM32(host_sd_va + 0x20) = DPOPEN_CREATESESSION;
        snprintf((char *)(host_sd + 0x24), 32, "Secured Arena");
        snprintf((char *)(host_sd + 0x68), 16, "S3cr3t!");
        ok("Secured Host Open(CREATE) == DP_OK", vcall(shost, 17, 2, open_a, "Sec Host Open") == DP_OK);

        uint32_t sh_pid_va = hle_va(hle_alloc(4));
        uint32_t sh_cp[5] = { sh_pid_va, s_vesp_s, s_vesp_l, 0, 1u };
        ok("Secured Host CreatePlayer == DP_OK", vcall(shost, 5, 5, sh_cp, "Sec Host CreatePlayer") == DP_OK);
        uint32_t sh_pid = MEM32(sh_pid_va);

        /* (i-a) Raw UDP DP1Q -> DP1A must have ALL 16 bytes of szPassword zeroed! */
        int ufd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        ok("raw UDP probe socket created", ufd >= 0);
        if (ufd >= 0) {
            struct timeval tv = { 1, 0 };
            setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            uint8_t q[24];
            memset(q, 0, sizeof q);
            memcpy(q, "DP1Q", 4);
            uint32_t ver = 1;
            memcpy(q + 4, &ver, 4);
            memcpy(q + 8, app_guid, 16);
            struct sockaddr_in dst;
            memset(&dst, 0, sizeof dst);
            dst.sin_family = AF_INET;
            dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            dst.sin_port = htons((uint16_t)(port2 + 1u));
            (void)sendto(ufd, q, sizeof q, 0, (struct sockaddr *)&dst, sizeof dst);
            uint8_t rep[136];
            memset(rep, 0xAA, sizeof rep);
            ssize_t rr = recvfrom(ufd, rep, sizeof rep, 0, NULL, NULL);
            close(ufd);
            int pw_zero = 1;
            for (int k = 0; k < 16; k++) if (rep[12 + 0x68 + k] != 0) pw_zero = 0;
            ok("DP1A UDP discovery reply does NOT leak szPassword",
               rr == 136 && memcmp(rep, "DP1A", 4) == 0 && pw_zero);
        }

        /* (i-b) EnumSessions + wrong/empty password rejected with DPERR_INVALIDPASSWORD */
        g_sess_count = 0; g_sess_timedout = 0;
        memset(g_sess_desc, 0xCC, sizeof g_sess_desc);
        ok("Secured EnumSessions == DP_OK", vcall(sjoiner, 11, 5, es_a, "Sec EnumSessions") == DP_OK);
        ok("Secured EnumSessions discovered 1 session with empty password",
           g_sess_count == 1 && g_sess_desc[0x68] == 0);

        memcpy(join_sd, g_sess_desc, 0x7C);
        MEM32(join_sd_va + 0x20) = DPOPEN_OPENSESSION;
        memset(join_sd + 0x68, 0, 16);
        ok("Join with empty password rejected with DPERR_INVALIDPASSWORD",
           vcall(sjoiner, 17, 2, jopen_a, "Sec Join empty pw") == DPERR_INVALIDPASSWORD);

        snprintf((char *)(join_sd + 0x68), 16, "WrongPass");
        ok("Join with wrong password rejected with DPERR_INVALIDPASSWORD",
           vcall(sjoiner, 17, 2, jopen_a, "Sec Join wrong pw") == DPERR_INVALIDPASSWORD);

        /* (i-c) Right password succeeds */
        snprintf((char *)(join_sd + 0x68), 16, "S3cr3t!");
        ok("Join with matching password == DP_OK",
           vcall(sjoiner, 17, 2, jopen_a, "Sec Join right pw") == DP_OK);
        ok("Sec Joiner Close == DP_OK", vcall(sjoiner, 4, 1, &close_flag, "Sec Joiner Close") == DP_OK);

        /* (ii) & (iii) Raw TCP peer: non-NUL-terminated player name + spoofed from_id */
        int rfd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ok("raw TCP socket created", rfd >= 0);
        if (rfd >= 0) {
            struct sockaddr_in sa;
            memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET;
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sa.sin_port = htons(port2);
            ok("raw TCP connected to secured host", connect(rfd, (struct sockaddr *)&sa, sizeof sa) == 0);

            /* Send DP1_W_HELLO with valid password */
            struct { uint32_t len, type, from, to; uint8_t guid[16]; char pw[16]; } hello;
            memset(&hello, 0, sizeof hello);
            hello.len = 32; hello.type = 1; hello.from = 0; hello.to = 0;
            memcpy(hello.guid, app_guid, 16);
            snprintf(hello.pw, sizeof hello.pw, "S3cr3t!");
            ok("raw HELLO sent", send(rfd, &hello, sizeof hello, 0) == (ssize_t)sizeof hello);

            uint32_t whdr[4] = { 0 };
            ssize_t hr_n = recv(rfd, whdr, sizeof whdr, MSG_WAITALL);
            ok("raw client received DP1_W_WELCOME", hr_n == 16 && whdr[1] == 2u && whdr[2] >= 2u);
            uint32_t raw_node = whdr[2];
            if (whdr[0] > 0 && whdr[0] <= 65536) {
                uint8_t *dump = (uint8_t *)malloc(whdr[0]);
                if (dump) { (void)recv(rfd, dump, whdr[0], MSG_WAITALL); free(dump); }
            }

            /* (iii) Send DP1_W_ADD_PLAYER with non-NUL-terminated 20-byte short & 52-byte long names */
            struct { uint32_t len, type, from, to; uint32_t dpid, is_p; char sn[20]; char ln[52]; } addf;
            uint32_t raw_pid = (raw_node << 16) | 1u;
            addf.len = 80; addf.type = 3; addf.from = raw_pid; addf.to = 0;
            addf.dpid = raw_pid; addf.is_p = 1;
            memset(addf.sn, 'X', 20);  /* intentionally NO NUL terminator! */
            memset(addf.ln, 'Y', 52);  /* intentionally NO NUL terminator! */
            ok("raw unterminated ADD_PLAYER sent", send(rfd, &addf, sizeof addf, 0) == (ssize_t)sizeof addf);

            uint32_t rhr = wait_recv(shost, from_va, sh_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
            ok("Host NUL-terminated wire short/long player names safely",
               rhr == DP_OK && MEM32(buf_va) == DPSYS_ADDPLAYER && MEM32(buf_va + 8) == raw_pid &&
               buf[0x40 + 19] == 0 && strlen((const char *)(buf + 0x40)) == 19 &&
               buf[0x0C + 51] == 0 && strlen((const char *)(buf + 0x0C)) == 51);

            /* (ii-a) Spoofed DP1_W_DATA claiming from_id == sh_pid (host's player!) must be DROPPED */
            struct { uint32_t len, type, from, to; char data[16]; } df;
            memset(&df, 0, sizeof df);
            df.len = 13; df.type = 8; df.from = sh_pid; df.to = 0;
            memcpy(df.data, "SPOOFED_HOST", 13);
            (void)send(rfd, &df, 16 + 13, 0);

            /* Also spoofed DP1_W_DATA with bogus nonexistent player ID from another node */
            df.from = 0x00090001u;
            memcpy(df.data, "SPOOFED_FAKE", 13);
            (void)send(rfd, &df, 16 + 13, 0);

            /* (ii-b) Spoofed DP1_W_DEL_PLAYER attempting to delete sh_pid (host's player!) must be DROPPED */
            uint32_t del_spoof[4] = { 0, 4u /* DP1_W_DEL_PLAYER */, sh_pid, 1u };
            (void)send(rfd, del_spoof, sizeof del_spoof, 0);

            /* Follow with legitimate DP1_W_DATA from raw_pid so we synchronize deterministically */
            df.len = 15; df.type = 8; df.from = raw_pid; df.to = sh_pid;
            memcpy(df.data, "LEGIT_SENTINEL", 15);
            (void)send(rfd, &df, 16 + 15, 0);

            rhr = wait_recv(shost, from_va, sh_pid_va, DPRECEIVE_TOPLAYER, buf_va, sz_va, 256, 2000);
            ok("Host dropped spoofed DP1_W_DATA & DP1_W_DEL_PLAYER and delivered only LEGIT_SENTINEL",
               rhr == DP_OK && MEM32(from_va) == raw_pid && strcmp((const char *)buf, "LEGIT_SENTINEL") == 0);

            /* Confirm sh_pid is still alive on Host */
            MEM32(flen_va) = 32u; MEM32(llen_va) = 64u;
            uint32_t gpn_sh[5] = { sh_pid, fbuf_va, flen_va, lbuf_va, llen_va };
            ok("Host player survived spoofed DP1_W_DEL_PLAYER",
               vcall(shost, 15, 5, gpn_sh, "Host GetPlayerName after spoof") == DP_OK &&
               strcmp((const char *)hle_ptr(fbuf_va), "Vespera") == 0);

            close(rfd);
        }

        ok("Sec Host Close == DP_OK", vcall(shost, 4, 1, &close_flag, "Sec Host Close") == DP_OK);

        /* (iv) Explicit opt-in hle_dplay1_set_bind("0.0.0.0") binds INADDR_ANY */
        uint16_t port3 = pick_ephemeral_port();
        hle_dplay1_set_bind("0.0.0.0");
        hle_dplay1_set_config("127.0.0.1", port3);
        memset(host_sd, 0, 0x7C);
        MEM32(host_sd_va + 0x00) = 0x7Cu;
        memcpy(host_sd + 0x04, app_guid, 16);
        MEM32(host_sd_va + 0x18) = 8u;
        MEM32(host_sd_va + 0x20) = DPOPEN_CREATESESSION;
        ok("Opt-in 0.0.0.0 Host Open(CREATE) == DP_OK", vcall(shost, 17, 2, open_a, "Opt-in 0.0.0.0 Open") == DP_OK);
        uint32_t lan_ip = 0xFFFFFFFFu; uint16_t lan_port = 0;
        ok("hle_dplay1_set_bind(0.0.0.0) binds INADDR_ANY (getsockname == 0.0.0.0)",
           hle_dplay1_get_listen_addr(&lan_ip, &lan_port) == 1 &&
           lan_ip == htonl(INADDR_ANY) && lan_port == port3);
        ok("Opt-in Host Close == DP_OK", vcall(shost, 4, 1, &close_flag, "Opt-in Host Close") == DP_OK);
        hle_dplay1_set_bind(NULL);

        ok("Sec Host Release == 0", vcall(shost, 2, 0, NULL, "Sec Host Release") == 0);
        ok("Sec Joiner Release == 0", vcall(sjoiner, 2, 0, NULL, "Sec Joiner Release") == 0);
    }

    printf(fails ? "dplay1_selftest: %d failed\n" : "dplay1_selftest: ok\n", fails);
    return fails != 0;
}
