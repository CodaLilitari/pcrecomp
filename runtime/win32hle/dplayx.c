/*
 * dplayx.c - DirectPlay over TCP/IP on the LAN for win32hle.
 *
 * Implements IDirectPlay (v1), IDirectPlay2/3/4 (A and W), and
 * IDirectPlayLobby/2/3 (A and W) plus DirectPlayCreate, DirectPlayEnumerateA/W,
 * DirectPlayLobbyCreateA/W, and COM CoCreateInstance(CLSID_DirectPlay /
 * CLSID_DirectPlayLobby). Portable across 32-bit flat, 64-bit HLE_BASED=1,
 * Linux, macOS, and Windows (MinGW-w64) via POSIX/Winsock2 sockets and
 * pthreads.
 *
 * Wire topology (learned from runtime/native32/dplay32.c):
 *   Star over TCP: host (node 1) listens on PCRECOMP_DPLAY_PORT (default 47700)
 *   and answers UDP discovery queries on the same port. Each joiner gets node
 *   2..17; DPIDs are (node << 16) | seq so every node allocates its own player
 *   and group IDs without round-tripping. The host relays membership changes
 *   and data packets to all other nodes, generating DirectPlay system messages
 *   (DPSYS_CREATEPLAYERORGROUP, DPSYS_DESTROYPLAYERORGROUP, DPSYS_SETSESSIONDESC,
 *   DPSYS_SETPLAYERORGROUPNAME, DPSYS_SETPLAYERORGROUPDATA, DPSYS_SESSIONLOST,
 *   DPSYS_ADDPLAYERTOGROUP, DPSYS_DELETEPLAYERFROMGROUP).
 *
 * Environment variables:
 *   PCRECOMP_DPLAY_PORT  - TCP/UDP port (default 47700; overridden by DPAID_INetPort)
 *   PCRECOMP_DPLAY_HOST  - comma/semicolon/space-separated host[:port] targets
 *                          queried in EnumSessions alongside LAN broadcast + 127.0.0.1
 *   HLE_DPTRACE=1 / PCRECOMP_DPLOG=1 - diagnostic tracing to stderr
 */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <pthread.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <unistd.h>
typedef SOCKET dp_sock_t;
typedef int dp_socklen_t;
#define DP_INVALID_SOCK INVALID_SOCKET
#define dp_close_sock(s) closesocket(s)
#define dp_shut_sock(s)  shutdown((s), SD_BOTH)
#define DP_SEND_FLAGS    0
static int dp_udp_ignorable(void) {
    int e = WSAGetLastError();
    return e == WSAEMSGSIZE || e == WSAECONNRESET || e == WSAEINTR;
}
#else
#include <unistd.h>
#include <errno.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
typedef int dp_sock_t;
typedef socklen_t dp_socklen_t;
#define DP_INVALID_SOCK (-1)
#define dp_close_sock(s) close(s)
#define dp_shut_sock(s)  shutdown((s), SHUT_RDWR)
#ifdef MSG_NOSIGNAL
#define DP_SEND_FLAGS    MSG_NOSIGNAL
#else
#define DP_SEND_FLAGS    0
#endif
static int dp_udp_ignorable(void) {
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
           errno == ECONNREFUSED || errno == EMSGSIZE;
}
#endif

#include "win32hle.h"

/* ---- DirectPlay HRESULTs, system messages, and flags ---- */

#define DP_OK                       0x00000000u
#define DPERR_GENERIC               0x80004005u
#define DPERR_UNSUPPORTED           0x80004001u
#define DPERR_NOINTERFACE           0x80004002u
#define DPERR_INVALIDPARAMS         0x80070057u
#define DPERR_ACCESSDENIED          0x8877000Au
#define DPERR_ALREADYINITIALIZED    0x88770005u
#define DPERR_BUFFERTOOSMALL        0x8877001Eu
#define DPERR_NOCONNECTION          0x887700AAu
#define DPERR_INVALIDPLAYER         0x88770096u
#define DPERR_NOMESSAGES            0x887700BEu
#define DPERR_NOSESSIONS            0x887700DCu
#define DPERR_NOTLOBBIED            0x8877042Eu

#define DPSYS_CREATEPLAYERORGROUP   0x0003u
#define DPSYS_DESTROYPLAYERORGROUP  0x0005u
#define DPSYS_ADDPLAYERTOGROUP      0x0007u
#define DPSYS_DELETEPLAYERFROMGROUP 0x0021u
#define DPSYS_SESSIONLOST           0x0031u
#define DPSYS_HOST                  0x0101u
#define DPSYS_SETPLAYERORGROUPDATA  0x0102u
#define DPSYS_SETPLAYERORGROUPNAME  0x0103u
#define DPSYS_SETSESSIONDESC        0x0104u

#define DPRECEIVE_ALL               0x0001u
#define DPRECEIVE_TOPLAYER          0x0002u
#define DPRECEIVE_FROMPLAYER        0x0004u
#define DPRECEIVE_PEEK              0x0008u

#define DPOPEN_JOIN                 0x0001u
#define DPOPEN_CREATE               0x0002u

#define DPLCONNECTION_CREATESESSION 0x0002u
#define DPLCONNECTION_JOINSESSION   0x0001u

#define DPENUMPLAYERS_LOCAL         0x0008u
#define DPENUMPLAYERS_REMOTE        0x0010u
#define DPENUMPLAYERS_GROUP         0x0020u

#define DPENUMSESSIONS_AVAILABLE    0x0001u
#define DPENUMSESSIONS_ASYNC        0x0010u
#define DPENUMSESSIONS_STOPASYNC    0x0020u
#define DPESC_TIMEDOUT              0x0001u

#define DPSET_REMOTE                0x0000u
#define DPSET_LOCAL                 0x0001u

#define DPSESSION_NEWPLAYERSDISABLED 0x0001u
#define DPSESSION_JOINDISABLED       0x0020u
#define DPCONNECTION_DIRECTPLAY      0x0001u
#define DPPLAYER_LOCAL               0x0008u
#define DPCAPS_ISHOST                0x0002u
#define DPCAPS_GUARANTEEDOPTIMIZED   0x0004u
#define DPMESSAGEQUEUE_RECEIVE       0x0002u

/* ---- Guest-ABI 32-bit structures (identical on 32-bit and 64-bit hosts) ---- */

typedef uint32_t dp_id_t;

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} dp_guid_t;

typedef struct {
    uint32_t dwSize;
    uint32_t dwFlags;
    uint32_t shortName;   /* guest VA */
    uint32_t longName;    /* guest VA */
} dp_name_t;

typedef struct {
    uint32_t  dwSize;
    uint32_t  dwFlags;
    dp_guid_t guidInstance;
    dp_guid_t guidApplication;
    uint32_t  dwMaxPlayers;
    uint32_t  dwCurrentPlayers;
    uint32_t  name;       /* guest VA */
    uint32_t  password;   /* guest VA */
    uint32_t  r1, r2;
    uint32_t  u1, u2, u3, u4;
} dp_session_desc2_t;

typedef struct {
    uint32_t  dwSize;
    uint32_t  dwFlags;
    uint32_t  lpSessionDesc; /* guest VA */
    uint32_t  lpPlayerName;  /* guest VA */
    dp_guid_t guidSP;
    uint32_t  lpAddress;     /* guest VA */
    uint32_t  dwAddressSize;
} dp_lconnection_t;

typedef struct {
    uint32_t dwSize;
    uint32_t dwFlags;
    uint32_t dwMaxBufferSize;
    uint32_t dwMaxQueueSize;
    uint32_t dwMaxPlayers;
    uint32_t dwHundredBaud;
    uint32_t dwLatency;
    uint32_t dwMaxLocalPlayers;
    uint32_t dwHeaderLength;
    uint32_t dwTimeout;
} dp_caps_t;

typedef struct {
    dp_guid_t guidDataType;
    uint32_t  dwDataSize;
    uint32_t  lpData;        /* guest VA */
} dp_compound_elem_t;

_Static_assert(sizeof(dp_guid_t) == 16, "dp_guid_t must be 16 bytes");
_Static_assert(sizeof(dp_name_t) == 16, "dp_name_t must be 16 bytes");
_Static_assert(sizeof(dp_session_desc2_t) == 80, "dp_session_desc2_t must be 80 bytes");
_Static_assert(sizeof(dp_lconnection_t) == 40, "dp_lconnection_t must be 40 bytes");
_Static_assert(sizeof(dp_caps_t) == 40, "dp_caps_t must be 40 bytes");
_Static_assert(sizeof(dp_compound_elem_t) == 24, "dp_compound_elem_t must be 24 bytes");

/* ---- Standard DirectPlay GUIDs ---- */

