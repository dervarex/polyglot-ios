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
#include "linux_abi.h"
#include <errno.h>
#include <dirent.h>
#include <glob.h>
#include <fcntl.h>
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
static struct arena arenas[2048];
static int narenas;
static int txm, fake_txm;
static double txm_seconds;   /* time spent waiting for the debugger */

static int fit_always;
void code_set_txm(int on) { txm = on; fake_txm = on && getenv("LXL_FAKE_TXM") != NULL; fit_always = getenv("LXL_FIT") != NULL; }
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

static int detached;   /* the debugger was let go (code_detach): no new code memory in this launch */
static uint8_t *region(uint8_t *at, size_t size, uint8_t **alias, int fake) {
    if (txm && detached) { errno = ENOMEM; return NULL; }   /* (code_detach: only what was prepared) */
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
    if (narenas == 2048) { lxl_log("more than 2048 code regions"); return NULL; }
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

/* where glibc's __environ of the current memory space is (0: no libc.so.6 there, or no such symbol). A fork
 * without a snapshot (sys.c: the parent has more than 256 MB) puts it back for the parent: Rust's Command sets
 * environ in the child before execvp, which would otherwise stay and point into memory the parent frees. */
uint64_t code_libc_environ(void) {
    static uint64_t value, ino, mtime;
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;
    uint64_t base = 0;
    int owner = sys_mm_id();
    lk();
    for (int i = nobjects - 1; i >= 0 && !base; i--)
        if (objects[i].owner == owner && !strcmp(objects[i].name, "libc.so.6")) base = objects[i].lo;
    ul();
    if (!base) return 0;
    char host[4096];
    if (path_host(L_AT_FDCWD, "/usr/lib/aarch64-linux-gnu/libc.so.6", host, sizeof host, 1)) return 0;
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    pthread_mutex_lock(&once);
    if (fstat(fd, &st) == 0 && ((uint64_t)st.st_ino != ino || (uint64_t)st.st_mtime != mtime)) {
        ino = (uint64_t)st.st_ino;
        mtime = (uint64_t)st.st_mtime;
        value = 0;
        Elf64_Ehdr eh;
        Elf64_Shdr *sh = NULL;
        if (pread(fd, &eh, sizeof eh, 0) == sizeof eh && !memcmp(eh.e_ident, ELFMAG, SELFMAG) && eh.e_shentsize == sizeof *sh &&
            eh.e_shnum && eh.e_shnum <= 256 && (sh = malloc((size_t)eh.e_shnum * sizeof *sh)) &&
            pread(fd, sh, (size_t)eh.e_shnum * sizeof *sh, (off_t)eh.e_shoff) == (ssize_t)((size_t)eh.e_shnum * sizeof *sh))
            for (int i = 0; i < eh.e_shnum && !value; i++) {
                if (sh[i].sh_type != 11 || sh[i].sh_link >= eh.e_shnum) continue;   /* SHT_DYNSYM, and its names */
                const Elf64_Shdr *ys = &sh[i], *ns = &sh[sh[i].sh_link];
                if (ys->sh_size > (8u << 20) || ns->sh_size > (8u << 20)) break;
                uint8_t *y = malloc(ys->sh_size);
                char *names = malloc(ns->sh_size + 1);
                if (y && names && pread(fd, y, ys->sh_size, (off_t)ys->sh_offset) == (ssize_t)ys->sh_size &&
                    pread(fd, names, ns->sh_size, (off_t)ns->sh_offset) == (ssize_t)ns->sh_size) {
                    names[ns->sh_size] = 0;
                    for (uint64_t k = 0; k + 24 <= ys->sh_size; k += 24) {   /* Elf64_Sym: name, info, other, shndx, value, size */
                        uint32_t nm;
                        uint64_t v;
                        memcpy(&nm, y + k, 4);
                        memcpy(&v, y + k + 8, 8);
                        if (v && nm < ns->sh_size && !strcmp(names + nm, "__environ")) { value = v; break; }
                    }
                }
                free(y);
                free(names);
            }
        free(sh);
    }
    uint64_t v = value;
    pthread_mutex_unlock(&once);
    close(fd);
    return v ? base + v : 0;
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

/* ---- spans (TXM) ----
 * A span is the address range of one loaded program file: [stub pool | image area | stub pool]. The pools and the
 * image's code segments are code memory (debugger regions), the rest ordinary memory. iOS never gives the range of a
 * debugger region back (munmap succeeds, the range stays taken and nothing can be mapped over it), so a span is kept
 * after its program ended, data parts emptied, and given to the next load: the same file gets its own span back (same
 * addresses, nothing new to prepare), another file one that it fits in (fit: its code segments on code memory, its
 * data on ordinary memory).
 *
 * The code plan: StikDebug answers requests only for a while after it attached (later a brk can stall the whole app
 * for minutes and end it with SIGTRAP; docs/jit.md), so the app prepares at launch every span and JIT reservation
 * that earlier launches used (the plan file, written as programs end) and then lets the debugger go (code_detach).
 * After that no request reaches the debugger: a file loads into its planned span or one it fits in, or fails
 * (ENOMEM) and is written into the plan, with the libraries it needs, for the next launch. */
struct span {
    uint64_t key[3];
    uint8_t *lo;
    size_t total, len, pool_lo, pool_hi, img, align;   /* img: image start - lo; len: what the loader reserved */
    size_t used_lo, used_hi;                            /* most stub pool bytes one load used (the plan sizes by it) */
    int in_use, owner, used, last, nx;                  /* used: in this launch; last: the launch it was last used in */
    uint64_t xoff[4], xlen[4];                          /* code asked for after the detach (image area offsets) */
    int nxs;                                            /* the file's code segments (image offsets), if known: the */
    uint64_t xs[8][2];                                  /* plan then keeps a span of exactly its size */
    char path[256];                                     /* guest path of the last file in it */
};
#define NSPAN 1024   /* (512 was reached in a Mac run of every language: the plan's hints, last in its list, were dropped) */
static struct span spans[NSPAN];
static void keep_entry(const struct span *s);
static int nspans;
#define CODE_HIGH 0x1000000000ull   /* the iPad's code at 0x70_0000_0000 faulted on its first instruction */
#define SPAN_ALIGN 65536ull         /* image starts and pool sizes: what Debian's arm64 files are aligned to */
static int save_soon;                /* something was found missing: the next save is not put off */
static long n_missing, n_fitted;    /* loads after that with no prepared code memory; loads into another file's span */
static int plan_dirty;   /* (fit_always, LXL_FIT=1: fit before making a new span also while the debugger is there) */
static long launch_no = 1;
static char plan_file[1024];
static double last_save;
#define PLAN_KEEP 40                /* launches a span stays in the plan without being used (10 until 2026-12-29: a self-test
                                     * relaunched 16 times in 20 minutes and dpkg-deb, last used before, was gone; the budget
                                     * keeps the most recently used first anyway) */
static char (*wanted)[256];         /* files that found no code memory (with what they need): next launch */
static int nwanted;

static int file_key(int fd, uint64_t k[3]) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) return 0;
    k[0] = (uint64_t)st.st_dev;
    k[1] = (uint64_t)st.st_ino;
    k[2] = (uint64_t)st.st_size ^ ((uint64_t)st.st_mtime << 24);
    return 1;
}
static int path_key(const char *gpath, uint64_t k[3]) {
    char host[4096];
    if (path_host(L_AT_FDCWD, gpath, host, sizeof host, 1) != 0) return 0;
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int r = file_key(fd, k);
    close(fd);
    return r;
}

static void fd_guest(int fd, char *out, size_t n) {
    char host[4096];
    out[0] = 0;
    if (fd < 0) return;
#ifdef __APPLE__
    if (fcntl(fd, F_GETPATH, host) == 0) path_guest_of_host(host, out, n);
#else
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t k = readlink(link, host, sizeof host - 1);
    if (k > 0) { host[k] = 0; path_guest_of_host(host, out, n); }
#endif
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

static uint8_t *pool_hi_of(const struct span *s) { return s->lo + s->total - s->pool_hi; }

static void span_take(struct span *s, size_t img) {
    s->in_use = 1;
    s->owner = sys_mm_id();
    s->used = 1;
    s->img = img;
    s->last = (int)launch_no;
    code_pool(s->lo, s->pool_lo, 1);
    code_pool(pool_hi_of(s), s->pool_hi, 0);
    plan_dirty = 1;
}

/* LXL_TEST_FAIL_PLACE / LXL_TEST_FAIL_REGION=1,5: those calls of a launch's preparation fail (counted from 1), to
 * test that it goes on past failures and keeps what it could not make in the plan (test/plan.sh) */
static int place_calls, region_calls;
static int test_fail(const char *name, int *calls) {
    const char *e = getenv(name);
    if (!e) return 0;
    int k = ++*calls;
    for (const char *q = e; *q;) {
        char *end;
        long v = strtol(q, &end, 10);
        if (end == q) break;
        if (v == k) return 1;
        q = *end == ',' ? end + 1 : end;
    }
    return 0;
}

static uint8_t *map_free_at(uint8_t *addr, size_t len);

/* Code must stay below CODE_HIGH on Apple (LXL_ALLOW_HIGH=1: anywhere); LXL_CODE_HIGH=<address> sets a limit
 * elsewhere too, to test the placement below under qemu. 0: no limit. */
static uint64_t code_high(void) {
    const char *e = getenv("LXL_CODE_HIGH");
    if (e) return strtoull(e, NULL, 0);
#ifdef __APPLE__
    if (!getenv("LXL_ALLOW_HIGH")) return CODE_HIGH;
#endif
    return 0;
}

/* The free address ranges from 4 GB up to high, lowest first (Apple: the task's VM regions; Linux: /proc/self/maps) */
static int free_below(uint64_t high, uint64_t (*h)[2], int max) {
    int n = 0;
    uint64_t prev = 0x100000000ull;
#ifdef __APPLE__
    vm_address_t a = 0;
    for (;;) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) break;
        if (a >= high) break;
        if (a > prev && n < max) { h[n][0] = prev; h[n][1] = a; n++; }
        if (a + size > prev) prev = a + size;
        a += size;
    }
