/*
 * dplay1_sp.c - Cross-platform DirectPlay 1.0 Service Provider for win32hle
 * (dpwsock.dll / dpsocket.dll).
 *
 * Exports __cdecl CreateNewDirectPlay(LPGUID) returning a guest-visible
 * 24-slot inner CImpIDirectPlay COM object (+0x00..+0x5c) verified against
 * retail HELLBEND.EXE (0x4efd50 proxy) and DPWSOCK.DLL / DPSOCKET.DLL.
 *
 * Transport: POSIX TCP star topology (default TCP port 2300, override via
 * hle_dplay1_set_config() or HB_MP_PORT) + UDP LAN/loopback session discovery
 * on port + 1 (default UDP 2301). Wire format is 100% identical to
 * runtime/native32/dplay1_sp.c for Linux <-> Windows cross-play.
 *
 * All session state is per-instance (dp1_inst_t) so multiple COM objects
 * (e.g. Host + Joiner in the same process for selftests) work simultaneously.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include "win32hle.h"

/* ---- DirectPlay 1.0 constants (verified against HELLBEND.EXE & DPWSOCK.DLL) ---- */
#define DP_OK                       0x00000000u
#define DPERR_ALREADYINITIALIZED    0x88770005u
#define DPERR_BUFFERTOOSMALL        0x8877001Eu
#define DPERR_CANTCREATEPLAYER      0x8877003Cu
#define DPERR_NOCONNECTION          0x88770050u
#define DPERR_INVALIDGROUP          0x8877008Au
#define DPERR_INVALIDPLAYER         0x88770096u
#define DPERR_NOSESSIONS            0x887700BCu
#define DPERR_NOMESSAGES            0x887700BEu
#define DPERR_INVALIDPASSWORD       0x88770154u  /* MAKE_DPHRESULT(340) */
#define DPERR_UNSUPPORTED           0x80004001u
#define DPERR_GENERIC               0x80004005u
#define DPERR_INVALIDPARAMS         0x80070057u

#define DPOPEN_OPENSESSION          0x00000001u
#define DPOPEN_CREATESESSION        0x00000002u
#define DPOPEN_DIRECTCONNECT        0x00000004u  /* DPSOCKET direct IP/hostname in szSessionName */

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
#define DP1_SESSIONDESC_SIZE        0x7Cu  /* 124 bytes */
#define DP1_CAPS_SIZE               0x1Cu  /* 28 bytes */

#define DP1_DEFAULT_PORT            2300u
#define DP1_MAX_INSTANCES           16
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
} dp1_sdesc_t;                                /* total 0x7c = 124 bytes */

typedef struct {
    uint32_t dwSize;                          /* +0x00: 0x1c (28) */
    uint32_t dwFlags;                         /* +0x04 */
    uint32_t dwMaxBufferSize;                 /* +0x08 */
    uint32_t dwMaxQueueSize;                  /* +0x0c */
    uint32_t dwMaxPlayers;                    /* +0x10 */
    uint32_t dwHundredBaud;                   /* +0x14 */
    uint32_t dwLatency;                       /* +0x18 */
} dp1_caps_t;                                 /* total 0x1c = 28 bytes */

typedef struct {
    uint32_t dwType;                          /* +0x00: DPSYS_ADDPLAYER (0x0003) */
    uint32_t dwPlayerType;                    /* +0x04: 1=player, 0=group */
    uint32_t dpId;                            /* +0x08 */
    char     szLongName[DP1_LONGNAMELEN];     /* +0x0c (52) */
    char     szShortName[DP1_SHORTNAMELEN];   /* +0x40 (20) */
    uint32_t dwCurrentPlayers;                /* +0x54 */
} dp1_msg_addplayer_t;                        /* total 0x58 = 88 bytes */

typedef struct {
    uint32_t dwType;                          /* +0x00: DPSYS_DELETEPLAYER (0x0005) */
    uint32_t dpId;                            /* +0x04 */
} dp1_msg_delplayer_t;                        /* total 8 bytes */

typedef struct {
    uint32_t dwType;                          /* +0x00: 0x0007 or 0x0021 */
    uint32_t dpIdGroup;                       /* +0x04 */
    uint32_t dpIdPlayer;                      /* +0x08 */
} dp1_msg_group_t;                            /* total 12 bytes */

/* ---- Shared wire protocol (identical to runtime/native32/dplay1_sp.c) ---- */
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

/* Compile-time layout assertions matching retail HELLBEND.EXE & DPWSOCK.DLL */
typedef char dp1_assert_sdesc[sizeof(dp1_sdesc_t) == 0x7C ? 1 : -1];
typedef char dp1_assert_caps[sizeof(dp1_caps_t) == 0x1C ? 1 : -1];
typedef char dp1_assert_add[sizeof(dp1_msg_addplayer_t) == 0x58 ? 1 : -1];
typedef char dp1_assert_del[sizeof(dp1_msg_delplayer_t) == 8 ? 1 : -1];
typedef char dp1_assert_whdr[sizeof(dp1_wire_hdr_t) == 16 ? 1 : -1];
typedef char dp1_assert_wpl[sizeof(dp1_wire_player_t) == 80 ? 1 : -1];
typedef char dp1_assert_uq[sizeof(dp1_udp_query_t) == 24 ? 1 : -1];
typedef char dp1_assert_ur[sizeof(dp1_udp_reply_t) == 136 ? 1 : -1];

/* ---- Per-instance runtime structures ---- */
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
    uint32_t event_handle;
    uint32_t members[DP1_MAX_PLAYERS];
    int      nmembers;
} dp1_player_t;

typedef struct {
    dp1_sdesc_t        sdesc;
    struct sockaddr_in addr;
    uint32_t           seen_ms;
} dp1_found_t;

typedef struct {
    int            fd;
    int            node_id;    /* 0 while awaiting HELLO, 2..17 once active */
    dp1_wire_hdr_t hdr;
    uint32_t       hdr_got;
    uint8_t       *body;
    uint32_t       body_cap;
    uint32_t       body_got;
} dp1_conn_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_mutex_t tx_lock;
    int             role;        /* 0=idle, 1=host, 2=client */
    int             node_id;     /* 1=host, 2..17=client */
    uint32_t        next_local;
    int             new_players_enabled;
    int             closing;
    int             thread_running;
    pthread_t       thread;
    int             wake_pipe[2];
    int             listen_fd;
    int             udp_fd;
    uint16_t        bound_port;
    dp1_conn_t      up;
    dp1_conn_t      peers[DP1_MAX_PEERS];
    dp1_sdesc_t     sdesc;
    dp1_player_t    players[DP1_MAX_PLAYERS];
    int             nplayers;
    dp1_msg_t      *msg_head;
    dp1_msg_t      *msg_tail;
    int             pending_signal;
    dp1_found_t     found[DP1_MAX_FOUND];
    int             nfound;
} dp1_inst_t;

/* ---- Global config & instance table ---- */
static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static char            g_cfg_host[256];
static char            g_cfg_bind[128];
static uint16_t        g_cfg_port;
static uint32_t        g_session_seq;
static int             g_log = -1;

static dp1_inst_t     *g_inst[DP1_MAX_INSTANCES];
static uint32_t        g_vt_dp1;

#define DP1_SLOT(self) MEM32((self) + 8u)

#define DPLOG(...) do { \
    if (g_log < 0) g_log = getenv("HB_MP_LOG") != NULL || getenv("PCRECOMP_DPLOG") != NULL; \
    if (g_log) fprintf(stderr, "[dplay1] " __VA_ARGS__); \
} while (0)

static dp1_inst_t *inst_of(uint32_t self) {
    if (!self) return NULL;
    uint32_t s = DP1_SLOT(self);
    return s < DP1_MAX_INSTANCES ? g_inst[s] : NULL;
}

static uint16_t dp1_get_port(void) {
    uint16_t p;
    pthread_mutex_lock(&g_cfg_lock);
    p = g_cfg_port;
    pthread_mutex_unlock(&g_cfg_lock);
    if (p) return p;
    const char *env = getenv("HB_MP_PORT");
    if (env && atoi(env) > 0 && atoi(env) < 65535) return (uint16_t)atoi(env);
    return DP1_DEFAULT_PORT;
}

