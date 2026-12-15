/*
 * dplay1_sp.c - Cross-platform DirectPlay 1.0 Service Provider for native32
 * Windows hosts (dpwsock.dll / dpsocket.dll).
 *
 * Exposes __cdecl dplay1_sp_create(const GUID *guid) returning the verified
 * 24-slot inner CImpIDirectPlay COM object (+0x00..+0x5c) over Winsock2 TCP
 * star + UDP LAN/loopback discovery (default TCP port 2300, UDP port + 1).
 *
 * Wire protocol is 100% identical to runtime/win32hle/dplay1_sp.c for
 * Linux <-> Windows cross-play. All session state is per-instance.
 */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _WINSOCK_DEPRECATED_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dplay1_sp.h"

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

/* ---- DirectPlay 1.0 constants (verified against HELLBEND.EXE & DPWSOCK.DLL) ---- */
#define DP_OK                       ((HRESULT)0x00000000L)
#define DPERR_ALREADYINITIALIZED    ((HRESULT)0x88770005L)
#define DPERR_BUFFERTOOSMALL        ((HRESULT)0x8877001EL)
#define DPERR_CANTCREATEPLAYER      ((HRESULT)0x8877003CL)
#define DPERR_NOCONNECTION          ((HRESULT)0x88770050L)
#define DPERR_INVALIDGROUP          ((HRESULT)0x8877008AL)
#define DPERR_INVALIDPLAYER         ((HRESULT)0x88770096L)
#define DPERR_NOSESSIONS            ((HRESULT)0x887700BCL)
#define DPERR_NOMESSAGES            ((HRESULT)0x887700BEL)
#define DPERR_INVALIDPASSWORD       ((HRESULT)0x88770154L)  /* MAKE_DPHRESULT(340) */
#define DPERR_UNSUPPORTED           ((HRESULT)0x80004001L)
#define DPERR_GENERIC               ((HRESULT)0x80004005L)
#define DPERR_INVALIDPARAMS         ((HRESULT)0x80070057L)

#define DPOPEN_OPENSESSION          0x00000001u
#define DPOPEN_CREATESESSION        0x00000002u
#define DPOPEN_DIRECTCONNECT        0x00000004u

#define DPENUMSESSIONS_AVAILABLE    0x00000001u
#define DPENUMSESSIONS_ALL          0x00000002u
#define DPESC_TIMEDOUT              0x00000001u

#define DPENUMPLAYERS_LOCAL         0x00000008u
#define DPENUMPLAYERS_REMOTE        0x00000010u
#define DPENUMPLAYERS_GROUP         0x00000020u

#define DPRECEIVE_ALL               0x00000001u
#define DPRECEIVE_TOPLAYER          0x00000002u
#define DPRECEIVE_FROMPLAYER        0x00000004u
#define DPRECEIVE_PEEK              0x00000008u

#define DPCAPS_ISHOST               0x00000002u
#define DPCAPS_GUARANTEEDSUPPORTED  0x00000004u

#define DPSYS_ADDPLAYER             0x00000003u
#define DPSYS_DELETEPLAYER          0x00000005u
#define DPSYS_ADDPLAYERTOGROUP      0x00000007u
#define DPSYS_DELETEPLAYERFROMGROUP 0x00000021u
#define DPSYS_SESSIONLOST           0x00000031u

#define DPPLAYERTYPE_GROUP          0u
#define DPPLAYERTYPE_PLAYER         1u

#define DP1_SHORTNAMELEN            20u
#define DP1_LONGNAMELEN             52u
#define DP1_SESSIONNAMELEN          32u
#define DP1_PASSWORDLEN             16u
#define DP1_SESSIONDESC_SIZE        0x7Cu
#define DP1_CAPS_SIZE               0x1Cu

#define DP1_DEFAULT_PORT            2300u
#define DP1_MAX_PEERS               16
#define DP1_MAX_PLAYERS             64
#define DP1_MAX_FOUND               16
#define DP1_WIRE_MAX                65536u

/* ---- Exact DirectPlay 1.0 structs (little-endian wire & guest layouts) ---- */
typedef struct {
    uint32_t dwSize;                          /* +0x00: 0x7c (124) */
    uint8_t  guidSession[16];                 /* +0x04 */
    uint32_t dwSession;                       /* +0x14 */
    uint32_t dwMaxPlayers;                    /* +0x18 */
    uint32_t dwCurrentPlayers;                /* +0x1c */
    uint32_t dwFlags;                         /* +0x20 */
    char     szSessionName[DP1_SESSIONNAMELEN]; /* +0x24 (32) */
    char     szUserField[DP1_SESSIONNAMELEN];   /* +0x44 (32) */
    uint32_t dwReserved1;                     /* +0x64 */
    char     szPassword[DP1_PASSWORDLEN];     /* +0x68 (16) */
    uint32_t dwReserved2;                     /* +0x78 */
} dp1_sdesc_t;

typedef struct {
    uint32_t dwSize;                          /* +0x00: 0x1c (28) */
    uint32_t dwFlags;                         /* +0x04 */
    uint32_t dwMaxBufferSize;                 /* +0x08 */
    uint32_t dwMaxQueueSize;                  /* +0x0c */
    uint32_t dwMaxPlayers;                    /* +0x10 */
    uint32_t dwHundredBaud;                   /* +0x14 */
    uint32_t dwLatency;                       /* +0x18 */
} dp1_caps_t;

typedef struct {
    uint32_t dwType;                          /* +0x00: DPSYS_ADDPLAYER (0x0003) */
    uint32_t dwPlayerType;                    /* +0x04: 1=player, 0=group */
    uint32_t dpId;                            /* +0x08 */
    char     szLongName[DP1_LONGNAMELEN];     /* +0x0c (52) */
    char     szShortName[DP1_SHORTNAMELEN];   /* +0x40 (20) */
    uint32_t dwCurrentPlayers;                /* +0x54 */
} dp1_msg_addplayer_t;

typedef struct {
    uint32_t dwType;                          /* +0x00: DPSYS_DELETEPLAYER (0x0005) */
    uint32_t dpId;                            /* +0x04 */
} dp1_msg_delplayer_t;

typedef struct {
    uint32_t dwType;                          /* +0x00: 0x0007 or 0x0021 */
    uint32_t dpIdGroup;                       /* +0x04 */
    uint32_t dpIdPlayer;                      /* +0x08 */
} dp1_msg_group_t;

/* ---- Shared wire protocol (identical to runtime/win32hle/dplay1_sp.c) ---- */
enum {
    DP1_W_HELLO      = 1,
    DP1_W_WELCOME    = 2,
    DP1_W_ADD_PLAYER = 3,
    DP1_W_DEL_PLAYER = 4,
    DP1_W_SET_NAME   = 5,
    DP1_W_GROUP_ADD  = 6,
    DP1_W_GROUP_DEL  = 7,
    DP1_W_DATA       = 8,
    DP1_W_REJECT     = 9
};

typedef struct {
    uint32_t payload_len;
    uint32_t type;
    uint32_t from_id;
    uint32_t to_id;
} dp1_wire_hdr_t; /* 16 bytes */

typedef struct {
    uint32_t dpId;
    uint32_t is_player;
    char     szShortName[DP1_SHORTNAMELEN];
    char     szLongName[DP1_LONGNAMELEN];
} dp1_wire_player_t; /* 80 bytes */

typedef struct {
    char     magic[4];   /* "DP1Q" */
    uint32_t version;    /* 1 */
    uint8_t  guid[16];
} dp1_udp_query_t;       /* 24 bytes */

typedef struct {
    char        magic[4]; /* "DP1A" */
    uint32_t    version;  /* 1 */
    uint32_t    tcp_port;
    dp1_sdesc_t sdesc;
} dp1_udp_reply_t;        /* 136 bytes */

typedef char dp1_assert_sdesc[sizeof(dp1_sdesc_t) == 0x7C ? 1 : -1];
typedef char dp1_assert_caps[sizeof(dp1_caps_t) == 0x1C ? 1 : -1];
typedef char dp1_assert_add[sizeof(dp1_msg_addplayer_t) == 0x58 ? 1 : -1];
typedef char dp1_assert_del[sizeof(dp1_msg_delplayer_t) == 8 ? 1 : -1];
typedef char dp1_assert_whdr[sizeof(dp1_wire_hdr_t) == 16 ? 1 : -1];
typedef char dp1_assert_wpl[sizeof(dp1_wire_player_t) == 80 ? 1 : -1];
typedef char dp1_assert_uq[sizeof(dp1_udp_query_t) == 24 ? 1 : -1];
typedef char dp1_assert_ur[sizeof(dp1_udp_reply_t) == 136 ? 1 : -1];

typedef BOOL (WINAPI *dp1_enum_players_cb)(DWORD id, char *friendly, char *formal, DWORD flags, void *ctx);
typedef BOOL (WINAPI *dp1_enum_sessions_cb)(dp1_sdesc_t *sd, void *ctx, DWORD *timeout, DWORD flags);

/* ---- Per-instance COM object & runtime state ---- */
typedef struct dp1_msg {
    struct dp1_msg *next;
    uint32_t from;
    uint32_t to;
    uint32_t size;
    uint8_t  data[1];
} dp1_msg_t;

typedef struct {
    uint32_t id;
    int      is_player;
    int      owner_node;
    char     short_name[DP1_SHORTNAMELEN];
    char     long_name[DP1_LONGNAMELEN];
    HANDLE   event_handle;
    uint32_t members[DP1_MAX_PLAYERS];
    int      nmembers;
} dp1_player_t;

typedef struct {
    dp1_sdesc_t        sdesc;
    struct sockaddr_in addr;
    DWORD              seen_ms;
} dp1_found_t;

typedef struct {
    SOCKET         fd;
    int            node_id;    /* 0 while awaiting HELLO, 2..17 once active */
    dp1_wire_hdr_t hdr;
    uint32_t       hdr_got;
    uint8_t       *body;
    uint32_t       body_cap;
    uint32_t       body_got;
} dp1_conn_t;

struct dp1_vtbl;
typedef struct dp1_inst {
    const struct dp1_vtbl *vtbl; /* +0x00: COM vtable pointer */
    volatile LONG          refs; /* +0x04: COM reference count */
    CRITICAL_SECTION       lock;
    CRITICAL_SECTION       tx_lock;
    int                    role;        /* 0=idle, 1=host, 2=client */
    int                    node_id;     /* 1=host, 2..17=client */
    uint32_t               next_local;
    int                    new_players_enabled;
    volatile LONG          closing;
    HANDLE                 thread;
    SOCKET                 listen_fd;
    SOCKET                 udp_fd;
    uint16_t               bound_port;
    dp1_conn_t             up;
    dp1_conn_t             peers[DP1_MAX_PEERS];
    dp1_sdesc_t            sdesc;
    dp1_player_t           players[DP1_MAX_PLAYERS];
    int                    nplayers;
    dp1_msg_t             *msg_head;
    dp1_msg_t             *msg_tail;
    dp1_found_t            found[DP1_MAX_FOUND];
    int                    nfound;
} dp1_inst_t;

