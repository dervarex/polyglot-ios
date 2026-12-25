/* lxl: network sockets (AF_INET, AF_INET6, AF_UNIX) and DNS.
 *
 * Linux and the host differ in socket addresses (Linux: 16-bit family, no length byte; AF_INET6 10 vs 30),
 * option levels and names (SOL_SOCKET 1 vs 0xffff, SO_*, TCP_KEEPIDLE, ...), message flags and struct msghdr.
 * Everything is converted here; the sockets themselves are the host's.
 *
 * DNS: Linux programs resolve names with glibc, which asks the nameserver in /etc/resolv.conf over UDP. On iOS
 * there is no such file to copy (and VPNs, private relay etc. live in the system resolver), so the root's
 * resolv.conf names 127.0.0.53, and a UDP socket connected there is answered by lxl itself: A and AAAA
 * questions with the host's getaddrinfo, on a host thread behind a socketpair. */
#include "lxl.h"
#include "linux_abi.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define LAF_UNIX 1
#define LAF_INET 2
#define LAF_INET6 10
#define LSOCK_NONBLOCK 0x800
#define LSOCK_CLOEXEC 0x80000

static unsigned char dns_fd[4096];   /* host fds connected to lxl's DNS (127.0.0.53:53) */
static int is_dns(int h) { return h >= 0 && h < 4096 && dns_fd[h]; }

static void no_sigpipe(int h) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(h, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)h;
#endif
}

/* ---- addresses ---- */
static long addr_in(const uint8_t *la, uint64_t len, struct sockaddr_storage *h, socklen_t *hl) {
    if (!la || len < 2) return -LE_INVAL;
    uint16_t fam;
    memcpy(&fam, la, 2);
    memset(h, 0, sizeof *h);
    if (fam == LAF_INET) {
        if (len < 16) return -LE_INVAL;
        struct sockaddr_in *s = (struct sockaddr_in *)h;
        memcpy(s, la, 16);   /* (port, address: same offsets; the first two bytes are set next) */
        s->sin_family = AF_INET;
#ifdef __APPLE__
        s->sin_len = sizeof *s;
#endif
        *hl = sizeof *s;
        return 0;
    }
    if (fam == LAF_INET6) {
        if (len < 24) return -LE_INVAL;
        struct sockaddr_in6 *s = (struct sockaddr_in6 *)h;
        memcpy(s, la, len < 28 ? len : 28);
        s->sin6_family = AF_INET6;
#ifdef __APPLE__
        s->sin6_len = sizeof *s;
#endif
        *hl = sizeof *s;
        return 0;
    }
    if (fam == LAF_UNIX) {
        char path[110] = { 0 }, host[8192];
        size_t pl = len - 2 < sizeof path - 1 ? (size_t)(len - 2) : sizeof path - 1;
        memcpy(path, la + 2, pl);
        if (!path[0]) return -LE_NOENT;   /* (abstract names: Linux only) */
        int e = path_host(L_AT_FDCWD, path, host, sizeof host, 0);
        if (e) return e;
        struct sockaddr_un *s = (struct sockaddr_un *)h;
        if (strlen(host) >= sizeof s->sun_path) return -LE_NAMETOOLONG;
        s->sun_family = AF_UNIX;
        strcpy(s->sun_path, host);
#ifdef __APPLE__
        s->sun_len = sizeof *s;
#endif
        *hl = sizeof *s;
        return 0;
    }
    return -LE_AFNOSUPPORT;
}

/* host address -> the program's buffer (Linux: copies what fits, *llen = the full size) */
static void addr_out(const struct sockaddr *h, uint8_t *la, uint32_t *llen) {
    if (!la || !llen) return;
    uint8_t t[28];
    uint32_t n = 2;
    uint16_t fam = 0;
    memset(t, 0, sizeof t);
    if (h->sa_family == AF_INET) { memcpy(t, h, 16); fam = LAF_INET; n = 16; }
    else if (h->sa_family == AF_INET6) { memcpy(t, h, 28); fam = LAF_INET6; n = 28; }
    else if (h->sa_family == AF_UNIX) fam = LAF_UNIX;   /* (reported unnamed: host paths mean nothing there) */
    memcpy(t, &fam, 2);
    uint32_t cap = *llen;
    memcpy(la, t, n < cap ? n : cap);
    *llen = n;
}