static void dp1_get_host(char *out, size_t n) {
    if (!n) return;
    pthread_mutex_lock(&g_cfg_lock);
    snprintf(out, n, "%s", g_cfg_host);
    pthread_mutex_unlock(&g_cfg_lock);
    out[n - 1] = 0;
    if (!out[0]) {
        const char *env = getenv("HB_MP_HOST");
        if (env && *env) {
            snprintf(out, n, "%s", env);
            out[n - 1] = 0;
        }
    }
}

static void dp1_get_bind(char *out, size_t n) {
    if (!n) return;
    pthread_mutex_lock(&g_cfg_lock);
    snprintf(out, n, "%s", g_cfg_bind);
    pthread_mutex_unlock(&g_cfg_lock);
    out[n - 1] = 0;
    if (!out[0]) {
        const char *env = getenv("HB_MP_BIND");
        if (env && *env) {
            snprintf(out, n, "%s", env);
            out[n - 1] = 0;
        }
    }
    if (!out[0]) {
        snprintf(out, n, "127.0.0.1");
        out[n - 1] = 0;
    }
}

void hle_dplay1_set_config(const char *host, uint16_t port) {
    pthread_mutex_lock(&g_cfg_lock);
    if (host) {
        snprintf(g_cfg_host, sizeof g_cfg_host, "%s", host);
        g_cfg_host[sizeof(g_cfg_host) - 1] = 0;
    }
    if (port) g_cfg_port = port;
    pthread_mutex_unlock(&g_cfg_lock);
}

void hle_dplay1_set_bind(const char *bind_addr) {
    pthread_mutex_lock(&g_cfg_lock);
    if (bind_addr && *bind_addr) {
        snprintf(g_cfg_bind, sizeof g_cfg_bind, "%s", bind_addr);
        g_cfg_bind[sizeof(g_cfg_bind) - 1] = 0;
    } else {
        g_cfg_bind[0] = 0;
    }
    pthread_mutex_unlock(&g_cfg_lock);
}

int hle_dplay1_get_listen_addr(uint32_t *ipv4_be, uint16_t *port) {
    for (int i = 0; i < DP1_MAX_INSTANCES; i++) {
        dp1_inst_t *inst = g_inst[i];
        if (!inst) continue;
        pthread_mutex_lock(&inst->lock);
        int fd = (inst->role == 1) ? inst->listen_fd : -1;
        if (fd >= 0) {
            struct sockaddr_in sa;
            socklen_t sl = sizeof sa;
            if (getsockname(fd, (struct sockaddr *)&sa, &sl) == 0) {
                if (ipv4_be) *ipv4_be = sa.sin_addr.s_addr;
                if (port) *port = ntohs(sa.sin_port);
                pthread_mutex_unlock(&inst->lock);
                return 1;
            }
        }
        pthread_mutex_unlock(&inst->lock);
    }
    return 0;
}

/* ---- Socket & wire helpers ---- */
static void set_nonblock(int fd, int on) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
}

static void set_nodelay(int fd) {
    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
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
    c->fd = -1;
}

static void conn_close(dp1_conn_t *c) {
    if (c->fd >= 0) {
        shutdown(c->fd, SHUT_RDWR);
        close(c->fd);
        c->fd = -1;
    }
    free(c->body);
    c->body = NULL;
    c->body_cap = 0;
    c->body_got = 0;
    c->hdr_got = 0;
    c->node_id = 0;
}

static void inst_wake(dp1_inst_t *inst) {
    if (inst->wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(inst->wake_pipe[1], &b, 1);
        (void)r;
    }
}

static int send_raw(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    int retries = 0;
    while (sent < len) {
        ssize_t r = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (r > 0) {
            sent += (size_t)r;
            retries = 0;
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++retries > 200) return 0;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, 10) < 0 && errno != EINTR) return 0;
        } else {
            return 0;
        }
    }
    return 1;
}

static int send_frame(dp1_inst_t *inst, int fd, uint32_t type, uint32_t from_id, uint32_t to_id,
                      const void *payload, uint32_t len) {
    if (fd < 0 || len > DP1_WIRE_MAX) return 0;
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
    pthread_mutex_lock(&inst->tx_lock);
    int ok = send_raw(fd, buf, total);
    pthread_mutex_unlock(&inst->tx_lock);
    if (buf != stack_buf) free(buf);
    return ok;
}

static void broadcast_frame(dp1_inst_t *inst, uint32_t type, uint32_t from_id, uint32_t to_id,
                            const void *payload, uint32_t len, int except_node) {
    int fds[DP1_MAX_PEERS];
    int nfds = 0;
    pthread_mutex_lock(&inst->lock);
    if (inst->role == 1) {
        for (int i = 0; i < DP1_MAX_PEERS; i++) {
            if (inst->peers[i].fd >= 0 && inst->peers[i].node_id > 0 &&
                inst->peers[i].node_id != except_node) {
                fds[nfds++] = inst->peers[i].fd;
            }
        }
    } else if (inst->role == 2 && inst->up.fd >= 0) {
        fds[nfds++] = inst->up.fd;
    }
    pthread_mutex_unlock(&inst->lock);
    for (int i = 0; i < nfds; i++)
        send_frame(inst, fds[i], type, from_id, to_id, payload, len);
}

static int recv_exact_blocking(int fd, void *buf, size_t len, int timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    uint32_t start = hle_ticks_ms();
    while (got < len) {
        int left = timeout_ms - (int)(hle_ticks_ms() - start);
        if (left <= 0) return 0;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, left);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (pr == 0) return 0;
        ssize_t r = recv(fd, p + got, len - got, 0);
        if (r > 0) got += (size_t)r;
        else if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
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
    inst->pending_signal = 1;
}

static void flush_guest_events(dp1_inst_t *inst) {
    uint32_t evs[DP1_MAX_PLAYERS];
    int nevs = 0;
    pthread_mutex_lock(&inst->lock);
    if (inst->pending_signal && inst->msg_head) {
        inst->pending_signal = 0;
        for (int i = 0; i < inst->nplayers; i++) {
            dp1_player_t *p = &inst->players[i];
            if (p->is_player && p->event_handle && node_of(p->id) == inst->node_id)
                evs[nevs++] = p->event_handle;
        }
    }
    pthread_mutex_unlock(&inst->lock);
    for (int i = 0; i < nevs; i++) hle_set_event(evs[i]);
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
    /* Remove from all groups */
    for (int i = 0; i < inst->nplayers; i++) {
        dp1_player_t *g = &inst->players[i];
        for (int j = 0; j < g->nmembers; j++) {
            if (g->members[j] == id) {
                g->members[j] = g->members[--g->nmembers];
                j--;
            }
        }
    }
    /* Preserve creation order of remaining players (Host stays first) */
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

    pthread_mutex_lock(&inst->lock);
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
    pthread_mutex_unlock(&inst->lock);

    if (is_host && relay)
        broadcast_frame(inst, h->type, h->from_id, h->to_id, relay_body, relay_len, from_node);
}

