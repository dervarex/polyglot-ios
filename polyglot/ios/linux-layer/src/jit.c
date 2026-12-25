/* JIT code memory for Linux programs that generate machine code (the JVM's code cache).
 *
 * A program maps write+exec memory and expects to write and run code at the same address. iOS 26+ (TXM) gives
 * executable memory only through the debugger, read+exec, writable only through a second mapping (an alias) of
 * the same memory. So a JIT region is executable at the program's address and writable through an alias
 * (code_dual_map: the debugger on the iPad, an RX mapping plus vm_remap on macOS, a memfd mapped twice on Linux;
 * the same everywhere, so it is tested on Linux too). The program's stores into it fault; jit_fault() decodes
 * the store, does it through the alias and continues after it. Its loads and its jumps into the code just work.
 * Code in a JIT region is not scanned or patched (the JVM's code has no system calls, and the JVM is built to
 * leave x18 alone: polyglot/ios/jvm/). Docs: polyglot/ios/docs/jvm.md. */
#include "lxl.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct jit { uint64_t lo, hi; uint8_t *rw; int owner, loose; };   /* loose: mapped anywhere (not MAP_FIXED) */
#define NJIT 1024
static struct jit jits[NJIT];
static int njit;   /* (entries are only added under the lock; the fault path reads them without it) */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long n_stores, n_zva, n_regions, n_recommits;
static uint64_t region_bytes;
static int stats_on = -1;   /* LXL_STATS: count store sites (set in jit_map: getenv is no call for a fault handler) */
static int patch_on = 1;    /* store sites into JIT memory get a stub (code_patch_store); LXL_NO_STORE_PATCH=1: not */

/* what the store stubs read (lxl_jit_xlate in entry.S): count, then {lo, size, alias - lo} per region. Rebuilt
 * into the next of four buffers on every change and published with one pointer store, so a stub reading while
 * it changes sees an older table: a region missing there makes the store fault, and jit_fault does it. */
#define XN 64
static uint64_t xtabs[4][1 + 3 * XN];
static int xnext;
uint64_t *lxl_jit_xtab = xtabs[0];
static void publish(void) {   /* (under the lock) */
    xnext = (xnext + 1) % 4;
    uint64_t *t = xtabs[xnext], n = 0;
    for (int i = 0; i < njit && n < XN; i++)
        if (jits[i].hi) {
            t[1 + 3 * n] = jits[i].lo;
            t[2 + 3 * n] = jits[i].hi - jits[i].lo;
            t[3 + 3 * n] = (uint64_t)(uintptr_t)jits[i].rw - jits[i].lo;
            n++;
        }
    t[0] = n;
    __atomic_store_n(&lxl_jit_xtab, t, __ATOMIC_RELEASE);
}

/* HotSpot commits its code cache in steps of tens of KB inside one reservation. Each region costs a debugger
 * call on the iPad and an entry here, so a commit inside the program's own no-access reservation gets a region
 * of at least this much (as far as the reservation goes); later commits inside it only zero their part. */
#define GROW (2u << 20)

/* ---- code cache reservations kept for the next program (TXM: the iPad, LXL_FAKE_TXM) ----
 * The debugger's regions are never given back, so every JVM run would leave its code cache behind (its regions
 * and their aliases: memory, and a debugger call each). The JVM reserves its code cache with one no-access mmap
 * of a fixed size (0xf001000 bytes for Debian's 25) and commits its code heaps at fixed offsets inside. So when a
 * program ends, a big reservation with JIT regions in it is kept whole (the rest of it no-access again, lxl's
 * memory tracking forgets it), its regions taken out of the table. The next no-access reservation of exactly
 * that size gets it back with its regions: the same addresses, no new region, nothing piles up. Other programs'
 * munmap or MAP_FIXED over a kept one are refused (sys.c), as for library spans. */
#define RESV_MIN (32ull << 20)
#define RESV_REGS 16
struct resv {
    uint64_t lo, hi;   /* hi = 0: free entry */
    int owner, kept;
    int nreg;          /* kept: its regions */
    struct { uint64_t lo, hi; uint8_t *rw; } reg[RESV_REGS];
};
#define NRESV 32
static struct resv resvs[NRESV];
static long n_kept, n_taken;