static void dns_addr_out(uint8_t *la, uint32_t *llen) {   /* 127.0.0.53:53, as the program connected to it */
    struct sockaddr_in s;
    memset(&s, 0, sizeof s);
    s.sin_family = AF_INET;
    s.sin_port = htons(53);
    s.sin_addr.s_addr = htonl(0x7f000035);
    addr_out((const struct sockaddr *)&s, la, llen);
}

static int is_dns_addr(const uint8_t *la, uint64_t len) {
    if (!la || len < 16) return 0;
    uint16_t fam, port;
    memcpy(&fam, la, 2);
    memcpy(&port, la + 2, 2);
    return fam == LAF_INET && port == htons(53) && la[4] == 127 && la[5] == 0 && la[6] == 0 && la[7] == 53;
}

/* ---- DNS ---- */
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* the answer to query q (n bytes) in a (cap >= 1024); 0: not a question to answer */
static size_t dns_answer(const uint8_t *q, size_t n, uint8_t *a, size_t cap) {
    if (n < 17 || cap < 1024 || (q[2] & 0x80)) return 0;
    char name[256];
    size_t p = 12, nl = 0;
    while (p < n && q[p]) {
        size_t l = q[p];
        if (l > 63 || p + 1 + l > n || nl + l + 2 > sizeof name) return 0;
        if (nl) name[nl++] = '.';
        memcpy(name + nl, q + p + 1, l);
        nl += l;
        p += 1 + l;
    }
    if (p + 5 > n) return 0;
    name[nl] = 0;
    p++;
    unsigned qtype = (unsigned)q[p] << 8 | q[p + 1], qclass = (unsigned)q[p + 2] << 8 | q[p + 3];
    p += 4;
    memcpy(a, q, p);                  /* id, flags, the question (EDNS records after it are left out) */
    a[2] = (uint8_t)(0x80 | (q[2] & 0x79));   /* answer, same opcode, recursion desired as asked */
    put16(a + 4, 1);
    put16(a + 6, 0);
    put16(a + 8, 0);
    put16(a + 10, 0);
    size_t o = p;
    unsigned rcode = 0, an = 0;
    if (qclass == 1 && (qtype == 1 || qtype == 28) && nl) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = qtype == 1 ? AF_INET : AF_INET6;
        hints.ai_socktype = SOCK_STREAM;
        if (qtype == 28) hints.ai_flags = AI_ADDRCONFIG;   /* (no IPv6 here: no AAAA, programs use IPv4) */
        int e = getaddrinfo(name, NULL, &hints, &res);
        /* only the A question says "no such name": an empty AAAA answer is normal for IPv4-only names */
        if (e && qtype == 1) rcode = e == EAI_NONAME ? 3 : 2;
        for (struct addrinfo *r = e ? NULL : res; r && an < 16; r = r->ai_next) {
            const uint8_t *ad;
            size_t al;
            if (qtype == 1 && r->ai_family == AF_INET) { ad = (const uint8_t *)&((struct sockaddr_in *)r->ai_addr)->sin_addr; al = 4; }
            else if (qtype == 28 && r->ai_family == AF_INET6) { ad = (const uint8_t *)&((struct sockaddr_in6 *)r->ai_addr)->sin6_addr; al = 16; }
            else continue;
            int dup = 0;   /* (getaddrinfo lists an address once per socket type otherwise) */
            for (size_t x = p; x + 12 + al <= o; x += 12 + al) if (!memcmp(a + x + 12, ad, al)) dup = 1;
            if (dup || o + 12 + al > cap) continue;
            put16(a + o, 0xc00c);         /* the name: the question's */
            put16(a + o + 2, qtype);
            put16(a + o + 4, 1);
            a[o + 6] = 0; a[o + 7] = 0; put16(a + o + 8, 60);   /* 60 s */
            put16(a + o + 10, (unsigned)al);
            memcpy(a + o + 12, ad, al);
            o += 12 + al;
            an++;
        }
        if (res) freeaddrinfo(res);
    }
    put16(a + 6, an);
    a[3] = (uint8_t)(0x80 | rcode);       /* recursion available */
    if (lxl_trace) lxl_log("dns: %s type %u: %u answers, rcode %u", name, qtype, an, rcode);
    return o;
}