/* Typed 24-slot inner CImpIDirectPlay vtable (+0x00..+0x5c) */
typedef struct dp1_vtbl {
    HRESULT (WINAPI *QueryInterface)(dp1_inst_t *, const GUID *, void **);                              /*  0 +0x00 */
    ULONG   (WINAPI *AddRef)(dp1_inst_t *);                                                             /*  1 +0x04 */
    ULONG   (WINAPI *Release)(dp1_inst_t *);                                                            /*  2 +0x08 */
    HRESULT (WINAPI *AddPlayerToGroup)(dp1_inst_t *, DWORD, DWORD);                                     /*  3 +0x0c */
    HRESULT (WINAPI *Close)(dp1_inst_t *, DWORD);                                                       /*  4 +0x10 */
    HRESULT (WINAPI *CreatePlayer)(dp1_inst_t *, DWORD *, char *, char *, HANDLE *, DWORD);             /*  5 +0x14 */
    HRESULT (WINAPI *DeletePlayerFromGroup)(dp1_inst_t *, DWORD, DWORD);                                /*  6 +0x18 */
    HRESULT (WINAPI *DestroyPlayer)(dp1_inst_t *, DWORD, DWORD);                                        /*  7 +0x1c */
    HRESULT (WINAPI *EnableNewPlayers)(dp1_inst_t *, BOOL);                                             /*  8 +0x20 */
    HRESULT (WINAPI *EnumGroupPlayers)(dp1_inst_t *, DWORD, dp1_enum_players_cb, void *, DWORD);        /*  9 +0x24 */
    HRESULT (WINAPI *EnumPlayers)(dp1_inst_t *, DWORD, dp1_enum_players_cb, void *, DWORD);             /* 10 +0x28 */
    HRESULT (WINAPI *EnumSessions)(dp1_inst_t *, dp1_sdesc_t *, DWORD, dp1_enum_sessions_cb, void *, DWORD); /* 11 +0x2c */
    HRESULT (WINAPI *GetCaps)(dp1_inst_t *, dp1_caps_t *);                                              /* 12 +0x30 */
    HRESULT (WINAPI *GetMessageCount)(dp1_inst_t *, DWORD, DWORD *);                                    /* 13 +0x34 */
    HRESULT (WINAPI *GetPlayerCaps)(dp1_inst_t *, DWORD, dp1_caps_t *);                                 /* 14 +0x38 */
    HRESULT (WINAPI *GetPlayerName)(dp1_inst_t *, DWORD, char *, DWORD *, char *, DWORD *);             /* 15 +0x3c */
    HRESULT (WINAPI *Initialize)(dp1_inst_t *, const GUID *);                                           /* 16 +0x40 */
    HRESULT (WINAPI *Open)(dp1_inst_t *, dp1_sdesc_t *, DWORD);                                         /* 17 +0x44 */
    HRESULT (WINAPI *Receive)(dp1_inst_t *, DWORD *, DWORD *, DWORD, void *, DWORD *);                  /* 18 +0x48 */
    HRESULT (WINAPI *SaveSession)(dp1_inst_t *, void *, DWORD *);                                       /* 19 +0x4c */
    HRESULT (WINAPI *Slot20)(dp1_inst_t *, void *, void *, DWORD);                                      /* 20 +0x50 */
    HRESULT (WINAPI *Slot21)(dp1_inst_t *, void *, void *, DWORD);                                      /* 21 +0x54 */
    HRESULT (WINAPI *Send)(dp1_inst_t *, DWORD, DWORD, DWORD, const void *, DWORD);                     /* 22 +0x58 */
    HRESULT (WINAPI *SetPlayerName)(dp1_inst_t *, DWORD, const char *, const char *, DWORD);            /* 23 +0x5c */
} dp1_vtbl_t;

typedef char dp1_assert_vtbl[sizeof(dp1_vtbl_t) == 24 * sizeof(void *) ? 1 : -1];

/* ---- Global config & Winsock init ---- */
static char          g_cfg_host[256];
static char          g_cfg_bind[128];
static uint16_t      g_cfg_port;
static volatile LONG g_session_seq;
static volatile LONG g_wsa_init;
static int           g_log = -1;

#define DPLOG(...) do { \
    if (g_log < 0) g_log = getenv("HB_MP_LOG") != NULL || getenv("PCRECOMP_DPLOG") != NULL; \
    if (g_log) fprintf(stderr, "[dplay1] " __VA_ARGS__); \
} while (0)

static void ensure_wsa(void) {
    if (InterlockedCompareExchange(&g_wsa_init, 1, 0) == 0) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}

static uint16_t dp1_get_port(void) {
    if (g_cfg_port) return g_cfg_port;
    const char *env = getenv("HB_MP_PORT");
    if (env && atoi(env) > 0 && atoi(env) < 65535) return (uint16_t)atoi(env);
    return DP1_DEFAULT_PORT;
}

static void dp1_get_host(char *out, size_t n) {
    if (!n) return;
    if (g_cfg_host[0]) {
        _snprintf(out, n, "%s", g_cfg_host);
        out[n - 1] = 0;
        return;
    }
    const char *env = getenv("HB_MP_HOST");
    if (env && *env) {
        _snprintf(out, n, "%s", env);
        out[n - 1] = 0;
    } else {
        out[0] = 0;
    }
}

static void dp1_get_bind(char *out, size_t n) {
    if (!n) return;
    if (g_cfg_bind[0]) {
        _snprintf(out, n, "%s", g_cfg_bind);
        out[n - 1] = 0;
        return;
    }
    const char *env = getenv("HB_MP_BIND");
    if (env && *env) {
        _snprintf(out, n, "%s", env);
        out[n - 1] = 0;
        return;
    }
    _snprintf(out, n, "127.0.0.1");
    out[n - 1] = 0;
}

void dplay1_sp_set_config(const char *host, uint16_t port) {
    if (host) {
        _snprintf(g_cfg_host, sizeof g_cfg_host, "%s", host);
        g_cfg_host[sizeof(g_cfg_host) - 1] = 0;
    }
    if (port) g_cfg_port = port;
}

void dplay1_sp_set_bind(const char *bind_addr) {
    if (bind_addr && *bind_addr) {
        _snprintf(g_cfg_bind, sizeof g_cfg_bind, "%s", bind_addr);
        g_cfg_bind[sizeof(g_cfg_bind) - 1] = 0;
    } else {
        g_cfg_bind[0] = 0;
    }
}

static const char *base_name(const char *p) {
    if (!p) return "";
    const char *b = p + strlen(p);
    while (b > p && b[-1] != '\\' && b[-1] != '/' && b[-1] != ':') b--;
    return b;
}

int dplay1_sp_is_dll(const char *name) {
    const char *b = base_name(name);
    return _stricmp(b, "dpwsock.dll") == 0 || _stricmp(b, "dpsocket.dll") == 0 ||
           _stricmp(b, "dpwsock") == 0     || _stricmp(b, "dpsocket") == 0;
}

/* ---- Socket & wire helpers ---- */
static void set_nonblock(SOCKET s, int on) {
    u_long mode = on ? 1u : 0u;
    ioctlsocket(s, FIONBIO, &mode);
}

static void set_nodelay(SOCKET s) {
    BOOL yes = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&yes, sizeof yes);
}

static int guid_is_zero(const uint8_t *g) {
    for (int i = 0; i < 16; i++) if (g[i]) return 0;
    return 1;
}

