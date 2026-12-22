/*
 * win/socket.c - the bodies of win/sys/socket.h: BSD sockets on Winsock 2.
 * Winsock starts with the first socket or name looked up, so a game that
 * never plays over the network never loads it into use.
 */
#ifdef _WIN32
#define HLE_BSD_BODIES
#include <pthread.h>
#include <sys/socket.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

static int g_started;
static void start_once(void) {
    WSADATA wsa;
    g_started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}
static int started(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_once);
    if (!g_started) errno = ENETDOWN;
    return g_started;
}

static int fail(void) {
    static const struct { int ws, e; } map[] = {
        { WSAEWOULDBLOCK, EAGAIN }, { WSAEINTR, EINTR }, { WSAEINPROGRESS, EINPROGRESS }, { WSAEACCES, EACCES },
        { WSAEADDRINUSE, EADDRINUSE }, { WSAEADDRNOTAVAIL, EADDRNOTAVAIL }, { WSAEAFNOSUPPORT, EAFNOSUPPORT },
        { WSAEALREADY, EALREADY }, { WSAECONNABORTED, ECONNABORTED }, { WSAECONNREFUSED, ECONNREFUSED },
        { WSAECONNRESET, ECONNRESET }, { WSAEHOSTUNREACH, EHOSTUNREACH }, { WSAEINVAL, EINVAL }, { WSAEISCONN, EISCONN },
        { WSAEMFILE, EMFILE }, { WSAEMSGSIZE, EMSGSIZE }, { WSAENETDOWN, ENETDOWN }, { WSAENETUNREACH, ENETUNREACH },
        { WSAENOBUFS, ENOBUFS }, { WSAENOTCONN, ENOTCONN }, { WSAENOTSOCK, ENOTSOCK }, { WSAETIMEDOUT, ETIMEDOUT },
    };
    int ws = WSAGetLastError();
    errno = EIO;
    for (size_t i = 0; i < sizeof map / sizeof *map; i++) if (map[i].ws == ws) errno = map[i].e;
    return -1;
}
static int result(int r) { return r == SOCKET_ERROR ? fail() : r; }
static SOCKET S(int fd) { return fd < 0 ? INVALID_SOCKET : (SOCKET)fd; }

int hle_bsd_socket(int af, int type, int proto) {
    if (!started()) return -1;
    SOCKET s = socket(af, type, proto);
    if (s == INVALID_SOCKET) return fail();
    /* Without this a datagram sent to a closed port makes the next receive fail. */
    BOOL off = FALSE;
    DWORD got;
    if (type == SOCK_DGRAM) WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
    return (int)s;
}
int hle_bsd_accept(int fd, struct sockaddr *addr, socklen_t *len) {
    SOCKET s = accept(S(fd), addr, len);
    return s == INVALID_SOCKET ? fail() : (int)s;
}
int hle_bsd_bind(int fd, const struct sockaddr *addr, socklen_t len) { return result(bind(S(fd), addr, len)); }
int hle_bsd_listen(int fd, int backlog) { return result(listen(S(fd), backlog)); }
int hle_bsd_connect(int fd, const struct sockaddr *addr, socklen_t len) {
    int r = result(connect(S(fd), addr, len));
    if (r < 0 && errno == EAGAIN) errno = EINPROGRESS;      /* POSIX's word for it on connect */
    return r;
}
int hle_bsd_getsockname(int fd, struct sockaddr *addr, socklen_t *len) { return result(getsockname(S(fd), addr, len)); }
int hle_bsd_setsockopt(int fd, int level, int name, const void *value, socklen_t len) {
    /* On Windows this one lets a second program take a port in use, and a
     * port lately closed is free without it. */
    if (level == SOL_SOCKET && name == SO_REUSEADDR) return 0;
    return result(setsockopt(S(fd), level, name, (const char *)value, len));
}
int hle_bsd_getsockopt(int fd, int level, int name, void *value, socklen_t *len) {
    return result(getsockopt(S(fd), level, name, (char *)value, len));
}
ssize_t hle_bsd_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *len) {
    return result(recvfrom(S(fd), (char *)buf, n > INT_MAX ? INT_MAX : (int)n, flags, from, len));
}
ssize_t hle_bsd_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len) {
    int k = n > INT_MAX ? INT_MAX : (int)n;
    return result(to ? sendto(S(fd), (const char *)buf, k, flags, to, len) : send(S(fd), (const char *)buf, k, flags));
}
int hle_bsd_shutdown(int fd, int how) { return result(shutdown(S(fd), how)); }
int hle_bsd_close(int fd) { return result(closesocket(S(fd))); }

int hle_bsd_fcntl(int fd, int cmd, int arg) {
    u_long on = (arg & O_NONBLOCK) != 0;
    return cmd == F_SETFL ? result(ioctlsocket(S(fd), FIONBIO, &on)) : 0;
}
int hle_bsd_poll(struct pollfd *fds, nfds_t n, int ms) { return result(WSAPoll(fds, n, ms)); }

int hle_bsd_pipe(int fd[2]) {
    struct sockaddr_in at[2];
    fd[0] = fd[1] = -1;
    for (int i = 0; i < 2; i++) {
        socklen_t len = sizeof at[i];
        memset(&at[i], 0, sizeof at[i]);
        at[i].sin_family = AF_INET, at[i].sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        fd[i] = hle_bsd_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd[i] < 0 || hle_bsd_bind(fd[i], (struct sockaddr *)&at[i], sizeof at[i]) ||
            hle_bsd_getsockname(fd[i], (struct sockaddr *)&at[i], &len)) goto failed;
    }
    if (!hle_bsd_connect(fd[0], (struct sockaddr *)&at[1], sizeof at[1]) &&
        !hle_bsd_connect(fd[1], (struct sockaddr *)&at[0], sizeof at[0])) return 0;
failed:;
    int e = errno;
    for (int i = 0; i < 2; i++) if (fd[i] >= 0) hle_bsd_close(fd[i]), fd[i] = -1;
    errno = e;
    return -1;
}

int hle_bsd_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
    return started() ? getaddrinfo(node, service, hints, res) : WSANOTINITIALISED;
}
#endif
