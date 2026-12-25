/* Edge-triggered epoll with a separate reader thread (tokio's pattern: the I/O driver thread waits in
 * epoll_wait, a worker reads the socket). The driver reports a readable socket and goes straight back into
 * epoll_wait; only then does the worker read it empty. Data that arrives after that read must wake the
 * driver again. lxl once left the socket out of the driver's poll until the driver woke for something else,
 * so rustup's downloads stalled for minutes (2026-12-25).
 * Prints "epollet: ok" on success. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int ep, sv[2], note[2];

static void fail(const char *what) { printf("epollet: FAIL %s\n", what); exit(1); }

static void *driver(void *arg) {
    (void)arg;
    for (;;) {
        struct epoll_event ev;
        int n = epoll_wait(ep, &ev, 1, 10000);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("epoll_wait");
        char c = n == 0 ? 't' : 'r';   /* t: 10 s without an event */
        if (write(note[1], &c, 1) != 1) fail("note");
        if (n == 0) return NULL;
    }
}

/* the driver's next report, within ms (0: none) */
static int next_report(int ms) {
    struct pollfd p = { note[0], POLLIN, 0 };
    if (poll(&p, 1, ms) <= 0) return 0;
    char c;
    if (read(note[0], &c, 1) != 1) fail("note read");
    return c == 'r';
}

static long drain(void) {
    char buf[256];
    long total = 0;
    for (;;) {
        ssize_t n = read(sv[0], buf, sizeof buf);
        if (n > 0) { total += n; continue; }
        if (n < 0 && errno == EAGAIN) return total;
        fail("read");
    }
}

int main(void) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) || pipe(note)) fail("socketpair");
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, .data.u64 = 7 };
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev)) fail("epoll_ctl");
    pthread_t t;
    pthread_create(&t, NULL, driver, NULL);
    if (!next_report(3000)) fail("first report (writable)");
    for (int round = 0; round < 5; round++) {
        if (write(sv[1], "data", 4) != 4) fail("write");
        if (!next_report(3000)) { printf("epollet: FAIL round %d: data not reported\n", round); return 1; }
        usleep(200 * 1000);            /* the driver is back in epoll_wait */
        if (drain() != 4) fail("drain");
        usleep(200 * 1000);            /* ... and has not been woken by the read */
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        if (write(sv[1], "more", 4) != 4) fail("write 2");
        if (!next_report(3000)) { printf("epollet: FAIL round %d: data after the read was not reported (lost edge)\n", round); return 1; }
        clock_gettime(CLOCK_MONOTONIC, &b);
        long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
        if (drain() != 4) fail("drain 2");
        printf("round %d: reported after %ld ms\n", round, ms);
    }
    printf("epollet: ok\n");
    return 0;
}