#else
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    while (f && fgets(line, sizeof line, f)) {
        unsigned long long lo, hi;
        if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
        if (lo >= high) break;
        if (lo > prev && n < max) { h[n][0] = prev; h[n][1] = lo; n++; }
        if (hi > prev) prev = hi;
    }
    if (f) fclose(f);
#endif
    if (prev < high && n < max) { h[n][0] = prev; h[n][1] = high; n++; }
    return n;
}

/* what the address space below high looks like (logged once a launch, when code found no room there) */
static int vm_logged;
static void log_address_space(uint64_t high) {
    if (vm_logged++) return;
    static uint64_t h[2048][2];
    int n = free_below(high, h, 2048);
    uint64_t free = 0, big[6][2] = {{0}};
    for (int i = 0; i < n; i++) {
        uint64_t len = h[i][1] - h[i][0];
        free += len;
        for (int k = 0; k < 6; k++)
            if (len > big[k][1] - big[k][0]) { memmove(big[k + 1], big[k], (size_t)(5 - k) * sizeof big[0]); big[k][0] = h[i][0]; big[k][1] = h[i][1]; break; }
    }
    char b[700];
    int w = snprintf(b, sizeof b, "address space below %llu GB: %llu MB free in %d ranges; largest:", (unsigned long long)(high >> 30),
                     (unsigned long long)(free >> 20), n);
    for (int k = 0; k < 6 && big[k][1] && w < 600; k++)
        w += snprintf(b + w, sizeof b - w, " %llu MB at %#llx,", (unsigned long long)((big[k][1] - big[k][0]) >> 20), (unsigned long long)big[k][0]);
#ifdef __APPLE__
    /* and the big regions in it, with their kind (VM_MEMORY_* tag: 30 stack, 32/35 shared region, 1-12 malloc) */
    w += snprintf(b + w, sizeof b - w, " regions of 256 MB and more:");
    vm_address_t a = 0x100000000ull;
    while (a < high && w < 650) {
        vm_size_t size = 0;
        natural_t depth = 0;
        struct vm_region_submap_info_64 info;
        mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &a, &size, &depth, (vm_region_recurse_info_t)&info, &cnt) != KERN_SUCCESS) break;
        if (a >= high) break;
        if (size >= (256u << 20)) w += snprintf(b + w, sizeof b - w, " %#llx %llu MB tag %u,", (unsigned long long)a, (unsigned long long)(size >> 20), info.user_tag);
        a += size;
    }
#endif
    lxl_log("%s", b);
}

/* total bytes, no-access, such that lo + img is a multiple of align: where the system picks, or below code_high(),
 * in the lowest free range where it fits, at an exact address (never over anything). (Until 2026-12-29 lxl took
 * what the system offered and, when that was above 64 GB, asked again with hints at 4, 6, 8 ... GB: the kernel
 * takes a hint only where that exact range is free, so spans landed on those boundaries, where the JVM looks for
 * its heap and class space (4 GB-aligned, 32 GB), and Java no longer started: "Could not allocate compressed class
 * space". Packed from the bottom, code leaves the rest of the low address space in one piece.) */
static uint8_t *place(size_t total, size_t img, size_t align) {
    if (test_fail("LXL_TEST_FAIL_PLACE", &place_calls)) {
        lxl_log("(test) no place for %zu MB", total >> 20);
        errno = ENOMEM;
        return NULL;
    }
    uint64_t high = code_high();
    if (!high) {
        uint8_t *m = mmap(NULL, total + align, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m == MAP_FAILED) return NULL;
        uint8_t *lo = (uint8_t *)(uintptr_t)(round_up((uint64_t)(uintptr_t)m + img, align) - img);
        if (lo > m) munmap(m, (size_t)(lo - m));
        if (m + total + align > lo + total) munmap(lo + total, (size_t)(m + total + align - (lo + total)));
        return lo;
    }
    static uint64_t h[2048][2];   /* (under the code lock) */
    int n = free_below(high, h, 2048);
    for (int i = 0; i < n; i++) {
        uint64_t lo = round_up(h[i][0] + img, align) - img;
        if (lo < h[i][0]) continue;
        /* (a range the kernel will not give: the next aligned place, at most a few times) */
        for (int t = 0; t < 4 && lo + total <= h[i][1]; t++, lo += align) {
            uint8_t *m = map_free_at((uint8_t *)(uintptr_t)lo, total);
            if (!m) continue;
            if (mprotect(m, total, PROT_NONE) != 0) { munmap(m, total); continue; }
            return m;
        }
    }
    lxl_log("no room for %zu MB of code below %llu GB (code above 64 GB faulted on the iPad)", total >> 20,
            (unsigned long long)(high >> 30));
    log_address_space(high);
    errno = ENOMEM;
    return NULL;
}

/* for jit.c: a code cache's reservation (no-access) where code can run, or NULL */
uint8_t *code_place(size_t len) {
    lk();
    uint8_t *r = place(len, 0, 16384);
    ul();
    return r;
}

static size_t pool_for(size_t len) {   /* rustc 1.85: 2.3 MB of stubs for 209 MB of code memory with len/8 pools;
                                        * len/32 leaves ~4x that */
    size_t p = len / 32 < (512u << 10) ? (512u << 10) : len / 32 > (16u << 20) ? (16u << 20) : len / 32;
    return round_up(p, SPAN_ALIGN);
}

/* ---- a file's layout from its program headers: segments relative to its image start, in whole pages ---- */
struct layout { int n; struct { uint64_t lo, hi; int x; } seg[16]; uint64_t extent, align, code; };
static int layout_of(int fd, struct layout *L) {   /* 0, or -1: not an ELF file lxl can load */
    Elf64_Ehdr eh;
    Elf64_Phdr ph[64];
    if (fd < 0 || pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || !eh.e_phnum || eh.e_phnum > 64) return -1;
    size_t sz = (size_t)eh.e_phnum * sizeof ph[0];
    if (pread(fd, ph, sz, (off_t)eh.e_phoff) != (ssize_t)sz) return -1;
    uint64_t lo = ~0ull;
    for (int i = 0; i < eh.e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && round_down(ph[i].p_vaddr, lxl_page) < lo) lo = round_down(ph[i].p_vaddr, lxl_page);
    memset(L, 0, sizeof *L);
    L->align = SPAN_ALIGN;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (L->n == 16) return -1;
        uint64_t a = round_down(ph[i].p_vaddr, lxl_page) - lo, b = round_up(ph[i].p_vaddr + ph[i].p_memsz, lxl_page) - lo;
        if (L->n && a < L->seg[L->n - 1].hi) return -1;   /* (two segments in one page: lxl refuses the file) */
        L->seg[L->n].lo = a;
        L->seg[L->n].hi = b;
        L->seg[L->n].x = (ph[i].p_flags & PF_X) != 0;
        if (L->seg[L->n].x) L->code += b - a;
        L->n++;
        if (b > L->extent) L->extent = b;
        if (ph[i].p_align > L->align && ph[i].p_align <= (2u << 20)) L->align = ph[i].p_align;
    }
    return L->n ? 0 : -1;
}

/* how much ld.so maps of fd at once: its image, page-rounded (0: not an ELF file lxl loads). A mapping of another
 * length is not a library load (rustc maps a dylib whole to read its metadata). */
size_t code_image_len(int fd) {
    struct layout L;
    return layout_of(fd, &L) == 0 ? (size_t)L.extent : 0;
}
/* is len what ld.so reserves for fd's image (the image and up to two alignments more)? */
int code_resv_fits(int fd, size_t len) {
    struct layout L;
    return layout_of(fd, &L) == 0 && len >= L.extent && len <= L.extent + 2 * L.align + 65536;
}

/* can the image of L start at p in span s (the loader reserving len bytes there): its code segments on code memory
 * (not the stub pools), everything else off it */
static int fits_at(const struct span *s, const struct layout *L, uint8_t *p, size_t len) {
    uint8_t *a0 = s->lo + s->pool_lo, *a1 = pool_hi_of(s);
    if (p < a0 || p + L->extent > a1 || p + len > s->lo + s->total) return 0;
    for (int i = 0; i < L->n; i++) {
        uint8_t *x = p + L->seg[i].lo;
        size_t n = (size_t)(L->seg[i].hi - L->seg[i].lo);
        if (L->seg[i].x ? !arena_of(x, n) : code_overlaps_arena(x, n)) return 0;
    }
    return 1;
}

