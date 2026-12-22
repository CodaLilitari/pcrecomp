/*
 * win/sys/socket.h - BSD sockets on Winsock 2, for win32hle on Windows
 * (dplay1_sp.c). The other socket headers in win/ lead here; win/socket.c has
 * the bodies.
 *
 * A socket is an int, as Windows' socket handles all fit one, and a failure
 * is -1 with errno set, as on POSIX. In a file that includes this, close,
 * read, write, pipe and fcntl are for sockets alone: pipe() gives two sockets
 * joined to each other, so that poll() can wait for them with the rest.
 */
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#define SHUT_RD      SD_RECEIVE
#define SHUT_WR      SD_SEND
#define SHUT_RDWR    SD_BOTH
#define MSG_NOSIGNAL 0
#define F_GETFL      3
#define F_SETFL      4
#define O_NONBLOCK   0x800
typedef unsigned long nfds_t;

int hle_bsd_socket(int af, int type, int proto);
int hle_bsd_accept(int fd, struct sockaddr *addr, socklen_t *len);
int hle_bsd_bind(int fd, const struct sockaddr *addr, socklen_t len);
int hle_bsd_listen(int fd, int backlog);
int hle_bsd_connect(int fd, const struct sockaddr *addr, socklen_t len);
int hle_bsd_getsockname(int fd, struct sockaddr *addr, socklen_t *len);
int hle_bsd_setsockopt(int fd, int level, int name, const void *value, socklen_t len);
int hle_bsd_getsockopt(int fd, int level, int name, void *value, socklen_t *len);
ssize_t hle_bsd_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *len);
ssize_t hle_bsd_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t len);
int hle_bsd_shutdown(int fd, int how);
int hle_bsd_close(int fd);
int hle_bsd_pipe(int fd[2]);
int hle_bsd_fcntl(int fd, int cmd, int arg);
int hle_bsd_poll(struct pollfd *fds, nfds_t n, int ms);
int hle_bsd_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);

#ifndef HLE_BSD_BODIES
#define socket        hle_bsd_socket
#define accept        hle_bsd_accept
#define bind          hle_bsd_bind
#define listen        hle_bsd_listen
#define connect       hle_bsd_connect
#define getsockname   hle_bsd_getsockname
#define setsockopt    hle_bsd_setsockopt
#define getsockopt    hle_bsd_getsockopt
#define recvfrom      hle_bsd_recvfrom
#define sendto        hle_bsd_sendto
#define recv(fd, p, n, f)  hle_bsd_recvfrom((fd), (p), (n), (f), NULL, NULL)
#define send(fd, p, n, f)  hle_bsd_sendto((fd), (p), (n), (f), NULL, 0)
#define read(fd, p, n)     hle_bsd_recvfrom((fd), (p), (n), 0, NULL, NULL)
#define write(fd, p, n)    hle_bsd_sendto((fd), (p), (n), 0, NULL, 0)
#define shutdown      hle_bsd_shutdown
#define close         hle_bsd_close
#define pipe          hle_bsd_pipe
#define fcntl         hle_bsd_fcntl
#define poll          hle_bsd_poll
#undef getaddrinfo
#define getaddrinfo   hle_bsd_getaddrinfo
#endif
