/* Linux system calls, done with the host's own functions. Flags, structures and error numbers are converted
 * by name, so the same code is right on macOS/iOS and (as a near no-op) on Linux. */
#include "lxl.h"
#include "linux_abi.h"
#include "elf64.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/mount.h>
#ifdef __APPLE__
#include <stdlib.h>   /* arc4random_buf: the iOS SDK has no sys/random.h */
#else
#include <sys/random.h>
#endif
#include <sys/sysctl.h>
#define ST_ATIM st_atimespec
#define ST_MTIM st_mtimespec
#define ST_CTIM st_ctimespec
#else
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#define ST_ATIM st_atim
#define ST_MTIM st_mtim
#define ST_CTIM st_ctim
#endif



/* ---- processes ----
 * Every Linux process of a session runs in this one host process. A process has its own file table (Linux fd ->
 * host fd), working directory and memory space (mm). fork and vfork are both done the vfork way: the child runs
 * on the parent's memory until it calls execve or ends, and the parent waits meanwhile (nothing can copy an
 * address space here; posix_spawn, which rustc, gcc and collect2 use, is a vfork anyway). execve loads the new
 * program into a new memory space. A memory space is given back once no process uses it and no thread runs in it.
 * Threads remember their process and its generation: when the process ends or calls execve, the generation moves
 * on and its other threads stop at their next system call (lxl_syscall runs on host stacks, so parked ones never
 * touch program memory again). */
#define NFD 1024
#define NPROC 256
struct mm { int id, refs, released; long in_guest; uint8_t *brk_lo, *brk_cur, *brk_hi; struct mm *next; };
struct gthr;
struct proc {
    int used, pid, ppid, ended, status, vfork_done;   /* status: as wait4 reports it */
    long gen, live;                                   /* live: its threads not yet stopped */
    struct mm *mm;
    struct gthr *threads;                             /* its threads (see "holding threads") */
    int freeze;                                       /* a thread forks: the others are held */
    int forking, vm_children;                         /* a fork's child runs on its memory; vfork children running */
    int fd[NFD];                                      /* host fd, -1: none */
    uint8_t cloexec[NFD];
    char cwd[4096], exe[4096];
    unsigned uid[3], gid[3];                          /* real, effective, saved: what the program is told (root at first) */
    int pgid, sid, app;                               /* process group, session; app: started by lxl_spawn (kept until lxl_wait) */
    void *ctty;                                       /* its terminal (tty.c), or NULL */
    struct lsigact { uint64_t handler, flags, restorer, mask; } act[65];   /* signal actions (Linux layout) */
    uint64_t pending;                                 /* signals for any of its threads */
    double alarm_at, alarm_every;                     /* setitimer(ITIMER_REAL): when SIGALRM is due (ms), 0: off */
};
static struct proc *procs[NPROC];
static struct proc *init_proc;                        /* the session's first process (lxl_run waits for it) */
static struct mm *mms;
static int next_mm_id;
static long next_pid = 1000;                          /* process and thread ids */
static long in_guest;                                 /* threads running program code now, all processes */
static pthread_mutex_t plock = PTHREAD_MUTEX_INITIALIZER;   /* processes, memory spaces, file tables */
static pthread_cond_t pcond = PTHREAD_COND_INITIALIZER;     /* any process ended, exec'd or was reaped */

static __thread struct proc *me;          /* NULL: not a program thread */
static __thread long my_gen;
static __thread long my_tid;
static __thread int *my_clear_tid;        /* CLONE_CHILD_CLEARTID / set_tid_address */
static __thread uint64_t my_host_sp;      /* top of this thread's host stack (system calls run there) */
static __thread struct mm *my_in_mm;      /* the memory space this thread runs program code in, if it does */
static __thread struct mm *my_loading;    /* execve: the new memory space, held until the program runs in it */

/* ---- holding threads: while a child forked from a program with several threads runs on its memory, the
 * program's other threads must not run (glibc's fork resets the parent's malloc and fork locks and its list of
 * thread stacks in the child, and the parent's memory is put back afterwards). Each thread is either in program
 * code (T_GUEST), in a system call (T_SYS) or held by a forking thread (T_HELD: a signal parks it, on its signal
 * stack). Threads in a system call park when it returns. ---- */
enum { T_GUEST, T_SYS, T_HELD };
struct gthr { pthread_t th; struct proc *p; int state, parked; long nr, tid; uint64_t a[6], pc, lr; int *ctid; struct gthr *next;
              uint64_t blocked, pending, ss_sp, ss_size; int ss_flags; };   /* signal mask, signals for this thread, sigaltstack */
static __thread struct gthr my_thr;
#define HOLD_SIG SIGUSR2
#define KICK_SIG SIGUSR1   /* a signal for the program: makes the host call this thread waits in return (EINTR) */
static int sig_deliverable(void);
static void post(struct proc *p, struct gthr *t, int sig);
static struct proc *proc_by_pid(long pid);
static void end_posted(void);
static void deliver(struct regs *r);
static long now_ms(void);
static __thread uint64_t my_suspend_mask;   /* rt_sigsuspend: the mask to put back after the handler */
static __thread int my_suspended;

static void nap(void) { struct timespec ts = { 0, 200000 }; nanosleep(&ts, NULL); }

static void held_here(int sig, siginfo_t *si, void *ctx) {   /* HOLD_SIG: the thread was in program code */
    (void)sig;
    (void)si;
    int e = errno;
    ucontext_t *uc = ctx;   /* where it was (for dump_threads) */
#ifdef __APPLE__
    my_thr.pc = uc->uc_mcontext->__ss.__pc;
    my_thr.lr = uc->uc_mcontext->__ss.__lr;
#else
    my_thr.pc = uc->uc_mcontext.pc;
    my_thr.lr = uc->uc_mcontext.regs[30];
#endif
    __atomic_store_n(&my_thr.parked, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&my_thr.state, __ATOMIC_SEQ_CST) == T_HELD) nap();
    __atomic_store_n(&my_thr.parked, 0, __ATOMIC_SEQ_CST);
    errno = e;
}

static void thr_add(int state) {   /* (plock held) this thread now runs a thread of me */
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    void hold_init(void);
    pthread_once(&once, hold_init);
    my_thr.th = pthread_self();
    my_thr.p = me;
    my_thr.tid = my_tid;
    my_thr.state = state;
    my_thr.parked = 0;
    my_thr.pending = 0;
    my_thr.next = me->threads;
    me->threads = &my_thr;
}

void hold_init(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = held_here;
    sa.sa_flags = SA_ONSTACK | SA_RESTART | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(HOLD_SIG, &sa, NULL);
    void kicked(int);
    struct sigaction k;
    memset(&k, 0, sizeof k);
    k.sa_handler = kicked;
    k.sa_flags = SA_ONSTACK;   /* (no SA_RESTART: the call returns EINTR) */
    sigemptyset(&k.sa_mask);
    sigaction(KICK_SIG, &k, NULL);
}
void kicked(int sig) { (void)sig; }

static void thr_remove(void) {   /* (plock held) */
    struct proc *p = my_thr.p;
    if (!p) return;
    for (struct gthr **q = &p->threads; *q; q = &(*q)->next)
        if (*q == &my_thr) { *q = my_thr.next; break; }
    my_thr.p = NULL;
}

static void sys_in(long nr, const uint64_t *a) {   /* program code -> system call */
    if (!my_thr.p) return;
    my_thr.nr = nr;
    memcpy(my_thr.a, a, sizeof my_thr.a);
    my_thr.ctid = my_clear_tid;
    int z = T_GUEST;
    while (!__atomic_compare_exchange_n(&my_thr.state, &z, T_SYS, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) { z = T_GUEST; nap(); }
}

static void sys_out(void) {   /* system call -> program code; waits while a fork holds this program */
    struct proc *p = my_thr.p;
    if (!p) return;
    for (;;) {
        __atomic_store_n(&my_thr.state, T_GUEST, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&p->freeze, __ATOMIC_SEQ_CST)) return;
        int z = T_GUEST;
        if (!__atomic_compare_exchange_n(&my_thr.state, &z, T_SYS, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            while (__atomic_load_n(&my_thr.state, __ATOMIC_SEQ_CST) == T_HELD) nap();   /* (the signal parks it) */
            return;
        }
        __atomic_store_n(&my_thr.parked, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&p->freeze, __ATOMIC_SEQ_CST)) nap();
        __atomic_store_n(&my_thr.parked, 0, __ATOMIC_SEQ_CST);
    }
}

/* system calls that may wait long and what they write into program memory meanwhile (lo/hi pairs) */
static int waits_writing(const struct gthr *t, uint64_t *out, int max) {
    long nr = t->nr;
    const uint64_t *a = t->a;
    int k = 0;
#define OUT(p, len) do { if ((p) != 0 && (len) != 0 && k < max) { out[2 * k] = (uint64_t)(p); out[2 * k + 1] = (uint64_t)(p) + (uint64_t)(len); k++; } } while (0)
    switch (nr) {
    case L_read: case L_pread64: case L_recvfrom: OUT(a[1], a[2]); if (nr == L_recvfrom) { OUT(a[4], 128); OUT(a[5], 4); } return k;
    case L_readv: {
        const uint64_t *iov = (const uint64_t *)(uintptr_t)a[1];
        for (uint64_t i = 0; iov && i < a[2] && i < 64; i++) OUT(iov[2 * i], iov[2 * i + 1]);
        return k;
    }
    case L_recvmsg: {   /* struct msghdr: name, namelen, iov, iovlen, control, controllen, flags (56 bytes) */
        const uint64_t *m = (const uint64_t *)(uintptr_t)a[1];
        if (!m) return k;
        OUT(a[1], 56);
        OUT(m[0], 128);
        OUT(m[4], m[5] < 4096 ? m[5] : 4096);
        const uint64_t *iov = (const uint64_t *)(uintptr_t)m[2];
        for (uint64_t i = 0; iov && i < m[3] && i < 64; i++) OUT(iov[2 * i], iov[2 * i + 1]);
        return k;
    }
    /* epoll_pwait/epoll_pwait2: an async runtime's idle threads (tokio: rustup, cargo) wait here all the time;
       not listed, every fork waited 2 s for them and then went on with them running */
    case 22: case 441: OUT(a[1], (uint64_t)(a[2] > 0 && a[2] < 65536 ? a[2] : 0) * 16); return k;
    case 137: OUT(a[1], 128); return k;   /* rt_sigtimedwait: the siginfo */
    case 133: return k;                   /* rt_sigsuspend */
    case L_wait4: OUT(a[1], 4); OUT(a[3], 144); return k;
    case L_waitid: OUT(a[2], 128); OUT(a[4], 144); return k;
    case L_ppoll: OUT(a[0], a[1] * 8); return k;
    case L_pselect6: OUT(a[1], 128); OUT(a[2], 128); OUT(a[3], 128); return k;
    case L_nanosleep: OUT(a[1], 16); return k;
    case L_clock_nanosleep: OUT(a[3], 16); return k;
    case L_exit: OUT((uint64_t)(uintptr_t)t->ctid, 4); return k;   /* (CLONE_CHILD_CLEARTID: the thread id cleared) */
    case L_accept: case L_accept4: OUT(a[1], 128); OUT(a[2], 4); return k;
    case L_write: case L_writev: case L_pwrite64: case L_sendto: case L_futex: case L_flock: case L_connect: case L_sendmsg:
    case L_sched_yield: case L_exit_group: return k;
    default: return -1;   /* not one that waits: the forking thread waits for it to end */
    }
#undef OUT
}