static int host_handle_hello(dp1_inst_t *inst, int peer_idx, const dp1_wire_hdr_t *h, const uint8_t *body) {
    uint8_t *wbuf = NULL;
    uint32_t wlen = 0;
    int node = peer_idx + 2;
    uint32_t nplayers = 0;
    int fd = -1;
    uint32_t reject_err = 0;

    pthread_mutex_lock(&inst->lock);
    fd = inst->peers[peer_idx].fd;
    int accept_ok = inst->role == 1 && inst->new_players_enabled;
    if (!accept_ok) reject_err = DPERR_NOSESSIONS;
    if (accept_ok && inst->sdesc.dwMaxPlayers > 0 &&
        inst->sdesc.dwCurrentPlayers >= inst->sdesc.dwMaxPlayers) {
        accept_ok = 0;
        reject_err = DPERR_NOSESSIONS;
    }
    if (accept_ok && h->from_id != 0 && h->from_id != inst->sdesc.dwSession) {
        accept_ok = 0;
        reject_err = DPERR_NOSESSIONS;
    }
    if (accept_ok && h->payload_len >= 16 && !guid_is_zero(body) &&
        !guid_is_zero(inst->sdesc.guidSession) &&
        memcmp(body, inst->sdesc.guidSession, 16) != 0) {
        accept_ok = 0;
        reject_err = DPERR_NOSESSIONS;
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
            reject_err = DPERR_INVALIDPASSWORD;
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
    pthread_mutex_unlock(&inst->lock);

    if (!wbuf || fd < 0) {
        if (!accept_ok && fd >= 0 && reject_err)
            send_frame(inst, fd, DP1_W_REJECT, reject_err, 0, NULL, 0);
        free(wbuf);
        return 0;
    }
    int sent = send_frame(inst, fd, DP1_W_WELCOME, (uint32_t)node, nplayers, wbuf, wlen);
    free(wbuf);
    DPLOG("host accepted client node=%d (players=%u) sent=%d\n", node, nplayers, sent);
    return sent;
}

/* Read available bytes from a non-blocking connection. Returns 1 if alive, 0 on disconnect/error. */
static int conn_pump_read(dp1_inst_t *inst, dp1_conn_t *c, int peer_idx) {
    for (;;) {
        if (c->hdr_got < sizeof(dp1_wire_hdr_t)) {
            ssize_t r = recv(c->fd, (uint8_t *)&c->hdr + c->hdr_got,
                             sizeof(dp1_wire_hdr_t) - c->hdr_got, 0);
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
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return 1;
            } else {
                return 0;
            }
        }
        if (c->body_got < c->hdr.payload_len) {
            ssize_t r = recv(c->fd, c->body + c->body_got, c->hdr.payload_len - c->body_got, 0);
            if (r > 0) {
                c->body_got += (uint32_t)r;
                if (c->body_got < c->hdr.payload_len) return 1;
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return 1;
            } else {
                return 0;
            }
        }
        /* Complete frame received */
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

    pthread_mutex_lock(&inst->lock);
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
    pthread_mutex_unlock(&inst->lock);

    for (int i = 0; i < ndropped; i++)
        broadcast_frame(inst, DP1_W_DEL_PLAYER, dropped_ids[i], (uint32_t)dropped_is_p[i], NULL, 0, node);
    DPLOG("host dropped client node=%d (%d players removed)\n", node, ndropped);
}

static void host_pump_udp(dp1_inst_t *inst) {
    for (;;) {
        dp1_udp_query_t q;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        ssize_t r = recvfrom(inst->udp_fd, &q, sizeof q, 0, (struct sockaddr *)&from, &fl);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r != (ssize_t)sizeof q || memcmp(q.magic, "DP1Q", 4) != 0 || q.version != 1)
            continue;

        dp1_udp_reply_t rep;
        memset(&rep, 0, sizeof rep);
        int send_it = 0;
        pthread_mutex_lock(&inst->lock);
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
        pthread_mutex_unlock(&inst->lock);
        if (send_it) {
            ssize_t sr = sendto(inst->udp_fd, &rep, sizeof rep, 0, (struct sockaddr *)&from, fl);
            (void)sr;
        }
    }
}

static void host_pump_accept(dp1_inst_t *inst) {
    for (;;) {
        int s = accept(inst->listen_fd, NULL, NULL);
        if (s < 0) {
            if (errno == EINTR) continue;
            break;
        }
        set_nonblock(s, 1);
        set_nodelay(s);
        pthread_mutex_lock(&inst->lock);
        int slot = -1;
        for (int i = 0; i < DP1_MAX_PEERS; i++) {
            if (inst->peers[i].fd < 0) { slot = i; break; }
        }
        if (slot >= 0) {
            conn_init(&inst->peers[slot]);
            inst->peers[slot].fd = s;
        }
        pthread_mutex_unlock(&inst->lock);
        if (slot < 0) close(s);
    }
}