/* small write+exec regions mapped anywhere (mmap(NULL, .., W|X)), kept in TXM mode when given back and handed to
 * the next such request of the same size. (HotSpot's PaX check is not one: it mprotects a read-write page, which
 * becomes a region where it is.) */
#define NSPARE 16
static struct { uint64_t lo, hi; uint8_t *rw; } spares[NSPARE];
static int nspare;
static long n_spared;

static struct jit *jit_of(uint64_t a, uint64_t n) {
    int k = __atomic_load_n(&njit, __ATOMIC_ACQUIRE);
    for (int i = 0; i < k; i++)
        if (a >= jits[i].lo && a + n <= jits[i].hi) return &jits[i];
    return NULL;
}

int jit_overlaps(uint64_t lo, uint64_t hi) {
    int k = __atomic_load_n(&njit, __ATOMIC_ACQUIRE);
    for (int i = 0; i < k; i++)
        if (lo < jits[i].hi && hi > jits[i].lo) return 1;
    return 0;
}

/* the lowest region start in (lo, hi), or hi */
static uint64_t next_region(uint64_t lo, uint64_t hi) {
    uint64_t n = hi;
    for (int i = 0; i < njit; i++)
        if (jits[i].hi && jits[i].lo > lo && jits[i].lo < n) n = jits[i].lo;
    return n;
}

/* write n bytes at ea through the aliases; a store may run over from one region into the next. 0: some byte is
 * in none */
static int put(uint64_t ea, const void *data, unsigned n) {
    struct jit *j = jit_of(ea, n);
    if (j) {
        uint8_t *w = j->rw + (ea - j->lo);
        if (n == 4 && !(ea & 3)) { uint32_t v; memcpy(&v, data, 4); __atomic_store_n((uint32_t *)w, v, __ATOMIC_RELEASE); }
        else if (n == 8 && !(ea & 7)) { uint64_t v; memcpy(&v, data, 8); __atomic_store_n((uint64_t *)w, v, __ATOMIC_RELEASE); }
        else memcpy(w, data, n);
        return 1;
    }
    for (unsigned i = 0; i < n; i++) if (!jit_of(ea + i, 1)) return 0;
    for (unsigned i = 0; i < n; ) {
        struct jit *k = jit_of(ea + i, 1);
        unsigned m = (unsigned)(k->hi - (ea + i) < n - i ? k->hi - (ea + i) : n - i);
        memcpy(k->rw + (ea + i - k->lo), (const uint8_t *)data + i, m);
        i += m;
    }
    return 1;
}

static struct jit *add(uint8_t *rx, uint8_t *rw, size_t len) {
    int i = 0;
    while (i < njit && jits[i].hi) i++;   /* (a free entry, or a new one) */
    if (i == NJIT) return NULL;
    jits[i].rw = rw;
    jits[i].owner = sys_mm_id();
    jits[i].loose = 0;
    jits[i].lo = (uint64_t)(uintptr_t)rx;
    __atomic_store_n(&jits[i].hi, (uint64_t)(uintptr_t)rx + len, __ATOMIC_RELEASE);
    if (i == njit) __atomic_store_n(&njit, njit + 1, __ATOMIC_RELEASE);
    n_regions++;
    region_bytes += len;
    return &jits[i];
}

static struct jit *new_region(uint64_t at, size_t len) {   /* (under the lock) at = 0: anywhere */
    if (njit == NJIT) {
        int free = 0;
        for (int i = 0; i < njit; i++) free |= !jits[i].hi;
        if (!free) { lxl_log("more than %d JIT regions", NJIT); return NULL; }
    }
#ifdef __APPLE__
    if (at && at + len > (64ull << 30) && !getenv("LXL_ALLOW_HIGH") && code_txm()) {
        lxl_log("JIT memory at %#llx is above 64 GB (code up there faulted on the iPad)", (unsigned long long)at);
        return NULL;
    }
#endif
    uint8_t *rw = NULL;
    uint8_t *rx = code_dual_map(at ? (uint8_t *)(uintptr_t)at : NULL, len, &rw);
    if (!rx) return NULL;
    for (size_t o = 0; o < len; o += 16384) rw[o] = 0;   /* (the debugger writes a byte into every page) */
    struct jit *j = add(rx, rw, len);
    if (lxl_trace) lxl_log("JIT region %p..%p (writable alias %p)", rx, rx + len, rw);
    return j;
}

