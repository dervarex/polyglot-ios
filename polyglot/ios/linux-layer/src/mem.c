/* The memory programs mapped, so that it can be given back when they end (lxl runs many Linux processes in
 * one host process: the iPad app). Each range belongs to a memory space (sys_mm_id(): the process that mapped
 * it, or 0). Ranges are kept sorted and merged with neighbours of the same owner; an munmap takes its range out
 * first, so nothing in here can belong to anyone else. */
#include "lxl.h"
#include <errno.h>
#include <pthread.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* save: private and writable (fork saves it); arena: in TXM code memory (a library's data: saved by fork, but
 * never given back here - code memory stays) */
struct range { uint64_t lo, hi; int owner, save, arena; };
static struct range *rs;
static int n, cap;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void insert_at(int i, uint64_t lo, uint64_t hi, int owner, int save, int arena) {
    if (n == cap) {
        int c = cap ? cap * 2 : 256;
        struct range *m = realloc(rs, (size_t)c * sizeof *rs);
        if (!m) return;   /* out of memory: the range is just not given back */
        rs = m;
        cap = c;
    }
    memmove(&rs[i + 1], &rs[i], (size_t)(n - i) * sizeof *rs);
    rs[i] = (struct range){ lo, hi, owner, save, arena };
    n++;
}

static void cut(uint64_t lo, uint64_t hi) {   /* lock held */
    for (int i = 0; i < n;) {
        struct range r = rs[i];
        if (r.hi <= lo || r.lo >= hi) { i++; continue; }
        if (r.lo < lo && r.hi > hi) {          /* split */
            rs[i].hi = lo;
            insert_at(i + 1, hi, r.hi, r.owner, r.save, r.arena);
            return;
        }
        if (r.lo < lo) { rs[i].hi = lo; i++; continue; }
        if (r.hi > hi) { rs[i].lo = hi; i++; continue; }
        memmove(&rs[i], &rs[i + 1], (size_t)(n - i - 1) * sizeof *rs);
        n--;
    }
}

static void put(uint64_t lo, uint64_t hi, int owner, int save, int arena) {   /* lock held, [lo, hi) not in */
    int i = 0;
    while (i < n && rs[i].lo < lo) i++;
    insert_at(i, lo, hi, owner, save, arena);
    /* merge with neighbours that touch */
    if (i > 0 && rs[i - 1].hi == rs[i].lo && rs[i - 1].owner == owner && rs[i - 1].save == save && rs[i - 1].arena == arena) {
        rs[i - 1].hi = rs[i].hi;
        memmove(&rs[i], &rs[i + 1], (size_t)(n - i - 1) * sizeof *rs);
        n--;
        i--;
    }
    if (i + 1 < n && rs[i].hi == rs[i + 1].lo && rs[i + 1].owner == owner && rs[i + 1].save == save && rs[i + 1].arena == arena) {
        rs[i].hi = rs[i + 1].hi;
        memmove(&rs[i + 1], &rs[i + 2], (size_t)(n - i - 2) * sizeof *rs);
        n--;
    }
}

static void track(uint64_t lo, uint64_t hi, int save, int arena) {
    if (hi <= lo) return;
    int owner = sys_mm_id();
    pthread_mutex_lock(&lock);
    cut(lo, hi);
    put(lo, hi, owner, save, arena);
    pthread_mutex_unlock(&lock);
}

void mem_track_rw(uint64_t lo, uint64_t hi, int save) { track(lo, hi, save, 0); }

void mem_track_arena(uint64_t lo, uint64_t hi, int save) { track(lo, hi, save, 1); }

void mem_track(uint64_t lo, uint64_t hi) { mem_track_rw(lo, hi, 0); }

/* mprotect: the tracked parts of [lo, hi) are (not) private writable memory now */
void mem_set_save(uint64_t lo, uint64_t hi, int save) {
    if (hi <= lo) return;
    pthread_mutex_lock(&lock);
    struct range part[64];
    int k = 0;
    for (int i = 0; i < n && k < 64; i++) {
        if (rs[i].hi <= lo || rs[i].lo >= hi || rs[i].save == save) continue;
        part[k].lo = rs[i].lo < lo ? lo : rs[i].lo;
        part[k].hi = rs[i].hi > hi ? hi : rs[i].hi;
        part[k].owner = rs[i].owner;
        part[k].arena = rs[i].arena;
        k++;
    }
    for (int j = 0; j < k; j++) { cut(part[j].lo, part[j].hi); put(part[j].lo, part[j].hi, part[j].owner, save, part[j].arena); }
    pthread_mutex_unlock(&lock);
}

void mem_untrack(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return;
    pthread_mutex_lock(&lock);
    cut(lo, hi);
    pthread_mutex_unlock(&lock);
}

/* Is all of [lo, hi) mapped in the host process (guest addresses are host addresses)? For mincore, which programs
 * use to find unmapped address ranges: Linux fails it with ENOMEM there. gnulib's stack finder (grep's c-stack)
 * probes upwards 16 MB at a time until it does; lxl answering "mapped" everywhere made grep loop for ever on
 * macOS, where /proc/self/maps does not lead it to its stack first (2026-12-25). */