static void *dns_serve(void *arg) {
    int fd = (int)(intptr_t)arg;
    uint8_t q[1500], a[1024];
    for (;;) {
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, 30000) <= 0 || !(pf.revents & POLLIN)) break;   /* (30 s idle: the program is done) */
        ssize_t n = recv(fd, q, sizeof q, 0);
        if (n <= 0) break;
        size_t m = dns_answer(q, (size_t)n, a, sizeof a);
        if (m && send(fd, a, m, 0) < 0) break;
    }
    close(fd);
    return NULL;
}

/* the program's UDP socket h now talks to lxl's DNS */
static long dns_attach(int h) {
    int type = 0;
    socklen_t tl = sizeof type;
    if (getsockopt(h, SOL_SOCKET, SO_TYPE, &type, &tl) != 0 || type != SOCK_DGRAM) return -LE_CONNREFUSED;   /* (TCP DNS: no) */
    if (h >= 4096) return -LE_MFILE;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return sys_lerr(errno);
    int fl = fcntl(h, F_GETFL);
    if (fl >= 0 && (fl & O_NONBLOCK)) fcntl(sv[0], F_SETFL, O_NONBLOCK);
    if (dup2(sv[0], h) < 0) { int e = errno; close(sv[0]); close(sv[1]); return sys_lerr(e); }
    close(sv[0]);
    fcntl(h, F_SETFD, FD_CLOEXEC);
    no_sigpipe(h);
    no_sigpipe(sv[1]);
    fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    int e = pthread_create(&t, &at, dns_serve, (void *)(intptr_t)sv[1]);
    pthread_attr_destroy(&at);
    if (e) { close(sv[1]); return sys_lerr(e); }
    dns_fd[h] = 1;
    return 0;
}

/* ---- options ---- */
struct opt { int ll, lo, hl, ho; };
static const struct opt opts[] = {
    { 1, 2, SOL_SOCKET, SO_REUSEADDR }, { 1, 3, SOL_SOCKET, SO_TYPE }, { 1, 4, SOL_SOCKET, SO_ERROR },
    { 1, 5, SOL_SOCKET, SO_DONTROUTE }, { 1, 6, SOL_SOCKET, SO_BROADCAST }, { 1, 7, SOL_SOCKET, SO_SNDBUF },
    { 1, 8, SOL_SOCKET, SO_RCVBUF }, { 1, 9, SOL_SOCKET, SO_KEEPALIVE }, { 1, 10, SOL_SOCKET, SO_OOBINLINE },
    { 1, 13, SOL_SOCKET, SO_LINGER }, { 1, 15, SOL_SOCKET, SO_REUSEPORT }, { 1, 18, SOL_SOCKET, SO_RCVLOWAT },
    { 1, 19, SOL_SOCKET, SO_SNDLOWAT }, { 1, 20, SOL_SOCKET, SO_RCVTIMEO }, { 1, 21, SOL_SOCKET, SO_SNDTIMEO },
    { 1, 30, SOL_SOCKET, SO_ACCEPTCONN },
    { 6, 1, IPPROTO_TCP, TCP_NODELAY }, { 6, 2, IPPROTO_TCP, TCP_MAXSEG },
#ifdef __APPLE__
    { 6, 4, IPPROTO_TCP, TCP_KEEPALIVE },
#else
    { 6, 4, IPPROTO_TCP, TCP_KEEPIDLE },
#endif
    { 6, 5, IPPROTO_TCP, TCP_KEEPINTVL }, { 6, 6, IPPROTO_TCP, TCP_KEEPCNT },
    { 0, 1, IPPROTO_IP, IP_TOS }, { 0, 2, IPPROTO_IP, IP_TTL },
    { 41, 16, IPPROTO_IPV6, IPV6_UNICAST_HOPS }, { 41, 26, IPPROTO_IPV6, IPV6_V6ONLY },
};