#define NKEEP 256
/* hold p's other threads; *nkeep: what calls still running may write meanwhile (not to be put back) */
static void hold_others(struct proc *p, uint64_t *keep, int *nkeep) {
    __atomic_store_n(&p->freeze, 1, __ATOMIC_SEQ_CST);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int ready = 1;
        *nkeep = 0;
        pthread_mutex_lock(&plock);
        for (struct gthr *t = p->threads; t; t = t->next) {
            if (t == &my_thr) continue;
            int z = T_GUEST;
            if (__atomic_compare_exchange_n(&t->state, &z, T_HELD, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                pthread_kill(t->th, HOLD_SIG);
            if (__atomic_load_n(&t->parked, __ATOMIC_SEQ_CST)) continue;
            int st = __atomic_load_n(&t->state, __ATOMIC_SEQ_CST);
            int n = st == T_SYS ? waits_writing(t, keep + 2 * *nkeep, NKEEP - *nkeep) : -1;
            if (n < 0) ready = 0;
            else *nkeep += n;
        }
        pthread_mutex_unlock(&plock);
        if (ready) return;
        struct timespec t1;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if (t1.tv_sec - t0.tv_sec > 2) { lxl_log("fork: other threads did not stop within 2 s; going on"); return; }
        nap();
    }
}

static void release_others(struct proc *p) {
    pthread_mutex_lock(&plock);
    __atomic_store_n(&p->freeze, 0, __ATOMIC_SEQ_CST);
    for (struct gthr *t = p->threads; t; t = t->next) {
        int z = T_HELD;
        __atomic_compare_exchange_n(&t->state, &z, T_GUEST, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    pthread_mutex_unlock(&plock);
}

uint64_t lxl_host_stack(void) { return my_host_sp; }
int sys_is_program_thread(void) { return me != NULL; }
int sys_mm_id(void) { struct proc *p = me; struct mm *m = p ? p->mm : NULL; return m ? m->id : 0; }
char *sys_cwd(void) { return me ? me->cwd : lxl_cwd; }
static long tid_of_me(void) { return my_tid; }

static void forget_fd(int fd);
static int host_dup(int h);
static void mm_check(struct mm *m);

static void guest_enter(void) {
    if (my_in_mm || !me || !me->mm) return;
    my_in_mm = me->mm;
    __atomic_add_fetch(&my_in_mm->in_guest, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&in_guest, 1, __ATOMIC_SEQ_CST);
}
static void guest_leave(void) {
    struct mm *m = my_in_mm;
    if (!m) return;
    my_in_mm = NULL;
    __atomic_sub_fetch(&m->in_guest, 1, __ATOMIC_SEQ_CST);
    __atomic_sub_fetch(&in_guest, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&m->refs, __ATOMIC_SEQ_CST) == 0) mm_check(m);
}
static void mm_put(struct mm *m, const char *why);
static _Noreturn void quit_thread(void);
static int stopped(void);
void sys_guest_enter(void) {   /* (a program starts: after execve too) */
    sys_out();
    guest_enter();
    struct mm *m = my_loading;   /* (killed while loading: its memory goes back now, before any of it runs) */
    my_loading = NULL;
    if (m) mm_put(m, "loaded");
    if (stopped()) quit_thread();
}

static struct mm *mm_new(void) {   /* plock held */
    struct mm *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->id = ++next_mm_id;
    m->refs = 1;
    m->next = mms;
    mms = m;
    return m;
}
/* give a memory space back once no process uses it and no thread runs in it */
static void mm_check(struct mm *m) {
    if (!m) return;
    pthread_mutex_lock(&plock);
    int go = !m->released && m->refs == 0 && __atomic_load_n(&m->in_guest, __ATOMIC_SEQ_CST) == 0;
    for (int i = 0; go && i < NPROC; i++)   /* (never while a process still uses it: that would be a bug here) */
        if (procs[i] && procs[i]->used && !procs[i]->ended && procs[i]->mm == m) {
            lxl_log("BUG: memory space %d has no references but process %d uses it: kept", m->id, procs[i]->pid);
            m->refs++;
            go = 0;
        }
    if (go) m->released = 1;
    pthread_mutex_unlock(&plock);
    if (!go) return;
    code_release_mm(m->id);
    jit_release_mm(m->id);
    uint64_t b = mem_release(m->id);
    if (lxl_trace) lxl_log("memory space %d given back (%llu MB)", m->id, (unsigned long long)(b >> 20));
}
static void mm_put(struct mm *m, const char *why) {
    if (!m) return;
    pthread_mutex_lock(&plock);
    m->refs--;
    if (lxl_trace) lxl_log("memory space %d: %d users (%s, process %d)", m->id, m->refs, why, me ? me->pid : 0);
    pthread_mutex_unlock(&plock);
    mm_check(m);
}

/* a new process (plock held): a copy of parent's file table, cwd and exe, sharing its memory space */
static struct proc *proc_new(struct proc *parent, struct mm *mm) {
    struct proc *p = NULL;
    for (int i = 0; i < NPROC; i++) {
        if (!procs[i]) { procs[i] = calloc(1, sizeof *procs[i]); if (!procs[i]) return NULL; procs[i]->gen = 1; }
        if (!procs[i]->used && procs[i]->live == 0) { p = procs[i]; break; }
    }
    if (!p) return NULL;
    long gen = p->gen + 1;   /* (a stopped thread of the slot's last process must never match) */
    memset(p, 0, offsetof(struct proc, fd));
    p->used = 1;
    p->gen = gen;
    p->pid = (int)__atomic_add_fetch(&next_pid, 1, __ATOMIC_SEQ_CST);
    p->ppid = parent ? parent->pid : 0;
    p->mm = mm;
    if (mm) mm->refs++;
    if (mm && lxl_trace) lxl_log("memory space %d: %d users (new process of %d)", mm->id, mm->refs, parent ? parent->pid : 0);
    for (int g = 0; g < NFD; g++) {
        p->fd[g] = -1;
        p->cloexec[g] = 0;
        if (parent && parent->fd[g] >= 0) {
            p->fd[g] = host_dup(parent->fd[g]);
            p->cloexec[g] = parent->cloexec[g];
        }
    }
    snprintf(p->cwd, sizeof p->cwd, "%s", parent ? parent->cwd : lxl_cwd);
    snprintf(p->exe, sizeof p->exe, "%s", parent ? parent->exe : lxl_exe);
    for (int i = 0; i < 3; i++) { p->uid[i] = parent ? parent->uid[i] : 0; p->gid[i] = parent ? parent->gid[i] : 0; }
    p->pgid = parent ? parent->pgid : p->pid;
    p->sid = parent ? parent->sid : p->pid;
    p->app = 0;
    p->ctty = parent ? parent->ctty : NULL;
    p->pending = 0;
    for (int i = 0; i < 65; i++) p->act[i] = parent ? parent->act[i] : (struct lsigact){ 0, 0, 0, 0 };
    return p;
}

static void futex_wake_proc(struct proc *p);

/* the process ends (status as wait4 reports it): files closed, memory given back once its threads stopped */
static void proc_end(struct proc *p, int status) {
    static int hs[NFD];   /* (under plock) */
    int nh = 0;
    struct mm *m = NULL;
    pthread_mutex_lock(&plock);
    if (p->used && !p->ended) {
        p->ended = 1;
        __atomic_add_fetch(&p->gen, 1, __ATOMIC_SEQ_CST);   /* (seq_cst: against guest_enter, then stopped(), of its threads) */
        p->status = status;
        p->vfork_done = 1;
        for (int g = 0; g < NFD; g++) if (p->fd[g] >= 0) { hs[nh++] = p->fd[g]; p->fd[g] = -1; }
        m = p->mm;
        p->mm = NULL;
        for (int i = 0; i < NPROC; i++) {   /* its children: nobody waits for them any more */
            struct proc *c = procs[i];
            if (c && c->used && c->ppid == p->pid) { c->ppid = 0; if (c->ended) c->used = 0; }
        }
        if (p->ppid == 0 && p != init_proc && !p->app) p->used = 0;
        if (p->ppid) post(proc_by_pid(p->ppid), NULL, 17);   /* SIGCHLD (ignored unless it has a handler) */
        for (int i = 0; i < nh; i++) { forget_fd(hs[i]); close(hs[i]); }
        pthread_cond_broadcast(&pcond);
    }
    pthread_mutex_unlock(&plock);
    futex_wake_proc(p);
    mm_put(m, "process ended");
}

static _Noreturn void quit_thread(void) {   /* stop this thread without touching program memory */
    guest_leave();
    lxl_thread_altstack(0);
    lxl_catch_thread(0);
    struct proc *p = me;
    me = NULL;
    my_gen = 0;
    pthread_mutex_lock(&plock);
    thr_remove();
    if (p) p->live--;
    pthread_cond_broadcast(&pcond);
    pthread_mutex_unlock(&plock);
#ifdef __APPLE__
    pthread_exit(NULL);
#else
    for (;;) __asm__ volatile("mov x0, #0\n mov x8, #93\n svc #0" ::: "x0", "x8", "memory");   /* no unwinding through program frames */
#endif
}

static int stopped(void) { return !me || my_gen != __atomic_load_n(&me->gen, __ATOMIC_SEQ_CST); }

_Noreturn void sys_program_fail(int code) { if (me) proc_end(me, (code & 255) << 8); quit_thread(); }
_Noreturn void lxl_crash_exit(int sig) { if (me) proc_end(me, sig & 0x7f); quit_thread(); }

void sys_program_thread_start(uint64_t host_sp) {   /* this thread runs the session's first process */
    pthread_mutex_lock(&plock);
    me = init_proc;
    me->live++;
    my_gen = me->gen;
    my_tid = me->pid;
    thr_add(T_SYS);   /* (program code once lxl_exec_image starts it) */
    pthread_mutex_unlock(&plock);
    my_host_sp = host_sp & ~15ull;
    my_clear_tid = NULL;
    lxl_catch_thread(my_host_sp);
}

/* ---- file tables ---- */
static int hfd(long g) { struct proc *p = me; return p && g >= 0 && g < NFD ? p->fd[g] : -1; }
int sys_host_fd(int g) { return hfd(g); }
static int hdir(long g) { return (int)g == L_AT_FDCWD ? L_AT_FDCWD : hfd(g); }   /* bad: -1 (only relative paths fail) */
#define HF(g) ({ int h_ = hfd((long)(g)); if (h_ < 0) return -LE_BADF; h_; })

static long fd_add(int h, int cloexec, long min) {   /* takes h; the lowest free Linux fd >= min */
    if (h < 0) return -LE_MFILE;
    pthread_mutex_lock(&plock);
    for (long g = min < 0 ? 0 : min; g < NFD; g++)
        if (me->fd[g] < 0) { me->fd[g] = h; me->cloexec[g] = (uint8_t)cloexec; pthread_mutex_unlock(&plock); return g; }
    pthread_mutex_unlock(&plock);
    forget_fd(h);
    close(h);
    return -LE_MFILE;
}
long sys_fd_add(int h, int cloexec) { return fd_add(h, cloexec, 0); }
static long fd_put_at(long g, int h, int cloexec) {   /* takes h */
    if (g < 0 || g >= NFD) { forget_fd(h); close(h); return -LE_BADF; }
    pthread_mutex_lock(&plock);
    int old = me->fd[g];
    me->fd[g] = h;
    me->cloexec[g] = (uint8_t)cloexec;
    pthread_mutex_unlock(&plock);
    if (old >= 0) { forget_fd(old); close(old); }
    return g;
}
static long fd_close(long g) {
    if (g < 0 || g >= NFD) return -LE_BADF;
    pthread_mutex_lock(&plock);
    int h = me->fd[g];
    me->fd[g] = -1;
    pthread_mutex_unlock(&plock);
    if (h < 0) return -LE_BADF;
    forget_fd(h);
    if (code_txm()) code_closing(h);
    close(h);
    return 0;
}
static int host_dup(int h) { int d = fcntl(h, F_DUPFD_CLOEXEC, 3); if (d >= 0) ev_dup(h, d); return d; }   /* (events.c: emulated files) */

/* ---- errors ---- */
static long lerr(int e) {
    switch (e) {
    case 0: return 0;
    case EPERM: return -LE_PERM; case ENOENT: return -LE_NOENT; case ESRCH: return -LE_SRCH;
    case EINTR: return -LE_INTR; case EIO: return -LE_IO; case ENXIO: return -LE_NXIO; case E2BIG: return -LE_2BIG;
    case ENOEXEC: return -LE_NOEXEC; case EBADF: return -LE_BADF; case ECHILD: return -LE_CHILD;
    case EAGAIN: return -LE_AGAIN; case ENOMEM: return -LE_NOMEM; case EACCES: return -LE_ACCES;
    case EFAULT: return -LE_FAULT; case EBUSY: return -LE_BUSY; case EEXIST: return -LE_EXIST;
    case EXDEV: return -LE_XDEV; case ENODEV: return -LE_NODEV; case ENOTDIR: return -LE_NOTDIR;
    case EISDIR: return -LE_ISDIR; case EINVAL: return -LE_INVAL; case ENFILE: return -LE_NFILE;
    case EMFILE: return -LE_MFILE; case ENOTTY: return -LE_NOTTY; case ETXTBSY: return -LE_TXTBSY;
    case EFBIG: return -LE_FBIG; case ENOSPC: return -LE_NOSPC; case ESPIPE: return -LE_SPIPE;
    case EROFS: return -LE_ROFS; case EMLINK: return -LE_MLINK; case EPIPE: return -LE_PIPE;
    case EDOM: return -LE_DOM; case ERANGE: return -LE_RANGE; case EDEADLK: return -LE_DEADLK;
    case ENAMETOOLONG: return -LE_NAMETOOLONG; case ENOLCK: return -LE_NOLCK; case ENOSYS: return -LE_NOSYS;
    case ENOTEMPTY: return -LE_NOTEMPTY; case ELOOP: return -LE_LOOP; case EOVERFLOW: return -LE_OVERFLOW;
    case EILSEQ: return -LE_ILSEQ; case ENOTSOCK: return -LE_NOTSOCK; case EADDRINUSE: return -LE_ADDRINUSE;
    case EADDRNOTAVAIL: return -LE_ADDRNOTAVAIL; case ENETUNREACH: return -LE_NETUNREACH;
    case ECONNRESET: return -LE_CONNRESET; case ENOBUFS: return -LE_NOBUFS; case EISCONN: return -LE_ISCONN;
    case ENOTCONN: return -LE_NOTCONN; case ETIMEDOUT: return -LE_TIMEDOUT; case ECONNREFUSED: return -LE_CONNREFUSED;
    case EHOSTUNREACH: return -LE_HOSTUNREACH; case EALREADY: return -LE_ALREADY; case EINPROGRESS: return -LE_INPROGRESS;
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP: return -LE_OPNOTSUPP;
#endif
    case EOPNOTSUPP: return -LE_OPNOTSUPP;
    case EPROTONOSUPPORT: return -LE_PROTONOSUPPORT; case EPROTOTYPE: return -LE_PROTOTYPE;
    case EAFNOSUPPORT: return -LE_AFNOSUPPORT; case EMSGSIZE: return -LE_MSGSIZE;
    case ENOPROTOOPT: return -LE_NOPROTOOPT; case ECONNABORTED: return -LE_CONNABORTED; case ENETDOWN: return -LE_NETDOWN;
    case ENETRESET: return -LE_NETRESET; case ESHUTDOWN: return -LE_SHUTDOWN; case EHOSTDOWN: return -LE_HOSTDOWN;
    case EDESTADDRREQ: return -LE_DESTADDRREQ;
    default: return -LE_INVAL;
    }
}
long sys_lerr(int e) { return lerr(e); }
static long ret_or_err(long x) { return x < 0 ? lerr(errno) : x; }   /* errno is read after the call */
#define R(x) ret_or_err((long)(x))

/* ---- flags ---- */
static int open_flags(int l) {
    int f = l & LO_ACCMODE;   /* O_RDONLY/O_WRONLY/O_RDWR are 0/1/2 everywhere */
    if (l & LO_CREAT) f |= O_CREAT;
    if (l & LO_EXCL) f |= O_EXCL;
    if (l & LO_NOCTTY) f |= O_NOCTTY;
    if (l & LO_TRUNC) f |= O_TRUNC;
    if (l & LO_APPEND) f |= O_APPEND;
    if (l & LO_NONBLOCK) f |= O_NONBLOCK;
    if (l & LO_DIRECTORY) f |= O_DIRECTORY;
    if (l & LO_NOFOLLOW) f |= O_NOFOLLOW;
    if (l & LO_CLOEXEC) f |= O_CLOEXEC;
    return f;
}

static int linux_open_flags(int f) {
    int l = f & O_ACCMODE;
    if (f & O_APPEND) l |= LO_APPEND;
    if (f & O_NONBLOCK) l |= LO_NONBLOCK;
    return l;
}

/* ---- conversions ---- */
static void put_stat(struct l_stat *o, const struct stat *s) {
    memset(o, 0, sizeof *o);
    o->dev = (uint64_t)s->st_dev;
    o->ino = (uint64_t)s->st_ino;
    o->mode = s->st_mode;   /* S_IF* and permission bits are the same numbers */
    o->nlink = (uint32_t)s->st_nlink;
    o->uid = s->st_uid;
    o->gid = s->st_gid;
    o->rdev = (uint64_t)s->st_rdev;
    o->size = s->st_size;
    o->blksize = (int32_t)s->st_blksize;
    o->blocks = s->st_blocks;
    o->atime = s->ST_ATIM.tv_sec; o->atime_ns = (uint64_t)s->ST_ATIM.tv_nsec;
    o->mtime = s->ST_MTIM.tv_sec; o->mtime_ns = (uint64_t)s->ST_MTIM.tv_nsec;
    o->ctime = s->ST_CTIM.tv_sec; o->ctime_ns = (uint64_t)s->ST_CTIM.tv_nsec;
}

static int host_clock(int c, clockid_t *out) {
    switch (c) {
    case LCLOCK_REALTIME: case LCLOCK_REALTIME_COARSE: *out = CLOCK_REALTIME; return 0;
    case LCLOCK_MONOTONIC: case LCLOCK_MONOTONIC_COARSE: case LCLOCK_BOOTTIME: *out = CLOCK_MONOTONIC; return 0;
    case LCLOCK_MONOTONIC_RAW: *out = CLOCK_MONOTONIC_RAW; return 0;
    case LCLOCK_PROCESS_CPUTIME_ID: *out = CLOCK_PROCESS_CPUTIME_ID; return 0;
    case LCLOCK_THREAD_CPUTIME_ID: *out = CLOCK_THREAD_CPUTIME_ID; return 0;
    default: return -1;
    }
}

/* ---- memory ---- */
static long sys_brk(uint8_t *want) {   /* each memory space has its own, made at its first brk */
    struct mm *m = me->mm;
    if (!m) return 0;
    if (!m->brk_lo) {
        size_t sz = 1ull << 30;   /* address space only; pages come when touched */
        void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return 0;   /* brk then always fails; malloc uses mmap */
        mem_track_rw((uint64_t)(uintptr_t)p, (uint64_t)(uintptr_t)p + sz, 1);
        m->brk_lo = m->brk_cur = p;
        m->brk_hi = m->brk_lo + sz;
    }
    if (want >= m->brk_lo && want <= m->brk_hi) m->brk_cur = want;
    return (long)m->brk_cur;
}

static __thread int elf_pending;   /* an ELF header was just read (ld.so is about to map a library) */
static __thread int elf_pending_fd;   /* from this file */

static long sys_read(int fd, uint8_t *buf, size_t n, long off, int positional) {
    ssize_t r = positional ? pread(fd, buf, n, (off_t)off) : read(fd, buf, n);
    /* (ld.so reads a library's first 832 bytes; a program reading an ELF file, rustup copying itself, does too:
     * the reservation that follows must also be the size ld.so asks for that file, see sys_mmap) */
    if (r >= 64 && !memcmp(buf, "\177ELF", 4) && (positional ? off == 0 : lseek(fd, 0, SEEK_CUR) == r))
        elf_pending = 1, elf_pending_fd = fd;
    return R(r);
}

static int is_elf(int fd) {
    char m[4];
    return pread(fd, m, 4, 0) == 4 && !memcmp(m, "\177ELF", 4);
}

/* the length to map for the ELF segment that starts at file offset off (in pages), 0 if there is none */
static size_t segment_at(int fd, uint64_t off) {
    Elf64_Ehdr eh;
    Elf64_Phdr ph[64];
    if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, SELFMAG) || eh.e_phnum > 64 ||
        eh.e_phentsize != sizeof(Elf64_Phdr)) return 0;
    size_t n = eh.e_phnum * sizeof(Elf64_Phdr);
    if (pread(fd, ph, n, (off_t)eh.e_phoff) != (ssize_t)n) return 0;
    for (int i = 0; i < eh.e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && round_down(ph[i].p_offset, lxl_page) == off)
            return round_up(ph[i].p_vaddr + ph[i].p_filesz, lxl_page) - round_down(ph[i].p_vaddr, lxl_page);
    return 0;
}

static void fd_name(int fd, char *out, size_t n) {
    char host[4096];
#ifdef __APPLE__
    if (fcntl(fd, F_GETPATH, host) == 0) { path_guest_of_host(host, out, n); return; }
#else
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t k = readlink(link, host, sizeof host - 1);
    if (k > 0) { host[k] = 0; path_guest_of_host(host, out, n); return; }
#endif
    snprintf(out, n, "fd %d", fd);
}

long lxl_read_all(int fd, uint8_t *dst, size_t len, off_t off) {
    size_t done = 0;
    while (done < len) {
        size_t chunk = len - done > (64u << 20) ? (64u << 20) : len - done;
        ssize_t n = pread(fd, dst + done, chunk, off + (off_t)done);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;   /* past the end of the file: zeros, like a mapping */
        done += (size_t)n;
    }
    return (long)done;
}