int mem_host_mapped(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return 1;
    if (hi > (1ull << 48)) return 0;   /* beyond any user address space */
#ifdef __APPLE__
    vm_address_t a = (vm_address_t)lo;   /* (vm_region_64: the iOS SDK has no mach_vm.h) */
    while (a < hi) {
        vm_address_t at = a;
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
            return 0;   /* nothing at or after a */
        if (at > a) return 0;   /* a gap before the next region */
        a = at + size;
    }
    return 1;
#else
    unsigned char vec[256];
    uint64_t pg = (uint64_t)getpagesize();
    for (uint64_t a = lo & ~(pg - 1); a < hi; ) {
        uint64_t end = a + pg * sizeof vec < hi ? a + pg * sizeof vec : hi;
        if (mincore((void *)(uintptr_t)a, (size_t)(end - a), (void *)vec) != 0 && errno == ENOMEM) return 0;
        a = end;
    }
    return 1;
#endif
}

/* how far from lo (up to hi) the host's memory is mapped with no access at all (a program's reservation, as the
 * JVM's code cache is before it commits it): the first address that is not, or hi */
uint64_t mem_host_none_until(uint64_t lo, uint64_t hi) {
#ifdef __APPLE__
    vm_address_t a = (vm_address_t)lo;
    while (a < hi) {
        vm_address_t at = a;
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &at, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
            return a;
        if (at > a || info.protection != VM_PROT_NONE) return a;
        a = at + size;
    }
    return hi;
#else
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return lo;
    uint64_t a = lo;
    char line[512];
    while (a < hi && fgets(line, sizeof line, f)) {
        unsigned long long s, e;
        char perms[8] = "";
        if (sscanf(line, "%llx-%llx %7s", &s, &e, perms) != 3 || e <= a) continue;
        if (s > a || strncmp(perms, "---", 3)) break;
        a = e;
    }
    fclose(f);
    return a < hi ? a : hi;
#endif
}

/* the tracked range containing a (0 if none) */
int mem_range_of(uint64_t a, uint64_t *lo, uint64_t *hi) {
    int found = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n && !found; i++)
        if (a >= rs[i].lo && a < rs[i].hi) { *lo = rs[i].lo; *hi = rs[i].hi; found = 1; }
    pthread_mutex_unlock(&lock);
    return found;
}

/* give back the ranges of one owner (-1: all) */
uint64_t mem_release(int owner) {
    uint64_t total = 0;
    pthread_mutex_lock(&lock);
    int bad = 0, err = 0, k = 0;
    uint64_t bad_bytes = 0;
    for (int i = 0; i < n; i++) {
        if (owner >= 0 && rs[i].owner != owner) { rs[k++] = rs[i]; continue; }
        if (rs[i].arena) continue;   /* (code memory: stays, only forgotten here) */
        size_t len = (size_t)(rs[i].hi - rs[i].lo);
        if (munmap((void *)(uintptr_t)rs[i].lo, len) != 0) {
            err = errno;
#ifdef __APPLE__
            if (vm_deallocate(mach_task_self(), (vm_address_t)rs[i].lo, len) == KERN_SUCCESS) { total += len; continue; }
#endif
            bad++;
            bad_bytes += len;
            continue;
        }
        total += len;
    }
    if (bad) lxl_log("%d memory ranges (%llu MB) could not be given back (%s)", bad, (unsigned long long)(bad_bytes >> 20), strerror(err));
    n = k;
    pthread_mutex_unlock(&lock);
    return total;
}

uint64_t mem_release_all(void) { return mem_release(-1); }

/* ---- fork: the parent's writable memory is saved before the child runs on it, and put back afterwards ---- */
struct piece { uint64_t lo, hi; uint8_t *copy; int zero; };   /* zero: was not in memory (no copy) */
struct mem_snap { int n, cap; struct piece *p; uint64_t bytes; };

struct snap_arg { struct mem_snap *s; const uint64_t *skip; int nskip; };

static void add_piece(struct mem_snap *s, uint64_t lo, uint64_t hi, int zero) {
    if (hi <= lo) return;
    if (s->n == s->cap) {
        int c = s->cap ? s->cap * 2 : 64;
        struct piece *q = realloc(s->p, (size_t)c * sizeof *q);
        if (!q) return;
        s->p = q;
        s->cap = c;
    }
    s->p[s->n++] = (struct piece){ lo, hi, NULL, zero };
    if (!zero) s->bytes += hi - lo;
}

static int in_memory(unsigned char v) {
#ifdef __APPLE__
    return v != 0;   /* (any state: in memory, compressed or paged out - it has contents) */
#else
    return (v & 1) != 0;
#endif
}