static const dp_guid_t kNull      = { 0, 0, 0, { 0,0,0,0,0,0,0,0 } };
static const dp_guid_t kTCPIP     = { 0x36E95EE0u, 0x8577u, 0x11CFu, { 0x96, 0x0C, 0x00, 0x80, 0xC7, 0x53, 0x4E, 0x82 } };
static const dp_guid_t kTotalSize = { 0x1318F560u, 0x912Cu, 0x11D0u, { 0x9D, 0xAA, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB } };
static const dp_guid_t kSP        = { 0x07D916C0u, 0xE0AFu, 0x11CFu, { 0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const dp_guid_t kINet      = { 0xC4A54DA0u, 0xE0AFu, 0x11CFu, { 0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const dp_guid_t kINetW     = { 0xE63232A0u, 0x9DBFu, 0x11D0u, { 0x9C, 0xC1, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const dp_guid_t kINetPort  = { 0xE4524541u, 0x8EA5u, 0x11D1u, { 0x8A, 0x96, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11 } };

static const dp_guid_t kCLSID_DP  = { 0xD1EB6D20u, 0x8923u, 0x11D0u, { 0x9D, 0x97, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB } };
static const dp_guid_t kCLSID_DPL = { 0x2FE8F810u, 0xB2A5u, 0x11D0u, { 0xA7, 0x87, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC } };

static const dp_guid_t kIID_DP1   = { 0x5454E9A0u, 0xDB65u, 0x11CEu, { 0x92, 0x1C, 0x00, 0xAA, 0x00, 0x6C, 0x49, 0x72 } };
static const dp_guid_t kIID_DP2   = { 0x2B74F7C0u, 0x9154u, 0x11CFu, { 0xA9, 0xCD, 0x00, 0xAA, 0x00, 0x68, 0x86, 0xE3 } };
static const dp_guid_t kIID_DP2A  = { 0x9D460580u, 0xA822u, 0x11CFu, { 0x96, 0x0C, 0x00, 0x80, 0xC7, 0x53, 0x4E, 0x82 } };
static const dp_guid_t kIID_DP3   = { 0x133EFE40u, 0x32DCu, 0x11D0u, { 0x9C, 0xFBu, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB } };
static const dp_guid_t kIID_DP3A  = { 0x133EFE41u, 0x32DCu, 0x11D0u, { 0x9C, 0xFBu, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB } };
static const dp_guid_t kIID_DP4   = { 0x0AB1C530u, 0x4745u, 0x11D1u, { 0xA7, 0xA1, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC } };
static const dp_guid_t kIID_DP4A  = { 0x0AB1C531u, 0x4745u, 0x11D1u, { 0xA7, 0xA1, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC } };

static const dp_guid_t kIID_DPL1  = { 0xAF465C71u, 0x9588u, 0x11CFu, { 0xA0, 0x20, 0x00, 0xAA, 0x00, 0x61, 0x57, 0xAC } };
static const dp_guid_t kIID_DPL1A = { 0x26C66A70u, 0xB367u, 0x11CFu, { 0xA0, 0x24, 0x00, 0xAA, 0x00, 0x61, 0x57, 0xAC } };
static const dp_guid_t kIID_DPL2  = { 0x0194C220u, 0xA303u, 0x11D0u, { 0x9C, 0x4Fu, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const dp_guid_t kIID_DPL2A = { 0x1BB4AF80u, 0xA303u, 0x11D0u, { 0x9C, 0x4Fu, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E } };
static const dp_guid_t kIID_DPL3  = { 0x2DB72490u, 0x652Cu, 0x11D1u, { 0xA7, 0xA8, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC } };
static const dp_guid_t kIID_DPL3A = { 0x2DB72491u, 0x652Cu, 0x11D1u, { 0xA7, 0xA8, 0x00, 0x00, 0xF8, 0x03, 0xAB, 0xFC } };

static int guid_eq(const void *a, const void *b) { return a && b && memcmp(a, b, 16) == 0; }

/* ---- Logging ---- */

static int dp_trace(void) {
    static int on = -1;
    if (on < 0) on = (getenv("HLE_DPTRACE") != NULL || getenv("PCRECOMP_DPLOG") != NULL);
    return on;
}
#define LOG(...) do { if (dp_trace()) { fprintf(stderr, "[dplay] " __VA_ARGS__); fflush(stderr); } } while (0)

/* ---- Name preservation (A char strings and W wide strings) ----
 * A W interface's strings end at a 16-bit NUL, an A interface's at an 8-bit NUL.
 * Each is stored and sent as raw bytes up to its terminator, so both genuine
 * UTF-16 W callers and games that hand zero-padded char strings to IID_IDirectPlay4
 * (as Galactic Battlegrounds does) round-trip their exact bytes cleanly. */

#define NAMELEN 128

static int g_wide;   /* active session's string flavour (0 = A, 1 = W) */

static void name_in(char *to, const void *from, int wide) {
    memset(to, 0, NAMELEN);
    if (!from) return;
    if (wide) {
        const uint16_t *w = (const uint16_t *)from;
        uint16_t *dst = (uint16_t *)to;
        for (int i = 0; i < NAMELEN / 2 - 1 && w[i]; i++) dst[i] = w[i];
    } else {
        const char *s = (const char *)from;
        size_t n = 0;
        while (n < NAMELEN - 2 && s[n]) n++;
        memcpy(to, s, n);
    }
}

static uint32_t name_out(void *buf, const char *name, int wide) {
    if (wide) {
        const uint16_t *w = (const uint16_t *)name;
        uint32_t n = 0;
        while (n < NAMELEN / 2 - 1 && w[n]) n++;
        memcpy(buf, name, 2u * n);
        ((uint16_t *)buf)[n] = 0;
        return 2u * n + 2u;
    } else {
        size_t n = strnlen(name, NAMELEN - 2);
        memcpy(buf, name, n);
        ((char *)buf)[n] = 0;
        return (uint32_t)n + 1u;
    }
}

static uint32_t ascii_out(void *buf, const char *s, int wide) {
    size_t n = strlen(s);
    if (n > NAMELEN / 2 - 1) n = NAMELEN / 2 - 1;
    if (wide) {
        uint16_t *w = (uint16_t *)buf;
        for (size_t i = 0; i < n; i++) w[i] = (uint8_t)s[i];
        w[n] = 0;
        return (uint32_t)(2u * n + 2u);
    }
    memcpy(buf, s, n + 1);
    return (uint32_t)(n + 1u);
}

/* ---- Session state ---- */

#define MAXP 64
#define MAX_DOWN 16

typedef struct {
    dp_id_t  id;
    int      group;
    char     short_name[NAMELEN];
    char     long_name[NAMELEN];
    dp_id_t  parent;
    uint32_t event;            /* guest HANDLE */
    dp_id_t  members[MAXP];
    int      nmembers;
    uint8_t *data;
    uint32_t dsize;
} dp_player_t;

typedef struct dp_msg {
    struct dp_msg *next;
    dp_id_t  from, to;
    uint32_t size;
    uint8_t  data[1];
} dp_msg_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_send_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_net_inited;
static uint32_t        g_session_gen;     /* incremented on Open/Close to ignore stale threads */
static int             g_node;            /* 0 = no session, 1 = host, 2..17 = joiners */
static uint32_t        g_next_id = 1;
static dp_player_t     g_players[MAXP];
static int             g_nplayers;
static dp_msg_t       *g_head, *g_tail;
static dp_session_desc2_t g_sd;
static char            g_session_name[NAMELEN];
static dp_sock_t       g_up = DP_INVALID_SOCK;
static dp_sock_t       g_down[MAX_DOWN];
static dp_sock_t       g_listen = DP_INVALID_SOCK;
static dp_sock_t       g_udp = DP_INVALID_SOCK;

/* Lobby connection settings (deep copy) */
static int             g_conn_valid;
static dp_lconnection_t g_conn;
static dp_session_desc2_t g_conn_sd;
static dp_name_t       g_conn_name;
static char            g_conn_short[NAMELEN];
static char            g_conn_long[NAMELEN];
static char            g_conn_sname[NAMELEN];
static char            g_conn_addr[NAMELEN];
static int             g_conn_port;

/* Address from InitializeConnection */
static char            g_init_addr[NAMELEN];
static int             g_init_port;

/* Discovered sessions (EnumSessions) */
static struct {
    dp_session_desc2_t sd;
    char               name[NAMELEN];
    struct sockaddr_in at;
    uint32_t           seen;
} g_found[16];
static int             g_nfound;
static volatile int    g_async;
static dp_guid_t       g_async_app;

/* Persistent guest COM objects and GUIDs */
static uint32_t g_vt_dp1, g_vt_dp4, g_vt_lobby;
static uint32_t g_obj_dp1, g_obj_dpa, g_obj_dpw, g_obj_lba, g_obj_lbw;
static uint32_t g_tcpip_guid_va;

static int dp_env_port(void) {
    const char *p = getenv("PCRECOMP_DPLAY_PORT");
    if (p && *p) {
        int v = atoi(p);
        if (v > 0 && v <= 65535) return v;
    }
    return 47700;
}

static int dp_port(void) {
    if (g_init_port > 0) return g_init_port;
    if (g_conn_port > 0) return g_conn_port;
    return dp_env_port();
}

static void net_up(void) {
    pthread_mutex_lock(&g_lock);
    if (!g_net_inited) {
#ifdef _WIN32
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
#endif
        for (int i = 0; i < MAX_DOWN; i++) g_down[i] = DP_INVALID_SOCK;
        g_net_inited = 1;
    }
    pthread_mutex_unlock(&g_lock);
}

static void set_nosigpipe(dp_sock_t s) {
#ifdef SO_NOSIGPIPE
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, (const char *)&yes, sizeof yes);
#else
    (void)s;
#endif
}

static dp_player_t *find_player(dp_id_t id) {
    for (int i = 0; i < g_nplayers; i++)
        if (g_players[i].id == id) return &g_players[i];
    return NULL;
}

static int node_of(dp_id_t id) { return (int)(id >> 16); }

/* Collect guest event handles to signal (caller must signal AFTER releasing g_lock!). */
static int collect_events(dp_id_t to, uint32_t *evs, int max_evs) {
    int n = 0;
    for (int i = 0; i < g_nplayers && n < max_evs; i++) {
        if (g_players[i].event && !g_players[i].group &&
            node_of(g_players[i].id) == g_node &&
            (!to || g_players[i].id == to)) {
            evs[n++] = g_players[i].event;
        }
    }
    return n;
}

static void fire_events(const uint32_t *evs, int n, int on_guest_thread) {
    if (n <= 0) return;
    if (!on_guest_thread) mach_enter();
    for (int i = 0; i < n; i++) hle_set_event(evs[i]);
    if (!on_guest_thread) mach_leave();
}

/* Queue a message under g_lock; appends any events to fire into evs[*nevs]. */
static void queue_msg(dp_id_t from, dp_id_t to, const void *data, uint32_t size,
                      uint32_t *evs, int *nevs, int max_evs) {
    dp_msg_t *m = (dp_msg_t *)malloc(sizeof *m + size);
    if (!m) return;
    m->next = NULL;
    m->from = from;
    m->to   = to;
    m->size = size;
    if (size) memcpy(m->data, data, size);
    if (g_tail) g_tail->next = m; else g_head = m;
    g_tail = m;
    if (evs && nevs && *nevs < max_evs) {
        int added = collect_events(to, evs + *nevs, max_evs - *nevs);
        *nevs += added;
    }
}

/* ---- System messages (offsets + 1 stored in pointer slots, fixed on Receive) ---- */

typedef struct {
    uint8_t  b[sizeof(dp_session_desc2_t) + 64 + 4 * NAMELEN + 4096];
    uint32_t n;
} sysbuf_t;

static uint32_t sb_add(sysbuf_t *s, const void *p, uint32_t n) {
    if (!n || s->n + n > sizeof s->b) return 0;
    uint32_t at = s->n;
    memcpy(s->b + at, p, n);
    s->n += (n + 3u) & ~3u;
    return at + 1u;
}

static uint32_t sb_name(sysbuf_t *s, const char *name) {
    uint8_t t[2 * NAMELEN];
    return sb_add(s, t, name_out(t, name, g_wide));
}

static void sb_dpname(sysbuf_t *s, uint32_t at, const char *short_n, const char *long_n) {
    uint32_t vs = sb_name(s, short_n);
    uint32_t vl = (long_n && memcmp(short_n, long_n, NAMELEN) != 0) ? sb_name(s, long_n) : vs;
    uint32_t d[4] = { (uint32_t)sizeof(dp_name_t), 0, vs, vl };
    memcpy(s->b + at, d, sizeof d);
}

static void sys_create(const dp_player_t *p, uint32_t *evs, int *nevs, int max_evs) {
    sysbuf_t s;
    uint32_t m[12];
    memset(m, 0, sizeof m);
    m[0] = DPSYS_CREATEPLAYERORGROUP;
    m[1] = p->group ? 0u : 1u;
    m[2] = p->id;
    m[3] = g_sd.dwCurrentPlayers;
    m[5] = p->dsize;
    m[10] = p->parent;
    s.n = sizeof m;
    memcpy(s.b, m, sizeof m);
    sb_dpname(&s, 24, p->short_name, p->long_name);
    uint32_t d = sb_add(&s, p->data, p->dsize);
    memcpy(s.b + 16, &d, 4);
    queue_msg(0, 0, s.b, s.n, evs, nevs, max_evs);
}

static void sys_destroy(const dp_player_t *p, uint32_t *evs, int *nevs, int max_evs) {
    sysbuf_t s;
    uint32_t m[13];
    memset(m, 0, sizeof m);
    m[0] = DPSYS_DESTROYPLAYERORGROUP;
    m[1] = p->group ? 0u : 1u;
    m[2] = p->id;
    m[4] = p->dsize;
    m[6] = p->dsize;
    m[11] = p->parent;
    s.n = sizeof m;
    memcpy(s.b, m, sizeof m);
    sb_dpname(&s, 28, p->short_name, p->long_name);
    uint32_t d = sb_add(&s, p->data, p->dsize);
    memcpy(s.b + 12, &d, 4);
    memcpy(s.b + 20, &d, 4);
    queue_msg(0, 0, s.b, s.n, evs, nevs, max_evs);
}

static void sys_setdata(const dp_player_t *p, uint32_t *evs, int *nevs, int max_evs) {
    sysbuf_t s;
    uint32_t m[5] = { DPSYS_SETPLAYERORGROUPDATA, p->group ? 0u : 1u, p->id, 0, p->dsize };
    s.n = sizeof m;
    memcpy(s.b, m, sizeof m);
    uint32_t d = sb_add(&s, p->data, p->dsize);
    memcpy(s.b + 12, &d, 4);
    queue_msg(0, 0, s.b, s.n, evs, nevs, max_evs);
}

static void sys_setname(const dp_player_t *p, uint32_t *evs, int *nevs, int max_evs) {
    sysbuf_t s;
    uint32_t m[7];
    memset(m, 0, sizeof m);
    m[0] = DPSYS_SETPLAYERORGROUPNAME;
    m[1] = p->group ? 0u : 1u;
    m[2] = p->id;
    s.n = sizeof m;
    memcpy(s.b, m, sizeof m);
    sb_dpname(&s, 12, p->short_name, p->long_name);
    queue_msg(0, 0, s.b, s.n, evs, nevs, max_evs);
}

static void sys_setdesc(uint32_t *evs, int *nevs, int max_evs) {
    sysbuf_t s;
    uint32_t type = DPSYS_SETSESSIONDESC;
    dp_session_desc2_t sd = g_sd;
    s.n = 4u + (uint32_t)sizeof sd;
    sd.name = sb_name(&s, g_session_name);
    sd.password = 0;
    memcpy(s.b, &type, 4);
    memcpy(s.b + 4, &sd, sizeof sd);
    queue_msg(0, 0, s.b, s.n, evs, nevs, max_evs);
}

/* Turn stored (offset + 1) slots into 32-bit guest VAs inside guest_buf_va. */
static void sysmsg_fix(uint8_t *buf, uint32_t guest_buf_va, uint32_t size) {
    static const struct { uint32_t type; int at[4]; } k[] = {
        { DPSYS_CREATEPLAYERORGROUP,  { 16, 32, 36, -1 } },
        { DPSYS_DESTROYPLAYERORGROUP, { 12, 20, 36, 40 } },
        { DPSYS_SETPLAYERORGROUPDATA, { 12, -1, -1, -1 } },
        { DPSYS_SETPLAYERORGROUPNAME, { 20, 24, -1, -1 } },
        { DPSYS_SETSESSIONDESC,       { 52, 56, -1, -1 } },
        { DPSYS_HOST,                 { -1, -1, -1, -1 } },
        { DPSYS_SESSIONLOST,          { -1, -1, -1, -1 } },
    };
    uint32_t type;
    if (size < 4) return;
    memcpy(&type, buf, 4);
    for (int i = 0; i < (int)(sizeof k / sizeof k[0]); i++) {
        if (k[i].type != type) continue;
        for (int j = 0; j < 4 && k[i].at[j] >= 0; j++) {
            uint32_t off = (uint32_t)k[i].at[j];
            if (off + 4u > size) continue;
            uint32_t v;
            memcpy(&v, buf + off, 4);
            uint32_t va = (v && v - 1u < size) ? (guest_buf_va + v - 1u) : 0u;
            memcpy(buf + off, &va, 4);
        }
    }
}

/* ---- Wire framing: [len][type][from][to][payload...] ---- */

enum {
    W_HELLO = 1,
    W_WELCOME,
    W_ADD,
    W_DEL,
    W_JOINGROUP,
    W_LEAVEGROUP,
    W_DATA,
    W_PDATA,
    W_PNAME,
    W_SDESC
};

typedef struct { uint32_t len, type, from, to; } wire_hdr_t;
typedef struct {
    dp_id_t  id;
    uint32_t group;
    dp_id_t  parent;
    char     short_name[NAMELEN];
    char     long_name[NAMELEN];
} wire_player_t;

#define WIRE_MAX (1u << 20)

static void send_on(dp_sock_t s, uint32_t type, dp_id_t from, dp_id_t to, const void *p, uint32_t n) {
    if (s == DP_INVALID_SOCK) return;
    uint32_t total = (uint32_t)sizeof(wire_hdr_t) + n;
    char *b = (char *)malloc(total);
    if (!b) return;
    wire_hdr_t h = { total, type, from, to };
    memcpy(b, &h, sizeof h);
    if (n && p) memcpy(b + sizeof h, p, n);
    pthread_mutex_lock(&g_send_lock);
    uint32_t sent = 0;
    while (sent < total) {
        int r = (int)send(s, b + sent, (int)(total - sent), DP_SEND_FLAGS);
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) continue;
#endif
            break;
        }
        sent += (uint32_t)r;
    }
    pthread_mutex_unlock(&g_send_lock);
    free(b);
}

static void broadcast_wire(uint32_t type, dp_id_t from, dp_id_t to, const void *p, uint32_t n, int except_node) {
    dp_sock_t targets[MAX_DOWN];
    int nt = 0;
    pthread_mutex_lock(&g_lock);
    if (g_node == 1) {
        for (int i = 0; i < MAX_DOWN; i++)
            if (g_down[i] != DP_INVALID_SOCK && i + 2 != except_node) targets[nt++] = g_down[i];
    } else if (g_node > 1 && g_up != DP_INVALID_SOCK) {
        targets[nt++] = g_up;
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < nt; i++) send_on(targets[i], type, from, to, p, n);
}

static int recv_all(dp_sock_t s, void *p, uint32_t n) {
    uint32_t got = 0;
    while (got < n) {
        int r = (int)recv(s, (char *)p + got, (int)(n - got), 0);
        if (r <= 0) {
#ifndef _WIN32
            if (r < 0 && errno == EINTR) continue;
#endif
            return 0;
        }
        got += (uint32_t)r;
    }
    return 1;
}

static void add_player(const wire_player_t *w, int tell_game, uint32_t *evs, int *nevs, int max_evs) {
    if (find_player(w->id) || g_nplayers >= MAXP) return;
    dp_player_t *p = &g_players[g_nplayers++];
    memset(p, 0, sizeof *p);
    p->id = w->id;
    p->group = (int)w->group;
    p->parent = w->parent;
    memcpy(p->short_name, w->short_name, NAMELEN - 2);
    memcpy(p->long_name, w->long_name, NAMELEN - 2);
    if (!p->group) g_sd.dwCurrentPlayers++;
    if (tell_game) sys_create(p, evs, nevs, max_evs);
}

static void del_player(dp_id_t id, int tell_game, uint32_t *evs, int *nevs, int max_evs) {
    dp_player_t *p = find_player(id);
    if (!p) return;
    if (tell_game) sys_destroy(p, evs, nevs, max_evs);
    if (!p->group && g_sd.dwCurrentPlayers) g_sd.dwCurrentPlayers--;
    free(p->data);
    p->data = NULL;
    for (int i = 0; i < g_nplayers; i++)
        for (int j = 0; j < g_players[i].nmembers; j++)
            if (g_players[i].members[j] == id)
                g_players[i].members[j--] = g_players[i].members[--g_players[i].nmembers];
    *p = g_players[--g_nplayers];
}

static void dp_group_member(dp_id_t group, dp_id_t player, int add, int tell_game,
                         uint32_t *evs, int *nevs, int max_evs) {
    dp_player_t *g = find_player(group);
    if (!g) return;
    int i;
    for (i = 0; i < g->nmembers && g->members[i] != player; i++) ;
    if (add && i == g->nmembers && g->nmembers < MAXP) g->members[g->nmembers++] = player;
    if (!add && i < g->nmembers) g->members[i] = g->members[--g->nmembers];
    if (tell_game) {
        uint32_t m[3] = { add ? DPSYS_ADDPLAYERTOGROUP : DPSYS_DELETEPLAYERFROMGROUP, group, player };
        queue_msg(0, 0, m, sizeof m, evs, nevs, max_evs);
    }
}

static void set_player_data(dp_player_t *p, const void *data, uint32_t n) {
    free(p->data);
    p->data = n ? (uint8_t *)malloc(n) : NULL;
    if (n && p->data && data) memcpy(p->data, data, n);
    p->dsize = (n && p->data) ? n : 0;
}

static void set_session_desc_wire(const uint8_t *p, uint32_t n) {
    if (n < (uint32_t)sizeof g_sd + NAMELEN) return;
    uint32_t cur = g_sd.dwCurrentPlayers;
    memcpy(&g_sd, p, sizeof g_sd);
    memcpy(g_session_name, p + sizeof g_sd, NAMELEN);
    g_session_name[NAMELEN - 2] = g_session_name[NAMELEN - 1] = 0;
    g_sd.dwCurrentPlayers = cur;
    g_sd.name = 0;
    g_sd.password = 0;
}

static void deliver_local(dp_id_t from, dp_id_t to, const void *data, uint32_t n,
                          uint32_t *evs, int *nevs, int max_evs) {
    dp_player_t *g = to ? find_player(to) : NULL;
    for (int i = 0; i < g_nplayers; i++) {
        dp_player_t *p = &g_players[i];
        if (p->group || node_of(p->id) != g_node || p->id == from) continue;
        int mine = (!to || p->id == to);
        for (int j = 0; g && g->group && j < g->nmembers && !mine; j++)
            mine = (g->members[j] == p->id);
        if (mine) queue_msg(from, p->id, data, n, evs, nevs, max_evs);
    }
}

static void handle_wire(int from_node, const wire_hdr_t *h, uint8_t *p) {
    uint32_t n = h->len - (uint32_t)sizeof *h;
    uint32_t evs[MAXP];
    int nevs = 0;
    int is_host = 0;
    dp_player_t *pl;

    pthread_mutex_lock(&g_lock);
    is_host = (g_node == 1);
    switch (h->type) {
    case W_ADD:
        if (n >= sizeof(wire_player_t) && !find_player(((const wire_player_t *)p)->id)) {
            add_player((const wire_player_t *)p, 0, evs, &nevs, MAXP);
            if ((pl = find_player(((const wire_player_t *)p)->id)) != NULL) {
                if (n > sizeof(wire_player_t))
                    set_player_data(pl, p + sizeof(wire_player_t), n - (uint32_t)sizeof(wire_player_t));
                sys_create(pl, evs, &nevs, MAXP);
            }
        }
        break;
    case W_DEL:
        del_player(h->from, 1, evs, &nevs, MAXP);
        break;
    case W_JOINGROUP:
        dp_group_member(h->to, h->from, 1, 1, evs, &nevs, MAXP);
        break;
    case W_LEAVEGROUP:
        dp_group_member(h->to, h->from, 0, 1, evs, &nevs, MAXP);
        break;
    case W_DATA:
        deliver_local(h->from, h->to, p, n, evs, &nevs, MAXP);
        break;
    case W_PDATA:
        if ((pl = find_player(h->from)) != NULL) {
            set_player_data(pl, p, n);
            if (!h->to) sys_setdata(pl, evs, &nevs, MAXP);
        }
        break;
    case W_PNAME:
        if ((pl = find_player(h->from)) != NULL && n >= NAMELEN) {
            memcpy(pl->short_name, p, NAMELEN - 2);
            pl->short_name[NAMELEN - 2] = pl->short_name[NAMELEN - 1] = 0;
            if (n >= 2 * NAMELEN) {
                memcpy(pl->long_name, p + NAMELEN, NAMELEN - 2);
                pl->long_name[NAMELEN - 2] = pl->long_name[NAMELEN - 1] = 0;
            } else {
                memcpy(pl->long_name, pl->short_name, NAMELEN);
            }
            sys_setname(pl, evs, &nevs, MAXP);
        }
        break;
    case W_SDESC:
        set_session_desc_wire(p, n);
        sys_setdesc(evs, &nevs, MAXP);
        break;
    }
    pthread_mutex_unlock(&g_lock);

    fire_events(evs, nevs, 0);
    if (is_host && h->type != W_HELLO)
        broadcast_wire(h->type, h->from, h->to, p, n, from_node);
}

typedef struct {
    int       node;   /* 0 = joiner reading host, >=2 = host reading joiner */
    dp_sock_t sock;
    uint32_t  gen;
} reader_arg_t;

static void *reader_thread(void *raw) {
    reader_arg_t arg = *(reader_arg_t *)raw;
    free(raw);
    uint8_t *b = (uint8_t *)malloc(WIRE_MAX);
    if (!b) { dp_close_sock(arg.sock); return NULL; }

    wire_hdr_t h;
    while (recv_all(arg.sock, &h, sizeof h) &&
           h.len >= sizeof h && h.len - sizeof h <= WIRE_MAX &&
           (h.len == sizeof h || recv_all(arg.sock, b, h.len - (uint32_t)sizeof h))) {
        handle_wire(arg.node, &h, b);
    }

    LOG("node %d disconnected\n", arg.node ? arg.node : 1);
    dp_id_t dropped[MAXP];
    int ndropped = 0;
    uint32_t evs[MAXP];
    int nevs = 0;

    pthread_mutex_lock(&g_lock);
    if (g_session_gen == arg.gen) {
        if (arg.node >= 2 && arg.node - 2 < MAX_DOWN) {
            if (g_down[arg.node - 2] == arg.sock) g_down[arg.node - 2] = DP_INVALID_SOCK;
            for (int i = g_nplayers - 1; i >= 0; i--) {
                if (node_of(g_players[i].id) == arg.node) {
                    dp_id_t id = g_players[i].id;
                    if (ndropped < MAXP) dropped[ndropped++] = id;
                    del_player(id, 1, evs, &nevs, MAXP);
                    i = g_nplayers;
                }
            }
        } else if (arg.node == 0 && g_up == arg.sock) {
            g_up = DP_INVALID_SOCK;
            uint32_t lost = DPSYS_SESSIONLOST;
            queue_msg(0, 0, &lost, sizeof lost, evs, &nevs, MAXP);
        }
    }
    pthread_mutex_unlock(&g_lock);

    fire_events(evs, nevs, 0);
    for (int i = 0; i < ndropped; i++)
        broadcast_wire(W_DEL, dropped[i], 0, NULL, 0, arg.node);

    free(b);
    dp_close_sock(arg.sock);
    return NULL;
}

static void spawn_detached(void *(*fn)(void *), void *arg) {
    pthread_t th;
    if (pthread_create(&th, NULL, fn, arg) == 0) pthread_detach(th);
    else free(arg);
}

static wire_player_t make_wire_player(const dp_player_t *p) {
    wire_player_t w;
    memset(&w, 0, sizeof w);
    w.id = p->id;
    w.group = (uint32_t)p->group;
    w.parent = p->parent;
    memcpy(w.short_name, p->short_name, NAMELEN);
    memcpy(w.long_name, p->long_name, NAMELEN);
    return w;
}

typedef struct { dp_sock_t sock; uint32_t gen; } listen_arg_t;

static void *listener_thread(void *raw) {
    listen_arg_t arg = *(listen_arg_t *)raw;
    free(raw);

    for (;;) {
        dp_sock_t s = accept(arg.sock, NULL, NULL);
        if (s == DP_INVALID_SOCK) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            return NULL;
        }
        int yes = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof yes);
        set_nosigpipe(s);

        wire_hdr_t h;
        uint8_t name[NAMELEN];
        if (!recv_all(s, &h, sizeof h) || h.type != W_HELLO ||
            h.len < sizeof h || h.len > sizeof h + sizeof name ||
            (h.len > sizeof h && !recv_all(s, name, h.len - (uint32_t)sizeof h))) {
            dp_close_sock(s);
            continue;
        }
        name[NAMELEN - 1] = 0;

        pthread_mutex_lock(&g_lock);
        if (g_session_gen != arg.gen || g_node != 1) {
            pthread_mutex_unlock(&g_lock);
            dp_close_sock(s);
            return NULL;
        }
        int slot;
        for (slot = 0; slot < MAX_DOWN && g_down[slot] != DP_INVALID_SOCK; slot++) ;
        uint32_t maxp = g_sd.dwMaxPlayers ? g_sd.dwMaxPlayers : MAXP;
        if (slot == MAX_DOWN ||
            (g_sd.dwFlags & (DPSESSION_JOINDISABLED | DPSESSION_NEWPLAYERSDISABLED)) ||
            g_sd.dwCurrentPlayers >= maxp) {
            pthread_mutex_unlock(&g_lock);
            dp_close_sock(s);
            LOG("turned a joiner away\n");
            continue;
        }
        int node = slot + 2;

        /* Build atomic W_WELCOME snapshot: sd + name + players (with data) + groups */
        uint32_t gm = 0;
        size_t need = sizeof g_sd + NAMELEN + 4;
        for (int j = 0; j < g_nplayers; j++) {
            need += sizeof(wire_player_t) + 4 + g_players[j].dsize;
            gm += (uint32_t)g_players[j].nmembers;
        }
        need += (size_t)gm * 8u;
        uint8_t *w = (uint8_t *)malloc(need);
        if (!w) {
            pthread_mutex_unlock(&g_lock);
            dp_close_sock(s);
            continue;
        }
        uint32_t n = 0;
        memcpy(w + n, &g_sd, sizeof g_sd); n += (uint32_t)sizeof g_sd;
        memcpy(w + n, g_session_name, NAMELEN); n += NAMELEN;
        uint32_t nplayers = (uint32_t)g_nplayers;
        for (int j = 0; j < g_nplayers; j++) {
            wire_player_t wp = make_wire_player(&g_players[j]);
            memcpy(w + n, &wp, sizeof wp); n += (uint32_t)sizeof wp;
            uint32_t ds = g_players[j].dsize;
            memcpy(w + n, &ds, 4); n += 4;
            if (ds && g_players[j].data) {
                memcpy(w + n, g_players[j].data, ds);
                n += ds;
            }
        }
        memcpy(w + n, &gm, 4); n += 4;
        for (int j = 0; j < g_nplayers; j++) {
            for (int k = 0; k < g_players[j].nmembers; k++) {
                dp_id_t pr[2] = { g_players[j].id, g_players[j].members[k] };
                memcpy(w + n, pr, 8);
                n += 8;
            }
        }
        g_down[slot] = s;
        pthread_mutex_unlock(&g_lock);

        send_on(s, W_WELCOME, (uint32_t)node, nplayers, w, n);
        free(w);
        LOG("node %d joined (%.63s)\n", node, (char *)name);

        reader_arg_t *ra = (reader_arg_t *)malloc(sizeof *ra);
        if (ra) {
            ra->node = node;
            ra->sock = s;
            ra->gen  = arg.gen;
            spawn_detached(reader_thread, ra);
        }
    }
}

/* ---- UDP session discovery ---- */

typedef struct { char tag[4]; dp_guid_t app; } udp_query_t;
typedef struct { char tag[4]; dp_session_desc2_t sd; char name[NAMELEN]; uint32_t port; } udp_answer_t;

typedef struct { dp_sock_t sock; uint32_t gen; int port; } udp_arg_t;

static void *responder_thread(void *raw) {
    udp_arg_t arg = *(udp_arg_t *)raw;
    free(raw);
    for (;;) {
        udp_query_t q;
        struct sockaddr_in from;
        dp_socklen_t fl = (dp_socklen_t)sizeof from;
        int r = (int)recvfrom(arg.sock, (char *)&q, (int)sizeof q, 0, (struct sockaddr *)&from, &fl);
        if (r < 0) {
            if (dp_udp_ignorable()) continue;
            return NULL;
        }
        if (r != (int)sizeof q || memcmp(q.tag, "PCRQ", 4) != 0) continue;

        udp_answer_t a;
        memset(&a, 0, sizeof a);
        int mine = 0;
        pthread_mutex_lock(&g_lock);
        if (g_session_gen == arg.gen && g_node == 1 &&
            (guid_eq(&q.app, &kNull) || guid_eq(&q.app, &g_sd.guidApplication))) {
            mine = 1;
            memcpy(a.tag, "PCRA", 4);
            a.sd = g_sd;
            a.sd.name = 0;
            a.sd.password = 0;
            memcpy(a.name, g_session_name, NAMELEN);
            a.port = (uint32_t)arg.port;
        }
        pthread_mutex_unlock(&g_lock);

        if (mine)
            sendto(arg.sock, (const char *)&a, (int)sizeof a, DP_SEND_FLAGS,
                   (struct sockaddr *)&from, fl);
    }
}

static void parse_host_port(const char *spec, char *host_out, size_t host_cap, int *port_out, int def_port) {
    *port_out = def_port;
    host_out[0] = 0;
    if (!spec || !*spec) return;
    while (*spec && isspace((unsigned char)*spec)) spec++;
    const char *colon = strrchr(spec, ':');
    size_t hlen = colon ? (size_t)(colon - spec) : strlen(spec);
    if (hlen >= host_cap) hlen = host_cap - 1;
    memcpy(host_out, spec, hlen);
    host_out[hlen] = 0;
    while (hlen > 0 && isspace((unsigned char)host_out[hlen - 1])) host_out[--hlen] = 0;
    if (colon && colon[1]) {
        int p = atoi(colon + 1);
        if (p > 0 && p <= 65535) *port_out = p;
    }
}

static void ask_host(dp_sock_t u, const udp_query_t *q, const char *host_spec, int def_port) {
    char host[128], pbuf[16];
    int port = def_port;
    parse_host_port(host_spec, host, sizeof host, &port, def_port);
    if (!host[0]) return;
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    snprintf(pbuf, sizeof pbuf, "%d", port);
    if (getaddrinfo(host, pbuf, &hints, &ai) != 0 || !ai) return;
    sendto(u, (const char *)q, (int)sizeof *q, DP_SEND_FLAGS, ai->ai_addr, (dp_socklen_t)ai->ai_addrlen);
    freeaddrinfo(ai);
}

static void find_sessions(const dp_guid_t *app, uint32_t ms) {
    dp_sock_t u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u == DP_INVALID_SOCK) return;
    set_nosigpipe(u);
    int yes = 1;
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);

    udp_query_t q;
    memcpy(q.tag, "PCRQ", 4);
    q.app = app ? *app : kNull;

    int port = dp_port();
    ask_host(u, &q, "255.255.255.255", port);
    ask_host(u, &q, "127.0.0.1", port);
    if (g_init_addr[0]) ask_host(u, &q, g_init_addr, port);
    if (g_conn_addr[0]) ask_host(u, &q, g_conn_addr, port);
    const char *env = getenv("PCRECOMP_DPLAY_HOST");
    if (env && *env) {
        char list[256];
        snprintf(list, sizeof list, "%s", env);
        char *p = list;
        while (*p) {
            while (*p && (*p == ',' || *p == ';' || isspace((unsigned char)*p))) p++;
            if (!*p) break;
            char *start = p;
            while (*p && *p != ',' && *p != ';' && !isspace((unsigned char)*p)) p++;
            if (*p) *p++ = 0;
            ask_host(u, &q, start, port);
        }
    }

    uint32_t end = hle_ticks_ms() + ms;
    for (;;) {
        int32_t left = (int32_t)(end - hle_ticks_ms());
        if (left <= 0) break;
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(u, &rd);
        struct timeval tv;
        tv.tv_sec = left / 1000;
        tv.tv_usec = (left % 1000) * 1000;
        int sr = select((int)u + 1, &rd, NULL, NULL, &tv);
        if (sr <= 0) break;

        udp_answer_t a;
        struct sockaddr_in from;
        dp_socklen_t fl = (dp_socklen_t)sizeof from;
        int r = (int)recvfrom(u, (char *)&a, (int)sizeof a, 0, (struct sockaddr *)&from, &fl);
        if (r != (int)sizeof a || memcmp(a.tag, "PCRA", 4) != 0) continue;
        from.sin_port = htons((uint16_t)a.port);
        a.name[NAMELEN - 2] = a.name[NAMELEN - 1] = 0;

        pthread_mutex_lock(&g_lock);
        int i;
        for (i = 0; i < g_nfound && !guid_eq(&g_found[i].sd.guidInstance, &a.sd.guidInstance); i++) ;
        if (i < 16) {
            if (i == g_nfound) g_nfound++;
            g_found[i].sd = a.sd;
            g_found[i].at = from;
            g_found[i].seen = hle_ticks_ms();
            memcpy(g_found[i].name, a.name, NAMELEN);
        }
        pthread_mutex_unlock(&g_lock);
    }
    dp_close_sock(u);
}

static void *async_finder_thread(void *unused) {
    (void)unused;
    while (__sync_fetch_and_add(&g_async, 0)) {
        dp_guid_t app;
        pthread_mutex_lock(&g_lock);
        app = g_async_app;
        pthread_mutex_unlock(&g_lock);
        find_sessions(&app, 800);
    }
    return NULL;
}

static dp_guid_t new_guid(void) {
    static volatile uint32_t seq;
    uint32_t n = __sync_add_and_fetch(&seq, 1u);
    uint64_t x = hle_mono_ns() ^ ((uint64_t)(uintptr_t)&seq << 17) ^
                 ((uint64_t)getpid() << 32) ^ ((uint64_t)n << 48);
    dp_guid_t g;
    for (int i = 0; i < 2; i++) {
        x += 0x9E3779B97F4A7C15ull;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        memcpy((uint8_t *)&g + 8 * i, &z, 8);
    }
    return g;
}

/* ---- Host & Join lifecycle ---- */

static uint32_t host_session(void) {
    int port = dp_port();
    dp_sock_t ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == DP_INVALID_SOCK) return DPERR_NOCONNECTION;
    set_nosigpipe(ls);
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 8) != 0) {
        LOG("cannot listen on TCP port %d\n", port);
        dp_close_sock(ls);
        return DPERR_NOCONNECTION;
    }

    dp_sock_t u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u != DP_INVALID_SOCK) {
        set_nosigpipe(u);
        setsockopt(u, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
        if (bind(u, (struct sockaddr *)&a, sizeof a) != 0) {
            LOG("cannot bind UDP port %d for discovery\n", port);
            dp_close_sock(u);
            u = DP_INVALID_SOCK;
        }
    }

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DOWN; i++) g_down[i] = DP_INVALID_SOCK;
    g_session_gen++;
    uint32_t gen = g_session_gen;
    g_node = 1;
    g_next_id = 1;
    g_listen = ls;
    g_udp = u;
    pthread_mutex_unlock(&g_lock);

    listen_arg_t *la = (listen_arg_t *)malloc(sizeof *la);
    if (la) { la->sock = ls; la->gen = gen; spawn_detached(listener_thread, la); }
    if (u != DP_INVALID_SOCK) {
        udp_arg_t *ua = (udp_arg_t *)malloc(sizeof *ua);
        if (ua) { ua->sock = u; ua->gen = gen; ua->port = port; spawn_detached(responder_thread, ua); }
    }
    LOG("hosting \"%s\" on port %d\n", g_session_name, port);
    return DP_OK;
}