static long sys_munmap(uint64_t a, uint64_t len) {
    size_t l = round_up(len, lxl_page);
    if (jit_kept_overlaps(a, a + l)) return 0;   /* (another program's code cache, kept for the next JVM) */
    if (jit_overlaps(a, a + l)) {   /* JIT memory: whole regions go (jit.c), the rest as usual */
        uint64_t holes[32][2];
        int n = jit_unmap(a, a + l, holes, 32, 1);
        for (int i = 0; i < n; i++) sys_munmap(holes[i][0], holes[i][1] - holes[i][0]);
        /* (the JIT memory there is unmapped too, but with the debugger's regions, which stay: no longer the program's,
         * or the host could reuse it, e.g. for a thread's stack, which the program's end would then unmap) */
        if (!code_txm() || getenv("LXL_FAKE_TXM")) mem_untrack(a, a + l);
        return 0;
    }
    jit_trim_reservations(a, a + l);
    if (code_in_arena((void *)(uintptr_t)a, l)) return 0;   /* code memory stays until the program ends */
    if (code_txm() && code_in_span((void *)(uintptr_t)a, l)) {   /* kept for the next program: reserved, not a hole */
        if (code_map_around((void *)(uintptr_t)a, l, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != 0) return lerr(errno);
        mem_untrack(a, a + l);
        return 0;
    }
    if (munmap((void *)(uintptr_t)a, l) != 0) return lerr(errno);
    mem_untrack(a, a + l);
    return 0;
}

static long sys_mmap(uint64_t addr, uint64_t len, int prot, int lflags, int fd, uint64_t off) {
    if (!len) return -LE_INVAL;
    int flags = 0;
    if (lflags & LMAP_SHARED) flags |= MAP_SHARED;
    if (lflags & LMAP_PRIVATE) flags |= MAP_PRIVATE;
    if (lflags & LMAP_FIXED) flags |= MAP_FIXED;
    if (lflags & LMAP_ANONYMOUS) { flags |= MAP_ANON; fd = -1; }
    if (lflags & LMAP_NORESERVE) flags |= MAP_NORESERVE;
    int noreplace = (lflags & LMAP_FIXED_NOREPLACE) && !(lflags & LMAP_FIXED);
    size_t mlen = round_up(len, lxl_page);
    if (fd < 0 && (prot & PROT_EXEC) && (prot & PROT_WRITE) && !(flags & MAP_SHARED)) {
        /* anonymous write+exec memory (the JVM's code cache): a JIT region, executable here and written through an
         * alias; the program's stores into it fault and are done by jit_fault */
        uint64_t r = jit_map(addr, mlen, (flags & MAP_FIXED) != 0, (flags & MAP_FIXED) != 0);
        if (lxl_trace) lxl_log("mmap %#llx len %#llx write+exec -> JIT region %#llx", (unsigned long long)addr, (unsigned long long)len, (unsigned long long)r);
        if (r) mem_set_save(r, r + mlen, 0);   /* (a fork's snapshot leaves it alone: not written directly) */
        return r ? (long)r : -LE_NOMEM;
    }
    if ((flags & MAP_FIXED) && jit_overlaps(addr, addr + mlen)) {
        uint64_t holes[32][2];
        if (fd < 0 && prot == PROT_NONE) {   /* the JVM's uncommit: its JIT regions stay (they are reused when it
                                              * commits there again), the rest becomes a reservation as asked */
            int n = jit_holes(addr, addr + mlen, holes, 32);
            for (int i = 0; i < n; i++) {
                long r = sys_mmap(holes[i][0], holes[i][1] - holes[i][0], prot, lflags, fd, 0);
                if (r < 0 && r > -4096) return r;
            }
            return (long)addr;
        }
        jit_unmap(addr, addr + mlen, holes, 32, 0);   /* other memory over JIT regions: those entirely under it go */
        if (jit_overlaps(addr, addr + mlen)) {
            lxl_log("mmap over part of a JIT region (%#llx, %#llx bytes): not supported", (unsigned long long)addr, (unsigned long long)len);
            return -LE_NOMEM;
        }
    }
    /* a code cache reservation kept from an earlier program (jit.c), with its JIT regions; other programs' mappings
     * never go over one */
    int elfres = fd < 0 && prot == PROT_NONE && elf_pending && code_resv_fits(elf_pending_fd, mlen);   /* ld.so's, for a library */
    int resv = fd < 0 && prot == PROT_NONE && !(flags & MAP_FIXED) && !noreplace && !addr && !elfres;
    if (resv) {
        uint64_t k = jit_take_reservation(mlen);
        if (k) {
            mem_track(k, k + mlen);
            return (long)k;
        }
    }
    if ((flags & MAP_FIXED) && jit_kept_overlaps(addr, addr + mlen)) {
        lxl_log("mmap at %#llx (%#llx bytes) over a code cache kept for the next program: refused", (unsigned long long)addr, (unsigned long long)len);
        return -LE_NOMEM;
    }
    /* a library's span: its first mapping, or the PROT_NONE reservation ld.so makes right after reading an
     * ELF header, for libraries with segments aligned to more than a page; also any other code from a file */
    /* (an ELF file mapped at offset 0 shared, or with another length than its image, is read as a file: rustc
     * maps a dylib whole for its metadata, ldconfig every library for its soname; as a span that would take code
     * memory, which after the detach is not there. ld.so maps exactly the image, private.) */
    int elf0 = !(flags & MAP_FIXED) && !noreplace &&
               ((fd >= 0 && ((off == 0 && is_elf(fd) && !(flags & MAP_SHARED) && (mlen == code_image_len(fd) || (prot & PROT_EXEC))) ||
                             (prot & PROT_EXEC))) ||
                elfres);
    if (elf0 || fd >= 0) elf_pending = 0;   /* (ld.so may allocate something in between) */
    uint8_t *p;

    if (elf0) {   /* a library's span, with room for stubs before and after it */
        uint8_t *r = code_reserve((void *)addr, mlen, fd >= 0 ? fd : elf_pending_fd);
        if (!r) return lerr(errno);
        addr = (uint64_t)(uintptr_t)r;
        flags |= MAP_FIXED;
        if (fd < 0 && code_txm()) {   /* the reservation itself: already code memory */
            if (lxl_trace) lxl_log("mmap reservation len %#llx -> %p", (unsigned long long)len, r);
            return (long)r;
        }
    }
    if (fd >= 0 && (prot & PROT_EXEC)) {
        /* code from a file: copy it into memory, patch it, then make it executable */
        char name[512];
        fd_name(fd, name, sizeof name);
        p = (uint8_t *)(uintptr_t)addr;
        size_t clen = mlen;
        if (code_txm()) {
            /* ld.so maps a library's first segment over its whole span and then the other segments over the rest:
             * only that segment becomes code memory (nothing can be mapped over code memory later) */
            size_t first = segment_at(fd, off);
            if (first && first < mlen) {
                if (code_map_around(p + first, mlen - first, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0) != 0)
                    return lerr(errno);
                if (!code_in_arena(p + first, mlen - first)) mem_track((uint64_t)(uintptr_t)(p + first), (uint64_t)(uintptr_t)(p + mlen));
                clen = first;
            }
        }
        if (code_map_file(p, clen, fd, off, len < clen ? len : clen, name, prot) != 0) {
            int e = errno;
            lxl_log("cannot load code of %s: %s", name, strerror(e));
            return lerr(e);
        }
        if (!code_in_arena(p, clen)) mem_track((uint64_t)(uintptr_t)p, (uint64_t)(uintptr_t)p + clen);
    } else {
        int hprot = prot;
        if ((prot & PROT_EXEC) && (prot & PROT_WRITE)) hprot &= ~PROT_EXEC;   /* W^X: patched when made X */
        void *m;
        if (code_txm() && (flags & MAP_FIXED) && code_overlaps_arena((void *)(uintptr_t)addr, mlen))
            m = code_map_around((void *)(uintptr_t)addr, mlen, hprot & ~PROT_EXEC, flags, fd, off) == 0 ? (void *)(uintptr_t)addr : MAP_FAILED;
        else
            m = mmap((void *)addr, mlen, hprot & ~PROT_EXEC, flags, fd, (off_t)off);
        if (m == MAP_FAILED) return lerr(errno);
        p = m;
        if (hprot & PROT_EXEC) {   /* anonymous executable memory: patch (it is usually empty) */
            if (code_protect(p, mlen, hprot) != 0) { int e = errno; munmap(p, mlen); return lerr(e); }
        }
        /* (a library's data in TXM code memory too: fork saves it, it is just never given back) */
        int save = (hprot & PROT_WRITE) && !(flags & MAP_SHARED);
        if (!code_in_arena(p, mlen)) mem_track_rw((uint64_t)(uintptr_t)p, (uint64_t)(uintptr_t)p + mlen, save);
        else mem_track_arena((uint64_t)(uintptr_t)p, (uint64_t)(uintptr_t)p + mlen, save);
        if (resv) jit_note_reservation((uint64_t)(uintptr_t)p, mlen);
    }
    if (noreplace && (uint64_t)p != addr) { munmap(p, mlen); return -LE_EXIST; }
    if (lxl_trace) lxl_log("mmap %#llx len %#llx prot %d -> %p", (unsigned long long)addr, (unsigned long long)len, prot, p);
    return (long)p;
}

/* mremap of private read-write memory (glibc realloc, apt's cache): grown in place if the pages after it are free,
 * else (MREMAP_MAYMOVE) copied to new memory. Anything else: ENOMEM, callers fall back. */
static long sys_mremap(uint64_t old, uint64_t oldlen, uint64_t newlen, int flags) {
    uint64_t ol = round_up(oldlen, lxl_page), nl = round_up(newlen, lxl_page);
    if (!nl || (old & (lxl_page - 1)) || (flags & ~1)) return -LE_INVAL;
    if (!ol || code_overlaps_arena((void *)(uintptr_t)old, ol) || code_in_span((void *)(uintptr_t)old, ol)) return -LE_NOMEM;
    if (nl <= ol) { if (nl < ol) sys_munmap(old + nl, ol - nl); return (long)old; }
    void *want = (void *)(uintptr_t)(old + ol);
    void *m = mmap(want, nl - ol, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == want && !code_overlaps_arena(m, nl - ol)) {
        mem_track_rw((uint64_t)(uintptr_t)m, (uint64_t)(uintptr_t)m + nl - ol, 1);
        return (long)old;
    }
    if (m != MAP_FAILED) munmap(m, nl - ol);
    if (!(flags & 1)) return -LE_NOMEM;
    long n = sys_mmap(0, nl, PROT_READ | PROT_WRITE, LMAP_PRIVATE | LMAP_ANONYMOUS, -1, 0);
    if (n < 0 && n > -4096) return n;
    memcpy((void *)(uintptr_t)n, (void *)(uintptr_t)old, ol);
    sys_munmap(old, ol);
    return n;
}

/* ---- directories ---- */
static struct { DIR *d; } dirs[4096];   /* by host fd */

static long sys_getdents64(int fd, uint8_t *buf, size_t len) {
    if (fd < 0 || fd >= 4096) return -LE_NOMEM;
    if (!dirs[fd].d) {
        int d2 = dup(fd);
        if (d2 < 0) return lerr(errno);
        dirs[fd].d = fdopendir(d2);
        if (!dirs[fd].d) { int e = errno; close(d2); return lerr(e); }
    }
    size_t used = 0;
    for (;;) {
        long pos = telldir(dirs[fd].d);
        errno = 0;
        struct dirent *e = readdir(dirs[fd].d);
        if (!e) { if (errno) return lerr(errno); break; }
        size_t nl = strlen(e->d_name);
        size_t rl = round_up(sizeof(struct l_dirent64) + nl + 1, 8);
        if (used + rl > len) {
            seekdir(dirs[fd].d, pos);
            if (!used) return -LE_INVAL;
            break;
        }
        struct l_dirent64 *o = (struct l_dirent64 *)(buf + used);
        o->ino = e->d_ino;
        o->off = telldir(dirs[fd].d);
        o->reclen = (uint16_t)rl;
        o->type = e->d_type;   /* DT_* values are the same */
        memcpy(o->name, e->d_name, nl + 1);
        used += rl;
    }
    return (long)used;
}

static void forget_fd(int fd) {   /* fd is about to be closed */
    if (fd >= 0 && fd < 4096 && dirs[fd].d) { closedir(dirs[fd].d); dirs[fd].d = NULL; }
    ev_forget(fd);
}

/* ---- the calls ---- */
static long sys_openat(int dirfd, const char *path, int lflags, int mode) {
    char host[8192];
    if (!strcmp(path, "/dev/tty")) {   /* the process's terminal (tty.c) */
        struct lxl_tty *t = me->ctty;
        if (!t) return -LE_NXIO;
        int h = tty_dup(t);
        return h < 0 ? lerr(errno) : fd_add(h, (lflags & LO_CLOEXEC) != 0, 0);
    }
    if (!strcmp(path, "/proc/self/exe")) path = me->exe;
    int e = path_host(dirfd, path, host, sizeof host, !(lflags & LO_NOFOLLOW));
    if (e) return e;
    int fd = open(host, open_flags(lflags) | O_CLOEXEC, mode);
    if (lxl_trace) lxl_log("open %s (%s) -> %d", path, host, fd < 0 ? -errno : fd);
    if (fd < 0) return lerr(errno);
    forget_fd(fd);
    return fd_add(fd, (lflags & LO_CLOEXEC) != 0, 0);
}

static long sys_newfstatat(int dirfd, const char *path, struct l_stat *out, int lflags) {
    struct stat st;
    int r;
    if ((lflags & L_AT_EMPTY_PATH) && (!path || !path[0]) && dirfd != L_AT_FDCWD) {
        r = fstat(dirfd, &st);
        if (r == 0 && tty_of(dirfd)) { st.st_mode = S_IFCHR | 0620; st.st_rdev = (136 << 8); }   /* a terminal (tty.c) */
    } else {
        if (!path || !path[0]) path = ".";
        char host[8192];
        int nofollow = lflags & L_AT_SYMLINK_NOFOLLOW;
        int e = path_host(dirfd, path, host, sizeof host, !nofollow);
        if (e) return e;
        r = nofollow ? lstat(host, &st) : stat(host, &st);
    }
    if (r != 0) return lerr(errno);
    put_stat(out, &st);
    return 0;
}

static long sys_readlinkat(int dirfd, const char *path, char *buf, size_t sz) {
    if (!strcmp(path, "/proc/self/exe")) {
        size_t n = strlen(me->exe);
        if (n > sz) n = sz;
        memcpy(buf, me->exe, n);
        return (long)n;
    }
    char host[8192];
    int e = path_host(dirfd, path, host, sizeof host, 0);
    if (e) return e;
    return R(readlink(host, buf, sz));
}

static long sys_faccessat(int dirfd, const char *path, int mode, int lflags) {
    char host[8192];
    int e = path_host(dirfd, path, host, sizeof host, !(lflags & L_AT_SYMLINK_NOFOLLOW));
    if (e) return e;
    /* F_OK/R_OK/W_OK/X_OK are 0/4/2/1 everywhere; X_OK from the mode bits: iOS refuses it for every file in
     * the app's data, but lxl runs programs by reading them */
    if (access(host, mode & ~X_OK) != 0) return lerr(errno);
    if (mode & X_OK) {
        struct stat st;
        if (stat(host, &st) != 0) return lerr(errno);
        if (!S_ISDIR(st.st_mode) && !(st.st_mode & 0111)) return -LE_ACCES;
    }
    return 0;
}

static long sys_fcntl(int g, int cmd, long arg) {
    int fd = hfd(g);
    if (fd < 0) return -LE_BADF;
    switch (cmd) {
    case LF_DUPFD: case LF_DUPFD_CLOEXEC: {
        int h = host_dup(fd);
        return h < 0 ? lerr(errno) : fd_add(h, cmd == LF_DUPFD_CLOEXEC, arg);
    }
    case LF_GETFD: return me->cloexec[g];
    case LF_SETFD: me->cloexec[g] = (uint8_t)(arg & 1); return 0;
    case LF_GETFL: { int f = fcntl(fd, F_GETFL); return f < 0 ? lerr(errno) : linux_open_flags(f); }
    case LF_SETFL:
        ev_set_nonblock(fd, ((int)arg & LO_NONBLOCK) != 0);
        if (ev_owns(fd)) return 0;   /* (its pipe stays non-blocking) */
        return R(fcntl(fd, F_SETFL, open_flags((int)arg & (LO_APPEND | LO_NONBLOCK))));
    case LF_GETLK: case LF_SETLK: case LF_SETLKW: return 0;   /* no locks yet: pretend it worked */
    default: return -LE_INVAL;
    }
}

static long sys_ioctl(int g, int fd, unsigned long req, void *arg) {
    struct lxl_tty *t = tty_of(fd);
    if (t && req != 0x5421 && req != 0x5451 && req != 0x5450) return tty_ioctl(t, req, arg);
    switch (req) {
    case 0x5421: {   /* FIONBIO */
        ev_set_nonblock(fd, *(int *)arg != 0);
        if (ev_owns(fd)) return 0;
        int fl = fcntl(fd, F_GETFL);
        if (fl < 0) return lerr(errno);
        return R(fcntl(fd, F_SETFL, *(int *)arg ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
    }
    case 0x5451: me->cloexec[g] = 1; return 0;   /* FIOCLEX */
    case 0x5450: me->cloexec[g] = 0; return 0;   /* FIONCLEX */
    case 0x541B: return R(ioctl(fd, FIONREAD, arg));
    case 0x5401: /* TCGETS */
        if (!isatty(fd)) return -LE_NOTTY;
        memset(arg, 0, 36);
        return 0;
    case 0x5402: case 0x5403: case 0x5404: /* TCSETS* */
        return isatty(fd) ? 0 : -LE_NOTTY;
    case 0x5413: { /* TIOCGWINSZ: struct winsize is the same */
        struct winsize w;
        if (ioctl(fd, TIOCGWINSZ, &w) != 0) return lerr(errno);
        memcpy(arg, &w, sizeof w);
        return 0;
    }
    default: return -LE_NOTTY;
    }
}

static long sys_uname(struct l_utsname *u) {
    memset(u, 0, sizeof *u);
    strcpy(u->sysname, "Linux");
    strcpy(u->nodename, "polyglot");
    strcpy(u->release, "6.12.0-lxl");
    strcpy(u->version, "#1 SMP lxl");
    strcpy(u->machine, "aarch64");
    strcpy(u->domainname, "(none)");
    return 0;
}

/* the machine's memory as programs see it (sysinfo, /proc/meminfo, so the JVM's default heap is a quarter of it).
 * LXL_RAM_MB: less, what the app may use (the iPad app: its footprint + what iOS still allows at launch; with the
 * iPad's 6 GB the JVM reserved 1.5 GB of heap, which failed, and would not have fit next to ~1 GB of code) */
uint64_t lxl_ram_bytes(void) {
#ifdef __APPLE__
    uint64_t m = 0; size_t n = sizeof m;
    sysctlbyname("hw.memsize", &m, &n, NULL, 0);
#else
    uint64_t m = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
#endif
    const char *e = getenv("LXL_RAM_MB");
    uint64_t cap = e ? (uint64_t)atoll(e) << 20 : 0;
    return cap && (cap < m || !m) ? cap : m;
}

static long sys_sysinfo(struct l_sysinfo *s) {
    memset(s, 0, sizeof *s);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    s->uptime = t.tv_sec;
    s->totalram = lxl_ram_bytes();
    s->freeram = s->totalram / 2;
    s->procs = 1;
    s->mem_unit = 1;
    return 0;
}

static long sys_prlimit(int res, const struct l_rlimit *nw, struct l_rlimit *old) {
    (void)nw;
    if (old) {
        old->cur = old->max = ~0ull;
        if (res == 3) old->cur = 8u << 20;   /* RLIMIT_STACK */
        if (res == 7) {                      /* RLIMIT_NOFILE */
            struct rlimit r;
            getrlimit(RLIMIT_NOFILE, &r);
            old->cur = r.rlim_cur > 1024 ? 1024 : r.rlim_cur;
            old->max = r.rlim_max > 1048576 ? 1048576 : r.rlim_max;
        }
    }
    return 0;
}

static long sys_getrandom(uint8_t *buf, size_t len) {
#ifdef __APPLE__
    arc4random_buf(buf, len);
#else
    size_t done = 0;
    while (done < len) {
        size_t n = len - done > 256 ? 256 : len - done;
        if (getentropy(buf + done, n) != 0) return lerr(errno);
        done += n;
    }
#endif
    return (long)len;
}

static long sys_clock_gettime(int c, struct timespec *ts) {
    clockid_t h;
    if (host_clock(c, &h) != 0) return -LE_INVAL;
    return R(clock_gettime(h, ts));
}

/* futex: waiters in one list under one lock (enough for now) */
struct waiter { int *addr; int woken; struct proc *p; pthread_cond_t cond; struct waiter *next; };
static pthread_mutex_t futex_lock = PTHREAD_MUTEX_INITIALIZER;
static struct waiter *waiters;

static long futex_wake(int *addr, int n) {
    int woke = 0;
    pthread_mutex_lock(&futex_lock);
    for (struct waiter **w = &waiters; *w && woke < n;) {
        if ((*w)->addr == addr) {
            struct waiter *x = *w;
            *w = x->next;
            x->woken = 1;
            pthread_cond_signal(&x->cond);
            woke++;
        } else w = &(*w)->next;
    }
    pthread_mutex_unlock(&futex_lock);
    return woke;
}

static long futex_wait(int *addr, int val, const struct timespec *t, int absolute, int realtime) {
    struct timespec until;
    if (t) {
        if (absolute) {
            until = *t;
            if (!realtime) {   /* monotonic deadline -> realtime, which pthread_cond_timedwait uses */
                struct timespec m, r;
                clock_gettime(CLOCK_MONOTONIC, &m);
                clock_gettime(CLOCK_REALTIME, &r);
                long long ns = (until.tv_sec - m.tv_sec) * 1000000000ll + (until.tv_nsec - m.tv_nsec);
                ns += r.tv_sec * 1000000000ll + r.tv_nsec;
                until.tv_sec = ns / 1000000000ll;
                until.tv_nsec = ns % 1000000000ll;
            }
        } else {
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += t->tv_sec;
            until.tv_nsec += t->tv_nsec;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        }
    }
    pthread_mutex_lock(&futex_lock);
    if (__atomic_load_n(addr, __ATOMIC_SEQ_CST) != val) { pthread_mutex_unlock(&futex_lock); return -LE_AGAIN; }
    struct waiter w0 = { addr, 0, me, PTHREAD_COND_INITIALIZER, waiters };
    waiters = &w0;
    long ret = 0;
    while (!w0.woken) {
        if (sig_deliverable() || stopped()) {   /* a signal: EINTR */
            for (struct waiter **w = &waiters; *w; w = &(*w)->next)
                if (*w == &w0) { *w = w0.next; break; }
            ret = -LE_INTR;
            break;
        }
        int e = t ? pthread_cond_timedwait(&w0.cond, &futex_lock, &until) : pthread_cond_wait(&w0.cond, &futex_lock);
        if (e == ETIMEDOUT && !w0.woken) {
            for (struct waiter **w = &waiters; *w; w = &(*w)->next)
                if (*w == &w0) { *w = w0.next; break; }
            ret = -LE_TIMEDOUT;
            break;
        }
    }
    pthread_mutex_unlock(&futex_lock);
    pthread_cond_destroy(&w0.cond);
    return ret;
}

static void futex_wake_proc(struct proc *p) {   /* its threads parked in futex waits: woken, they stop on their way out */
    pthread_mutex_lock(&futex_lock);
    for (struct waiter **w = &waiters; *w;) {
        if (!p || (*w)->p == p) {
            struct waiter *x = *w;
            *w = x->next;
            x->woken = 1;
            pthread_cond_signal(&x->cond);
        } else w = &(*w)->next;
    }
    pthread_mutex_unlock(&futex_lock);
}

static long sys_futex(int *uaddr, int op, int val, const struct timespec *t, uint32_t val3) {
    switch (op & 127) {
    case 0: return futex_wait(uaddr, val, t, 0, 0);                          /* WAIT: relative */
    case 9: return futex_wait(uaddr, val, t, 1, (op & 256) != 0);            /* WAIT_BITSET: absolute */
    case 1: case 10: return futex_wake(uaddr, val);                          /* WAKE, WAKE_BITSET */
    default: (void)val3; return -LE_NOSYS;
    }
}

/* clone: a host thread continues the program after the svc, on the new stack (or, for fork and vfork without
 * one, on the parent's: the parent's saved registers there are put back when it goes on) */
struct child { struct regs r; uint64_t sp, pc, x18, blocked; long tid, gen; int *ctid; struct proc *proc; };

static void *child_main(void *arg) {
    struct child c = *(struct child *)arg;
    free(arg);
    pthread_mutex_lock(&plock);
    int stale = c.gen != c.proc->gen;   /* the process ended (or exec'd) meanwhile */
    if (stale) { c.proc->live--; pthread_cond_broadcast(&pcond); }
    pthread_mutex_unlock(&plock);
    if (stale) return NULL;
    me = c.proc;
    my_gen = c.gen;
    my_host_sp = (uint64_t)(uintptr_t)__builtin_frame_address(0) - 1024;
    my_host_sp &= ~15ull;
    my_tid = c.tid;
    my_clear_tid = c.ctid;
    lxl_set_guest_tp(c.r.tp);
    lxl_set_guest_x18(c.x18);
    lxl_thread_altstack(1);
    lxl_catch_thread(my_host_sp);
    pthread_mutex_lock(&plock);
    thr_add(T_SYS);
    pthread_mutex_unlock(&plock);
    my_thr.blocked = c.blocked;
    my_thr.ss_sp = my_thr.ss_size = 0;
    my_thr.ss_flags = 2;   /* SS_DISABLE */
    sys_out();   /* (made by a thread of a program that is held meanwhile: wait too) */
    guest_enter();
    uint64_t *pair = (uint64_t *)(uintptr_t)(c.sp - 16);
    pair[0] = c.r.x[16];
    pair[1] = c.r.x[30];
    lxl_resume(&c.r, c.sp - 16, c.pc);
}

#define CLONE_VM_ 0x100
#define CLONE_VFORK_ 0x4000
#define CLONE_THREAD_ 0x10000
#define CLONE_SETTLS_ 0x80000
#define CLONE_PARENT_SETTID_ 0x100000
#define CLONE_CHILD_CLEARTID_ 0x200000
#define CLONE_CHILD_SETTID_ 0x1000000
#define FRAME (sizeof(struct regs) + 16)   /* what lxl_svc_entry and the stub saved on the program's stack */

static void window_end(int is_fork, int is_vfork) {
    pthread_mutex_lock(&plock);
    if (is_fork) me->forking = 0;
    if (is_vfork) me->vm_children--;
    pthread_mutex_unlock(&plock);
}

static long sys_clone(struct regs *r, uint64_t flags, uint64_t sp, int *ptid, uint64_t tls, int *ctid) {
    int thread = (flags & CLONE_THREAD_) != 0;
    if (thread && (!(flags & CLONE_VM_) || !sp)) return -LE_INVAL;
    struct child *c = malloc(sizeof *c);
    if (!c) return -LE_NOMEM;
    c->r = *r;
    uint64_t *pair = (uint64_t *)((uint8_t *)r + sizeof *r);   /* x16, x30 the stub pushed */
    c->r.x[16] = pair[0];
    c->r.x[30] = pair[1];
    c->r.x[0] = 0;
    c->r.tp = (flags & CLONE_SETTLS_) ? tls : lxl_get_guest_tp();
    c->x18 = lxl_get_guest_x18();
    c->sp = sp ? sp : (uint64_t)(uintptr_t)r + FRAME;
    c->pc = r->x[30];   /* the stub's "ldp x16, x30, [sp], #16": the pair is put below the new sp (lxl_resume uses x16) */
    c->blocked = my_thr.blocked;
    struct proc *p;
    pthread_mutex_lock(&plock);
    if (thread) {
        p = me;
        c->tid = __atomic_add_fetch(&next_pid, 1, __ATOMIC_SEQ_CST);
        c->ctid = (flags & CLONE_CHILD_CLEARTID_) ? ctid : NULL;
    } else {
        /* a process: shares the memory until it calls execve (CHILD_SETTID/CLEARTID would write the parent's) */
        p = proc_new(me, me->mm);
        if (!p) { pthread_mutex_unlock(&plock); free(c); return -LE_AGAIN; }
        c->tid = p->pid;
        c->ctid = NULL;
    }
    p->live++;
    c->proc = p;
    c->gen = p->gen;
    pthread_mutex_unlock(&plock);
    long tid = c->tid;
    if (flags & CLONE_PARENT_SETTID_) *ptid = (int)tid;
    if (thread && (flags & CLONE_CHILD_SETTID_)) *ctid = (int)tid;
    int wait = !thread && ((flags & CLONE_VFORK_) || !(flags & CLONE_VM_));
    /* a child on our stack (fork, vfork) returns from fork() and calls exec in the frames where we are: what we
     * use of the stack is saved here and put back before we go on (with the registers lxl saved there) */
    uint8_t *saved = NULL;
    size_t nsaved = 0;
    struct mem_snap *snap = NULL;
    uint8_t *brk_was = me->mm ? me->mm->brk_cur : NULL;
    uint64_t env_at = 0, env_was = 0;   /* (a fork without a snapshot: glibc's environ, put back) */
    /* one fork window at a time in a process (its memory is put back afterwards), and none while a vfork child
     * runs on it; waiting here counts as parked for a fork that holds the other threads meanwhile */
    int is_fork = !thread && !(flags & CLONE_VM_), is_vfork = !thread && (flags & CLONE_VM_) && (flags & CLONE_VFORK_);
    if (is_fork || is_vfork) {
        for (;;) {
            pthread_mutex_lock(&plock);
            int free_now = is_fork ? !me->forking && !me->vm_children : !me->forking;
            if (free_now) { if (is_fork) me->forking = 1; else me->vm_children++; }
            pthread_mutex_unlock(&plock);
            if (free_now) break;
            __atomic_store_n(&my_thr.parked, 1, __ATOMIC_SEQ_CST);
            nap();
        }
        __atomic_store_n(&my_thr.parked, 0, __ATOMIC_SEQ_CST);
    }
    pthread_mutex_lock(&plock);
    long threads = me->live;
    pthread_mutex_unlock(&plock);
    /* fork in a program with more threads (cargo forks from its job threads): they are held until the child
     * calls execve or ends, as they do not exist for the child */
    uint64_t *keep = NULL;
    int nkeep = 0, held = 0;
    if (wait && !(flags & CLONE_VM_) && threads > 1 && !getenv("LXL_NO_HOLD") && (keep = malloc(2 * NKEEP * sizeof *keep))) {
        hold_others(me, keep, &nkeep);
        held = 1;
    }
    if (wait && !(flags & CLONE_VM_) && !getenv("LXL_NO_SNAPSHOT")) {
        /* fork: the child may change anything (a shell runs builtins in forked children and frees memory there):
         * all our writable memory is saved, except stack below our frame and brk space beyond its end */
        /* all of it but the brk area beyond its end. (Not "the stack below sp" either: a window below sp also
         * covered other threads' stacks, and glibc's fork in the child rewrites their thread descriptors there) */
        uint64_t skip[2] = { 0, 0 };
        int nskip = 0;
        if (me->mm && me->mm->brk_lo) { skip[0] = (uint64_t)(uintptr_t)me->mm->brk_cur; skip[1] = (uint64_t)(uintptr_t)me->mm->brk_hi; nskip = 1; }
        snap = mem_snapshot(me->mm ? me->mm->id : 0, skip, nskip, 256u << 20);
        if (!snap && lxl_trace) lxl_log("fork: more than 256 MB to save: the child runs on the parent's memory as with vfork");
        if (!snap && (env_at = code_libc_environ())) memcpy(&env_was, (void *)(uintptr_t)env_at, sizeof env_was);
        else if (snap && lxl_trace) lxl_log("fork: saved %llu KB of the parent's memory", (unsigned long long)(mem_snap_bytes(snap) >> 10));
    }
    if (wait) {
        uint64_t lo, hi, from = (uint64_t)(uintptr_t)r;
        nsaved = FRAME;
        if (!sp && mem_range_of(from, &lo, &hi)) nsaved = hi - from > (8u << 20) ? (8u << 20) : (size_t)(hi - from);
        saved = malloc(nsaved);
        if (!saved) {
            mem_snap_free(snap);
            if (held) release_others(me);
            free(keep);
            window_end(is_fork, is_vfork);
            pthread_mutex_lock(&plock); p->live--; pthread_mutex_unlock(&plock); free(c); if (!thread) proc_end(p, 9); return -LE_NOMEM;
        }
        memcpy(saved, r, nsaved);
    }
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 1024 * 1024);   /* lxl's own stack for this thread's system calls */
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int e = pthread_create(&th, &a, child_main, c);
    pthread_attr_destroy(&a);
    if (e) {
        free(c);
        free(saved);
        mem_snap_free(snap);
        if (held) release_others(me);
        free(keep);
        window_end(is_fork, is_vfork);
        pthread_mutex_lock(&plock);
        p->live--;
        pthread_mutex_unlock(&plock);
        if (!thread) { proc_end(p, 9); pthread_mutex_lock(&plock); p->used = 0; pthread_mutex_unlock(&plock); }
        return lerr(e);
    }
    if (lxl_trace && !thread) lxl_log("process %ld started by %d (%s)", tid, me->pid, wait ? "parent waits" : "shared memory");
    if (wait) {   /* until the child calls execve or ends: it runs on our memory */
        pthread_mutex_lock(&plock);
        while (!p->vfork_done && !stopped()) pthread_cond_wait(&pcond, &plock);
        pthread_mutex_unlock(&plock);
        mem_restore_keep(snap, keep, nkeep);
        mem_snap_free(snap);
        if (snap && me->mm) me->mm->brk_cur = brk_was;
        if (env_at) memcpy((void *)(uintptr_t)env_at, &env_was, sizeof env_was);   /* (no snapshot: environ at least) */
        memcpy(r, saved, nsaved);
        free(saved);
    }
    if (held) release_others(me);
    free(keep);
    window_end(is_fork, is_vfork);
    return tid;
}

static _Noreturn void thread_exit(int code) {
    if (my_clear_tid) {
        __atomic_store_n(my_clear_tid, 0, __ATOMIC_SEQ_CST);
        futex_wake(my_clear_tid, 1 << 30);
    }
    pthread_mutex_lock(&plock);
    int last = me->live == 1;
    pthread_mutex_unlock(&plock);
    if (last || my_tid == me->pid) proc_end(me, (code & 255) << 8);   /* (the main thread ending: the process ends) */
    quit_thread();
}

/* ---- execve: the process gets a new memory space with the new program; nothing of the old one is used ---- */
static char **copy_strings(char *const *v, int *n, size_t *bytes) {
    int k = 0;
    size_t b = 0;
    while (v && v[k] && k < 65536) b += strlen(v[k++]) + 1;
    char **out = malloc((size_t)(k + 1) * sizeof *out + b);
    if (!out) return NULL;
    char *d = (char *)(out + k + 1);
    for (int i = 0; i < k; i++) { size_t l = strlen(v[i]) + 1; memcpy(d, v[i], l); out[i] = d; d += l; }
    out[k] = NULL;
    *n = k;
    *bytes += b;
    return out;
}

static long sys_execve(int dirfd, const char *path, char *const *argv, char *const *envp) {
    int argc, envc;
    size_t bytes = 0;
    char **av = copy_strings(argv, &argc, &bytes), **ev = copy_strings(envp, &envc, &bytes);
    char **extra = NULL;   /* argv with a script's interpreter in front */
    char prog[4096];
    long err = 0;
    if (!av || !ev) { err = -LE_NOMEM; goto fail; }
    if (!path || !path[0]) { err = -LE_NOENT; goto fail; }
    snprintf(prog, sizeof prog, "%s", path);
    for (int depth = 0;; depth++) {
        char host[8192], hd[256];
        int e = path_host(depth ? L_AT_FDCWD : dirfd, prog, host, sizeof host, 1);
        if (e) { err = e; goto fail; }
        struct stat st;
        if (stat(host, &st) != 0) { err = lerr(errno); goto fail; }
        if (S_ISDIR(st.st_mode) || !(st.st_mode & 0111)) { err = -LE_ACCES; goto fail; }
        int fd = open(host, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { err = lerr(errno); goto fail; }
        ssize_t n = pread(fd, hd, sizeof hd - 1, 0);
        close(fd);
        if (n >= 2 && hd[0] == '#' && hd[1] == '!') {   /* a script: its interpreter with the script's path */
            if (depth == 4) { err = -LE_LOOP; goto fail; }
            hd[n] = 0;
            char *q = hd + 2, *nl = strchr(q, '\n');
            if (nl) *nl = 0;
            while (*q == ' ' || *q == '\t') q++;
            char *interp = q;
            while (*q && *q != ' ' && *q != '\t') q++;
            char *arg = NULL;
            if (*q) {
                *q++ = 0;
                while (*q == ' ' || *q == '\t') q++;
                size_t l = strlen(q);
                while (l && (q[l - 1] == ' ' || q[l - 1] == '\t' || q[l - 1] == '\r')) q[--l] = 0;
                if (*q) arg = q;
            }
            if (!*interp) { err = -LE_NOEXEC; goto fail; }
            int k = argc > 0 ? argc - 1 : 0;   /* the old argv[1..] */
            size_t need = strlen(interp) + 1 + (arg ? strlen(arg) + 1 : 0) + strlen(prog) + 1;
            char **nv = malloc((size_t)(k + 4) * sizeof *nv + need);
            if (!nv) { err = -LE_NOMEM; goto fail; }
            char *d = (char *)(nv + k + 4);
            int j = 0;
            nv[j++] = strcpy(d, interp); d += strlen(interp) + 1;
            if (arg) { nv[j++] = strcpy(d, arg); d += strlen(arg) + 1; }
            nv[j++] = strcpy(d, prog);
            for (int i = 0; i < k; i++) nv[j++] = (extra ? extra : av)[i + 1];
            nv[j] = NULL;
            /* (strings of the previous argv stay valid: av and earlier vectors are kept until the end) */
            if (extra) { /* keep: its strings may be referenced */ }
            extra = nv;
            argc = j;
            snprintf(prog, sizeof prog, "%s", interp);
            continue;
        }
        Elf64_Ehdr *eh = (Elf64_Ehdr *)hd;
        if (n < (ssize_t)sizeof *eh || memcmp(eh->e_ident, ELFMAG, SELFMAG)) { err = -LE_NOEXEC; goto fail; }
        if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_machine != EM_AARCH64 || eh->e_type != ET_DYN) {
            lxl_log("%s: not a position-independent 64-bit arm program", prog);
            err = -LE_NOEXEC;
            goto fail;
        }
        path_guest_of_host(host, prog, sizeof prog);   /* (from now on: the program's path as it sees it) */
        break;
    }
    /* no way back from here: other threads stop, close-on-exec files close, a new memory space */
    {
        static int hs[NFD];
        int nh = 0;
        pthread_mutex_lock(&plock);
        __atomic_add_fetch(&me->gen, 1, __ATOMIC_SEQ_CST);
        my_gen = me->gen;
        for (int g = 0; g < NFD; g++)
            if (me->fd[g] >= 0 && me->cloexec[g]) { hs[nh++] = me->fd[g]; me->fd[g] = -1; }
        for (int i = 0; i < nh; i++) { forget_fd(hs[i]); close(hs[i]); }
        struct mm *old = me->mm;
        me->mm = mm_new();
        if (me->mm) { me->mm->refs++; my_loading = me->mm; }   /* (not given back while the image loads into it) */
        me->vfork_done = 1;
        for (int i = 1; i < 65; i++)   /* handlers point into the old memory: caught signals go back to default */
            if (me->act[i].handler > 1) me->act[i] = (struct lsigact){ 0, 0, 0, 0 };
        my_thr.ss_sp = my_thr.ss_size = 0;   /* (and the alternate signal stack is gone) */
        my_thr.ss_flags = 2;
        snprintf(me->exe, sizeof me->exe, "%s", prog);
        pthread_cond_broadcast(&pcond);
        pthread_mutex_unlock(&plock);
        futex_wake_proc(me);
        mm_put(old, "execve");
        my_tid = me->pid;
        my_clear_tid = NULL;
        if (lxl_trace || lxl_log_exec) lxl_log("process %d: execve %s", me->pid, prog);
        lxl_exec_image(prog, argc, extra ? extra : av, envc, ev);   /* (av, ev, extra: a few KB, kept) */
    }
fail:
    free(av);
    free(ev);
    free(extra);
    return err;
}

/* a child that ended (pid -1 or 0: any): its pid and status, 0 (WNOHANG, none yet) or -errno; keep: WNOWAIT */
static long wait_child(long pid, int nohang, int keep, int *status) {
    pthread_mutex_lock(&plock);
    for (;;) {
        int any = 0;
        struct proc *z = NULL;
        for (int i = 0; i < NPROC; i++) {
            struct proc *c = procs[i];
            if (!c || !c->used || c->ppid != me->pid || (pid > 0 && c->pid != pid)) continue;
            any = 1;
            if (c->ended) { z = c; break; }
        }
        if (!any) { pthread_mutex_unlock(&plock); return -LE_CHILD; }
        if (z) {
            *status = z->status;
            long zp = z->pid;
            if (!keep) z->used = 0;
            pthread_mutex_unlock(&plock);
            return zp;
        }
        if (nohang) { pthread_mutex_unlock(&plock); return 0; }
        if (stopped() || sig_deliverable()) { pthread_mutex_unlock(&plock); return -LE_INTR; }
        pthread_cond_wait(&pcond, &plock);
    }
}

static long sys_wait4(long pid, int *status, int options, void *ru) {
    int st = 0;
    long r = wait_child(pid, options & 1, 0, &st);   /* WNOHANG */
    if (r > 0 && status) *status = st;
    if (r >= 0 && ru) memset(ru, 0, 144);
    return r;
}

static long sys_waitid(int idtype, long id, uint8_t *info, int options, void *ru) {
    long pid = idtype == 1 ? id : -1;   /* P_PID; P_ALL and P_PGID: any */
    int st = 0;
    long r = wait_child(pid, options & 1, (options & 0x01000000) != 0, &st);   /* WNOHANG, WNOWAIT */
    if (r < 0) return r;
    if (info) {
        memset(info, 0, 128);
        if (r > 0) {
            int32_t v[2] = { 17, 0 };                           /* si_signo SIGCHLD, si_errno */
            int32_t code = (st & 0x7f) ? 2 : 1;                 /* CLD_KILLED, CLD_EXITED */
            int32_t pidv = (int32_t)r, uid = 0, val = (st & 0x7f) ? (st & 0x7f) : (st >> 8) & 255;
            memcpy(info, v, 8);
            memcpy(info + 8, &code, 4);
            memcpy(info + 16, &pidv, 4);
            memcpy(info + 20, &uid, 4);
            memcpy(info + 24, &val, 4);
        }
    }
    if (ru) memset(ru, 0, 144);
    return 0;
}

static long sys_sched_getaffinity(size_t len, uint8_t *mask) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) n = 1;
    if (n > 64) n = 64;
    if (len < 8) return -LE_INVAL;
    memset(mask, 0, 8);
    for (long i = 0; i < n; i++) mask[i / 8] |= (uint8_t)(1u << (i % 8));
    return 8;
}