static void copy_z(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    if (!src) { dst[0] = 0; return; }
    size_t n = 0;
    while (n + 1 < cap && src[n]) n++;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static void sanitize_sdesc(dp1_sdesc_t *sd) {
    sd->szSessionName[DP1_SESSIONNAMELEN - 1] = 0;
    sd->szUserField[DP1_SESSIONNAMELEN - 1] = 0;
    sd->szPassword[DP1_PASSWORDLEN - 1] = 0;
}

static void sanitize_wire_player(dp1_wire_player_t *wp) {
    wp->szShortName[DP1_SHORTNAMELEN - 1] = 0;
    wp->szLongName[DP1_LONGNAMELEN - 1] = 0;
}

static int node_of(uint32_t id) { return (int)(id >> 16); }

static void conn_init(dp1_conn_t *c) {
    memset(c, 0, sizeof *c);
    c->fd = INVALID_SOCKET;
}

static void conn_close(dp1_conn_t *c) {
    if (c->fd != INVALID_SOCKET) {
        shutdown(c->fd, SD_BOTH);
        closesocket(c->fd);
        c->fd = INVALID_SOCKET;
    }
    free(c->body);
    c->body = NULL;
    c->body_cap = 0;
    c->body_got = 0;
    c->hdr_got = 0;
    c->node_id = 0;
}

static int send_raw(SOCKET s, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    int retries = 0;
    while (sent < len) {
        int r = send(s, (const char *)(buf + sent), (int)(len - sent), 0);
        if (r > 0) {
            sent += (size_t)r;
            retries = 0;
        } else {
            int err = WSAGetLastError();
            if (err == WSAEWOULDBLOCK) {
                if (++retries > 200) return 0;
                fd_set wfds;
                FD_ZERO(&wfds);
                FD_SET(s, &wfds);
                struct timeval tv;
                tv.tv_sec = 0;
                tv.tv_usec = 10000;
                if (select(0, NULL, &wfds, NULL, &tv) < 0) return 0;
            } else {
                return 0;
            }
        }
    }
    return 1;
}

static int send_frame(dp1_inst_t *inst, SOCKET s, uint32_t type, uint32_t from_id, uint32_t to_id,
                      const void *payload, uint32_t len) {
    if (s == INVALID_SOCKET || len > DP1_WIRE_MAX) return 0;
    uint8_t stack_buf[256];
    size_t total = sizeof(dp1_wire_hdr_t) + len;
    uint8_t *buf = total <= sizeof stack_buf ? stack_buf : (uint8_t *)malloc(total);
    if (!buf) return 0;
    dp1_wire_hdr_t h;
    h.payload_len = len;
    h.type = type;
    h.from_id = from_id;
    h.to_id = to_id;
    memcpy(buf, &h, sizeof h);
    if (len && payload) memcpy(buf + sizeof h, payload, len);
    EnterCriticalSection(&inst->tx_lock);
    int ok = send_raw(s, buf, total);
    LeaveCriticalSection(&inst->tx_lock);
    if (buf != stack_buf) free(buf);
    return ok;
}

static void broadcast_frame(dp1_inst_t *inst, uint32_t type, uint32_t from_id, uint32_t to_id,
                            const void *payload, uint32_t len, int except_node) {
    SOCKET fds[DP1_MAX_PEERS];
    int nfds = 0;
    EnterCriticalSection(&inst->lock);
    if (inst->role == 1) {
        for (int i = 0; i < DP1_MAX_PEERS; i++) {
            if (inst->peers[i].fd != INVALID_SOCKET && inst->peers[i].node_id > 0 &&
                inst->peers[i].node_id != except_node) {
                fds[nfds++] = inst->peers[i].fd;
            }
        }
    } else if (inst->role == 2 && inst->up.fd != INVALID_SOCKET) {
        fds[nfds++] = inst->up.fd;
    }
    LeaveCriticalSection(&inst->lock);
    for (int i = 0; i < nfds; i++)
        send_frame(inst, fds[i], type, from_id, to_id, payload, len);
}

static int recv_exact_blocking(SOCKET s, void *buf, size_t len, DWORD timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    DWORD start = GetTickCount();
    while (got < len) {
        DWORD elapsed = GetTickCount() - start;
        if (elapsed >= timeout_ms) return 0;
        DWORD left = timeout_ms - elapsed;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        struct timeval tv;
        tv.tv_sec = (long)(left / 1000u);
        tv.tv_usec = (long)((left % 1000u) * 1000u);
        int sr = select(0, &rfds, NULL, NULL, &tv);
        if (sr <= 0) return 0;
        int r = recv(s, (char *)(p + got), (int)(len - got), 0);
        if (r > 0) got += (size_t)r;
        else if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        else return 0;
    }
    return 1;
}

/* ---- Queue & player table helpers (caller holds inst->lock) ---- */
static dp1_player_t *find_player(dp1_inst_t *inst, uint32_t id) {
    for (int i = 0; i < inst->nplayers; i++)
        if (inst->players[i].id == id) return &inst->players[i];
    return NULL;
}

static void signal_local_events_locked(dp1_inst_t *inst, uint32_t to) {
    for (int i = 0; i < inst->nplayers; i++) {
        dp1_player_t *p = &inst->players[i];
        if (p->is_player && p->event_handle && node_of(p->id) == inst->node_id &&
            (to == 0 || p->id == to)) {
            SetEvent(p->event_handle);
        }
    }
}

static void queue_msg(dp1_inst_t *inst, uint32_t from, uint32_t to, const void *data, uint32_t size) {
    dp1_msg_t *m = (dp1_msg_t *)malloc(sizeof *m + size);
    if (!m) return;
    m->next = NULL;
    m->from = from;
    m->to = to;
    m->size = size;
    if (size && data) memcpy(m->data, data, size);
    if (inst->msg_tail) inst->msg_tail->next = m;
    else inst->msg_head = m;
    inst->msg_tail = m;
    signal_local_events_locked(inst, to);
}

static void queue_sys_add(dp1_inst_t *inst, const dp1_player_t *p) {
    dp1_msg_addplayer_t m;
    memset(&m, 0, sizeof m);
    m.dwType = DPSYS_ADDPLAYER;
    m.dwPlayerType = p->is_player ? DPPLAYERTYPE_PLAYER : DPPLAYERTYPE_GROUP;
    m.dpId = p->id;
    copy_z(m.szLongName, sizeof m.szLongName, p->long_name);
    copy_z(m.szShortName, sizeof m.szShortName, p->short_name);
    m.dwCurrentPlayers = inst->sdesc.dwCurrentPlayers;
    queue_msg(inst, 0, 0, &m, (uint32_t)sizeof m);
}

static void queue_sys_del(dp1_inst_t *inst, uint32_t id) {
    dp1_msg_delplayer_t m;
    m.dwType = DPSYS_DELETEPLAYER;
    m.dpId = id;
    queue_msg(inst, 0, 0, &m, (uint32_t)sizeof m);
}

static void queue_sys_group(dp1_inst_t *inst, uint32_t type, uint32_t group_id, uint32_t player_id) {
    dp1_msg_group_t m;
    m.dwType = type;
    m.dpIdGroup = group_id;
    m.dpIdPlayer = player_id;
    queue_msg(inst, 0, 0, &m, (uint32_t)sizeof m);
}

static void queue_sys_lost(dp1_inst_t *inst) {
    uint32_t t = DPSYS_SESSIONLOST;
    queue_msg(inst, 0, 0, &t, (uint32_t)sizeof t);
}

static int add_player_locked(dp1_inst_t *inst, const dp1_wire_player_t *w, int owner_node, int tell_game) {
    if (find_player(inst, w->dpId) || inst->nplayers >= DP1_MAX_PLAYERS) return 0;
    dp1_player_t *p = &inst->players[inst->nplayers++];
    memset(p, 0, sizeof *p);
    p->id = w->dpId;
    p->is_player = w->is_player ? 1 : 0;
    p->owner_node = owner_node;
    copy_z(p->short_name, sizeof p->short_name, w->szShortName);
    copy_z(p->long_name, sizeof p->long_name, w->szLongName);
    if (p->is_player) inst->sdesc.dwCurrentPlayers++;
    if (tell_game) queue_sys_add(inst, p);
    return 1;
}

static int del_player_locked(dp1_inst_t *inst, uint32_t id, int tell_game) {
    int idx = -1;
    for (int i = 0; i < inst->nplayers; i++) {
        if (inst->players[i].id == id) { idx = i; break; }
    }
    if (idx < 0) return 0;
    int was_player = inst->players[idx].is_player;
    if (tell_game) queue_sys_del(inst, id);
    if (was_player && inst->sdesc.dwCurrentPlayers > 0) inst->sdesc.dwCurrentPlayers--;
    for (int i = 0; i < inst->nplayers; i++) {
        dp1_player_t *g = &inst->players[i];
        for (int j = 0; j < g->nmembers; j++) {
            if (g->members[j] == id) {
                g->members[j] = g->members[--g->nmembers];
                j--;
            }
        }
    }
    for (int i = idx; i + 1 < inst->nplayers; i++)
        inst->players[i] = inst->players[i + 1];
    inst->nplayers--;
    return 1;
}

static int group_member_locked(dp1_inst_t *inst, uint32_t group_id, uint32_t player_id,
                               int add, int tell_game) {
    dp1_player_t *g = find_player(inst, group_id);
    if (!g || g->is_player) return 0;
    int i;
    for (i = 0; i < g->nmembers && g->members[i] != player_id; i++) ;
    if (add) {
        if (i == g->nmembers && g->nmembers < DP1_MAX_PLAYERS)
            g->members[g->nmembers++] = player_id;
    } else if (i < g->nmembers) {
        g->members[i] = g->members[--g->nmembers];
    }
    if (tell_game)
        queue_sys_group(inst, add ? DPSYS_ADDPLAYERTOGROUP : DPSYS_DELETEPLAYERFROMGROUP,
                        group_id, player_id);
    return 1;
}

static void deliver_local_locked(dp1_inst_t *inst, uint32_t from, uint32_t to,
                                 const void *data, uint32_t len) {
    dp1_player_t *grp = to ? find_player(inst, to) : NULL;
    for (int i = 0; i < inst->nplayers; i++) {
        dp1_player_t *p = &inst->players[i];
        if (!p->is_player || node_of(p->id) != inst->node_id || p->id == from) continue;
        int match = (to == 0) || (p->id == to);
        if (!match && grp && !grp->is_player) {
            for (int j = 0; j < grp->nmembers; j++) {
                if (grp->members[j] == p->id) { match = 1; break; }
            }
        }
        if (match) queue_msg(inst, from, p->id, data, len);
    }
}

/* ---- Wire frame dispatch & network I/O thread ---- */
static void handle_frame(dp1_inst_t *inst, int from_node, const dp1_wire_hdr_t *h, const uint8_t *body) {
    uint32_t len = h->payload_len;
    int relay = 0;
    dp1_wire_player_t clean_wp;
    uint8_t clean_name[DP1_SHORTNAMELEN + DP1_LONGNAMELEN];
    const void *relay_body = body;
    uint32_t relay_len = len;

    EnterCriticalSection(&inst->lock);
    int is_host = (inst->role == 1);
    switch (h->type) {
    case DP1_W_ADD_PLAYER:
        if (len >= sizeof(dp1_wire_player_t)) {
            memcpy(&clean_wp, body, sizeof clean_wp);
            sanitize_wire_player(&clean_wp);
            if (is_host) {
                /* Client may only register player/group IDs belonging to its own node_id */
                if (clean_wp.dpId == 0 || node_of(clean_wp.dpId) != from_node) break;
                if (clean_wp.is_player && (!inst->new_players_enabled ||
                    (inst->sdesc.dwMaxPlayers > 0 && inst->sdesc.dwCurrentPlayers >= inst->sdesc.dwMaxPlayers)))
                    break;
            }
            if (add_player_locked(inst, &clean_wp, is_host ? from_node : node_of(clean_wp.dpId), 1)) {
                relay = 1;
                relay_body = &clean_wp;
                relay_len = (uint32_t)sizeof clean_wp;
            }
        }
        break;
    case DP1_W_DEL_PLAYER: {
        dp1_player_t *p = find_player(inst, h->from_id);
        if (is_host && (!p || p->owner_node != from_node)) break;
        if (del_player_locked(inst, h->from_id, 1)) relay = 1;
        break;
    }
    case DP1_W_SET_NAME:
        if (len >= DP1_SHORTNAMELEN + DP1_LONGNAMELEN) {
            dp1_player_t *p = find_player(inst, h->from_id);
            if (p && (!is_host || p->owner_node == from_node)) {
                memcpy(clean_name, body, sizeof clean_name);
                clean_name[DP1_SHORTNAMELEN - 1] = 0;
                clean_name[DP1_SHORTNAMELEN + DP1_LONGNAMELEN - 1] = 0;
                memcpy(p->short_name, clean_name, DP1_SHORTNAMELEN);
                memcpy(p->long_name, clean_name + DP1_SHORTNAMELEN, DP1_LONGNAMELEN);
                relay = 1;
                relay_body = clean_name;
                relay_len = (uint32_t)sizeof clean_name;
            }
        }
        break;
    case DP1_W_GROUP_ADD: {
        dp1_player_t *p = find_player(inst, h->from_id);
        if (is_host && (!p || !p->is_player)) break;
        if (group_member_locked(inst, h->to_id, h->from_id, 1, 1)) relay = 1;
        break;
    }
    case DP1_W_GROUP_DEL: {
        dp1_player_t *p = find_player(inst, h->from_id);
        if (is_host && (!p || !p->is_player)) break;
        if (group_member_locked(inst, h->to_id, h->from_id, 0, 1)) relay = 1;
        break;
    }
    case DP1_W_DATA: {
        if (is_host) {
            /* Reject spoofed sender IDs: from_id must be a valid player owned by from_node */
            dp1_player_t *sender = find_player(inst, h->from_id);
            if (!sender || !sender->is_player || sender->owner_node != from_node) break;
        }
        deliver_local_locked(inst, h->from_id, h->to_id, body, len);
        relay = 1;
        break;
    }
    default:
        break;
    }
    LeaveCriticalSection(&inst->lock);

    if (is_host && relay)
        broadcast_frame(inst, h->type, h->from_id, h->to_id, relay_body, relay_len, from_node);
}

static int host_handle_hello(dp1_inst_t *inst, int peer_idx, const dp1_wire_hdr_t *h, const uint8_t *body) {
    uint8_t *wbuf = NULL;
    uint32_t wlen = 0;
    int node = peer_idx + 2;
    uint32_t nplayers = 0;
    SOCKET fd = INVALID_SOCKET;
    uint32_t reject_err = 0;

    EnterCriticalSection(&inst->lock);
    fd = inst->peers[peer_idx].fd;
    int accept_ok = inst->role == 1 && inst->new_players_enabled;
    if (!accept_ok) reject_err = (uint32_t)DPERR_NOSESSIONS;
    if (accept_ok && inst->sdesc.dwMaxPlayers > 0 &&
        inst->sdesc.dwCurrentPlayers >= inst->sdesc.dwMaxPlayers) {
        accept_ok = 0;
        reject_err = (uint32_t)DPERR_NOSESSIONS;
    }
    if (accept_ok && h->from_id != 0 && h->from_id != inst->sdesc.dwSession) {
        accept_ok = 0;
        reject_err = (uint32_t)DPERR_NOSESSIONS;
    }
    if (accept_ok && h->payload_len >= 16 && !guid_is_zero(body) &&
        !guid_is_zero(inst->sdesc.guidSession) &&
        memcmp(body, inst->sdesc.guidSession, 16) != 0) {
        accept_ok = 0;
        reject_err = (uint32_t)DPERR_NOSESSIONS;
    }
    if (accept_ok && inst->sdesc.szPassword[0] != 0) {
        char cpass[DP1_PASSWORDLEN];
        memset(cpass, 0, sizeof cpass);
        if (h->payload_len >= 16u + DP1_PASSWORDLEN) {
            memcpy(cpass, body + 16, DP1_PASSWORDLEN);
            cpass[DP1_PASSWORDLEN - 1] = 0;
        }
        inst->sdesc.szPassword[DP1_PASSWORDLEN - 1] = 0;
        if (strcmp(cpass, inst->sdesc.szPassword) != 0) {
            accept_ok = 0;
            reject_err = (uint32_t)DPERR_INVALIDPASSWORD;
        }
    }

    if (accept_ok) {
        uint32_t nlinks = 0;
        for (int i = 0; i < inst->nplayers; i++) nlinks += (uint32_t)inst->players[i].nmembers;
        wlen = (uint32_t)sizeof(dp1_sdesc_t) +
               (uint32_t)inst->nplayers * (uint32_t)sizeof(dp1_wire_player_t) +
               4u + nlinks * 8u;
        wbuf = (uint8_t *)malloc(wlen);
        if (wbuf) {
            uint32_t off = 0;
            dp1_sdesc_t pub_sd = inst->sdesc;
            sanitize_sdesc(&pub_sd);
            memset(pub_sd.szPassword, 0, sizeof pub_sd.szPassword);
            memcpy(wbuf + off, &pub_sd, sizeof(dp1_sdesc_t));
            off += (uint32_t)sizeof(dp1_sdesc_t);
            for (int i = 0; i < inst->nplayers; i++) {
                dp1_wire_player_t wp;
                memset(&wp, 0, sizeof wp);
                wp.dpId = inst->players[i].id;
                wp.is_player = (uint32_t)inst->players[i].is_player;
                copy_z(wp.szShortName, sizeof wp.szShortName, inst->players[i].short_name);
                copy_z(wp.szLongName, sizeof wp.szLongName, inst->players[i].long_name);
                memcpy(wbuf + off, &wp, sizeof wp);
                off += (uint32_t)sizeof wp;
            }
            memcpy(wbuf + off, &nlinks, 4);
            off += 4;
            for (int i = 0; i < inst->nplayers; i++) {
                for (int j = 0; j < inst->players[i].nmembers; j++) {
                    uint32_t pair[2] = { inst->players[i].id, inst->players[i].members[j] };
                    memcpy(wbuf + off, pair, 8);
                    off += 8;
                }
            }
            inst->peers[peer_idx].node_id = node;
            nplayers = (uint32_t)inst->nplayers;
        }
    }
    LeaveCriticalSection(&inst->lock);

    if (!wbuf || fd == INVALID_SOCKET) {
        if (!accept_ok && fd != INVALID_SOCKET && reject_err)
            send_frame(inst, fd, DP1_W_REJECT, reject_err, 0, NULL, 0);
        free(wbuf);
        return 0;
    }
    int sent = send_frame(inst, fd, DP1_W_WELCOME, (uint32_t)node, nplayers, wbuf, wlen);
    free(wbuf);
    DPLOG("host accepted client node=%d (players=%u) sent=%d\n", node, nplayers, sent);
    return sent;
}

static int conn_pump_read(dp1_inst_t *inst, dp1_conn_t *c, int peer_idx) {
    for (;;) {
        if (c->hdr_got < sizeof(dp1_wire_hdr_t)) {
            int r = recv(c->fd, (char *)&c->hdr + c->hdr_got,
                         (int)(sizeof(dp1_wire_hdr_t) - c->hdr_got), 0);
            if (r > 0) {
                c->hdr_got += (uint32_t)r;
                if (c->hdr_got < sizeof(dp1_wire_hdr_t)) return 1;
                if (c->hdr.payload_len > DP1_WIRE_MAX) return 0;
                if (c->hdr.payload_len > c->body_cap) {
                    uint8_t *nb = (uint8_t *)realloc(c->body, c->hdr.payload_len);
                    if (!nb) return 0;
                    c->body = nb;
                    c->body_cap = c->hdr.payload_len;
                }
                c->body_got = 0;
            } else if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
                return 1;
            } else {
                return 0;
            }
        }
        if (c->body_got < c->hdr.payload_len) {
            int r = recv(c->fd, (char *)(c->body + c->body_got),
                         (int)(c->hdr.payload_len - c->body_got), 0);
            if (r > 0) {
                c->body_got += (uint32_t)r;
                if (c->body_got < c->hdr.payload_len) return 1;
            } else if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
                return 1;
            } else {
                return 0;
            }
        }
        dp1_wire_hdr_t h = c->hdr;
        uint8_t *body = c->body;
        c->hdr_got = 0;
        c->body_got = 0;

        if (peer_idx >= 0 && c->node_id == 0) {
            if (h.type != DP1_W_HELLO || !host_handle_hello(inst, peer_idx, &h, body))
                return 0;
        } else {
            handle_frame(inst, peer_idx >= 0 ? c->node_id : 1, &h, body);
        }
    }
}

