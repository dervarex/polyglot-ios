/* lxl [--root DIR] [--cwd DIR] [--env K=V]... [--trace] [--] PROGRAM [ARGS...]
 * Loads a Linux arm64 program (position-independent, as Debian builds them) and its dynamic linker into
 * this process, patches their system calls and starts it like the Linux kernel would.
 * lxl_run() does the same as a library call (the iPad app): one program at a time, on its own threads; when
 * it ends, its memory is given back and the next one can run. Build with -DLXL_NO_MAIN for that. */
#ifndef __APPLE__
#define _GNU_SOURCE   /* dladdr's Dl_info (glibc) */
#endif
#include "lxl.h"
#include "linux_abi.h"
#include "elf64.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef __APPLE__
#ifdef __APPLE__
#include <stdlib.h>   /* arc4random_buf: the iOS SDK has no sys/random.h */
#else
#include <sys/random.h>
#endif
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <unistd.h>

int lxl_trace;
int lxl_log_exec;   /* LXL_LOG_EXEC (the app): every program started, and every request to the debugger */
size_t lxl_page;
char lxl_exe[4096];

#define HWCAP_SAFE 0x1FBull   /* fp asimd aes pmull sha1 sha2 crc32 atomics: every Apple A12+/M chip has them */

void lxl_log(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    void sys_log_write(const char *b, size_t n);
    char line[2100];
    int k = snprintf(line, sizeof line, "lxl: %.*s", n, buf);
    sys_log_write(line, (size_t)(k < (int)sizeof line ? k : (int)sizeof line - 1));
    if (lxl_log_hook) { buf[n - 1] = 0; lxl_log_hook(buf); }
}
void (*lxl_log_hook)(const char *line);

_Noreturn void lxl_die(const char *fmt, ...) {   /* ends the program (only the process if not in one) */
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    lxl_log("%s", buf);
    if (sys_is_program_thread()) sys_program_fail(127);
    _exit(127);
}

/* ---- crashes: say where, in which library ---- */
static void where(const char *label, uint64_t a) {
    uint64_t off;
    const char *o = code_object_of(a, &off);
    Dl_info di;
    if (o) lxl_log("  %s = %#llx (%s+%#llx)", label, (unsigned long long)a, o, (unsigned long long)off);
    else if (a && dladdr((void *)(uintptr_t)a, &di) && di.dli_fname) {   /* the host's code (lxl, the system's libraries) */
        const char *b = strrchr(di.dli_fname, '/');
        b = b ? b + 1 : di.dli_fname;
        if (di.dli_sname && di.dli_saddr)
            lxl_log("  %s = %#llx (host %s: %s+%#llx)", label, (unsigned long long)a, b, di.dli_sname,
                    (unsigned long long)(a - (uint64_t)(uintptr_t)di.dli_saddr));
        else
            lxl_log("  %s = %#llx (host %s+%#llx)", label, (unsigned long long)a, b,
                    (unsigned long long)(a - (uint64_t)(uintptr_t)di.dli_fbase));
    } else lxl_log("  %s = %#llx", label, (unsigned long long)a);
}

/* n bytes at a, if they can be read (through a pipe: unreadable memory is EFAULT, not a second crash) */
static int peek(uint64_t a, void *out, size_t n) {
    static int pfd[2] = { -1, -1 };
    if (pfd[0] < 0 && pipe(pfd) != 0) { pfd[0] = -1; return 0; }
    if (write(pfd[1], (const void *)(uintptr_t)a, n) != (ssize_t)n) return 0;
    return read(pfd[0], out, n) == (ssize_t)n;
}