static long sys_chdir(int dirfd, const char *path) {   /* (the host's own working directory stays) */
    char host[8192], guest[4096];
    int e = path_host(dirfd, path ? path : ".", host, sizeof host, 1);
    if (e) return e;
    struct stat st;
    if (stat(host, &st) != 0) return lerr(errno);
    if (!S_ISDIR(st.st_mode)) return -LE_NOTDIR;
    path_guest_of_host(host, guest, sizeof guest);
    snprintf(me->cwd, sizeof me->cwd, "%s", guest);
    return 0;
}

static long sys_getcwd(char *buf, size_t sz) {
    size_t n = strlen(me->cwd) + 1;
    if (n > sz) return -LE_RANGE;
    memcpy(buf, me->cwd, n);
    return (long)n;
}

static long sys_pipe2(int *fds, int lflags) {
    int p[2];
    if (pipe(p) != 0) return lerr(errno);
    for (int i = 0; i < 2; i++) {
        fcntl(p[i], F_SETFD, FD_CLOEXEC);
        if (lflags & LO_NONBLOCK) fcntl(p[i], F_SETFL, O_NONBLOCK);
    }
    long a = fd_add(p[0], (lflags & LO_CLOEXEC) != 0, 0);
    if (a < 0) { close(p[1]); return a; }
    long b = fd_add(p[1], (lflags & LO_CLOEXEC) != 0, 0);
    if (b < 0) { fd_close(a); return b; }
    fds[0] = (int)a;
    fds[1] = (int)b;
    return 0;
}