static void *dp1_io_thread(void *arg) {
    dp1_inst_t *inst = (dp1_inst_t *)arg;
    for (;;) {
        struct pollfd pfds[3 + DP1_MAX_PEERS];
        int pmap[3 + DP1_MAX_PEERS]; /* -1=wake, -2=listen, -3=udp, -4=up, >=0=peer idx */
        int nfds = 0;

        pthread_mutex_lock(&inst->lock);
        int closing = inst->closing;
        int role = inst->role;
        if (!closing) {
            if (inst->wake_pipe[0] >= 0) {
                pfds[nfds].fd = inst->wake_pipe[0];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                pmap[nfds++] = -1;
            }
            if (role == 1) {
                if (inst->listen_fd >= 0) {
                    pfds[nfds].fd = inst->listen_fd;
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    pmap[nfds++] = -2;
                }
                if (inst->udp_fd >= 0) {
                    pfds[nfds].fd = inst->udp_fd;
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    pmap[nfds++] = -3;
                }
                for (int i = 0; i < DP1_MAX_PEERS; i++) {
                    if (inst->peers[i].fd >= 0) {
                        pfds[nfds].fd = inst->peers[i].fd;
                        pfds[nfds].events = POLLIN;
                        pfds[nfds].revents = 0;
                        pmap[nfds++] = i;
                    }
                }
            } else if (role == 2) {
                if (inst->up.fd >= 0) {
                    pfds[nfds].fd = inst->up.fd;
                    pfds[nfds].events = POLLIN;
                    pfds[nfds].revents = 0;
                    pmap[nfds++] = -4;
                }
            }
        }
        pthread_mutex_unlock(&inst->lock);

        if (closing || role == 0 || nfds == 0) break;

        int pr = poll(pfds, (nfds_t)nfds, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        for (int i = 0; i < nfds; i++) {
            if (!pfds[i].revents) continue;
            int tag = pmap[i];
            if (tag == -1) {
                char drain[32];
                while (read(inst->wake_pipe[0], drain, sizeof drain) > 0) ;
            } else if (tag == -2) {
                host_pump_accept(inst);
            } else if (tag == -3) {
                host_pump_udp(inst);
            } else if (tag == -4) {
                if (!conn_pump_read(inst, &inst->up, -1)) {
                    pthread_mutex_lock(&inst->lock);
                    int was_closing = inst->closing;
                    conn_close(&inst->up);
                    if (!was_closing) queue_sys_lost(inst);
                    pthread_mutex_unlock(&inst->lock);
                    return NULL;
                }
            } else if (tag >= 0) {
                if (!conn_pump_read(inst, &inst->peers[tag], tag))
                    host_drop_peer(inst, tag);
            }
        }
    }
    return NULL;
}

static void inst_close_session(dp1_inst_t *inst) {
    /* Notify peers that our local players are leaving before shutting down sockets */
    uint32_t local_ids[DP1_MAX_PLAYERS];
    int local_is_p[DP1_MAX_PLAYERS];
    int nlocal = 0;

    pthread_mutex_lock(&inst->lock);
    if (inst->role != 0) {
        for (int i = 0; i < inst->nplayers; i++) {
            if (node_of(inst->players[i].id) == inst->node_id) {
                local_ids[nlocal] = inst->players[i].id;
                local_is_p[nlocal] = inst->players[i].is_player;
                nlocal++;
            }
        }
    }
    pthread_mutex_unlock(&inst->lock);

    for (int i = 0; i < nlocal; i++)
        broadcast_frame(inst, DP1_W_DEL_PLAYER, local_ids[i], (uint32_t)local_is_p[i], NULL, 0, 0);

    pthread_mutex_lock(&inst->lock);
    inst->closing = 1;
    int running = inst->thread_running;
    pthread_t th = inst->thread;
    inst->thread_running = 0;
    inst_wake(inst);
    pthread_mutex_unlock(&inst->lock);

    if (running) pthread_join(th, NULL);

    pthread_mutex_lock(&inst->lock);
    if (inst->listen_fd >= 0) { close(inst->listen_fd); inst->listen_fd = -1; }
    if (inst->udp_fd >= 0) { close(inst->udp_fd); inst->udp_fd = -1; }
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
    inst->closing = 0;
    inst->pending_signal = 0;
    pthread_mutex_unlock(&inst->lock);
}

static dp1_inst_t *inst_create(void) {
    dp1_inst_t *inst = (dp1_inst_t *)calloc(1, sizeof *inst);
    if (!inst) return NULL;
    pthread_mutex_init(&inst->lock, NULL);
    pthread_mutex_init(&inst->tx_lock, NULL);
    inst->listen_fd = -1;
    inst->udp_fd = -1;
    inst->wake_pipe[0] = -1;
    inst->wake_pipe[1] = -1;
    if (pipe(inst->wake_pipe) == 0) {
        set_nonblock(inst->wake_pipe[0], 1);
        set_nonblock(inst->wake_pipe[1], 1);
    }
    conn_init(&inst->up);
    for (int i = 0; i < DP1_MAX_PEERS; i++) conn_init(&inst->peers[i]);
    inst->new_players_enabled = 1;
    inst->next_local = 1;
    return inst;
}

static void inst_destroy(dp1_inst_t *inst) {
    if (!inst) return;
    inst_close_session(inst);
    if (inst->wake_pipe[0] >= 0) close(inst->wake_pipe[0]);
    if (inst->wake_pipe[1] >= 0) close(inst->wake_pipe[1]);
    pthread_mutex_destroy(&inst->tx_lock);
    pthread_mutex_destroy(&inst->lock);
    free(inst);
}

/* ---- Hostname / address parsing helper ---- */
static int resolve_ipv4(const char *host, uint16_t default_port, struct sockaddr_in *out) {
    if (!host || !*host) return 0;
    char hbuf[256];
    snprintf(hbuf, sizeof hbuf, "%s", host);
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
    snprintf(pstr, sizeof pstr, "%u", (unsigned)port);
    if (getaddrinfo(hbuf, pstr, &hints, &ai) != 0 || !ai) return 0;
    memcpy(out, ai->ai_addr, sizeof *out);
    freeaddrinfo(ai);
    return 1;
}

static void udp_send_probe(int ufd, const dp1_udp_query_t *q, const char *host, uint16_t default_tcp_port) {
    struct sockaddr_in dst;
    if (!resolve_ipv4(host, default_tcp_port, &dst)) return;
    dst.sin_port = htons((uint16_t)(ntohs(dst.sin_port) + 1u));
    ssize_t r = sendto(ufd, q, sizeof *q, 0, (struct sockaddr *)&dst, sizeof dst);
    (void)r;
}

/* ---- Verified 24-slot inner CImpIDirectPlay COM methods (+0x00..+0x5c) ---- */

/* Slot 0 (+0x00): QueryInterface(this, riid, ppvObj) — 3 args */
static void dp1_QueryInterface(void) {
    uint32_t self = A32(0), out = A32(2);
    if (!out) RET(DPERR_INVALIDPARAMS, 3);
    MEM32(out) = self;
    MEM32(self + 4u)++;
    RET(DP_OK, 3);
}

/* Slot 1 (+0x04): AddRef(this) — 1 arg */
static void dp1_AddRef(void) {
    uint32_t self = A32(0);
    RET(++MEM32(self + 4u), 1);
}

/* Slot 2 (+0x08): Release(this) — 1 arg */
static void dp1_Release(void) {
    uint32_t self = A32(0);
    if (!self) RET(0, 1);
    uint32_t n = --MEM32(self + 4u);
    if (n == 0) {
        uint32_t slot = DP1_SLOT(self);
        dp1_inst_t *inst = slot < DP1_MAX_INSTANCES ? g_inst[slot] : NULL;
        if (slot < DP1_MAX_INSTANCES) g_inst[slot] = NULL;
        if (inst) inst_destroy(inst);
        hle_com_free(self);
    }
    RET(n, 1);
}

/* Slot 3 (+0x0c): AddPlayerToGroup(this, idGroup, idPlayer) — 3 args */
static void dp1_AddPlayerToGroup(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t idGroup = A32(1), idPlayer = A32(2);
    if (!inst) RET(DPERR_INVALIDPARAMS, 3);
    pthread_mutex_lock(&inst->lock);
    if (inst->role == 0) { pthread_mutex_unlock(&inst->lock); RET(DPERR_NOCONNECTION, 3); }
    dp1_player_t *g = find_player(inst, idGroup);
    dp1_player_t *p = find_player(inst, idPlayer);
    uint32_t hr = DP_OK;
    if (!g || g->is_player) hr = DPERR_INVALIDGROUP;
    else if (!p || !p->is_player) hr = DPERR_INVALIDPLAYER;
    else group_member_locked(inst, idGroup, idPlayer, 1, 0);
    pthread_mutex_unlock(&inst->lock);
    if (hr == DP_OK) broadcast_frame(inst, DP1_W_GROUP_ADD, idPlayer, idGroup, NULL, 0, 0);
    RET(hr, 3);
}

/* Slot 4 (+0x10): Close(this, dwFlags) — 2 args (verified: HELLBEND 0x4aa6db, DPWSOCK 0x10002710) */
static void dp1_Close(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    if (!inst) RET(DPERR_INVALIDPARAMS, 2);
    DPLOG("Close\n");
    inst_close_session(inst);
    RET(DP_OK, 2);
}

/* Slot 5 (+0x14): CreatePlayer/CreateGroup(this, lpid, lpFriendly, lpFormal, lphEvent, bPlayer) — 6 args */
static void dp1_CreatePlayer(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t lpid = A32(1);
    const char *friendly = ASTR(2);
    const char *formal = ASTR(3);
    uint32_t lphEvent = A32(4);
    uint32_t bPlayer = A32(5);
    if (!inst || !lpid) RET(DPERR_INVALIDPARAMS, 6);

    uint32_t ev_handle = 0;
    if (bPlayer && lphEvent) {
        ev_handle = MEM32(lphEvent);
        if (!ev_handle) {
            uint32_t ce_va = hle_resolve("CreateEventA");
            if (ce_va) {
                uint32_t ca[4] = { 0, 1, 0, 0 }; /* manual-reset event, initially non-signaled */
                ev_handle = hle_call_guest(ce_va, 4, ca);
                MEM32(lphEvent) = ev_handle;
            }
        }
    }

    dp1_wire_player_t wp;
    memset(&wp, 0, sizeof wp);
    pthread_mutex_lock(&inst->lock);
    if (inst->role == 0) {
        pthread_mutex_unlock(&inst->lock);
        RET(DPERR_NOCONNECTION, 6);
    }
    if (bPlayer && !inst->new_players_enabled) {
        pthread_mutex_unlock(&inst->lock);
        RET(DPERR_CANTCREATEPLAYER, 6);
    }
    if (bPlayer && inst->sdesc.dwMaxPlayers > 0 &&
        inst->sdesc.dwCurrentPlayers >= inst->sdesc.dwMaxPlayers) {
        pthread_mutex_unlock(&inst->lock);
        RET(DPERR_CANTCREATEPLAYER, 6);
    }
    if (inst->nplayers >= DP1_MAX_PLAYERS) {
        pthread_mutex_unlock(&inst->lock);
        RET(DPERR_CANTCREATEPLAYER, 6);
    }
    wp.dpId = ((uint32_t)inst->node_id << 16) | (inst->next_local++ & 0xFFFFu);
    wp.is_player = bPlayer ? 1u : 0u;
    const char *sname = (friendly && *friendly) ? friendly : (formal ? formal : "");
    const char *lname = (formal && *formal) ? formal : sname;
    copy_z(wp.szShortName, sizeof wp.szShortName, sname);
    copy_z(wp.szLongName, sizeof wp.szLongName, lname);
    add_player_locked(inst, &wp, inst->node_id, 0);
    dp1_player_t *p = find_player(inst, wp.dpId);
    if (p) p->event_handle = ev_handle;
    int has_queued = (inst->msg_head != NULL);
    pthread_mutex_unlock(&inst->lock);

    MEM32(lpid) = wp.dpId;
    if (ev_handle && has_queued) hle_set_event(ev_handle);
    broadcast_frame(inst, DP1_W_ADD_PLAYER, wp.dpId, 0, &wp, (uint32_t)sizeof wp, 0);
    DPLOG("Create%s id=0x%08X \"%s\" (\"%s\")\n", bPlayer ? "Player" : "Group",
          wp.dpId, wp.szShortName, wp.szLongName);
    RET(DP_OK, 6);
}

/* Slot 6 (+0x18): DeletePlayerFromGroup(this, idGroup, idPlayer) — 3 args */
static void dp1_DeletePlayerFromGroup(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t idGroup = A32(1), idPlayer = A32(2);
    if (!inst) RET(DPERR_INVALIDPARAMS, 3);
    pthread_mutex_lock(&inst->lock);
    if (inst->role == 0) { pthread_mutex_unlock(&inst->lock); RET(DPERR_NOCONNECTION, 3); }
    int ok = group_member_locked(inst, idGroup, idPlayer, 0, 0);
    pthread_mutex_unlock(&inst->lock);
    if (!ok) RET(DPERR_INVALIDGROUP, 3);
    broadcast_frame(inst, DP1_W_GROUP_DEL, idPlayer, idGroup, NULL, 0, 0);
    RET(DP_OK, 3);
}

/* Slot 7 (+0x1c): DestroyPlayer/DestroyGroup(this, id, bPlayer) — 3 args */
static void dp1_DestroyPlayer(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t id = A32(1), bPlayer = A32(2);
    if (!inst) RET(DPERR_INVALIDPARAMS, 3);
    int is_local = 0, removed = 0;
    pthread_mutex_lock(&inst->lock);
    dp1_player_t *p = find_player(inst, id);
    if (p) {
        is_local = (node_of(id) == inst->node_id);
        removed = del_player_locked(inst, id, 0);
    }
    pthread_mutex_unlock(&inst->lock);
    if (!removed) RET(DPERR_INVALIDPLAYER, 3);
    if (is_local) broadcast_frame(inst, DP1_W_DEL_PLAYER, id, bPlayer ? 1u : 0u, NULL, 0, 0);
    DPLOG("Destroy%s id=0x%08X (local=%d)\n", bPlayer ? "Player" : "Group", id, is_local);
    RET(DP_OK, 3);
}

/* Slot 8 (+0x20): EnableNewPlayers(this, bEnable) — 2 args */
static void dp1_EnableNewPlayers(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t bEnable = A32(1);
    if (!inst) RET(DPERR_INVALIDPARAMS, 2);
    pthread_mutex_lock(&inst->lock);
    inst->new_players_enabled = bEnable != 0;
    pthread_mutex_unlock(&inst->lock);
    RET(DP_OK, 2);
}

static uint32_t enum_players_common(dp1_inst_t *inst, uint32_t group_id, uint32_t cb_va,
                                    uint32_t ctx, uint32_t flags) {
    if (!inst || !cb_va) return DPERR_INVALIDPARAMS;
    int want_groups = (flags & DPENUMPLAYERS_GROUP) != 0;
    dp1_player_t list[DP1_MAX_PLAYERS];
    int n = 0;
    int my_node;

    pthread_mutex_lock(&inst->lock);
    my_node = inst->node_id;
    dp1_player_t *grp = group_id ? find_player(inst, group_id) : NULL;
    for (int i = 0; i < inst->nplayers; i++) {
        dp1_player_t *p = &inst->players[i];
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
    pthread_mutex_unlock(&inst->lock);

    for (int i = 0; i < n; i++) {
        uint32_t mark = hle_scratch_mark();
        uint32_t s_va = hle_scratch_copy(list[i].short_name, (uint32_t)strlen(list[i].short_name) + 1u);
        uint32_t l_va = hle_scratch_copy(list[i].long_name, (uint32_t)strlen(list[i].long_name) + 1u);
        uint32_t pflags = (node_of(list[i].id) == my_node ? DPENUMPLAYERS_LOCAL : DPENUMPLAYERS_REMOTE) |
                          (list[i].is_player ? 0u : DPENUMPLAYERS_GROUP);
        uint32_t a[5] = { list[i].id, s_va, l_va, pflags, ctx };
        uint32_t cont = hle_call_guest(cb_va, 5, a);
        hle_scratch_release(mark);
        if (!cont) break;
    }
    return DP_OK;
}

/* Slot 9 (+0x24): EnumGroupPlayers(this, idGroup, lpEnumCb, lpCtx, dwFlags) — 5 args */
static void dp1_EnumGroupPlayers(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    RET(enum_players_common(inst, A32(1), A32(2), A32(3), A32(4)), 5);
}

/* Slot 10 (+0x28): EnumPlayers(this, dwSessionId, lpEnumCb, lpCtx, dwFlags) — 5 args */
static void dp1_EnumPlayers(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    RET(enum_players_common(inst, 0, A32(2), A32(3), A32(4)), 5);
}

/* Slot 11 (+0x2c): EnumSessions(this, lpSDesc, dwTimeout, lpEnumCb, lpCtx, dwFlags) — 6 args */
static void dp1_EnumSessions(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t sd_va = A32(1);
    uint32_t timeout = A32(2);
    uint32_t cb_va = A32(3);
    uint32_t ctx = A32(4);
    uint32_t flags = A32(5);
    if (!inst || !sd_va || !cb_va) RET(DPERR_INVALIDPARAMS, 6);

    dp1_sdesc_t want;
    memcpy(&want, hle_ptr(sd_va), sizeof want);
    if (want.dwSize != DP1_SESSIONDESC_SIZE) RET(DPERR_INVALIDPARAMS, 6);

    uint16_t tcp_port = dp1_get_port();
    uint16_t udp_port = (uint16_t)(tcp_port + 1u);
    char cfg_hosts[256];
    dp1_get_host(cfg_hosts, sizeof cfg_hosts);

    /* Short snappy discovery window so UI stays responsive */
    uint32_t wait_ms = timeout ? timeout : 250u;
    if (wait_ms > 300u) wait_ms = 300u;
    if (wait_ms < 50u) wait_ms = 50u;

    dp1_found_t discovered[DP1_MAX_FOUND];
    int ndisc = 0;

    hle_block_begin();
    int ufd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ufd >= 0) {
        int yes = 1;
        setsockopt(ufd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
        set_nonblock(ufd, 1);

        dp1_udp_query_t q;
        memset(&q, 0, sizeof q);
        memcpy(q.magic, "DP1Q", 4);
        q.version = 1;
        memcpy(q.guid, want.guidSession, 16);

        udp_send_probe(ufd, &q, "255.255.255.255", tcp_port);
        udp_send_probe(ufd, &q, "127.0.0.1", tcp_port);
        if (cfg_hosts[0]) {
            char tmp[256];
            snprintf(tmp, sizeof tmp, "%s", cfg_hosts);
            char *save = NULL;
            for (char *tok = strtok_r(tmp, ",; ", &save); tok; tok = strtok_r(NULL, ",; ", &save))
                udp_send_probe(ufd, &q, tok, tcp_port);
        }

        uint32_t start = hle_ticks_ms();
        uint32_t deadline = start + wait_ms;
        for (;;) {
            uint32_t now = hle_ticks_ms();
            if ((int32_t)(deadline - now) <= 0) break;
            int left = (int)(deadline - now);
            struct pollfd pfd;
            pfd.fd = ufd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, left);
            if (pr <= 0) {
                if (pr < 0 && errno == EINTR) continue;
                break;
            }
            for (;;) {
                dp1_udp_reply_t rep;
                struct sockaddr_in from;
                socklen_t fl = sizeof from;
                ssize_t r = recvfrom(ufd, &rep, sizeof rep, 0, (struct sockaddr *)&from, &fl);
                if (r < 0) break;
                if (r != (ssize_t)sizeof rep || memcmp(rep.magic, "DP1A", 4) != 0 || rep.version != 1)
                    continue;
                if (rep.sdesc.dwSize != DP1_SESSIONDESC_SIZE) continue;
                sanitize_sdesc(&rep.sdesc);
                memset(rep.sdesc.szPassword, 0, sizeof rep.sdesc.szPassword);
                if ((flags & DPENUMSESSIONS_AVAILABLE) && !(flags & DPENUMSESSIONS_ALL)) {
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
                    /* Keep loopback address if already seen from 127.0.0.1 */
                    int keep_addr = is_existing &&
                                    discovered[idx].addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
                    discovered[idx].sdesc = rep.sdesc;
                    if (!keep_addr) discovered[idx].addr = from;
                    discovered[idx].seen_ms = hle_ticks_ms();
                    /* Once we have at least one reply, cap extra wait to 50 ms */
                    uint32_t fast_end = hle_ticks_ms() + 50u;
                    if ((int32_t)(deadline - fast_end) > 0) deadline = fast_end;
                }
            }
        }
        close(ufd);
    }
    hle_block_end();

    pthread_mutex_lock(&inst->lock);
    inst->nfound = ndisc;
    for (int i = 0; i < ndisc; i++) inst->found[i] = discovered[i];
    pthread_mutex_unlock(&inst->lock);

    DPLOG("EnumSessions found %d session(s) on udp %u\n", ndisc, (unsigned)udp_port);

    /* DirectPlay 1.0 LPDPENUMSESSIONSCALLBACK order (verified at HELLBEND 0x49b910 & DPWSOCK 0x10003029):
     * BOOL __stdcall cb(LPDPSESSIONDESC lpSDesc, LPVOID lpContext, LPDWORD lpdwTimeOut, DWORD dwFlags) */
    uint32_t mark = hle_scratch_mark();
    uint32_t to_va = hle_scratch(4);
    uint32_t sd_out_va = hle_scratch(DP1_SESSIONDESC_SIZE);
    MEM32(to_va) = timeout;

    int stopped = 0;
    for (int i = 0; i < ndisc; i++) {
        memcpy(hle_ptr(sd_out_va), &discovered[i].sdesc, DP1_SESSIONDESC_SIZE);
        uint32_t a[4] = { sd_out_va, ctx, to_va, 0 };
        if (!hle_call_guest(cb_va, 4, a)) { stopped = 1; break; }
    }
    if (!stopped) {
        uint32_t a[4] = { 0, ctx, to_va, DPESC_TIMEDOUT };
        hle_call_guest(cb_va, 4, a);
    }
    hle_scratch_release(mark);
    RET(DP_OK, 6);
}

static uint32_t fill_caps(dp1_inst_t *inst, uint32_t caps_va) {
    if (!inst || !caps_va) return DPERR_INVALIDPARAMS;
    uint32_t sz = MEM32(caps_va);
    if (sz < DP1_CAPS_SIZE) return DPERR_INVALIDPARAMS;
    memset(hle_ptr(caps_va), 0, sz);
    dp1_caps_t c;
    memset(&c, 0, sizeof c);
    c.dwSize = sz;
    pthread_mutex_lock(&inst->lock);
    c.dwFlags = (inst->role == 1 ? DPCAPS_ISHOST : 0u) | DPCAPS_GUARANTEEDSUPPORTED;
    pthread_mutex_unlock(&inst->lock);
    c.dwMaxBufferSize = 65000u;
    c.dwMaxQueueSize = 64u;
    c.dwMaxPlayers = DP1_MAX_PLAYERS;
    c.dwHundredBaud = 100000u;
    c.dwLatency = 10u;
    memcpy(hle_ptr(caps_va), &c, sizeof c);
    return DP_OK;
}

/* Slot 12 (+0x30): GetCaps(this, lpDPCaps) — 2 args */
static void dp1_GetCaps(void) {
    RET(fill_caps(inst_of(A32(0)), A32(1)), 2);
}

/* Slot 13 (+0x34): GetMessageCount(this, idPlayer, lpdwCount) — 3 args */
static void dp1_GetMessageCount(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t idPlayer = A32(1), out = A32(2);
    if (!inst || !out) RET(DPERR_INVALIDPARAMS, 3);
    flush_guest_events(inst);
    uint32_t count = 0;
    pthread_mutex_lock(&inst->lock);
    for (dp1_msg_t *m = inst->msg_head; m; m = m->next) {
        if (!idPlayer || m->to == idPlayer || m->to == 0) count++;
    }
    pthread_mutex_unlock(&inst->lock);
    MEM32(out) = count;
    RET(DP_OK, 3);
}

/* Slot 14 (+0x38): GetPlayerCaps(this, idPlayer, lpDPCaps) — 3 args */
static void dp1_GetPlayerCaps(void) {
    RET(fill_caps(inst_of(A32(0)), A32(2)), 3);
}

/* Slot 15 (+0x3c): GetPlayerName(this, idPlayer, lpFriendly, lpdwFriendlyLen, lpFormal, lpdwFormalLen) — 6 args */
static void dp1_GetPlayerName(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t idPlayer = A32(1);
    char *fbuf = ASTR(2);
    uint32_t flen_va = A32(3);
    char *lbuf = ASTR(4);
    uint32_t llen_va = A32(5);
    if (!inst) RET(DPERR_INVALIDPARAMS, 6);

    char sname[DP1_SHORTNAMELEN], lname[DP1_LONGNAMELEN];
    int found = 0;
    pthread_mutex_lock(&inst->lock);
    dp1_player_t *p = find_player(inst, idPlayer);
    if (p) {
        copy_z(sname, sizeof sname, p->short_name);
        copy_z(lname, sizeof lname, p->long_name);
        found = 1;
    }
    pthread_mutex_unlock(&inst->lock);
    if (!found) RET(DPERR_INVALIDPLAYER, 6);

    uint32_t fneed = (uint32_t)strlen(sname) + 1u;
    uint32_t lneed = (uint32_t)strlen(lname) + 1u;
    uint32_t hr = DP_OK;
    if (flen_va) {
        uint32_t cap = MEM32(flen_va);
        if (!fbuf || cap < fneed) hr = DPERR_BUFFERTOOSMALL;
        else memcpy(fbuf, sname, fneed);
        MEM32(flen_va) = fneed;
    }
    if (llen_va) {
        uint32_t cap = MEM32(llen_va);
        if (!lbuf || cap < lneed) hr = DPERR_BUFFERTOOSMALL;
        else memcpy(lbuf, lname, lneed);
        MEM32(llen_va) = lneed;
    }
    RET(hr, 6);
}

/* Slot 16 (+0x40): Initialize(this, lpGuid) — 2 args */
static void dp1_Initialize(void) {
    RET(DPERR_ALREADYINITIALIZED, 2);
}

static void parse_bind_ipv4(const char *addr, struct in_addr *out) {
    if (!addr || !*addr) { out->s_addr = htonl(INADDR_LOOPBACK); return; }
    if (strcmp(addr, "0.0.0.0") == 0 || strcmp(addr, "*") == 0) {
        out->s_addr = htonl(INADDR_ANY);
        return;
    }
    if (inet_pton(AF_INET, addr, out) == 1) return;
    struct sockaddr_in tmp;
    if (resolve_ipv4(addr, 1, &tmp)) {
        *out = tmp.sin_addr;
        return;
    }
    out->s_addr = htonl(INADDR_LOOPBACK);
}

static uint32_t open_create(dp1_inst_t *inst, dp1_sdesc_t *sd) {
    uint16_t port = dp1_get_port();
    char bind_str[128];
    dp1_get_bind(bind_str, sizeof bind_str);
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls < 0) return DPERR_NOCONNECTION;
    int yes = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    parse_bind_ipv4(bind_str, &a.sin_addr);
    a.sin_port = htons(port);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 8) != 0) {
        DPLOG("host bind/listen failed on %s:%u: %s\n", bind_str, (unsigned)port, strerror(errno));
        close(ls);
        return DPERR_NOCONNECTION;
    }
    set_nonblock(ls, 1);

    int ufd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ufd >= 0) {
        setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        setsockopt(ufd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof yes);
        struct sockaddr_in ua = a;
        ua.sin_port = htons((uint16_t)(port + 1u));
        if (bind(ufd, (struct sockaddr *)&ua, sizeof ua) != 0) {
            DPLOG("host udp responder bind failed on %s:%u: %s\n", bind_str, (unsigned)(port + 1u), strerror(errno));
            close(ufd);
            ufd = -1;
        } else {
            set_nonblock(ufd, 1);
        }
    }

    pthread_mutex_lock(&inst->lock);
    inst->sdesc = *sd;
    sanitize_sdesc(&inst->sdesc);
    inst->sdesc.dwSize = DP1_SESSIONDESC_SIZE;
    inst->sdesc.dwCurrentPlayers = 0;
    if (!inst->sdesc.dwSession) {
        uint32_t seq = ++g_session_seq;
        inst->sdesc.dwSession = (hle_ticks_ms() ^ ((uint32_t)getpid() << 16) ^ (seq * 0x9E3779B1u)) | 1u;
    }
    if (inst->sdesc.dwMaxPlayers == 0 || inst->sdesc.dwMaxPlayers > DP1_MAX_PLAYERS)
        inst->sdesc.dwMaxPlayers = DP1_MAX_PLAYERS;
    inst->listen_fd = ls;
    inst->udp_fd = ufd;
    inst->bound_port = port;
    inst->role = 1;
    inst->node_id = 1;
    inst->next_local = 1;
    inst->new_players_enabled = 1;
    inst->closing = 0;
    *sd = inst->sdesc;
    if (pthread_create(&inst->thread, NULL, dp1_io_thread, inst) == 0)
        inst->thread_running = 1;
    pthread_mutex_unlock(&inst->lock);

    DPLOG("Open(CREATE) \"%.*s\" session=0x%08X tcp=%u udp=%u\n",
          (int)DP1_SESSIONNAMELEN, sd->szSessionName, sd->dwSession, (unsigned)port, (unsigned)(port + 1u));
    return DP_OK;
}