void lxl_crash_report(int sig, uint64_t addr, uint64_t pc, uint64_t lr, uint64_t sp, const uint64_t *x, const char *how) {
    static const char *const names[] = { [4] = "Illegal instruction", [5] = "Trace/breakpoint trap", [7] = "Bus error",
                                         [8] = "Floating point exception", [11] = "Segmentation fault", [31] = "Bad system call" };
    const char *name = sig > 0 && sig < 32 && names[sig] ? names[sig] : "?";   /* (Linux numbers, the host's may differ) */
    lxl_log("program crashed: signal %d (%s), fault address %#llx%s%s%s", sig, name, (unsigned long long)addr,
            how ? " (" : "", how ? how : "", how ? ")" : "");
    where("pc", pc);
    where("lr", lr);
    lxl_log("  sp = %#llx", (unsigned long long)sp);
    uint64_t ooff;
    if (pc && (pc & 3) == 0 && code_object_of(pc, &ooff)) {
        uint32_t insn = 0;
        memcpy(&insn, (void *)pc, 4);
        lxl_log("  instruction at pc: %08x", insn);
    }
    code_log_stub(pc);
    /* the callers, by the frame records x29 points to (host code always keeps them; a program's code may not) */
    uint64_t fp = x[29];
    for (int i = 0; i < 12 && fp && !(fp & 15); i++) {
        uint64_t rec[2];
        if (!peek(fp, rec, sizeof rec) || !rec[1]) break;
        char label[16];
        snprintf(label, sizeof label, "#%d", i + 1);
        where(label, rec[1] & 0x0000ffffffffffffull);   /* (pointer authentication bits off) */
        if (rec[0] <= fp) break;
        fp = rec[0];
    }
    for (int i = 0; i < 29; i += 4)
        lxl_log("  x%-2d %016llx %016llx %016llx %016llx", i, (unsigned long long)x[i],
                (unsigned long long)(i + 1 < 29 ? x[i + 1] : 0), (unsigned long long)(i + 2 < 29 ? x[i + 2] : 0),
                (unsigned long long)(i + 3 < 29 ? x[i + 3] : 0));
}

/* the fault's registers from a host signal's context, and back */
static void fault_of(int sig, siginfo_t *si, ucontext_t *uc, struct lxl_fault *f) {
    memset(f, 0, sizeof *f);
    f->sig = sig;   /* Linux's numbers: the same for these, but SIGBUS (below) and SIGSYS */
    f->code = si->si_code;
    f->addr = (uint64_t)(uintptr_t)si->si_addr;
#ifdef __APPLE__
    /* Darwin: SIGBUS for an access against a page's protection, SIGSEGV for unmapped memory; Linux: SIGSEGV for
     * both, with SEGV_ACCERR (2) or SEGV_MAPERR (1). Only misalignment (BUS_ADRALN 1) stays a SIGBUS (Linux 7). */
    if (sig == SIGBUS) {
        if (si->si_code == BUS_ADRALN) f->sig = 7;
        else { f->sig = 11; f->code = 2; }
    } else if (sig == SIGSYS) f->sig = 31;
#endif
#ifdef __APPLE__
    for (int i = 0; i < 29; i++) f->x[i] = uc->uc_mcontext->__ss.__x[i];
    f->x[29] = uc->uc_mcontext->__ss.__fp;
    f->x[30] = uc->uc_mcontext->__ss.__lr;
    f->sp = uc->uc_mcontext->__ss.__sp;
    f->pc = uc->uc_mcontext->__ss.__pc;
    f->pstate = uc->uc_mcontext->__ss.__cpsr;
    f->v = (const uint8_t *)uc->uc_mcontext->__ns.__v;
#else
    for (int i = 0; i < 31; i++) f->x[i] = uc->uc_mcontext.regs[i];
    f->sp = uc->uc_mcontext.sp;
    f->pc = uc->uc_mcontext.pc;
    f->pstate = uc->uc_mcontext.pstate;
    const uint32_t *fp = (const uint32_t *)(const void *)uc->uc_mcontext.__reserved;
    if (fp[0] == 0x46508001u) f->v = (const uint8_t *)uc->uc_mcontext.__reserved + 16;   /* fpsimd_context: vregs */
#endif
}
static void fault_to(ucontext_t *uc, const struct lxl_fault *f) {
#ifdef __APPLE__
    for (int i = 0; i < 29; i++) uc->uc_mcontext->__ss.__x[i] = f->x[i];
    uc->uc_mcontext->__ss.__fp = f->x[29];
    uc->uc_mcontext->__ss.__lr = f->x[30];
    uc->uc_mcontext->__ss.__sp = f->sp;
    uc->uc_mcontext->__ss.__pc = f->pc;
    uc->uc_mcontext->__ss.__cpsr = (uint32_t)f->pstate;
#else
    for (int i = 0; i < 31; i++) uc->uc_mcontext.regs[i] = f->x[i];
    uc->uc_mcontext.sp = f->sp;
    uc->uc_mcontext.pc = f->pc;
    uc->uc_mcontext.pstate = f->pstate;
#endif
}