static const struct opt *opt_of(long level, long name) {
    for (size_t i = 0; i < sizeof opts / sizeof *opts; i++)
        if (opts[i].ll == level && opts[i].lo == name) return &opts[i];
    return NULL;
}

static int is_time_opt(const struct opt *o) { return o->ll == 1 && (o->lo == 20 || o->lo == 21); }

static long sys_setsockopt(int h, long level, long name, const void *val, uint32_t len) {
    const struct opt *o = opt_of(level, name);
    if (!o) {   /* (options with no host counterpart, e.g. IP_RECVERR: accepted and ignored) */
        if (lxl_trace) lxl_log("setsockopt level %ld option %ld: ignored", level, name);
        return 0;
    }
    if (is_time_opt(o)) {
        if (len < 16) return -LE_INVAL;
        int64_t v[2];
        memcpy(v, val, 16);
        struct timeval tv = { (time_t)v[0], (suseconds_t)v[1] };
        return setsockopt(h, o->hl, o->ho, &tv, sizeof tv) == 0 ? 0 : sys_lerr(errno);
    }
    return setsockopt(h, o->hl, o->ho, val, len) == 0 ? 0 : sys_lerr(errno);
}

static long sys_getsockopt(int h, long level, long name, void *val, uint32_t *len) {
    const struct opt *o = opt_of(level, name);
    if (!o || !len) return -LE_NOPROTOOPT;
    if (is_dns(h) && o->ll == 1 && o->lo == 4) { if (*len >= 4) { *(int *)val = 0; *len = 4; } return 0; }
    if (is_time_opt(o)) {
        struct timeval tv;
        socklen_t tl = sizeof tv;
        if (getsockopt(h, o->hl, o->ho, &tv, &tl) != 0) return sys_lerr(errno);
        int64_t v[2] = { tv.tv_sec, tv.tv_usec };
        memcpy(val, v, *len < 16 ? *len : 16);
        *len = 16;
        return 0;
    }
    uint8_t buf[64];
    socklen_t bl = sizeof buf;
    if (getsockopt(h, o->hl, o->ho, buf, &bl) != 0) return sys_lerr(errno);
    if (o->ll == 1 && o->lo == 4 && bl >= 4) {   /* SO_ERROR: an error number */
        int e;
        memcpy(&e, buf, 4);
        e = e ? (int)-sys_lerr(e) : 0;
        memcpy(buf, &e, 4);
    }
    memcpy(val, buf, *len < bl ? *len : bl);
    *len = bl;
    return 0;
}

/* ---- messages ---- */
static int send_flags(long l) {   /* MSG_OOB, MSG_DONTWAIT, MSG_EOR (MSG_NOSIGNAL: sockets have no SIGPIPE; MSG_MORE: a hint) */
    int f = 0;
    if (l & 1) f |= MSG_OOB;
    if (l & 0x40) f |= MSG_DONTWAIT;
    if (l & 0x80) f |= MSG_EOR;
    return f;
}

static int recv_flags(long l) {   /* MSG_OOB, MSG_PEEK, MSG_DONTWAIT, MSG_WAITALL (MSG_TRUNC as asked: see below) */
    int f = 0;
    if (l & 1) f |= MSG_OOB;
    if (l & 2) f |= MSG_PEEK;
    if (l & 0x40) f |= MSG_DONTWAIT;
    if (l & 0x100) f |= MSG_WAITALL;
    return f;
}

static int flags_back(int f) {   /* msg_flags of recvmsg -> Linux */
    int l = 0;
    if (f & MSG_TRUNC) l |= 0x20;
    if (f & MSG_CTRUNC) l |= 0x8;
    if (f & MSG_EOR) l |= 0x80;
    if (f & MSG_OOB) l |= 1;
    return l;
}