static uint32_t open_join(dp1_inst_t *inst, dp1_sdesc_t *sd) {
    struct sockaddr_in target;
    int have_target = 0;
    uint16_t def_port = dp1_get_port();

    /* 1. Direct IP/hostname connect via DPSOCKET flag 0x4 */
    if ((sd->dwFlags & DPOPEN_DIRECTCONNECT) && sd->szSessionName[0]) {
        char host_in[DP1_SESSIONNAMELEN + 1];
        memcpy(host_in, sd->szSessionName, DP1_SESSIONNAMELEN);
        host_in[DP1_SESSIONNAMELEN] = 0;
        if (resolve_ipv4(host_in, def_port, &target)) have_target = 1;
    }

    /* 2. Look up discovered session by dwSession */
    if (!have_target) {
        pthread_mutex_lock(&inst->lock);
        for (int i = 0; i < inst->nfound; i++) {
            if (sd->dwSession == 0 || inst->found[i].sdesc.dwSession == sd->dwSession) {
                target = inst->found[i].addr;
                have_target = 1;
                break;
            }
        }
        pthread_mutex_unlock(&inst->lock);
    }

    /* 3. Fallback to configured host / HB_MP_HOST / 127.0.0.1 */
    if (!have_target) {
        char cfg[256];
        dp1_get_host(cfg, sizeof cfg);
        const char *h = cfg[0] ? cfg : "127.0.0.1";
        char first[256];
        snprintf(first, sizeof first, "%s", h);
        char *sep = strpbrk(first, ",; ");
        if (sep) *sep = 0;
        if (resolve_ipv4(first, def_port, &target)) have_target = 1;
    }
    if (!have_target) return DPERR_NOSESSIONS;

    uint32_t hr = DPERR_NOSESSIONS;
    int s = -1;
    dp1_wire_hdr_t wh;
    uint8_t *wbody = NULL;

    hle_block_begin();
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s >= 0) {
        set_nonblock(s, 1);
        set_nodelay(s);
        int cr = connect(s, (struct sockaddr *)&target, sizeof target);
        int conn_ok = (cr == 0);
        if (!conn_ok && errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = s;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, 3000) > 0) {
                int so_err = 0;
                socklen_t sl = sizeof so_err;
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err == 0)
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
            if (send_frame(inst, s, DP1_W_HELLO, want_sess, 0, hello, (uint32_t)sizeof hello) &&
                recv_exact_blocking(s, &wh, sizeof wh, 3000)) {
                if (wh.type == DP1_W_REJECT) {
                    hr = wh.from_id ? wh.from_id : DPERR_NOSESSIONS;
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
            close(s);
            s = -1;
        }
    }
    hle_block_end();

    if (hr != DP_OK) return hr;

    pthread_mutex_lock(&inst->lock);
    inst->role = 2;
    inst->node_id = (int)wh.from_id;
    inst->next_local = 1;
    inst->new_players_enabled = 1;
    inst->closing = 0;
    conn_init(&inst->up);
    inst->up.fd = s;
    inst->up.node_id = 1;

    uint32_t off = 0;
    memcpy(&inst->sdesc, wbody + off, sizeof(dp1_sdesc_t));
    off += (uint32_t)sizeof(dp1_sdesc_t);
    sanitize_sdesc(&inst->sdesc);
    inst->sdesc.dwSize = DP1_SESSIONDESC_SIZE;
    inst->sdesc.dwCurrentPlayers = 0;

    uint32_t npl = wh.to_id;
    for (uint32_t i = 0; i < npl && off + sizeof(dp1_wire_player_t) <= wh.payload_len; i++) {
        dp1_wire_player_t wp;
        memcpy(&wp, wbody + off, sizeof wp);
        off += (uint32_t)sizeof wp;
        sanitize_wire_player(&wp);
        /* Queue DPSYS_ADDPLAYER for pre-existing players so joiner receives them */
        add_player_locked(inst, &wp, node_of(wp.dpId), 1);
    }
    if (off + 4u <= wh.payload_len) {
        uint32_t nlinks = 0;
        memcpy(&nlinks, wbody + off, 4);
        off += 4;
        for (uint32_t i = 0; i < nlinks && off + 8u <= wh.payload_len; i++) {
            uint32_t pair[2];
            memcpy(pair, wbody + off, 8);
            off += 8;
            group_member_locked(inst, pair[0], pair[1], 1, 0);
        }
    }
    *sd = inst->sdesc;
    if (pthread_create(&inst->thread, NULL, dp1_io_thread, inst) == 0)
        inst->thread_running = 1;
    pthread_mutex_unlock(&inst->lock);

    free(wbody);
    DPLOG("Open(JOIN) \"%.*s\" node=%d players=%u\n",
          (int)DP1_SESSIONNAMELEN, sd->szSessionName, inst->node_id, sd->dwCurrentPlayers);
    return DP_OK;
}