static void on_crash(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    struct lxl_fault f;
    fault_of(sig, si, uc, &f);
    if (lxl_fault_hook(&f)) { fault_to(uc, &f); return; }   /* (a store into JIT memory, lxl_resume_exact) */
    uint64_t hsp = lxl_host_stack();
    if (!sys_is_program_thread() || !hsp) {   /* not the program's: crash as usual */
        lxl_crash_report(f.sig, f.addr, f.pc, f.x[30], f.sp, f.x, NULL);
        signal(sig, SIG_DFL);
        return;
    }
    /* on in sys_fault on this thread's host stack: the program's handler for it runs, or the program ends (not
     * the process) */
    struct lxl_fault *rec = (struct lxl_fault *)(uintptr_t)((hsp - sizeof f - 64) & ~15ull);
    *rec = f;
    rec->v = NULL;
    struct lxl_fault to = f;
    to.pc = (uint64_t)(uintptr_t)&lxl_fault_entry;
    to.sp = (uint64_t)(uintptr_t)rec;
    to.x[0] = (uint64_t)(uintptr_t)rec;
    to.x[29] = to.x[30] = 0;
    fault_to(uc, &to);
}

void lxl_thread_altstack(int on) {   /* each program thread handles its crashes on its own small stack */
    static __thread void *mine;
    if (on) {
        /* and takes the signals lxl uses. A thread starts with its creator's signal mask, and in the app the first
         * one is started from a GCD worker thread, which blocks most signals: SIGUSR1 then never woke a thread
         * waiting in epoll/poll for a signal (cmake waited forever for a child that had ended) */
        sigset_t s;
        sigemptyset(&s);
        int sigs[] = { SIGUSR1, SIGUSR2, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS };
        for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaddset(&s, sigs[i]);
        sigset_t old;
        pthread_sigmask(SIG_UNBLOCK, &s, &old);
        static int told;
        if (sigismember(&old, SIGUSR1) && !__atomic_exchange_n(&told, 1, __ATOMIC_SEQ_CST))
            lxl_log("program threads were started with SIGUSR1 blocked (a GCD thread's mask): unblocked now");
    }
    if (on && !mine) {
        mine = malloc(128 * 1024);
        if (!mine) return;
        stack_t ss = { .ss_sp = mine, .ss_size = 128 * 1024, .ss_flags = 0 };
        sigaltstack(&ss, NULL);
    } else if (!on && mine) {
        stack_t ss = { .ss_sp = NULL, .ss_size = 0, .ss_flags = SS_DISABLE };
        sigaltstack(&ss, NULL);
        free(mine);
        mine = NULL;
    }
}

static void crash_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGSYS };
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) sigaction(sigs[i], &sa, NULL);
}

/* ---- loading ---- */
struct image { uint64_t base, entry, phdr, phnum, lo, hi; char interp[4096]; };