static long sys_dup3(long a, long b, int lflags) {
    if (a == b) return -LE_INVAL;
    int ha = hfd(a);
    if (ha < 0 || b < 0 || b >= NFD) return -LE_BADF;
    int h = host_dup(ha);
    if (h < 0) return lerr(errno);
    return fd_put_at(b, h, (lflags & LO_CLOEXEC) != 0);
}

static struct proc *proc_by_pid(long pid) {   /* plock held */
    for (int i = 0; i < NPROC; i++)
        if (procs[i] && procs[i]->used && procs[i]->pid == pid) return procs[i];
    return NULL;
}

static long sys_kill(long pid, int sig) {   /* (tgkill: thread tid gets it) */
    if (sig < 0 || sig > 64) return -LE_INVAL;
    pthread_mutex_lock(&plock);
    int found = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = procs[i];
        if (!q || !q->used || q->ended) continue;
        int hit = pid > 0 ? q->pid == pid : pid == 0 ? q->pgid == me->pgid : pid == -1 ? q->sid == me->sid && q != me : q->pgid == -pid;
        if (!hit) continue;
        found = 1;
        if (sig) post(q, NULL, sig);
    }
    pthread_mutex_unlock(&plock);
    end_posted();
    if (found && sig && stopped()) quit_thread();   /* it ended itself */
    return found ? 0 : -LE_SRCH;
}
/* setitimer / getitimer, ITIMER_REAL only (glibc's alarm() is this): one thread posts SIGALRM when due */
struct l_itimerval { int64_t int_sec, int_usec, val_sec, val_usec; };
static pthread_cond_t alarm_cv = PTHREAD_COND_INITIALIZER;
static void *alarm_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&plock);
    for (;;) {
        double now = now_ms(), next = 0;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = procs[i];
            if (!q || !q->used || q->ended || !q->alarm_at) continue;
            if (q->alarm_at <= now) {
                q->alarm_at = q->alarm_every > 0 ? now + q->alarm_every : 0;
                post(q, NULL, 14);
            }
            if (q->alarm_at && (!next || q->alarm_at < next)) next = q->alarm_at;
        }
        pthread_mutex_unlock(&plock);
        end_posted();
        pthread_mutex_lock(&plock);
        if (!next) pthread_cond_wait(&alarm_cv, &plock);
        else {
            double wait = next - now_ms();
            if (wait > 0) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                long ns = ts.tv_nsec + (long)(wait * 1e6);
                ts.tv_sec += ns / 1000000000L;
                ts.tv_nsec = ns % 1000000000L;
                pthread_cond_timedwait(&alarm_cv, &plock, &ts);
            }
        }
    }
    return NULL;
}
static long sys_itimer(int set, int which, const struct l_itimerval *nv, struct l_itimerval *old) {
    if (which != 0) return set ? -LE_INVAL : (old ? (memset(old, 0, sizeof *old), 0) : 0);   /* (virtual/prof: not kept) */
    static pthread_t th;
    static int started;
    pthread_mutex_lock(&plock);
    double now = now_ms();
    if (old) {
        double left = me->alarm_at ? me->alarm_at - now : 0;
        if (left < 0) left = 0;
        old->val_sec = (int64_t)(left / 1000); old->val_usec = (int64_t)((left - (double)old->val_sec * 1000) * 1000);
        old->int_sec = (int64_t)(me->alarm_every / 1000); old->int_usec = (int64_t)((me->alarm_every - (double)old->int_sec * 1000) * 1000);
    }
    if (set && nv) {
        double v = (double)nv->val_sec * 1000 + (double)nv->val_usec / 1000, e = (double)nv->int_sec * 1000 + (double)nv->int_usec / 1000;
        me->alarm_at = v > 0 ? now + v : 0;
        me->alarm_every = e;
        pthread_cond_signal(&alarm_cv);
    }
    int start = set && !started;
    if (start) started = 1;
    pthread_mutex_unlock(&plock);
    if (start) pthread_create(&th, NULL, alarm_thread, NULL);
    return 0;
}

static long sys_tgkill(long tgid, long tid, int sig) {
    if (sig < 0 || sig > 64) return -LE_INVAL;
    pthread_mutex_lock(&plock);
    struct proc *q = proc_by_pid(tgid > 0 ? tgid : me->pid);
    struct gthr *t = NULL;
    for (struct gthr *x = q && !q->ended ? q->threads : NULL; x; x = x->next) if (x->tid == tid) t = x;
    if (q && !q->ended && !t && tid == q->pid) t = NULL;   /* (the main thread may have no entry yet) */
    if (q && !q->ended && sig) post(q, t, sig);
    pthread_mutex_unlock(&plock);
    end_posted();
    if (q && sig && stopped()) quit_thread();
    return q ? 0 : -LE_SRCH;
}

static long sys_mkdirat(int dirfd, const char *path, int mode) {
    char host[8192]; int e = path_host(dirfd, path, host, sizeof host, 0);
    return e ? e : R(mkdir(host, (mode_t)mode));
}

static long sys_unlinkat(int dirfd, const char *path, int lflags) {
    char host[8192]; int e = path_host(dirfd, path, host, sizeof host, 0);
    if (e) return e;
    return R((lflags & L_AT_REMOVEDIR) ? rmdir(host) : unlink(host));
}

static long sys_renameat(int d1, const char *p1, int d2, const char *p2) {
    char h1[8192], h2[8192];
    int e = path_host(d1, p1, h1, sizeof h1, 0); if (e) return e;
    e = path_host(d2, p2, h2, sizeof h2, 0); if (e) return e;
    if (rename(h1, h2) != 0) return lerr(errno);
    if (code_txm()) code_new_file(h2);   /* (dpkg puts each file of a package in place like this) */
    return 0;
}

static long sys_symlinkat(const char *target, int dirfd, const char *path) {
    char host[8192]; int e = path_host(dirfd, path, host, sizeof host, 0);
    return e ? e : R(symlink(target, host));
}

static long sys_utimensat(int dirfd, const char *path, const struct timespec *lts, int lflags) {
    struct timespec ts[2];
    if (lts) for (int i = 0; i < 2; i++) {
        ts[i] = lts[i];
        if (lts[i].tv_nsec == (1l << 30) - 1) ts[i].tv_nsec = UTIME_NOW;
        else if (lts[i].tv_nsec == (1l << 30) - 2) ts[i].tv_nsec = UTIME_OMIT;
    }
    if (!path) return R(futimens(dirfd, lts ? ts : NULL));
    char host[8192]; int e = path_host(dirfd, path, host, sizeof host, !(lflags & L_AT_SYMLINK_NOFOLLOW));
    if (e) return e;
    return R(utimensat(AT_FDCWD, host, lts ? ts : NULL, (lflags & L_AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0));
}

/* poll: struct pollfd and POLLIN/PRI/OUT/ERR/HUP/NVAL are the same numbers */
static long sys_ppoll(struct pollfd *fds, unsigned n, const struct timespec *t) {
    int ms = t ? (int)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000) : -1;
    if (n > 4096) return -LE_INVAL;
    struct pollfd *h = malloc((n ? n : 1) * sizeof *h);
    if (!h) return -LE_NOMEM;
    for (unsigned i = 0; i < n; i++) { h[i] = fds[i]; h[i].fd = fds[i].fd < 0 ? -1 : hfd(fds[i].fd); h[i].revents = 0; }
    int r = poll(h, n, ms);
    int e = errno;
    for (unsigned i = 0; i < n; i++)
        fds[i].revents = fds[i].fd >= 0 && h[i].fd < 0 ? POLLNVAL : h[i].revents;
    free(h);
    if (r < 0) return lerr(e);
    int k = 0;   /* (bad fds count as ready, as on Linux) */
    for (unsigned i = 0; i < n; i++) if (fds[i].revents) k++;
    return k;
}

/* pselect6 (Linux fd_set: 1024 bits in 64-bit words), done with poll */
static long sys_pselect6(int n, uint64_t *rd, uint64_t *wr, uint64_t *ex, const struct timespec *t) {
    if (n < 0 || n > 1024) return -LE_INVAL;
    struct pollfd h[1024];
    int g_of[1024], k = 0;
    for (int g = 0; g < n; g++) {
        uint64_t bit = 1ull << (g & 63);
        int w = g >> 6;
        short ev = (short)((rd && (rd[w] & bit) ? POLLIN : 0) | (wr && (wr[w] & bit) ? POLLOUT : 0) | (ex && (ex[w] & bit) ? POLLPRI : 0));
        if (!ev) continue;
        int hf = hfd(g);
        if (hf < 0) return -LE_BADF;
        h[k] = (struct pollfd){ hf, ev, 0 };
        g_of[k++] = g;
    }
    int ms = t ? (int)(t->tv_sec * 1000 + (t->tv_nsec + 999999) / 1000000) : -1;
    int r = poll(h, (nfds_t)k, ms);
    if (r < 0) return lerr(errno);
    int words = (n + 63) / 64;
    if (rd) memset(rd, 0, (size_t)words * 8);
    if (wr) memset(wr, 0, (size_t)words * 8);
    if (ex) memset(ex, 0, (size_t)words * 8);
    long cnt = 0;
    for (int i = 0; i < k; i++) {
        int g = g_of[i];
        uint64_t bit = 1ull << (g & 63);
        short rv = h[i].revents;
        if (rd && (h[i].events & POLLIN) && (rv & (POLLIN | POLLHUP | POLLERR))) { rd[g >> 6] |= bit; cnt++; }
        if (wr && (h[i].events & POLLOUT) && (rv & (POLLOUT | POLLERR))) { wr[g >> 6] |= bit; cnt++; }
        if (ex && (h[i].events & POLLPRI) && (rv & POLLPRI)) { ex[g >> 6] |= bit; cnt++; }
    }
    return cnt;
}