/* mmap of anonymous write+exec memory: a JIT region at addr (MAP_FIXED) or anywhere. Returns its address or 0.
 * At a fixed address, parts already in regions are zeroed (a commit again after an uncommit), the rest gets new
 * regions, grown ahead into the program's reservation (GROW). */
uint64_t jit_map(uint64_t addr, size_t len, int fixed, int grow) {
    if (stats_on < 0) {
        stats_on = getenv("LXL_STATS") != NULL;
        patch_on = getenv("LXL_NO_STORE_PATCH") == NULL;
    }
    pthread_mutex_lock(&lock);
    if (!fixed) {
        struct jit *j = NULL;
        for (int i = 0; i < nspare && !j; i++)
            if (spares[i].hi - spares[i].lo == len) {
                j = add((uint8_t *)(uintptr_t)spares[i].lo, spares[i].rw, len);
                if (!j) break;
                n_regions--;   /* (not a new one) */
                n_spared++;
                memset(j->rw, 0, len);
                spares[i] = spares[--nspare];
            }
        if (!j) j = new_region(0, len);
        if (j) j->loose = 1;
        publish();
        pthread_mutex_unlock(&lock);
        return j ? j->lo : 0;
    }
    uint64_t end = addr + len;
    for (uint64_t a = addr; a < end; ) {
        struct jit *j = jit_of(a, 1);
        if (j) {
            uint64_t e = j->hi < end ? j->hi : end;
            memset(j->rw + (a - j->lo), 0, e - a);
            n_recommits++;
            a = e;
            continue;
        }
        uint64_t stop = next_region(a, end), size = stop - a;
        if (grow && stop == end && end < a + GROW) {
            /* ahead: only into a no-access reservation that goes on for all of GROW (the JVM's code cache), never
             * into a small one (a guard page: on the iPad nothing could be mapped there again) */
            uint64_t far = mem_host_none_until(end, a + GROW);
            if (far == a + GROW) size = GROW;
        }
        if (!new_region(a, size)) { publish(); pthread_mutex_unlock(&lock); return 0; }
        a = stop;
    }
    publish();
    pthread_mutex_unlock(&lock);
    return addr;
}

/* region j goes. spare: it may be kept for the next small request (not when memory is mapped over it) */
static void forget(struct jit *j, int spare) {
    if (spare && j->loose && j->hi - j->lo <= (64u << 10) && nspare < NSPARE && code_txm() && !getenv("LXL_NO_JIT_KEEP")) {
        spares[nspare].lo = j->lo;   /* kept for the next small request (see spares) */
        spares[nspare].hi = j->hi;
        spares[nspare].rw = j->rw;
        nspare++;
    } else if (!code_txm() || getenv("LXL_FAKE_TXM")) {   /* (the debugger's regions are never given back) */
        munmap(j->rw, j->hi - j->lo);
        munmap((void *)(uintptr_t)j->lo, j->hi - j->lo);
    }
    __atomic_store_n(&j->hi, 0, __ATOMIC_RELEASE);
    j->lo = 0;
}

/* sys.c: a no-access anonymous reservation at a place the system picked */
void jit_note_reservation(uint64_t lo, uint64_t len) {
    if (!code_txm() || len < RESV_MIN) return;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < NRESV; i++)
        if (!resvs[i].hi) {
            resvs[i] = (struct resv){ .lo = lo, .hi = lo + len, .owner = sys_mm_id() };
            break;
        }
    pthread_mutex_unlock(&lock);
}

/* sys.c, before a no-access anonymous reservation of len bytes anywhere: a kept one of that size (its regions
 * back in the table, for this program), or 0 */