static void load(const char *gpath, struct image *im) {
    char host[8192];
    int e = path_host(L_AT_FDCWD, gpath, host, sizeof host, 1);
    if (e) lxl_die("%s: bad path (%d)", gpath, e);
    int fd = open(host, O_RDONLY | O_CLOEXEC);
    if (fd < 0) lxl_die("cannot open %s (%s): %s", gpath, host, strerror(errno));
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG))
        lxl_die("%s is not an ELF file", gpath);
    if (eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_machine != EM_AARCH64)
        lxl_die("%s is not a 64-bit arm (aarch64) program", gpath);
    if (eh.e_type != ET_DYN)
        lxl_die("%s is not position-independent (ET_EXEC): such programs need the low 4 GB, which macOS/iOS reserve", gpath);
    if (eh.e_phnum > 64 || eh.e_phentsize != sizeof(Elf64_Phdr)) lxl_die("%s: odd program headers", gpath);
    Elf64_Phdr ph[64];
    size_t phsz = eh.e_phnum * sizeof(Elf64_Phdr);
    if (pread(fd, ph, phsz, (off_t)eh.e_phoff) != (ssize_t)phsz) lxl_die("%s: cannot read program headers", gpath);

    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t a = round_down(ph[i].p_vaddr, lxl_page), b = round_up(ph[i].p_vaddr + ph[i].p_memsz, lxl_page);
        if (a < lo) lo = a;
        if (b > hi) hi = b;
    }
    if (hi <= lo) lxl_die("%s: nothing to load", gpath);
    uint8_t *span = code_reserve(NULL, hi - lo, fd);
    if (!span) lxl_die("%s: no address space (%s)", gpath, strerror(errno));
    uint64_t base = (uint64_t)span - lo;
    code_note_object(gpath, base + lo, base + hi);

    uint64_t prev_end = 0;
    im->interp[0] = 0;
    im->phdr = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr *p = &ph[i];
        if (p->p_type == PT_INTERP) {
            size_t n = p->p_filesz < sizeof im->interp ? p->p_filesz : sizeof im->interp - 1;
            if (pread(fd, im->interp, n, (off_t)p->p_offset) != (ssize_t)n) lxl_die("%s: bad interpreter", gpath);
            im->interp[n] = 0;
        }
        if (p->p_type == PT_PHDR) im->phdr = base + p->p_vaddr;
        if (p->p_type != PT_LOAD) continue;
        uint64_t s = round_down(base + p->p_vaddr, lxl_page), en = round_up(base + p->p_vaddr + p->p_memsz, lxl_page);
        if (s < prev_end)
            lxl_die("%s: two segments share one %zu-byte page (the file was linked for smaller pages)", gpath, lxl_page);
        int prot = (p->p_flags & PF_R ? PROT_READ : 0) | (p->p_flags & PF_W ? PROT_WRITE : 0) | (p->p_flags & PF_X ? PROT_EXEC : 0);
        uint64_t lead = base + p->p_vaddr - s;   /* segment start within its first page */
        if (p->p_flags & PF_X) {
            if (p->p_offset < lead) lxl_die("%s: code segment not page-aligned in the file", gpath);
            if (code_map_file((uint8_t *)s, en - s, fd, p->p_offset - lead, p->p_filesz + lead, gpath, prot) != 0)
                lxl_die("%s: cannot load its code: %s", gpath, strerror(errno));
        } else {
            if (mmap((void *)s, en - s, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
                lxl_die("%s: mmap: %s", gpath, strerror(errno));
            if (!code_in_arena((void *)s, en - s)) mem_track_rw(s, en, (prot & PROT_WRITE) != 0);
            else mem_track_arena(s, en, (prot & PROT_WRITE) != 0);   /* (fork saves it) */
            if (lxl_read_all(fd, (uint8_t *)(base + p->p_vaddr), p->p_filesz, (off_t)p->p_offset) < 0)
                lxl_die("%s: read: %s", gpath, strerror(errno));
            if (mprotect((void *)s, en - s, prot) != 0)
                lxl_die("%s: cannot set protection %d: %s", gpath, prot, strerror(errno));
        }
        if (!im->phdr && eh.e_phoff >= p->p_offset && eh.e_phoff < p->p_offset + p->p_filesz)
            im->phdr = base + p->p_vaddr + (eh.e_phoff - p->p_offset);
        prev_end = en;
    }
    im->base = base;
    im->lo = base + lo;
    im->hi = base + hi;
    im->entry = base + eh.e_entry;
    im->phnum = eh.e_phnum;
    close(fd);
    if (lxl_trace) lxl_log("loaded %s at %#llx (entry %#llx)", gpath, (unsigned long long)base, (unsigned long long)im->entry);
}