static long put_statfs(struct l_statfs *o, const struct statfs *s) {
    memset(o, 0, sizeof *o);
    o->type = 0xEF53;   /* "ext4" */
    o->bsize = (int64_t)s->f_bsize;
    o->blocks = s->f_blocks; o->bfree = s->f_bfree; o->bavail = s->f_bavail;
    o->files = s->f_files; o->ffree = s->f_ffree;
    o->namelen = 255;
    o->frsize = (int64_t)s->f_bsize;
    return 0;
}

static long sys_statfs(const char *path, int fd, struct l_statfs *out) {
    struct statfs st;
    if (path) {
        char host[8192]; int e = path_host(L_AT_FDCWD, path, host, sizeof host, 1);
        if (e) return e;
        if (statfs(host, &st) != 0) return lerr(errno);
    } else if (fstatfs(fd, &st) != 0) return lerr(errno);
    return put_statfs(out, &st);
}

static const char *name_of(long nr) {
    switch (nr) {
#define N(x) case L_##x: return #x;
    N(getcwd) N(dup) N(dup3) N(fcntl) N(ioctl) N(mkdirat) N(unlinkat) N(openat) N(close) N(read) N(write)
    N(readv) N(writev) N(pread64) N(lseek) N(readlinkat) N(newfstatat) N(fstat) N(exit) N(exit_group)
    N(set_tid_address) N(futex) N(set_robust_list) N(clock_gettime) N(rt_sigaction) N(rt_sigprocmask)
    N(uname) N(prctl) N(getpid) N(gettid) N(brk) N(munmap) N(mmap) N(mprotect) N(madvise) N(prlimit64)
    N(getrandom) N(rseq) N(faccessat) N(getdents64) N(sched_getaffinity) N(sysinfo) N(clone) N(clone3)
    N(execve) N(ppoll) N(statfs) N(fstatfs) N(socket) N(statx) N(mremap) N(tgkill) N(sigaltstack) N(getuid) N(geteuid) N(getgid) N(getegid)
#undef N
    default: return "?";
    }
}


/* ---- signals: kept per process (actions, pending) and per thread (mask, pending, sigaltstack); a handler runs
 * when the thread's system call returns (a thread that waits in one is woken with KICK_SIG and gets EINTR, unless
 * the action has SA_RESTART and the call is one Linux restarts). A thread busy in program code gets it at its next
 * system call. Default actions: end the process, or nothing (SIGCHLD, SIGWINCH, SIGURG, SIGCONT, stop signals). */
#define LSA_NODEFER 0x40000000u
#define LSA_RESETHAND 0x80000000u
#define LSA_RESTART 0x10000000u
#define LSA_ONSTACK 0x08000000u
#define LSA_RESTORER 0x04000000u
#define UNBLOCKABLE ((1ull << 8) | (1ull << 18))   /* SIGKILL, SIGSTOP */
struct l_stack { uint64_t sp; int32_t flags, pad; uint64_t size; };
struct l_mcontext { uint64_t fault_address, regs[31], sp, pc, pstate; uint8_t reserved[4096] __attribute__((aligned(16))); };
struct l_ucontext { uint64_t flags, link; struct l_stack stack; uint64_t sigmask; uint8_t unused[120]; struct l_mcontext mc; };
_Static_assert(offsetof(struct l_ucontext, mc) == 176, "Linux ucontext layout");
struct l_sigframe {
    struct { int32_t signo, err, code, pad; int32_t pid; uint32_t uid; uint8_t rest[104]; } info;   /* 128 */
    struct l_ucontext uc;
    uint64_t fp, lr;                                           /* frame record */
    struct { uint64_t magic, real_pc, stub_pc, pad; } lxl;    /* how to go back to a system call's stub */
};
#define FRAME_MAGIC 0x6c786c7369676672ull
void lxl_sigtramp(void);   /* entry.S: rt_sigreturn, where a handler returns to */

static int dfl_ignored(int sig) { return sig == 17 || sig == 18 || sig == 19 || sig == 20 || sig == 21 || sig == 22 || sig == 23 || sig == 28; }
static int sig_deliverable(void) {
    struct proc *p = me;
    return p && ((my_thr.pending | __atomic_load_n(&p->pending, __ATOMIC_SEQ_CST)) & ~my_thr.blocked) != 0;
}
int sys_signal_pending(void) { return sig_deliverable() || (me && stopped()); }

static int restarts(long nr) {   /* calls Linux restarts after a SA_RESTART handler (the others say EINTR) */
    switch (nr) {
    case L_ppoll: case L_pselect6: case 22: case 441: case L_nanosleep: case L_clock_nanosleep: case 133: case 137: case L_futex:
        return 0;
    }
    return 1;
}

static long kick_until;   /* (ms, monotonic) keep kicking threads with a signal they have not taken yet */
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void kick_locked(void) {   /* plock held */
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = procs[i];
        if (!q || !q->used || q->ended) continue;
        for (struct gthr *t = q->threads; t; t = t->next) {
            uint64_t ready = (t->pending | q->pending) & ~t->blocked;
            if (!ready || t->th == pthread_self() || __atomic_load_n(&t->state, __ATOMIC_SEQ_CST) != T_SYS) continue;
            int sig = __builtin_ctzll(ready) + 1;
            if ((q->act[sig].flags & LSA_RESTART) && restarts(t->nr)) continue;
            pthread_kill(t->th, KICK_SIG);
        }
    }
    pthread_cond_broadcast(&pcond);
}
static void *kicker(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 40 * 1000000 };
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&plock);
        int go = now_ms() < kick_until;
        if (go) kick_locked();
        else kick_until = 0;
        pthread_mutex_unlock(&plock);
        if (!go) return NULL;
        futex_wake_proc(NULL);   /* (waiters re-check: a signal makes them return EINTR, others wait on) */
    }
}

/* sig for process p (thread t, or any of its threads); plock held. Returns 1 if the process is to end (the caller
 * calls proc_end after unlocking: see end_later) */
static struct proc *to_end[NPROC];
static int n_to_end, sig_to_end[NPROC];
static void post(struct proc *p, struct gthr *t, int sig) {
    if (!p || p->ended || sig < 1 || sig > 64) return;
    struct lsigact *a = &p->act[sig];
    if (sig == 9 || (a->handler == 0 && !dfl_ignored(sig))) {   /* default: the process ends */
        if (n_to_end < NPROC) { to_end[n_to_end] = p; sig_to_end[n_to_end++] = sig; }
        return;
    }
    if (a->handler <= 1) return;   /* ignored */
    uint64_t bit = 1ull << (sig - 1);
    if (t) t->pending |= bit;
    else __atomic_or_fetch(&p->pending, bit, __ATOMIC_SEQ_CST);
    int start = kick_until == 0;
    kick_until = now_ms() + 2000;
    kick_locked();
    if (start) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, kicker, NULL) != 0) kick_until = 0;
        pthread_attr_destroy(&at);
    }
}
static void end_posted(void) {   /* (plock not held) the processes post() said end */
    for (;;) {
        pthread_mutex_lock(&plock);
        struct proc *p = n_to_end ? to_end[--n_to_end] : NULL;
        int sig = p ? sig_to_end[n_to_end] : 0;
        pthread_mutex_unlock(&plock);
        if (!p) break;
        if (sig == 6 && p == me) lxl_log("program aborted (SIGABRT)");
        proc_end(p, sig);
    }
    futex_wake_proc(NULL);
}

static long sys_sigaction(int sig, const struct lsigact *act, struct lsigact *old) {
    if (sig < 1 || sig > 64 || (act && (sig == 9 || sig == 19))) return -LE_INVAL;
    pthread_mutex_lock(&plock);
    struct lsigact cur = me->act[sig];
    if (act) {
        me->act[sig] = *act;
        me->act[sig].mask &= ~UNBLOCKABLE;
        if (act->handler <= 1) {   /* ignored or default now: nothing pending for it any more */
            uint64_t bit = 1ull << (sig - 1);
            if (act->handler == 1 || dfl_ignored(sig)) { __atomic_and_fetch(&me->pending, ~bit, __ATOMIC_SEQ_CST); my_thr.pending &= ~bit; }
        }
    }
    pthread_mutex_unlock(&plock);
    if (old) *old = cur;
    return 0;
}
static long sys_sigprocmask(int how, const uint64_t *set, uint64_t *old) {
    uint64_t was = my_thr.blocked;
    if (set) {
        if (how == 0) my_thr.blocked |= *set;
        else if (how == 1) my_thr.blocked &= ~*set;
        else if (how == 2) my_thr.blocked = *set;
        else return -LE_INVAL;
        my_thr.blocked &= ~UNBLOCKABLE;
    }
    if (old) *old = was;
    return 0;
}
static long sys_sigaltstack(const struct l_stack *ss, struct l_stack *old) {
    if (old) { old->sp = my_thr.ss_sp; old->size = my_thr.ss_size; old->flags = my_thr.ss_size ? my_thr.ss_flags : 2; old->pad = 0; }
    if (ss) {
        if (ss->flags & 2) { my_thr.ss_sp = my_thr.ss_size = 0; my_thr.ss_flags = 2; }
        else { my_thr.ss_sp = ss->sp; my_thr.ss_size = ss->size; my_thr.ss_flags = 0; }
    }
    return 0;
}
static long sys_sigsuspend(const uint64_t *mask) {
    my_suspend_mask = my_thr.blocked;
    my_suspended = 1;
    my_thr.blocked = *mask & ~UNBLOCKABLE;
    pthread_mutex_lock(&plock);
    while (!sig_deliverable() && !stopped()) pthread_cond_wait(&pcond, &plock);
    pthread_mutex_unlock(&plock);
    return -LE_INTR;
}

/* run the handler of a pending signal (end of a system call: r is its frame, r->x[0] its result); returns if none */
static _Noreturn void resume_program(struct regs *g, uint64_t sp, uint64_t pc);
static _Noreturn void resume_exact(struct regs *g, uint64_t sp, uint64_t pc);
static void deliver(struct regs *r) {
    for (;;) {
        pthread_mutex_lock(&plock);
        uint64_t ready = (my_thr.pending | me->pending) & ~my_thr.blocked;
        if (!ready) { pthread_mutex_unlock(&plock); break; }
        int sig = __builtin_ctzll(ready) + 1;
        uint64_t bit = 1ull << (sig - 1);
        if (my_thr.pending & bit) my_thr.pending &= ~bit;
        else __atomic_and_fetch(&me->pending, ~bit, __ATOMIC_SEQ_CST);
        struct lsigact a = me->act[sig];
        if (a.flags & LSA_RESETHAND) me->act[sig].handler = 0;
        if (a.handler == 0 && !dfl_ignored(sig) && n_to_end < NPROC) { to_end[n_to_end] = me; sig_to_end[n_to_end++] = sig; }
        pthread_mutex_unlock(&plock);
        if (a.handler == 0) { end_posted(); if (stopped()) quit_thread(); continue; }
        if (a.handler == 1) continue;

        /* the program's registers where the system call returns */
        static __thread struct regs g;
        g = *r;
        uint64_t *pair = (uint64_t *)((uint8_t *)r + sizeof *r);
        g.x[16] = pair[0];
        g.x[30] = pair[1];
        g.x[18] = lxl_get_guest_x18();
        uint64_t sp = (uint64_t)(uintptr_t)r + FRAME;
        uint64_t stub_pc = r->x[30];                        /* the stub's ldp x16, x30 */
        uint32_t b = *(uint32_t *)(uintptr_t)(stub_pc + 4); /* its "b site+4" */
        int64_t off = (int64_t)((uint64_t)(b & 0x3ffffff) << 38) >> 36;
        uint64_t real_pc = stub_pc + 4 + (uint64_t)off;
        uint64_t base = sp;
        int on_alt = my_thr.ss_size && sp > my_thr.ss_sp && sp <= my_thr.ss_sp + my_thr.ss_size;
        if ((a.flags & LSA_ONSTACK) && my_thr.ss_size && !(my_thr.ss_flags & 2) && !on_alt) base = my_thr.ss_sp + my_thr.ss_size;
        struct l_sigframe *f = (struct l_sigframe *)(uintptr_t)((base - sizeof(struct l_sigframe)) & ~15ull);
        memset(f, 0, sizeof *f);
        f->info.signo = sig;
        f->info.code = 0;   /* SI_USER */
        f->info.pid = me->pid;
        f->uc.stack.sp = my_thr.ss_sp;
        f->uc.stack.size = my_thr.ss_size;
        f->uc.stack.flags = my_thr.ss_size ? (on_alt ? 1 : 0) : 2;
        f->uc.sigmask = my_suspended ? my_suspend_mask : my_thr.blocked;
        my_suspended = 0;
        for (int i = 0; i < 31; i++) f->uc.mc.regs[i] = g.x[i];
        f->uc.mc.sp = sp;
        f->uc.mc.pc = real_pc;
        f->uc.mc.pstate = g.nzcv & 0xF0000000ull;
        uint32_t *fp = (uint32_t *)f->uc.mc.reserved;   /* fpsimd_context, then the end marker */
        fp[0] = 0x46508001u;
        fp[1] = 528;
        fp[2] = (uint32_t)g.fpsr;
        fp[3] = (uint32_t)g.fpcr;
        memcpy(f->uc.mc.reserved + 16, g.q, 512);
        f->fp = g.x[29];
        f->lr = real_pc;
        f->lxl.magic = FRAME_MAGIC;
        f->lxl.real_pc = real_pc;
        f->lxl.stub_pc = stub_pc;
        my_thr.blocked |= (a.mask | ((a.flags & LSA_NODEFER) ? 0 : bit)) & ~UNBLOCKABLE;
        g.x[0] = (uint64_t)sig;
        g.x[1] = (uint64_t)(uintptr_t)&f->info;
        g.x[2] = (uint64_t)(uintptr_t)&f->uc;
        g.x[29] = (uint64_t)(uintptr_t)&f->fp;
        g.x[30] = (a.flags & LSA_RESTORER) && a.restorer ? a.restorer : (uint64_t)(uintptr_t)&lxl_sigtramp;
        if (lxl_trace) lxl_log("[%d] signal %d: handler %#llx", me->pid, sig, (unsigned long long)a.handler);
        resume_program(&g, (uint64_t)(uintptr_t)f, a.handler);
    }
}

/* rt_sigreturn: back to where the signal came (the frame is where the handler's sp was) */
static long sys_sigreturn(struct regs *r) {
    struct l_sigframe *f = (struct l_sigframe *)(uintptr_t)((uint64_t)(uintptr_t)r + FRAME);
    static __thread struct regs g;
    memset(&g, 0, sizeof g);
    for (int i = 0; i < 31; i++) g.x[i] = f->uc.mc.regs[i];
    g.nzcv = f->uc.mc.pstate & 0xF0000000ull;
    uint32_t *fp = (uint32_t *)f->uc.mc.reserved;
    if (fp[0] == 0x46508001u) { g.fpsr = fp[2]; g.fpcr = fp[3]; memcpy(g.q, f->uc.mc.reserved + 16, 512); }
    my_thr.blocked = f->uc.sigmask & ~UNBLOCKABLE;
    lxl_set_guest_x18(g.x[18]);
    uint64_t sp = f->uc.mc.sp, pc = f->uc.mc.pc;
    if (lxl_trace) lxl_log("[%d] sigreturn to %#llx (sp %#llx, frame %p, magic %d)", me->pid, (unsigned long long)pc, (unsigned long long)sp, (void *)f, f->lxl.magic == FRAME_MAGIC);
    if (f->lxl.magic == FRAME_MAGIC && pc == f->lxl.real_pc) {   /* through the stub: it puts x16, x30 back */
        pc = f->lxl.stub_pc;   /* (read first: the pair goes where the frame's end is) */
        uint64_t *pair = (uint64_t *)(uintptr_t)(sp - 16);
        pair[0] = g.x[16];
        pair[1] = g.x[30];
        sp -= 16;
        resume_program(&g, sp, pc);
    }
    resume_exact(&g, sp, pc);   /* a fault's frame, or the handler moved pc: every register as in the frame */
}

static _Noreturn void resume_program(struct regs *g, uint64_t sp, uint64_t pc) {
    sys_out();
    guest_enter();
    if (stopped()) quit_thread();
    lxl_resume(g, sp, pc);
}
static _Noreturn void resume_exact(struct regs *g, uint64_t sp, uint64_t pc) {
    sys_out();
    guest_enter();
    if (stopped()) quit_thread();
    lxl_resume_exact(g, sp, pc);
}

/* A fault in a program thread (main.c, mach.c sent it here on its host stack; f: its registers, g: its FP/SIMD
 * registers). In program code with a handler for the signal (the JVM: null checks, safepoint polls, stack
 * banging), the handler runs with a Linux signal frame: siginfo with the address, ucontext with every register;
 * rt_sigreturn then continues where the handler says, with every register as the frame has it. Else the program
 * ends with a crash report, as before. */
