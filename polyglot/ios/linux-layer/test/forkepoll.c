/* fork while another thread waits in epoll_wait (what rustup and cargo do: tokio's threads idle in epoll while
 * a job thread forks to run rustc or cc). lxl runs the child on the parent's memory and puts that memory back
 * afterwards, so the waiting thread must count as stopped (no 2 s wait in fork) and the events it gets while
 * the child runs must survive the put-back.
 *   aarch64-linux-gnu-gcc -O2 -fPIE -pie -pthread -o forkepoll test/forkepoll.c */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int ep, pfd[2];
static volatile int waiting;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void *waiter(void *arg) {
    (void)arg;
    struct epoll_event ev[4] = { 0 };
    waiting = 1;
    int n = epoll_wait(ep, ev, 4, 10000);
    if (n != 1 || ev[0].data.u64 != 0x1234567890abcdefULL || !(ev[0].events & EPOLLIN)) {
        printf("forkepoll: FAIL: epoll_wait gave %d, data %llx, events %x (lost while the child ran)\n",
               n, (unsigned long long)ev[0].data.u64, ev[0].events);
        exit(1);
    }
    return NULL;
}

int main(void) {
    if (pipe(pfd) || (ep = epoll_create1(0)) < 0) { perror("setup"); return 1; }
    struct epoll_event e = { .events = EPOLLIN, .data.u64 = 0x1234567890abcdefULL };
    if (epoll_ctl(ep, EPOLL_CTL_ADD, pfd[0], &e)) { perror("epoll_ctl"); return 1; }
    pthread_t t;
    pthread_create(&t, NULL, waiter, NULL);
    while (!waiting) usleep(1000);
    usleep(200000);   /* (well inside epoll_wait now) */
    double t0 = now();
    pid_t pid = fork();
    if (pid == 0) {   /* the child: wakes the waiting thread, then lingers a little before it ends */
        if (write(pfd[1], "x", 1) != 1) _exit(2);
        usleep(300000);
        _exit(0);
    }
    double forked = now() - t0;
    int st;
    waitpid(pid, &st, 0);
    pthread_join(t, NULL);
    if (forked > 1.5) { printf("forkepoll: FAIL: fork took %.1f s (the epoll thread did not count as stopped)\n", forked); return 1; }
    printf("forkepoll: ok (fork %.2f s)\n", forked);
    return 0;
}