/* ---- the start stack: argc, argv, envp, auxv, as the kernel lays it out ---- */
static uint64_t start_stack(int argc, char **argv, int envc, char **envp, struct image *m, struct image *in, const char *execfn) {
    size_t sz = 8u << 20;
    uint8_t *stk = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stk == MAP_FAILED) lxl_die("no memory for the stack");
    mem_track_rw((uint64_t)(uintptr_t)stk, (uint64_t)(uintptr_t)stk + sz, 1);
    /* strings as Linux lays them out: from the top an 8-byte end mark, the program's path, then the environment
     * and argv strings in ascending order (argv[0] lowest, each right after the one before). Programs rely on
     * that: libuv's process title (node) takes argv[0] .. the end of the last argument as one area and zeroes
     * it; with argv[0] on top (lxl until 2026-12-25) that size wrapped around and npm crashed at the start */
    uint8_t *p = stk + sz - 8;
    size_t fl = strlen(execfn) + 1, total = 0;
    p -= fl;
    memcpy(p, execfn, fl);
    uint64_t fn = (uint64_t)p;
    for (int i = 0; i < argc; i++) total += strlen(argv[i]) + 1;
    for (int i = 0; i < envc; i++) total += strlen(envp[i]) + 1;
    p -= total;
    uint64_t *av = calloc((size_t)argc + 1, 8), *ev = calloc((size_t)envc + 1, 8);
    uint8_t *q = p;
    for (int i = 0; i < argc; i++) { size_t l = strlen(argv[i]) + 1; memcpy(q, argv[i], l); av[i] = (uint64_t)q; q += l; }
    for (int i = 0; i < envc; i++) { size_t l = strlen(envp[i]) + 1; memcpy(q, envp[i], l); ev[i] = (uint64_t)q; q += l; }
    p -= sizeof "aarch64";
    memcpy(p, "aarch64", sizeof "aarch64");
    uint64_t plat = (uint64_t)p;
    p -= 16;
    uint64_t rnd = (uint64_t)p;
#ifdef __APPLE__
    arc4random_buf(p, 16);
#else
    if (getentropy(p, 16) != 0) memset(p, 0x5a, 16);
#endif
    p = (uint8_t *)round_down((uint64_t)p, 16);

    uint64_t aux[] = {
        LAT_PHDR, m->phdr, LAT_PHENT, sizeof(Elf64_Phdr), LAT_PHNUM, m->phnum, LAT_PAGESZ, lxl_page,
        LAT_BASE, in ? in->base : 0, LAT_FLAGS, 0, LAT_ENTRY, m->entry,
        LAT_UID, (uint64_t)getuid(), LAT_EUID, (uint64_t)geteuid(), LAT_GID, (uint64_t)getgid(), LAT_EGID, (uint64_t)getegid(),
        LAT_PLATFORM, plat, LAT_HWCAP, HWCAP_SAFE, LAT_HWCAP2, 0, LAT_CLKTCK, 100, LAT_SECURE, 0,
        LAT_RANDOM, rnd, LAT_EXECFN, fn, LAT_NULL, 0,
    };
    size_t naux = sizeof aux / sizeof aux[0];
    size_t words = 1 + (size_t)argc + 1 + (size_t)envc + 1 + naux;
    uint64_t *sp = (uint64_t *)round_down((uint64_t)(p - words * 8), 16);
    uint64_t *w = sp;
    *w++ = (uint64_t)argc;
    for (int i = 0; i < argc; i++) *w++ = av[i];
    *w++ = 0;
    for (int i = 0; i < envc; i++) *w++ = ev[i];
    *w++ = 0;
    memcpy(w, aux, sizeof aux);
    free(av);
    free(ev);
    return (uint64_t)sp;
}

static int find_program(const char *name, char *out, size_t n) {
    if (strchr(name, '/')) { snprintf(out, n, "%s", name); return 0; }
    const char *dirs[] = { "/usr/local/bin", "/usr/bin", "/bin", "/usr/sbin", "/sbin" };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char g[4096], h[8192];
        snprintf(g, sizeof g, "%s/%s", dirs[i], name);
        struct stat st;   /* (not access(X_OK): iOS says no for any file in the app's data, and lxl only reads it) */
        if (path_host(L_AT_FDCWD, g, h, sizeof h, 1) == 0 && stat(h, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111)) {
            snprintf(out, n, "%s", g);
            return 0;
        }
    }
    return -1;
}

/* ---- running a program ---- */
struct start { char prog[4096]; char **argv; int argc; char *env[256]; int envc; };

/* load prog (as the program sees its path) and its dynamic linker into this thread's process and start it;
 * the first process and every execve */
_Noreturn void lxl_exec_image(const char *prog, int argc, char **argv, int envc, char **envp) {
    struct image m, in;
    code_loading(prog);
    load(prog, &m);
    struct image *interp = NULL;
    if (m.interp[0]) { load(m.interp, &in); interp = &in; }
    uint64_t sp = start_stack(argc, argv, envc, envp, &m, interp, prog);
    if (lxl_trace) {
        long a, b, c, d;
        code_stats(&a, &b, &c, &d);
        lxl_log("starting %s: patched %ld system calls, %ld thread-pointer and %ld x18 instructions (%ld x18 left)", prog, a, b, c, d);
    }
    lxl_set_guest_tp(0);
    lxl_set_guest_x18(0);
    sys_guest_enter();
    lxl_enter(interp ? interp->entry : m.entry, sp);
}