static void host_drop_peer(dp1_inst_t *inst, int peer_idx) {
    uint32_t dropped_ids[DP1_MAX_PLAYERS];
    int dropped_is_p[DP1_MAX_PLAYERS];
    int ndropped = 0;
    int node;

    EnterCriticalSection(&inst->lock);
    node = inst->peers[peer_idx].node_id;
    conn_close(&inst->peers[peer_idx]);
    if (node > 0) {
        for (int i = 0; i < inst->nplayers; i++) {
            if (inst->players[i].owner_node == node) {
                dropped_ids[ndropped] = inst->players[i].id;
                dropped_is_p[ndropped] = inst->players[i].is_player;
                ndropped++;
            }
        }
        for (int i = 0; i < ndropped; i++)
            del_player_locked(inst, dropped_ids[i], 1);
    }
    LeaveCriticalSection(&inst->lock);

    for (int i = 0; i < ndropped; i++)
        broadcast_frame(inst, DP1_W_DEL_PLAYER, dropped_ids[i], (uint32_t)dropped_is_p[i], NULL, 0, node);
    DPLOG("host dropped client node=%d (%d players removed)\n", node, ndropped);
}

static void host_pump_udp(dp1_inst_t *inst) {
    for (;;) {
        dp1_udp_query_t q;
        struct sockaddr_in from;
        int fl = (int)sizeof from;
        int r = recvfrom(inst->udp_fd, (char *)&q, (int)sizeof q, 0, (struct sockaddr *)&from, &fl);
        if (r < 0) {
            int err = WSAGetLastError();
            if (err == WSAEMSGSIZE || err == WSAECONNRESET) continue;
            break;
        }
        if (r != (int)sizeof q || memcmp(q.magic, "DP1Q", 4) != 0 || q.version != 1)
            continue;

        dp1_udp_reply_t rep;
        memset(&rep, 0, sizeof rep);
        int send_it = 0;
        EnterCriticalSection(&inst->lock);
        if (inst->role == 1 && inst->new_players_enabled) {
            if (guid_is_zero(q.guid) || guid_is_zero(inst->sdesc.guidSession) ||
                memcmp(q.guid, inst->sdesc.guidSession, 16) == 0) {
                memcpy(rep.magic, "DP1A", 4);
                rep.version = 1;
                rep.tcp_port = inst->bound_port;
                rep.sdesc = inst->sdesc;
                rep.sdesc.dwSize = DP1_SESSIONDESC_SIZE;
                sanitize_sdesc(&rep.sdesc);
                /* Never leak session password in unauthenticated UDP discovery replies */
                memset(rep.sdesc.szPassword, 0, sizeof rep.sdesc.szPassword);
                send_it = 1;
            }
        }
        LeaveCriticalSection(&inst->lock);
        if (send_it)
            sendto(inst->udp_fd, (const char *)&rep, (int)sizeof rep, 0, (struct sockaddr *)&from, fl);
    }
}