struct l_msghdr { void *name; uint32_t namelen, pad0; struct iovec *iov; uint64_t iovlen; void *control; uint64_t controllen; int32_t flags, pad1; };
struct l_mmsghdr { struct l_msghdr hdr; uint32_t len, pad; };

static long do_sendmsg(int h, struct l_msghdr *m, long fl) {
    if (m->controllen) return -LE_OPNOTSUPP;   /* (passing fds or credentials: not yet) */
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    struct msghdr hm;
    memset(&hm, 0, sizeof hm);
    if (m->name && m->namelen && !is_dns(h)) {
        if (is_dns_addr(m->name, m->namelen)) { long e = dns_attach(h); if (e) return e; }
        else { long e = addr_in(m->name, m->namelen, &ss, &sl); if (e) return e; hm.msg_name = &ss; hm.msg_namelen = sl; }
    }
    hm.msg_iov = m->iov;
    hm.msg_iovlen = (int)m->iovlen;
    ssize_t n = sendmsg(h, &hm, send_flags(fl));
    return n < 0 ? sys_lerr(errno) : (long)n;
}

static long do_recvmsg(int h, struct l_msghdr *m, long fl) {
    struct sockaddr_storage ss;
    struct msghdr hm;
    memset(&hm, 0, sizeof hm);
    hm.msg_name = m->name ? &ss : NULL;
    hm.msg_namelen = m->name ? sizeof ss : 0;
    hm.msg_iov = m->iov;
    hm.msg_iovlen = (int)m->iovlen;
    ssize_t n = recvmsg(h, &hm, recv_flags(fl));
    if (n < 0) return sys_lerr(errno);
    if (m->name) {
        if (is_dns(h)) dns_addr_out(m->name, &m->namelen);
        else if (hm.msg_namelen) addr_out((struct sockaddr *)&ss, m->name, &m->namelen);
        else m->namelen = 0;
    }
    m->controllen = 0;
    m->flags = flags_back(hm.msg_flags);
    return (long)n;
}