static void *runner(void *arg) {
    struct start *st = arg;
    lxl_thread_altstack(1);
    sys_program_thread_start((uint64_t)(uintptr_t)__builtin_frame_address(0) - 4096);
    lxl_exec_image(st->prog, st->argc, st->argv, st->envc, st->env);
}

int lxl_run(const struct lxl_run_opts *o) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    static int inited;
    pthread_mutex_lock(&one);
    if (!inited) {
        lxl_page = (size_t)getpagesize();
        crash_handlers();
        signal(SIGPIPE, SIG_IGN);   /* a program writing to a closed pipe gets EPIPE, the app is not killed */
        if (code_init() != 0) { pthread_mutex_unlock(&one); return -1; }
        inited = 1;
    }
    lxl_trace = o->trace || getenv("LXL_TRACE") != NULL;
    lxl_root[0] = 0;
    if (o->root) {
        if (!realpath(o->root, lxl_root)) { lxl_log("root %s: %s", o->root, strerror(errno)); pthread_mutex_unlock(&one); return -1; }
        if (!strcmp(lxl_root, "/")) lxl_root[0] = 0;
    }
    static int planned;   /* (tests: LXL_PLAN=file prepares it before the first program, LXL_DETACH=1 then lets go) */
    if (!planned++ && code_txm()) {
        if (getenv("LXL_PLAN")) code_plan_prepare(getenv("LXL_PLAN"), NULL, 0);
        if (getenv("LXL_DETACH")) code_detach();
    }
    if (o->cwd) snprintf(lxl_cwd, sizeof lxl_cwd, "%s", o->cwd);
    else if (lxl_root[0]) strcpy(lxl_cwd, "/");
    else if (!getcwd(lxl_cwd, sizeof lxl_cwd)) strcpy(lxl_cwd, "/");
    struct start *st = calloc(1, sizeof *st);
    char host[8192];
    if (!st || !o->argv || !o->argv[0]) { free(st); pthread_mutex_unlock(&one); return -1; }
    if (find_program(o->argv[0], st->prog, sizeof st->prog) != 0 ||
        path_host(L_AT_FDCWD, st->prog, host, sizeof host, 1) != 0) {
        lxl_log("%s: not found", o->argv[0]);
        free(st);
        pthread_mutex_unlock(&one);
        return -1;
    }
    path_guest_of_host(host, lxl_exe, sizeof lxl_exe);
    st->argv = o->argv;
    while (st->argv[st->argc]) st->argc++;
    static char termv[256];
    const char *term = getenv("TERM");
    snprintf(termv, sizeof termv, "TERM=%s", term ? term : "xterm-256color");
    st->env[st->envc++] = "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
    st->env[st->envc++] = "HOME=/root";
    st->env[st->envc++] = "LANG=C.UTF-8";
    st->env[st->envc++] = termv;
    for (int i = 0; o->env && o->env[i] && st->envc < 250; i++) st->env[st->envc++] = o->env[i];
    st->env[st->envc] = NULL;

    sys_begin_program();
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 16u << 20);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int e = pthread_create(&th, &a, runner, st);
    pthread_attr_destroy(&a);
    if (e) { lxl_log("cannot start a thread: %s", strerror(e)); free(st); pthread_mutex_unlock(&one); return -1; }
    int code;
    if (sys_wait_program(o->timeout_s, &code) == 0) free(st);   /* (on a timeout the runner may still read it) */
    else lxl_log("timed out after %d s", o->timeout_s);
    if (getenv("LXL_STATS")) {
        long a1, b1, c1, d1;
        code_stats(&a1, &b1, &c1, &d1);
        lxl_log("exit %d: patched %ld system calls, %ld thread-pointer and %ld x18 instructions (%ld x18 left)",
                code, a1, b1, c1, d1);
        long js, jz, jr, jc;
        uint64_t jb;
        jit_stats(&js, &jz, &jr, &jc, &jb);
        if (jr) lxl_log("JIT memory: %ld regions, %llu MB; %ld stores and %ld dc zva done through the alias; %ld commits "
                        "into existing regions; %ld store places patched", jr, (unsigned long long)(jb >> 20), js, jz, jc,
                        code_store_sites());
        long fitted, missed;
        code_fit_stats(&fitted, &missed);
        if (fitted || missed) lxl_log("loads into another file's prepared code memory: %ld; loads that found none: %ld", fitted, missed);
        long kept, taken, spared;
        jit_keep_stats(&kept, &taken, &spared);
        if (kept || taken || spared)
            lxl_log("JIT reservations kept for the next program: %ld; reused: %ld; small regions reused: %ld", kept, taken, spared);
        if (js) jit_top_sites();
        if (code_txm()) {
            struct code_txm_stats t;
            code_txm_stats(&t);
            lxl_log("waited %.2f s for the debugger to prepare code memory (%ld libraries reused; %ld new regions, "
                    "%llu MB at %#llx-%#llx; stubs %llu of %llu KB; %ld brk made udf)", code_txm_seconds(), t.reused, t.regions,
                    (unsigned long long)(t.bytes >> 20), (unsigned long long)t.lo, (unsigned long long)t.hi,
                    (unsigned long long)(t.pool_used >> 10), (unsigned long long)(t.pool_size >> 10), t.brks);
        }
    }
    sys_release_program();
    if (code_txm()) code_plan_save(1);
    pthread_mutex_unlock(&one);
    return code;
}