/* a place for L in free span s: its first code segment ends near the end of a code region there (the data that
 * follows it then lies past that region) */
static uint8_t *place_in(const struct span *s, const struct layout *L, size_t len) {
    int x0 = 0;
    while (x0 < L->n && !L->seg[x0].x) x0++;
    if (x0 == L->n) return NULL;
    uint64_t a0 = (uint64_t)(uintptr_t)(s->lo + s->pool_lo), a1 = (uint64_t)(uintptr_t)pool_hi_of(s);
    for (int i = 0; i < narenas; i++) {
        uint64_t lo = (uint64_t)(uintptr_t)arenas[i].rx, hi = lo + arenas[i].size;
        if (lo < a0) lo = a0;
        if (hi > a1) hi = a1;
        if (hi <= lo || hi - lo < L->seg[x0].hi - L->seg[x0].lo) continue;
        uint64_t top = round_down(hi - L->seg[x0].hi, L->align);
        for (int k = 0; k < 8 && top + L->seg[x0].lo >= lo && top >= a0; k++, top -= L->align)
            if (fits_at(s, L, (uint8_t *)(uintptr_t)top, len)) return (uint8_t *)(uintptr_t)top;
    }
    return NULL;
}

/* the smallest free span L fits in: first spans of no file (from the plan), then any free one */
static int spare_copy(const struct span *s) {   /* another free span is kept for s's file */
    for (int i = 0; i < nspans; i++)
        if (&spans[i] != s && !spans[i].in_use && !memcmp(spans[i].key, s->key, sizeof s->key)) return 1;
    return 0;
}

/* a free span L fits in: first those of no file (spans for new files, files gone), then those of files that have
 * another one free, last any (the file it was kept for may then find none: noted as missing, prepared next time) */
static uint8_t *fit(const struct layout *L, size_t len, struct span **out) {
    struct span *best = NULL;
    uint8_t *bp = NULL;
    for (int pass = 0; pass < 3 && !best; pass++)
        for (int i = 0; i < nspans; i++) {
            struct span *s = &spans[i];
            if (s->in_use || (pass == 0) != (s->key[0] == ~0ull) || (best && s->total >= best->total)) continue;
            if (pass == 1 && !spare_copy(s)) continue;
            if ((s->pool_lo + s->pool_hi) * 40 < L->code) continue;   /* (stubs: about 1-2% of the code) */
            uint8_t *p = place_in(s, L, len);
            if (p) { best = s; bp = p; }
        }
    *out = best;
    return bp;
}

static void span_layout(struct span *s, const struct layout *L) {
    s->nxs = 0;
    for (int i = 0; i < L->n && s->nxs < 8; i++)
        if (L->seg[i].x) { s->xs[s->nxs][0] = L->seg[i].lo; s->xs[s->nxs][1] = L->seg[i].hi - L->seg[i].lo; s->nxs++; }
}

/* ---- what a file needs: DT_NEEDED, found as ld.so would (RUNPATH, then Debian's directories) ---- */
#define PT_DYNAMIC_ 2
enum { DT_NEEDED_ = 1, DT_STRTAB_ = 5, DT_STRSZ_ = 10, DT_RPATH_ = 15, DT_RUNPATH_ = 29 };
static int file_exists(const char *gpath) {
    char host[4096];
    struct stat st;
    return path_host(L_AT_FDCWD, gpath, host, sizeof host, 1) == 0 && stat(host, &st) == 0 && S_ISREG(st.st_mode);
}
static int resolve_lib(const char *name, const char *runpath, const char *origin, char *out, size_t n) {
    if (strchr(name, '/')) { snprintf(out, n, "%s", name); return file_exists(out); }
    static const char *dflt = "/lib/aarch64-linux-gnu:/usr/lib/aarch64-linux-gnu:/lib:/usr/lib:"
                              "/usr/local/lib/aarch64-linux-gnu:/usr/local/lib";
    const char *lists[2] = { runpath, dflt };
    for (int l = 0; l < 2; l++)
        for (const char *p = lists[l]; p && *p; ) {
            const char *e = strchr(p, ':');
            size_t k = e ? (size_t)(e - p) : strlen(p);
            char dir[1024];
            if (k && k < sizeof dir) {
                memcpy(dir, p, k);
                dir[k] = 0;
                char *o = strstr(dir, "$ORIGIN"), *o2 = strstr(dir, "${ORIGIN}");
                char d2[1200];
                int w;
                if (o2) { *o2 = 0; w = snprintf(d2, sizeof d2, "%s%s%s", dir, origin, o2 + 9); }
                else if (o) { *o = 0; w = snprintf(d2, sizeof d2, "%s%s%s", dir, origin, o + 7); }
                else w = snprintf(d2, sizeof d2, "%s", dir);
                if (w > 0 && (size_t)w < sizeof d2 && (size_t)snprintf(out, n, "%s/%s", d2, name) < n && file_exists(out)) return 1;
            }
            p = e ? e + 1 : NULL;
        }
    return 0;
}
/* the interpreter and the libraries gpath names, as guest paths; returns how many (up to max) */
static int needs_of(const char *gpath, char (*out)[256], int max) {
    char host[4096];
    if (path_host(L_AT_FDCWD, gpath, host, sizeof host, 1) != 0) return 0;
    int fd = open(host, O_RDONLY | O_CLOEXEC), n = 0;
    if (fd < 0) return 0;
    Elf64_Ehdr eh;
    Elf64_Phdr ph[64];
    uint64_t *dyn = NULL;
    char *str = NULL;
    if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) ||
        eh.e_phentsize != sizeof(Elf64_Phdr) || !eh.e_phnum || eh.e_phnum > 64 ||
        pread(fd, ph, (size_t)eh.e_phnum * sizeof ph[0], (off_t)eh.e_phoff) != (ssize_t)((size_t)eh.e_phnum * sizeof ph[0])) goto out;
    int di = -1;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type == PT_INTERP && ph[i].p_filesz < 255 && n < max &&
            pread(fd, out[n], ph[i].p_filesz, (off_t)ph[i].p_offset) == (ssize_t)ph[i].p_filesz) {
            out[n][ph[i].p_filesz] = 0;
            n++;
        }
        if (ph[i].p_type == PT_DYNAMIC_) di = i;
    }
    if (di < 0 || ph[di].p_filesz > (1u << 20)) goto out;
    size_t nd = ph[di].p_filesz / 16;
    dyn = malloc(nd * 16 + 16);
    if (!dyn || pread(fd, dyn, nd * 16, (off_t)ph[di].p_offset) != (ssize_t)(nd * 16)) goto out;
    uint64_t strtab = 0, strsz = 0;
    for (size_t i = 0; i < nd && dyn[2 * i]; i++) {
        if (dyn[2 * i] == DT_STRTAB_) strtab = dyn[2 * i + 1];
        if (dyn[2 * i] == DT_STRSZ_) strsz = dyn[2 * i + 1];
    }
    uint64_t soff = ~0ull;
    for (int i = 0; i < eh.e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && strtab >= ph[i].p_vaddr && strtab < ph[i].p_vaddr + ph[i].p_filesz)
            soff = strtab - ph[i].p_vaddr + ph[i].p_offset;
    if (soff == ~0ull || !strsz || strsz > (4u << 20) || !(str = malloc(strsz + 1)) ||
        pread(fd, str, strsz, (off_t)soff) != (ssize_t)strsz) goto out;
    str[strsz] = 0;
    const char *runpath = NULL;
    for (size_t i = 0; i < nd && dyn[2 * i]; i++)
        if ((dyn[2 * i] == DT_RUNPATH_ || (dyn[2 * i] == DT_RPATH_ && !runpath)) && dyn[2 * i + 1] < strsz) runpath = str + dyn[2 * i + 1];
    char origin[256];
    snprintf(origin, sizeof origin, "%s", gpath);
    char *slash = strrchr(origin, '/');
    if (slash) *slash = 0;
    for (size_t i = 0; i < nd && dyn[2 * i] && n < max; i++)
        if (dyn[2 * i] == DT_NEEDED_ && dyn[2 * i + 1] < strsz && resolve_lib(str + dyn[2 * i + 1], runpath, origin, out[n], 256)) n++;
out:
    free(dyn);
    free(str);
    close(fd);
    return n;
}

static int any_span_of(const char *gpath);
static int free_span_of(const char *gpath);
static uint64_t code_of(const char *gpath) {   /* bytes of code in a file (0: unknown) */
    char host[4096];
    struct layout L;
    if (path_host(L_AT_FDCWD, gpath, host, sizeof host, 1) != 0) return 0;
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    uint64_t c = layout_of(fd, &L) == 0 ? L.code : 0;
    close(fd);
    return c;
}
static uint64_t (*wanted_key)[3];   /* (the same file under two names is wanted once) */
static int times_wanted(const char *g) {
    uint64_t k[3];
    int have = wanted_key && path_key(g, k), n = 0;
    for (int i = 0; i < nwanted; i++)
        if (!strcmp(wanted[i], g) || (have && !memcmp(wanted_key[i], k, sizeof k))) n++;
    return n;
}
static int is_wanted(const char *g) {
    uint64_t k[3];
    int have = wanted_key && path_key(g, k);
    for (int i = 0; i < nwanted; i++)
        if (!strcmp(wanted[i], g) || (have && !memcmp(wanted_key[i], k, sizeof k))) return 1;
    return 0;
}
/* gpath (one more span: a file can run several times at once) and what it needs that has no free span now (the
 * other running copies have theirs), for the next launch */
