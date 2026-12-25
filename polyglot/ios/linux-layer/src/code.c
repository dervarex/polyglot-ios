/* Making Linux arm64 code runnable on Apple hosts. Instructions that cannot run as they are get replaced by a
 * branch (`b stub`, reach +-128 MB) to a stub that does their work and branches back:
 *
 *  svc #0               Linux system call -> lxl_svc_entry (saves everything, calls lxl_syscall)
 *  mrs/msr tpidr_el0    the thread pointer: macOS/iOS keep the CPU number there, so the program's value lives
 *                       in a per-thread slot (TSLOT)
 *  anything using x18   Apple clears x18 on thread switches and exceptions (probe: always after a sleep; rustc
 *                       crashed at `ldr q7, [x18, #0x1d0]` with x18 = 0). Its value lives in a per-thread slot
 *                       (XSLOT); the instruction runs with a free register S in place of x18:
 *                         stur xS, [sp,#-256] ; stur xR, [sp,#-248] ; xR = slot base ; ldr xS, [xR,#XSLOT]
 *                         <instruction with S for x18> ; str xS, [xR,#XSLOT] ; ldur xR,.. ; ldur xS,.. ; b back
 *                       sp does not move (the instruction may use sp); nothing touches the flags. Which bits are
 *                       register fields is checked with Capstone: a field is swapped only if the disassembly then
 *                       reads the same with xS/wS for x18/w18. PC-relative forms (adr, adrp, ldr literal, cbz, tbz,
 *                       br/blr) are rebuilt by hand.
 *
 * Slot base: Apple: TPIDRRO_EL0 & ~7 (the thread's TSD, slots = pthread keys; checked at start).
 *            Linux test build: the host's TPIDR_EL0 (slots = __thread variables). */
#ifndef __APPLE__
#define _GNU_SOURCE   /* memfd_create (LXL_FAKE_TXM) */
#endif
#include "lxl.h"
#include "elf64.h"
#include <capstone/capstone.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>

/* __builtin___clear_cache calls this; macOS has it in its compiler runtime, iOS does not */
void __clear_cache(void *start, void *end) {
    size_t n = (size_t)((char *)end - (char *)start);
    sys_dcache_flush(start, n);
    sys_icache_invalidate(start, n);
}
#endif

#define SVC0 0xD4000001u
#define MRS_TPIDR 0xD53BD040u   /* | Rt */
#define MSR_TPIDR 0xD51BD040u   /* | Rt */
#define REACH (120ull << 20)
#define POOL_NEW (4u << 20)

/* ---- per-thread slots ---- */
static uint32_t tslot_off, xslot_off;
#ifdef __APPLE__
static pthread_key_t tslot_key, xslot_key;
static uint64_t slot_base(void) { uint64_t v; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v)); return v & ~7ull; }
void lxl_set_guest_tp(uint64_t v) { pthread_setspecific(tslot_key, (void *)(uintptr_t)v); }
uint64_t lxl_get_guest_tp(void) { return (uint64_t)(uintptr_t)pthread_getspecific(tslot_key); }
void lxl_set_guest_x18(uint64_t v) { pthread_setspecific(xslot_key, (void *)(uintptr_t)v); }
uint64_t lxl_get_guest_x18(void) { return (uint64_t)(uintptr_t)pthread_getspecific(xslot_key); }
#else
static __thread uint64_t tslot_value, xslot_value;
static uint64_t slot_base(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
void lxl_set_guest_tp(uint64_t v) { tslot_value = v; }
uint64_t lxl_get_guest_tp(void) { return tslot_value; }
void lxl_set_guest_x18(uint64_t v) { xslot_value = v; }
uint64_t lxl_get_guest_x18(void) { return xslot_value; }
#endif

static csh cs;
static long n_svc, n_tp, n_x18, n_x18_skipped, n_brk, n_regions, n_outside;
static uint64_t region_lo, region_hi, region_bytes;
static long n_reused;   /* library spans reused (TXM) */

static int check_slot(const char *what, uint32_t off, void (*set)(uint64_t)) {
    if (off % 8 || off >= 32768) { lxl_log("%s slot offset %u not usable", what, off); return -1; }
    set(0x5a5a1234abcd0000ull);
    uint64_t seen = *(volatile uint64_t *)(uintptr_t)(slot_base() + off);
    set(0);
    if (seen != 0x5a5a1234abcd0000ull) {
        lxl_log("the %s slot is not where expected (read %#llx): this system lays out thread data differently",
                what, (unsigned long long)seen);
        return -1;
    }
    return 0;
}

int code_init(void) {   /* 0 ok, -1 (logged) */
    static int done;
    if (done) return done > 0 ? 0 : -1;
    done = -1;
#ifdef __APPLE__
    if (pthread_key_create(&tslot_key, NULL) || pthread_key_create(&xslot_key, NULL)) { lxl_log("pthread_key_create failed"); return -1; }
    tslot_off = (uint32_t)tslot_key * 8;
    xslot_off = (uint32_t)xslot_key * 8;
#else
    tslot_off = (uint32_t)((uint64_t)(uintptr_t)&tslot_value - slot_base());
    xslot_off = (uint32_t)((uint64_t)(uintptr_t)&xslot_value - slot_base());
#endif
    if (check_slot("thread pointer", tslot_off, lxl_set_guest_tp) || check_slot("x18", xslot_off, lxl_set_guest_x18)) return -1;
#if CS_API_MAJOR >= 6
    if (cs_open(CS_ARCH_AARCH64, CS_MODE_LITTLE_ENDIAN, &cs) != CS_ERR_OK) { lxl_log("capstone: cs_open failed"); return -1; }
#else
    if (cs_open(CS_ARCH_ARM64, CS_MODE_ARM, &cs) != CS_ERR_OK) { lxl_log("capstone: cs_open failed"); return -1; }
#endif
    done = 1;
    return 0;
}

/* ---- code memory from a debugger (iOS 26+ on chips with TXM): StikDebug's universal.js answers
 * `brk #0xf00d` (x16 = 1, x0 = 0, x1 = size) with the address of an executable region it prepared (it writes
 * one byte into every 16 KB page). The region stays read+exec; code is written through a second, writable
 * mapping of the same memory (vm_remap). Each loaded library gets its own region with stub pools around it.
 * LXL_FAKE_TXM=1 imitates this without a debugger (an RX mapping plus an alias), to test the rest. ---- */
/* one lock for loading and patching: several processes may load libraries at the same time */
static pthread_mutex_t big;
static pthread_once_t big_once = PTHREAD_ONCE_INIT;
static void big_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&big, &a);
    pthread_mutexattr_destroy(&a);
}
static void lk(void) { pthread_once(&big_once, big_init); pthread_mutex_lock(&big); }
static void ul(void) { pthread_mutex_unlock(&big); }

/* a library's "x18 left as it is" notes only the first time it is loaded (every process loads libcrypt...) */
static int first_warning(const char *name) {
    static char seen[64][128];
    static int nseen;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    int fresh = 1;
    for (int i = 0; i < nseen; i++) if (!strncmp(seen[i], name, 127)) { fresh = 0; break; }
    if (fresh && nseen < 64) snprintf(seen[nseen++], 128, "%s", name);
    pthread_mutex_unlock(&m);
    return fresh;
}

struct arena { uint8_t *rx, *rw; size_t size; };
static struct arena arenas[512];
static int narenas;
static int txm, fake_txm;
static double txm_seconds;   /* time spent waiting for the debugger */

void code_set_txm(int on) { txm = on; fake_txm = on && getenv("LXL_FAKE_TXM") != NULL; }
int code_txm(void) { return txm; }
double code_txm_seconds(void) { return txm_seconds; }

static struct arena *arena_of(const void *p, size_t len) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    for (int i = 0; i < narenas; i++) {
        uint64_t lo = (uint64_t)(uintptr_t)arenas[i].rx;
        if (a >= lo && a + len <= lo + arenas[i].size) return &arenas[i];
    }
    return NULL;
}
int code_in_arena(const void *p, size_t len) { return arena_of(p, len) != NULL; }

/* where to write so that the code at p changes */
static void *wp(void *p) {
    struct arena *a = arena_of(p, 1);
    return a ? a->rw + ((uint8_t *)p - a->rx) : p;
}

__attribute__((unused)) static int usable_region(uint64_t v) {   /* an unanswered request leaves odd values in x0 */
    return v && v != ~0ull && v != 0x690000e0ull && v != 0xcccccccc690000e0ull && !(v & 0x3FFF);
}

#ifdef __APPLE__
#include <sys/sysctl.h>
#ifndef P_TRACED
#define P_TRACED 0x00000800
#endif
extern uint64_t lxl_jit26_prepare(uint64_t addr, uint64_t len);

static int traced_now(void) {   /* -1: unknown */
    struct kinfo_proc kp;
    size_t n = sizeof kp;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    if (sysctl(mib, 4, &kp, &n, NULL, 0) != 0 || n == 0) return -1;
    return (kp.kp_proc.p_flag & P_TRACED) != 0;
}

/* a brk #0xf00d with nobody to answer it is a SIGTRAP: ask only while the debugger is still there */
static int debugger_gone(void) {
    static int seen;
    int t = traced_now();
    if (t == 1) seen = 1;
    if (seen && t == 0) {
        static int told;
        if (!told++) lxl_log("the debugger is gone (StikDebug's script ended): no more code memory in this launch");
        return 1;
    }
    return 0;
}
#endif

/* An executable region of size bytes and a writable alias; NULL if that failed. at = NULL: the debugger picks the
 * place; else at must be our own memory (a reservation), which becomes read+exec and is prepared there. The
 * debugger's own regions cannot be replaced by other mappings afterwards (iOS: mmap MAP_FIXED over one gives
 * EPERM), so library data must never be inside one. */
static uint8_t *region(uint8_t *at, size_t size, uint8_t **alias, int fake);
uint8_t *code_txm_region(uint8_t *at, size_t size, uint8_t **alias) { return region(at, size, alias, fake_txm); }

/* the same for JIT memory, in every mode: the debugger's region in TXM mode, else an RX mapping and an alias as
 * LXL_FAKE_TXM makes them (so JIT memory behaves the same on Linux, macOS and the iPad) */