static void snap_region(struct snap_arg *a, uint64_t lo, uint64_t hi) {
    /* minus the skipped windows (unused stack, brk beyond its end) */
    for (int k = 0; k < a->nskip; k++) {
        uint64_t sl = a->skip[2 * k], sh = a->skip[2 * k + 1];
        if (sh <= lo || sl >= hi) continue;
        if (sl > lo) snap_region(a, lo, sl);
        if (sh < hi) snap_region(a, sh, hi);
        return;
    }
    /* only pages in memory: the rest was never written (reads as zeros) - thread stacks are mostly that */
    uint64_t pg = (uint64_t)getpagesize();
    lo &= ~(pg - 1);
    unsigned char vec[4096];
    while (lo < hi) {
        uint64_t end = lo + pg * sizeof vec < hi ? lo + pg * sizeof vec : hi;
        size_t np = (size_t)((end - lo + pg - 1) / pg);
        if (mincore((void *)(uintptr_t)lo, (size_t)(end - lo), (void *)vec) != 0) { add_piece(a->s, lo, end, 0); lo = end; continue; }
        size_t i = 0;
        while (i < np) {   /* runs of pages in memory (copied) and not (zeros: made zeros again if the child wrote them) */
            int in = in_memory(vec[i]);
            size_t j = i;
            while (j < np && in_memory(vec[j]) == in) j++;
            add_piece(a->s, lo + i * pg, lo + j * pg < end ? lo + j * pg : end, !in);
            i = j;
        }
        lo = end;
    }
}

/* the memory space's private writable memory, copied (NULL: more than limit bytes, or no memory) */
struct mem_snap *mem_snapshot(int owner, const uint64_t *skip, int nskip, uint64_t limit) {
    struct mem_snap *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    struct snap_arg a = { s, skip, nskip };
    pthread_mutex_lock(&lock);
    for (int i = 0; i < n; i++)
        if (rs[i].owner == owner && rs[i].save) snap_region(&a, rs[i].lo, rs[i].hi);
    pthread_mutex_unlock(&lock);
    if (s->bytes > limit) { mem_snap_free(s); return NULL; }
    for (int i = 0; i < s->n; i++) {
        if (s->p[i].zero) continue;
        size_t len = (size_t)(s->p[i].hi - s->p[i].lo);
        s->p[i].copy = malloc(len);
        if (!s->p[i].copy) { mem_snap_free(s); return NULL; }
        memcpy(s->p[i].copy, (void *)(uintptr_t)s->p[i].lo, len);
    }
    return s;
}

/* copy it back where it is still private writable memory (the child may have unmapped some) */
/* pages of [lo, hi) that were not in memory and are now: zeros again */
static void zero_written(uint64_t lo, uint64_t hi) {
    uint64_t pg = (uint64_t)getpagesize(), a = lo & ~(pg - 1);
    unsigned char vec[4096];
    while (a < hi) {
        uint64_t end = a + pg * sizeof vec < hi ? a + pg * sizeof vec : hi;
        size_t np = (size_t)((end - a + pg - 1) / pg);
        int ok = mincore((void *)(uintptr_t)a, (size_t)(end - a), (void *)vec) == 0;
        for (size_t i = 0; i < np; i++)
            if (!ok || in_memory(vec[i])) {
                uint64_t x = a + i * pg, y = x + pg < end ? x + pg : end;
                if (x < lo) x = lo;
                if (y > x) memset((void *)(uintptr_t)x, 0, (size_t)(y - x));
            }
        a = end;
    }
}

/* copy back [lo, hi) of piece p, except the keep ranges (lo/hi pairs, sorted or not) */
static void put_back(struct piece *p, uint64_t lo, uint64_t hi, const uint64_t *keep, int nkeep) {
    while (lo < hi) {
        int first = -1;   /* the keep range that starts first among those overlapping [lo, hi) */
        for (int k = 0; k < nkeep; k++)
            if (keep[2 * k + 1] > lo && keep[2 * k] < hi && (first < 0 || keep[2 * k] < keep[2 * first])) first = k;
        uint64_t end = first < 0 ? hi : (keep[2 * first] > lo ? keep[2 * first] : lo);
        if (end > lo) {
            if (!p->zero) memcpy((void *)(uintptr_t)lo, p->copy + (lo - p->lo), (size_t)(end - lo));
            else zero_written(lo, end);
        }
        if (first < 0) break;
        lo = keep[2 * first + 1];
    }
}

void mem_restore_keep(struct mem_snap *s, const uint64_t *keep, int nkeep) {
    if (!s) return;
    pthread_mutex_lock(&lock);
    for (int j = 0; j < s->n; j++) {
        struct piece *p = &s->p[j];
        for (int i = 0; i < n; i++) {
            if (!rs[i].save || rs[i].hi <= p->lo || rs[i].lo >= p->hi) continue;
            uint64_t lo = rs[i].lo < p->lo ? p->lo : rs[i].lo, hi = rs[i].hi > p->hi ? p->hi : rs[i].hi;
            put_back(p, lo, hi, keep, nkeep);
        }
    }
    pthread_mutex_unlock(&lock);
}

void mem_restore(struct mem_snap *s) { mem_restore_keep(s, NULL, 0); }

uint64_t mem_snap_bytes(struct mem_snap *s) { return s ? s->bytes : 0; }

void mem_snap_free(struct mem_snap *s) {
    if (!s) return;
    for (int i = 0; i < s->n; i++) free(s->p[i].copy);
    free(s->p);
    free(s);
}
