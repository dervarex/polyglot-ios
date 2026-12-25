/* lxl-probe TEST: answers the questions running Linux code here depends on.
 *   exec   memory written, then mprotect(read+exec): runs?
 *   jit    MAP_JIT memory with pthread_jit_write_protect_np (macOS/iOS): runs?
 *   tpidr  does TPIDR_EL0 (Linux programs keep their thread pointer there) survive preemption, system calls, sleeping?
 *   x18    does x18 (a normal register for Linux code, reserved on Apple) survive them?
 *   info   machine details
 * Prints "RESULT <name> <value>" lines. */
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

uint64_t probe_x18_loop(uint64_t iters, uint64_t magic, uint64_t with_syscall);
uint64_t probe_tpidr_loop(uint64_t iters, uint64_t magic, uint64_t with_syscall);
uint64_t probe_get_tpidr(void);
void probe_set_tpidr(uint64_t);
uint64_t probe_get_x18(void);
void probe_set_x18(uint64_t);

static const uint32_t ret42[] = { 0x52800540u /* mov w0, #42 */, 0xD65F03C0u /* ret */ };

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static atomic_int busy_on;
static void *busy(void *a) { (void)a; volatile uint64_t x = 0; while (atomic_load(&busy_on)) x++; return NULL; }
static pthread_t busy_threads[64];
static int nbusy;
static void busy_start(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN) * 2;
    if (n > 64) n = 64;
    atomic_store(&busy_on, 1);
    for (nbusy = 0; nbusy < n; nbusy++) pthread_create(&busy_threads[nbusy], NULL, busy, NULL);
}
static void busy_stop(void) {
    atomic_store(&busy_on, 0);
    for (int i = 0; i < nbusy; i++) pthread_join(busy_threads[i], NULL);
}

static int t_exec(void) {
    size_t pg = (size_t)getpagesize();
    void *p = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { printf("RESULT exec mmap-failed %s\n", strerror(errno)); return 1; }
    memcpy(p, ret42, sizeof ret42);
    __builtin___clear_cache((char *)p, (char *)p + sizeof ret42);
    if (mprotect(p, pg, PROT_READ | PROT_EXEC) != 0) { printf("RESULT exec mprotect-failed %s\n", strerror(errno)); return 1; }
    fflush(stdout);
    int r = ((int (*)(void))p)();
    printf("RESULT exec %s\n", r == 42 ? "ok" : "wrong-result");
    return 0;
}

static int t_jit(void) {
#ifdef __APPLE__
    size_t pg = (size_t)getpagesize();
    void *p = mmap(NULL, pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) { printf("RESULT jit mmap-failed %s\n", strerror(errno)); return 1; }
    pthread_jit_write_protect_np(0);
    memcpy(p, ret42, sizeof ret42);
    pthread_jit_write_protect_np(1);
    __builtin___clear_cache((char *)p, (char *)p + sizeof ret42);
    fflush(stdout);
    int r = ((int (*)(void))p)();
    printf("RESULT jit %s\n", r == 42 ? "ok" : "wrong-result");
    /* placing it at a chosen address (needed to put code where a program expects it) */
    void *want = (char *)p + 64 * pg;
    void *q = mmap(want, pg, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT | MAP_FIXED, -1, 0);
    printf("RESULT jit-fixed %s\n", q == want ? "ok" : strerror(errno));
#else
    printf("RESULT jit not-apple\n");
#endif
    return 0;
}

static void loop_report(const char *name, uint64_t (*fn)(uint64_t, uint64_t, uint64_t), uint64_t iters, int sys) {
    double t = now();
    uint64_t bad = fn(iters, 0x1122334455667788ull, (uint64_t)sys);
    printf("RESULT %s changed %llu of %llu checks (%.1f s)\n", name, (unsigned long long)bad, (unsigned long long)iters, now() - t);
    fflush(stdout);
}

static int t_tpidr(void) {
    printf("tpidr_el0 at start: %#llx\n", (unsigned long long)probe_get_tpidr());
    fflush(stdout);
    busy_start();
    loop_report("tpidr-preempt", probe_tpidr_loop, 8000000, 0);
    loop_report("tpidr-syscall", probe_tpidr_loop, 2000000, 1);
    /* across libc calls that block (the thread sleeps, other threads run) */
    uint64_t old = probe_get_tpidr(), magic = 0x0123456789abcdefull;
    int bad = 0;
    probe_set_tpidr(magic);
    for (int i = 0; i < 300; i++) {
        usleep(1000);
        if (probe_get_tpidr() != magic) { bad++; probe_set_tpidr(magic); }
    }
    probe_set_tpidr(old);
    busy_stop();
    printf("RESULT tpidr-sleep changed %d of 300 checks\n", bad);
    return 0;
}

static int t_x18(void) {
    printf("x18 at start: %#llx\n", (unsigned long long)probe_get_x18());
    fflush(stdout);
    busy_start();
    loop_report("x18-preempt", probe_x18_loop, 8000000, 0);
    loop_report("x18-syscall", probe_x18_loop, 2000000, 1);
#ifdef __APPLE__   /* Apple's compilers never touch x18, so it can be checked across C code */
    uint64_t magic = 0x0123456789abcdefull;
    int bad = 0;
    probe_set_x18(magic);
    for (int i = 0; i < 300; i++) {
        usleep(1000);
        if (probe_get_x18() != magic) { bad++; probe_set_x18(magic); }
    }
    probe_set_x18(0);
    printf("RESULT x18-sleep changed %d of 300 checks\n", bad);
#endif
    busy_stop();
    return 0;
}

static int t_info(void) {
    struct utsname u;
    uname(&u);
    printf("RESULT system %s %s %s\n", u.sysname, u.release, u.machine);
    printf("RESULT pagesize %d\n", getpagesize());
    printf("RESULT cpus %ld\n", sysconf(_SC_NPROCESSORS_ONLN));
#ifdef __APPLE__
    char brand[256] = "";
    size_t n = sizeof brand;
    sysctlbyname("machdep.cpu.brand_string", brand, &n, NULL, 0);
    printf("RESULT cpu %s\n", brand);
    uint64_t mem = 0;
    n = sizeof mem;
    sysctlbyname("hw.memsize", &mem, &n, NULL, 0);
    printf("RESULT memory %llu MB\n", (unsigned long long)(mem >> 20));
#endif
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *t = argc > 1 ? argv[1] : "";
    if (!strcmp(t, "exec")) return t_exec();
    if (!strcmp(t, "jit")) return t_jit();
    if (!strcmp(t, "tpidr")) return t_tpidr();
    if (!strcmp(t, "x18")) return t_x18();
    if (!strcmp(t, "info")) return t_info();
    fprintf(stderr, "usage: lxl-probe exec|jit|tpidr|x18|info\n");
    return 2;
}