static uint32_t join_at(const struct sockaddr_in *at) {
    dp_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == DP_INVALID_SOCK) return DPERR_NOSESSIONS;
    set_nosigpipe(s);
    if (connect(s, (const struct sockaddr *)at, sizeof *at) != 0) {
        LOG("no session at %s:%u\n", inet_ntoa(at->sin_addr), (unsigned)ntohs(at->sin_port));
        dp_close_sock(s);
        return DPERR_NOSESSIONS;
    }
    int yes = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof yes);
    send_on(s, W_HELLO, 0, 0, g_conn_short, sizeof g_conn_short);

    wire_hdr_t h;
    if (!recv_all(s, &h, sizeof h) || h.type != W_WELCOME ||
        h.len < sizeof h + sizeof g_sd + NAMELEN + 4 || h.len - sizeof h > WIRE_MAX) {
        LOG("host at %s turned us away\n", inet_ntoa(at->sin_addr));
        dp_close_sock(s);
        return DPERR_NOSESSIONS;
    }
    uint32_t pay = h.len - (uint32_t)sizeof h;
    uint8_t *w = (uint8_t *)malloc(pay);
    if (!w || !recv_all(s, w, pay)) {
        free(w);
        dp_close_sock(s);
        return DPERR_NOSESSIONS;
    }

    pthread_mutex_lock(&g_lock);
    g_session_gen++;
    uint32_t gen = g_session_gen;
    g_node = (int)h.from;
    g_next_id = 1;
    memcpy(&g_sd, w, sizeof g_sd);
    memcpy(g_session_name, w + sizeof g_sd, NAMELEN);
    g_session_name[NAMELEN - 2] = g_session_name[NAMELEN - 1] = 0;
    g_sd.name = 0;
    g_sd.password = 0;
    g_sd.dwCurrentPlayers = 0;

    uint32_t pos = (uint32_t)sizeof g_sd + NAMELEN;
    for (uint32_t i = 0; i < h.to && pos + sizeof(wire_player_t) + 4 <= pay; i++) {
        wire_player_t wp;
        memcpy(&wp, w + pos, sizeof wp);
        pos += (uint32_t)sizeof wp;
        uint32_t ds = 0;
        memcpy(&ds, w + pos, 4);
        pos += 4;
        if (pos + ds > pay) break;
        add_player(&wp, 0, NULL, NULL, 0);
        if (ds) {
            dp_player_t *pl = find_player(wp.id);
            if (pl) set_player_data(pl, w + pos, ds);
        }
        pos += ds;
    }
    if (pos + 4 <= pay) {
        uint32_t gm = 0;
        memcpy(&gm, w + pos, 4);
        pos += 4;
        for (uint32_t i = 0; i < gm && pos + 8 <= pay; i++, pos += 8) {
            dp_id_t pr[2];
            memcpy(pr, w + pos, 8);
            dp_group_member(pr[0], pr[1], 1, 0, NULL, NULL, 0);
        }
    }
    g_up = s;
    uint32_t cur_players = g_sd.dwCurrentPlayers;
    pthread_mutex_unlock(&g_lock);
    free(w);

    reader_arg_t *ra = (reader_arg_t *)malloc(sizeof *ra);
    if (ra) {
        ra->node = 0;
        ra->sock = s;
        ra->gen  = gen;
        spawn_detached(reader_thread, ra);
    }
    LOG("joined \"%s\" at %s:%u as node %d, %u players\n",
        g_session_name, inet_ntoa(at->sin_addr), (unsigned)ntohs(at->sin_port), g_node, cur_players);
    return DP_OK;
}

