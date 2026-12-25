/* Test program for lxl: network sockets. A TCP server and client on 127.0.0.1 (non-blocking connect, poll,
 * SO_ERROR, accept4, addresses, options, sendmsg/recvmsg), UDP with addresses, then names: "localhost" (from
 * /etc/hosts) and, when given, NAME through DNS (glibc's resolver, answered by lxl). Prints "net: ok".
 * Usage: net [--strict] [NAME [PORT]]  - with PORT also connects to NAME:PORT over TCP. A made-up name must be
 * unknown only with --strict: VPN and proxy apps with their own DNS answer every name (seen on an iPad). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf(" (errno %d %s)\n", errno, strerror(errno)); fails++; } } while (0)

static void tcp(void) {
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(s >= 0, "socket");
    int one = 1;
    CHECK(setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0, "SO_REUSEADDR");
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    CHECK(bind(s, (struct sockaddr *)&a, sizeof a) == 0, "bind");
    CHECK(listen(s, 4) == 0, "listen");
    socklen_t al = sizeof a;
    CHECK(getsockname(s, (struct sockaddr *)&a, &al) == 0 && al == sizeof a && a.sin_family == AF_INET && a.sin_port, "getsockname");
    int c = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int r = connect(c, (struct sockaddr *)&a, sizeof a);
    CHECK(r == 0 || errno == EINPROGRESS, "non-blocking connect");
    struct pollfd p = { c, POLLOUT, 0 };
    CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLOUT), "poll for the connection");
    int err = -1;
    socklen_t el = sizeof err;
    CHECK(getsockopt(c, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0, "SO_ERROR %d", err);
    CHECK(setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0, "TCP_NODELAY");
    CHECK(setsockopt(c, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one) == 0, "SO_KEEPALIVE");
    int idle = 60;
    CHECK(setsockopt(c, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle) == 0, "TCP_KEEPIDLE");
    int got = 0;
    socklen_t gl = sizeof got;
    CHECK(getsockopt(c, IPPROTO_TCP, TCP_NODELAY, &got, &gl) == 0 && got, "TCP_NODELAY back");
    struct sockaddr_in peer;
    socklen_t pl = sizeof peer;
    int s2 = accept4(s, (struct sockaddr *)&peer, &pl, SOCK_CLOEXEC);
    CHECK(s2 >= 0 && pl == sizeof peer && peer.sin_family == AF_INET && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK), "accept4");
    CHECK(!(fcntl(s2, F_GETFL) & O_NONBLOCK), "accepted socket is blocking");
    pl = sizeof peer;
    CHECK(getpeername(c, (struct sockaddr *)&peer, &pl) == 0 && peer.sin_port == a.sin_port, "getpeername");
    CHECK(send(c, "ping", 4, MSG_NOSIGNAL) == 4, "send");
    char b[16] = { 0 };
    CHECK(recv(s2, b, sizeof b, 0) == 4 && !memcmp(b, "ping", 4), "recv");
    struct iovec iv[2] = { { "po", 2 }, { "ng", 2 } };
    struct msghdr m = { .msg_iov = iv, .msg_iovlen = 2 };
    CHECK(sendmsg(s2, &m, 0) == 4, "sendmsg");
    memset(b, 0, sizeof b);
    struct iovec ri = { b, sizeof b };
    struct msghdr rm = { .msg_iov = &ri, .msg_iovlen = 1 };
    p = (struct pollfd){ c, POLLIN, 0 };
    poll(&p, 1, 5000);
    CHECK(recvmsg(c, &rm, 0) == 4 && !memcmp(b, "pong", 4), "recvmsg");
    CHECK(shutdown(s2, SHUT_WR) == 0, "shutdown");
    p = (struct pollfd){ c, POLLIN, 0 };
    poll(&p, 1, 5000);
    CHECK(recv(c, b, sizeof b, 0) == 0, "end of stream");
    close(c);
    close(s2);
    /* refused: nothing listens there now */
    close(s);
    c = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(c, (struct sockaddr *)&a, sizeof a) < 0 && errno == ECONNREFUSED, "connection refused");
    close(c);
}

static void udp(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0), v = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    CHECK(bind(u, (struct sockaddr *)&a, sizeof a) == 0, "udp bind");
    socklen_t al = sizeof a;
    getsockname(u, (struct sockaddr *)&a, &al);
    CHECK(sendto(v, "hey", 3, 0, (struct sockaddr *)&a, sizeof a) == 3, "sendto");
    char b[8];
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    CHECK(recvfrom(u, b, sizeof b, 0, (struct sockaddr *)&from, &fl) == 3 && fl == sizeof from && from.sin_family == AF_INET, "recvfrom");
    close(u);
    close(v);
    errno = 0;
    CHECK(socket(AF_NETLINK, SOCK_RAW, 0) < 0 && errno == EAFNOSUPPORT, "netlink refused");
}

static int resolve(const char *name, const char *port, int conn) {
    struct addrinfo h = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_ADDRCONFIG }, *res = NULL;
    int e = getaddrinfo(name, port, &h, &res);
    CHECK(e == 0, "getaddrinfo %s: %s", name, gai_strerror(e));
    if (e) return 0;
    int n = 0, ok = 0;
    for (struct addrinfo *r = res; r; r = r->ai_next) {
        char t[64];
        void *ad = r->ai_family == AF_INET ? (void *)&((struct sockaddr_in *)r->ai_addr)->sin_addr : (void *)&((struct sockaddr_in6 *)r->ai_addr)->sin6_addr;
        printf("  %s: %s\n", name, inet_ntop(r->ai_family, ad, t, sizeof t));
        n++;
        if (conn && !ok) {
            int c = socket(r->ai_family, SOCK_STREAM, 0);
            if (c >= 0 && connect(c, r->ai_addr, r->ai_addrlen) == 0) { ok = 1; printf("  connected to %s port %s\n", t, port); }
            if (c >= 0) close(c);
        }
    }
    freeaddrinfo(res);
    if (conn) CHECK(ok, "connect to %s port %s", name, port);
    return n;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int strict = argc > 1 && !strcmp(argv[1], "--strict");
    if (strict) { argc--; argv++; }
    tcp();
    udp();
    resolve("localhost", NULL, 0);
    if (argc > 1) CHECK(resolve(argv[1], argc > 2 ? argv[2] : NULL, argc > 2) > 0, "addresses of %s", argv[1]);
    struct addrinfo h = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
    int e = getaddrinfo("no-such-host.invalid", NULL, &h, &res);
    if (strict) CHECK(e == EAI_NONAME, "unknown name: %s", gai_strerror(e));
    else if (e == 0) printf("  note: a made-up name resolved too (a VPN or proxy with its own DNS?)\n");
    if (res) freeaddrinfo(res);
    if (fails) { printf("net: FAIL (%d)\n", fails); return 1; }
    printf("net: ok\n");
    return 0;
}