static void want(const char *gpath, int self) {   /* self = 0: only what gpath needs */
    if (!wanted && !(wanted = calloc(256, sizeof *wanted))) return;
    if (!wanted_key && !(wanted_key = calloc(256, sizeof *wanted_key))) return;
    char (*q)[256] = calloc(64, sizeof *q);
    if (!q) return;
    int nq = 0, head = 0;
    /* (a file that has a span missed: another copy of it runs at once, so of its libraries too; those with every
     * copy in use now get one more: clippy-driver runs rustc while it has librustc_driver and LLVM loaded, and
     * learning one copy per relaunch took four) */
    int copy = self && any_span_of(gpath);
    snprintf(q[nq++], 256, "%s", gpath);
    while (head < nq && nwanted < 256) {
        char g[256];
        snprintf(g, sizeof g, "%s", q[head++]);
        /* (a library this program has loaded already: not again, unless it is a copy all of whose spans are in use) */
        if (head > 1 && (is_wanted(g) || (any_span_of(g) && !(copy && !free_span_of(g))))) continue;
        /* (each miss is a copy running at once, up to 8; of a big file such as LLVM one more a launch: a script
         * that runs the compiler again and again would otherwise ask for a copy each time) */
        if (head == 1 && self && times_wanted(g) >= (code_of(g) >= (16u << 20) ? 1 : 8)) continue;
        if (head > 1 || self) {
            if (!path_key(g, wanted_key[nwanted])) memset(wanted_key[nwanted], 0xff, sizeof wanted_key[0]);
            snprintf(wanted[nwanted++], 256, "%s", g);
        }
        char need[32][256];
        int k = needs_of(g, need, 32);
        for (int i = 0; i < k && nq < 64; i++) memcpy(q[nq++], need[i], 256);
    }
    free(q);
}

static __thread char loading[256];   /* the program this thread starts (lxl_exec_image) */
void code_loading(const char *gpath) { snprintf(loading, sizeof loading, "%s", gpath); }

/* a program that missed: the other programs next to it too, when they are few (a toolchain's bin: cargo runs
 * cargo-clippy, that clippy-driver, that rustc; each found missing in turn cost a relaunch), never /usr/bin */
static int loaded_by_lxl(const char *gpath);
static void want_siblings(const char *gpath) {
    const char *slash = strrchr(gpath, '/');
    char dir[256], host[4096];
    if (!slash || slash == gpath || (size_t)(slash - gpath) >= sizeof dir || !loaded_by_lxl(gpath)) return;
    memcpy(dir, gpath, (size_t)(slash - gpath));
    dir[slash - gpath] = 0;
    if (path_host(L_AT_FDCWD, dir, host, sizeof host, 1) != 0) return;
    DIR *d = opendir(host);
    if (!d) return;
    char names[32][128];
    int n = 0, many = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        if (n == 32) { many = 1; break; }
        if (strlen(de->d_name) < sizeof names[0]) snprintf(names[n++], sizeof names[0], "%s", de->d_name);
    }
    closedir(d);
    if (many) return;
    for (int i = 0; i < n && nwanted < 256; i++) {
        char g[256];
        if (snprintf(g, sizeof g, "%s/%s", dir, names[i]) >= (int)sizeof g || !strcmp(g, gpath)) continue;
        if (is_wanted(g) || any_span_of(g) || !loaded_by_lxl(g) || !strncmp(names[i], "ld-linux", 8)) continue;
        want(g, 1);
    }
}

static void missing(int fd) {
    char g[256];
    fd_guest(fd, g, sizeof g);
    n_missing++;
    lxl_log("%s needs code memory that was not prepared at launch (relaunch through StikDebug: then it is)", g[0] ? g : "a program");
    if (g[0]) { want(g, 1); want_siblings(g); }
    if (loading[0] && strcmp(loading, g)) want(loading, 0);   /* (and its libraries: ld.so would load them next) */
    plan_dirty = save_soon = 1;
}

/* ELF files written or renamed into place in this launch (an install, a build): when something is missing anyway,
 * the next launch prepares their spans too, so a program the install brings does not need a relaunch of its own */
static char (*newf)[256];
static int nnewf;
void code_new_file(const char *host) {
    if (!txm || !host) return;
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    Elf64_Ehdr eh;
    struct stat st;
    int elf = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && pread(fd, &eh, sizeof eh, 0) == sizeof eh &&
              !memcmp(eh.e_ident, ELFMAG, SELFMAG) && eh.e_type == ET_DYN && eh.e_machine == EM_AARCH64;
    close(fd);
    if (!elf) return;
    char g[256];
    path_guest_of_host(host, g, sizeof g);
    lk();
    if (!newf) newf = calloc(256, sizeof *newf);
    int i = 0;
    while (newf && i < nnewf && strcmp(newf[i], g)) i++;
    if (newf && i == nnewf && nnewf < 256) snprintf(newf[nnewf++], 256, "%s", g);
    ul();
}
void code_closing(int fd) {   /* fd is being closed: written to? */
    int fl = fcntl(fd, F_GETFL);
    struct stat st;
    if (!txm || fl < 0 || (fl & O_ACCMODE) == O_RDONLY || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4096) return;
    char host[4096];
#ifdef __APPLE__
    if (fcntl(fd, F_GETPATH, host) != 0) return;
#else
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t k = readlink(link, host, sizeof host - 1);
    if (k <= 0) return;
    host[k] = 0;
#endif
    code_new_file(host);
}
static char (*guessed)[256];   /* new files to prepare next launch: kept 2 launches if not used */
static int nguessed;
static int any_span_of(const char *gpath) {
    uint64_t k[3];
    if (!path_key(gpath, k)) return 1;   /* (gone again: a test program of a configure script) */
    for (int i = 0; i < nspans; i++) if (!memcmp(spans[i].key, k, sizeof k)) return 1;
    return 0;
}
static int free_span_of(const char *gpath) {   /* a span of gpath that no program uses now */
    uint64_t k[3];
    if (!path_key(gpath, k)) return 1;
    for (int i = 0; i < nspans; i++) if (!spans[i].in_use && !memcmp(spans[i].key, k, sizeof k)) return 1;
    return 0;
}
static void guess_new(void) {   /* (with lk) */
    if (!n_missing || !nnewf) return;
    if (!guessed && !(guessed = calloc(256, sizeof *guessed))) return;
    for (int i = 0; i < nnewf && nguessed < 256; i++)
        if (!is_wanted(newf[i]) && !any_span_of(newf[i])) snprintf(guessed[nguessed++], 256, "%s", newf[i]);
    nnewf = 0;
}