uint64_t jit_take_reservation(uint64_t len) {
    if (!code_txm() || len < RESV_MIN) return 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < NRESV; i++) {
        struct resv *r = &resvs[i];
        if (!r->hi || !r->kept || r->hi - r->lo != len) continue;
        int k;
        for (k = 0; k < r->nreg; k++) {
            struct jit *j = add((uint8_t *)(uintptr_t)r->reg[k].lo, r->reg[k].rw, r->reg[k].hi - r->reg[k].lo);
            if (!j) break;
            n_regions--;   /* (not a new one) */
        }
        if (k < r->nreg) {   /* (table full: give up on this one) */
            pthread_mutex_unlock(&lock);
            return 0;
        }
        r->kept = 0;
        r->nreg = 0;
        r->owner = sys_mm_id();
        n_taken++;
        publish();
        pthread_mutex_unlock(&lock);
        if (lxl_trace) lxl_log("JIT reservation %#llx (+%llu MB) reused", (unsigned long long)r->lo, (unsigned long long)(len >> 20));
        return r->lo;
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

/* does [lo, hi) touch a kept reservation (sys.c refuses to unmap or map over one) */
int jit_kept_overlaps(uint64_t lo, uint64_t hi) {
    int hit = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < NRESV && !hit; i++) hit = resvs[i].hi && resvs[i].kept && lo < resvs[i].hi && hi > resvs[i].lo;
    pthread_mutex_unlock(&lock);
    return hit;
}

/* (under the lock) owner's reservations that hold JIT regions are kept for the next program; the others are
 * forgotten */