static void host_pump_accept(dp1_inst_t *inst) {
    for (;;) {
        SOCKET s = accept(inst->listen_fd, NULL, NULL);
        if (s == INVALID_SOCKET) break;
        set_nonblock(s, 1);
        set_nodelay(s);
        EnterCriticalSection(&inst->lock);
        int slot = -1;
        for (int i = 0; i < DP1_MAX_PEERS; i++) {
            if (inst->peers[i].fd == INVALID_SOCKET) { slot = i; break; }
        }
        if (slot >= 0) {
            conn_init(&inst->peers[slot]);
            inst->peers[slot].fd = s;
        }
        LeaveCriticalSection(&inst->lock);
        if (slot < 0) closesocket(s);
    }
}

static DWORD WINAPI dp1_io_thread(LPVOID arg) {
    dp1_inst_t *inst = (dp1_inst_t *)arg;
    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        SOCKET ls = INVALID_SOCKET, ufd = INVALID_SOCKET, up = INVALID_SOCKET;
        SOCKET pfds[DP1_MAX_PEERS];
        int nactive = 0;

        EnterCriticalSection(&inst->lock);
        LONG closing = inst->closing;
        int role = inst->role;
        for (int i = 0; i < DP1_MAX_PEERS; i++) pfds[i] = INVALID_SOCKET;
        if (!closing) {
            if (role == 1) {
                if (inst->listen_fd != INVALID_SOCKET) { ls = inst->listen_fd; FD_SET(ls, &rfds); nactive++; }
                if (inst->udp_fd != INVALID_SOCKET)    { ufd = inst->udp_fd;   FD_SET(ufd, &rfds); nactive++; }
                for (int i = 0; i < DP1_MAX_PEERS; i++) {
                    if (inst->peers[i].fd != INVALID_SOCKET) {
                        pfds[i] = inst->peers[i].fd;
                        FD_SET(pfds[i], &rfds);
                        nactive++;
                    }
                }
            } else if (role == 2) {
                if (inst->up.fd != INVALID_SOCKET) { up = inst->up.fd; FD_SET(up, &rfds); nactive++; }
            }
        }
        LeaveCriticalSection(&inst->lock);

        if (closing || role == 0 || nactive == 0) break;

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 50000; /* 50 ms wake cadence */
        int sr = select(0, &rfds, NULL, NULL, &tv);
        if (sr < 0) {
            if (inst->closing) break;
            Sleep(10);
            continue;
        }
        if (sr == 0) continue;

        if (ls != INVALID_SOCKET && FD_ISSET(ls, &rfds)) host_pump_accept(inst);
        if (ufd != INVALID_SOCKET && FD_ISSET(ufd, &rfds)) host_pump_udp(inst);
        if (up != INVALID_SOCKET && FD_ISSET(up, &rfds)) {
            if (!conn_pump_read(inst, &inst->up, -1)) {
                EnterCriticalSection(&inst->lock);
                LONG was_closing = inst->closing;
                conn_close(&inst->up);
                if (!was_closing) queue_sys_lost(inst);
                LeaveCriticalSection(&inst->lock);
                return 0;
            }
        }
        for (int i = 0; i < DP1_MAX_PEERS; i++) {
            if (pfds[i] != INVALID_SOCKET && FD_ISSET(pfds[i], &rfds)) {
                if (!conn_pump_read(inst, &inst->peers[i], i))
                    host_drop_peer(inst, i);
            }
        }
    }
    return 0;
}

static void inst_close_session(dp1_inst_t *inst) {
    uint32_t local_ids[DP1_MAX_PLAYERS];
    int local_is_p[DP1_MAX_PLAYERS];
    int nlocal = 0;

    EnterCriticalSection(&inst->lock);
    if (inst->role != 0) {
        for (int i = 0; i < inst->nplayers; i++) {
            if (node_of(inst->players[i].id) == inst->node_id) {
                local_ids[nlocal] = inst->players[i].id;
                local_is_p[nlocal] = inst->players[i].is_player;
                nlocal++;
            }
        }
    }
    LeaveCriticalSection(&inst->lock);

    for (int i = 0; i < nlocal; i++)
        broadcast_frame(inst, DP1_W_DEL_PLAYER, local_ids[i], (uint32_t)local_is_p[i], NULL, 0, 0);

    EnterCriticalSection(&inst->lock);
    InterlockedExchange(&inst->closing, 1);
    HANDLE th = inst->thread;
    inst->thread = NULL;
    SOCKET ls = inst->listen_fd, ufd = inst->udp_fd;
    inst->listen_fd = INVALID_SOCKET;
    inst->udp_fd = INVALID_SOCKET;
    if (inst->up.fd != INVALID_SOCKET) shutdown(inst->up.fd, SD_BOTH);
    for (int i = 0; i < DP1_MAX_PEERS; i++)
        if (inst->peers[i].fd != INVALID_SOCKET) shutdown(inst->peers[i].fd, SD_BOTH);
    LeaveCriticalSection(&inst->lock);

    if (ls != INVALID_SOCKET) closesocket(ls);
    if (ufd != INVALID_SOCKET) closesocket(ufd);
    if (th) {
        WaitForSingleObject(th, 2000);
        CloseHandle(th);
    }

    EnterCriticalSection(&inst->lock);
    conn_close(&inst->up);
    for (int i = 0; i < DP1_MAX_PEERS; i++) conn_close(&inst->peers[i]);
    while (inst->msg_head) {
        dp1_msg_t *m = inst->msg_head;
        inst->msg_head = m->next;
        free(m);
    }
    inst->msg_tail = NULL;
    inst->nplayers = 0;
    inst->role = 0;
    inst->node_id = 0;
    inst->bound_port = 0;
    InterlockedExchange(&inst->closing, 0);
    LeaveCriticalSection(&inst->lock);
}

/* ---- Hostname / address parsing helper ---- */
static int resolve_ipv4(const char *host, uint16_t default_port, struct sockaddr_in *out) {
    if (!host || !*host) return 0;
    char hbuf[256];
    _snprintf(hbuf, sizeof hbuf, "%s", host);
    hbuf[sizeof(hbuf) - 1] = 0;
    uint16_t port = default_port;
    char *colon = strrchr(hbuf, ':');
    if (colon && colon[1]) {
        int p = atoi(colon + 1);
        if (p > 0 && p <= 65535) {
            port = (uint16_t)p;
            *colon = 0;
        }
    }
    struct addrinfo hints, *ai = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char pstr[16];
    _snprintf(pstr, sizeof pstr, "%u", (unsigned)port);
    pstr[sizeof(pstr) - 1] = 0;
    if (getaddrinfo(hbuf, pstr, &hints, &ai) != 0 || !ai) return 0;
    memcpy(out, ai->ai_addr, sizeof *out);
    freeaddrinfo(ai);
    return 1;
}

static void udp_send_probe(SOCKET ufd, const dp1_udp_query_t *q, const char *host, uint16_t default_tcp_port) {
    struct sockaddr_in dst;
    if (!resolve_ipv4(host, default_tcp_port, &dst)) return;
    dst.sin_port = htons((uint16_t)(ntohs(dst.sin_port) + 1u));
    sendto(ufd, (const char *)q, (int)sizeof *q, 0, (struct sockaddr *)&dst, (int)sizeof dst);
}

/* ---- Verified 24-slot inner CImpIDirectPlay COM methods (+0x00..+0x5c) ---- */

static HRESULT WINAPI dp1_QueryInterface(dp1_inst_t *self, const GUID *riid, void **ppv) {
    (void)riid;
    if (!self || !ppv) return DPERR_INVALIDPARAMS;
    *ppv = self;
    InterlockedIncrement(&self->refs);
    return DP_OK;
}

static ULONG WINAPI dp1_AddRef(dp1_inst_t *self) {
    if (!self) return 0;
    return (ULONG)InterlockedIncrement(&self->refs);
}

static ULONG WINAPI dp1_Release(dp1_inst_t *self) {
    if (!self) return 0;
    LONG n = InterlockedDecrement(&self->refs);
    if (n <= 0) {
        inst_close_session(self);
        DeleteCriticalSection(&self->tx_lock);
        DeleteCriticalSection(&self->lock);
        free(self);
        return 0;
    }
    return (ULONG)n;
}

static HRESULT WINAPI dp1_AddPlayerToGroup(dp1_inst_t *self, DWORD idGroup, DWORD idPlayer) {
    if (!self) return DPERR_INVALIDPARAMS;
    EnterCriticalSection(&self->lock);
    if (self->role == 0) { LeaveCriticalSection(&self->lock); return DPERR_NOCONNECTION; }
    dp1_player_t *g = find_player(self, idGroup);
    dp1_player_t *p = find_player(self, idPlayer);
    HRESULT hr = DP_OK;
    if (!g || g->is_player) hr = DPERR_INVALIDGROUP;
    else if (!p || !p->is_player) hr = DPERR_INVALIDPLAYER;
    else group_member_locked(self, idGroup, idPlayer, 1, 0);
    LeaveCriticalSection(&self->lock);
    if (hr == DP_OK) broadcast_frame(self, DP1_W_GROUP_ADD, idPlayer, idGroup, NULL, 0, 0);
    return hr;
}

static HRESULT WINAPI dp1_Close(dp1_inst_t *self, DWORD dwFlags) {
    (void)dwFlags;
    if (!self) return DPERR_INVALIDPARAMS;
    DPLOG("Close\n");
    inst_close_session(self);
    return DP_OK;
}

