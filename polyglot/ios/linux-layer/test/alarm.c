/* setitimer / alarm: SIGALRM handler runs, an interval timer repeats, alarm() ends a program without a handler */
#include <signal.h>
#include <stdio.h>
#include <sys/time.h>
#include <unistd.h>
static volatile int n;
static void h(int s) { (void)s; n++; }
int main(int argc, char **argv) {
    if (argc > 1) { alarm(1); pause(); return 0; }   /* killed by SIGALRM: exit 142 in a shell */
    signal(SIGALRM, h);
    struct itimerval it = { { 0, 50000 }, { 0, 50000 } };
    setitimer(ITIMER_REAL, &it, NULL);
    while (n < 5) pause();
    struct itimerval off = { 0 };
    setitimer(ITIMER_REAL, &off, NULL);
    printf("alarm: %d ticks: %s\n", n, n == 5 ? "ok" : "FAIL");
    return n == 5 ? 0 : 1;
}