static uint32_t join_session_addr(const char *spec) {
    char host[128], pbuf[16];
    int port = dp_port();
    parse_host_port(spec, host, sizeof host, &port, port);
    if (!host[0]) return DPERR_NOSESSIONS;
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(pbuf, sizeof pbuf, "%d", port);
    if (getaddrinfo(host, pbuf, &hints, &ai) != 0 || !ai) {
        LOG("cannot resolve \"%s\"\n", host);
        return DPERR_NOSESSIONS;
    }
    struct sockaddr_in at;
    memcpy(&at, ai->ai_addr, sizeof at);
    freeaddrinfo(ai);
    return join_at(&at);
}

/* ---- DirectPlay address chunk helpers ---- */

static uint32_t addr_put(uint8_t *b, uint32_t at, const dp_guid_t *type, const void *data, uint32_t n) {
    if (b) {
        memcpy(b + at, type, 16);
        memcpy(b + at + 16, &n, 4);
        if (n && data) memcpy(b + at + 20, data, n);
    }
    return at + 20u + n;
}

static uint32_t addr_make(uint8_t *b, const dp_guid_t *sp, const dp_guid_t *type, const void *data, uint32_t n) {
    uint32_t total = 24u + 36u + (type ? 20u + n : 0u);
    uint32_t at = addr_put(b, 0, &kTotalSize, &total, 4);
    at = addr_put(b, at, &kSP, sp ? sp : &kTCPIP, 16);
    return type ? addr_put(b, at, type, data, n) : at;
}

static void addr_parse(const uint8_t *b, uint32_t n, char *host_out, int *port_out) {
    host_out[0] = 0;
    *port_out = 0;
    for (uint32_t at = 0; b && at + 20u <= n; ) {
        uint32_t sz = 0;
        memcpy(&sz, b + at + 16, 4);
        if (sz > n || at + 20u + sz > n) break;
        const uint8_t *val = b + at + 20;
        if (guid_eq(b + at, &kINet)) {
            uint32_t len = sz < NAMELEN - 1 ? sz : NAMELEN - 1;
            memcpy(host_out, val, len);
            host_out[len] = 0;
        } else if (guid_eq(b + at, &kINetW)) {
            uint32_t wlen = sz / 2u;
            if (wlen >= NAMELEN) wlen = NAMELEN - 1;
            for (uint32_t i = 0; i < wlen; i++) {
                uint16_t wc;
                memcpy(&wc, val + i * 2u, 2);
                host_out[i] = (wc < 128u) ? (char)wc : '?';
                if (!wc) break;
            }
            host_out[wlen] = 0;
        } else if (guid_eq(b + at, &kINetPort) && sz >= 2) {
            uint16_t p = 0;
            memcpy(&p, val, 2);
            if (p > 0) *port_out = (int)p;
        }
        at += 20u + sz;
    }
    host_out[NAMELEN - 1] = 0;
    size_t l = strlen(host_out);
    while (l > 0 && isspace((unsigned char)host_out[l - 1])) host_out[--l] = 0;
    /* Also allow "host:port" embedded inside DPAID_INet */
    char *colon = strrchr(host_out, ':');
    if (colon && colon[1] && !*port_out) {
        int p = atoi(colon + 1);
        if (p > 0 && p <= 65535) {
            *port_out = p;
            *colon = 0;
        }
    }
}

/* ---- Guest COM object layout ----
 * +0: vtable VA
 * +4: refcount
 * +8: wide (0 = A, 1 = W)
 * +12: kind (0 = DP1, 1 = DP4, 2 = Lobby) */

static int obj_wide(uint32_t self) { return self ? (int)MEM32(self + 8) : 0; }
static int obj_kind(uint32_t self) { return self ? (int)MEM32(self + 12) : 0; }

static void ensure_vtables_and_objs(void);

static void dp_AddRef(void) {
    uint32_t self = A32(0);
    RET(self ? ++MEM32(self + 4) : 0u, 1);
}

static void dp_Release(void) {
    uint32_t self = A32(0);
    if (!self) RET(0, 1);
    uint32_t n = MEM32(self + 4);
    if (n > 0) n = --MEM32(self + 4);
    /* Singletons live for the process; never free them so repeated Create/Release stays valid. */
    RET(n, 1);
}

static uint32_t select_dp_obj(const uint8_t *iid) {
    ensure_vtables_and_objs();
    if (!iid) return g_obj_dpa;
    if (guid_eq(iid, &kIID_DP1)) return g_obj_dp1;
    if (guid_eq(iid, &kIID_DP2) || guid_eq(iid, &kIID_DP3) || guid_eq(iid, &kIID_DP4))
        return g_obj_dpw;
    if (guid_eq(iid, &kIID_DP2A) || guid_eq(iid, &kIID_DP3A) || guid_eq(iid, &kIID_DP4A))
        return g_obj_dpa;
    return g_obj_dpa;
}

static uint32_t select_lobby_obj(const uint8_t *iid) {
    ensure_vtables_and_objs();
    if (!iid) return g_obj_lba;
    if (guid_eq(iid, &kIID_DPL1) || guid_eq(iid, &kIID_DPL2) || guid_eq(iid, &kIID_DPL3))
        return g_obj_lbw;
    if (guid_eq(iid, &kIID_DPL1A) || guid_eq(iid, &kIID_DPL2A) || guid_eq(iid, &kIID_DPL3A))
        return g_obj_lba;
    return g_obj_lba;
}

static void dp_QueryInterface(void) {     /* (this, riid, &out) */
    uint32_t self = A32(0);
    const uint8_t *iid = (const uint8_t *)APTR(1);
    uint32_t out_va = A32(2);
    if (!out_va) RET(DPERR_INVALIDPARAMS, 3);
    if (dp_trace() && iid) {
        char gs[40];
        hle_guid_string(iid, gs);
        LOG("QueryInterface(kind=%d, %s)\n", obj_kind(self), gs);
    }
    uint32_t target = (obj_kind(self) == 2) ? select_lobby_obj(iid) : select_dp_obj(iid);
    MEM32(target + 4)++;
    MEM32(out_va) = target;
    RET(DP_OK, 3);
}

/* ---- Unsupported method stubs (exact stdcall arg counts) ---- */

#define UNSUP(name, nargs) static void name(void) { LOG("%s: unsupported\n", #name); RET(DPERR_UNSUPPORTED, nargs); }
UNSUP(dp_GetPlayerAddress, 4)
UNSUP(dp_AddGroupToGroup, 3)
UNSUP(dp_CreateGroupInGroup, 7)
UNSUP(dp_DeleteGroupFromGroup, 3)
UNSUP(dp_EnumGroupsInGroup, 6)
UNSUP(dp_GetGroupConnectionSettings, 5)
UNSUP(dp_SecureOpen, 5)
UNSUP(dp_SendChatMessage, 5)
UNSUP(dp_SetGroupConnectionSettings, 4)
UNSUP(dp_StartSession, 3)
UNSUP(dp_GetGroupParent, 3)
UNSUP(dp_GetPlayerAccount, 5)
UNSUP(dp_GetGroupOwner, 3)
UNSUP(dp_SetGroupOwner, 3)
UNSUP(dp1_EnumSessions, 6)
UNSUP(dp1_Open, 2)
UNSUP(lb_EnumLocalApplications, 4)
UNSUP(lb_ReceiveLobbyMessage, 6)
UNSUP(lb_RunApplication, 5)
UNSUP(lb_SendLobbyMessage, 5)
UNSUP(lb_SetLobbyMessageEvent, 4)
UNSUP(lb_RegisterApplication, 3)
UNSUP(lb_UnregisterApplication, 3)
UNSUP(lb_WaitForConnectionSettings, 2)

/* ---- IDirectPlay2/3/4 methods ---- */