/* ---- sessions (the app): see lxl.h ---- */
static int session_on;
static struct { long pid; void *mem; } spawned[512];   /* what each start keeps until lxl_wait reaps it */
static pthread_mutex_t spawn_lk = PTHREAD_MUTEX_INITIALIZER;

int lxl_session_open(const char *root) {
    if (getenv("LXL_LOG_EXEC")) lxl_log_exec = 1;
    if (session_on) return 0;
    lxl_page = (size_t)getpagesize();
    crash_handlers();
    signal(SIGPIPE, SIG_IGN);
    if (code_init() != 0) return -1;
    lxl_trace = getenv("LXL_TRACE") != NULL;
    lxl_root[0] = 0;
    if (root) {
        if (!realpath(root, lxl_root)) { lxl_root[0] = 0; lxl_log("root %s: %s", root, strerror(errno)); return -1; }
        if (!strcmp(lxl_root, "/")) lxl_root[0] = 0;
    }
    strcpy(lxl_cwd, "/");
    session_on = 1;
    return 0;
}

struct spawn_start { char prog[4096]; char **argv, **env; int argc, envc; long pid; };
static void *spawn_runner(void *arg) {
    struct spawn_start *st = arg;
    lxl_thread_altstack(1);
    if (sys_spawn_thread_start(st->pid, (uint64_t)(uintptr_t)__builtin_frame_address(0) - 4096) != 0) return NULL;
    lxl_exec_image(st->prog, st->argc, st->argv, st->envc, st->env);
}

static char **copy_vec(char **v, int *n) {   /* (one block) */
    size_t bytes = 0;
    int k = 0;
    while (v && v[k]) bytes += strlen(v[k++]) + 1;
    char **o = malloc((size_t)(k + 1) * sizeof *o + bytes);
    if (!o) return NULL;
    char *d = (char *)(o + k + 1);
    for (int i = 0; i < k; i++) { o[i] = strcpy(d, v[i]); d += strlen(v[i]) + 1; }
    o[k] = NULL;
    *n = k;
    return o;
}

