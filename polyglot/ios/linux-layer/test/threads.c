/* Threads under lxl: create, mutex, condition variable, thread-local storage, join. */
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static long counter, ready;
static __thread long mine;

static void *work(void *arg) {
    long id = (long)arg;
    mine = id * 1000;
    for (int i = 0; i < 100000; i++) {
        pthread_mutex_lock(&mu);
        counter++;
        pthread_mutex_unlock(&mu);
    }
    pthread_mutex_lock(&mu);
    ready++;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    return (void *)(mine + id);
}

int main(void) {
    pthread_t t[8];
    mine = -1;
    for (long i = 0; i < 8; i++) pthread_create(&t[i], NULL, work, (void *)i);
    pthread_mutex_lock(&mu);
    while (ready < 8) pthread_cond_wait(&cv, &mu);
    pthread_mutex_unlock(&mu);
    long sum = 0;
    for (int i = 0; i < 8; i++) { void *r; pthread_join(t[i], &r); sum += (long)r; }
    printf("counter %ld (want 800000), results %ld (want 28028), main tls %ld (want -1): %s\n", counter, sum, mine,
           counter == 800000 && sum == 28028 && mine == -1 ? "ok" : "WRONG");
    return 0;
}
