/* JIT memory as the JVM uses it: a PROT_NONE reservation, part of it committed write+exec with MAP_FIXED, code
 * written where it runs (memcpy, single stores, every store kind lxl emulates, atomics, memset), run on another
 * thread while it is patched, and many single instruction writes timed (what the JVM's assembler does).
 * Under lxl the region is executable and written through an alias (src/jit.c). Prints "jit: ok". */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

static int bad;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); bad = 1; } } while (0)
typedef int (*fn)(void);
static uint32_t movw0(unsigned v) { return 0x52800000u | (v << 5); }   /* movz w0, #v */
#define RET 0xD65F03C0u
static void flush(void *p, size_t n) { __builtin___clear_cache((char *)p, (char *)p + n); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static volatile uint32_t *hot;
static volatile int stop, last;
static void *runner(void *a) {
    (void)a;
    long n = 0;
    while (!stop) { int r = ((fn)(uintptr_t)hot)(); if (r != 1 && r != 2) { last = -r; return NULL; } last = r; n++; }
    return (void *)n;
}

int main(void) {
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

    /* every store kind */
    uint8_t *d = code + 4096;
    uint64_t v = 0xa1b2c3d4e5f60718ull, w = 0x1122334455667788ull;
    __asm__ volatile("strb %w1, [%0]\n\tstrh %w1, [%0, #2]\n\tstr %w1, [%0, #4]\n\tstr %1, [%0, #8]\n\tstp %1, %1, [%0, #16]"
                     :: "r"(d), "r"(w) : "memory");
    CHECK(d[0] == 0x88 && *(uint16_t *)(d + 2) == 0x7788 && *(uint32_t *)(d + 4) == 0x55667788u &&
          *(uint64_t *)(d + 8) == w && *(uint64_t *)(d + 16) == w && *(uint64_t *)(d + 24) == w, "strb/strh/str/stp");
    uint8_t *p = d + 64;
    __asm__ volatile("stp %1, %1, [%0, #16]!\n\tstr %2, [%0], #8\n\tstur %2, [%0, #23]" : "+r"(p) : "r"(v), "r"(w) : "memory");
    CHECK(p == d + 88 && *(uint64_t *)(d + 80) == w && *(uint64_t *)(d + 88) == v && *(uint64_t *)(d + 111) == w,
          "pre-index, post-index (base written back) and unscaled stores");
    uint64_t idx = 37;
    __asm__ volatile("str %w1, [%0, %2, lsl #2]" :: "r"(d), "r"(0xdeadbeefu), "r"(idx) : "memory");
    CHECK(*(uint32_t *)(d + 148) == 0xdeadbeefu, "register-offset store");
    uint8_t q[32];
    for (int i = 0; i < 32; i++) q[i] = (uint8_t)(i * 7 + 1);
    __asm__ volatile("ldp q0, q1, [%1]\n\tstr q0, [%0, #256]\n\tstp q0, q1, [%0, #288]\n\tstr d1, [%0, #320]"
                     :: "r"(d), "r"(q) : "v0", "v1", "memory");
    CHECK(!memcmp(d + 256, q, 16) && !memcmp(d + 288, q, 32) && !memcmp(d + 320, q + 16, 8), "SIMD stores (q, stp q, d)");
    __asm__ volatile("stlr %1, [%0]" :: "r"(d + 400), "r"(v) : "memory");
    CHECK(*(uint64_t *)(d + 400) == v, "store-release");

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

    /* an assembler's way: one instruction at a time */
    double t0 = now();
    uint32_t *e = (uint32_t *)(code + 131072);
    int n = 100000;
    for (int i = 0; i < n; i++) ((volatile uint32_t *)e)[i] = (i & 1) ? RET : movw0((unsigned)(i & 0xfff));
    flush(e, 4u * n);
    double t1 = now();
    CHECK(((fn)(uintptr_t)(e + 2468))() == 2468, "generated function runs");

    CHECK(munmap(code, sz) == 0, "munmap");
    uint8_t *again = mmap(code, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(again == code, "plain memory mapped where the code was");
    if (again == code) { again[5] = 3; CHECK(again[5] == 3 && again[4] == 0, "and it is ordinary memory"); }

    if (!bad) printf("jit: ok (%d single stores in %.2f s, %.1f us each; the other thread ran the code %ld times)\n",
                     n, t1 - t0, (t1 - t0) * 1e6 / n, (long)(intptr_t)runs);
    return bad;
}