static uint32_t do_close(void) {
    LOG("Close\n");
    __sync_lock_test_and_set(&g_async, 0);

    dp_id_t local_ids[MAXP];
    int nlocal = 0;
    dp_sock_t up, ls, u;
    dp_sock_t downs[MAX_DOWN];

    pthread_mutex_lock(&g_lock);
    int was_node = g_node;
    if (g_node) {
        for (int i = g_nplayers - 1; i >= 0; i--) {
            if (node_of(g_players[i].id) == g_node && nlocal < MAXP)
                local_ids[nlocal++] = g_players[i].id;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (was_node) {
        for (int i = 0; i < nlocal; i++)
            broadcast_wire(W_DEL, local_ids[i], 0, NULL, 0, 0);
    }

    pthread_mutex_lock(&g_lock);
    g_session_gen++;
    while (g_nplayers > 0) del_player(g_players[0].id, 0, NULL, NULL, 0);
    while (g_head) { dp_msg_t *m = g_head; g_head = m->next; free(m); }
    g_tail = NULL;
    up = g_up; ls = g_listen; u = g_udp;
    g_up = g_listen = g_udp = DP_INVALID_SOCK;
    for (int i = 0; i < MAX_DOWN; i++) { downs[i] = g_down[i]; g_down[i] = DP_INVALID_SOCK; }
    g_node = 0;
    g_next_id = 1;
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < MAX_DOWN; i++) {
        if (downs[i] != DP_INVALID_SOCK) dp_shut_sock(downs[i]);
    }
    if (up != DP_INVALID_SOCK) { dp_shut_sock(up); }
    if (ls != DP_INVALID_SOCK) { dp_shut_sock(ls); dp_close_sock(ls); }
    if (u  != DP_INVALID_SOCK) { dp_shut_sock(u);  dp_close_sock(u);  }
    return DP_OK;
}

static void dp_Close(void) { RET(do_close(), 1); }

static uint32_t do_create_entity(int wide, uint32_t id_out_va, const dp_name_t *nm,
                                 uint32_t ev, dp_id_t parent, int group,
                                 const void *data, uint32_t size) {
    if (!id_out_va) return DPERR_INVALIDPARAMS;
    net_up();

    wire_player_t w;
    memset(&w, 0, sizeof w);
    w.group = (uint32_t)group;
    w.parent = parent;
    if (nm) {
        if (nm->shortName) name_in(w.short_name, hle_ptr(nm->shortName), wide);
        if (nm->longName)  name_in(w.long_name,  hle_ptr(nm->longName),  wide);
        else               memcpy(w.long_name, w.short_name, NAMELEN);
    }

    int net_active = 0;
    pthread_mutex_lock(&g_lock);
    w.id = ((uint32_t)g_node << 16) | (g_next_id++ & 0xFFFFu);
    net_active = (g_node != 0);
    add_player(&w, 0, NULL, NULL, 0);
    dp_player_t *p = find_player(w.id);
    if (p) {
        p->event = ev;
        if (data && size) set_player_data(p, data, size);
    }
    pthread_mutex_unlock(&g_lock);

    if (net_active) {
        uint32_t dlen = (data && size) ? size : 0u;
        uint8_t *b = (uint8_t *)malloc(sizeof w + dlen);
        if (b) {
            memcpy(b, &w, sizeof w);
            if (dlen) memcpy(b + sizeof w, data, dlen);
            broadcast_wire(W_ADD, w.id, 0, b, (uint32_t)sizeof w + dlen, 0);
            free(b);
        }
    }
    MEM32(id_out_va) = w.id;
    LOG("Create%s \"%s\" -> 0x%08X (ev=0x%X, data=%u)\n",
        group ? "Group" : "Player", w.short_name, w.id, ev, size);
    return DP_OK;
}

static void dp_CreatePlayer(void) {       /* (this, &id, DPNAME*, hEvent, data, size, flags) */
    uint32_t self = A32(0);
    const dp_name_t *nm = (const dp_name_t *)APTR(2);
    uint32_t hr = do_create_entity(obj_wide(self), A32(1), nm, A32(3), 0, 0, APTR(4), A32(5));
    RET(hr, 7);
}

static void dp_CreateGroup(void) {        /* (this, &id, DPNAME*, data, size, flags) */
    uint32_t self = A32(0);
    const dp_name_t *nm = (const dp_name_t *)APTR(2);
    uint32_t hr = do_create_entity(obj_wide(self), A32(1), nm, 0, 0, 1, APTR(3), A32(4));
    RET(hr, 6);
}

static void dp_AddPlayerToGroup(void) {   /* (this, idGroup, idPlayer) */
    dp_id_t grp = A32(1), pl = A32(2);
    LOG("AddPlayerToGroup 0x%08X 0x%08X\n", grp, pl);
    pthread_mutex_lock(&g_lock);
    dp_group_member(grp, pl, 1, 0, NULL, NULL, 0);
    int net_active = (g_node != 0);
    pthread_mutex_unlock(&g_lock);
    if (net_active) broadcast_wire(W_JOINGROUP, pl, grp, NULL, 0, 0);
    RET(DP_OK, 3);
}

static void dp_DeletePlayerFromGroup(void) { /* (this, idGroup, idPlayer) */
    dp_id_t grp = A32(1), pl = A32(2);
    LOG("DeletePlayerFromGroup 0x%08X 0x%08X\n", grp, pl);
    pthread_mutex_lock(&g_lock);
    dp_group_member(grp, pl, 0, 0, NULL, NULL, 0);
    int net_active = (g_node != 0);
    pthread_mutex_unlock(&g_lock);
    if (net_active) broadcast_wire(W_LEAVEGROUP, pl, grp, NULL, 0, 0);
    RET(DP_OK, 3);
}

static void dp_Destroy(void) {            /* (this, id) */
    dp_id_t id = A32(1);
    LOG("Destroy 0x%08X\n", id);
    pthread_mutex_lock(&g_lock);
    del_player(id, 0, NULL, NULL, 0);
    int net_active = (g_node != 0);
    pthread_mutex_unlock(&g_lock);
    if (net_active) broadcast_wire(W_DEL, id, 0, NULL, 0, 0);
    RET(DP_OK, 2);
}

static uint32_t do_enum_players(int wide, dp_id_t group, uint32_t flags,
                                uint32_t cb_va, uint32_t ctx_va, int groups, int v1) {
    if (!cb_va) return DPERR_INVALIDPARAMS;
    dp_player_t list[MAXP];
    int n = 0;

    pthread_mutex_lock(&g_lock);
    dp_player_t *g = group ? find_player(group) : NULL;
    for (int i = 0; i < g_nplayers; i++) {
        dp_player_t *p = &g_players[i];
        if (p->group != groups) continue;
        if (g) {
            int in = 0;
            for (int j = 0; j < g->nmembers; j++) if (g->members[j] == p->id) { in = 1; break; }
            if (!in) continue;
        }
        int local = (node_of(p->id) == g_node);
        if ((flags & DPENUMPLAYERS_LOCAL) && !local) continue;
        if ((flags & DPENUMPLAYERS_REMOTE) && local) continue;
        list[n++] = *p;
    }
    int cur_node = g_node;
    pthread_mutex_unlock(&g_lock);

    LOG("Enum%s(group=0x%08X, flags=0x%X): %d\n", groups ? "Groups" : "Players", group, flags, n);
    for (int i = 0; i < n; i++) {
        uint32_t mark = hle_scratch_mark();
        uint8_t sb[2 * NAMELEN], lb[2 * NAMELEN];
        uint32_t sl = name_out(sb, list[i].short_name, v1 ? 0 : wide);
        uint32_t ll = name_out(lb, list[i].long_name,  v1 ? 0 : wide);
        uint32_t s_va = hle_scratch_copy(sb, sl);
        uint32_t l_va = hle_scratch_copy(lb, ll);
        uint32_t f = (node_of(list[i].id) == cur_node ? DPENUMPLAYERS_LOCAL : DPENUMPLAYERS_REMOTE) |
                     (groups ? DPENUMPLAYERS_GROUP : 0u);
        uint32_t cont;
        if (v1) {
            uint32_t args[5] = { list[i].id, s_va, l_va, f, ctx_va };
            cont = hle_call_guest(cb_va, 5, args);
        } else {
            dp_name_t nm = { (uint32_t)sizeof nm, 0, s_va, l_va };
            uint32_t nm_va = hle_scratch_copy(&nm, sizeof nm);
            uint32_t args[5] = { list[i].id, groups ? 0u : 1u, nm_va, f, ctx_va };
            cont = hle_call_guest(cb_va, 5, args);
        }
        hle_scratch_release(mark);
        if (!cont) break;
    }
    return DP_OK;
}

static void dp_EnumGroupPlayers(void) {   /* (this, group, inst, cb, ctx, flags) */
    RET(do_enum_players(obj_wide(A32(0)), A32(1), A32(5), A32(3), A32(4), 0, 0), 6);
}
static void dp_EnumGroups(void) {         /* (this, inst, cb, ctx, flags) */
    RET(do_enum_players(obj_wide(A32(0)), 0, A32(4), A32(2), A32(3), 1, 0), 5);
}
static void dp_EnumPlayers(void) {        /* (this, inst, cb, ctx, flags) */
    RET(do_enum_players(obj_wide(A32(0)), 0, A32(4), A32(2), A32(3), 0, 0), 5);
}

static void dp_EnumSessions(void) {       /* (this, lpsd, timeout, cb, ctx, flags) */
    uint32_t self = A32(0);
    const dp_session_desc2_t *want = (const dp_session_desc2_t *)APTR(1);
    uint32_t timeout = A32(2);
    uint32_t cb_va = A32(3);
    uint32_t ctx_va = A32(4);
    uint32_t flags = A32(5);

    if (!cb_va && !(flags & DPENUMSESSIONS_STOPASYNC)) RET(DPERR_INVALIDPARAMS, 6);
    net_up();
    int wide = obj_wide(self);
    g_wide = wide;

    if (flags & DPENUMSESSIONS_STOPASYNC) {
        __sync_lock_test_and_set(&g_async, 0);
        LOG("EnumSessions STOPASYNC\n");
        RET(DP_OK, 6);
    }

    dp_guid_t app = want ? want->guidApplication : kNull;
    if (flags & DPENUMSESSIONS_ASYNC) {
        if (!__sync_lock_test_and_set(&g_async, 1)) {
            pthread_mutex_lock(&g_lock);
            g_async_app = app;
            pthread_mutex_unlock(&g_lock);
            pthread_t th;
            if (pthread_create(&th, NULL, async_finder_thread, NULL) == 0) pthread_detach(th);
            hle_block_begin();
            usleep(250000);
            hle_block_end();
        }
    }

    for (int round = 0; round < 10; round++) {
        if (!(flags & DPENUMSESSIONS_ASYNC)) {
            pthread_mutex_lock(&g_lock);
            g_nfound = 0;
            pthread_mutex_unlock(&g_lock);
            uint32_t wait_ms = (timeout && timeout < 1200u) ? timeout : 800u;
            hle_block_begin();
            find_sessions(&app, wait_ms);
            hle_block_end();
        }

        struct { dp_session_desc2_t sd; char name[NAMELEN]; } list[16];
        int n = 0;
        uint32_t now = hle_ticks_ms();
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_nfound; i++) {
            if (now - g_found[i].seen > 5000u) continue;
            if ((flags & DPENUMSESSIONS_AVAILABLE) &&
                (g_found[i].sd.dwFlags & (DPSESSION_JOINDISABLED | DPSESSION_NEWPLAYERSDISABLED)))
                continue;
            list[n].sd = g_found[i].sd;
            memcpy(list[n].name, g_found[i].name, NAMELEN);
            n++;
        }
        pthread_mutex_unlock(&g_lock);

        LOG("EnumSessions(flags=0x%X, timeout=%u): %d found\n", flags, timeout, n);
        for (int i = 0; i < n; i++) {
            uint32_t mark = hle_scratch_mark();
            uint8_t nb[2 * NAMELEN];
            uint32_t nl = name_out(nb, list[i].name, wide);
            uint32_t name_va = hle_scratch_copy(nb, nl);
            list[i].sd.dwSize = (uint32_t)sizeof(dp_session_desc2_t);
            list[i].sd.name = name_va;
            list[i].sd.password = 0;
            uint32_t sd_va = hle_scratch_copy(&list[i].sd, sizeof list[i].sd);
            uint32_t t_va = hle_scratch_copy(&timeout, 4);
            uint32_t args[4] = { sd_va, t_va, 0, ctx_va };
            uint32_t cont = hle_call_guest(cb_va, 4, args);
            hle_scratch_release(mark);
            if (!cont) RET(DP_OK, 6);
        }

        uint32_t mark = hle_scratch_mark();
        uint32_t t_va = hle_scratch_copy(&timeout, 4);
        uint32_t args[4] = { 0, t_va, DPESC_TIMEDOUT, ctx_va };
        uint32_t cont = hle_call_guest(cb_va, 4, args);
        timeout = MEM32(t_va);
        hle_scratch_release(mark);
        if (!cont || (flags & DPENUMSESSIONS_ASYNC)) break;
    }
    RET(DP_OK, 6);
}

static uint32_t fill_caps(uint32_t caps_va) {
    if (!caps_va) return DPERR_INVALIDPARAMS;
    uint32_t sz = MEM32(caps_va);
    if (sz < 4) return DPERR_INVALIDPARAMS;
    dp_caps_t c;
    memset(&c, 0, sizeof c);
    c.dwSize = sz;
    c.dwFlags = (g_node == 1 ? DPCAPS_ISHOST : 0u) | DPCAPS_GUARANTEEDOPTIMIZED;
    c.dwMaxBufferSize = 65000u;
    c.dwMaxPlayers = MAXP;
    c.dwHundredBaud = 1000000u;
    c.dwLatency = 20u;
    c.dwMaxLocalPlayers = MAXP;
    c.dwTimeout = 5000u;
    uint32_t copy = sz < (uint32_t)sizeof c ? sz : (uint32_t)sizeof c;
    memcpy(hle_ptr(caps_va), &c, copy);
    if (sz > sizeof c) memset((uint8_t *)hle_ptr(caps_va) + sizeof c, 0, sz - sizeof c);
    return DP_OK;
}

static void dp_GetCaps(void) { RET(fill_caps(A32(1)), 3); }
static void dp_GetPlayerCaps(void) { RET(fill_caps(A32(2)), 4); }

static void dp_GetData(void) {            /* (this, id, data, &size, flags) */
    dp_id_t id = A32(1);
    uint32_t data_va = A32(2);
    uint32_t size_va = A32(3);
    if (!size_va) RET(DPERR_INVALIDPARAMS, 5);
    uint32_t cap = MEM32(size_va);

    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    uint32_t hr = DPERR_INVALIDPLAYER;
    if (p) {
        if (!data_va || cap < p->dsize) {
            hr = p->dsize ? DPERR_BUFFERTOOSMALL : DP_OK;
        } else {
            if (p->dsize && p->data) memcpy(hle_ptr(data_va), p->data, p->dsize);
            hr = DP_OK;
        }
        MEM32(size_va) = p->dsize;
    }
    pthread_mutex_unlock(&g_lock);
    RET(hr, 5);
}

static void dp_SetData(void) {            /* (this, id, data, size, flags) */
    dp_id_t id = A32(1);
    const void *data = APTR(2);
    uint32_t size = A32(3);
    uint32_t flags = A32(4);

    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    int found = (p != NULL);
    int net_active = (g_node != 0);
    if (p) set_player_data(p, data, size);
    pthread_mutex_unlock(&g_lock);

    if (!found) RET(DPERR_INVALIDPLAYER, 5);
    if (net_active && !(flags & DPSET_LOCAL)) broadcast_wire(W_PDATA, id, 0, data, size, 0);
    LOG("SetData 0x%08X: %u bytes\n", id, size);
    RET(DP_OK, 5);
}