/* Address space for an image of len bytes with stub pools right before and after it; returns the image start.
 * fd: the file it is loaded from (TXM: its own span again, or one it fits in), or -1.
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
        len = round_up(len, 16384);
        uint64_t k[3] = { ~0ull, 0, 0 };
        int keyed = file_key(fd, k);
        for (int i = 0; keyed && i < nspans; i++) {
            struct span *s = &spans[i];
            if (s->in_use || s->len != len || memcmp(s->key, k, sizeof k)) continue;
            n_reused++;
            span_take(s, s->img);
            return s->lo + s->img;
        }
        struct layout L;
        int have = layout_of(fd, &L) == 0 && L.extent <= len;
        if (have && (detached || fit_always)) {
            struct span *s;
            uint8_t *p = fit(&L, len, &s);
            if (p) {
                n_fitted++;
                if (s->key[0] != ~0ull) keep_entry(s);   /* (its file gets its span back next launch) */
                memcpy(s->key, k, sizeof k);
                s->len = len;
                s->nx = 0;
                fd_guest(fd, s->path, sizeof s->path);
                span_layout(s, &L);
                span_take(s, (size_t)(p - s->lo));
                if (lxl_trace || lxl_log_exec) lxl_log("%s: in prepared code memory at %p", s->path, p);
                return p;
            }
        }
        if (detached) { missing(fd); errno = ENOMEM; return NULL; }
        size_t pool = pool_for(len), area = round_up(len, SPAN_ALIGN), total = pool + area + pool;
        uint8_t *r = place(total, pool, have ? L.align : SPAN_ALIGN);
        if (!r) return NULL;
        if (!arena_new(r, pool) || !arena_new(r + total - pool, pool)) { errno = ENOMEM; return NULL; }
        if (nspans < NSPAN) {
            struct span *s = &spans[nspans++];
            memset(s, 0, sizeof *s);
            memcpy(s->key, k, sizeof k);
            s->lo = r;
            s->total = total;
            s->len = len;
            s->pool_lo = s->pool_hi = pool;
            s->align = have ? L.align : SPAN_ALIGN;
            fd_guest(fd, s->path, sizeof s->path);
            if (have) span_layout(s, &L);
            span_take(s, pool);
        } else {
            lxl_log("more than %d library spans: this one's address range is lost for good", NSPAN);
            code_pool(r, pool, 1);
            code_pool(r + total - pool, pool, 0);
        }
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
    /* the closest pool with room: the file's own (its span's), so what a span's pools hold is what its file needs,
     * whatever was loaded next to it (the code plan sizes pools by that) */
    for (;;) {
        struct pool *best = NULL;
        uint64_t bd = ~0ull;
        for (int i = 0; i < npools; i++) {
            struct pool *p = &pools[i];
            if (p->owner != owner || p->state == 2 || p->size - p->used < bytes) continue;
            uint8_t *s = p->down ? p->lo + p->size - p->used - bytes : p->lo + p->used;
            if (!reach(s, site) || !reach(s + bytes, site)) continue;
            uint64_t d = s > site ? (uint64_t)(s - site) : (uint64_t)(site - s);
            if (d < bd) { bd = d; best = p; }
        }
        if (!best) break;
        if (pool_open(best) != 0) { best->state = 2; continue; }
        uint8_t *s = best->down ? best->lo + best->size - best->used - bytes : best->lo + best->used;
        best->used += bytes;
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
        if (!(prot & (PROT_EXEC | PROT_WRITE)) && code_overlaps_arena(addr, len)) {
            /* code memory stays read+exec: ld.so makes the holes of a library no-access, over code memory that a
             * span prepared at launch already has (lxl reads and patches the code there next) */
            for (uint64_t a = lo; a < hi; ) {
                struct arena *in = arena_of((uint8_t *)(uintptr_t)a, 1);
                if (in) { a = (uint64_t)(uintptr_t)in->rx + in->size; continue; }
                uint64_t b = a;
                while (b < hi && !arena_of((uint8_t *)(uintptr_t)b, 1)) b += lxl_page;
                if (b > hi) b = hi;
                if (mprotect((void *)(uintptr_t)a, b - a, prot) != 0) return -1;
                a = b;
            }
            return 0;
        }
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
    if (r != 0 && errno == ENOMEM && detached) {   /* (its stub pools were too small: they grow next launch) */
        n_missing++;
        plan_dirty = save_soon = 1;
        lxl_log("%s needs more stub memory than was prepared at launch (relaunch through StikDebug: then it is)", name);
        errno = ENOMEM;
    }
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
        if (!code_in_arena(addr, mlen) && !arena_new(addr, mlen)) {
            if (detached) {   /* (a planned span without this part: the next launch prepares it) */
                for (int i = 0; i < nspans; i++) {
                    struct span *s = &spans[i];
                    uint8_t *a0 = s->lo + s->pool_lo;
                    if (addr < a0 || addr + mlen > pool_hi_of(s) || s->nx == 4) continue;
                    s->xoff[s->nx] = (uint64_t)(addr - a0);
                    s->xlen[s->nx++] = mlen;
                    plan_dirty = 1;
                }
                n_missing++;
                lxl_log("%s: %zu KB of its code at %p were not prepared at launch (relaunch through StikDebug: then they are)",
                        name, mlen >> 10, addr);
            }
            errno = EACCES;
            return -1;
        }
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
    for (int i = 0; i < npools; i++)   /* how much of its spans' stub pools a load used (the plan sizes pools by it) */
        for (int k = 0; k < nspans && pools[i].owner == owner; k++) {
            struct span *s = &spans[k];
            if (!s->in_use || s->owner != owner) continue;
            if (pools[i].lo == s->lo && pools[i].used > s->used_lo) s->used_lo = pools[i].used;
            if (pools[i].lo == pool_hi_of(s) && pools[i].used > s->used_hi) s->used_hi = pools[i].used;
        }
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
    code_plan_save(0);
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

/* a span's plan line (malloc'ed; NULL: not kept) */
static char *span_line(const struct span *s) {
    if (!s->used && launch_no - s->last > PLAN_KEEP) return NULL;
    char *b = malloc(16384);
    if (!b) return NULL;
    int w = 0;
    uint64_t a0 = (uint64_t)(uintptr_t)(s->lo + s->pool_lo), a1 = (uint64_t)(uintptr_t)pool_hi_of(s);
    uint64_t r[40][2], area = a1 - a0, img = s->img - s->pool_lo;
    int n = 0;
    if (s->nxs) {   /* the file's own shape (a span it was fitted into may be much bigger) */
        for (int k = 0; k < s->nxs; k++) { r[n][0] = s->xs[k][0]; r[n][1] = s->xs[k][1]; n++; }
        for (int k = 0; k < s->nx; k++)
            if (s->xoff[k] >= img) { r[n][0] = s->xoff[k] - img; r[n][1] = s->xlen[k]; n++; }
        area = round_up(s->len, SPAN_ALIGN);
        img = 0;
    } else {
        for (int k = 0; k < narenas && n < 36; k++) {
            uint64_t lo = (uint64_t)(uintptr_t)arenas[k].rx, hi = lo + arenas[k].size;
            if (lo < a0) lo = a0;
            if (hi > a1) hi = a1;
            if (lo < hi) { r[n][0] = lo - a0; r[n][1] = hi - lo; n++; }
        }
        for (int k = 0; k < s->nx; k++) { r[n][0] = s->xoff[k]; r[n][1] = s->xlen[k]; n++; }
    }
    size_t plo = s->pool_lo, phi = s->pool_hi;
    if (s->nxs && plo != phi) plo = phi = plo > phi ? plo : phi;
    w += snprintf(b + w, 16384 - w, "s %d %llu %llu %llu %llu %zu %zu %zu %zu %zu %zu %d", s->used ? (int)launch_no : s->last,
            (unsigned long long)s->key[1], (unsigned long long)s->key[2], (unsigned long long)area,
            (unsigned long long)img, s->len, s->align, plo, phi, s->used_lo, s->used_hi, n);
    for (int k = 0; k < n && w < 16000; k++) w += snprintf(b + w, 16384 - w, " %llx:%llx", (unsigned long long)r[k][0], (unsigned long long)r[k][1]);
    snprintf(b + w, 16384 - w, "\t%s\n", s->key[0] == ~0ull ? "" : s->path);
    return b;
}
static char *kept[256];   /* plan lines of spans that another file was fitted into */
static int nkept;
/* plan lines of spans this launch's preparation could not make (no address space, or the debugger did not make a
 * region): saved as they were, or one failure would make the next launch forget them (the iPad, 2026-12-27: one
 * launch prepared nothing, and the next one only what that launch had missed) */
static struct carried { uint64_t key[3]; char *line; } *carried;
static int ncarried;
static void keep_entry(const struct span *s) {
    char *l = nkept < 256 ? span_line(s) : NULL;
    if (l) kept[nkept++] = l;
}

/* ---- the code plan (see spans): saved as programs end, prepared at the next launch ----
 * lxl-plan 1 <launch>
 * s <last> <ino> <key2> <area> <img> <len> <align> <pool_lo> <pool_hi> <used_lo> <used_hi> <n> <off:len>... \t<path>
 *     (a span: its image area and stub pools; code regions as image area offsets; key2 = size ^ mtime << 24)
 * w \t<path>     a file that found no code memory (prepared from its program headers)
 * n \t<path>     an ELF file written in a launch that missed something (a guess: kept 2 launches if unused)
 * j/p ...        JIT reservations and small JIT regions (jit.c) */
static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Not to be called with the loader lock held (jit.c takes its own lock, then the loader's: here it is the other
 * way round, so the JIT part is written once the loader lock is let go). */
void code_plan_save(int force) {
    if (!plan_file[0] || !txm) return;
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;   /* (one save at a time: the same tmp file) */
    pthread_mutex_lock(&one);
    lk();
    if (!force && (!plan_dirty || (now_s() - last_save < 2 && !save_soon))) { ul(); pthread_mutex_unlock(&one); return; }
    plan_dirty = 0;
    save_soon = 0;
    last_save = now_s();
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", plan_file);
    FILE *f = fopen(tmp, "w");
    if (!f) { ul(); pthread_mutex_unlock(&one); return; }
    fprintf(f, "lxl-plan 1 %ld\n", launch_no);
    for (int i = 0; i < nspans; i++) {
        char *l = span_line(&spans[i]);
        if (l) { fputs(l, f); free(l); }
    }
    for (int i = 0; i < nkept; i++) fputs(kept[i], f);
    for (int i = 0; i < ncarried; i++) {   /* (not if the file got a span of its own after all) */
        int dup = 0;
        for (int k = 0; k < nspans && !dup && carried[i].key[0] != ~0ull; k++)
            dup = spans[k].used && !memcmp(spans[k].key, carried[i].key, sizeof carried[i].key);
        if (!dup) fputs(carried[i].line, f);
    }
    for (int i = 0; i < nwanted; i++) fprintf(f, "w\t%s\n", wanted[i]);
    guess_new();
    for (int i = 0; i < nguessed; i++) fprintf(f, "n\t%s\n", guessed[i]);
    ul();
    jit_plan_write(f);
    if (fclose(f) == 0) rename(tmp, plan_file);
    else unlink(tmp);
    pthread_mutex_unlock(&one);
}

struct pent {   /* a span to prepare */
    uint64_t key[3];
    size_t area, img, len, align, pool_lo, pool_hi, used_lo, used_hi, total;
    int last, n, keyed;
    uint64_t r[40][2];
    char path[256];
    uint8_t *lo;
};

/* an entry's plan line, as the plan file has it (malloc'ed) */
static char *pent_line(const struct pent *p) {
    char *b = malloc(16384);
    if (!b) return NULL;
    int w = snprintf(b, 16384, "s %d %llu %llu %llu %llu %zu %zu %zu %zu %zu %zu %d", p->last, (unsigned long long)p->key[1],
                     (unsigned long long)p->key[2], (unsigned long long)p->area, (unsigned long long)p->img, p->len, p->align,
                     p->pool_lo, p->pool_hi, p->used_lo, p->used_hi, p->n);
    for (int k = 0; k < p->n && w < 16000; k++)
        w += snprintf(b + w, 16384 - w, " %llx:%llx", (unsigned long long)p->r[k][0], (unsigned long long)p->r[k][1]);
    snprintf(b + w, 16384 - w, "\t%s\n", p->keyed ? p->path : "");
    return b;
}

static size_t seed_pool(uint64_t code) {   /* stubs: about 1-2% of the code; each pool takes 1/32 (both: 6%) */
    return round_up(code / 32 < SPAN_ALIGN ? SPAN_ALIGN : code / 32, SPAN_ALIGN);
}

/* a span for a file that was never loaded: its program headers say where its code goes */
/* a program (it names an interpreter) or ld.so (by name): lxl's own loader maps it, not glibc's */
static int loaded_by_lxl(const char *gpath) {
    const char *b = strrchr(gpath, '/');
    if (!strncmp(b ? b + 1 : gpath, "ld-linux", 8)) return 1;
    char host[4096];
    if (path_host(L_AT_FDCWD, gpath, host, sizeof host, 1) != 0) return 0;
    int fd = open(host, O_RDONLY | O_CLOEXEC), r = 0;
    if (fd < 0) return 0;
    Elf64_Ehdr eh;
    Elf64_Phdr ph[64];
    if (pread(fd, &eh, sizeof eh, 0) == sizeof eh && !memcmp(eh.e_ident, ELFMAG, SELFMAG) && eh.e_type == ET_DYN &&
        eh.e_machine == EM_AARCH64 && eh.e_phentsize == sizeof ph[0] && eh.e_phnum && eh.e_phnum <= 64 &&
        pread(fd, ph, (size_t)eh.e_phnum * sizeof ph[0], (off_t)eh.e_phoff) == (ssize_t)((size_t)eh.e_phnum * sizeof ph[0]))
        for (int i = 0; i < eh.e_phnum; i++) if (ph[i].p_type == 3 /* PT_INTERP */) r = 1;
    close(fd);
    return r;
}
static int pent_predict(const char *gpath, struct pent *e) {
    char host[4096];
    if (path_host(L_AT_FDCWD, gpath, host, sizeof host, 1) != 0) return -1;
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct layout L;
    int ok = layout_of(fd, &L) == 0 && file_key(fd, e->key);
    close(fd);
    if (!ok) return -1;
    /* (a library: what glibc's ld.so reserves, the image and one alignment more, or two alignments for a small one;
     * a program and ld.so itself: lxl's loader, just the image; rounded as reserve() rounds it) */
    int lib = !loaded_by_lxl(gpath);
    e->len = round_up(lib && L.align > lxl_page ? (L.extent >= L.align ? L.extent + L.align : 2 * L.align) : L.extent, 16384);
    e->area = round_up(e->len, SPAN_ALIGN);
    e->img = 0;
    e->align = L.align;
    /* (never seen: its stub need is not known; stubs take 0.2% (LLVM) to 4% (librustc_driver) of the code, and
     * either pool may have to hold most of them: code/16 each, at most what a load with the debugger starts with
     * (enough for both); a pool used up grows next launch) */
    size_t pc = round_up(L.code / 16, SPAN_ALIGN), pf = pool_for(e->len);
    e->pool_lo = e->pool_hi = pc < SPAN_ALIGN ? SPAN_ALIGN : pc > pf ? pf : pc;
    e->n = 0;
    for (int i = 0; i < L.n && e->n < 40; i++)
        if (L.seg[i].x) { e->r[e->n][0] = L.seg[i].lo; e->r[e->n][1] = L.seg[i].hi - L.seg[i].lo; e->n++; }
    e->keyed = 1;
    e->last = (int)launch_no;
    snprintf(e->path, sizeof e->path, "%s", gpath);
    return 0;
}

/* A young plan (first launches, a new Linux root) knows nothing of the programs every install runs: apt dies at
 * the first library it misses, the next launch gets one step further. So the core programs of Debian and what they
 * need are prepared too, as guesses (dropped after 2 launches if nothing ran them), while the plan has few files or
 * apt-get has not run in its last launches. */
static const char *base_programs[] = {
    "/usr/bin/bash", "/usr/bin/dash", "/usr/bin/apt-get", "/usr/bin/apt", "/usr/bin/apt-config", "/usr/bin/dpkg",
    "/usr/bin/dpkg-deb", "/usr/bin/dpkg-query", "/usr/bin/dpkg-split", "/usr/bin/dpkg-divert", "/usr/bin/dpkg-trigger",
    "/usr/bin/dpkg-maintscript-helper", "/usr/bin/update-alternatives", "/usr/lib/apt/methods/http",
    "/usr/lib/apt/methods/gpgv", "/usr/lib/apt/methods/sqv", "/usr/lib/apt/methods/store", "/usr/lib/apt/methods/file",
    "/usr/lib/apt/methods/copy", "/usr/bin/sqv", "/usr/bin/gpgv", "/usr/bin/perl", "/usr/bin/tar", "/usr/bin/gzip",
    "/usr/bin/xz", "/usr/bin/zstd", "/usr/bin/curl", "/usr/sbin/ldconfig", "/usr/bin/ls", "/usr/bin/cat", "/usr/bin/cp",
    "/usr/bin/mv", "/usr/bin/rm", "/usr/bin/ln", "/usr/bin/mkdir", "/usr/bin/chmod", "/usr/bin/chown", "/usr/bin/sed",
    "/usr/bin/grep", "/usr/bin/find", "/usr/bin/env", "/usr/bin/head", "/usr/bin/tail", "/usr/bin/sort", "/usr/bin/tr",
    "/usr/bin/cut", "/usr/bin/readlink", "/usr/bin/dirname", "/usr/bin/basename", "/usr/bin/uname", "/usr/bin/id",
    "/usr/bin/touch", "/usr/bin/stat", "/usr/bin/test", "/usr/bin/expr", "/usr/bin/wc", "/usr/bin/date",
    "/usr/bin/sha256sum", "/usr/bin/md5sum", "/usr/bin/install", "/usr/bin/git", "/usr/bin/python3", NULL };
static void base_wants(const struct pent *e, int ne, char (*want_l)[256], char *guess_l, int *nw) {
    char (*q)[256] = calloc(1024, sizeof *q);
    uint64_t (*seen)[3] = calloc(256, sizeof *seen);
    if (!q || !seen) { free(q); free(seen); return; }
    int nq = 0, head = 0, ns = 0;
    for (int i = 0; base_programs[i] && nq < 1024; i++) snprintf(q[nq++], 256, "%s", base_programs[i]);
    while (head < nq && *nw < 512 && ns < 256) {
        char g[256];
        snprintf(g, sizeof g, "%s", q[head++]);
        uint64_t k[3];
        if (!path_key(g, k)) continue;   /* (not in this root) */
        int dup = 0;
        for (int i = 0; i < ns && !dup; i++) dup = !memcmp(seen[i], k, sizeof k);
        for (int i = 0; i < ne && !dup; i++) dup = e[i].keyed && !memcmp(e[i].key, k, sizeof k);
        if (dup) continue;
        memcpy(seen[ns++], k, sizeof k);
        /* (3 copies of a small one: apt runs its helpers, sqv and store, three at once, each with its own copy) */
        for (int c = code_of(g) < (4u << 20) ? 3 : 1; c > 0 && *nw < 512; c--) {
            guess_l[*nw] = 1;
            snprintf(want_l[(*nw)++], 256, "%s", g);
        }
        char need[32][256];
        int n = needs_of(g, need, 32);
        for (int i = 0; i < n && nq < 1024; i++) {   /* (libc is named by everything: once in the queue) */
            int there = 0;
            for (int j = 0; j < nq && !there; j++) there = !strcmp(q[j], need[i]);
            if (!there) memcpy(q[nq++], need[i], 256);
        }
    }
    free(q);
    free(seen);
}

/* Hints (LXL_PLAN_HINTS: a file the app ships): what a plan otherwise learns only from misses, one relaunch each.
 *   copies N <glob>                      each matching file that is new to the plan (wanted, no span yet): N
 *                                        spans, the extra ones as guesses (cargo runs rustc twice at once,
 *                                        clippy-driver shares librustc_driver, apt runs its helpers side by side).
 *                                        A file the plan knows keeps what it learned: every prepared page counts
 *                                        in the app's memory, so copies stay only while they are used.
 *   jit N <glob> <size> <off:len>...     while a matching file is in the plan (it ran lately, or it is new): N
 *                                        code caches of size bytes reserved, with these regions prepared (a JVM,
 *                                        and maven's second one for the tests)
 * Globs are guest paths. Lines starting with # are comments. */
static void plan_hints(const struct pent *e, int ne, char (*want_l)[256], char *guess_l, int *nw) {
    const char *file = getenv("LXL_PLAN_HINTS");
    FILE *f = file && *file && lxl_root[0] ? fopen(file, "r") : NULL;
    if (!f) return;
    char line[1024];
    int added = 0, caches = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        char kind[16], pat[512];
        int n = 0, used = 0;
        if (line[0] == '#' || sscanf(line, "%15s %d %511s%n", kind, &n, pat, &used) != 3 || n < 1 || n > 8 || pat[0] != '/') continue;
        char hp[4700];
        if ((size_t)snprintf(hp, sizeof hp, "%s%s", lxl_root, pat) >= sizeof hp) continue;
        glob_t g;
        if (glob(hp, GLOB_NOSORT, NULL, &g) != 0) continue;
        if (!strcmp(kind, "jit")) {
            unsigned long long size = 0;
            int m = 0, inplan = 0;
            char regs[512];
            for (size_t i = 0; i < g.gl_pathc && !inplan; i++) {
                char gp[256];
                uint64_t k[3], k2[3];
                path_guest_of_host(g.gl_pathv[i], gp, sizeof gp);
                if (!path_key(gp, k)) continue;
                for (int j = 0; j < ne && !inplan; j++) inplan = e[j].keyed && !memcmp(e[j].key, k, sizeof k);
                for (int j = 0; j < *nw && !inplan; j++) inplan = path_key(want_l[j], k2) && !memcmp(k2, k, sizeof k);
            }
            if (inplan && sscanf(line + used, " %llu %n", &size, &m) == 1 && size)
                for (int have = jit_plan_count(size); have < n; have++) {   /* (as a j line of the plan) */
                    const char *r = line + used + m;
                    int k = 0;
                    for (const char *q = r; *q; q++) k += *q == ':';
                    if (k < 1 || (size_t)snprintf(regs, sizeof regs, "j %ld %llu %d %s", launch_no, size, k, r) >= sizeof regs) break;
                    jit_plan_line(regs, (int)launch_no);
                    caches++;
                }
        } else if (!strcmp(kind, "copies")) {
            for (size_t i = 0; i < g.gl_pathc && *nw < 512; i++) {
                char gp[256];
                uint64_t k[3], k2[3];
                path_guest_of_host(g.gl_pathv[i], gp, sizeof gp);
                if (!path_key(gp, k)) continue;
                int have = 0, known = 0;
                for (int j = 0; j < ne && !known; j++) known = e[j].keyed && !memcmp(e[j].key, k, sizeof k);
                if (known) continue;
                for (int j = 0; j < *nw; j++) have += path_key(want_l[j], k2) && !memcmp(k2, k, sizeof k);
                for (; have && have < n && *nw < 512; have++, added++) {   /* (as guesses: gone after 2 launches unused) */
                    guess_l[*nw] = 1;
                    snprintf(want_l[(*nw)++], 256, "%s", gp);
                }
            }
        }
        globfree(&g);
    }
    fclose(f);
    if (added || caches) lxl_log("plan hints: %d more spans, %d code caches", added, caches);
}