/* Slot 17 (+0x44): Open(this, lpSDesc, dwReserved0) — 3 args (verified: HELLBEND 0x4aa467, DPWSOCK 0x10001c80) */
static void dp1_Open(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t sd_va = A32(1);
    if (!inst || !sd_va) RET(DPERR_INVALIDPARAMS, 3);

    dp1_sdesc_t sd;
    memcpy(&sd, hle_ptr(sd_va), sizeof sd);
    if (sd.dwSize != DP1_SESSIONDESC_SIZE) RET(DPERR_INVALIDPARAMS, 3);
    sanitize_sdesc(&sd);

    pthread_mutex_lock(&inst->lock);
    int already = inst->role != 0;
    pthread_mutex_unlock(&inst->lock);
    if (already) RET(DPERR_ALREADYINITIALIZED, 3);

    uint32_t hr;
    if (sd.dwFlags & DPOPEN_CREATESESSION)
        hr = open_create(inst, &sd);
    else if (sd.dwFlags & (DPOPEN_OPENSESSION | DPOPEN_DIRECTCONNECT))
        hr = open_join(inst, &sd);
    else
        hr = DPERR_INVALIDPARAMS;

    if (hr == DP_OK) memcpy(hle_ptr(sd_va), &sd, sizeof sd);
    RET(hr, 3);
}