static HRESULT WINAPI dp1_CreatePlayer(dp1_inst_t *self, DWORD *lpid, char *friendly, char *formal,
                                       HANDLE *lphEvent, DWORD bPlayer) {
    if (!self || !lpid) return DPERR_INVALIDPARAMS;

    HANDLE ev_handle = NULL;
    if (bPlayer && lphEvent) {
        ev_handle = *lphEvent;
        if (!ev_handle) {
            ev_handle = CreateEventA(NULL, TRUE, FALSE, NULL);
            *lphEvent = ev_handle;
        }
    }

    dp1_wire_player_t wp;
    memset(&wp, 0, sizeof wp);
    EnterCriticalSection(&self->lock);
    if (self->role == 0) {
        LeaveCriticalSection(&self->lock);
        return DPERR_NOCONNECTION;
    }
    if (bPlayer && !self->new_players_enabled) {
        LeaveCriticalSection(&self->lock);
        return DPERR_CANTCREATEPLAYER;
    }
    if (bPlayer && self->sdesc.dwMaxPlayers > 0 &&
        self->sdesc.dwCurrentPlayers >= self->sdesc.dwMaxPlayers) {
        LeaveCriticalSection(&self->lock);
        return DPERR_CANTCREATEPLAYER;
    }
    if (self->nplayers >= DP1_MAX_PLAYERS) {
        LeaveCriticalSection(&self->lock);
        return DPERR_CANTCREATEPLAYER;
    }
    wp.dpId = ((uint32_t)self->node_id << 16) | (self->next_local++ & 0xFFFFu);
    wp.is_player = bPlayer ? 1u : 0u;
    const char *sname = (friendly && *friendly) ? friendly : (formal ? formal : "");
    const char *lname = (formal && *formal) ? formal : sname;
    copy_z(wp.szShortName, sizeof wp.szShortName, sname);
    copy_z(wp.szLongName, sizeof wp.szLongName, lname);
    add_player_locked(self, &wp, self->node_id, 0);
    dp1_player_t *p = find_player(self, wp.dpId);
    if (p) p->event_handle = ev_handle;
    if (ev_handle && self->msg_head) SetEvent(ev_handle);
    LeaveCriticalSection(&self->lock);

    *lpid = wp.dpId;
    broadcast_frame(self, DP1_W_ADD_PLAYER, wp.dpId, 0, &wp, (uint32_t)sizeof wp, 0);
    DPLOG("Create%s id=0x%08X \"%s\" (\"%s\")\n", bPlayer ? "Player" : "Group",
          wp.dpId, wp.szShortName, wp.szLongName);
    return DP_OK;
}

static HRESULT WINAPI dp1_DeletePlayerFromGroup(dp1_inst_t *self, DWORD idGroup, DWORD idPlayer) {
    if (!self) return DPERR_INVALIDPARAMS;
    EnterCriticalSection(&self->lock);
    if (self->role == 0) { LeaveCriticalSection(&self->lock); return DPERR_NOCONNECTION; }
    int ok = group_member_locked(self, idGroup, idPlayer, 0, 0);
    LeaveCriticalSection(&self->lock);
    if (!ok) return DPERR_INVALIDGROUP;
    broadcast_frame(self, DP1_W_GROUP_DEL, idPlayer, idGroup, NULL, 0, 0);
    return DP_OK;
}

static HRESULT WINAPI dp1_DestroyPlayer(dp1_inst_t *self, DWORD id, DWORD bPlayer) {
    if (!self) return DPERR_INVALIDPARAMS;
    int is_local = 0, removed = 0;
    EnterCriticalSection(&self->lock);
    dp1_player_t *p = find_player(self, id);
    if (p) {
        is_local = (node_of(id) == self->node_id);
        removed = del_player_locked(self, id, 0);
    }
    LeaveCriticalSection(&self->lock);
    if (!removed) return DPERR_INVALIDPLAYER;
    if (is_local) broadcast_frame(self, DP1_W_DEL_PLAYER, id, bPlayer ? 1u : 0u, NULL, 0, 0);
    DPLOG("Destroy%s id=0x%08lX (local=%d)\n", bPlayer ? "Player" : "Group", (unsigned long)id, is_local);
    return DP_OK;
}

static HRESULT WINAPI dp1_EnableNewPlayers(dp1_inst_t *self, BOOL bEnable) {
    if (!self) return DPERR_INVALIDPARAMS;
    EnterCriticalSection(&self->lock);
    self->new_players_enabled = bEnable != 0;
    LeaveCriticalSection(&self->lock);
    return DP_OK;
}

static HRESULT enum_players_common(dp1_inst_t *self, DWORD group_id, dp1_enum_players_cb cb,
                                   void *ctx, DWORD flags) {
    if (!self || !cb) return DPERR_INVALIDPARAMS;
    int want_groups = (flags & DPENUMPLAYERS_GROUP) != 0;
    dp1_player_t list[DP1_MAX_PLAYERS];
    int n = 0;
    int my_node;

    EnterCriticalSection(&self->lock);
    my_node = self->node_id;
    dp1_player_t *grp = group_id ? find_player(self, group_id) : NULL;
    for (int i = 0; i < self->nplayers; i++) {
        dp1_player_t *p = &self->players[i];
        if (want_groups ? p->is_player : !p->is_player) continue;
        if (group_id) {
            if (!grp || grp->is_player) continue;
            int in = 0;
            for (int j = 0; j < grp->nmembers; j++)
                if (grp->members[j] == p->id) { in = 1; break; }
            if (!in) continue;
        }
        int local = (node_of(p->id) == my_node);
        if ((flags & DPENUMPLAYERS_LOCAL) && !(flags & DPENUMPLAYERS_REMOTE) && !local) continue;
        if ((flags & DPENUMPLAYERS_REMOTE) && !(flags & DPENUMPLAYERS_LOCAL) && local) continue;
        list[n++] = *p;
    }
    LeaveCriticalSection(&self->lock);

    for (int i = 0; i < n; i++) {
        DWORD pflags = (node_of(list[i].id) == my_node ? DPENUMPLAYERS_LOCAL : DPENUMPLAYERS_REMOTE) |
                       (list[i].is_player ? 0u : DPENUMPLAYERS_GROUP);
        if (!cb(list[i].id, list[i].short_name, list[i].long_name, pflags, ctx)) break;
    }
    return DP_OK;
}

static HRESULT WINAPI dp1_EnumGroupPlayers(dp1_inst_t *self, DWORD idGroup, dp1_enum_players_cb cb,
                                           void *ctx, DWORD flags) {
    return enum_players_common(self, idGroup, cb, ctx, flags);
}

static HRESULT WINAPI dp1_EnumPlayers(dp1_inst_t *self, DWORD dwSessionId, dp1_enum_players_cb cb,
                                      void *ctx, DWORD flags) {
    (void)dwSessionId;
    return enum_players_common(self, 0, cb, ctx, flags);
}

static HRESULT WINAPI dp1_EnumSessions(dp1_inst_t *self, dp1_sdesc_t *lpSDesc, DWORD dwTimeout,
                                       dp1_enum_sessions_cb cb, void *ctx, DWORD dwFlags) {
    if (!self || !lpSDesc || !cb) return DPERR_INVALIDPARAMS;
    if (lpSDesc->dwSize != DP1_SESSIONDESC_SIZE) return DPERR_INVALIDPARAMS;
    ensure_wsa();

    uint16_t tcp_port = dp1_get_port();
    char cfg_hosts[256];
    dp1_get_host(cfg_hosts, sizeof cfg_hosts);

    DWORD wait_ms = dwTimeout ? dwTimeout : 250u;
    if (wait_ms > 300u) wait_ms = 300u;
    if (wait_ms < 50u) wait_ms = 50u;

    dp1_found_t discovered[DP1_MAX_FOUND];
    int ndisc = 0;

    SOCKET ufd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ufd != INVALID_SOCKET) {
        BOOL yes = TRUE;
        setsockopt(ufd, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
        set_nonblock(ufd, 1);

        dp1_udp_query_t q;
        memset(&q, 0, sizeof q);
        memcpy(q.magic, "DP1Q", 4);
        q.version = 1;
        memcpy(q.guid, lpSDesc->guidSession, 16);

        udp_send_probe(ufd, &q, "255.255.255.255", tcp_port);
        udp_send_probe(ufd, &q, "127.0.0.1", tcp_port);
        if (cfg_hosts[0]) {
            const char *p = cfg_hosts;
            while (*p) {
                while (*p == ',' || *p == ';' || *p == ' ' || *p == '\t') p++;
                if (!*p) break;
                const char *s = p;
                while (*p && *p != ',' && *p != ';' && *p != ' ' && *p != '\t') p++;
                char tok[256];
                size_t len = (size_t)(p - s);
                if (len >= sizeof tok) len = sizeof(tok) - 1;
                memcpy(tok, s, len);
                tok[len] = 0;
                udp_send_probe(ufd, &q, tok, tcp_port);
            }
        }

        DWORD start = GetTickCount();
        DWORD deadline = start + wait_ms;
        for (;;) {
            DWORD now = GetTickCount();
            if ((int32_t)(deadline - now) <= 0) break;
            DWORD left = deadline - now;
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(ufd, &rfds);
            struct timeval tv;
            tv.tv_sec = (long)(left / 1000u);
            tv.tv_usec = (long)((left % 1000u) * 1000u);
            int sr = select(0, &rfds, NULL, NULL, &tv);
            if (sr <= 0) break;
            for (;;) {
                dp1_udp_reply_t rep;
                struct sockaddr_in from;
                int fl = (int)sizeof from;
                int r = recvfrom(ufd, (char *)&rep, (int)sizeof rep, 0, (struct sockaddr *)&from, &fl);
                if (r < 0) break;
                if (r != (int)sizeof rep || memcmp(rep.magic, "DP1A", 4) != 0 || rep.version != 1)
                    continue;
                if (rep.sdesc.dwSize != DP1_SESSIONDESC_SIZE) continue;
                sanitize_sdesc(&rep.sdesc);
                memset(rep.sdesc.szPassword, 0, sizeof rep.sdesc.szPassword);
                if ((dwFlags & DPENUMSESSIONS_AVAILABLE) && !(dwFlags & DPENUMSESSIONS_ALL)) {
                    if (rep.sdesc.dwMaxPlayers > 0 && rep.sdesc.dwCurrentPlayers >= rep.sdesc.dwMaxPlayers)
                        continue;
                }
                from.sin_port = htons((uint16_t)rep.tcp_port);
                int idx = -1;
                for (int i = 0; i < ndisc; i++) {
                    if (discovered[i].sdesc.dwSession == rep.sdesc.dwSession &&
                        memcmp(discovered[i].sdesc.guidSession, rep.sdesc.guidSession, 16) == 0 &&
                        discovered[i].addr.sin_port == from.sin_port) {
                        idx = i;
                        break;
                    }
                }
                int is_existing = (idx >= 0);
                if (!is_existing && ndisc < DP1_MAX_FOUND) idx = ndisc++;
                if (idx >= 0) {
                    int keep_addr = is_existing &&
                                    discovered[idx].addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
                    discovered[idx].sdesc = rep.sdesc;
                    if (!keep_addr) discovered[idx].addr = from;
                    discovered[idx].seen_ms = GetTickCount();
                    DWORD fast_end = GetTickCount() + 50u;
                    if ((int32_t)(deadline - fast_end) > 0) deadline = fast_end;
                }
            }
        }
        closesocket(ufd);
    }

    EnterCriticalSection(&self->lock);
    self->nfound = ndisc;
    for (int i = 0; i < ndisc; i++) self->found[i] = discovered[i];
    LeaveCriticalSection(&self->lock);

    DPLOG("EnumSessions found %d session(s) on udp %u\n", ndisc, (unsigned)(tcp_port + 1u));

    DWORD to_val = dwTimeout;
    int stopped = 0;
    for (int i = 0; i < ndisc; i++) {
        dp1_sdesc_t copy = discovered[i].sdesc;
        if (!cb(&copy, ctx, &to_val, 0)) { stopped = 1; break; }
    }
    if (!stopped) cb(NULL, ctx, &to_val, DPESC_TIMEDOUT);
    return DP_OK;
}