long lxl_spawn(const struct lxl_spawn *s) {
    if (!session_on || !s->argv || !s->argv[0]) return -1;
    struct spawn_start *st = calloc(1, sizeof *st);
    if (!st) return -1;
    const char *cwd = s->cwd && *s->cwd ? s->cwd : "/";
    const char *a0 = s->argv[0];
    char g[4096], host[8192];
    if (a0[0] != '/' && strchr(a0, '/')) { snprintf(g, sizeof g, "%s/%s", cwd, a0); a0 = g; }
    if (find_program(a0, st->prog, sizeof st->prog) != 0 || path_host(L_AT_FDCWD, st->prog, host, sizeof host, 1) != 0 ||
        access(host, F_OK) != 0) {
        lxl_log("%s: not found", s->argv[0]);
        free(st);
        return -1;
    }
    static char *defaults[] = { "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root", "LANG=C.UTF-8",
                                "TERM=xterm-256color", NULL };
    st->argv = copy_vec(s->argv, &st->argc);
    st->env = copy_vec(s->env ? s->env : defaults, &st->envc);
    if (!st->argv || !st->env) { free(st->argv); free(st->env); free(st); return -1; }
    int fd[3] = { s->fd[0], s->fd[1], s->fd[2] };
    if (s->tty) fd[0] = fd[1] = fd[2] = lxl_tty_fd(s->tty);
    st->pid = sys_spawn_proc(fd, cwd, st->prog, s->tty);
    if (st->pid < 0) { free(st->argv); free(st->env); free(st); return -1; }
    if (s->tty) lxl_tty_set_session(s->tty, st->pid);
    pthread_mutex_lock(&spawn_lk);
    for (int i = 0; i < 512; i++) if (!spawned[i].mem) { spawned[i].pid = st->pid; spawned[i].mem = st; break; }
    pthread_mutex_unlock(&spawn_lk);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 16u << 20);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    long pid = st->pid;
    int e = pthread_create(&th, &a, spawn_runner, st);
    pthread_attr_destroy(&a);
    if (e) { lxl_log("cannot start a thread: %s", strerror(e)); lxl_signal(pid, 9); return -1; }
    return pid;
}

int lxl_wait(long pid, int timeout_ms, int *code) {
    int r = sys_spawn_wait(pid, timeout_ms, code);
    if (r == 0) {   /* (its start vectors: no longer read once it ended) */
        pthread_mutex_lock(&spawn_lk);
        for (int i = 0; i < 512; i++)
            if (spawned[i].mem && spawned[i].pid == pid) {
                struct spawn_start *st = spawned[i].mem;
                free(st->argv);
                free(st->env);
                free(st);
                spawned[i].mem = NULL;
            }
        pthread_mutex_unlock(&spawn_lk);
    }
    return r;
}

void lxl_signal(long pid, int sig) { sys_signal_group(pid, sig, 1); }
void lxl_dump(void) { sys_dump_threads(); }
int lxl_plan_prepare(const char *path, char *msg, size_t msgsz) { return code_plan_prepare(path, msg, msgsz); }
void lxl_detach(void) { code_detach(); }
long lxl_missing(void) { return code_missing(); }
void lxl_plan_save(void) { code_plan_save(1); }

#ifndef LXL_NO_MAIN
int main(int argc, char **argv) {
    struct lxl_run_opts o = { 0 };
    char *env[256];
    int envc = 0, i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) o.root = argv[++i];
        else if (!strcmp(argv[i], "--cwd") && i + 1 < argc) o.cwd = argv[++i];
        else if (!strcmp(argv[i], "--env") && i + 1 < argc) { if (envc < 250) env[envc++] = argv[++i]; else i++; }
        else if (!strcmp(argv[i], "--trace")) o.trace = 1;
        else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) o.timeout_s = atoi(argv[++i]);   /* then: what each thread waits in */
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else break;
    }
    if (i >= argc) {
        fprintf(stderr, "usage: lxl [--root DIR] [--cwd DIR] [--env K=V]... [--trace] [--timeout S] [--] PROGRAM [ARGS...]\n"
                        "  LXL_STATS=1: patch counts at exit; LXL_FAKE_TXM=1: code memory as on iOS 26 (test)\n");
        return 2;
    }
    env[envc] = NULL;
    o.env = env;
    o.argv = argv + i;
    if (getenv("LXL_FAKE_TXM")) code_set_txm(1);
    if (getenv("LXL_TEST_BLOCK_SIGNALS")) {   /* test: start as from an iOS app's GCD worker thread, which blocks most signals */
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_BLOCK, &all, NULL);
    }
    int code = lxl_run(&o);
    if (getenv("LXL_REPEAT")) {   /* test: run it again in the same process (memory given back in between) */
        for (int k = atoi(getenv("LXL_REPEAT")); k > 0 && code >= 0; k--) code = lxl_run(&o);
    }
    return code < 0 ? 127 : code;
}
#endif
