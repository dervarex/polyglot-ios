/* clock_nanosleep with TIMER_ABSTIME (python's time.sleep), and EINTR from it when a signal comes */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
static void h(int s) { (void)s; }
int main(void) {
    struct timespec t0, t1, at;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    at = t0;
    at.tv_nsec += 300000000;
    if (at.tv_nsec >= 1000000000) { at.tv_sec++; at.tv_nsec -= 1000000000; }
    int r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double dt = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    int ok1 = r == 0 && dt >= 0.29;
    signal(SIGALRM, h);
    alarm(1);
    at.tv_sec += 30;
    r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
    int ok2 = r == EINTR;
    printf("sleepabs: absolute sleep %s (%.2f s), signal interrupts it %s (%d)\n", ok1 ? "ok" : "FAIL", dt, ok2 ? "ok" : "FAIL", r);
    return ok1 && ok2 ? 0 : 1;
}
