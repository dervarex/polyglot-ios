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

struct jit { uint64_t lo, hi; uint8_t *rw; int owner; };
#define NJIT 256
static struct jit jits[NJIT];
static int njit;   /* (entries are only added under the lock; the fault path reads them without it) */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long n_stores, n_zva;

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

/* mmap of anonymous write+exec memory: a JIT region at addr (MAP_FIXED) or anywhere. Returns its address or 0. */
uint64_t jit_map(uint64_t addr, size_t len, int fixed) {
    uint8_t *rw = NULL;
    uint8_t *rx = code_dual_map(fixed ? (uint8_t *)(uintptr_t)addr : NULL, len, &rw);
    if (!rx) return 0;
    for (size_t o = 0; o < len; o += 16384) rw[o] = 0;   /* (the debugger writes a byte into every page) */
    pthread_mutex_lock(&lock);
    int i = 0;
    while (i < njit && jits[i].hi) i++;   /* (a free entry, or a new one) */
    if (i == NJIT) {
        pthread_mutex_unlock(&lock);
        lxl_log("more than %d JIT regions", NJIT);
        munmap(rw, len);
        return 0;
    }
    jits[i].rw = rw;
    jits[i].owner = sys_mm_id();
    jits[i].lo = (uint64_t)(uintptr_t)rx;
    __atomic_store_n(&jits[i].hi, (uint64_t)(uintptr_t)rx + len, __ATOMIC_RELEASE);
    if (i == njit) __atomic_store_n(&njit, njit + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&lock);
    if (lxl_trace) lxl_log("JIT region %p..%p (writable alias %p)", rx, rx + len, rw);
    return (uint64_t)(uintptr_t)rx;
}

static void forget(struct jit *j) {
    if (!code_txm() || getenv("LXL_FAKE_TXM")) {   /* (the debugger's regions are never given back) */
        munmap(j->rw, j->hi - j->lo);
        munmap((void *)(uintptr_t)j->lo, j->hi - j->lo);
    }
    __atomic_store_n(&j->hi, 0, __ATOMIC_RELEASE);
    j->lo = 0;
}

/* munmap of [lo, hi): regions entirely inside go (a partial unmap of a region is ignored: it stays) */
void jit_unmap(uint64_t lo, uint64_t hi) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < njit; i++)
        if (jits[i].hi && jits[i].lo >= lo && jits[i].hi <= hi) forget(&jits[i]);
    pthread_mutex_unlock(&lock);
}

void jit_release_mm(int owner) {
    pthread_mutex_lock(&lock);
    for (int i = 0; i < njit; i++)
        if (jits[i].hi && (owner < 0 || jits[i].owner == owner)) forget(&jits[i]);
    pthread_mutex_unlock(&lock);
}

void jit_stats(long *stores, long *zva) { *stores = n_stores; *zva = n_zva; }

/* ---- emulating one store into a JIT region ---- */
static uint64_t sext(uint64_t v, int bits) { return (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits)); }
static uint64_t rx_(struct lxl_fault *f, int r) { return r == 31 ? 0 : f->x[r]; }           /* data: 31 is xzr */
static uint64_t rb_(struct lxl_fault *f, int r) { return r == 31 ? f->sp : f->x[r]; }       /* base: 31 is sp */
static void setb(struct lxl_fault *f, int r, uint64_t v) { if (r == 31) f->sp = v; else f->x[r] = v; }
static void setx(struct lxl_fault *f, int r, uint64_t v) { if (r != 31) f->x[r] = v; }

static int put(uint64_t ea, const void *data, unsigned n) {
    struct jit *j = jit_of(ea, n);
    if (!j) return 0;
    uint8_t *w = j->rw + (ea - j->lo);
    if (n == 4 && !(ea & 3)) { uint32_t v; memcpy(&v, data, 4); __atomic_store_n((uint32_t *)w, v, __ATOMIC_RELEASE); }
    else if (n == 8 && !(ea & 7)) { uint64_t v; memcpy(&v, data, 8); __atomic_store_n((uint64_t *)w, v, __ATOMIC_RELEASE); }
    else memcpy(w, data, n);
    return 1;
}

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
int lxl_fault_hook(struct lxl_fault *f) {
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
int jit_fault(struct lxl_fault *f) {
    if (!__atomic_load_n(&njit, __ATOMIC_ACQUIRE) || (f->pc & 3)) return 0;
    if (f->sig != 11 && f->sig != 7) return 0;   /* SIGSEGV / SIGBUS, Linux numbers (a write to read+exec memory) */
    if (f->addr && !jit_of(f->addr, 1) && !jit_of(f->addr & ~63ull, 1)) return 0;
    uint32_t insn;
    memcpy(&insn, (void *)(uintptr_t)f->pc, 4);
    int r = emulate(insn, f);
    if (!r && lxl_trace) lxl_log("JIT region write not emulated: %08x at %#llx (address %#llx)", insn, (unsigned long long)f->pc, (unsigned long long)f->addr);
    return r;
}