/* ---- the calls ---- */
long net_call(long nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a5;
    if (nr == L_socket) {
        int dom = a0 == LAF_UNIX ? AF_UNIX : a0 == LAF_INET ? AF_INET : a0 == LAF_INET6 ? AF_INET6 : -1;
        int type = (int)a1 & 0xf;
        if (dom < 0) return -LE_AFNOSUPPORT;   /* (AF_NETLINK: glibc then assumes IPv4 and IPv6 are there) */
        if (type != SOCK_STREAM && type != SOCK_DGRAM) return -LE_PROTONOSUPPORT;
        int h = socket(dom, type, (int)a2);
        if (h < 0) return sys_lerr(errno);
        fcntl(h, F_SETFD, FD_CLOEXEC);
        if (a1 & LSOCK_NONBLOCK) fcntl(h, F_SETFL, O_NONBLOCK);
        no_sigpipe(h);
        if (h < 4096) dns_fd[h] = 0;
        return sys_fd_add(h, (a1 & LSOCK_CLOEXEC) != 0);
    }
    int h = sys_host_fd((int)a0);
    if (h < 0) return -LE_BADF;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    long e;
    switch (nr) {
    case L_connect:
        if (is_dns_addr((const uint8_t *)a1, a2)) return dns_attach(h);
        if ((e = addr_in((const uint8_t *)a1, a2, &ss, &sl))) return e;
        return connect(h, (struct sockaddr *)&ss, sl) == 0 ? 0 : sys_lerr(errno);
    case L_bind:
        if ((e = addr_in((const uint8_t *)a1, a2, &ss, &sl))) return e;
        return bind(h, (struct sockaddr *)&ss, sl) == 0 ? 0 : sys_lerr(errno);
    case L_listen: return listen(h, (int)a1) == 0 ? 0 : sys_lerr(errno);
    case L_accept: case L_accept4: {
        int c = accept(h, (struct sockaddr *)&ss, &sl);
        if (c < 0) return sys_lerr(errno);
        long fl = nr == L_accept4 ? (long)a3 : 0;
        fcntl(c, F_SETFD, FD_CLOEXEC);
        fcntl(c, F_SETFL, (fl & LSOCK_NONBLOCK) ? O_NONBLOCK : 0);   /* (BSD hands down the listener's O_NONBLOCK) */
        no_sigpipe(c);
        if (c < 4096) dns_fd[c] = 0;
        if (a1) addr_out((struct sockaddr *)&ss, (uint8_t *)a1, (uint32_t *)a2);
        return sys_fd_add(c, (fl & LSOCK_CLOEXEC) != 0);
    }
    case L_getsockname: case L_getpeername:
        if (is_dns(h)) {
            if (nr == L_getpeername) { dns_addr_out((uint8_t *)a1, (uint32_t *)a2); return 0; }
            struct sockaddr_in s;   /* (its own end: some local address) */
            memset(&s, 0, sizeof s);
            s.sin_family = AF_INET;
            s.sin_addr.s_addr = htonl(0x7f000001);
            addr_out((struct sockaddr *)&s, (uint8_t *)a1, (uint32_t *)a2);
            return 0;
        }
        if ((nr == L_getsockname ? getsockname(h, (struct sockaddr *)&ss, &sl) : getpeername(h, (struct sockaddr *)&ss, &sl)) != 0)
            return sys_lerr(errno);
        addr_out((struct sockaddr *)&ss, (uint8_t *)a1, (uint32_t *)a2);
        return 0;
    case L_setsockopt: return sys_setsockopt(h, (long)a1, (long)a2, (const void *)a3, (uint32_t)a4);
    case L_getsockopt: return sys_getsockopt(h, (long)a1, (long)a2, (void *)a3, (uint32_t *)a4);
    case L_sendto: {
        ssize_t n;
        if (a4 && !is_dns(h)) {
            if (is_dns_addr((const uint8_t *)a4, a5)) { if ((e = dns_attach(h))) return e; n = send(h, (const void *)a1, a2, send_flags((long)a3)); }
            else {
                if ((e = addr_in((const uint8_t *)a4, a5, &ss, &sl))) return e;
                n = sendto(h, (const void *)a1, a2, send_flags((long)a3), (struct sockaddr *)&ss, sl);
            }
        } else n = send(h, (const void *)a1, a2, send_flags((long)a3));
        return n < 0 ? sys_lerr(errno) : (long)n;
    }
    case L_recvfrom: {
        ssize_t n = a4 ? recvfrom(h, (void *)a1, a2, recv_flags((long)a3), (struct sockaddr *)&ss, &sl)
                       : recv(h, (void *)a1, a2, recv_flags((long)a3));
        if (n < 0) return sys_lerr(errno);
        if (a4 && a5) {
            if (is_dns(h)) dns_addr_out((uint8_t *)a4, (uint32_t *)a5);
            else if (sl && ((struct sockaddr *)&ss)->sa_family != AF_UNSPEC) addr_out((struct sockaddr *)&ss, (uint8_t *)a4, (uint32_t *)a5);
            else *(uint32_t *)a5 = 0;
        }
        return (long)n;
    }
    case L_sendmsg: return do_sendmsg(h, (struct l_msghdr *)a1, (long)a2);
    case L_recvmsg: return do_recvmsg(h, (struct l_msghdr *)a1, (long)a2);
    case L_sendmmsg: {   /* one sendmsg each (glibc's resolver sends its A and AAAA questions this way) */
        struct l_mmsghdr *v = (struct l_mmsghdr *)a1;
        unsigned k = 0;
        for (; k < (unsigned)a2 && k < 1024; k++) {
            long n = do_sendmsg(h, &v[k].hdr, (long)a3);
            if (n < 0) return k ? (long)k : n;
            v[k].len = (uint32_t)n;
        }
        return (long)k;
    }
    case L_shutdown: return shutdown(h, (int)a1) == 0 ? 0 : sys_lerr(errno);   /* SHUT_RD/WR/RDWR: 0/1/2 everywhere */
    }
    return -LE_NOSYS;
}