uint8_t *code_dual_map(uint8_t *at, size_t size, uint8_t **alias) { return region(at, size, alias, txm ? fake_txm : 1); }

static uint8_t *region(uint8_t *at, size_t size, uint8_t **alias, int fake) {
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint8_t *rx = NULL, *rw = NULL;
    int fixed = at ? MAP_FIXED : 0;
    if (fake) {
#ifdef __APPLE__
        void *m = mmap(at, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON | fixed, -1, 0);
        if (m != MAP_FAILED) rx = m;
#else
        int fd = memfd_create("lxl-arena", 0);
        if (fd >= 0 && ftruncate(fd, (off_t)size) == 0) {
            void *a = mmap(at, size, PROT_READ | PROT_EXEC, MAP_SHARED | fixed, fd, 0);
            void *b = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (a != MAP_FAILED && b != MAP_FAILED) { rx = a; rw = b; }
        }
        if (fd >= 0) close(fd);
#endif
    } else {
#ifdef __APPLE__
        if (debugger_gone()) at = NULL, size = 0;
        else if (at && mmap(at, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
            lxl_log("cannot make %zu bytes at %p read+exec for the debugger: %s", size, at, strerror(errno));
            at = NULL, size = 0;
        }
        for (int i = 0; i < 3 && !rx && size; i++) {
            if (lxl_log_exec) lxl_log("asking the debugger for %zu KB of code memory at %p", size >> 10, at);   /* (the last line if it never answers) */
            uint64_t v = lxl_jit26_prepare((uint64_t)(uintptr_t)at, size);
            if (usable_region(v) && (!at || v == (uint64_t)(uintptr_t)at)) rx = (uint8_t *)(uintptr_t)v;
            else { lxl_log("debugger answered %#llx for %zu bytes of code memory at %p", (unsigned long long)v, size, at); usleep(50000); }
        }
#endif
    }
#ifdef __APPLE__
    if (rx && !rw) {
        vm_address_t a = 0;
        vm_prot_t cur, max;
        kern_return_t k = vm_remap(mach_task_self(), &a, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)rx,
                                   FALSE, &cur, &max, VM_INHERIT_NONE);
        if (k == KERN_SUCCESS && vm_protect(mach_task_self(), a, size, FALSE, VM_PROT_READ | VM_PROT_WRITE) == KERN_SUCCESS)
            rw = (uint8_t *)a;
        else {
            lxl_log("no writable alias for code memory (vm_remap %d, max protection %d)", k, k == KERN_SUCCESS ? max : -1);
            if (k == KERN_SUCCESS) vm_deallocate(mach_task_self(), a, size);
        }
    }
#endif
    if (fake && rx && rw)   /* like the debugger: one byte into every page */
        for (size_t o = 0; o < size; o += 16384) ((volatile uint8_t *)rw)[o] = 0x69;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double took = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    txm_seconds += took;
    if (!fake && took > 0.5)   /* (usually ~15 ms; the whole app stands still while the debugger works) */
        lxl_log("the debugger took %.1f s for %zu KB of code memory at %p", took, size >> 10, rx ? (void *)rx : (void *)at);
    if (!rx || !rw) return NULL;   /* (an RX region without alias is useless; it stays mapped) */
    if (alias) *alias = rw;
    return rx;
}

static uint8_t *arena_new(uint8_t *at, size_t size) {
    if (narenas == 512) { lxl_log("more than 512 code regions"); return NULL; }
    uint8_t *rw, *rx = code_txm_region(at, size, &rw);
    if (!rx) return NULL;
    arenas[narenas++] = (struct arena){ rx, rw, size };
    n_regions++;
    region_bytes += size;
    uint64_t lo = (uint64_t)(uintptr_t)rx, hi = lo + size;
    if (!region_lo || lo < region_lo) region_lo = lo;
    if (hi > region_hi) region_hi = hi;
    if (lxl_trace || getenv("LXL_STATS")) lxl_log("code memory %p-%p (%zu KB), writable at %p", rx, rx + size, size >> 10, rw);
    return rx;
}

long code_count(void) { return n_svc + n_tp + n_x18; }
void code_stats(long *svc, long *tp, long *x18, long *x18_skipped) { *svc = n_svc; *tp = n_tp; *x18 = n_x18; *x18_skipped = n_x18_skipped; }

/* ---- objects (for crash reports) ---- */
struct object { char name[96]; uint64_t lo, hi; int owner; };
static struct object objects[512];
static int nobjects;

void code_note_object(const char *name, uint64_t lo, uint64_t hi) {
    lk();
    if (nobjects < 512) {
        const char *base = strrchr(name, '/');
        snprintf(objects[nobjects].name, sizeof objects[0].name, "%s", base ? base + 1 : name);
        objects[nobjects].lo = lo;
        objects[nobjects].hi = hi;
        objects[nobjects].owner = sys_mm_id();
        nobjects++;
    }
    ul();
}

const char *code_object_of(uint64_t addr, uint64_t *off) {
    for (int i = nobjects - 1; i >= 0; i--)
        if (addr >= objects[i].lo && addr < objects[i].hi) { *off = addr - objects[i].lo; return objects[i].name; }
    return NULL;
}

/* ---- stub pools: written during one code_patch, then executable and never written again (other threads
 * may run stubs in them) ---- */
struct pool { uint8_t *lo; size_t size, used; int state, down, owner; };   /* state 0 reserved, 1 writable, 2 sealed;
                                                                       down: filled from the top (before an image) */
static struct pool pools[1024];
static int npools;
static uint64_t gone_pool_size, gone_pool_used;   /* pools of memory spaces already given back (stats) */

void code_txm_stats(struct code_txm_stats *t) {
    t->regions = n_regions;
    t->brks = n_brk;
    t->lo = region_lo;
    t->hi = region_hi;
    t->bytes = region_bytes;
    t->reused = n_reused;
    t->pool_size = gone_pool_size;
    t->pool_used = gone_pool_used;
    for (int i = 0; i < npools; i++) { t->pool_size += pools[i].size; t->pool_used += pools[i].used; }
}

void code_pool(uint8_t *lo, size_t size, int down) {
    if (npools < 1024) pools[npools++] = (struct pool){ lo, size, 0, txm ? 1 : 0, down, sys_mm_id() };   /* arenas: always writable (alias) */
}

/* ---- spans kept across programs (TXM) ----
 * iOS never gives the address range of a debugger region back (munmap succeeds, the range stays taken and nothing
 * can be mapped over it), so each library's span is kept after its program ended, data parts emptied, and given
 * to the next load of the same file: same addresses, same code regions, nothing new to prepare. */
struct span { uint64_t key[3]; uint8_t *lo; size_t total, len, pool; int in_use, owner; };
static struct span spans[256];
static int nspans;
#define CODE_HIGH 0x1000000000ull   /* the iPad's code at 0x70_0000_0000 faulted on its first instruction */

static int file_key(int fd, uint64_t k[3]) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) return 0;
    k[0] = (uint64_t)st.st_dev;
    k[1] = (uint64_t)st.st_ino;
    k[2] = (uint64_t)st.st_size ^ ((uint64_t)st.st_mtime << 24);
    return 1;
}

int code_in_span(const void *p, size_t len) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    for (int i = 0; i < nspans; i++) {
        uint64_t lo = (uint64_t)(uintptr_t)spans[i].lo;
        if (a >= lo && a + len <= lo + spans[i].total) return 1;
    }
    return 0;
}

int code_overlaps_arena(const void *p, size_t len) {
    uint64_t a = (uint64_t)(uintptr_t)p;
    for (int i = 0; i < narenas; i++) {
        uint64_t lo = (uint64_t)(uintptr_t)arenas[i].rx;
        if (a < lo + arenas[i].size && lo < a + len) return 1;
    }
    return 0;
}

/* mmap(MAP_FIXED) over [p, p+len) except where code regions are (they cannot be replaced; whatever would have
 * been there is code that code_map_file writes into them) */
int code_map_around(void *p0, size_t len, int prot, int flags, int fd, uint64_t off) {
    uint8_t *p = p0, *end = p + len;
    while (p < end) {
        struct arena *a = arena_of(p, 1);
        if (a) { p = a->rx + a->size; continue; }
        uint8_t *q = p;
        while (q < end && !arena_of(q, 1)) q += lxl_page;   /* (regions are page-aligned) */
        if (q > end) q = end;
        if (mmap(p, (size_t)(q - p), prot, flags | MAP_FIXED, fd, (off_t)(off + (uint64_t)(p - (uint8_t *)p0))) == MAP_FAILED)
            return -1;
        p = q;
    }
    return 0;
}