static void keep_reservations(int owner) {
    for (int i = 0; i < NRESV; i++) {
        struct resv *r = &resvs[i];
        if (!r->hi || r->kept || (owner >= 0 && r->owner != owner)) continue;
        int in[RESV_REGS], n = 0, other = 0;
        for (int k = 0; k < njit; k++) {
            struct jit *j = &jits[k];
            if (!j->hi || j->hi <= r->lo || j->lo >= r->hi) continue;
            if (j->lo < r->lo || j->hi > r->hi || j->owner != r->owner || n == RESV_REGS) other = 1;
            else in[n++] = k;
        }
        if (!n || other) { r->hi = 0; continue; }
        /* the rest becomes no-access again (fresh), between the regions */
        uint64_t a = r->lo;
        while (a < r->hi) {
            uint64_t b = next_region(a - 1, r->hi);
            struct jit *at = jit_of(a, 1);
            if (at) { a = at->hi; continue; }
            if (b > a && mmap((void *)(uintptr_t)a, b - a, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED) {
                lxl_log("cannot keep the JIT reservation %#llx for the next program: %s", (unsigned long long)r->lo, strerror(errno));
                r->hi = 0;
                break;
            }
            a = b;
        }
        if (!r->hi) continue;
        mem_untrack(r->lo, r->hi);
        for (int k = 0; k < n; k++) {
            struct jit *j = &jits[in[k]];
            r->reg[k].lo = j->lo;
            r->reg[k].hi = j->hi;
            r->reg[k].rw = j->rw;
            __atomic_store_n(&j->hi, 0, __ATOMIC_RELEASE);   /* out of the table, not unmapped */
            j->lo = 0;
        }
        r->nreg = n;
        r->kept = 1;
        r->owner = -1;
        n_kept++;
    }
}

/* [lo, hi) taken out of region j: both views unmapped there, the entry shrunk or split in two. Not with the
 * debugger's regions (never given back, nothing can be mapped over them): they stay as they are. */
static void cut(struct jit *j, uint64_t lo, uint64_t hi, int spare) {
    uint64_t s = lo > j->lo ? lo : j->lo, e = hi < j->hi ? hi : j->hi;
    if (s >= e) return;
    if (s == j->lo && e == j->hi) { forget(j, spare); return; }
    if (code_txm() && !getenv("LXL_FAKE_TXM")) return;
    munmap(j->rw + (s - j->lo), e - s);
    munmap((void *)(uintptr_t)s, e - s);
    if (s > j->lo && e < j->hi) {   /* the middle: the part above becomes its own entry */
        struct jit *k = add((uint8_t *)(uintptr_t)e, j->rw + (e - j->lo), j->hi - e);
        if (k) {
            k->owner = j->owner;
            n_regions--;   /* (not a new one) */
            region_bytes -= j->hi - e;
        }
        __atomic_store_n(&j->hi, s, __ATOMIC_RELEASE);
    } else if (s == j->lo) {
        j->rw += e - j->lo;
        j->lo = e;
    } else __atomic_store_n(&j->hi, s, __ATOMIC_RELEASE);
}

/* munmap of [lo, hi) (spare = 1) or memory mapped over it (0): the JIT memory in it goes (cut). Writes the parts
 * of [lo, hi) that are not JIT memory into holes (up to max, as lo/hi pairs): the caller unmaps those. They are
 * found before the cut: a region that went (or was kept as a spare) is no hole, its views are not the caller's. */
static int holes_of(uint64_t lo, uint64_t hi, uint64_t (*holes)[2], int max) {
    int n = 0;
    for (uint64_t a = lo; a < hi && n < max; ) {
        struct jit *j = jit_of(a, 1);
        if (j) { a = j->hi; continue; }
        uint64_t e = next_region(a, hi);
        holes[n][0] = a;
        holes[n][1] = e;
        n++;
        a = e;
    }
    return n;
}
int jit_holes(uint64_t lo, uint64_t hi, uint64_t (*holes)[2], int max) {
    pthread_mutex_lock(&lock);
    int n = holes_of(lo, hi, holes, max);
    pthread_mutex_unlock(&lock);
    return n;
}
int jit_unmap(uint64_t lo, uint64_t hi, uint64_t (*holes)[2], int max, int spare) {
    pthread_mutex_lock(&lock);
    int n = holes_of(lo, hi, holes, max);
    int k = njit;   /* (cut may add an entry at the end: it lies above hi) */
    for (int i = 0; i < k; i++)
        if (jits[i].hi && jits[i].lo < hi && jits[i].hi > lo) cut(&jits[i], lo, hi, spare);
    for (int i = 0; i < NRESV; i++)
        if (resvs[i].hi && !resvs[i].kept && lo < resvs[i].hi && hi > resvs[i].lo) resvs[i].hi = 0;
    publish();
    pthread_mutex_unlock(&lock);
    return n;
}

/* write n bytes at ea (JIT memory) through the aliases; 0: some of it is not JIT memory */
int jit_write(uint64_t ea, const void *data, size_t n) {
    for (size_t i = 0; i < n; ) {
        struct jit *k = jit_of(ea + i, 1);
        if (!k) return 0;
        size_t m = k->hi - (ea + i) < n - i ? (size_t)(k->hi - (ea + i)) : n - i;
        memcpy(k->rw + (ea + i - k->lo), (const uint8_t *)data + i, m);
        i += m;
    }
    return 1;
}

/* whether [lo, hi) is all JIT memory (mprotect, or an uncommit mapped over it, leave it as it is) */
int jit_covers(uint64_t lo, uint64_t hi) {
    for (uint64_t a = lo; a < hi; ) {
        struct jit *j = jit_of(a, 1);
        if (!j) return 0;
        a = j->hi;
    }
    return 1;
}

void jit_release_mm(int owner) {
    pthread_mutex_lock(&lock);
    if (code_txm() && !getenv("LXL_NO_JIT_KEEP")) keep_reservations(owner);
    for (int i = 0; i < njit; i++)
        if (jits[i].hi && (owner < 0 || jits[i].owner == owner)) {
            if (getenv("LXL_JIT_X18") && mem_host_mapped(jits[i].lo, jits[i].hi))
                lxl_log("JIT region %#llx-%#llx: %ld words that name x18", (unsigned long long)jits[i].lo, (unsigned long long)jits[i].hi,
                        code_x18_scan((const uint8_t *)(uintptr_t)jits[i].lo, (const uint8_t *)(uintptr_t)jits[i].hi, 12));
            forget(&jits[i], 1);
        }
    publish();
    pthread_mutex_unlock(&lock);
}

void jit_stats(long *stores, long *zva, long *regions, long *recommits, uint64_t *bytes) {
    *stores = n_stores; *zva = n_zva; *regions = n_regions; *recommits = n_recommits; *bytes = region_bytes;
}
void jit_keep_stats(long *kept, long *taken, long *spared) { *kept = n_kept; *taken = n_taken; *spared = n_spared; }

/* ---- emulating one store into a JIT region ---- */
static uint64_t sext(uint64_t v, int bits) { return (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits)); }
static uint64_t rx_(struct lxl_fault *f, int r) { return r == 31 ? 0 : f->x[r]; }           /* data: 31 is xzr */
static uint64_t rb_(struct lxl_fault *f, int r) { return r == 31 ? f->sp : f->x[r]; }       /* base: 31 is sp */
static void setb(struct lxl_fault *f, int r, uint64_t v) { if (r == 31) f->sp = v; else f->x[r] = v; }
static void setx(struct lxl_fault *f, int r, uint64_t v) { if (r != 31) f->x[r] = v; }