_Noreturn void sys_fault(struct lxl_fault *f, struct regs *g) {
    int in_program = me && __atomic_load_n(&my_thr.state, __ATOMIC_SEQ_CST) == T_GUEST;
    guest_leave();
    if (stopped()) quit_thread();
    int sig = f->sig;
    if (in_program && f->addr == f->pc && jit_learning_at(f->pc)) {
        /* code run in JIT memory that is plain memory this launch (learning): the program ends, as said when it
         * got it; its own handler would run into the same code again (HotSpot's error reporting calls stubs there:
         * frame after frame until the stack was gone) */
        lxl_log("%s ran code in JIT memory that was not prepared at launch: it ends here (relaunch through StikDebug: then it is)",
                me->exe);
        lxl_crash_exit(sig);
    }
    uint64_t bit = sig >= 1 && sig <= 64 ? 1ull << (sig - 1) : 0;
    struct lsigact a;
    memset(&a, 0, sizeof a);
    if (in_program) {
        sys_in(-1, f->x);
        pthread_mutex_lock(&plock);
        a = me->act[sig];
        if (a.handler > 1 && !(my_thr.blocked & bit) && (a.flags & LSA_RESETHAND)) me->act[sig].handler = 0;
        pthread_mutex_unlock(&plock);
    }
    if (!in_program || a.handler <= 1 || (my_thr.blocked & bit)) {
        lxl_crash_report(sig, f->addr, f->pc, f->x[30], f->sp, f->x, in_program ? f->how : "in lxl");
        lxl_crash_exit(sig);
    }
    /* the frame goes on the program's stack: its memory must stay while it is written (another thread may end the
     * process now: the JVM's threads fault together in code memory that was not prepared, the first one ends it) */
    guest_enter();
    if (stopped()) quit_thread();
    static __thread struct regs h;
    h = *g;
    for (int i = 0; i < 31; i++) h.x[i] = f->x[i];
    h.x[18] = lxl_get_guest_x18();   /* (the real x18 is not the program's) */
    h.nzcv = f->pstate & 0xF0000000ull;
    uint64_t sp = f->sp, base = sp;
    int on_alt = my_thr.ss_size && sp > my_thr.ss_sp && sp <= my_thr.ss_sp + my_thr.ss_size;
    if ((a.flags & LSA_ONSTACK) && my_thr.ss_size && !(my_thr.ss_flags & 2) && !on_alt) base = my_thr.ss_sp + my_thr.ss_size;
    struct l_sigframe *fr = (struct l_sigframe *)(uintptr_t)((base - sizeof(struct l_sigframe)) & ~15ull);
    memset(fr, 0, sizeof *fr);
    fr->info.signo = sig;
    fr->info.code = f->code;
    memcpy(&fr->info.pid, &f->addr, 8);   /* si_addr (offset 16) */
    fr->uc.stack.sp = my_thr.ss_sp;
    fr->uc.stack.size = my_thr.ss_size;
    fr->uc.stack.flags = my_thr.ss_size ? (on_alt ? 1 : 0) : 2;
    fr->uc.sigmask = my_thr.blocked;
    fr->uc.mc.fault_address = f->addr;
    for (int i = 0; i < 31; i++) fr->uc.mc.regs[i] = h.x[i];
    fr->uc.mc.sp = sp;
    fr->uc.mc.pc = f->pc;
    fr->uc.mc.pstate = f->pstate;
    uint32_t *fp = (uint32_t *)fr->uc.mc.reserved;   /* fpsimd_context, then the end marker */
    fp[0] = 0x46508001u;
    fp[1] = 528;
    fp[2] = (uint32_t)h.fpsr;
    fp[3] = (uint32_t)h.fpcr;
    memcpy(fr->uc.mc.reserved + 16, h.q, 512);
    fr->fp = h.x[29];
    fr->lr = f->pc;   /* (lxl.magic 0: rt_sigreturn restores every register exactly) */
    my_thr.blocked |= (a.mask | ((a.flags & LSA_NODEFER) ? 0 : bit)) & ~UNBLOCKABLE;
    h.x[0] = (uint64_t)sig;
    h.x[1] = (uint64_t)(uintptr_t)&fr->info;
    h.x[2] = (uint64_t)(uintptr_t)&fr->uc;
    h.x[29] = (uint64_t)(uintptr_t)&fr->fp;
    h.x[30] = (a.flags & LSA_RESTORER) && a.restorer ? a.restorer : (uint64_t)(uintptr_t)&lxl_sigtramp;
    if (lxl_trace) lxl_log("[%d] fault: signal %d at %#llx (address %#llx): handler %#llx", me->pid, sig,
                           (unsigned long long)f->pc, (unsigned long long)f->addr, (unsigned long long)a.handler);
    resume_program(&h, (uint64_t)(uintptr_t)fr, a.handler);
}

/* ---- app sessions: processes started by lxl_spawn (main.c), each its own session and process group ---- */
long sys_spawn_proc(const int fd[3], const char *cwd, const char *exe, void *ctty) {
    pthread_mutex_lock(&plock);
    struct proc *p = proc_new(NULL, NULL);
    if (!p) { pthread_mutex_unlock(&plock); return -1; }
    p->mm = mm_new();
    for (int g = 0; g < 3; g++) {
        int h = fd[g] >= 0 ? host_dup(fd[g]) : open("/dev/null", O_RDWR | O_CLOEXEC);
        p->fd[g] = h;
        p->cloexec[g] = 0;
    }
    p->app = 1;
    p->ctty = ctty;
    snprintf(p->cwd, sizeof p->cwd, "%s", cwd && *cwd ? cwd : "/");
    snprintf(p->exe, sizeof p->exe, "%s", exe);
    long pid = p->pid;
    pthread_mutex_unlock(&plock);
    return pid;
}
int sys_spawn_thread_start(long pid, uint64_t host_sp) {   /* this thread runs process pid */
    pthread_mutex_lock(&plock);
    struct proc *p = proc_by_pid(pid);
    if (!p || p->ended) { pthread_mutex_unlock(&plock); return -1; }
    me = p;
    me->live++;
    my_gen = me->gen;
    my_tid = me->pid;
    my_thr.blocked = 0;
    my_thr.ss_sp = my_thr.ss_size = 0;
    my_thr.ss_flags = 2;
    thr_add(T_SYS);
    pthread_mutex_unlock(&plock);
    my_host_sp = host_sp & ~15ull;
    my_clear_tid = NULL;
    lxl_catch_thread(my_host_sp);
    return 0;
}
int sys_spawn_wait(long pid, int timeout_ms, int *code) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    long long ns = until.tv_nsec + (long long)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ll;
    until.tv_sec += ns / 1000000000ll;
    until.tv_nsec = ns % 1000000000ll;
    pthread_mutex_lock(&plock);
    struct proc *p = proc_by_pid(pid);
    if (!p || !p->app) { pthread_mutex_unlock(&plock); return -1; }
    while (!p->ended && timeout_ms != 0) {
        if (timeout_ms < 0) pthread_cond_wait(&pcond, &plock);
        else if (pthread_cond_timedwait(&pcond, &plock, &until) == ETIMEDOUT) break;
    }
    if (!p->ended) { pthread_mutex_unlock(&plock); return 1; }
    int st = p->status;
    p->used = 0;   /* reaped */
    pthread_mutex_unlock(&plock);
    *code = (st & 0x7f) ? 128 + (st & 0x7f) : (st >> 8) & 255;
    return 0;
}
/* sig to the processes of session sid (what pid started), or to the process group pgid */
void sys_signal_group(long id, int sig, int session) {   /* session 2: group id without its session's leader */
    pthread_mutex_lock(&plock);
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = procs[i];
        if (q && q->used && !q->ended && (session == 1 ? q->sid == id : q->pgid == id && !(session == 2 && q->pid == q->sid)))
            post(q, NULL, sig);
    }
    pthread_mutex_unlock(&plock);
    end_posted();
}
int sys_group_alive(long pgid) {   /* a process of this group still runs */
    int n = 0;
    pthread_mutex_lock(&plock);
    for (int i = 0; i < NPROC; i++) if (procs[i] && procs[i]->used && !procs[i]->ended && procs[i]->pgid == pgid) n++;
    pthread_mutex_unlock(&plock);
    return n;
}
int sys_log_fd(void) { return !lxl_trace && me && me->app && me->fd[2] >= 0 ? me->fd[2] : 2; }   /* (traces: always the host stderr) */
void sys_log_write(const char *b, size_t n) {   /* lxl_log: into the program's stderr when the app started it */
    int h = sys_log_fd();
    struct lxl_tty *t = h != 2 ? tty_of(h) : NULL;
    if (t) { tty_write(t, b, n); return; }
    (void)!write(h, b, n);
}
void *sys_ctty(void) { return me ? me->ctty : NULL; }
void sys_set_ctty(void *t) { if (me) me->ctty = t; }
long sys_my_pgid(void) { return me ? me->pgid : 0; }
long sys_my_sid(void) { return me ? me->sid : 0; }

