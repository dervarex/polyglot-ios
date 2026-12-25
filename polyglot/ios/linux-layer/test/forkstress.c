/* Test program for lxl: what cargo does with processes, harder. Several threads fork + exec at the same time
 * while other threads start and join short threads and signal each other (a fork in a threaded program: lxl
 * holds the other threads and puts the parent's memory back afterwards). Prints "forkstress: ok". */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define FORKERS 4
#define ROUNDS 12
#define JOINERS 2

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int done_workers, failures;
static long joined;

static void *nothing(void *a) { return a; }

static void *forker(void *arg) {
    long id = (long)arg;
    for (int i = 0; i < ROUNDS; i++) {
        int p[2];
        if (pipe(p) != 0) { __atomic_add_fetch(&failures, 1, __ATOMIC_SEQ_CST); break; }
        pid_t pid = fork();
        if (pid == 0) {   /* as Rust's Command: only async-signal-safe calls, then exec */
            dup2(p[1], 1);
            close(p[0]);
            close(p[1]);
            char *argv[] = { "/bin/echo", "x", NULL };
            execv(argv[0], argv);
            _exit(127);
        }
        close(p[1]);
        char buf[16];
        ssize_t n = read(p[0], buf, sizeof buf);
        close(p[0]);
        int st = 0;
        if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0 || n != 2) {
            fprintf(stderr, "forker %ld round %d: pid %d status %#x read %zd\n", id, i, (int)pid, st, n);
            __atomic_add_fetch(&failures, 1, __ATOMIC_SEQ_CST);
        }
        char *m = malloc(1000 + i * 100);   /* the heap in use while others fork */
        memset(m, (int)id, 1000);
        free(m);
    }
    pthread_mutex_lock(&mu);
    done_workers++;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return NULL;
}

static void *joiner(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS * 4; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, nothing, NULL) == 0 && pthread_join(t, NULL) == 0) __atomic_add_fetch(&joined, 1, __ATOMIC_SEQ_CST);
        pthread_mutex_lock(&mu);
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    pthread_mutex_lock(&mu);
    done_workers++;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return NULL;
}

int main(void) {
    pthread_t t[FORKERS + JOINERS];
    for (long i = 0; i < FORKERS; i++) pthread_create(&t[i], NULL, forker, (void *)i);
    for (long i = 0; i < JOINERS; i++) pthread_create(&t[FORKERS + i], NULL, joiner, NULL);
    pthread_mutex_lock(&mu);
    while (done_workers < FORKERS + JOINERS) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < FORKERS + JOINERS; i++) pthread_join(t[i], NULL);
    if (failures || joined != JOINERS * ROUNDS * 4) {
        printf("forkstress: FAIL (%d failures, %ld of %d threads joined)\n", failures, joined, JOINERS * ROUNDS * 4);
        return 1;
    }
    printf("forkstress: ok (%d forks, %ld threads)\n", FORKERS * ROUNDS, joined);
    return 0;
}
