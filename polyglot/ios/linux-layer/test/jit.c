/* JIT memory as the JVM uses it: a PROT_NONE reservation, part of it committed write+exec with MAP_FIXED, code
 * written where it runs (memcpy, single stores, every store kind lxl emulates, atomics, memset), run on another
 * thread while it is patched, and many single instruction writes timed (what the JVM's assembler does).
 * Also HotSpot's code cache commits (64 KB steps, a store over two of them, uncommit and commit again) and its
 * start check (mprotect to write+exec). Under lxl the region is executable and written through an alias
 * (src/jit.c). Prints "jit: ok". */
#define _GNU_SOURCE
#include <pthread.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); bad = 1; } } while (0)
typedef int (*fn)(void);
static uint32_t movw0(unsigned v) { return 0x52800000u | (v << 5); }   /* movz w0, #v */
#define RET 0xD65F03C0u
static void flush(void *p, size_t n) { __builtin___clear_cache((char *)p, (char *)p + n); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* every store kind into code memory; round: which call (values differ) */
static void kinds(uint8_t *d, uint64_t v, uint64_t w, int round) {
    char what[64];
    memset(d, 0, 512);
    __asm__ volatile("strb %w1, [%0]\n\tstrh %w1, [%0, #2]\n\tstr %w1, [%0, #4]\n\tstr %1, [%0, #8]\n\tstp %1, %1, [%0, #16]"
                     :: "r"(d), "r"(w) : "memory");
    snprintf(what, sizeof what, "strb/strh/str/stp (round %d)", round);
    CHECK(d[0] == (uint8_t)w && *(uint16_t *)(d + 2) == (uint16_t)w && *(uint32_t *)(d + 4) == (uint32_t)w &&
          *(uint64_t *)(d + 8) == w && *(uint64_t *)(d + 16) == w && *(uint64_t *)(d + 24) == w, what);
    uint8_t *p = d + 64;
    __asm__ volatile("stp %1, %1, [%0, #16]!\n\tstr %2, [%0], #8\n\tstur %2, [%0, #23]" : "+r"(p) : "r"(v), "r"(w) : "memory");
    snprintf(what, sizeof what, "pre/post-index (base written back), unscaled (round %d)", round);
    CHECK(p == d + 88 && *(uint64_t *)(d + 80) == w && *(uint64_t *)(d + 88) == v && *(uint64_t *)(d + 111) == w, what);
    uint64_t idx = 37;
    __asm__ volatile("str %w1, [%0, %2, lsl #2]" :: "r"(d), "r"((uint32_t)v), "r"(idx) : "memory");
    snprintf(what, sizeof what, "register-offset store (round %d)", round);
    CHECK(*(uint32_t *)(d + 148) == (uint32_t)v, what);
    uint8_t q[32];
    for (int i = 0; i < 32; i++) q[i] = (uint8_t)(i * 7 + 1 + round);
    __asm__ volatile("ldp q0, q1, [%1]\n\tstr q0, [%0, #256]\n\tstp q0, q1, [%0, #288]\n\tstr d1, [%0, #320]"
                     :: "r"(d), "r"(q) : "v0", "v1", "memory");
    snprintf(what, sizeof what, "SIMD stores (q, stp q, d) (round %d)", round);
    CHECK(!memcmp(d + 256, q, 16) && !memcmp(d + 288, q, 32) && !memcmp(d + 320, q + 16, 8), what);
    __asm__ volatile("stlr %1, [%0]" :: "r"(d + 400), "r"(v) : "memory");
    snprintf(what, sizeof what, "store-release (round %d)", round);
    CHECK(*(uint64_t *)(d + 400) == v, what);
    /* the registers a stub uses itself (x16, x17, x30) as base and data, flags kept across the store */
    uint64_t f0, f1;
    __asm__ volatile("mov x16, %2\n\tmov x17, %3\n\tmov x9, x30\n\tmov x30, %4\n\tcmp x16, x16\n\t"
                     "stp x17, x30, [x16]\n\tstr x30, [x16, #16]\n\tmrs %0, nzcv\n\tmov x30, x9\n\tmov %1, x16"
                     : "=r"(f0), "=r"(f1) : "r"(d + 432), "r"(v), "r"(w) : "x9", "x16", "x17", "x30", "memory", "cc");
    snprintf(what, sizeof what, "x16/x17/x30 as base and data, flags kept (round %d)", round);
    CHECK(*(uint64_t *)(d + 432) == v && *(uint64_t *)(d + 440) == w && *(uint64_t *)(d + 448) == w &&
          f1 == (uint64_t)(uintptr_t)(d + 432) && (f0 & 0x40000000u), what);
}

/* several threads store through the same instruction at once: one thread's fault turns the place into a branch
 * to a stub while others are faulting there (lxl then emulates the instruction the place had) */
static __attribute__((noinline)) void put32(uint32_t *p, uint32_t v) { __asm__ volatile("str %w1, [%0]" :: "r"(p), "r"(v) : "memory"); }
static uint32_t *together;
static volatile int go;
static void *storer(void *a) {
    long k = (long)(intptr_t)a;
    while (!go) { }
    for (uint32_t i = 1; i <= 20000; i++) put32(together + k * 16, i);
    return NULL;
}

static volatile uint32_t *hot;
static volatile int stop, last;
static void *runner(void *a) {
    (void)a;
    long n = 0;
    while (!stop) { int r = ((fn)(uintptr_t)hot)(); if (r != 1 && r != 2) { last = -r; return NULL; } last = r; n++; }
    return (void *)n;
}

/* a JVM's code cache in a child program: a 48 MB no-access reservation, 64 KB committed write+exec at 1 MB into
 * it, which must be zeros (lxl keeps the reservation with its regions for the next program in TXM mode, and a
 * commit there zeroes it), then code written there runs. Prints the reservation's address. */
static int child(void) {
    /* a write+exec page mapped anywhere, made write+exec again, given back (TXM: lxl keeps it as a spare) */
    void *pax = mmap(NULL, 4096, PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pax == MAP_FAILED || mprotect(pax, 4096, PROT_WRITE | PROT_EXEC) != 0) { printf("child: write+exec page failed\n"); return 1; }
    munmap(pax, 4096);
    /* a small code page right after: in TXM mode lxl hands back that page (a spare); code must run in it */
    uint32_t *small = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (small == MAP_FAILED) { printf("child: small page failed\n"); return 1; }
    small[0] = 0x52800120u;   /* mov w0, #9 */
    small[1] = 0xD65F03C0u;   /* ret */
    __builtin___clear_cache((char *)small, (char *)(small + 2));
    if (((int (*)(void))(uintptr_t)small)() != 9) { printf("child: code in the small page failed\n"); return 1; }
    munmap(small, 4096);
    uint8_t *rv = mmap(NULL, 48u << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (rv == MAP_FAILED) { printf("child: no reservation\n"); return 1; }
    uint32_t *c = mmap(rv + (1u << 20), 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if ((uint8_t *)c != rv + (1u << 20)) { printf("child: no commit\n"); return 1; }
    int zero = 1;
    for (int i = 0; i < 16384; i++) zero &= c[i] == 0;
    c[0] = movw0(7);
    c[1] = RET;
    flush(c, 8);
    int r = ((fn)(uintptr_t)c)();
    printf("child: reservation %p, zeros %d, code %d, page %p\n", (void *)rv, zero, r, pax);
    return zero && r == 7 ? 0 : 1;
}

/* runs this program as a child (posix_spawn: a program of its own, like each JVM); its reservation address */
static uintptr_t run_child(const char *self, int *ok, uintptr_t *page) {
    int pfd[2];
    if (pipe(pfd) != 0) { *ok = 0; return 0; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    char *const av[] = { (char *)self, "child", NULL };
    extern char **environ;
    pid_t pid;
    if (posix_spawn(&pid, self, &fa, NULL, av, environ) != 0) { *ok = 0; return 0; }
    close(pfd[1]);
    char buf[256] = "";
    ssize_t n = read(pfd[0], buf, sizeof buf - 1);
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    void *at = NULL, *pg = NULL;
    int zero = 0, r = 0;
    *ok = n > 0 && sscanf(buf, "child: reservation %p, zeros %d, code %d, page %p", &at, &zero, &r, &pg) == 4 && zero && r == 7 &&
          WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (!*ok) printf("child said: %s\n", buf);
    *page = (uintptr_t)pg;
    return (uintptr_t)at;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) return child();
    size_t sz = 1 << 20;
    uint8_t *res = mmap(NULL, 4 * sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    uint8_t *code = mmap(res + sz, sz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(code == res + sz, "commit write+exec at a fixed address in a reservation");
    if (code != res + sz) return 1;

    uint32_t prog[2] = { movw0(42), RET };
    memcpy(code, prog, 8);
    flush(code, 8);
    CHECK(((fn)(uintptr_t)code)() == 42, "memcpy'd code runs");
    ((volatile uint32_t *)code)[0] = movw0(7);
    flush(code, 4);
    CHECK(((fn)(uintptr_t)code)() == 7, "code patched with a 32-bit store runs");

    /* every store kind, three times: lxl replaces a store place by a stub after its first store into JIT memory
     * (TXM mode), so the second and third round go through the stubs */
    for (int round = 0; round < 3; round++) kinds(code + 4096, 0xa1b2c3d4e5f60718ull + round, 0x1122334455667788ull ^ ((uint64_t)round << 40), round);
    uint8_t *d = code + 4096;
    uint64_t v = 0xa1b2c3d4e5f60718ull, w = 0x1122334455667788ull;
    /* atomics on code memory (exclusive loads/stores or LSE, as the compiler picks) */
    uint32_t *a = (uint32_t *)(d + 512);
    *a = 5;
    uint32_t expect = 5;
    CHECK(__atomic_compare_exchange_n(a, &expect, 9, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && *a == 9, "compare-and-swap");
    expect = 5;
    CHECK(!__atomic_compare_exchange_n(a, &expect, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && expect == 9 && *a == 9, "failing compare-and-swap");
    CHECK(__atomic_fetch_add(a, 3, __ATOMIC_SEQ_CST) == 9 && *a == 12, "fetch-add");
    CHECK(__atomic_exchange_n(a, 77, __ATOMIC_SEQ_CST) == 12 && *a == 77, "exchange");

    /* memset/memcpy of larger blocks (glibc: SIMD stores, dc zva for zeros) */
    memset(code + 65536, 0xab, 65536);
    int ok = 1;
    for (int i = 0; i < 65536; i++) ok &= code[65536 + i] == 0xab;
    memset(code + 65536 + 100, 0, 60000);
    for (int i = 0; i < 65536; i++) ok &= code[65536 + i] == (i >= 100 && i < 60100 ? 0 : 0xab);
    CHECK(ok, "memset of 64 KB and zeroing 60000 bytes");

    /* another thread runs the code while it is patched between "return 1" and "return 2" */
    hot = (volatile uint32_t *)(code + 8192);
    hot[0] = movw0(1);
    hot[1] = RET;
    flush((void *)hot, 8);
    pthread_t t;
    pthread_create(&t, NULL, runner, NULL);
    for (int i = 0; i < 2000; i++) { hot[0] = movw0(1 + (i & 1)); flush((void *)hot, 4); }
    stop = 1;
    void *runs;
    pthread_join(t, &runs);
    CHECK(last == 1 || last == 2, "code patched while another thread runs it");

    together = (uint32_t *)(code + 12288);
    pthread_t ts[4];
    for (long k = 0; k < 4; k++) pthread_create(&ts[k], NULL, storer, (void *)(intptr_t)k);
    go = 1;
    for (int k = 0; k < 4; k++) pthread_join(ts[k], NULL);
    CHECK(together[0] == 20000 && together[16] == 20000 && together[32] == 20000 && together[48] == 20000,
          "4 threads storing through the same instruction at once");

    /* an assembler's way: one instruction at a time */
    double t0 = now();
    uint32_t *e = (uint32_t *)(code + 131072);
    int n = 100000;
    for (int i = 0; i < n; i++) ((volatile uint32_t *)e)[i] = (i & 1) ? RET : movw0((unsigned)(i & 0xfff));
    flush(e, 4u * n);
    double t1 = now();
    CHECK(((fn)(uintptr_t)(e + 2468))() == 2468, "generated function runs");

    /* HotSpot's way: commits of 64 KB one after another in a big reservation (lxl grows a region ahead), a
     * 16-byte store over the boundary of two commits, an uncommit (PROT_NONE over it) and a commit again (zeros) */
    size_t big = 16u << 20;
    uint8_t *rv = mmap(NULL, big, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    int okc = 1;
    for (int i = 0; i < 8; i++)
        okc &= mmap(rv + i * 65536, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == rv + i * 65536;
    CHECK(okc, "8 commits of 64 KB in a 16 MB reservation");
    uint8_t *edge = rv + 65536 - 8;
    __asm__ volatile("stp %1, %2, [%0]" :: "r"(edge), "r"(v), "r"(w) : "memory");
    CHECK(*(uint64_t *)edge == v && *(uint64_t *)(edge + 8) == w, "a 16-byte store over the boundary of two commits");
    memset(rv + 131072, 0x5a, 65536);
    CHECK(mmap(rv + 131072, 65536, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == rv + 131072, "uncommit");
    CHECK(mmap(rv + 131072, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == rv + 131072 &&
          rv[131072] == 0 && rv[131072 + 65535] == 0, "commit again: zeros");
    uint32_t *g = (uint32_t *)(rv + 7 * 65536);
    g[0] = movw0(99);
    g[1] = RET;
    flush(g, 8);
    CHECK(((fn)(uintptr_t)g)() == 99, "code in the last commit runs");
    CHECK(munmap(rv, big) == 0, "munmap of the reservation");

    /* HotSpot's start check: an ordinary page made write+exec with mprotect keeps what it held, and runs */
    uint32_t *pm = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pm[0] = movw0(55);
    pm[1] = RET;
    CHECK(mprotect(pm, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) == 0, "mprotect to write+exec");
    flush(pm, 8);
    CHECK(((fn)(uintptr_t)pm)() == 55, "and the code in it runs");
    pm[0] = movw0(56);
    flush(pm, 4);
    CHECK(((fn)(uintptr_t)pm)() == 56, "and can be patched");
    CHECK(munmap(pm, 4096) == 0, "munmap of it");

    CHECK(munmap(code, sz) == 0, "munmap");
    uint8_t *again = mmap(code, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(again == code, "plain memory mapped where the code was");
    if (again == code) { again[5] = 3; CHECK(again[5] == 3 && again[4] == 0, "and it is ordinary memory"); }

    /* two programs one after the other, each with a code cache (two JVM runs) */
    int ok1, ok2;
    uintptr_t pg1 = 0, pg2 = 0, at1 = run_child(argv[0], &ok1, &pg1), at2 = run_child(argv[0], &ok2, &pg2);
    CHECK(ok1 && ok2, "two programs one after the other, each with a code cache: zeros where committed, code runs");

    if (!bad) printf("jit: ok (%d single stores in %.2f s, %.1f us each; the other thread ran the code %ld times; "
                     "second program's code cache %s)\n", n, t1 - t0, (t1 - t0) * 1e6 / n, (long)(intptr_t)runs,
                     at1 && at1 == at2 && pg1 == pg2 ? "and write+exec page at the same addresses (kept)" : "elsewhere");
    return bad;
}