static void dp_GetName(void) {            /* (this, id, DPNAME*, &size) */
    uint32_t self = A32(0);
    dp_id_t id = A32(1);
    uint32_t data_va = A32(2);
    uint32_t size_va = A32(3);
    if (!size_va) RET(DPERR_INVALIDPARAMS, 4);

    char sn[NAMELEN], ln[NAMELEN];
    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    int found = (p != NULL);
    if (p) { memcpy(sn, p->short_name, NAMELEN); memcpy(ln, p->long_name, NAMELEN); }
    pthread_mutex_unlock(&g_lock);

    if (!found) RET(DPERR_INVALIDPLAYER, 4);
    int wide = obj_wide(self);
    uint8_t sb[2 * NAMELEN], lb[2 * NAMELEN];
    uint32_t sl = name_out(sb, sn, wide);
    uint32_t ll = name_out(lb, ln, wide);
    uint32_t need = (uint32_t)sizeof(dp_name_t) + sl + ll;
    if (!data_va || MEM32(size_va) < need) {
        MEM32(size_va) = need;
        RET(DPERR_BUFFERTOOSMALL, 4);
    }
    uint8_t *dst = (uint8_t *)hle_ptr(data_va);
    dp_name_t nm;
    nm.dwSize = (uint32_t)sizeof nm;
    nm.dwFlags = 0;
    nm.shortName = data_va + (uint32_t)sizeof nm;
    nm.longName  = data_va + (uint32_t)sizeof nm + sl;
    memcpy(dst, &nm, sizeof nm);
    memcpy(dst + sizeof nm, sb, sl);
    memcpy(dst + sizeof nm + sl, lb, ll);
    MEM32(size_va) = need;
    RET(DP_OK, 4);
}

static void dp_SetName(void) {            /* (this, id, DPNAME*, flags) */
    uint32_t self = A32(0);
    dp_id_t id = A32(1);
    const dp_name_t *nm = (const dp_name_t *)APTR(2);
    uint32_t flags = A32(3);
    int wide = obj_wide(self);

    char buf[2 * NAMELEN];
    memset(buf, 0, sizeof buf);
    if (nm) {
        if (nm->shortName) name_in(buf, hle_ptr(nm->shortName), wide);
        if (nm->longName)  name_in(buf + NAMELEN, hle_ptr(nm->longName), wide);
        else               memcpy(buf + NAMELEN, buf, NAMELEN);
    }

    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    int found = (p != NULL);
    int net_active = (g_node != 0);
    if (p) {
        memcpy(p->short_name, buf, NAMELEN);
        memcpy(p->long_name, buf + NAMELEN, NAMELEN);
    }
    pthread_mutex_unlock(&g_lock);

    if (!found) RET(DPERR_INVALIDPLAYER, 4);
    if (net_active && !(flags & DPSET_LOCAL)) broadcast_wire(W_PNAME, id, 0, buf, sizeof buf, 0);
    RET(DP_OK, 4);
}

static void dp_GetMessageCount(void) {    /* (this, idPlayer, &count) */
    dp_id_t id = A32(1);
    uint32_t out_va = A32(2);
    uint32_t c = 0;
    pthread_mutex_lock(&g_lock);
    for (dp_msg_t *m = g_head; m; m = m->next)
        if (!id || m->to == id || m->to == 0) c++;
    pthread_mutex_unlock(&g_lock);
    if (out_va) MEM32(out_va) = c;
    RET(DP_OK, 3);
}