static long dispatch(struct regs *r, long nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    switch (nr) {
    case L_read: {
        int h = HF(a0);
        if (ev_owns(h)) return ev_read(h, (void *)a1, a2);
        struct lxl_tty *t = tty_of(h);
        return t ? tty_read(t, h, (void *)a1, a2) : sys_read(h, (uint8_t *)a1, a2, 0, 0);
    }
    case L_write: {
        int h = HF(a0);
        if (ev_owns(h)) return ev_write(h, (const void *)a1, a2);
        struct lxl_tty *t = tty_of(h);
        return t ? tty_write(t, (const void *)a1, a2) : R(write(h, (const void *)a1, a2));
    }
    case L_pselect6: return sys_pselect6((int)a0, (uint64_t *)a1, (uint64_t *)a2, (uint64_t *)a3, (const struct timespec *)a4);
    case 19: case 20: case 21: case 22: case 441: return ev_call(nr, a0, a1, a2, a3, a4, a5);   /* eventfd2, epoll_* */
    case 90: if (a1) memset((void *)a1, 0, 24); return 0;   /* capget: no capabilities */
    case 91: return 0;                                       /* capset */
    case 425: case 426: case 427: return -LE_NOSYS;          /* io_uring: no (libuv falls back) */
    case L_readv: case L_writev: {
        int h = HF(a0);
        struct lxl_tty *t = tty_of(h);
        if (!t) return nr == L_readv ? R(readv(h, (const struct iovec *)a1, (int)a2)) : R(writev(h, (const struct iovec *)a1, (int)a2));
        const struct iovec *v = (const struct iovec *)a1;
        long done = 0;
        for (int i = 0; i < (int)a2; i++) {   /* (a terminal: readv takes what one read gives) */
            if (!v[i].iov_len) continue;
            long k = nr == L_readv ? tty_read(t, h, v[i].iov_base, v[i].iov_len) : tty_write(t, v[i].iov_base, v[i].iov_len);
            if (k < 0) return done ? done : k;
            done += k;
            if (nr == L_readv) break;
        }
        return done;
    }
    case L_pread64: return sys_read(HF(a0), (uint8_t *)a1, a2, (long)a3, 1);
    case L_pwrite64: return R(pwrite(HF(a0), (const void *)a1, a2, (off_t)a3));
    case L_lseek: return R(lseek(HF(a0), (off_t)a1, (int)a2));
    case L_openat: return sys_openat(hdir(a0), (const char *)a1, (int)a2, (int)a3);
    case L_close: return fd_close((long)a0);
    case L_close_range: {   /* (first, last, flags): CLOSE_RANGE_CLOEXEC = 4 */
        for (uint64_t g = a0; g <= a1 && g < NFD; g++) {
            if (a2 & 4) { if (hfd((long)g) >= 0) me->cloexec[g] = 1; }
            else fd_close((long)g);
        }
        return 0;
    }
    case L_fstat: return sys_newfstatat((int)HF(a0), "", (struct l_stat *)a1, L_AT_EMPTY_PATH);
    case L_newfstatat: {
        int d = ((int)a3 & L_AT_EMPTY_PATH) && (!a1 || !*(const char *)a1) ? HF(a0) : hdir(a0);
        return sys_newfstatat(d, (const char *)a1, (struct l_stat *)a2, (int)a3);
    }
    case L_readlinkat: return sys_readlinkat(hdir(a0), (const char *)a1, (char *)a2, a3);
    case L_faccessat: case L_faccessat2: return sys_faccessat(hdir(a0), (const char *)a1, (int)a2, nr == L_faccessat2 ? (int)a3 : 0);
    case L_getdents64: return sys_getdents64(HF(a0), (uint8_t *)a1, a2);
    case L_fcntl: return sys_fcntl((int)a0, (int)a1, (long)a2);
    case L_ioctl: return sys_ioctl((int)a0, HF(a0), a1, (void *)a2);
    case L_dup: { int h = host_dup(HF(a0)); return h < 0 ? lerr(errno) : fd_add(h, 0, 0); }
    case L_dup3: return sys_dup3((long)a0, (long)a1, (int)a2);
    case L_pipe2: return sys_pipe2((int *)a0, (int)a1);
    case L_ftruncate: return R(ftruncate(HF(a0), (off_t)a1));
    case L_fsync: case L_fdatasync: return R(fsync(HF(a0)));
    case L_getcwd: return sys_getcwd((char *)a0, a1);
    case L_chdir: return sys_chdir(L_AT_FDCWD, (const char *)a0);
    case L_fchdir: return sys_chdir(HF(a0), ".");
    case L_mkdirat: return sys_mkdirat(hdir(a0), (const char *)a1, (int)a2);
    case L_unlinkat: return sys_unlinkat(hdir(a0), (const char *)a1, (int)a2);
    case L_renameat: return sys_renameat(hdir(a0), (const char *)a1, hdir(a2), (const char *)a3);
    case L_renameat2: return a4 ? -LE_INVAL : sys_renameat(hdir(a0), (const char *)a1, hdir(a2), (const char *)a3);
    case L_symlinkat: return sys_symlinkat((const char *)a0, hdir(a1), (const char *)a2);
    case L_linkat: {   /* (AT_SYMLINK_FOLLOW: the target is resolved like any path here) */
        char h1[8192], h2[8192];
        int e = path_host(hdir(a0), (const char *)a1, h1, sizeof h1, ((int)a4 & 0x400) != 0);
        if (!e) e = path_host(hdir(a2), (const char *)a3, h2, sizeof h2, 0);
        return e ? e : R(link(h1, h2));
    }
    case L_utimensat: return sys_utimensat(a1 ? hdir(a0) : HF(a0), (const char *)a1, (const struct timespec *)a2, (int)a3);
    case L_fchmod: return R(fchmod(HF(a0), (mode_t)a1));
    case L_fchmodat: { char h[8192]; int e = path_host(hdir(a0), (const char *)a1, h, sizeof h, 1); return e ? e : R(chmod(h, (mode_t)a2 & 07777)); }
    case L_fchownat: case L_fchown: return 0;   /* (one user here) */
    case L_flock: return R(flock(HF(a0), (int)a1));   /* LOCK_SH/EX/NB/UN: 1/2/4/8 everywhere */
    case L_fadvise64: return 0;
    case L_umask: return (long)umask((mode_t)a0);

    case L_mmap: return sys_mmap(a0, a1, (int)a2, (int)a3, ((int)a3 & LMAP_ANONYMOUS) ? -1 : HF(a4), a5);
    case L_munmap: return sys_munmap(a0, a1);
    case L_mprotect: {
        size_t l = round_up(a1, lxl_page);
        if (jit_overlaps(a0, a0 + l)) {   /* JIT memory stays as it is (executable, written through its alias) */
            uint64_t holes[32][2];
            int n = jit_holes(a0, a0 + l, holes, 32);
            for (int i = 0; i < n; i++) {
                if (code_protect((void *)(uintptr_t)holes[i][0], holes[i][1] - holes[i][0], (int)a2) != 0) return lerr(errno);
                mem_set_save(holes[i][0], holes[i][1], ((int)a2 & PROT_WRITE) != 0);
            }
            return 0;
        }
        if (((int)a2 & PROT_EXEC) && ((int)a2 & PROT_WRITE) && code_txm() && code_detached()) {
            /* (no new code memory after the launch: HotSpot's PaX check only wants the call to succeed; code run
             * there would fault) */
            static int told;
            if (!told++) lxl_log("memory made write+exec at %#llx stays only writable (no new code memory after launch)", (unsigned long long)a0);
            if (code_protect((void *)a0, l, PROT_READ | PROT_WRITE) != 0) return lerr(errno);
            mem_set_save(a0, a0 + l, 1);
            return 0;
        }
        if (((int)a2 & PROT_EXEC) && ((int)a2 & PROT_WRITE)) {
            /* memory made write+exec (HotSpot's start checks it can, as PaX would not let it): a JIT region in its
             * place with what it held */
            uint8_t *keep = NULL;
            if (mem_host_none_until(a0, a0 + 1) == a0) {   /* (readable now: no-access memory has nothing to keep) */
                keep = malloc(l);
                if (!keep) return -LE_NOMEM;
                memcpy(keep, (void *)(uintptr_t)a0, l);
            }
            int ok = jit_map(a0, l, 1, 0) == a0;
            if (ok && keep) jit_write(a0, keep, l);
            if (ok) mem_set_save(a0, a0 + l, 0);
            free(keep);
            if (lxl_trace) lxl_log("mprotect %#llx len %#llx write+exec -> JIT region (%s)", (unsigned long long)a0, (unsigned long long)l, ok ? "ok" : "failed");
            return ok ? 0 : -LE_ACCES;
        }
        if (code_protect((void *)a0, l, (int)a2) != 0) return lerr(errno);
        mem_set_save(a0, a0 + l, ((int)a2 & PROT_WRITE) != 0);
        return 0;
    }
    case L_madvise: case L_mlock: return 0;
    case L_mremap: return sys_mremap(a0, a1, a2, (int)a3);
    case L_brk: return sys_brk((uint8_t *)a0);

    case L_exit_group:
        sys_program_fail((int)a0 & 255);
    case L_exit: thread_exit((int)a0);
    case L_set_tid_address: my_clear_tid = (int *)a0; return tid_of_me();
    case L_gettid: return tid_of_me();
    case L_getpid: return me->pid;
    case L_getppid: return me->ppid ? me->ppid : 1;
    case L_getuid: return me->uid[0];   /* (users and groups: only what the program is told; files are the app's) */
    case L_geteuid: return me->uid[1];
    case L_getgid: return me->gid[0];
    case L_getegid: return me->gid[1];
    case 146: me->uid[0] = me->uid[1] = me->uid[2] = (unsigned)a0; return 0;   /* setuid */
    case 144: me->gid[0] = me->gid[1] = me->gid[2] = (unsigned)a0; return 0;   /* setgid */
    case 145: case 147:   /* setreuid, setresuid (-1: unchanged) */
        for (int i = 0; i < (nr == 145 ? 2 : 3); i++) if ((unsigned)r->x[i] != ~0u) me->uid[i] = (unsigned)r->x[i];
        return 0;
    case 143: case 149:   /* setregid, setresgid */
        for (int i = 0; i < (nr == 143 ? 2 : 3); i++) if ((unsigned)r->x[i] != ~0u) me->gid[i] = (unsigned)r->x[i];
        return 0;
    case 148: ((unsigned *)a0)[0] = me->uid[0]; ((unsigned *)a1)[0] = me->uid[1]; ((unsigned *)a2)[0] = me->uid[2]; return 0;   /* getresuid */
    case 150: ((unsigned *)a0)[0] = me->gid[0]; ((unsigned *)a1)[0] = me->gid[1]; ((unsigned *)a2)[0] = me->gid[2]; return 0;   /* getresgid */
    case 151: { unsigned o = me->uid[1]; if ((unsigned)a0 != ~0u) me->uid[1] = (unsigned)a0; return o; }   /* setfsuid */
    case 152: { unsigned o = me->gid[1]; if ((unsigned)a0 != ~0u) me->gid[1] = (unsigned)a0; return o; }   /* setfsgid */
    case 158: if ((int)a0 > 0) ((unsigned *)a1)[0] = me->gid[1]; return 1;   /* getgroups: just the group */
    case 159: return 0;   /* setgroups */
    case L_set_robust_list: return 0;
    case L_rseq: case L_membarrier: case L_statx: return -LE_NOSYS;
    case 285: case 71: return -LE_NOSYS;   /* copy_file_range, sendfile: callers fall back to read/write */
    case L_futex: return sys_futex((int *)a0, (int)a1, (int)a2, (const struct timespec *)a3, (uint32_t)a5);
    case L_rt_sigaction: return sys_sigaction((int)a0, (const struct lsigact *)a1, (struct lsigact *)a2);
    case L_rt_sigprocmask: return sys_sigprocmask((int)a0, (const uint64_t *)a1, (uint64_t *)a2);
    case L_sigaltstack: return sys_sigaltstack((const struct l_stack *)a0, (struct l_stack *)a1);
    case 133: return sys_sigsuspend((const uint64_t *)a0);                       /* rt_sigsuspend */
    case 136: *(uint64_t *)a0 = (my_thr.pending | me->pending) & my_thr.blocked; return 0;   /* rt_sigpending */
    case 139: return sys_sigreturn(r);                                            /* rt_sigreturn */
    case L_kill: return sys_kill((long)(int)a0, (int)a1);
    case 5: case 6: case 7:                     /* setxattr, lsetxattr, fsetxattr; and removexattr x3: none here, */
    case 14: case 15: case 16: return -LE_OPNOTSUPP;   /* as on a file system without extended attributes */
    case 84: return 0;   /* sync_file_range: a hint where to write back early; the host writes back on its own */
    case 168:            /* getcpu(cpu, node, cache): which CPU and NUMA node the thread is on; one node, and the CPU
                          * is a hint only (the JVM asks at start) */
        if (a0) *(uint32_t *)a0 = 0;
        if (a1) *(uint32_t *)a1 = 0;
        return 0;
    case 232: {          /* mincore: every mapped page counted as in memory (programs use it to plan reads); an
                          * unmapped page in the range is ENOMEM, as on Linux (programs probe for free ranges) */
        if (!mem_host_mapped(a0, a0 + a1)) return -LE_NOMEM;
        uint64_t n = (a1 + (uint64_t)lxl_page - 1) / (uint64_t)lxl_page;
        memset((void *)a2, 1, n);
        return 0;
    }
    case 102: return sys_itimer(0, (int)a0, NULL, (struct l_itimerval *)a1);   /* getitimer */
    case 103: return sys_itimer(1, (int)a0, (const struct l_itimerval *)a1, (struct l_itimerval *)a2);   /* setitimer */
    case L_tkill: return sys_kill(me->pid, (int)a1);
    case L_tgkill: return sys_tgkill((long)a0, (long)a1, (int)a2);
    case L_wait4: return sys_wait4((long)a0, (int *)a1, (int)a2, (void *)a3);
    case L_waitid: return sys_waitid((int)a0, (long)a1, (uint8_t *)a2, (int)a3, (void *)a4);
    case L_execve: return sys_execve(L_AT_FDCWD, (const char *)a0, (char *const *)a1, (char *const *)a2);
    case L_execveat: return sys_execve(hdir(a0), (const char *)a1, (char *const *)a2, (char *const *)a3);
    case L_sched_yield: return R(sched_yield());
    case L_sched_getaffinity: return sys_sched_getaffinity(a1, (uint8_t *)a2);
    case L_sched_setaffinity: case L_setpriority: return 0;
    case L_getpriority: return 20;
    case L_prctl:
        if (a0 == 15) return 0;                                  /* PR_SET_NAME */
        if (a0 == 16) { strcpy((char *)a1, "lxl"); return 0; }   /* PR_GET_NAME */
        return -LE_INVAL;
    case L_uname: return sys_uname((struct l_utsname *)a0);
    case L_sysinfo: return sys_sysinfo((struct l_sysinfo *)a0);
    case L_prlimit64: return sys_prlimit((int)a1, (const struct l_rlimit *)a2, (struct l_rlimit *)a3);
    case L_getrlimit: return sys_prlimit((int)a0, NULL, (struct l_rlimit *)a1);
    case L_setrlimit: return 0;
    case L_getrusage: memset((void *)a1, 0, 144); return 0;
    case L_getrandom: return sys_getrandom((uint8_t *)a0, a1);
    case L_clock_gettime: return sys_clock_gettime((int)a0, (struct timespec *)a1);
    case L_clock_getres: { struct timespec *t = (struct timespec *)a1; if (t) { t->tv_sec = 0; t->tv_nsec = 1; } return 0; }
    case L_gettimeofday: return R(gettimeofday((struct timeval *)a0, NULL));
    case L_nanosleep: return R(nanosleep((const struct timespec *)a0, (struct timespec *)a1));
    case L_clock_nanosleep:
        if (a1 & 1) {   /* TIMER_ABSTIME (python's time.sleep): until that time of the clock */
            struct timespec now, rel;
            const struct timespec *at = (const struct timespec *)a2;
            long e = sys_clock_gettime((int)a0, &now);
            if (e) return e;
            long long ns = (long long)(at->tv_sec - now.tv_sec) * 1000000000LL + (at->tv_nsec - now.tv_nsec);
            if (ns <= 0) return 0;
            rel.tv_sec = ns / 1000000000LL;
            rel.tv_nsec = ns % 1000000000LL;
            return R(nanosleep(&rel, NULL));
        }
        return R(nanosleep((const struct timespec *)a2, (struct timespec *)a3));
    case L_ppoll: return sys_ppoll((struct pollfd *)a0, (unsigned)a1, (const struct timespec *)a2);
    case L_setsid: {
        pthread_mutex_lock(&plock);
        me->sid = me->pgid = me->pid;
        me->ctty = NULL;
        pthread_mutex_unlock(&plock);
        return me->pid;
    }
    case L_setpgid: {
        pthread_mutex_lock(&plock);
        struct proc *q = a0 ? proc_by_pid((long)a0) : me;
        if (q && !q->ended) q->pgid = a1 ? (int)a1 : q->pid;
        pthread_mutex_unlock(&plock);
        return q ? 0 : -LE_SRCH;
    }
    case L_getpgid: case L_getsid: {
        pthread_mutex_lock(&plock);
        struct proc *q = a0 ? proc_by_pid((long)a0) : me;
        long v = q ? (nr == L_getpgid ? q->pgid : q->sid) : -LE_SRCH;
        pthread_mutex_unlock(&plock);
        return v;
    }
    case L_statfs: return sys_statfs((const char *)a0, -1, (struct l_statfs *)a1);
    case L_fstatfs: return sys_statfs(NULL, HF(a0), (struct l_statfs *)a1);
    case L_getxattr: case L_lgetxattr: case L_fgetxattr: return -LE_NODATA;   /* no extended attributes */
    case L_listxattr: case L_llistxattr: case L_flistxattr: return 0;
    case L_socket: case L_connect: case L_bind: case L_listen: case L_accept: case L_accept4: case L_getsockname:
    case L_getpeername: case L_setsockopt: case L_getsockopt: case L_sendto: case L_recvfrom: case L_sendmsg:
    case L_recvmsg: case L_sendmmsg: case L_shutdown:
        return net_call(nr, a0, a1, a2, a3, a4, a5);   /* net.c */
    case L_socketpair: {   /* AF_UNIX only; SOCK_STREAM/DGRAM/SEQPACKET are the same numbers */
        if (a0 != 1) return -LE_AFNOSUPPORT;
        int t = (int)a1 & 0xf, sv[2];
        if (socketpair(AF_UNIX, t, 0, sv) != 0) {
            /* macOS has no SOCK_SEQPACKET pairs; Rust's Command uses one to hear back from exec (one 8-byte
             * message or end of file): a stream does the same there */
            if (t != 5 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return lerr(errno);
        }
        for (int i = 0; i < 2; i++) {
            fcntl(sv[i], F_SETFD, FD_CLOEXEC);
            if (a1 & 0x800) fcntl(sv[i], F_SETFL, O_NONBLOCK);   /* SOCK_NONBLOCK */
#ifdef SO_NOSIGPIPE
            int one = 1;
            setsockopt(sv[i], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        }
        long x = fd_add(sv[0], (a1 & 0x80000) != 0, 0);   /* SOCK_CLOEXEC */
        if (x < 0) { close(sv[1]); return x; }
        long y = fd_add(sv[1], (a1 & 0x80000) != 0, 0);
        if (y < 0) { fd_close(x); return y; }
        ((int *)a3)[0] = (int)x;
        ((int *)a3)[1] = (int)y;
        return 0;
    }
    case L_clone: return sys_clone(r, a0, a1, (int *)a2, a3, (int *)a4);
    case L_clone3: return -LE_NOSYS;   /* glibc falls back to clone */
    default: return -LE_NOSYS - 1000;   /* marker: unknown */
    }
}

void lxl_syscall(struct regs *r) {
    guest_leave();
    if (stopped()) quit_thread();   /* the process has ended (or exec'd) */
    long nr = (long)r->x[8];
    sys_in(nr, r->x);
    long ret = dispatch(r, nr, r->x[0], r->x[1], r->x[2], r->x[3], r->x[4], r->x[5]);
    if (stopped()) quit_thread();   /* it ended while this call waited */
    switch (nr) {   /* edge-triggered epoll: the program read or wrote this fd again (events.c) */
    case L_read: case L_readv: case L_recvfrom: case L_recvmsg: case L_accept: case L_accept4: ev_touched(hfd((long)r->x[0]), 0); break;
    case L_write: case L_writev: case L_sendto: case L_sendmsg: case L_sendmmsg: case L_connect: ev_touched(hfd((long)r->x[0]), 1); break;
    }
    sys_out();
    guest_enter();   /* (first: a process that ends after the check below gives its memory back only once this thread
                      * left it, and a signal frame may be written there next) */
    if (stopped()) quit_thread();
    if (ret == -LE_NOSYS - 1000) {
        static uint8_t told[512];
        if (nr < 0 || nr >= 512 || !told[nr]) {
            lxl_log("system call %ld not supported (ENOSYS)", nr);
            if (nr >= 0 && nr < 512) told[nr] = 1;
        }
        ret = -LE_NOSYS;
    }
    if (lxl_trace) lxl_log("[%d] %s(%ld) %#llx %#llx %#llx -> %ld", me->pid, name_of(nr), nr, (unsigned long long)r->x[0],
                           (unsigned long long)r->x[1], (unsigned long long)r->x[2], ret);
    if (ret == -LE_PIPE && (nr == L_write || nr == L_writev || nr == L_pwrite64)) {   /* as on Linux: SIGPIPE too */
        pthread_mutex_lock(&plock);
        post(me, &my_thr, 13);
        pthread_mutex_unlock(&plock);
        end_posted();
        if (stopped()) quit_thread();
    }
    r->x[0] = (uint64_t)ret;
    if ((my_thr.pending | __atomic_load_n(&me->pending, __ATOMIC_SEQ_CST)) & ~my_thr.blocked) deliver(r);
}

/* what every thread of every process is doing (a program that timed out) */
static void dump_threads(void) {
    static const char *const st[] = { "program code", "system call", "held" };
    pthread_mutex_lock(&plock);
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = procs[i];
        if (!p || !p->used) continue;
        lxl_log("process %d (parent %d%s%s): %s", p->pid, p->ppid, p->ended ? ", ended" : "", p->freeze ? ", held by a fork" : "", p->exe);
        for (struct gthr *t = p->threads; t; t = t->next) {
            int s = __atomic_load_n(&t->state, __ATOMIC_SEQ_CST), z = T_GUEST;
            if (s == T_GUEST && __atomic_compare_exchange_n(&t->state, &z, T_HELD, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
                /* where it runs: stopped for a moment by the hold signal, which notes its pc */
                pthread_kill(t->th, HOLD_SIG);
                for (int i = 0; i < 500 && !__atomic_load_n(&t->parked, __ATOMIC_SEQ_CST); i++) nap();
                uint64_t o1 = 0, o2 = 0;
                const char *n1 = code_object_of(t->pc, &o1), *n2 = code_object_of(t->lr, &o2);
                lxl_log("  thread %ld: program code at %#llx (%s+%#llx), lr %#llx (%s+%#llx)", t->tid, (unsigned long long)t->pc,
                        n1 ? n1 : "?", (unsigned long long)o1, (unsigned long long)t->lr, n2 ? n2 : "?", (unsigned long long)o2);
                __atomic_store_n(&t->state, T_GUEST, __ATOMIC_SEQ_CST);
                continue;
            }
            if (s == T_GUEST) lxl_log("  thread %ld: %s%s", t->tid, st[s], t->parked ? " (parked)" : "");
            else if (s == T_HELD) lxl_log("  thread %ld: held at %#llx, last call %s(%ld)", t->tid, (unsigned long long)t->pc, name_of(t->nr), t->nr);
            else lxl_log("  thread %ld: %s%s, last call %s(%ld) %#llx %#llx %#llx", t->tid, st[s], t->parked ? " (parked)" : "",
                         name_of(t->nr), t->nr, (unsigned long long)t->a[0], (unsigned long long)t->a[1], (unsigned long long)t->a[2]);
        }
    }
    pthread_mutex_unlock(&plock);
}

void sys_dump_threads(void) { dump_threads(); }

/* ---- one session after another: lxl_run starts the first process and waits for it ---- */
void sys_begin_program(void) {
    pthread_mutex_lock(&plock);
    init_proc = proc_new(NULL, NULL);
    if (init_proc) {
        init_proc->mm = mm_new();
        for (int g = 0; g < 3; g++) { init_proc->fd[g] = host_dup(g); init_proc->cloexec[g] = 0; }
    }
    pthread_mutex_unlock(&plock);
}

int sys_wait_program(int timeout_s, int *code) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += timeout_s;
    int timed_out = 0;
    pthread_mutex_lock(&plock);
    while (!init_proc->ended) {
        if (timeout_s <= 0) pthread_cond_wait(&pcond, &plock);
        else if (pthread_cond_timedwait(&pcond, &plock, &until) == ETIMEDOUT && !init_proc->ended) { timed_out = 1; break; }
    }
    int st = init_proc->status;
    pthread_mutex_unlock(&plock);
    if (timed_out) {   /* give up on it: its threads stop at their next system call */
        dump_threads();
        proc_end(init_proc, 9);
        *code = -2;
        return -1;
    }
    *code = (st & 0x7f) ? 128 + (st & 0x7f) : (st >> 8) & 255;
    return 0;
}

int sys_release_program(void) {
    /* every process of the session ends; wait (up to 3 s) until no thread runs program code */
    for (int i = 0; i < NPROC; i++) {
        pthread_mutex_lock(&plock);
        struct proc *p = procs[i] && procs[i]->used && !procs[i]->ended ? procs[i] : NULL;
        pthread_mutex_unlock(&plock);
        if (p) proc_end(p, 9);
    }
    for (int i = 0; i < 300 && __atomic_load_n(&in_guest, __ATOMIC_SEQ_CST) > 0; i++) usleep(10000);
    long busy = __atomic_load_n(&in_guest, __ATOMIC_SEQ_CST);
    futex_wake_proc(NULL);   /* threads parked in futex waits stop on their way out */
    pthread_mutex_lock(&plock);
    for (int i = 0; i < NPROC; i++) if (procs[i]) procs[i]->used = 0;
    init_proc = NULL;
    pthread_mutex_unlock(&plock);
    if (busy > 0) {
        lxl_log("%ld thread(s) still running program code: its memory is kept", busy);
        code_reset(0);
        return -1;
    }
    pthread_mutex_lock(&plock);
    for (struct mm *m = mms, *n; m; m = n) { n = m->next; m->released = 1; }
    pthread_mutex_unlock(&plock);
    code_reset(1);   /* code regions one by one first (on iOS a debugger region may refuse a bigger munmap) */
    jit_release_mm(-1);
    uint64_t bytes = mem_release_all();
    if (lxl_trace) lxl_log("gave back %llu MB", (unsigned long long)(bytes >> 20));
    return 0;
}