static int by_start(const void *a, const void *b) {
    const uint64_t *x = a, *y = b;
    return x[0] < y[0] ? -1 : x[0] > y[0];
}
static int by_last(const void *a, const void *b) {
    const struct pent *x = a, *y = b;
    if (x->keyed != y->keyed) return y->keyed - x->keyed;
    return y->last - x->last;
}

/* Prepares what the plan at path lists (and writes it there from now on). Returns the number of debugger regions,
 * -1 if some could not be made (what was made is used). */
int code_plan_prepare(const char *path, char *msg, size_t msgsz) {
    double t0 = now_s();
    snprintf(plan_file, sizeof plan_file, "%s", path);
    if (msg && msgsz) msg[0] = 0;
    if (!txm) return 0;
    if (!lxl_page) lxl_page = (size_t)getpagesize();   /* (also before a session: the first launch has no Linux root yet) */
    place_calls = region_calls = vm_logged = 0;
    for (int i = 0; i < ncarried; i++) free(carried[i].line);
    ncarried = 0;
    struct pent *e = calloc(NSPAN, sizeof *e);
    char *line = malloc(16384);
    if (!e || !line) { free(e); free(line); return -1; }
    int ne = 0, bad = 0, no_place = 0;
    long old = 0;
    FILE *f = fopen(path, "r");
    char (*want_l)[256] = calloc(512, sizeof *want_l);
    char guess_l[512];
    int nw = 0;
    while (f && fgets(line, 16384, f)) {
        line[strcspn(line, "\n")] = 0;
        char *tab = strchr(line, '\t');
        if (tab) *tab++ = 0;
        if (!strncmp(line, "lxl-plan 1 ", 11)) old = atol(line + 11);
        else if (line[0] == 's' && ne < NSPAN) {
            struct pent *p = &e[ne];
            unsigned long long ino, k2, area, img;
            int used = 0;
            if (sscanf(line, "s %d %llu %llu %llu %llu %zu %zu %zu %zu %zu %zu %d%n", &p->last, &ino, &k2, &area, &img, &p->len,
                       &p->align, &p->pool_lo, &p->pool_hi, &p->used_lo, &p->used_hi, &p->n, &used) != 12 || p->n > 40) continue;
            p->area = area;
            p->img = img;
            char *q = line + used;
            int k = 0;
            for (; k < p->n; k++) {
                unsigned long long a, b;
                int m = 0;
                if (sscanf(q, " %llx:%llx%n", &a, &b, &m) != 2) break;
                p->r[k][0] = a;
                p->r[k][1] = b;
                q += m;
            }
            if (k < p->n || old + 1 - p->last > PLAN_KEEP) continue;
            snprintf(p->path, sizeof p->path, "%s", tab ? tab : "");
            uint64_t kk[3];
            p->keyed = p->path[0] && path_key(p->path, kk) && kk[1] == ino && kk[2] == k2;
            if (p->keyed) memcpy(p->key, kk, sizeof kk);
            else { p->key[0] = ~0ull; p->key[1] = p->key[2] = 0; p->path[0] = 0; }
            ne++;
        } else if ((line[0] == 'w' || line[0] == 'n') && tab && want_l && nw < 256) {
            guess_l[nw] = line[0] == 'n';
            snprintf(want_l[nw++], 256, "%s", tab);
        }
        else if (line[0] == 'j' || line[0] == 'p') jit_plan_line(line, (int)(old + 1));
    }
    if (f) fclose(f);
    launch_no = old + 1;
    int nkeyed = 0;
    for (int i = 0; i < ne; i++) nkeyed += e[i].keyed;
    /* (young: few files, or apt-get has not run in the last launches. "Few files" alone missed the app's case:
     * Debian's setup fills the plan with 40+ files, and the launch after it, which installs the base tools, got
     * none of apt's and dpkg's programs; nor setup.sh's own dpkg-deb, put in place after the first plan) */
    uint64_t ak[3];
    int apt_known = 0;
    if (path_key("/usr/bin/apt-get", ak))
        for (int i = 0; i < ne && !apt_known; i++)   /* (ran: an unused guess is saved as last used PLAN_KEEP ago) */
            apt_known = e[i].keyed && !memcmp(e[i].key, ak, sizeof ak) && e[i].last > launch_no - PLAN_KEEP;
    if ((nkeyed < 40 || !apt_known) && want_l) base_wants(e, ne, want_l, guess_l, &nw);
    if (want_l) plan_hints(e, ne, want_l, guess_l, &nw);
    int dropped = 0;
    for (int i = 0; i < nw; i++)   /* (one more span each, also for a file that has one) */
        if (ne == NSPAN) dropped++;
        else if (pent_predict(want_l[i], &e[ne]) == 0) {
            if (guess_l[i]) e[ne].last = (int)launch_no - PLAN_KEEP + 1;   /* (a guess: dropped after 2 launches unused) */
            ne++;
        }
    if (dropped) lxl_log("plan: %d more spans wanted than the %d lxl keeps: not prepared", dropped, NSPAN);
    free(want_l);
    /* spans for files never seen (new builds, a first setup, what an install brings): code memory of C bytes with
     * D bytes after it for the data, as many as missing from the plan's spans of no file */
    static const struct { uint64_t code, data; int count; } seeds[] = { { 32u << 20, 8u << 20, 1 }, { 8u << 20, 2u << 20, 4 },
                                                                       { 2u << 20, 1u << 20, 16 } };
    if (!getenv("LXL_NO_SEEDS")) {
        int taken[NSPAN] = { 0 };
        for (int c = 0; c < 3; c++) {
            int have = 0;
            for (int i = 0; i < ne && have < seeds[c].count; i++) {
                if (e[i].keyed || taken[i] || !e[i].n) continue;
                uint64_t big = 0;
                for (int k = 0; k < e[i].n; k++) if (e[i].r[k][1] > big) big = e[i].r[k][1];
                if (big >= seeds[c].code && e[i].area >= seeds[c].code + seeds[c].data) { taken[i] = 1; have++; }
            }
            for (; have < seeds[c].count && ne < NSPAN; have++) {
                taken[ne] = 1;
                struct pent *p = &e[ne++];
                memset(p, 0, sizeof *p);
                p->key[0] = ~0ull;
                p->area = p->len = seeds[c].code + seeds[c].data;
                p->align = SPAN_ALIGN;
                p->pool_lo = p->pool_hi = seed_pool(seeds[c].code);
                p->n = 1;
                p->r[0][1] = seeds[c].code;
                p->last = (int)launch_no;
            }
        }
    }
    /* files on disk first, then the shapes of files gone (new builds fit in them), newest first; within budget */
    qsort(e, (size_t)ne, sizeof *e, by_last);
    uint64_t budget = (uint64_t)(getenv("LXL_PLAN_MAX_MB") ? atol(getenv("LXL_PLAN_MAX_MB")) : 1536) << 20, sum = 0;
    int ngeneric = 0, keep = 0;
    for (int i = 0; i < ne; i++) {
        struct pent *p = &e[i];
        if (p->keyed && (p->used_lo || p->used_hi)) {   /* pools as big as twice what loads used, at least 64 KB */
            size_t a = round_up(p->used_lo * 2 < SPAN_ALIGN ? SPAN_ALIGN : p->used_lo * 2, SPAN_ALIGN);
            size_t b = round_up(p->used_hi * 2 < SPAN_ALIGN ? SPAN_ALIGN : p->used_hi * 2, SPAN_ALIGN);
            /* a pool used up: that load failed or needed more (with the debugger: extra pools). Four times as big: a
             * load that ran out stopped there, so what it used says little about what it needs (twice took the iPad's
             * language servers two relaunches each, 2026-12-29) */
            size_t g = pool_for(p->len), glo = p->pool_lo * 4 > g ? p->pool_lo * 4 : g, ghi = p->pool_hi * 4 > g ? p->pool_hi * 4 : g;
            if (p->used_lo + 8192 > p->pool_lo) p->pool_lo = glo > (16u << 20) ? (16u << 20) : glo;
            else if (a < p->pool_lo) p->pool_lo = a;
            if (p->used_hi + 8192 > p->pool_hi) p->pool_hi = ghi > (16u << 20) ? (16u << 20) : ghi;
            else if (b < p->pool_hi) p->pool_hi = b;
        }
        p->total = p->pool_lo + p->area + p->pool_hi;
        uint64_t code = p->pool_lo + p->pool_hi;
        for (int k = 0; k < p->n; k++) code += p->r[k][1];
        if (!p->keyed && (ngeneric >= 24 || code > (384ull << 20))) continue;
        if (sum + code > budget) continue;
        sum += code;
        if (!p->keyed) ngeneric++;
        e[keep++] = *p;
    }
    ne = keep;
    /* spans aligned to 64 KB back to back in one block: a span's high pool, the next one's low pool and its first
     * code segment make one region (one debugger call) */
    uint64_t block = 0;
    for (int i = 0; i < ne; i++) if (e[i].align <= SPAN_ALIGN && !(e[i].img % SPAN_ALIGN) && !(e[i].pool_lo % SPAN_ALIGN)) block += e[i].total;
    uint8_t *b = block ? place((size_t)block, 0, SPAN_ALIGN) : NULL, *cur = b;
    uint64_t (*rg)[2] = calloc((size_t)ne * 44 + 1, sizeof *rg);
    int nr = 0;
    for (int i = 0; i < ne && rg; i++) {
        struct pent *p = &e[i];
        if (cur && p->align <= SPAN_ALIGN && !(p->img % SPAN_ALIGN) && !(p->pool_lo % SPAN_ALIGN)) { p->lo = cur; cur += p->total; }
        else if (!(p->lo = place(p->total, p->pool_lo + p->img, p->align))) { no_place++; continue; }   /* (the rest go on) */
        uint64_t lo = (uint64_t)(uintptr_t)p->lo, a0 = lo + p->pool_lo;
        rg[nr][0] = lo; rg[nr][1] = a0; nr++;
        for (int k = 0; k < p->n; k++)
            if (p->r[k][0] + p->r[k][1] <= p->area) { rg[nr][0] = a0 + p->r[k][0]; rg[nr][1] = a0 + p->r[k][0] + p->r[k][1]; nr++; }
        rg[nr][0] = lo + p->total - p->pool_hi; rg[nr][1] = lo + p->total; nr++;
    }
    int regions = 0, no_region = 0, nspan = 0, nfile = 0, not_made = 0;
    uint64_t made = 0, lost = 0;
    if (rg) {
        qsort(rg, (size_t)nr, sizeof *rg, by_start);
        lk();
        /* (a region the debugger did not make does not stop the others: region() asks nothing once it is gone) */
        for (int i = 0; i < nr; ) {
            uint64_t lo = rg[i][0], hi = rg[i][1];
            int j = i + 1;
            while (j < nr && rg[j][0] <= hi) { if (rg[j][1] > hi) hi = rg[j][1]; j++; }
            if (test_fail("LXL_TEST_FAIL_REGION", &region_calls) || !arena_new((uint8_t *)(uintptr_t)lo, (size_t)(hi - lo))) no_region++;
            else regions++;
            i = j;
        }
        /* the spans whose code memory is all there; the others stay in the plan as they were */
        for (int i = 0; i < ne; i++) {
            struct pent *p = &e[i];
            uint64_t code = p->pool_lo + p->pool_hi;
            for (int k = 0; k < p->n; k++) code += p->r[k][1];
            int ok = p->lo && nspans < NSPAN;
            uint8_t *a0 = ok ? p->lo + p->pool_lo : NULL;
            ok = ok && arena_of(p->lo, p->pool_lo) && arena_of(p->lo + p->total - p->pool_hi, p->pool_hi);
            for (int k = 0; k < p->n && ok; k++) if (p->r[k][0] + p->r[k][1] <= p->area) ok = arena_of(a0 + p->r[k][0], p->r[k][1]) != NULL;
            if (!ok) {
                not_made++;
                lost += code;
                char *l = pent_line(p);
                struct carried *c = l ? realloc(carried, (size_t)(ncarried + 1) * sizeof *carried) : NULL;
                if (c) { carried = c; memcpy(c[ncarried].key, p->key, sizeof p->key); c[ncarried++].line = l; }
                else free(l);
                continue;
            }
            made += code;
            nspan++;
            nfile += p->keyed;
            struct span *s = &spans[nspans++];
            memset(s, 0, sizeof *s);
            memcpy(s->key, p->key, sizeof s->key);
            s->lo = p->lo;
            s->total = p->total;
            s->len = p->len;
            s->pool_lo = p->pool_lo;
            s->pool_hi = p->pool_hi;
            s->img = p->pool_lo + p->img;
            s->align = p->align;
            s->used_lo = p->used_lo;
            s->used_hi = p->used_hi;
            s->last = p->last;
            snprintf(s->path, sizeof s->path, "%s", p->path);
        }
        ul();
    }
    long jr = 0;
    uint64_t jb = 0;
    if (jit_plan_prepare(&jr, &jb) != 0) bad = 1;
    if (not_made) bad = 1;
    plan_dirty = 1;
    char why[320] = "";
    if (not_made)
        snprintf(why, sizeof why, "; %d spans (%llu MB) not made: %d without address space, %d regions the debugger did not make "
                 "(kept in the plan)", not_made, (unsigned long long)(lost >> 20), no_place, no_region);
    lxl_log("prepared %llu MB of code memory in %d spans (%d for program files, the rest for new ones) and %llu MB in %ld "
            "JIT regions: %d + %ld debugger regions, %.2f s%s%s", (unsigned long long)(made >> 20), nspan, nfile,
            (unsigned long long)(jb >> 20), jr, regions, jr, now_s() - t0, why, bad && !not_made ? " (some JIT memory could not be made)" : "");
    if (msg && msgsz)
        snprintf(msg, msgsz, "%llu MB for %d program files and new ones, %llu MB JIT, %.1f s%s", (unsigned long long)((made + jb) >> 20),
                 nfile, (unsigned long long)(jb >> 20), now_s() - t0,
                 not_made ? "; NOT made: see the lxl log (\"prepared\")" : "");
    free(rg);
    free(e);
    free(line);
    nwanted = nguessed = 0;
    return bad ? -1 : regions + (int)jr;
}

/* Lets the debugger go (StikDebug's universal.js: brk #0xf00d with x16 = 0). From now on code memory comes only from
 * what is prepared. */
void code_detach(void) {
    if (!txm || detached) return;
#ifdef __APPLE__
    if (!fake_txm && traced_now() == 1) {
        extern void lxl_jit26_detach(void);
        lxl_jit26_detach();
        lxl_log("the debugger was let go: code memory now comes from what was prepared at launch");
    }
#endif
    detached = 1;
}
int code_detached(void) { return detached; }
long code_missing(void) { return n_missing; }
void code_missed(void) { __atomic_add_fetch(&n_missing, 1, __ATOMIC_RELAXED); plan_dirty = save_soon = 1; }   /* (jit.c's) */
long code_launch(void) { return launch_no; }
void code_fit_stats(long *fitted, long *missed) { *fitted = n_fitted; *missed = n_missing; }