/* Slot 18 (+0x48): Receive(this, lpidFrom, lpidTo, dwFlags, lpData, lpdwSize) — 6 args */
static void dp1_Receive(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t from_va = A32(1);
    uint32_t to_va = A32(2);
    uint32_t flags = A32(3);
    uint32_t data_va = A32(4);
    uint32_t size_va = A32(5);
    if (!inst || !size_va) RET(DPERR_INVALIDPARAMS, 6);
    if (flags == 0) flags = DPRECEIVE_ALL;

    flush_guest_events(inst);

    uint32_t want_from = from_va ? MEM32(from_va) : 0;
    uint32_t want_to = to_va ? MEM32(to_va) : 0;
    uint32_t buf_cap = MEM32(size_va);

    pthread_mutex_lock(&inst->lock);
    dp1_msg_t *prev = NULL, *m = inst->msg_head;
    while (m) {
        int match = 1;
        if ((flags & DPRECEIVE_TOPLAYER) && to_va) {
            if (m->to != want_to && m->to != 0) match = 0;
        }
        if (match && (flags & DPRECEIVE_FROMPLAYER) && from_va) {
            if (m->from != want_from) match = 0;
        }
        if (match) break;
        prev = m;
        m = m->next;
    }

    uint32_t hr = DPERR_NOMESSAGES;
    if (m) {
        if (!data_va || buf_cap < m->size) {
            MEM32(size_va) = m->size;
            hr = DPERR_BUFFERTOOSMALL;
        } else {
            if (m->size) memcpy(hle_ptr(data_va), m->data, m->size);
            MEM32(size_va) = m->size;
            if (from_va) MEM32(from_va) = m->from;
            if (to_va) MEM32(to_va) = m->to ? m->to : want_to;
            if (!(flags & DPRECEIVE_PEEK)) {
                if (prev) prev->next = m->next;
                else inst->msg_head = m->next;
                if (inst->msg_tail == m) inst->msg_tail = prev;
                free(m);
            }
            hr = DP_OK;
        }
    }
    pthread_mutex_unlock(&inst->lock);
    RET(hr, 6);
}