/* the bytes of register r (general or SIMD) for an n-byte store */
static int reg_bytes(struct lxl_fault *f, int v, int r, unsigned n, uint8_t *out) {
    if (v) {
        if (!f->v) return 0;
        memcpy(out, f->v + 16 * r, n);
    } else {
        uint64_t x = rx_(f, r);
        memcpy(out, &x, n);
    }
    return 1;
}

static uint64_t load_n(uint64_t ea, unsigned n) {   /* (the read+exec view can be read) */
    uint64_t v = 0;
    memcpy(&v, (void *)(uintptr_t)ea, n);
    return v;
}

static uint64_t extend(uint64_t v, int option, int shift) {
    switch (option) {
    case 2: v = (uint32_t)v; break;                  /* uxtw */
    case 6: v = (uint64_t)(int64_t)(int32_t)v; break;   /* sxtw */
    case 3: case 7: break;                           /* lsl / sxtx */
    default: return ~0ull;
    }
    return v << shift;
}

static unsigned dczva_bytes(void) {
    uint64_t d;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(d));
    return 4u << (d & 0xf);
}

/* 1: insn (at f->pc) was a store into a JIT region, done; f->pc moved on. 0: anything else. */
static int emulate(uint32_t i, struct lxl_fault *f) {
    uint8_t buf[64];
    int rt = i & 31, rn = (i >> 5) & 31;
    unsigned size = i >> 30;
    if ((i & 0x3B000000) == 0x39000000 || (i & 0x3B200000) == 0x38000000 || (i & 0x3B200C00) == 0x38200800) {
        /* str/strb/strh (imm12, imm9 pre/post/unscaled/unprivileged, register offset), also SIMD&FP */
        int v = (i >> 26) & 1, opc = (i >> 22) & 3;
        if (!(opc == 0 || (v && opc == 2 && size == 0))) return 0;
        unsigned scale = v && opc == 2 ? 4 : size, n = 1u << scale;
        uint64_t base = rb_(f, rn), ea, wb = 0;
        int dowb = 0;
        if ((i & 0x3B000000) == 0x39000000) ea = base + (((i >> 10) & 0xfff) << scale);
        else if ((i & 0x3B200C00) == 0x38200800) {
            uint64_t off = extend(rx_(f, (i >> 16) & 31), (i >> 13) & 7, (i >> 12) & 1 ? (int)scale : 0);
            if (off == ~0ull) return 0;
            ea = base + off;
        } else {
            uint64_t imm = sext((i >> 12) & 0x1ff, 9);
            int idx = (i >> 10) & 3;
            ea = idx == 1 ? base : base + imm;
            if (idx == 1 || idx == 3) { dowb = 1; wb = base + imm; }
        }
        if (!reg_bytes(f, v, rt, n, buf) || !put(ea, buf, n)) return 0;
        if (dowb) setb(f, rn, wb);
    } else if ((i & 0x3A400000) == 0x28000000) {   /* stp/stnp (offset, pre, post), also SIMD&FP */
        int v = (i >> 26) & 1, type = (i >> 23) & 3, opc = i >> 30, rt2 = (i >> 10) & 31;
        if (!v && opc == 1) return 0;   /* stgp */
        unsigned scale = v ? 2 + opc : (opc ? 3 : 2), n = 1u << scale;
        uint64_t base = rb_(f, rn), imm = sext((i >> 15) & 0x7f, 7) << scale;
        uint64_t ea = type == 1 ? base : base + imm;
        if (!reg_bytes(f, v, rt, n, buf) || !reg_bytes(f, v, rt2, n, buf + n) || !put(ea, buf, 2 * n)) return 0;
        if (type == 1 || type == 3) setb(f, rn, base + imm);
    } else if ((i & 0x3FFF7C00) == 0x089F7C00) {   /* stlr / stllr */
        unsigned n = 1u << size;
        if (!reg_bytes(f, 0, rt, n, buf) || !put(rb_(f, rn), buf, n)) return 0;
    } else if ((i & 0x3FE00C00) == 0x19000000) {   /* stlur{b,h} */
        unsigned n = 1u << size;
        if (!reg_bytes(f, 0, rt, n, buf) || !put(rb_(f, rn) + sext((i >> 12) & 0x1ff, 9), buf, n)) return 0;
    } else if ((i & 0x3FE07C00) == 0x08007C00) {   /* stxr / stlxr: done (not atomic against other writers) */
        unsigned n = 1u << size;
        if (!reg_bytes(f, 0, rt, n, buf) || !put(rb_(f, rn), buf, n)) return 0;
        setx(f, (i >> 16) & 31, 0);
    } else if ((i & 0x3FA07C00) == 0x08A07C00) {   /* cas{a,l,al}{b,h}: compare, store if equal */
        unsigned n = 1u << size;
        int rs = (i >> 16) & 31;
        uint64_t ea = rb_(f, rn), mask = n == 8 ? ~0ull : (1ull << (8 * n)) - 1;
        if (!jit_of(ea, n)) return 0;
        uint64_t old = load_n(ea, n);
        if (old == (rx_(f, rs) & mask)) { reg_bytes(f, 0, rt, n, buf); put(ea, buf, n); }
        setx(f, rs, old);
    } else if ((i & 0x3F200C00) == 0x38200000 && !((i >> 26) & 1)) {   /* ldadd, ldclr, ldeor, ldset, ld[su]{max,min}, swp */
        unsigned n = 1u << size;
        int rs = (i >> 16) & 31, o3 = (i >> 15) & 1, op = (i >> 12) & 7;
        uint64_t ea = rb_(f, rn), mask = n == 8 ? ~0ull : (1ull << (8 * n)) - 1;
        if (!jit_of(ea, n)) return 0;
        uint64_t old = load_n(ea, n), s = rx_(f, rs) & mask, r;
        int64_t so = (int64_t)sext(old, 8 * n), ss = (int64_t)sext(s, 8 * n);
        if (o3) { if (op) return 0; r = s; }
        else switch (op) {
            case 0: r = old + s; break;
            case 1: r = old & ~s; break;
            case 2: r = old ^ s; break;
            case 3: r = old | s; break;
            case 4: r = so > ss ? old : s; break;
            case 5: r = so < ss ? old : s; break;
            case 6: r = old > s ? old : s; break;
            default: r = old < s ? old : s; break;
        }
        r &= mask;
        memcpy(buf, &r, n);
        put(ea, buf, n);
        setx(f, rt, old);
    } else if ((i & 0xFFFFFFE0) == 0xD50B7420) {   /* dc zva: zero a block (glibc's memset) */
        unsigned n = dczva_bytes();
        uint64_t ea = rx_(f, rt) & ~(uint64_t)(n - 1);
        if (n > sizeof buf) return 0;
        memset(buf, 0, n);
        if (!put(ea, buf, n)) return 0;
        __atomic_add_fetch(&n_zva, 1, __ATOMIC_RELAXED);
    } else return 0;
    __atomic_add_fetch(&n_stores, 1, __ATOMIC_RELAXED);
    f->pc += 4;
    return 1;
}