static void dp_GetMessageQueue(void) {    /* (this, idFrom, idTo, flags, &nmsgs, &nbytes) */
    dp_id_t from = A32(1), to = A32(2);
    uint32_t flags = A32(3), nmsgs_va = A32(4), nbytes_va = A32(5);
    uint32_t n = 0, b = 0;
    if (!flags || (flags & DPMESSAGEQUEUE_RECEIVE)) {
        pthread_mutex_lock(&g_lock);
        for (dp_msg_t *m = g_head; m; m = m->next) {
            if ((!to || m->to == to || !m->to) && (!from || m->from == from)) {
                n++;
                b += m->size;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }
    if (nmsgs_va)  MEM32(nmsgs_va) = n;
    if (nbytes_va) MEM32(nbytes_va) = b;
    RET(DP_OK, 6);
}

static void dp_GetFlags(void) {           /* (this, id, &flags) */
    dp_id_t id = A32(1);
    uint32_t out_va = A32(2);
    if (!out_va) RET(DPERR_INVALIDPARAMS, 3);
    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    uint32_t fl = (p && node_of(id) == g_node) ? DPPLAYER_LOCAL : 0u;
    pthread_mutex_unlock(&g_lock);
    MEM32(out_va) = fl;
    RET(p ? DP_OK : DPERR_INVALIDPLAYER, 3);
}

static void dp_GetSessionDesc(void) {     /* (this, data, &size) */
    uint32_t self = A32(0);
    uint32_t data_va = A32(1);
    uint32_t size_va = A32(2);
    if (!size_va) RET(DPERR_INVALIDPARAMS, 3);

    int wide = obj_wide(self);
    dp_session_desc2_t sd;
    char sname[NAMELEN];
    pthread_mutex_lock(&g_lock);
    int active = (g_node != 0);
    sd = g_sd;
    memcpy(sname, g_session_name, NAMELEN);
    pthread_mutex_unlock(&g_lock);

    if (!active) {
        /* Local-only fallback if called before Open */
        uint32_t need = (uint32_t)sizeof(dp_session_desc2_t);
        if (!data_va || MEM32(size_va) < need) { MEM32(size_va) = need; RET(DPERR_BUFFERTOOSMALL, 3); }
        memset(hle_ptr(data_va), 0, need);
        MEM32(data_va) = need;
        MEM32(size_va) = need;
        RET(DP_OK, 3);
    }

    uint8_t nb[2 * NAMELEN];
    uint32_t nl = name_out(nb, sname, wide);
    uint32_t need = (uint32_t)sizeof(dp_session_desc2_t) + nl;
    if (!data_va || MEM32(size_va) < need) {
        MEM32(size_va) = need;
        RET(DPERR_BUFFERTOOSMALL, 3);
    }
    sd.dwSize = (uint32_t)sizeof sd;
    sd.name = data_va + (uint32_t)sizeof sd;
    sd.password = 0;
    uint8_t *dst = (uint8_t *)hle_ptr(data_va);
    memcpy(dst, &sd, sizeof sd);
    memcpy(dst + sizeof sd, nb, nl);
    MEM32(size_va) = need;
    RET(DP_OK, 3);
}

static uint32_t do_set_session_desc(int wide, const dp_session_desc2_t *sd, const void *raw_name_ptr) {
    if (!sd) return DPERR_INVALIDPARAMS;
    if (g_node != 1) return DPERR_ACCESSDENIED;

    uint8_t w[sizeof(dp_session_desc2_t) + NAMELEN];
    pthread_mutex_lock(&g_lock);
    uint32_t cur = g_sd.dwCurrentPlayers;
    dp_guid_t inst = g_sd.guidInstance;
    g_sd = *sd;
    g_sd.dwSize = (uint32_t)sizeof g_sd;
    g_sd.dwCurrentPlayers = cur;
    g_sd.guidInstance = inst;
    if (raw_name_ptr) name_in(g_session_name, raw_name_ptr, wide);
    else if (sd->name) name_in(g_session_name, hle_ptr(sd->name), wide);
    g_sd.name = 0;
    g_sd.password = 0;
    memcpy(w, &g_sd, sizeof g_sd);
    memcpy(w + sizeof g_sd, g_session_name, NAMELEN);
    pthread_mutex_unlock(&g_lock);

    broadcast_wire(W_SDESC, 0, 0, w, sizeof w, 0);
    LOG("SetSessionDesc \"%s\" flags=0x%X u1=0x%X\n", g_session_name, g_sd.dwFlags, g_sd.u1);
    return DP_OK;
}

static void dp_SetSessionDesc(void) {     /* (this, sd, flags) */
    RET(do_set_session_desc(obj_wide(A32(0)), (const dp_session_desc2_t *)APTR(1), NULL), 3);
}

static void dp_Initialize(void) {         /* (this, guid) */
    net_up();
    LOG("Initialize\n");
    RET(g_node ? DPERR_ALREADYINITIALIZED : DP_OK, 2);
}

static void dp_Open(void) {               /* (this, lpsd, flags) */
    uint32_t self = A32(0);
    uint32_t sd_va = A32(1);
    uint32_t flags = A32(2);
    if (!sd_va) RET(DPERR_INVALIDPARAMS, 3);
    net_up();

    int wide = obj_wide(self);
    g_wide = wide;
    if (g_node) RET(DPERR_ALREADYINITIALIZED, 3);
    __sync_lock_test_and_set(&g_async, 0);

    dp_session_desc2_t sd;
    memcpy(&sd, hle_ptr(sd_va), sizeof sd);

    if (flags & DPOPEN_CREATE) {
        pthread_mutex_lock(&g_lock);
        g_sd = sd;
        g_sd.dwSize = (uint32_t)sizeof g_sd;
        g_sd.dwCurrentPlayers = 0;
        if (guid_eq(&g_sd.guidInstance, &kNull)) g_sd.guidInstance = new_guid();
        name_in(g_session_name, sd.name ? hle_ptr(sd.name) : NULL, wide);
        g_sd.name = 0;
        g_sd.password = 0;
        dp_guid_t inst = g_sd.guidInstance;
        pthread_mutex_unlock(&g_lock);

        /* Write generated guidInstance back into caller's struct as DirectPlay does. */
        memcpy((uint8_t *)hle_ptr(sd_va) + 8, &inst, 16);

        uint32_t hr = host_session();
        LOG("Open(CREATE) \"%s\" max=%u -> 0x%08X\n", g_session_name, g_sd.dwMaxPlayers, hr);
        RET(hr, 3);
    }

    /* DPOPEN_JOIN */
    struct sockaddr_in at;
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfound; i++) {
        if (guid_eq(&g_found[i].sd.guidInstance, &sd.guidInstance) ||
            guid_eq(&sd.guidInstance, &kNull)) {
            at = g_found[i].at;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (!found) {
        /* One quick UDP probe if caller didn't enumerate immediately before Open. */
        hle_block_begin();
        find_sessions(&sd.guidApplication, 400);
        hle_block_end();
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_nfound; i++) {
            if (guid_eq(&g_found[i].sd.guidInstance, &sd.guidInstance) ||
                guid_eq(&sd.guidInstance, &kNull)) {
                at = g_found[i].at;
                found = 1;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }

    uint32_t hr;
    if (found) {
        hle_block_begin();
        hr = join_at(&at);
        hle_block_end();
    } else if (guid_eq(&sd.guidInstance, &kNull) && g_init_addr[0]) {
        char addr_copy[NAMELEN];
        snprintf(addr_copy, sizeof addr_copy, "%s", g_init_addr);
        hle_block_begin();
        hr = join_session_addr(addr_copy);
        hle_block_end();
    } else {
        LOG("Open(JOIN): no such session\n");
        hr = DPERR_NOSESSIONS;
    }
    LOG("Open(JOIN) -> 0x%08X\n", hr);
    RET(hr, 3);
}

static void dp_Receive(void) {            /* (this, &from, &to, flags, data, &size) */
    uint32_t from_va = A32(1);
    uint32_t to_va   = A32(2);
    uint32_t flags   = A32(3);
    uint32_t data_va = A32(4);
    uint32_t size_va = A32(5);
    if (!size_va) RET(DPERR_INVALIDPARAMS, 6);

    dp_id_t want_from = from_va ? MEM32(from_va) : 0u;
    dp_id_t want_to   = to_va   ? MEM32(to_va)   : 0u;
    uint32_t cap      = MEM32(size_va);

    pthread_mutex_lock(&g_lock);
    dp_msg_t *m, *prev = NULL;
    for (m = g_head; m; prev = m, m = m->next) {
        if ((flags & DPRECEIVE_TOPLAYER) && to_va && m->to != want_to && m->to != 0) continue;
        if ((flags & DPRECEIVE_FROMPLAYER) && from_va && m->from != want_from) continue;
        break;
    }
    uint32_t hr = DPERR_NOMESSAGES;
    if (m) {
        if (!data_va || cap < m->size) {
            MEM32(size_va) = m->size;
            hr = DPERR_BUFFERTOOSMALL;
        } else {
            uint8_t *dst = (uint8_t *)hle_ptr(data_va);
            if (m->size) memcpy(dst, m->data, m->size);
            if (m->from == 0) sysmsg_fix(dst, data_va, m->size);
            MEM32(size_va) = m->size;
            if (from_va) MEM32(from_va) = m->from;
            if (to_va)   MEM32(to_va)   = m->to;
            if (!(flags & DPRECEIVE_PEEK)) {
                if (prev) prev->next = m->next; else g_head = m->next;
                if (g_tail == m) g_tail = prev;
                if (dp_trace() && m->from == 0 && m->size >= 4) {
                    uint32_t st;
                    memcpy(&st, m->data, 4);
                    LOG("Receive sysmsg 0x%04X (%u bytes)\n", st, m->size);
                }
                free(m);
            }
            hr = DP_OK;
        }
    }
    pthread_mutex_unlock(&g_lock);
    RET(hr, 6);
}

static uint32_t do_send(dp_id_t from, dp_id_t to, const void *data, uint32_t size) {
    if (!data && size) return DPERR_INVALIDPARAMS;
    uint32_t evs[MAXP];
    int nevs = 0;

    pthread_mutex_lock(&g_lock);
    deliver_local(from, to, data, size, evs, &nevs, MAXP);
    dp_player_t *t = to ? find_player(to) : NULL;
    int remote = g_node != 0 && (!to || node_of(to) != g_node || (t && t->group));
    pthread_mutex_unlock(&g_lock);

    fire_events(evs, nevs, 1);
    if (remote) broadcast_wire(W_DATA, from, to, data, size, 0);
    return DP_OK;
}

static void dp_Send(void) {               /* (this, from, to, flags, data, size) */
    RET(do_send(A32(1), A32(2), APTR(4), A32(5)), 6);
}

static void dp_SendEx(void) {             /* (this, from, to, flags, data, size, prio, timeout, ctx, &msgid) */
    if (A32(9)) MEM32(A32(9)) = 0;
    RET(do_send(A32(1), A32(2), APTR(4), A32(5)), 10);
}

static void dp_CancelMessage(void)  { RET(DP_OK, 3); }
static void dp_CancelPriority(void) { RET(DP_OK, 4); }

static void dp_EnumConnections(void) {    /* (this, guidApp, cb, ctx, flags) */
    uint32_t self = A32(0);
    uint32_t cb_va = A32(2);
    uint32_t ctx_va = A32(3);
    uint32_t flags = A32(4);
    if (!cb_va) RET(DPERR_INVALIDPARAMS, 5);
    if (flags && !(flags & DPCONNECTION_DIRECTPLAY)) RET(DP_OK, 5);

    ensure_vtables_and_objs();
    int wide = obj_wide(self);
    uint32_t mark = hle_scratch_mark();
    uint8_t addr[64], nb[2 * NAMELEN];
    uint32_t an = addr_make(addr, &kTCPIP, NULL, NULL, 0);
    uint32_t nl = ascii_out(nb, "Internet TCP/IP Connection For DirectPlay", wide);
    uint32_t addr_va = hle_scratch_copy(addr, an);
    uint32_t nb_va = hle_scratch_copy(nb, nl);
    dp_name_t nm = { (uint32_t)sizeof nm, 0, nb_va, nb_va };
    uint32_t nm_va = hle_scratch_copy(&nm, sizeof nm);

    LOG("EnumConnections\n");
    uint32_t args[6] = { g_tcpip_guid_va, addr_va, an, nm_va, DPCONNECTION_DIRECTPLAY, ctx_va };
    hle_call_guest(cb_va, 6, args);
    hle_scratch_release(mark);
    RET(DP_OK, 5);
}

static void dp_InitializeConnection(void) { /* (this, lpConnection, flags) */
    const uint8_t *conn = (const uint8_t *)APTR(1);
    net_up();
    uint32_t total = 0;
    if (conn && guid_eq(conn, &kTotalSize)) memcpy(&total, conn + 20, 4);
    addr_parse(conn, (total && total < 4096u) ? total : 0u, g_init_addr, &g_init_port);
    LOG("InitializeConnection host=\"%s\" port=%d\n", g_init_addr, g_init_port);
    RET(g_node ? DPERR_ALREADYINITIALIZED : DP_OK, 3);
}

/* ---- IDirectPlay (v1) methods ---- */

static void dp1_CreatePlayer(void) {      /* (this, &id, friendly, formal, &event) */
    uint32_t ev_va = A32(4);
    uint32_t ev = ev_va ? MEM32(ev_va) : 0u;
    dp_name_t nm = { (uint32_t)sizeof nm, 0, A32(2), A32(3) };
    RET(do_create_entity(0, A32(1), &nm, ev, 0, 0, NULL, 0), 5);
}

static void dp1_CreateGroup(void) {       /* (this, &id, friendly, formal) */
    dp_name_t nm = { (uint32_t)sizeof nm, 0, A32(2), A32(3) };
    RET(do_create_entity(0, A32(1), &nm, 0, 0, 1, NULL, 0), 4);
}

static void dp1_EnableNewPlayers(void) {  /* (this, bEnable) */
    uint32_t on = A32(1);
    LOG("IDirectPlay::EnableNewPlayers(%u)\n", on);
    if (g_node != 1) RET(DP_OK, 2);

    dp_session_desc2_t sd;
    char sname[NAMELEN];
    pthread_mutex_lock(&g_lock);
    sd = g_sd;
    memcpy(sname, g_session_name, NAMELEN);
    pthread_mutex_unlock(&g_lock);

    if (on) sd.dwFlags &= ~(DPSESSION_NEWPLAYERSDISABLED | DPSESSION_JOINDISABLED);
    else    sd.dwFlags |=  (DPSESSION_NEWPLAYERSDISABLED | DPSESSION_JOINDISABLED);
    sd.name = 0;
    RET(do_set_session_desc(g_wide, &sd, sname), 2);
}

static void dp1_EnumGroupPlayers(void) {  /* (this, group, cb, ctx, flags) */
    RET(do_enum_players(0, A32(1), A32(4), A32(2), A32(3), 0, 1), 5);
}
static void dp1_EnumGroups(void) {        /* (this, session, cb, ctx, flags) */
    RET(do_enum_players(0, 0, A32(4), A32(2), A32(3), 1, 1), 5);
}
static void dp1_EnumPlayers(void) {       /* (this, session, cb, ctx, flags) */
    RET(do_enum_players(0, 0, A32(4), A32(2), A32(3), 0, 1), 5);
}
static void dp1_GetCaps(void) { RET(fill_caps(A32(1)), 2); }
static void dp1_GetPlayerCaps(void) { RET(fill_caps(A32(2)), 3); }

static void dp1_GetPlayerName(void) {     /* (this, id, friendly, &fn, formal, &ln) */
    dp_id_t id = A32(1);
    char *f = ASTR(2), *l = ASTR(4);
    uint32_t fn_va = A32(3), ln_va = A32(5);

    char sn[NAMELEN], ln[NAMELEN];
    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    int found = (p != NULL);
    if (p) { memcpy(sn, p->short_name, NAMELEN); memcpy(ln, p->long_name, NAMELEN); }
    pthread_mutex_unlock(&g_lock);

    if (!found) RET(DPERR_INVALIDPLAYER, 6);
    uint32_t sneed = (uint32_t)strnlen(sn, NAMELEN - 1) + 1u;
    uint32_t lneed = (uint32_t)strnlen(ln, NAMELEN - 1) + 1u;
    uint32_t hr = DP_OK;
    if (fn_va) {
        if (!f || MEM32(fn_va) < sneed) hr = DPERR_BUFFERTOOSMALL;
        else { memcpy(f, sn, sneed - 1); f[sneed - 1] = 0; }
        MEM32(fn_va) = sneed;
    }
    if (ln_va) {
        if (!l || MEM32(ln_va) < lneed) hr = DPERR_BUFFERTOOSMALL;
        else { memcpy(l, ln, lneed - 1); l[lneed - 1] = 0; }
        MEM32(ln_va) = lneed;
    }
    RET(hr, 6);
}

static void dp1_SetPlayerName(void) {     /* (this, id, friendly, formal) */
    dp_id_t id = A32(1);
    char buf[2 * NAMELEN];
    memset(buf, 0, sizeof buf);
    if (A32(2)) name_in(buf, APTR(2), 0);
    if (A32(3)) name_in(buf + NAMELEN, APTR(3), 0);
    else        memcpy(buf + NAMELEN, buf, NAMELEN);

    pthread_mutex_lock(&g_lock);
    dp_player_t *p = find_player(id);
    int found = (p != NULL);
    int net_active = (g_node != 0);
    if (p) { memcpy(p->short_name, buf, NAMELEN); memcpy(p->long_name, buf + NAMELEN, NAMELEN); }
    pthread_mutex_unlock(&g_lock);

    if (!found) RET(DPERR_INVALIDPLAYER, 4);
    if (net_active) broadcast_wire(W_PNAME, id, 0, buf, sizeof buf, 0);
    RET(DP_OK, 4);
}

static void dp1_SaveSession(void) { RET(DP_OK, 2); }

/* ---- IDirectPlayLobby / 2 / 3 methods ---- */

static void copy_cstr(char *to, size_t cap, const char *from) {
    to[0] = 0;
    if (!from) return;
    size_t n = strnlen(from, cap - 1);
    memcpy(to, from, n);
    to[n] = 0;
}

static void lb_CreateAddress(void) {      /* (this, guidSP, guidType, data, size, addr, &addrSize) */
    const dp_guid_t *sp   = (const dp_guid_t *)APTR(1);
    const dp_guid_t *type = (const dp_guid_t *)APTR(2);
    const void *data      = APTR(3);
    uint32_t size         = A32(4);
    uint8_t *addr         = (uint8_t *)APTR(5);
    uint32_t asize_va     = A32(6);
    if (!asize_va) RET(DPERR_INVALIDPARAMS, 7);

    uint32_t need = addr_make(NULL, sp, type, data, size);
    LOG("Lobby::CreateAddress(size=%u, cap=%u)\n", size, MEM32(asize_va));
    if (!addr || MEM32(asize_va) < need) {
        MEM32(asize_va) = need;
        RET(DPERR_BUFFERTOOSMALL, 7);
    }
    MEM32(asize_va) = addr_make(addr, sp, type, data, size);
    RET(DP_OK, 7);
}

static void lb_CreateCompoundAddress(void) { /* (this, lpElements, count, addr, &addrSize) */
    const dp_compound_elem_t *elems = (const dp_compound_elem_t *)APTR(1);
    uint32_t count    = A32(2);
    uint8_t *addr     = (uint8_t *)APTR(3);
    uint32_t asize_va = A32(4);
    if (!asize_va || (count && !elems)) RET(DPERR_INVALIDPARAMS, 5);

    uint32_t total = 24u; /* DPAID_TotalSize chunk */
    for (uint32_t i = 0; i < count; i++) {
        if (guid_eq(&elems[i].guidDataType, &kTotalSize)) continue;
        total += 20u + elems[i].dwDataSize;
    }
    LOG("Lobby::CreateCompoundAddress(count=%u, need=%u, cap=%u)\n", count, total, MEM32(asize_va));
    if (!addr || MEM32(asize_va) < total) {
        MEM32(asize_va) = total;
        RET(DPERR_BUFFERTOOSMALL, 5);
    }
    uint32_t at = addr_put(addr, 0, &kTotalSize, &total, 4);
    for (uint32_t i = 0; i < count; i++) {
        if (guid_eq(&elems[i].guidDataType, &kTotalSize)) continue;
        const void *ed = elems[i].lpData ? hle_ptr(elems[i].lpData) : NULL;
        at = addr_put(addr, at, &elems[i].guidDataType, ed, elems[i].dwDataSize);
    }
    MEM32(asize_va) = at;
    RET(DP_OK, 5);
}

static void lb_EnumAddress(void) {        /* (this, cb, lpAddress, dwSize, ctx) */
    uint32_t cb_va   = A32(1);
    uint32_t addr_va = A32(2);
    uint32_t size    = A32(3);
    uint32_t ctx_va  = A32(4);
    if (!cb_va || !addr_va) RET(DPERR_INVALIDPARAMS, 5);

    const uint8_t *b = (const uint8_t *)hle_ptr(addr_va);
    LOG("Lobby::EnumAddress(size=%u)\n", size);
    for (uint32_t at = 0; at + 20u <= size; ) {
        uint32_t csz = 0;
        memcpy(&csz, b + at + 16, 4);
        if (csz > size || at + 20u + csz > size) break;
        uint32_t args[4] = { addr_va + at, csz, addr_va + at + 20u, ctx_va };
        if (!hle_call_guest(cb_va, 4, args)) break;
        at += 20u + csz;
    }
    RET(DP_OK, 5);
}

static void lb_EnumAddressTypes(void) {   /* (this, cb, guidSP, ctx, flags) */
    uint32_t cb_va  = A32(1);
    uint32_t ctx_va = A32(3);
    if (!cb_va) RET(DPERR_INVALIDPARAMS, 5);
    uint32_t mark = hle_scratch_mark();
    uint32_t inet_va = hle_scratch_copy(&kINet, 16);
    uint32_t port_va = hle_scratch_copy(&kINetPort, 16);
    uint32_t a1[3] = { inet_va, ctx_va, 0 };
    if (hle_call_guest(cb_va, 3, a1)) {
        uint32_t a2[3] = { port_va, ctx_va, 0 };
        hle_call_guest(cb_va, 3, a2);
    }
    hle_scratch_release(mark);
    RET(DP_OK, 5);
}

static void lb_SetConnectionSettings(void) { /* (this, flags, appID, lpConn) */
    const dp_lconnection_t *c = (const dp_lconnection_t *)APTR(3);
    if (!c) RET(DPERR_INVALIDPARAMS, 4);
    net_up();

    g_conn = *c;
    g_conn_valid = 1;
    if (c->lpSessionDesc) {
        const dp_session_desc2_t *sd = (const dp_session_desc2_t *)hle_ptr(c->lpSessionDesc);
        g_conn_sd = *sd;
        copy_cstr(g_conn_sname, sizeof g_conn_sname, sd->name ? (const char *)hle_ptr(sd->name) : NULL);
        g_conn_sd.name = 0;
        g_conn_sd.password = 0;
    }
    if (c->lpPlayerName) {
        const dp_name_t *nm = (const dp_name_t *)hle_ptr(c->lpPlayerName);
        g_conn_name = *nm;
        copy_cstr(g_conn_short, sizeof g_conn_short, nm->shortName ? (const char *)hle_ptr(nm->shortName) : NULL);
        copy_cstr(g_conn_long,  sizeof g_conn_long,  nm->longName  ? (const char *)hle_ptr(nm->longName)  : NULL);
    }
    if (c->lpAddress && c->dwAddressSize)
        addr_parse((const uint8_t *)hle_ptr(c->lpAddress), c->dwAddressSize, g_conn_addr, &g_conn_port);
    else { g_conn_addr[0] = 0; g_conn_port = 0; }
    LOG("Lobby::SetConnectionSettings flags=0x%X \"%s\" addr=\"%s\" port=%d\n",
        c->dwFlags, g_conn_sname, g_conn_addr, g_conn_port);
    RET(DP_OK, 4);
}

static void lb_GetConnectionSettings(void) { /* (this, appID, data, &size) */
    uint32_t data_va = A32(2);
    uint32_t size_va = A32(3);
    if (!size_va) RET(DPERR_INVALIDPARAMS, 4);
    if (!g_conn_valid) {
        LOG("Lobby::GetConnectionSettings: not lobbied\n");
        MEM32(size_va) = 0;
        RET(DPERR_NOTLOBBIED, 4);
    }
    uint32_t need = (uint32_t)(sizeof(dp_lconnection_t) + sizeof(dp_session_desc2_t) +
                               sizeof(dp_name_t) + NAMELEN * 4u);
    if (!data_va || MEM32(size_va) < need) {
        MEM32(size_va) = need;
        RET(DPERR_BUFFERTOOSMALL, 4);
    }
    uint32_t off_sd = (uint32_t)sizeof(dp_lconnection_t);
    uint32_t off_nm = off_sd + (uint32_t)sizeof(dp_session_desc2_t);
    uint32_t off_s  = off_nm + (uint32_t)sizeof(dp_name_t);

    dp_lconnection_t c = g_conn;
    dp_session_desc2_t sd = g_conn_sd;
    dp_name_t nm = g_conn_name;
    sd.name = data_va + off_s;
    sd.password = 0;
    nm.shortName = data_va + off_s + NAMELEN;
    nm.longName  = data_va + off_s + 2u * NAMELEN;
    c.lpSessionDesc = data_va + off_sd;
    c.lpPlayerName  = data_va + off_nm;
    c.lpAddress     = data_va + off_s + 3u * NAMELEN;
    c.dwAddressSize = (uint32_t)strlen(g_conn_addr) + 1u;

    uint8_t *dst = (uint8_t *)hle_ptr(data_va);
    memcpy(dst, &c, sizeof c);
    memcpy(dst + off_sd, &sd, sizeof sd);
    memcpy(dst + off_nm, &nm, sizeof nm);
    memcpy(dst + off_s, g_conn_sname, NAMELEN);
    memcpy(dst + off_s + NAMELEN, g_conn_short, NAMELEN);
    memcpy(dst + off_s + 2u * NAMELEN, g_conn_long, NAMELEN);
    memcpy(dst + off_s + 3u * NAMELEN, g_conn_addr, NAMELEN);
    MEM32(size_va) = need;
    RET(DP_OK, 4);
}

static uint32_t do_lobby_connect(const uint8_t *iid, uint32_t out_va) {
    if (!out_va) return DPERR_INVALIDPARAMS;
    net_up();
    ensure_vtables_and_objs();
    if (!g_node && g_conn_valid) {
        pthread_mutex_lock(&g_lock);
        g_sd = g_conn_sd;
        g_sd.dwSize = (uint32_t)sizeof g_sd;
        g_sd.dwCurrentPlayers = 0;
        g_sd.name = 0;
        g_sd.password = 0;
        copy_cstr(g_session_name, sizeof g_session_name, g_conn_sname);
        if (!(g_conn.dwFlags & DPLCONNECTION_JOINSESSION) && guid_eq(&g_sd.guidInstance, &kNull))
            g_sd.guidInstance = new_guid();
        pthread_mutex_unlock(&g_lock);

        uint32_t hr;
        if (g_conn.dwFlags & DPLCONNECTION_JOINSESSION) {
            char addr_copy[NAMELEN];
            snprintf(addr_copy, sizeof addr_copy, "%s", g_conn_addr[0] ? g_conn_addr : "127.0.0.1");
            hle_block_begin();
            hr = join_session_addr(addr_copy);
            hle_block_end();
        } else {
            hr = host_session();
        }
        if (hr != DP_OK) return hr;
    }
    uint32_t target = iid ? select_dp_obj(iid) : g_obj_dpa;
    MEM32(target + 4)++;
    MEM32(out_va) = target;
    return DP_OK;
}

static void lb_Connect(void) {            /* (this, flags, &out, outer) */
    LOG("Lobby::Connect\n");
    RET(do_lobby_connect(NULL, A32(2)), 4);
}

static void lb_ConnectEx(void) {          /* (this, flags, riid, &out, outer) */
    LOG("Lobby::ConnectEx\n");
    RET(do_lobby_connect((const uint8_t *)APTR(2), A32(3)), 5);
}

/* ---- Vtables, COM class factory, and DLL exports ---- */

static void ensure_vtables_and_objs(void) {
    if (g_vt_dp4) return;
    static const win32hle_shim dp4[] = {
        { "IDirectPlay4::QueryInterface",             dp_QueryInterface },
        { "IDirectPlay4::AddRef",                     dp_AddRef },
        { "IDirectPlay4::Release",                    dp_Release },
        { "IDirectPlay4::AddPlayerToGroup",           dp_AddPlayerToGroup },
        { "IDirectPlay4::Close",                      dp_Close },
        { "IDirectPlay4::CreateGroup",                dp_CreateGroup },
        { "IDirectPlay4::CreatePlayer",               dp_CreatePlayer },
        { "IDirectPlay4::DeletePlayerFromGroup",      dp_DeletePlayerFromGroup },
        { "IDirectPlay4::DestroyGroup",               dp_Destroy },
        { "IDirectPlay4::DestroyPlayer",              dp_Destroy },
        { "IDirectPlay4::EnumGroupPlayers",           dp_EnumGroupPlayers },
        { "IDirectPlay4::EnumGroups",                 dp_EnumGroups },
        { "IDirectPlay4::EnumPlayers",                dp_EnumPlayers },
        { "IDirectPlay4::EnumSessions",               dp_EnumSessions },
        { "IDirectPlay4::GetCaps",                    dp_GetCaps },
        { "IDirectPlay4::GetGroupData",               dp_GetData },
        { "IDirectPlay4::GetGroupName",               dp_GetName },
        { "IDirectPlay4::GetMessageCount",            dp_GetMessageCount },
        { "IDirectPlay4::GetPlayerAddress",           dp_GetPlayerAddress },
        { "IDirectPlay4::GetPlayerCaps",              dp_GetPlayerCaps },
        { "IDirectPlay4::GetPlayerData",              dp_GetData },
        { "IDirectPlay4::GetPlayerName",              dp_GetName },
        { "IDirectPlay4::GetSessionDesc",             dp_GetSessionDesc },
        { "IDirectPlay4::Initialize",                 dp_Initialize },
        { "IDirectPlay4::Open",                       dp_Open },
        { "IDirectPlay4::Receive",                    dp_Receive },
        { "IDirectPlay4::Send",                       dp_Send },
        { "IDirectPlay4::SetGroupData",               dp_SetData },
        { "IDirectPlay4::SetGroupName",               dp_SetName },
        { "IDirectPlay4::SetPlayerData",              dp_SetData },
        { "IDirectPlay4::SetPlayerName",              dp_SetName },
        { "IDirectPlay4::SetSessionDesc",             dp_SetSessionDesc },
        { "IDirectPlay4::AddGroupToGroup",            dp_AddGroupToGroup },
        { "IDirectPlay4::CreateGroupInGroup",         dp_CreateGroupInGroup },
        { "IDirectPlay4::DeleteGroupFromGroup",       dp_DeleteGroupFromGroup },
        { "IDirectPlay4::EnumConnections",            dp_EnumConnections },
        { "IDirectPlay4::EnumGroupsInGroup",          dp_EnumGroupsInGroup },
        { "IDirectPlay4::GetGroupConnectionSettings", dp_GetGroupConnectionSettings },
        { "IDirectPlay4::InitializeConnection",       dp_InitializeConnection },
        { "IDirectPlay4::SecureOpen",                 dp_SecureOpen },
        { "IDirectPlay4::SendChatMessage",            dp_SendChatMessage },
        { "IDirectPlay4::SetGroupConnectionSettings", dp_SetGroupConnectionSettings },
        { "IDirectPlay4::StartSession",               dp_StartSession },
        { "IDirectPlay4::GetGroupFlags",              dp_GetFlags },
        { "IDirectPlay4::GetGroupParent",             dp_GetGroupParent },
        { "IDirectPlay4::GetPlayerAccount",           dp_GetPlayerAccount },
        { "IDirectPlay4::GetPlayerFlags",             dp_GetFlags },
        { "IDirectPlay4::GetGroupOwner",              dp_GetGroupOwner },
        { "IDirectPlay4::SetGroupOwner",              dp_SetGroupOwner },
        { "IDirectPlay4::SendEx",                     dp_SendEx },
        { "IDirectPlay4::GetMessageQueue",            dp_GetMessageQueue },
        { "IDirectPlay4::CancelMessage",              dp_CancelMessage },
        { "IDirectPlay4::CancelPriority",             dp_CancelPriority },
        { 0, 0 }
    };
    static const win32hle_shim dp1[] = {
        { "IDirectPlay::QueryInterface",        dp_QueryInterface },
        { "IDirectPlay::AddRef",                dp_AddRef },
        { "IDirectPlay::Release",               dp_Release },
        { "IDirectPlay::AddPlayerToGroup",      dp_AddPlayerToGroup },
        { "IDirectPlay::Close",                 dp_Close },
        { "IDirectPlay::CreatePlayer",          dp1_CreatePlayer },
        { "IDirectPlay::CreateGroup",           dp1_CreateGroup },
        { "IDirectPlay::DeletePlayerFromGroup", dp_DeletePlayerFromGroup },
        { "IDirectPlay::DestroyPlayer",         dp_Destroy },
        { "IDirectPlay::DestroyGroup",          dp_Destroy },
        { "IDirectPlay::EnableNewPlayers",      dp1_EnableNewPlayers },
        { "IDirectPlay::EnumGroupPlayers",      dp1_EnumGroupPlayers },
        { "IDirectPlay::EnumGroups",            dp1_EnumGroups },
        { "IDirectPlay::EnumPlayers",           dp1_EnumPlayers },
        { "IDirectPlay::EnumSessions",          dp1_EnumSessions },
        { "IDirectPlay::GetCaps",               dp1_GetCaps },
        { "IDirectPlay::GetMessageCount",       dp_GetMessageCount },
        { "IDirectPlay::GetPlayerCaps",         dp1_GetPlayerCaps },
        { "IDirectPlay::GetPlayerName",         dp1_GetPlayerName },
        { "IDirectPlay::Initialize",            dp_Initialize },
        { "IDirectPlay::Open",                  dp1_Open },
        { "IDirectPlay::Receive",               dp_Receive },
        { "IDirectPlay::SaveSession",           dp1_SaveSession },
        { "IDirectPlay::Send",                  dp_Send },
        { "IDirectPlay::SetPlayerName",         dp1_SetPlayerName },
        { 0, 0 }
    };
    static const win32hle_shim lb[] = {
        { "IDirectPlayLobby::QueryInterface",            dp_QueryInterface },
        { "IDirectPlayLobby::AddRef",                    dp_AddRef },
        { "IDirectPlayLobby::Release",                   dp_Release },
        { "IDirectPlayLobby::Connect",                   lb_Connect },
        { "IDirectPlayLobby::CreateAddress",             lb_CreateAddress },
        { "IDirectPlayLobby::EnumAddress",               lb_EnumAddress },
        { "IDirectPlayLobby::EnumAddressTypes",          lb_EnumAddressTypes },
        { "IDirectPlayLobby::EnumLocalApplications",     lb_EnumLocalApplications },
        { "IDirectPlayLobby::GetConnectionSettings",     lb_GetConnectionSettings },
        { "IDirectPlayLobby::ReceiveLobbyMessage",       lb_ReceiveLobbyMessage },
        { "IDirectPlayLobby::RunApplication",            lb_RunApplication },
        { "IDirectPlayLobby::SendLobbyMessage",          lb_SendLobbyMessage },
        { "IDirectPlayLobby::SetConnectionSettings",     lb_SetConnectionSettings },
        { "IDirectPlayLobby::SetLobbyMessageEvent",      lb_SetLobbyMessageEvent },
        { "IDirectPlayLobby::CreateCompoundAddress",     lb_CreateCompoundAddress },
        { "IDirectPlayLobby::ConnectEx",                 lb_ConnectEx },
        { "IDirectPlayLobby::RegisterApplication",       lb_RegisterApplication },
        { "IDirectPlayLobby::UnregisterApplication",     lb_UnregisterApplication },
        { "IDirectPlayLobby::WaitForConnectionSettings", lb_WaitForConnectionSettings },
        { 0, 0 }
    };
    g_vt_dp4   = hle_com_vtable(dp4);
    g_vt_dp1   = hle_com_vtable(dp1);
    g_vt_lobby = hle_com_vtable(lb);

    g_obj_dp1 = hle_com_new(g_vt_dp1,   16); MEM32(g_obj_dp1 + 8) = 0; MEM32(g_obj_dp1 + 12) = 0;
    g_obj_dpa = hle_com_new(g_vt_dp4,   16); MEM32(g_obj_dpa + 8) = 0; MEM32(g_obj_dpa + 12) = 1;
    g_obj_dpw = hle_com_new(g_vt_dp4,   16); MEM32(g_obj_dpw + 8) = 1; MEM32(g_obj_dpw + 12) = 1;
    g_obj_lba = hle_com_new(g_vt_lobby, 16); MEM32(g_obj_lba + 8) = 0; MEM32(g_obj_lba + 12) = 2;
    g_obj_lbw = hle_com_new(g_vt_lobby, 16); MEM32(g_obj_lbw + 8) = 1; MEM32(g_obj_lbw + 12) = 2;

    /* Permanent guest copy of DPSPGUID_TCPIP: titles like Galactic Battlegrounds
     * save the LPGUID pointer passed to DirectPlayEnumerateA's callback. */
    void *gp = hle_alloc(16);
    memcpy(gp, &kTCPIP, 16);
    g_tcpip_guid_va = hle_va(gp);
}

static uint32_t dp_com_create_dp(const uint8_t *iid, uint32_t *out) {
    if (!out) return DPERR_INVALIDPARAMS;
    net_up();
    uint32_t target = select_dp_obj(iid);
    MEM32(target + 4)++;
    *out = target;
    LOG("CoCreateInstance(CLSID_DirectPlay) -> 0x%08X (wide=%d)\n", target, obj_wide(target));
    return DP_OK;
}

static uint32_t dp_com_create_lobby(const uint8_t *iid, uint32_t *out) {
    if (!out) return DPERR_INVALIDPARAMS;
    net_up();
    uint32_t target = select_lobby_obj(iid);
    MEM32(target + 4)++;
    *out = target;
    LOG("CoCreateInstance(CLSID_DirectPlayLobby) -> 0x%08X\n", target);
    return DP_OK;
}

static void dplayx_register_com_once(void) {
    static int done;
    if (done) return;
    done = 1;
    hle_com_register_class((const uint8_t *)&kCLSID_DP,  dp_com_create_dp);
    hle_com_register_class((const uint8_t *)&kCLSID_DPL, dp_com_create_lobby);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void dplayx_auto_register_com(void) {
    dplayx_register_com_once();
}
#endif

static void dx_DirectPlayCreate(void) {   /* (guid, &out, outer) */
    LOG("DirectPlayCreate\n");
    if (!A32(1)) RET(DPERR_INVALIDPARAMS, 3);
    dplayx_register_com_once();
    net_up();
    ensure_vtables_and_objs();
    MEM32(g_obj_dp1 + 4)++;
    MEM32(A32(1)) = g_obj_dp1;
    RET(DP_OK, 3);
}

static void dx_DirectPlayEnumerateA(void) { /* (cb, ctx) */
    uint32_t cb_va = A32(0), ctx_va = A32(1);
    LOG("DirectPlayEnumerateA\n");
    if (!cb_va) RET(DPERR_INVALIDPARAMS, 2);
    dplayx_register_com_once();
    net_up();
    ensure_vtables_and_objs();
    uint32_t mark = hle_scratch_mark();
    static const char desc[] = "Internet TCP/IP Connection For DirectPlay";
    uint32_t desc_va = hle_scratch_copy(desc, (uint32_t)sizeof desc);
    uint32_t args[5] = { g_tcpip_guid_va, desc_va, 6u, 0u, ctx_va };
    hle_call_guest(cb_va, 5, args);
    hle_scratch_release(mark);
    RET(DP_OK, 2);
}

static void dx_DirectPlayEnumerateW(void) { /* (cb, ctx) */
    uint32_t cb_va = A32(0), ctx_va = A32(1);
    LOG("DirectPlayEnumerateW\n");
    if (!cb_va) RET(DPERR_INVALIDPARAMS, 2);
    dplayx_register_com_once();
    net_up();
    ensure_vtables_and_objs();
    uint32_t mark = hle_scratch_mark();
    uint8_t desc_w[2 * NAMELEN];
    uint32_t dl = ascii_out(desc_w, "Internet TCP/IP Connection For DirectPlay", 1);
    uint32_t desc_va = hle_scratch_copy(desc_w, dl);
    uint32_t args[5] = { g_tcpip_guid_va, desc_va, 6u, 0u, ctx_va };
    hle_call_guest(cb_va, 5, args);
    hle_scratch_release(mark);
    RET(DP_OK, 2);
}

static void dx_DirectPlayLobbyCreateA(void) { /* (guid, &out, outer, data, size) */
    LOG("DirectPlayLobbyCreateA\n");
    if (!A32(1)) RET(DPERR_INVALIDPARAMS, 5);
    dplayx_register_com_once();
    net_up();
    ensure_vtables_and_objs();
    MEM32(g_obj_lba + 4)++;
    MEM32(A32(1)) = g_obj_lba;
    RET(DP_OK, 5);
}

static void dx_DirectPlayLobbyCreateW(void) { /* (guid, &out, outer, data, size) */
    LOG("DirectPlayLobbyCreateW\n");
    if (!A32(1)) RET(DPERR_INVALIDPARAMS, 5);
    dplayx_register_com_once();
    net_up();
    ensure_vtables_and_objs();
    MEM32(g_obj_lbw + 4)++;
    MEM32(A32(1)) = g_obj_lbw;
    RET(DP_OK, 5);
}

const win32hle_shim win32hle_dplayx[] = {
    { "dplayx.dll#1", dx_DirectPlayCreate },      { "DirectPlayCreate", dx_DirectPlayCreate },
    { "dplayx.dll#2", dx_DirectPlayEnumerateA },  { "DirectPlayEnumerateA", dx_DirectPlayEnumerateA },
    { "dplayx.dll#3", dx_DirectPlayEnumerateW },  { "DirectPlayEnumerateW", dx_DirectPlayEnumerateW },
    { "dplayx.dll#4", dx_DirectPlayLobbyCreateA },{ "DirectPlayLobbyCreateA", dx_DirectPlayLobbyCreateA },
    { "dplayx.dll#5", dx_DirectPlayLobbyCreateW },{ "DirectPlayLobbyCreateW", dx_DirectPlayLobbyCreateW },
    { "dplayx.dll#9", dx_DirectPlayEnumerateA },  { "DirectPlayEnumerate", dx_DirectPlayEnumerateA },
    { NULL, NULL }
};