/* Slot 19 (+0x4c): SaveSession(this, lpBuf, lpdwSize) — 3 args */
static void dp1_SaveSession(void) { RET(DPERR_UNSUPPORTED, 3); }

/* Slot 20 (+0x50): AddPreviousPlayer(this, a, b, c) — 4 args */
static void dp1_Slot20(void) { RET(DPERR_UNSUPPORTED, 4); }

/* Slot 21 (+0x54): AddPreviousSession(this, a, b, c) — 4 args */
static void dp1_Slot21(void) { RET(DPERR_UNSUPPORTED, 4); }

/* Slot 22 (+0x58): Send(this, idFrom, idTo, dwFlags, lpData, dwSize) — 6 args */
static void dp1_Send(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t idFrom = A32(1);
    uint32_t idTo = A32(2);
    uint32_t data_va = A32(4);
    uint32_t size = A32(5);
    if (!inst || (!data_va && size) || size > DP1_WIRE_MAX) RET(DPERR_INVALIDPARAMS, 6);

    uint8_t *copy = NULL;
    if (size) {
        copy = (uint8_t *)malloc(size);
        if (!copy) RET(DPERR_GENERIC, 6);
        memcpy(copy, hle_ptr(data_va), size);
    }

    int send_remote = 0;
    pthread_mutex_lock(&inst->lock);
    if (inst->role == 0) {
        pthread_mutex_unlock(&inst->lock);
        free(copy);
        RET(DPERR_NOCONNECTION, 6);
    }
    deliver_local_locked(inst, idFrom, idTo, copy, size);
    dp1_player_t *target = idTo ? find_player(inst, idTo) : NULL;
    if (idTo == 0 || node_of(idTo) != inst->node_id || (target && !target->is_player))
        send_remote = 1;
    pthread_mutex_unlock(&inst->lock);

    flush_guest_events(inst);
    if (send_remote) broadcast_frame(inst, DP1_W_DATA, idFrom, idTo, copy, size, 0);
    free(copy);
    RET(DP_OK, 6);
}

/* Slot 23 (+0x5c): SetPlayerName(this, idPlayer, lpFriendly, lpFormal, bPlayer) — 5 args */
static void dp1_SetPlayerName(void) {
    dp1_inst_t *inst = inst_of(A32(0));
    uint32_t idPlayer = A32(1);
    const char *friendly = ASTR(2);
    const char *formal = ASTR(3);
    if (!inst) RET(DPERR_INVALIDPARAMS, 5);

    uint8_t wire[DP1_SHORTNAMELEN + DP1_LONGNAMELEN];
    memset(wire, 0, sizeof wire);
    int found = 0;
    pthread_mutex_lock(&inst->lock);
    dp1_player_t *p = find_player(inst, idPlayer);
    if (p) {
        const char *sn = (friendly && *friendly) ? friendly : (formal ? formal : "");
        const char *ln = (formal && *formal) ? formal : sn;
        copy_z(p->short_name, sizeof p->short_name, sn);
        copy_z(p->long_name, sizeof p->long_name, ln);
        memcpy(wire, p->short_name, DP1_SHORTNAMELEN);
        memcpy(wire + DP1_SHORTNAMELEN, p->long_name, DP1_LONGNAMELEN);
        found = 1;
    }
    pthread_mutex_unlock(&inst->lock);
    if (!found) RET(DPERR_INVALIDPLAYER, 5);
    broadcast_frame(inst, DP1_W_SET_NAME, idPlayer, 0, wire, (uint32_t)sizeof wire, 0);
    RET(DP_OK, 5);
}

static void dp1_init_vtable(void) {
    if (g_vt_dp1) return;
    static const win32hle_shim vt[] = {
        { "CImpIDirectPlay::QueryInterface",        dp1_QueryInterface },        /*  0 (+0x00) */
        { "CImpIDirectPlay::AddRef",                dp1_AddRef },                /*  1 (+0x04) */
        { "CImpIDirectPlay::Release",               dp1_Release },               /*  2 (+0x08) */
        { "CImpIDirectPlay::AddPlayerToGroup",      dp1_AddPlayerToGroup },      /*  3 (+0x0c) */
        { "CImpIDirectPlay::Close",                 dp1_Close },                 /*  4 (+0x10) */
        { "CImpIDirectPlay::CreatePlayer",          dp1_CreatePlayer },          /*  5 (+0x14) */
        { "CImpIDirectPlay::DeletePlayerFromGroup", dp1_DeletePlayerFromGroup }, /*  6 (+0x18) */
        { "CImpIDirectPlay::DestroyPlayer",         dp1_DestroyPlayer },         /*  7 (+0x1c) */
        { "CImpIDirectPlay::EnableNewPlayers",      dp1_EnableNewPlayers },      /*  8 (+0x20) */
        { "CImpIDirectPlay::EnumGroupPlayers",      dp1_EnumGroupPlayers },      /*  9 (+0x24) */
        { "CImpIDirectPlay::EnumPlayers",           dp1_EnumPlayers },           /* 10 (+0x28) */
        { "CImpIDirectPlay::EnumSessions",          dp1_EnumSessions },          /* 11 (+0x2c) */
        { "CImpIDirectPlay::GetCaps",               dp1_GetCaps },               /* 12 (+0x30) */
        { "CImpIDirectPlay::GetMessageCount",       dp1_GetMessageCount },       /* 13 (+0x34) */
        { "CImpIDirectPlay::GetPlayerCaps",         dp1_GetPlayerCaps },         /* 14 (+0x38) */
        { "CImpIDirectPlay::GetPlayerName",         dp1_GetPlayerName },         /* 15 (+0x3c) */
        { "CImpIDirectPlay::Initialize",            dp1_Initialize },            /* 16 (+0x40) */
        { "CImpIDirectPlay::Open",                  dp1_Open },                  /* 17 (+0x44) */
        { "CImpIDirectPlay::Receive",               dp1_Receive },               /* 18 (+0x48) */
        { "CImpIDirectPlay::SaveSession",           dp1_SaveSession },           /* 19 (+0x4c) */
        { "CImpIDirectPlay::Slot20",                dp1_Slot20 },                /* 20 (+0x50) */
        { "CImpIDirectPlay::Slot21",                dp1_Slot21 },                /* 21 (+0x54) */
        { "CImpIDirectPlay::Send",                  dp1_Send },                  /* 22 (+0x58) */
        { "CImpIDirectPlay::SetPlayerName",         dp1_SetPlayerName },         /* 23 (+0x5c) */
        { 0, 0 }
    };
    g_vt_dp1 = hle_com_vtable(vt);
}

/* CreateNewDirectPlay(LPGUID) is __cdecl: caller pops its 1 arg -> RET(obj, 0). */
static void dp1_CreateNewDirectPlay(void) {
    dp1_init_vtable();
    int slot = -1;
    for (int i = 0; i < DP1_MAX_INSTANCES; i++) {
        if (!g_inst[i]) { slot = i; break; }
    }
    if (slot < 0) RET(0, 0);
    dp1_inst_t *inst = inst_create();
    if (!inst) RET(0, 0);
    uint32_t obj = hle_com_new(g_vt_dp1, 12);
    if (!obj) {
        inst_destroy(inst);
        RET(0, 0);
    }
    g_inst[slot] = inst;
    DP1_SLOT(obj) = (uint32_t)slot;
    DPLOG("CreateNewDirectPlay -> obj=0x%08X slot=%d\n", obj, slot);
    RET(obj, 0);
}

const win32hle_shim win32hle_dplay1[] = {
    { "CreateNewDirectPlay", dp1_CreateNewDirectPlay },
    { 0, 0 }
};

void hle_dplay1_register(void) {
    static int done = 0;
    if (done) return;
    done = 1;
    hle_module_register_synth("dpwsock");
    hle_module_register_synth("dpsocket");
    win32hle_register(win32hle_dplay1);
}