static HRESULT fill_caps(dp1_inst_t *self, dp1_caps_t *c) {
    if (!self || !c || c->dwSize < DP1_CAPS_SIZE) return DPERR_INVALIDPARAMS;
    uint32_t sz = c->dwSize;
    memset(c, 0, sz);
    c->dwSize = sz;
    EnterCriticalSection(&self->lock);
    c->dwFlags = (self->role == 1 ? DPCAPS_ISHOST : 0u) | DPCAPS_GUARANTEEDSUPPORTED;
    LeaveCriticalSection(&self->lock);
    c->dwMaxBufferSize = 65000u;
    c->dwMaxQueueSize = 64u;
    c->dwMaxPlayers = DP1_MAX_PLAYERS;
    c->dwHundredBaud = 100000u;
    c->dwLatency = 10u;
    return DP_OK;
}

static HRESULT WINAPI dp1_GetCaps(dp1_inst_t *self, dp1_caps_t *lpCaps) {
    return fill_caps(self, lpCaps);
}

static HRESULT WINAPI dp1_GetMessageCount(dp1_inst_t *self, DWORD idPlayer, DWORD *lpdwCount) {
    if (!self || !lpdwCount) return DPERR_INVALIDPARAMS;
    DWORD count = 0;
    EnterCriticalSection(&self->lock);
    for (dp1_msg_t *m = self->msg_head; m; m = m->next) {
        if (!idPlayer || m->to == idPlayer || m->to == 0) count++;
    }
    LeaveCriticalSection(&self->lock);
    *lpdwCount = count;
    return DP_OK;
}

static HRESULT WINAPI dp1_GetPlayerCaps(dp1_inst_t *self, DWORD idPlayer, dp1_caps_t *lpCaps) {
    (void)idPlayer;
    return fill_caps(self, lpCaps);
}

static HRESULT WINAPI dp1_GetPlayerName(dp1_inst_t *self, DWORD idPlayer,
                                        char *lpFriendly, DWORD *lpdwFriendlyLen,
                                        char *lpFormal, DWORD *lpdwFormalLen) {
    if (!self) return DPERR_INVALIDPARAMS;
    char sname[DP1_SHORTNAMELEN], lname[DP1_LONGNAMELEN];
    int found = 0;
    EnterCriticalSection(&self->lock);
    dp1_player_t *p = find_player(self, idPlayer);
    if (p) {
        copy_z(sname, sizeof sname, p->short_name);
        copy_z(lname, sizeof lname, p->long_name);
        found = 1;
    }
    LeaveCriticalSection(&self->lock);
    if (!found) return DPERR_INVALIDPLAYER;

    DWORD fneed = (DWORD)strlen(sname) + 1u;
    DWORD lneed = (DWORD)strlen(lname) + 1u;
    HRESULT hr = DP_OK;
    if (lpdwFriendlyLen) {
        if (!lpFriendly || *lpdwFriendlyLen < fneed) hr = DPERR_BUFFERTOOSMALL;
        else memcpy(lpFriendly, sname, fneed);
        *lpdwFriendlyLen = fneed;
    }
    if (lpdwFormalLen) {
        if (!lpFormal || *lpdwFormalLen < lneed) hr = DPERR_BUFFERTOOSMALL;
        else memcpy(lpFormal, lname, lneed);
        *lpdwFormalLen = lneed;
    }
    return hr;
}

static HRESULT WINAPI dp1_Initialize(dp1_inst_t *self, const GUID *lpGuid) {
    (void)self; (void)lpGuid;
    return DPERR_ALREADYINITIALIZED;
}

static void parse_bind_ipv4(const char *addr, struct in_addr *out) {
    if (!addr || !*addr) { out->s_addr = htonl(INADDR_LOOPBACK); return; }
    if (strcmp(addr, "0.0.0.0") == 0 || strcmp(addr, "*") == 0) {
        out->s_addr = htonl(INADDR_ANY);
        return;
    }
    if (strcmp(addr, "127.0.0.1") == 0) {
        out->s_addr = htonl(INADDR_LOOPBACK);
        return;
    }
    unsigned long ip = inet_addr(addr);
    if (ip != INADDR_NONE) {
        out->s_addr = (u_long)ip;
        return;
    }
    struct sockaddr_in tmp;
    if (resolve_ipv4(addr, 1, &tmp)) {
        *out = tmp.sin_addr;
        return;
    }
    out->s_addr = htonl(INADDR_LOOPBACK);
}

static HRESULT open_create(dp1_inst_t *self, dp1_sdesc_t *sd) {
    ensure_wsa();
    uint16_t port = dp1_get_port();
    char bind_str[128];
    dp1_get_bind(bind_str, sizeof bind_str);
    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) return DPERR_NOCONNECTION;
    BOOL yes = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    parse_bind_ipv4(bind_str, &a.sin_addr);
    a.sin_port = htons(port);
    if (bind(ls, (struct sockaddr *)&a, (int)sizeof a) != 0 || listen(ls, 8) != 0) {
        DPLOG("host bind/listen failed on %s:%u (err=%d)\n", bind_str, (unsigned)port, WSAGetLastError());
        closesocket(ls);
        return DPERR_NOCONNECTION;
    }
    set_nonblock(ls, 1);

    SOCKET ufd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ufd != INVALID_SOCKET) {
        setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof yes);
        setsockopt(ufd, SOL_SOCKET, SO_BROADCAST, (const char *)&yes, sizeof yes);
        struct sockaddr_in ua = a;
        ua.sin_port = htons((uint16_t)(port + 1u));
        if (bind(ufd, (struct sockaddr *)&ua, (int)sizeof ua) != 0) {
            DPLOG("host udp bind failed on %s:%u (err=%d)\n", bind_str, (unsigned)(port + 1u), WSAGetLastError());
            closesocket(ufd);
            ufd = INVALID_SOCKET;
        } else {
            set_nonblock(ufd, 1);
        }
    }

    EnterCriticalSection(&self->lock);
    self->sdesc = *sd;
    sanitize_sdesc(&self->sdesc);
    self->sdesc.dwSize = DP1_SESSIONDESC_SIZE;
    self->sdesc.dwCurrentPlayers = 0;
    if (!self->sdesc.dwSession) {
        uint32_t seq = (uint32_t)InterlockedIncrement(&g_session_seq);
        self->sdesc.dwSession = (GetTickCount() ^ ((uint32_t)GetCurrentProcessId() << 16) ^ (seq * 0x9E3779B1u)) | 1u;
    }
    if (self->sdesc.dwMaxPlayers == 0 || self->sdesc.dwMaxPlayers > DP1_MAX_PLAYERS)
        self->sdesc.dwMaxPlayers = DP1_MAX_PLAYERS;
    self->listen_fd = ls;
    self->udp_fd = ufd;
    self->bound_port = port;
    self->role = 1;
    self->node_id = 1;
    self->next_local = 1;
    self->new_players_enabled = 1;
    InterlockedExchange(&self->closing, 0);
    *sd = self->sdesc;
    self->thread = CreateThread(NULL, 0, dp1_io_thread, self, 0, NULL);
    LeaveCriticalSection(&self->lock);

    DPLOG("Open(CREATE) \"%.*s\" session=0x%08X tcp=%u udp=%u\n",
          (int)DP1_SESSIONNAMELEN, sd->szSessionName, sd->dwSession, (unsigned)port, (unsigned)(port + 1u));
    return DP_OK;
}