/* Faults lxl handles itself, from the host signal handler or the Mach exception handler. 1: handled, f changed
 * (the thread continues with it). */
/* CTR_EL0 as Linux programs read it (cache line sizes for their cache maintenance: __clear_cache, HotSpot). Linux
 * lets them; Apple traps the read (SIGILL). Lines of 64 bytes (Apple's are 128: smaller is safe, the loops only do
 * some lines twice), PIPT instruction cache, IDC/DIC not set (so they do clean and invalidate). */
#define CTR_EL0_VALUE 0x8444C004ull

int lxl_fault_hook(struct lxl_fault *f) {
    if (f->sig == 4 && f->pc && !(f->pc & 3)) {   /* an instruction Apple does not allow in user mode */
        uint32_t insn;
        memcpy(&insn, (const void *)(uintptr_t)f->pc, 4);
        if ((insn & 0xffffffe0u) == 0xd53b0020u) {   /* mrs xt, ctr_el0 */
            setx(f, insn & 31, CTR_EL0_VALUE);
            f->pc += 4;
            return 1;
        }
    }
    if (f->pc == (uint64_t)(uintptr_t)lxl_resume_trap) {   /* lxl_resume_exact: every register from regs (x0) */
        const struct regs *r = (const struct regs *)(uintptr_t)f->x[0];
        uint64_t sp = f->x[1], pc = f->x[2];
        for (int i = 0; i < 31; i++) f->x[i] = r->x[i];
        f->sp = sp;
        f->pc = pc;
        f->pstate = (f->pstate & ~0xF0000000ull) | (r->nzcv & 0xF0000000ull);
        return 1;
    }
    return jit_fault(f);
}