/* empty the data parts of a span (everything but its code regions): reserved again, no hole for others to take */
static void span_wipe(struct span *s) {
    if (code_map_around(s->lo, s->total, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != 0)
        lxl_log("cannot empty %p (+%zu MB) for the next program: %s", s->lo, s->total >> 20, strerror(errno));
    mem_untrack((uint64_t)(uintptr_t)s->lo, (uint64_t)(uintptr_t)(s->lo + s->total));
}

/* Address space for an image of len bytes with stub pools right before and after it; returns the image start.
 * fd: the file it is loaded from (TXM: a span of the same file is reused), or -1.
 * With TXM the pools are debugger-prepared code memory right away, and smaller: every page of it costs memory
 * and preparing time (stubs need about 1-2% of the code size); the image's code segments become code memory when loaded
 * (code_map_file), its data stays ordinary memory. */
static uint8_t *reserve(void *hint, size_t len, int fd);
uint8_t *code_reserve(void *hint, size_t len, int fd) {
    lk();
    uint8_t *r = reserve(hint, len, fd);
    ul();
    return r;
}

static uint8_t *reserve(void *hint, size_t len, int fd) {
    if (txm) {
        /* rustc 1.85: 2.3 MB of stubs for 209 MB of code memory with len/8 pools; len/32 leaves ~4x that */
        size_t pool = round_up(len / 32 < (512u << 10) ? (512u << 10) : len / 32 > (16u << 20) ? (16u << 20) : len / 32, 16384);
        len = round_up(len, 16384);
        uint64_t k[3];
        int keyed = file_key(fd, k);
        for (int i = 0; keyed && i < nspans; i++) {
            struct span *s = &spans[i];
            if (s->in_use || s->len != len || memcmp(s->key, k, sizeof k)) continue;
            s->in_use = 1;
            s->owner = sys_mm_id();
            n_reused++;
            code_pool(s->lo, s->pool, 1);
            code_pool(s->lo + s->pool + len, s->pool, 0);
            return s->lo + s->pool;
        }
        size_t total = pool + len + pool;
        uint8_t *r = mmap(NULL, total, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (r == MAP_FAILED) return NULL;
#ifdef __APPLE__
        if ((uint64_t)(uintptr_t)r + total > CODE_HIGH && !getenv("LXL_ALLOW_HIGH")) {
            munmap(r, total);
            lxl_log("no room for %zu MB of code below 64 GB (the system offered %p; code up there faulted on the iPad)",
                    total >> 20, r);
            errno = ENOMEM;
            return NULL;
        }
#endif
        if (!arena_new(r, pool) || !arena_new(r + pool + len, pool)) { errno = ENOMEM; return NULL; }
        if (nspans < 256) {
            spans[nspans] = (struct span){ { 0, 0, 0 }, r, total, len, pool, 1, sys_mm_id() };
            if (keyed) memcpy(spans[nspans].key, k, sizeof k);
            else spans[nspans].key[0] = ~0ull;   /* never matches */
            nspans++;
        } else lxl_log("more than 256 library spans: this one's address range is lost for good");
        code_pool(r, pool, 1);
        code_pool(r + pool + len, pool, 0);
        return r + pool;
    }
    size_t pool = round_up(len < (1u << 20) ? (1u << 20) : len > (64u << 20) ? (64u << 20) : len, lxl_page);
    uint8_t *r = mmap(hint ? (uint8_t *)hint - pool : NULL, pool + len + pool, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (r == MAP_FAILED) return NULL;
    mem_track((uint64_t)(uintptr_t)r, (uint64_t)(uintptr_t)r + pool + len + pool);
    code_pool(r, pool, 1);
    code_pool(r + pool + len, pool, 0);
    return r + pool;
}

static int reach(const uint8_t *a, const uint8_t *b) { return (a > b ? (uint64_t)(a - b) : (uint64_t)(b - a)) < REACH; }

static int pool_open(struct pool *p) {
    if (p->state == 0) {
        if (mmap(p->lo, p->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) return -1;
        p->state = 1;
    }
    return p->state == 1 ? 0 : -1;
}

/* RW memory exactly at addr if that range is free (never replaces a mapping), else NULL */
static uint8_t *map_free_at(uint8_t *addr, size_t len) {
#ifdef __APPLE__
    vm_address_t a = (vm_address_t)addr;
    if (vm_allocate(mach_task_self(), &a, len, VM_FLAGS_FIXED) != KERN_SUCCESS) return NULL;
    return (uint8_t *)a;
#else
    void *m = mmap(addr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED_NOREPLACE, -1, 0);
    if (m == MAP_FAILED) return NULL;
    if (m != addr) { munmap(m, len); return NULL; }   /* kernels before 4.17 treat it as a hint */
    return m;
#endif
}

static uint8_t *stub_space_for(uint8_t *site, size_t bytes, int owner);
static uint8_t *stub_space(uint8_t *site, size_t bytes) { return stub_space_for(site, bytes, sys_mm_id()); }
/* owner: the memory space whose pools may be used (the patching thread may be another one: a Mach exception
 * handler patching a store site) */
static uint8_t *stub_space_for(uint8_t *site, size_t bytes, int owner) {
    for (int i = 0; i < npools; i++) {
        struct pool *p = &pools[i];
        if (p->owner != owner || p->state == 2 || p->size - p->used < bytes) continue;
        uint8_t *s = p->down ? p->lo + p->size - p->used - bytes : p->lo + p->used;
        if (!reach(s, site) || !reach(s + bytes, site)) continue;
        if (pool_open(p) != 0) continue;
        p->used += bytes;
        return s;
    }
    if (npools == 1024 || txm) return NULL;   /* (with TXM only the pools around each image) */
    /* a new pool at a free address near the site: try every 4 MB out to 100 MB on both sides */
    for (long d = 4; d <= 100; d += 4)
        for (int sign = 1; sign >= -1; sign -= 2) {
            uint8_t *m = map_free_at((uint8_t *)round_down((uint64_t)(uintptr_t)site, 1u << 20) + sign * d * (1l << 20), POOL_NEW);
            if (!m) continue;
            if (reach(m, site) && reach(m + POOL_NEW, site)) {
                mem_track((uint64_t)(uintptr_t)m, (uint64_t)(uintptr_t)m + POOL_NEW);
                pools[npools] = (struct pool){ m, POOL_NEW, bytes, 1, 0, owner };
                npools++;
                return m;
            }
            munmap(m, POOL_NEW);
        }
    return NULL;
}

static int pools_seal(void) {
    int ok = 0;
    for (int i = 0; i < npools; i++)
        if (txm) {
            if (pools[i].used) __builtin___clear_cache((char *)pools[i].lo, (char *)pools[i].lo + pools[i].size);
        } else if (pools[i].state == 1) {
            __builtin___clear_cache((char *)pools[i].lo, (char *)pools[i].lo + pools[i].size);
            if (mprotect(pools[i].lo, pools[i].size, PROT_READ | PROT_EXEC) != 0) ok = -1;
            pools[i].state = 2;
        }
    return ok;
}

/* a crash inside a stub: its instructions around pc (a stub replaces one program instruction; its last
 * instruction branches back to the one after it, which tells which instruction it stands for) */
void code_log_stub(uint64_t pc) {
    int in = 0;
    for (int i = 0; i < npools && !in; i++)
        in = pc >= (uint64_t)(uintptr_t)pools[i].lo && pc < (uint64_t)(uintptr_t)pools[i].lo + pools[i].size;
    if (!in || (pc & 3)) return;
    lxl_log("  pc is in an lxl stub:");
    for (uint64_t a = pc - 48; a <= pc + 48; a += 4) {
        uint32_t v;
        memcpy(&v, (void *)(uintptr_t)a, 4);
        char mn[32] = "?", ops[160] = "";
        cs_insn *insn;
        size_t c = cs_disasm(cs, (const uint8_t *)&v, 4, a, 1, &insn);
        if (c) { snprintf(mn, sizeof mn, "%s", insn->mnemonic); snprintf(ops, sizeof ops, "%s", insn->op_str); cs_free(insn, c); }
        uint64_t off;
        const char *obj = NULL;
        if ((v & 0xFC000000u) == 0x14000000u) {   /* b: where to */
            uint64_t t = a + (uint64_t)((int64_t)((int32_t)(v << 6) >> 6) * 4);
            obj = code_object_of(t, &off);
        }
        if (obj) lxl_log("  %s %#llx: %08x %s %s   (-> %s+%#llx)", a == pc ? "=>" : "  ", (unsigned long long)a, v, mn, ops, obj, (unsigned long long)off);
        else lxl_log("  %s %#llx: %08x %s %s", a == pc ? "=>" : "  ", (unsigned long long)a, v, mn, ops);
    }
}

/* ---- building stubs ---- *//* ---- building stubs ---- */
struct stub {
    uint32_t w[48];
    int n;
    struct { int at; uint64_t target; int kind; } fix[4];   /* kind 0: b imm26 to an absolute address */
    int nfix;
    uint64_t literal;
    int literal_at;                                         /* index of an 8-byte literal (svc stub) or -1 */
    uint64_t literal2;
    int literal2_at;                                        /* a second one (store stubs) or 0 */
};

static void emit(struct stub *s, uint32_t w) { s->w[s->n++] = w; }
static void emit_b(struct stub *s, uint64_t target) {
    s->fix[s->nfix].at = s->n;
    s->fix[s->nfix].target = target;
    s->fix[s->nfix++].kind = 0;
    emit(s, 0x14000000u);
}
static uint32_t b_to(uint64_t from, uint64_t to) { return 0x14000000u | (uint32_t)(((int64_t)(to - from) / 4) & 0x03FFFFFF); }

static void emit_base(struct stub *s, unsigned r) {   /* xr = slot base */
#ifdef __APPLE__
    emit(s, 0xD53BD060u | r);            /* mrs xr, tpidrro_el0 */
    emit(s, 0x927DF000u | r << 5 | r);   /* and xr, xr, #~7 */
#else
    emit(s, 0xD53BD040u | r);            /* mrs xr, tpidr_el0 */
#endif
}
static void emit_mov64(struct stub *s, unsigned d, uint64_t v) {
    emit(s, 0xD2800000u | (uint32_t)(v & 0xFFFF) << 5 | d);
    for (unsigned hw = 1; hw < 4; hw++)
        if ((v >> (16 * hw)) & 0xFFFF) emit(s, 0xF2800000u | hw << 21 | (uint32_t)((v >> (16 * hw)) & 0xFFFF) << 5 | d);
}
static uint32_t ldr_slot(unsigned t, unsigned n, uint32_t off) { return 0xF9400000u | (off / 8) << 10 | n << 5 | t; }
static uint32_t str_slot(unsigned t, unsigned n, uint32_t off) { return 0xF9000000u | (off / 8) << 10 | n << 5 | t; }
#define STUR_S(r) (0xF81003E0u | (r))    /* stur xr, [sp, #-256] */
#define STUR_R(r) (0xF81083E0u | (r))    /* stur xr, [sp, #-248] */
#define LDUR_S(r) (0xF85003E0u | (r))
#define LDUR_R(r) (0xF85083E0u | (r))

/* the stub, or NULL: no memory in reach. live: other threads may run the site now, so the stub is made visible
 * to instruction fetch before the branch to it is written (a pool line may hold an earlier stub in some core's
 * instruction cache) */
static uint32_t *install_live(uint32_t *site, struct stub *s, int owner, int live) {
    size_t bytes = round_up((size_t)s->n * 4, 8);
    uint8_t *mem = stub_space_for((uint8_t *)site, bytes, owner);
    if (!mem) return NULL;
    uint32_t *out = (uint32_t *)mem, *w = wp(out);   /* addresses are out's; the bytes go to w */
    memcpy(w, s->w, (size_t)s->n * 4);
    for (int i = 0; i < s->nfix; i++)
        w[s->fix[i].at] = b_to((uint64_t)(uintptr_t)&out[s->fix[i].at], s->fix[i].target);
    if (s->literal_at >= 0) memcpy(&w[s->literal_at], &s->literal, 8);
    if (s->literal2_at > 0) memcpy(&w[s->literal2_at], &s->literal2, 8);
    if (live) {
        if (w != out) __builtin___clear_cache((char *)w, (char *)(w + s->n));
        __builtin___clear_cache((char *)out, (char *)(out + s->n));
    }
    __atomic_store_n((uint32_t *)wp(site), b_to((uint64_t)(uintptr_t)site, (uint64_t)(uintptr_t)out), __ATOMIC_RELEASE);
    return out;
}
static int install(uint32_t *site, struct stub *s) {   /* 0, or -2: no stub memory in reach */
    return install_live(site, s, sys_mm_id(), 0) ? 0 : -2;
}

/* ---- x18 ---- */
static int reg_in(const char *ops, unsigned r) {   /* does the operand text name xr or wr? */
    char a[8], b[8];
    snprintf(a, sizeof a, "x%u", r);
    snprintf(b, sizeof b, "w%u", r);
    for (const char *p = ops; *p; p++) {
        if (p != ops && (p[-1] >= '0' && p[-1] <= '9')) continue;
        if (p != ops && ((p[-1] >= 'a' && p[-1] <= 'z') || p[-1] == '_')) continue;
        size_t la = strlen(a);
        if ((!strncmp(p, a, la) || !strncmp(p, b, la)) && !(p[la] >= '0' && p[la] <= '9')) return 1;
    }
    return 0;
}

static void swap_reg(const char *in, unsigned from, unsigned to, char *out, size_t n) {
    char fx[8], fw[8], tx[8], tw[8];
    snprintf(fx, sizeof fx, "x%u", from); snprintf(fw, sizeof fw, "w%u", from);
    snprintf(tx, sizeof tx, "x%u", to); snprintf(tw, sizeof tw, "w%u", to);
    size_t o = 0, lf = strlen(fx);
    for (const char *p = in; *p && o + 8 < n;) {
        int boundary = p == in || !((p[-1] >= '0' && p[-1] <= '9') || (p[-1] >= 'a' && p[-1] <= 'z'));
        if (boundary && (!strncmp(p, fx, lf) || !strncmp(p, fw, lf)) && !(p[lf] >= '0' && p[lf] <= '9')) {
            const char *t = *p == 'x' ? tx : tw;
            memcpy(out + o, t, strlen(t));
            o += strlen(t);
            p += lf;
        } else out[o++] = *p++;
    }
    out[o] = 0;
}

static int disasm(uint32_t w, uint64_t addr, char *mn, char *ops) {
    cs_insn *insn;
    size_t c = cs_disasm(cs, (const uint8_t *)&w, 4, addr, 1, &insn);
    if (!c) return -1;
    snprintf(mn, 32, "%s", insn->mnemonic);
    snprintf(ops, 160, "%s", insn->op_str);
    cs_free(insn, c);
    return 0;
}

static int64_t sext(uint64_t v, int bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }

/* LXL_X18_ONLY (debugging under qemu, where x18 survives): stubs also take x18 from / put it into the real
 * register, so rewritten and unrewritten instructions can be mixed */
static int x18_mirror;
static void emit_x18_load(struct stub *st, unsigned S, unsigned R) {
    if (x18_mirror) emit(st, 0xAA1203E0u | S);   /* mov xS, x18 */
    else emit(st, ldr_slot(S, R, xslot_off));
}
static void emit_x18_store(struct stub *st, unsigned S, unsigned R) {
    static int both = -1;
    if (both < 0) both = getenv("LXL_X18_STOREBOTH") != NULL;   /* (debugging: does some code read the real x18?) */
    if (x18_mirror || both) emit(st, 0xAA0003F2u | S << 16);   /* mov x18, xS */
    emit(st, str_slot(S, R, xslot_off));
}

static int x18_done(int installed) { return installed == 0 ? 1 : installed; }

struct fns;
static const struct fns *cur_fns;   /* the function ranges of the file being scanned */
static int fn_bounds(const struct fns *f, const void *p, uint64_t *lo, uint64_t *hi);

/* `br x18` inside a function (a jump table: LLVM put the target in x18) must not change any register: the
 * code at the target may still use x16 (cargo 1.101's evp_signature_from_algorithm keeps its table base in x16
 * across the jump; with x16 overwritten the next round read the table from elsewhere and crashed in OpenSSL).
 * AArch64 cannot branch through memory, so every instruction of the function gets a two-instruction trampoline
 * that takes x16 back from below sp and branches there; the stub jumps to the target's trampoline through x16.
 * (A target outside the function is a tail call: x16 is free there, as for blr and ret.) */
#define STUR_16 0xF81103F0u   /* stur x16, [sp, #-240] */
#define LDUR_16 0xF85103F0u   /* ldur x16, [sp, #-240] */
static struct { int owner; uint64_t lo; uint8_t *t; } tramps[64];
static int ntramps;
static uint8_t *tramps_for(uint64_t lo, uint64_t hi) {
    int owner = sys_mm_id();
    for (int i = 0; i < ntramps; i++) if (tramps[i].owner == owner && tramps[i].lo == lo) return tramps[i].t;
    size_t n = (size_t)(hi - lo) / 4;
    if (!n || n > (4u << 20)) return NULL;
    uint32_t *out = (uint32_t *)stub_space((uint8_t *)(uintptr_t)lo, n * 8);
    if (!out || !reach((uint8_t *)out, (uint8_t *)(uintptr_t)hi)) {
        /* (then br x18 goes through x16 as before: wrong only where x16 is live across the jump) */
        lxl_log("no stub memory for the trampolines of the function at %#llx (%zu KB): its br x18 changes x16",
                (unsigned long long)lo, n * 8 / 1024);
        return NULL;
    }
    uint32_t *w = wp(out);
    for (size_t i = 0; i < n; i++) {
        w[2 * i] = LDUR_16;
        w[2 * i + 1] = b_to((uint64_t)(uintptr_t)&out[2 * i + 1], lo + 4 * i);
    }
    if (ntramps < 64) tramps[ntramps++] = (typeof(tramps[0])){ owner, lo, (uint8_t *)out };
    return (uint8_t *)out;
}

/* 1: patched, 0: x18 is not a register operand here (leave it), -1: uses x18 but cannot be patched,
 * -2: no stub memory within reach */
static int patch_x18(uint32_t *site) {
    uint32_t w = *site;
    uint64_t pc = (uint64_t)(uintptr_t)site;
    char mn[32], ops[160];
    if (disasm(w, pc, mn, ops) != 0) return 0;          /* not an instruction (data in code) */
    if (!reg_in(ops, 18)) return 0;
    unsigned S = 99, R = 99;
    for (unsigned r = 0; r <= 28 && (S == 99 || R == 99); r++) {
        if (r == 16 || r == 17 || r == 18 || reg_in(ops, r)) continue;
        if (S == 99) S = r; else R = r;
    }
    if (R == 99) return -1;
    struct stub st = { .n = 0, .nfix = 0, .literal_at = -1 };
    uint64_t back = pc + 4;
    unsigned rt = w & 31;

    /* br x18 inside a function: through the function's trampolines (above) */
    uint64_t flo, fhi;
    uint8_t *tr;
    if ((w & 0xFFFFFFFFu) == 0xD61F0240u && cur_fns && fn_bounds(cur_fns, site, &flo, &fhi) && (tr = tramps_for(flo, fhi))) {
        S = 0; R = 1;
        emit(&st, STUR_S(S));
        emit(&st, STUR_R(R));
        emit_base(&st, R);
        emit_x18_load(&st, S, R);                         /* S = the target */
        emit(&st, STUR_16);                               /* the program's x16, for the trampoline */
        emit_mov64(&st, 16, flo);
        emit(&st, 0xCB000000u | 16u << 16 | S << 5 | S);  /* sub xS, xS, x16: offset in the function */
        int t1 = st.n; emit(&st, 0xB7F80000u | S);        /* tbnz xS, #63, outside (below the function) */
        emit_mov64(&st, R, fhi - flo - 1);
        emit(&st, 0xCB000000u | S << 16 | R << 5 | R);    /* sub xR, xR, xS: size - 1 - offset (flags untouched) */
        int t2 = st.n; emit(&st, 0xB7F80000u | R);        /* tbnz xR, #63, outside (beyond its end) */
        emit_mov64(&st, 16, (uint64_t)(uintptr_t)tr);
        emit(&st, 0x8B000400u | S << 16 | 16u << 5 | 16); /* add x16, x16, xS, lsl #1: the target's trampoline */
        emit(&st, LDUR_R(R)); emit(&st, LDUR_S(S));
        emit(&st, 0xD61F0200u);                           /* br x16 */
        int out = st.n;                                   /* outside: a tail call, x16 may change */
        emit(&st, 0x8B000000u | S << 16 | 16u << 5 | 16); /* add x16, x16, xS (flo + offset) */
        emit(&st, LDUR_R(R)); emit(&st, LDUR_S(S));
        emit(&st, 0xD61F0200u);                           /* br x16 */
        st.w[t1] |= (uint32_t)(out - t1) << 5;
        st.w[t2] |= (uint32_t)(out - t2) << 5;
        return x18_done(install(site, &st));
    }
    /* other branches through x18 (blr, ret, br to elsewhere): x16 is free there (the call standard lets a veneer
       change it between a call and its callee) */
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u || (w & 0xFFFFFC1Fu) == 0xD63F0000u || (w & 0xFFFFFC1Fu) == 0xD65F0000u) {
        if (((w >> 5) & 31) != 18) return -1;
        emit(&st, STUR_R(R));
        emit_base(&st, R);
        emit_x18_load(&st, 16, R);                        /* x16 = x18's value */
        emit(&st, LDUR_R(R));
        if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) emit_mov64(&st, 30, back);   /* blr: return address */
        emit(&st, 0xD61F0200u);                           /* br x16 */
        return x18_done(install(site, &st));
    }

    emit(&st, STUR_S(S));
    emit(&st, STUR_R(R));
    emit_base(&st, R);
    emit_x18_load(&st, S, R);

    if ((w & 0x7E000000u) == 0x34000000u || (w & 0x7E000000u) == 0x36000000u) {
        /* cbz/cbnz/tbz/tbnz x18: test S, then leave by one of two exits */
        if (rt != 18) return -1;
        int cb = (w & 0x7E000000u) == 0x34000000u;
        uint64_t target = cb ? pc + (uint64_t)(sext((w >> 5) & 0x7FFFF, 19) * 4) : pc + (uint64_t)(sext((w >> 5) & 0x3FFF, 14) * 4);
        /* <test S> -> taken (+4 instructions) ; not taken: restore, b back ; taken: restore, b target */
        if (cb) emit(&st, (w & 0xFF000000u) | 4u << 5 | S);
        else emit(&st, (w & 0xFFF80000u) | 4u << 5 | S);
        emit(&st, LDUR_R(R)); emit(&st, LDUR_S(S)); emit_b(&st, back);
        emit(&st, LDUR_R(R)); emit(&st, LDUR_S(S)); emit_b(&st, target);
        return x18_done(install(site, &st));
    }
    if ((w & 0x1F000000u) == 0x10000000u) {   /* adr / adrp x18 */
        if (rt != 18) return -1;
        int64_t imm = sext(((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3), 21);
        uint64_t v = (w & 0x80000000u) ? (pc & ~0xFFFull) + (uint64_t)(imm << 12) : pc + (uint64_t)imm;
        emit_mov64(&st, S, v);
    } else if ((w & 0x3B000000u) == 0x18000000u && !(w & 0x04000000u)) {   /* ldr/ldrsw literal (not SIMD) */
        if (rt != 18) return -1;
        uint64_t addr = pc + (uint64_t)(sext((w >> 5) & 0x7FFFF, 19) * 4);
        unsigned opc = w >> 30;
        emit_mov64(&st, S, addr);
        if (opc == 0) emit(&st, 0xB9400000u | S << 5 | S);        /* ldr wS, [xS] */
        else if (opc == 1) emit(&st, 0xF9400000u | S << 5 | S);   /* ldr xS, [xS] */
        else if (opc == 2) emit(&st, 0xB9800000u | S << 5 | S);   /* ldrsw xS, [xS] */
        else return -1;
    } else {
        /* anything else: swap the register fields that hold 18, checked by disassembling */
        if (strstr(mn, "xr") || strstr(mn, "xp")) return -1;             /* exclusives: extra stores would break them */
        static const char *const branches[] = { "b", "bl", "br", "blr", "ret", "braa", "brab", "blraa", "blrab",
                                                "braaz", "brabz", "blraaz", "blrabz", "retaa", "retab", "cbz", "cbnz",
                                                "tbz", "tbnz", "eret", NULL };
        for (int i = 0; branches[i]; i++) if (!strcmp(mn, branches[i])) return -1;
        if (!strncmp(mn, "b.", 2)) return -1;
        if (strstr(ops, "[sp") && (strchr(ops, '!') || strstr(ops, "], "))) return -1;   /* moves sp */
        if (!strncmp(ops, "sp,", 3) || !strncmp(ops, "wsp,", 4)) return -1;              /* writes sp */
        /* the register fields are among bits 0, 5, 10 and 16; a field holding 18 may also be an immediate
         * (`ror w18, w18, #0x12` = extr w18, w18, w18, #18) and aliases name one register for several fields
         * (ror: Rn = Rm). So: the subset of the fields holding 18 whose swap reads exactly as the instruction
         * with S for x18 */
        char want[192], got[160], mn2[32];
        swap_reg(ops, 18, S, want, sizeof want);
        static const int fields[] = { 0, 5, 10, 16 };
        unsigned has = 0;
        for (int f = 0; f < 4; f++) if (((w >> fields[f]) & 31) == 18) has |= 1u << f;
        uint32_t w2 = 0;
        int found = 0;
        for (unsigned set = 1; set < 16 && !found; set++) {
            if ((set & has) != set) continue;
            uint32_t t = w;
            for (int f = 0; f < 4; f++) if (set >> f & 1) t = (t & ~(31u << fields[f])) | S << fields[f];
            if (disasm(t, pc, mn2, got) == 0 && !strcmp(mn2, mn) && !strcmp(got, want)) { w2 = t; found = 1; }
        }
        if (!found) return -1;
        emit(&st, w2);
    }
    emit_x18_store(&st, S, R);
    emit(&st, LDUR_R(R));
    emit(&st, LDUR_S(S));
    emit_b(&st, back);
    return x18_done(install(site, &st));
}

/* ---- svc and the thread pointer ---- */
static int patch_simple(uint32_t *site) {
    uint32_t w = *site;
    uint64_t back = (uint64_t)(uintptr_t)site + 4;
    struct stub st = { .n = 0, .nfix = 0, .literal_at = -1 };
    if (w == SVC0) {
        emit(&st, 0xA9BF7BF0u);   /* stp x16, x30, [sp, #-16]! */
        emit(&st, 0x580000B0u);   /* ldr x16, [pc + 20] */
        emit(&st, 0xD63F0200u);   /* blr x16 */
        emit(&st, 0xA8C17BF0u);   /* ldp x16, x30, [sp], #16 */
        emit_b(&st, back);
        emit(&st, 0xD503201Fu);   /* nop: the literal is 8-aligned (stubs start 8-aligned) */
        st.literal_at = st.n;
        st.literal = (uint64_t)(uintptr_t)&lxl_svc_entry;
        st.n += 2;
        n_svc++;
    } else if ((w & ~31u) == MRS_TPIDR && (w & 31) == 18) {
        /* mrs x18, tpidr_el0 (rustc 1.101's LLVM does this): the thread pointer goes to x18's slot, not the real
           register (the next `ldr x24, [x18, x17]` read the slot, 0, and crashed) */
        emit(&st, STUR_S(0)); emit(&st, STUR_R(1));
        emit_base(&st, 1);
        emit(&st, ldr_slot(0, 1, tslot_off));
        emit_x18_store(&st, 0, 1);
        emit(&st, LDUR_R(1)); emit(&st, LDUR_S(0));
        emit_b(&st, back);
        n_tp++;
    } else if ((w & ~31u) == MSR_TPIDR && (w & 31) == 18) {   /* msr tpidr_el0, x18: from x18's slot */
        emit(&st, STUR_S(0)); emit(&st, STUR_R(1));
        emit_base(&st, 1);
        emit_x18_load(&st, 0, 1);
        emit(&st, str_slot(0, 1, tslot_off));
        emit(&st, LDUR_R(1)); emit(&st, LDUR_S(0));
        emit_b(&st, back);
        n_tp++;
    } else if ((w & ~31u) == MRS_TPIDR) {
        unsigned t = w & 31;
        if (t != 31) { emit_base(&st, t); emit(&st, ldr_slot(t, t, tslot_off)); }
        emit_b(&st, back);
        n_tp++;
    } else {   /* msr tpidr_el0, xt */
        unsigned t = w & 31, r = t == 16 ? 17 : 16;
        emit(&st, 0xF81F0FE0u | r);   /* str xr, [sp, #-16]! */
        emit_base(&st, r);
        emit(&st, str_slot(t, r, tslot_off));
        emit(&st, 0xF84107E0u | r);   /* ldr xr, [sp], #16 */
        emit_b(&st, back);
        n_tp++;
    }
    return install(site, &st);
}

/* words already found to have no x18 operand (most candidates: 18 in an immediate or a vector register) */
#define NOX_SIZE (1u << 20)
static uint32_t *nox;
static int nox_has(uint32_t w) {
    if (!nox) return 0;
    uint32_t h = (w * 2654435761u) >> 12;
    for (int i = 0; i < 4; i++) { uint32_t v = nox[(h + i) & (NOX_SIZE - 1)]; if (v == w) return 1; if (!v) return 0; }
    return 0;
}
static void nox_add(uint32_t w) {
    if (!nox && !(nox = calloc(NOX_SIZE, 4))) return;
    uint32_t h = (w * 2654435761u) >> 12;
    for (int i = 0; i < 4; i++) { uint32_t *v = &nox[(h + i) & (NOX_SIZE - 1)]; if (!*v || *v == w) { *v = w; return; } }
    nox[h & (NOX_SIZE - 1)] = w;
}

/* ---- where the functions are: data in executable sections must not be rewritten ----
 * Hand-written assembly keeps tables in .text (OpenSSL: SHA-256 constants, AES tables, ...). A table word that
 * reads like an instruction using x18 (or a brk) was rewritten, which changed the constant: cargo's TLS then failed
 * with "bad record mac". Compiled code and CFI-annotated assembly have unwind entries (FDEs) giving each
 * function's range, listed sorted in .eh_frame_hdr: x18 and brk words are changed only inside one. (svc and
 * tpidr words are rewritten everywhere: as data they are unlikely, and a missed one breaks the program.) */
struct fnr { uint64_t lo, hi; };   /* file offsets */
struct fns { struct fnr *r; long n; const uint8_t *file0; };

static int in_function(const struct fns *f, const void *p) {
    if (!f || !f->n) return 1;   /* (nothing known: everything counts as code) */
    uint64_t o = (uint64_t)((const uint8_t *)p - f->file0);
    long a = 0, b = f->n - 1;
    if (o < f->r[0].lo) return 0;
    while (a < b) {   /* the last range starting at or before o */
        long m = (a + b + 1) / 2;
        if (f->r[m].lo <= o) a = m; else b = m - 1;
    }
    return o < f->r[a].hi;
}

/* the function around p, as addresses; 0: not known */
static int fn_bounds(const struct fns *f, const void *p, uint64_t *lo, uint64_t *hi) {
    if (!f || !f->n) return 0;
    uint64_t o = (uint64_t)((const uint8_t *)p - f->file0);
    long a = 0, b = f->n - 1;
    if (o < f->r[0].lo) return 0;
    while (a < b) {
        long m = (a + b + 1) / 2;
        if (f->r[m].lo <= o) a = m; else b = m - 1;
    }
    if (o >= f->r[a].hi) return 0;
    *lo = (uint64_t)(uintptr_t)(f->file0 + f->r[a].lo);
    *hi = (uint64_t)(uintptr_t)(f->file0 + f->r[a].hi);
    return 1;
}

/* a DWARF-encoded pointer at p (vaddr va); 0: an encoding not handled here */
static int read_enc(const uint8_t *p, const uint8_t *end, int enc, uint64_t va, uint64_t datarel, uint64_t *out, int *len) {
    int64_t v;
    switch (enc & 0x0f) {
    case 0x00: case 0x04: if (p + 8 > end) return 0; { uint64_t u; memcpy(&u, p, 8); v = (int64_t)u; } *len = 8; break;
    case 0x0c: if (p + 8 > end) return 0; memcpy(&v, p, 8); *len = 8; break;
    case 0x03: if (p + 4 > end) return 0; { uint32_t u; memcpy(&u, p, 4); v = u; } *len = 4; break;
    case 0x0b: if (p + 4 > end) return 0; { int32_t s; memcpy(&s, p, 4); v = s; } *len = 4; break;
    default: return 0;
    }
    switch (enc & 0x70) {
    case 0x00: break;
    case 0x10: v += (int64_t)va; break;        /* pc-relative */
    case 0x30: v += (int64_t)datarel; break;   /* relative to .eh_frame_hdr */
    default: return 0;
    }
    *out = (uint64_t)v;
    return 1;
}

static uint64_t uleb(const uint8_t **p, const uint8_t *end) {
    uint64_t v = 0;
    int s = 0;
    while (*p < end) { uint8_t b = *(*p)++; if (s < 64) v |= (uint64_t)(b & 0x7f) << s; s += 7; if (!(b & 0x80)) break; }
    return v;
}

/* the FDE pointer encoding of the CIE at c ('R' in "zR..."); -1: unknown */
static int cie_enc(const uint8_t *c, const uint8_t *end) {
    if (c + 9 > end) return -1;
    uint32_t len;
    memcpy(&len, c, 4);
    if (len == 0xffffffffu || c + 4 + len > end) return -1;
    end = c + 4 + len;
    const uint8_t *p = c + 8;   /* (length, CIE id) */
    int ver = *p++;
    const char *aug = (const char *)p;
    while (p < end && *p) p++;
    if (p >= end) return -1;
    p++;
    if (aug[0] != 'z') return 0x00;   /* (no augmentation data: absolute pointers) */
    uleb(&p, end);                    /* code alignment */
    uleb(&p, end);                    /* data alignment (sleb: only skipped) */
    if (ver == 1) p++; else uleb(&p, end);   /* return register */
    uleb(&p, end);                    /* augmentation length */
    for (const char *a = aug + 1; *a && p < end; a++) {
        if (*a == 'R') return *p;
        if (*a == 'L') p++;
        else if (*a == 'P') {   /* personality: encoding, then a pointer in it */
            int pe = *p++;
            uint64_t x;
            int l = 0;
            if (!read_enc(p, end, pe & 0x7f, 0, 0, &x, &l)) return -1;
            p += l;
        } else if (*a != 'S' && *a != 'B') return -1;
    }
    return 0x00;
}

/* the functions of the ELF file fd (empty when it has no .eh_frame_hdr table) */
static void functions_of(int fd, const uint8_t *file0, struct fns *f) {
    memset(f, 0, sizeof *f);
    f->file0 = file0;
    Elf64_Ehdr eh;
    if (fd < 0 || pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || !eh.e_phnum || eh.e_phnum > 64) return;
    Elf64_Phdr ph[64];
    size_t psz = (size_t)eh.e_phnum * sizeof *ph;
    if (pread(fd, ph, psz, (off_t)eh.e_phoff) != (ssize_t)psz) return;
    const Elf64_Phdr *hdr = NULL, *seg = NULL;
    for (int i = 0; i < eh.e_phnum; i++) if (ph[i].p_type == PT_GNU_EH_FRAME) hdr = &ph[i];
    if (!hdr) return;
    for (int i = 0; i < eh.e_phnum; i++)   /* the loaded segment holding the table and (usually) .eh_frame */
        if (ph[i].p_type == PT_LOAD && hdr->p_vaddr >= ph[i].p_vaddr && hdr->p_vaddr < ph[i].p_vaddr + ph[i].p_filesz) seg = &ph[i];
    if (!seg || seg->p_filesz > (512u << 20)) return;
    uint8_t *m = malloc(seg->p_filesz);
    if (!m) return;
    if (pread(fd, m, seg->p_filesz, (off_t)seg->p_offset) != (ssize_t)seg->p_filesz) { free(m); return; }
    const uint8_t *end = m + seg->p_filesz;
    uint64_t hva = hdr->p_vaddr;
    const uint8_t *h = m + (hva - seg->p_vaddr);
#define AT(va) (m + ((va) - seg->p_vaddr))
#define INSEG(va) ((va) >= seg->p_vaddr && (va) < seg->p_vaddr + seg->p_filesz)
    if (h + 4 > end || h[0] != 1 || h[3] != 0x3b) { free(m); return; }   /* (table: datarel sdata4 pairs) */
    uint64_t x, cnt;
    int l1 = 0, l2 = 0;
    if (!read_enc(h + 4, end, h[1], hva + 4, hva, &x, &l1) ||
        !read_enc(h + 4 + l1, end, h[2], hva + 4 + l1, hva, &cnt, &l2) || cnt > 10000000) { free(m); return; }
    const uint8_t *t = h + 4 + l1 + l2;
    if (t + cnt * 8 > end) { free(m); return; }
    f->r = malloc((cnt ? cnt : 1) * sizeof *f->r);
    if (!f->r) { free(m); return; }
    uint64_t last_cie = 0;
    int enc = -1;
    for (uint64_t i = 0; i < cnt; i++) {
        int32_t loc, fde;
        memcpy(&loc, t + i * 8, 4);
        memcpy(&fde, t + i * 8 + 4, 4);
        uint64_t begin = hva + (int64_t)loc, fva = hva + (int64_t)fde;
        if (!INSEG(fva) || !INSEG(fva + 12)) continue;
        uint32_t cie_off;
        memcpy(&cie_off, AT(fva + 4), 4);
        uint64_t cva = fva + 4 - cie_off;
        if (!INSEG(cva)) continue;
        if (cva != last_cie) { enc = cie_enc(AT(cva), end); last_cie = cva; }
        if (enc < 0) continue;
        uint64_t b2, range;
        int la = 0, lb = 0;
        if (!read_enc(AT(fva + 8), end, enc, fva + 8, hva, &b2, &la) ||
            !read_enc(AT(fva + 8) + la, end, enc & 0x0f, 0, 0, &range, &lb)) continue;
        /* vaddr -> file offset, through the loaded segment holding the function */
        for (int k = 0; k < eh.e_phnum; k++)
            if (ph[k].p_type == PT_LOAD && begin >= ph[k].p_vaddr && begin < ph[k].p_vaddr + ph[k].p_filesz) {
                uint64_t o = begin - ph[k].p_vaddr + ph[k].p_offset;
                f->r[f->n++] = (struct fnr){ o, o + range };
                break;
            }
    }
#undef AT
#undef INSEG
    free(m);
    if (!f->n) { free(f->r); f->r = NULL; }
}

static int scan(uint8_t *lo, uint8_t *hi, const char *name, const struct fns *fn) {
    int n = 0, warned = 0, first_note = -1;
    cur_fns = fn;
    lo = (uint8_t *)round_up((uint64_t)(uintptr_t)lo, 4);
    for (uint32_t *w = (uint32_t *)lo; (uint8_t *)(w + 1) <= hi; w++) {
        uint32_t v = *w;
        if (txm && (v & 0xFFE0001Fu) == 0xD4200000u) {
            if (!in_function(fn, w)) { n_outside++; continue; }
            /* brk #n: under StikDebug's script a brk it does not know is retried forever (pc is not moved); udf
             * comes back as a plain SIGILL, which ends the program */
            *(uint32_t *)wp(w) = 0;
            n_brk++;
            continue;
        }
        if (v == SVC0 || (v & ~31u) == MRS_TPIDR || (v & ~31u) == MSR_TPIDR) {
            if (patch_simple(w) != 0) {
                lxl_log("cannot patch %s+%#lx (%08x): no stub memory within 128 MB", name, (long)((uint8_t *)w - lo), v);
                return -1;
            }
            n++;
            continue;
        }
        if ((v & 31) != 18 && ((v >> 5) & 31) != 18 && ((v >> 10) & 31) != 18 && ((v >> 16) & 31) != 18) continue;
        if (!in_function(fn, w)) {
            n_outside++;
            if (getenv("LXL_X18_OUTSIDE")) {   /* (debugging: what the words outside the known functions are) */
                char mn[32] = "?", ops[160] = "";
                if (disasm(v, (uint64_t)(uintptr_t)w, mn, ops) == 0 && reg_in(ops, 18))
                    lxl_log("x18 outside functions in %s+%#lx: %08x %s %s", name, (long)((uint8_t *)w - lo), v, mn, ops);
            }
            continue;
        }
        static long seq, dbg_lo = -1, dbg_hi;
        if (dbg_lo == -1) {   /* LXL_X18_ONLY=lo:hi rewrites only those (by order), to find a wrong rewrite */
            const char *e = getenv("LXL_X18_ONLY");
            dbg_lo = 0; dbg_hi = -1;
            if (e) { sscanf(e, "%ld:%ld", &dbg_lo, &dbg_hi); x18_mirror = 1; }
        }
        if (dbg_hi >= 0) {
            long k = seq++;
            if (k < dbg_lo || k >= dbg_hi) continue;
            if (dbg_hi - dbg_lo == 1) {
                char mn[32] = "?", ops[160] = "";
                disasm(v, (uint64_t)(uintptr_t)w, mn, ops);
                lxl_log("x18 rewrite #%ld in %s+%#lx: %08x %s %s", k, name, (long)((uint8_t *)w - lo), v, mn, ops);
            }
        }
        if (nox_has(v)) continue;
        int r = patch_x18(w);
        if (r == 0) nox_add(v);
        else if (r == 1) { n_x18++; n++; }
        else if (r == -2) {
            lxl_log("cannot patch %s+%#lx (%08x): no stub memory within 128 MB", name, (long)((uint8_t *)w - lo), v);
            return -1;
        }
        else if (r < 0) {
            n_x18_skipped++;
            if (first_note < 0) first_note = first_warning(name);
            if (lxl_trace || (warned < 3 && first_note)) {
                char mn[32] = "?", ops[160] = "";
                disasm(v, (uint64_t)(uintptr_t)w, mn, ops);
                lxl_log("x18 left as it is in %s at %p: %s %s", name, (void *)w, mn, ops);
                warned++;
            }
        }
    }
    __builtin___clear_cache((char *)lo, (char *)hi);
    return n;
}

/* Patch the code of file `fd` mapped so that file offset F is at file0 + F; only offsets [flo, fhi) are mapped
 * (and writable now). Only executable sections are scanned; without section headers the whole range is. */
/* ---- store sites into JIT memory (jit.c) ----
 * A program instruction that stored into JIT memory (and was done by jit_fault) is replaced by a branch to a
 * stub that does the same store at the alias: it computes the address from the instruction's operands,
 * lxl_jit_xlate (entry.S) turns it into the alias if it is JIT memory, and the original store runs there with
 * the same data registers; writeback as the instruction had it. HotSpot's assembler and copies then run at full
 * speed instead of one Mach exception per store (19.5 us on the Mac). Only with TXM (the library code has a
 * writable alias; other threads may run it meanwhile: the branch is one aligned 4-byte write). Plain stores
 * only: exclusives, atomics, store-release and stores relative to sp keep the fault path. */
extern void lxl_jit_xlate(void);
extern uint64_t *lxl_jit_xtab;
static long n_store_sites;
/* the instruction each patched place had: a fault can still come from it after the branch is in (another core
 * had fetched the store; qemu runs its old translation), and the branch says nothing about the store.
 * Open addressing; written under big, read in fault handlers (pc published after the instruction). */
#define NORIG 16384
static struct { uint64_t pc; uint32_t insn; } originals[NORIG];
static void remember_original(uint64_t pc, uint32_t insn) {
    for (unsigned i = (unsigned)(pc >> 2) % NORIG, k = 0; k < NORIG; k++, i = (i + 1) % NORIG)
        if (!originals[i].pc || originals[i].pc == pc) {
            originals[i].insn = insn;
            __atomic_store_n(&originals[i].pc, pc, __ATOMIC_RELEASE);
            return;
        }
}
int code_store_original(uint64_t pc, uint32_t *insn) {
    for (unsigned i = (unsigned)(pc >> 2) % NORIG, k = 0; k < NORIG; k++, i = (i + 1) % NORIG) {
        uint64_t p = __atomic_load_n(&originals[i].pc, __ATOMIC_ACQUIRE);
        if (!p) return 0;
        if (p == pc) { *insn = originals[i].insn; return 1; }
    }
    return 0;
}
static int saved_at(unsigned r) { return r == 16 ? 0 : r == 17 ? 8 : 16; }   /* the stub's slots: x16 x17 x30 */
static int scratch(unsigned r) { return r == 16 || r == 17 || r == 30; }
static uint32_t ldr_sp(unsigned t, int off) { return 0xF9400000u | (uint32_t)(off / 8) << 10 | 31u << 5 | t; }
static int emit_addi(struct stub *s, unsigned d, unsigned n, int64_t v) {   /* xd = xn + v (n, d not sp) */
    uint32_t op = v < 0 ? 0xD1000000u : 0x91000000u;
    uint64_t a = v < 0 ? (uint64_t)-v : (uint64_t)v;
    if (a >= (1u << 24)) return -1;
    unsigned lo = a & 0xFFF, hi = (unsigned)(a >> 12);
    if (hi) { emit(s, op | 1u << 22 | hi << 10 | n << 5 | d); n = d; }
    if (lo || !hi) emit(s, op | lo << 10 | n << 5 | d);
    return 0;
}
static int store_stub(struct stub *st, uint32_t w, uint64_t back) {
    unsigned V = (w >> 26) & 1, rt = w & 31, rn = (w >> 5) & 31, rt2 = 0, rm = 0, option = 0, S = 0, scale = 0;
    int64_t imm = 0;
    int pair = 0, wb = 0, regoff = 0;   /* wb: 1 pre-index, 2 post-index */
    if ((w & 0x3B000000u) == 0x39000000u || (w & 0x3B200000u) == 0x38000000u || (w & 0x3B200C00u) == 0x38200800u) {
        unsigned opc = (w >> 22) & 3, size = w >> 30;
        if (!(opc == 0 || (V && opc == 2 && size == 0))) return -1;   /* stores only */
        scale = V && opc == 2 ? 4 : size;
        if ((w & 0x3B000000u) == 0x39000000u) imm = (int64_t)(((w >> 10) & 0xFFF) << scale);
        else if ((w & 0x3B200000u) == 0x38000000u) {
            unsigned idx = (w >> 10) & 3;
            if (idx == 2) return -1;   /* unprivileged */
            imm = sext((w >> 12) & 0x1FF, 9);
            wb = idx == 3 ? 1 : idx == 1 ? 2 : 0;
        } else { rm = (w >> 16) & 31; option = (w >> 13) & 7; S = (w >> 12) & 1; regoff = 1; if (!(option & 2)) return -1; }
    } else if ((w & 0x3A000000u) == 0x28000000u) {
        unsigned opc = w >> 30, idx = (w >> 23) & 3;
        if ((w >> 22) & 1) return -1;                      /* loads */
        if (opc == 3 || (!V && opc == 1)) return -1;       /* (STGP) */
        scale = V ? 2 + opc : 2 + (opc >> 1);
        rt2 = (w >> 10) & 31;
        imm = sext((w >> 15) & 0x7F, 7) * (1 << scale);
        wb = idx == 3 ? 1 : idx == 1 ? 2 : 0;
        pair = 1;
    } else return -1;
    if (rn == 31) return -1;                               /* relative to sp: never into JIT memory */
    if (wb && !V && (rn == rt || (pair && rn == rt2))) return -1;
    emit(st, 0xA9BE47F0u);                                 /* stp x16, x17, [sp, #-32]! */
    emit(st, 0xD53B4210u);                                 /* mrs x16, nzcv */
    emit(st, 0xA90143FEu);                                 /* stp x30, x16, [sp, #16] */
    unsigned b = rn;
    if (scratch(rn)) { emit(st, ldr_sp(16, saved_at(rn))); b = 16; }
    if (regoff) {
        unsigned m = rm;
        if (scratch(rm)) { emit(st, ldr_sp(17, saved_at(rm))); m = 17; }
        emit(st, 0x8B200000u | m << 16 | option << 13 | (S ? scale : 0) << 10 | b << 5 | 16);   /* add x16, xb, rm, ext #s */
    } else if (emit_addi(st, 16, b, wb == 2 ? 0 : imm) != 0) return -1;
    int lit_ldr = st->n;
    emit(st, 0);                                           /* ldr x17, =&lxl_jit_xtab (below) */
    emit(st, 0);                                           /* ldr x30, =lxl_jit_xlate */
    emit(st, 0xD63F03C0u);                                 /* blr x30 */
    unsigned t1 = rt, t2 = rt2;
    if (!V && scratch(rt)) { emit(st, ldr_sp(17, saved_at(rt))); t1 = 17; }
    if (!V && pair && scratch(rt2)) { emit(st, ldr_sp(30, saved_at(rt2))); t2 = 30; }
    if (pair) emit(st, (w & (3u << 30 | 1u << 26)) | 0x29000000u | t2 << 10 | 16u << 5 | t1);   /* stp t1, t2, [x16] */
    else emit(st, (w & (3u << 30 | 1u << 26 | 3u << 22)) | 0x39000000u | 16u << 5 | t1);        /* str t1, [x16] */
    emit(st, 0xA94143FEu);                                 /* ldp x30, x16, [sp, #16] */
    emit(st, 0xD51B4210u);                                 /* msr nzcv, x16 */
    emit(st, 0xA8C247F0u);                                 /* ldp x16, x17, [sp], #32 */
    if (wb && emit_addi(st, rn, rn, imm) != 0) return -1;
    emit_b(st, back);
    if (st->n & 1) emit(st, 0xD503201Fu);                  /* nop: literals 8-aligned (stubs start so) */
    st->literal_at = st->n;
    st->literal = (uint64_t)(uintptr_t)&lxl_jit_xtab;
    st->literal2_at = st->n + 2;
    st->literal2 = (uint64_t)(uintptr_t)&lxl_jit_xlate;
    st->w[lit_ldr] = 0x58000000u | (uint32_t)((st->literal_at - lit_ldr) & 0x7FFFF) << 5 | 17;
    st->w[lit_ldr + 1] = 0x58000000u | (uint32_t)((st->literal2_at - (lit_ldr + 1)) & 0x7FFFF) << 5 | 30;
    st->n += 4;
    return 0;
}

/* the store at pc (instruction w) went into JIT memory of memory space owner: patch it (0) or not (-1) */
int code_patch_store(uint64_t pc, uint32_t w, int owner) {
    if (!txm) return -1;
    pthread_once(&big_once, big_init);
    if (pthread_mutex_trylock(&big) != 0) return -1;   /* (busy: the next fault there tries again) */
    int r = -1;
    uint32_t *site = (uint32_t *)(uintptr_t)pc;
    int in_pool = 0;
    for (int i = 0; i < npools && !in_pool; i++)
        in_pool = pc >= (uint64_t)(uintptr_t)pools[i].lo && pc < (uint64_t)(uintptr_t)pools[i].lo + pools[i].size;
    if (!in_pool && n_store_sites < NORIG / 2 && code_in_arena(site, 4) && __atomic_load_n(site, __ATOMIC_ACQUIRE) == w) {
        struct stub st = { .n = 0, .nfix = 0, .literal_at = -1, .literal2_at = 0 };
        uint32_t *out;
        if (store_stub(&st, w, pc + 4) == 0 && (remember_original(pc, w), out = install_live(site, &st, owner, 1))) {
            /* (one aligned 4-byte write: a core sees the store or the branch; the store faults and is done) */
            __builtin___clear_cache((char *)site, (char *)(site + 1));
            n_store_sites++;
            r = 0;
        }
    }
    ul();
    return r;
}
long code_store_sites(void) { return n_store_sites; }

/* LXL_JIT_X18 (debugging): instructions in generated code that name x18, which Apple clears (HotSpot is built
 * with x18 reserved; generated code using it would work under qemu and fail on Apple). Data between the code
 * decodes too: the list says what to look at, it does not prove anything. */
long code_x18_scan(const uint8_t *lo, const uint8_t *hi, int show) {
    long n = 0;
    for (const uint32_t *w = (const uint32_t *)lo; (const uint8_t *)(w + 1) <= hi; w++) {
        uint32_t v = *w;
        if (!v || ((v & 31) != 18 && ((v >> 5) & 31) != 18 && ((v >> 10) & 31) != 18 && ((v >> 16) & 31) != 18)) continue;
        char mn[32] = "?", ops[160] = "";
        if (disasm(v, (uint64_t)(uintptr_t)w, mn, ops) != 0 || !reg_in(ops, 18)) continue;
        if (n++ < show || getenv("LXL_JIT_X18_ALL")) lxl_log("  x18 in generated code at %#llx: %08x %s %s", (unsigned long long)(uintptr_t)w, v, mn, ops);
    }
    return n;
}

int code_patch(uint8_t *file0, uint64_t flo, uint64_t fhi, int fd, const char *name) {
    Elf64_Ehdr eh;
    int total = 0, sections = 0;
    struct fns fn;
    long outside0 = n_outside;
    uint64_t used0 = 0;   /* (stub memory this file takes: trace) */
    for (int i = 0; i < npools; i++) used0 += pools[i].used;
    functions_of(fd, file0, &fn);
    if (fd >= 0 && pread(fd, &eh, sizeof eh, 0) == sizeof eh && !memcmp(eh.e_ident, ELFMAG, SELFMAG) &&
        eh.e_shoff && eh.e_shnum && eh.e_shentsize == sizeof(Elf64_Shdr)) {
        size_t sz = (size_t)eh.e_shnum * sizeof(Elf64_Shdr);
        Elf64_Shdr *sh = malloc(sz);
        if (sh && pread(fd, sh, sz, (off_t)eh.e_shoff) == (ssize_t)sz) {
            for (int i = 0; i < eh.e_shnum; i++) {
                if (!(sh[i].sh_flags & SHF_EXECINSTR) || sh[i].sh_type == SHT_NOBITS) continue;
                uint64_t lo = sh[i].sh_offset > flo ? sh[i].sh_offset : flo;
                uint64_t hi = sh[i].sh_offset + sh[i].sh_size < fhi ? sh[i].sh_offset + sh[i].sh_size : fhi;
                sections++;
                if (lo >= hi) continue;
                int n = scan(file0 + lo, file0 + hi, name, &fn);
                if (n < 0) { free(sh); free(fn.r); pools_seal(); return -1; }
                total += n;
            }
        }
        free(sh);
    }
    if (!sections) {
        int n = scan(file0 + flo, file0 + fhi, name, &fn);
        if (n < 0) { free(fn.r); pools_seal(); return -1; }
        total += n;
    }
    if (pools_seal() != 0) return -1;
    free(fn.r);
    if (lxl_trace) {
        uint64_t used = 0;
        for (int i = 0; i < npools; i++) used += pools[i].used;
        lxl_log("patched %d instructions in %s (%ld functions known; %ld x18/brk words outside them left; stubs %llu KB)",
                total, name, fn.n, n_outside - outside0, (unsigned long long)((used - used0) >> 10));
    }
    return total;
}

/* ---- executable ranges: mprotect(PROT_EXEC) of anything else patches it first ---- */
struct range { uint64_t lo, hi; int owner; };
static struct range code_ranges[4096];
static int ncode;

static int is_code(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < ncode; i++)
        if (lo >= code_ranges[i].lo && hi <= code_ranges[i].hi) return 1;
    return 0;
}

void code_mark(uint64_t lo, uint64_t hi) {
    if (ncode < 4096) code_ranges[ncode++] = (struct range){ lo, hi, sys_mm_id() };
}

static int protect(void *addr, size_t len, int prot);
int code_protect(void *addr, size_t len, int prot) {
    lk();
    int r = protect(addr, len, prot);
    ul();
    return r;
}

static int protect(void *addr, size_t len, int prot) {
    uint64_t lo = (uint64_t)(uintptr_t)addr, hi = lo + len;
    if (txm) {
        if (!(prot & PROT_EXEC)) return mprotect(addr, len, prot);
        if (!code_in_arena(addr, len)) { errno = EACCES; return -1; }   /* no new code memory but whole libraries */
        mprotect(addr, len, PROT_READ | PROT_EXEC);   /* (back to how the debugger left it; may be refused) */
        return 0;
    }
    if ((prot & PROT_EXEC) && !is_code(lo, hi)) {
        if (mprotect(addr, len, PROT_READ | PROT_WRITE) != 0) return -1;
        int n = scan(addr, (uint8_t *)addr + len, "mprotect", NULL);
        pools_seal();
        if (n < 0) { errno = ENOMEM; return -1; }
        code_mark(lo, hi);
    }
    if ((prot & PROT_EXEC) && (prot & PROT_WRITE)) {
        if (lxl_trace) lxl_log("write+exec asked for %p: giving read+exec", addr);
        prot &= ~PROT_WRITE;
    }
    return mprotect(addr, len, prot);
}

/* Load code: mlen bytes at addr (inside a span from code_reserve), filled with filelen bytes of fd at off,
 * patched, made executable with prot. Returns 0 or -1 with errno. */
static int map_file(uint8_t *addr, size_t mlen, int fd, uint64_t off, size_t filelen, const char *name, int prot);
int code_map_file(uint8_t *addr, size_t mlen, int fd, uint64_t off, size_t filelen, const char *name, int prot) {
    lk();
    int r = map_file(addr, mlen, fd, off, filelen, name, prot);
    ul();
    return r;
}

/* p_vaddr - p_offset of the segment holding file offset off (0 if none): crash reports name addresses as the
 * file's own (objdump's), not as file offsets, which differ by this in rustup's binaries (0x10000) */
static uint64_t vaddr_delta(int fd, uint64_t off) {
    Elf64_Ehdr eh;
    if (fd < 0 || pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || !eh.e_phnum || eh.e_phnum > 64) return 0;
    Elf64_Phdr ph[64];
    if (pread(fd, ph, (size_t)eh.e_phnum * sizeof ph[0], (off_t)eh.e_phoff) != (ssize_t)((size_t)eh.e_phnum * sizeof ph[0])) return 0;
    for (int i = 0; i < eh.e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X) && off >= (ph[i].p_offset & ~0xFFFFull) &&
            off < ph[i].p_offset + ph[i].p_filesz)   /* (code is mapped here: the executable segment) */
            return ph[i].p_vaddr - ph[i].p_offset;
    return 0;
}

static int map_file(uint8_t *addr, size_t mlen, int fd, uint64_t off, size_t filelen, const char *name, int prot) {
    uint8_t *w;
    if (txm) {
        if (!code_in_arena(addr, mlen) && !arena_new(addr, mlen)) { errno = EACCES; return -1; }
        w = wp(addr);
    } else {
        if (mmap(addr, mlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) return -1;
        w = addr;
    }
    long got = lxl_read_all(fd, w, filelen, (off_t)off);
    if (got < 0) return -1;
    if (txm) memset(w + got, 0, mlen - (size_t)got);   /* the debugger left bytes in every page */
    if (code_patch(addr - off, off, off + (uint64_t)got, fd, name) < 0) { errno = ENOMEM; return -1; }
    code_mark((uint64_t)(uintptr_t)addr, (uint64_t)(uintptr_t)addr + mlen);
    code_note_object(name, (uint64_t)(uintptr_t)addr - off - vaddr_delta(fd, off), (uint64_t)(uintptr_t)addr + mlen);
    if (txm) {
        __builtin___clear_cache((char *)addr, (char *)addr + mlen);
        return 0;
    }
    return code_protect(addr, mlen, prot);
}

/* A memory space is given back (its process ended or called execve): forget its code; TXM: its spans are
 * emptied for the next program (code regions are never given back, see spans) */
void code_release_mm(int owner) {
    lk();
    for (int i = 0; i < nspans; i++)
        if (spans[i].in_use && spans[i].owner == owner) { span_wipe(&spans[i]); spans[i].in_use = 0; }
    int k = 0;
    for (int i = 0; i < npools; i++) {
        if (pools[i].owner != owner) { pools[k++] = pools[i]; continue; }
        gone_pool_size += pools[i].size;
        gone_pool_used += pools[i].used;
    }
    npools = k;
    k = 0;
    for (int i = 0; i < nobjects; i++) if (objects[i].owner != owner) objects[k++] = objects[i];
    nobjects = k;
    k = 0;
    for (int i = 0; i < ncode; i++) if (code_ranges[i].owner != owner) code_ranges[k++] = code_ranges[i];
    ncode = k;
    ul();
}

/* After a session (lxl_run) ended: forget all code; give its code memory back (release = 0 if threads may still be in it) */
void code_reset(int release) {
    lk();
    /* TXM: code regions are never given back (see spans); spans still in use are emptied for the next */
    for (int i = 0; release && i < nspans; i++)
        if (spans[i].in_use) { span_wipe(&spans[i]); spans[i].in_use = 0; }
    region_lo = region_hi = region_bytes = 0;
    n_reused = 0;
    npools = 0;
    gone_pool_size = gone_pool_used = 0;
    nobjects = 0;
    ncode = 0;
    n_svc = n_tp = n_x18 = n_x18_skipped = n_brk = n_regions = n_outside = 0;
    txm_seconds = 0;
    ul();
}