static HRESULT open_join(dp1_inst_t *self, dp1_sdesc_t *sd) {
    ensure_wsa();
    struct sockaddr_in target;
    int have_target = 0;
    uint16_t def_port = dp1_get_port();

    if ((sd->dwFlags & DPOPEN_DIRECTCONNECT) && sd->szSessionName[0]) {
        char host_in[DP1_SESSIONNAMELEN + 1];
        memcpy(host_in, sd->szSessionName, DP1_SESSIONNAMELEN);
        host_in[DP1_SESSIONNAMELEN] = 0;
        if (resolve_ipv4(host_in, def_port, &target)) have_target = 1;
    }

    if (!have_target) {
        EnterCriticalSection(&self->lock);
        for (int i = 0; i < self->nfound; i++) {
            if (sd->dwSession == 0 || self->found[i].sdesc.dwSession == sd->dwSession) {
                target = self->found[i].addr;
                have_target = 1;
                break;
            }
        }
        LeaveCriticalSection(&self->lock);
    }

    if (!have_target) {
        char cfg[256];
        dp1_get_host(cfg, sizeof cfg);
        const char *h = cfg[0] ? cfg : "127.0.0.1";
        char first[256];
        _snprintf(first, sizeof first, "%s", h);
        first[sizeof(first) - 1] = 0;
        char *sep = strpbrk(first, ",; ");
        if (sep) *sep = 0;
        if (resolve_ipv4(first, def_port, &target)) have_target = 1;
    }
    if (!have_target) return DPERR_NOSESSIONS;

    HRESULT hr = DPERR_NOSESSIONS;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    dp1_wire_hdr_t wh;
    uint8_t *wbody = NULL;

    if (s != INVALID_SOCKET) {
        set_nonblock(s, 1);
        set_nodelay(s);
        int cr = connect(s, (struct sockaddr *)&target, (int)sizeof target);
        int conn_ok = (cr == 0);
        if (!conn_ok && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wfds, efds;
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
            struct timeval tv;
            tv.tv_sec = 3;
            tv.tv_usec = 0;
            if (select(0, NULL, &wfds, &efds, &tv) > 0 && FD_ISSET(s, &wfds)) {
                int so_err = 0;
                int sl = (int)sizeof so_err;
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so_err, &sl) == 0 && so_err == 0)
                    conn_ok = 1;
            }
        }
        if (conn_ok) {
            uint32_t want_sess = (sd->dwFlags & DPOPEN_DIRECTCONNECT) ? 0u : sd->dwSession;
            uint8_t hello[16u + DP1_PASSWORDLEN];
            memset(hello, 0, sizeof hello);
            memcpy(hello, sd->guidSession, 16);
            memcpy(hello + 16, sd->szPassword, DP1_PASSWORDLEN);
            hello[16u + DP1_PASSWORDLEN - 1u] = 0;
            if (send_frame(self, s, DP1_W_HELLO, want_sess, 0, hello, (uint32_t)sizeof hello) &&
                recv_exact_blocking(s, &wh, sizeof wh, 3000)) {
                if (wh.type == DP1_W_REJECT) {
                    hr = wh.from_id ? (HRESULT)wh.from_id : DPERR_NOSESSIONS;
                } else if (wh.type == DP1_W_WELCOME &&
                           wh.payload_len >= sizeof(dp1_sdesc_t) + 4u &&
                           wh.payload_len <= DP1_WIRE_MAX) {
                    wbody = (uint8_t *)malloc(wh.payload_len);
                    if (wbody && recv_exact_blocking(s, wbody, wh.payload_len, 3000)) {
                        hr = DP_OK;
                    } else {
                        free(wbody);
                        wbody = NULL;
                    }
                }
            }
        }
        if (hr != DP_OK) {
            closesocket(s);
            s = INVALID_SOCKET;
        }
    }

    if (hr != DP_OK) return hr;

    EnterCriticalSection(&self->lock);
    self->role = 2;
    self->node_id = (int)wh.from_id;
    self->next_local = 1;
    self->new_players_enabled = 1;
    InterlockedExchange(&self->closing, 0);
    conn_init(&self->up);
    self->up.fd = s;
    self->up.node_id = 1;

    uint32_t off = 0;
    memcpy(&self->sdesc, wbody + off, sizeof(dp1_sdesc_t));
    off += (uint32_t)sizeof(dp1_sdesc_t);
    sanitize_sdesc(&self->sdesc);
    self->sdesc.dwSize = DP1_SESSIONDESC_SIZE;
    self->sdesc.dwCurrentPlayers = 0;

    uint32_t npl = wh.to_id;
    for (uint32_t i = 0; i < npl && off + sizeof(dp1_wire_player_t) <= wh.payload_len; i++) {
        dp1_wire_player_t wp;
        memcpy(&wp, wbody + off, sizeof wp);
        off += (uint32_t)sizeof wp;
        sanitize_wire_player(&wp);
        add_player_locked(self, &wp, node_of(wp.dpId), 1);
    }
    if (off + 4u <= wh.payload_len) {
        uint32_t nlinks = 0;
        memcpy(&nlinks, wbody + off, 4);
        off += 4;
        for (uint32_t i = 0; i < nlinks && off + 8u <= wh.payload_len; i++) {
            uint32_t pair[2];
            memcpy(pair, wbody + off, 8);
            off += 8;
            group_member_locked(self, pair[0], pair[1], 1, 0);
        }
    }
    *sd = self->sdesc;
    self->thread = CreateThread(NULL, 0, dp1_io_thread, self, 0, NULL);
    LeaveCriticalSection(&self->lock);

    free(wbody);
    DPLOG("Open(JOIN) \"%.*s\" node=%d players=%u\n",
          (int)DP1_SESSIONNAMELEN, sd->szSessionName, self->node_id, sd->dwCurrentPlayers);
    return DP_OK;
}

static HRESULT WINAPI dp1_Open(dp1_inst_t *self, dp1_sdesc_t *lpSDesc, DWORD dwReserved0) {
    (void)dwReserved0;
    if (!self || !lpSDesc || lpSDesc->dwSize != DP1_SESSIONDESC_SIZE) return DPERR_INVALIDPARAMS;
    EnterCriticalSection(&self->lock);
    int already = self->role != 0;
    LeaveCriticalSection(&self->lock);
    if (already) return DPERR_ALREADYINITIALIZED;

    if (lpSDesc->dwFlags & DPOPEN_CREATESESSION) {
        sanitize_sdesc(lpSDesc);
        return open_create(self, lpSDesc);
    }
    if (lpSDesc->dwFlags & (DPOPEN_OPENSESSION | DPOPEN_DIRECTCONNECT)) {
        sanitize_sdesc(lpSDesc);
        return open_join(self, lpSDesc);
    }
    return DPERR_INVALIDPARAMS;
}

static HRESULT WINAPI dp1_Receive(dp1_inst_t *self, DWORD *lpidFrom, DWORD *lpidTo, DWORD dwFlags,
                                  void *lpData, DWORD *lpdwSize) {
    if (!self || !lpdwSize) return DPERR_INVALIDPARAMS;
    if (dwFlags == 0) dwFlags = DPRECEIVE_ALL;

    DWORD want_from = lpidFrom ? *lpidFrom : 0;
    DWORD want_to = lpidTo ? *lpidTo : 0;
    DWORD buf_cap = *lpdwSize;

    EnterCriticalSection(&self->lock);
    dp1_msg_t *prev = NULL, *m = self->msg_head;
    while (m) {
        int match = 1;
        if ((dwFlags & DPRECEIVE_TOPLAYER) && lpidTo) {
            if (m->to != want_to && m->to != 0) match = 0;
        }
        if (match && (dwFlags & DPRECEIVE_FROMPLAYER) && lpidFrom) {
            if (m->from != want_from) match = 0;
        }
        if (match) break;
        prev = m;
        m = m->next;
    }

    HRESULT hr = DPERR_NOMESSAGES;
    if (m) {
        if (!lpData || buf_cap < m->size) {
            *lpdwSize = m->size;
            hr = DPERR_BUFFERTOOSMALL;
        } else {
            if (m->size) memcpy(lpData, m->data, m->size);
            *lpdwSize = m->size;
            if (lpidFrom) *lpidFrom = m->from;
            if (lpidTo) *lpidTo = m->to ? m->to : want_to;
            if (!(dwFlags & DPRECEIVE_PEEK)) {
                if (prev) prev->next = m->next;
                else self->msg_head = m->next;
                if (self->msg_tail == m) self->msg_tail = prev;
                free(m);
            }
            hr = DP_OK;
        }
    }
    LeaveCriticalSection(&self->lock);
    return hr;
}

static HRESULT WINAPI dp1_SaveSession(dp1_inst_t *self, void *lpBuf, DWORD *lpdwSize) {
    (void)self; (void)lpBuf; (void)lpdwSize;
    return DPERR_UNSUPPORTED;
}

static HRESULT WINAPI dp1_Slot20(dp1_inst_t *self, void *a, void *b, DWORD c) {
    (void)self; (void)a; (void)b; (void)c;
    return DPERR_UNSUPPORTED;
}

static HRESULT WINAPI dp1_Slot21(dp1_inst_t *self, void *a, void *b, DWORD c) {
    (void)self; (void)a; (void)b; (void)c;
    return DPERR_UNSUPPORTED;
}

static HRESULT WINAPI dp1_Send(dp1_inst_t *self, DWORD idFrom, DWORD idTo, DWORD dwFlags,
                               const void *lpData, DWORD dwSize) {
    (void)dwFlags;
    if (!self || (!lpData && dwSize) || dwSize > DP1_WIRE_MAX) return DPERR_INVALIDPARAMS;

    int send_remote = 0;
    EnterCriticalSection(&self->lock);
    if (self->role == 0) {
        LeaveCriticalSection(&self->lock);
        return DPERR_NOCONNECTION;
    }
    deliver_local_locked(self, idFrom, idTo, lpData, dwSize);
    dp1_player_t *target = idTo ? find_player(self, idTo) : NULL;
    if (idTo == 0 || node_of(idTo) != self->node_id || (target && !target->is_player))
        send_remote = 1;
    LeaveCriticalSection(&self->lock);

    if (send_remote) broadcast_frame(self, DP1_W_DATA, idFrom, idTo, lpData, dwSize, 0);
    return DP_OK;
}

static HRESULT WINAPI dp1_SetPlayerName(dp1_inst_t *self, DWORD idPlayer, const char *friendly,
                                        const char *formal, DWORD bPlayer) {
    (void)bPlayer;
    if (!self) return DPERR_INVALIDPARAMS;
    uint8_t wire[DP1_SHORTNAMELEN + DP1_LONGNAMELEN];
    memset(wire, 0, sizeof wire);
    int found = 0;
    EnterCriticalSection(&self->lock);
    dp1_player_t *p = find_player(self, idPlayer);
    if (p) {
        const char *sn = (friendly && *friendly) ? friendly : (formal ? formal : "");
        const char *ln = (formal && *formal) ? formal : sn;
        copy_z(p->short_name, sizeof p->short_name, sn);
        copy_z(p->long_name, sizeof p->long_name, ln);
        memcpy(wire, p->short_name, DP1_SHORTNAMELEN);
        memcpy(wire + DP1_SHORTNAMELEN, p->long_name, DP1_LONGNAMELEN);
        found = 1;
    }
    LeaveCriticalSection(&self->lock);
    if (!found) return DPERR_INVALIDPLAYER;
    broadcast_frame(self, DP1_W_SET_NAME, idPlayer, 0, wire, (uint32_t)sizeof wire, 0);
    return DP_OK;
}

static const dp1_vtbl_t g_dp1_vtbl = {
    dp1_QueryInterface,
    dp1_AddRef,
    dp1_Release,
    dp1_AddPlayerToGroup,
    dp1_Close,
    dp1_CreatePlayer,
    dp1_DeletePlayerFromGroup,
    dp1_DestroyPlayer,
    dp1_EnableNewPlayers,
    dp1_EnumGroupPlayers,
    dp1_EnumPlayers,
    dp1_EnumSessions,
    dp1_GetCaps,
    dp1_GetMessageCount,
    dp1_GetPlayerCaps,
    dp1_GetPlayerName,
    dp1_Initialize,
    dp1_Open,
    dp1_Receive,
    dp1_SaveSession,
    dp1_Slot20,
    dp1_Slot21,
    dp1_Send,
    dp1_SetPlayerName
};

void *__cdecl dplay1_sp_create(const GUID *guid) {
    (void)guid;
    ensure_wsa();
    dp1_inst_t *inst = (dp1_inst_t *)calloc(1, sizeof *inst);
    if (!inst) return NULL;
    inst->vtbl = &g_dp1_vtbl;
    inst->refs = 1;
    InitializeCriticalSection(&inst->lock);
    InitializeCriticalSection(&inst->tx_lock);
    inst->listen_fd = INVALID_SOCKET;
    inst->udp_fd = INVALID_SOCKET;
    conn_init(&inst->up);
    for (int i = 0; i < DP1_MAX_PEERS; i++) conn_init(&inst->peers[i]);
    inst->new_players_enabled = 1;
    inst->next_local = 1;
    DPLOG("dplay1_sp_create -> %p\n", (void *)inst);
    return inst;
}

#endif /* _WIN32 */