/* A store into a JIT region: done through the alias. 1: handled, f->pc after it. */
/* where the stores come from (LXL_STATS): pc -> count, open addressing, approximate under races */
#define NSITE 4096
static struct { uint64_t pc; long n; } sites[NSITE];
static void count_site(uint64_t pc) {
    for (unsigned i = (unsigned)(pc >> 2) * 2654435761u % NSITE, k = 0; k < 64; k++, i = (i + 1) % NSITE) {
        uint64_t z = 0;
        if (sites[i].pc == pc || __atomic_compare_exchange_n(&sites[i].pc, &z, pc, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) ||
            sites[i].pc == pc) {
            __atomic_add_fetch(&sites[i].n, 1, __ATOMIC_RELAXED);
            return;
        }
    }
}
void jit_top_sites(void) {
    long total = 0, nsites = 0;
    for (int i = 0; i < NSITE; i++) if (sites[i].pc) { total += sites[i].n; nsites++; }
    if (!nsites) return;
    lxl_log("JIT stores came from %ld places; the busiest:", nsites);
    for (int t = 0; t < 8; t++) {
        int best = -1;
        for (int i = 0; i < NSITE; i++) if (sites[i].pc && sites[i].n > 0 && (best < 0 || sites[i].n > sites[best].n)) best = i;
        if (best < 0) break;
        uint64_t off = 0;
        const char *name = code_object_of(sites[best].pc, &off);
        uint32_t insn = 0;   /* (the program may be gone already: its memory with it) */
        if (mem_host_mapped(sites[best].pc, sites[best].pc + 4)) memcpy(&insn, (void *)(uintptr_t)sites[best].pc, 4);
        lxl_log("  %ld (%.0f%%) at %s+%#llx: %08x", sites[best].n, 100.0 * sites[best].n / total, name ? name : "?",
                (unsigned long long)off, insn);
        sites[best].n = -sites[best].n;   /* (listed; put back below) */
    }
    for (int i = 0; i < NSITE; i++) if (sites[i].n < 0) sites[i].n = -sites[i].n;
}

int jit_fault(struct lxl_fault *f) {
    if (!__atomic_load_n(&njit, __ATOMIC_ACQUIRE) || (f->pc & 3)) return 0;
    if (f->sig != 11 && f->sig != 7) return 0;   /* SIGSEGV / SIGBUS, Linux numbers (a write to read+exec memory) */
    if (f->addr && !jit_of(f->addr, 1) && !jit_of(f->addr & ~63ull, 1)) return 0;
    uint32_t insn;
    memcpy(&insn, (void *)(uintptr_t)f->pc, 4);
    uint64_t pc = f->pc;
    int was_patched = (insn & 0xFC000000u) == 0x14000000u && code_store_original(pc, &insn);   /* (patched meanwhile) */
    struct jit *to = f->addr ? jit_of(f->addr, 1) : NULL;
    int r = emulate(insn, f);
    if (r && stats_on) count_site(pc);
    if (r && patch_on && to && !was_patched && !jit_of(pc, 4)) code_patch_store(pc, insn, to->owner);   /* next time no fault */
    if (!r && lxl_trace) lxl_log("JIT region write not emulated: %08x at %#llx (address %#llx)", insn, (unsigned long long)f->pc, (unsigned long long)f->addr);
    return r;
}
