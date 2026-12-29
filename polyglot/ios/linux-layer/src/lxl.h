/* lxl: runs Linux arm64 programs on macOS/iOS arm64 (and, for testing, on Linux arm64) without a VM.
 * Code is loaded into ordinary memory, every `svc #0` (Linux system call) is replaced by a branch to a
 * stub that calls lxl_syscall(), which does the call with the host's own functions. */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <sys/types.h>

/* Saved by lxl_svc_entry (entry.S), offsets fixed there. x16 and x30 of the program are on the stack just
 * above this frame (pushed by the stub); x[16] and x[30] here are scratch. */
struct regs {
    uint64_t x[31];   /*   0 */
    uint64_t nzcv;    /* 248 */
    uint64_t fpsr;    /* 256 */
    uint64_t fpcr;    /* 264 */
    uint64_t tp;      /* 272: (used by clone: the new thread's thread pointer) */
    uint64_t pad;     /* 280 */
    uint64_t q[64];   /* 288: q0..q31 */
};
_Static_assert(sizeof(struct regs) == 800, "frame size in entry.S");

void lxl_syscall(struct regs *r);                       /* sys.c */
void lxl_svc_entry(void);                               /* entry.S */
_Noreturn void lxl_enter(uint64_t entry, uint64_t sp);  /* entry.S */
_Noreturn void lxl_resume(struct regs *r, uint64_t sp, uint64_t pc);  /* entry.S */

/* main.c */
extern int lxl_trace;
extern int lxl_log_exec;
extern size_t lxl_page;
extern char lxl_exe[4096];          /* program path, as the program sees it */
void lxl_log(const char *fmt, ...);
_Noreturn void lxl_die(const char *fmt, ...);
void lxl_thread_altstack(int on);

/* code.c: making code runnable */
int code_init(void);                 /* once; 0 ok, -1 (logged): this system keeps thread data elsewhere */
void code_set_txm(int on);           /* code memory comes from the debugger (iOS 26+ with TXM) */
int code_txm(void);
uint64_t code_libc_environ(void);   /* where glibc's __environ of the current memory space is, or 0 */
double code_txm_seconds(void);       /* time spent waiting for the debugger in this program */
uint8_t *code_txm_region(uint8_t *at, size_t size, uint8_t **alias);   /* executable region (at: own memory, or NULL)
                                                                         + writable alias, or NULL */
struct code_txm_stats { long regions, brks, reused; uint64_t lo, hi, bytes, pool_size, pool_used; };
void code_txm_stats(struct code_txm_stats *t);
int code_in_arena(const void *p, size_t len);
uint8_t *code_place(size_t len);   /* no-access address space where code can run (below 64 GB on the iPad) */
uint8_t *code_dual_map(uint8_t *at, size_t size, uint8_t **alias);   /* RX at at (or anywhere) + RW alias, in any mode */

/* jit.c: write+exec memory for programs that generate code (the JVM) */
struct lxl_fault { int sig, code; uint64_t addr; uint64_t x[31], sp, pc, pstate; const uint8_t *v; /* q0..q31 or NULL */
                   const char *how; };
uint64_t lxl_ram_bytes(void);              /* sys.c: the machine's memory (sysinfo, /proc/meminfo) */
int lxl_fault_hook(struct lxl_fault *f);   /* jit.c: faults lxl handles itself (resume trap, JIT stores); 1: f changed */
void lxl_fault_entry(void);                /* entry.S: x0 = fault record on the host stack -> sys_fault */
_Noreturn void sys_fault(struct lxl_fault *f, struct regs *g);   /* sys.c: the program's handler, or it ends */
_Noreturn void lxl_resume_exact(struct regs *r, uint64_t sp, uint64_t pc);   /* entry.S: every register */
extern char lxl_resume_trap[];
uint64_t jit_map(uint64_t addr, size_t len, int fixed, int grow);   /* 0: failed; grow: a commit (jit.c GROW) */
int jit_write(uint64_t ea, const void *data, size_t n);
void jit_top_sites(void);
int code_patch_store(uint64_t pc, uint32_t w, int owner);   /* code.c: a store site into JIT memory -> a stub */
long code_store_sites(void);
void jit_note_reservation(uint64_t lo, uint64_t len);   /* jit.c: code cache reservations kept across programs */
uint64_t jit_take_reservation(uint64_t len);
int jit_kept_overlaps(uint64_t lo, uint64_t hi);
void jit_keep_stats(long *kept, long *taken, long *spared);
int code_store_original(uint64_t pc, uint32_t *insn);   /* a patched store place: its instruction */
long code_x18_scan(const uint8_t *lo, const uint8_t *hi, int show);   /* LXL_STATS: where the stores into JIT memory came from */
int jit_overlaps(uint64_t lo, uint64_t hi);
int jit_unmap(uint64_t lo, uint64_t hi, uint64_t (*holes)[2], int max, int spare);   /* holes: the rest, to unmap */
int jit_covers(uint64_t lo, uint64_t hi);
int jit_holes(uint64_t lo, uint64_t hi, uint64_t (*holes)[2], int max);   /* the parts that are not JIT memory */
void jit_release_mm(int owner);                            /* -1: all */
int jit_fault(struct lxl_fault *f);                        /* 1: a store into a JIT region, done */
void jit_stats(long *stores, long *zva, long *regions, long *recommits, uint64_t *bytes);
int code_map_file(uint8_t *addr, size_t mlen, int fd, uint64_t off, size_t filelen, const char *name, int prot);
void code_reset(int release);         /* session ended: everything */
void code_release_mm(int owner);     /* one memory space is given back */
void lxl_set_guest_tp(uint64_t v);   /* the program's thread pointer (TPIDR_EL0 as it sees it), this thread */
uint64_t lxl_get_guest_tp(void);
void lxl_set_guest_x18(uint64_t v);  /* the program's x18, this thread */
uint64_t lxl_get_guest_x18(void);
void code_stats(long *svc, long *tp, long *x18, long *x18_skipped);
int code_patch(uint8_t *file0, uint64_t flo, uint64_t fhi, int fd, const char *name);
int code_protect(void *addr, size_t len, int prot);   /* mprotect that knows about code memory */
void code_pool(uint8_t *lo, size_t size, int down);   /* reserved memory for stubs (around a loaded image) */
uint8_t *code_reserve(void *hint, size_t len, int fd);
/* the code plan (TXM; code.c): what earlier launches used, prepared at launch; then the debugger is let go */
int code_plan_prepare(const char *path, char *msg, size_t msgsz);   /* debugger regions made, -1: some failed */
void code_plan_save(int force);      /* (done as programs end, at most every 2 s; force: now) */
void code_detach(void);              /* lets the debugger go: no new code memory from now on */
int code_detached(void);
long code_missing(void);             /* loads since then that found no prepared code memory */
long code_launch(void);              /* this launch's number in the plan */
void code_fit_stats(long *fitted, long *missed);
size_t code_image_len(int fd);
int code_resv_fits(int fd, size_t len);   /* len: what ld.so reserves for fd's image? */   /* what ld.so maps of an ELF file at once (0: not one) */
void code_new_file(const char *host);   /* a file renamed into place (ELF: maybe prepared next launch) */
void code_closing(int fd);              /* a host fd being closed (written ELF files, as above) */
void jit_trim_reservations(uint64_t lo, uint64_t hi);
int jit_learning_at(uint64_t pc);                       /* plain memory of a learning reservation: code there ends it */   /* a munmap with no JIT memory in it */
void code_missed(void);   /* a JIT commit found no code memory (counted by code_missing) */
void code_loading(const char *gpath);   /* this thread starts gpath (what it needs, should code memory be missing) */
void jit_plan_write(FILE *f);        /* jit.c: its part of the plan */
void jit_plan_line(const char *line, int launch);
int jit_plan_count(uint64_t size);
int jit_plan_prepare(long *nregions, uint64_t *bytes);
void lxl_crash_report(int sig, uint64_t addr, uint64_t pc, uint64_t lr, uint64_t sp, const uint64_t *x, const char *how);
void lxl_catch_thread(uint64_t host_sp);   /* Apple: this thread's faults go to lxl first (0: no longer) */
void lxl_catch_probe(const void *lo, const void *hi);   /* a fault in [lo, hi) returns ~0 to the caller; NULL: stop */
long lxl_caught(void);                     /* faults caught that way */
int code_in_span(const void *p, size_t len);         /* TXM: inside a library span that is kept */
int code_overlaps_arena(const void *p, size_t len);
int code_map_around(void *p, size_t len, int prot, int flags, int fd, uint64_t off);   /* mmap FIXED, skipping code regions */        /* PROT_NONE space for an image with stub pools around it */
long code_count(void);
void code_mark(uint64_t lo, uint64_t hi);            /* [lo, hi) is patched code */
long lxl_read_all(int fd, uint8_t *dst, size_t len, off_t off);   /* sys.c: pread until len or EOF */
void code_note_object(const char *name, uint64_t lo, uint64_t hi);
const char *code_object_of(uint64_t addr, uint64_t *off);
void code_log_stub(uint64_t pc);   /* a crash in a stub: its instructions */

/* mem.c: memory the program mapped, given back when it ends */
void mem_track(uint64_t lo, uint64_t hi);                 /* (not saved by fork) */
void mem_track_rw(uint64_t lo, uint64_t hi, int save);    /* save: private writable memory */
void mem_track_arena(uint64_t lo, uint64_t hi, int save); /* data in TXM code memory: saved by fork, never given back */
void mem_set_save(uint64_t lo, uint64_t hi, int save);    /* after mprotect */
void mem_untrack(uint64_t lo, uint64_t hi);
int mem_range_of(uint64_t a, uint64_t *lo, uint64_t *hi);
int mem_host_mapped(uint64_t lo, uint64_t hi);   /* all of it mapped in the host (mincore's ENOMEM) */
uint64_t mem_host_none_until(uint64_t lo, uint64_t hi);   /* end of the no-access mapping from lo (or hi) */
uint64_t mem_release(int owner);   /* -1: all */
uint64_t mem_release_all(void);
struct mem_snap;   /* fork: a copy of a memory space's writable memory (minus skip windows, pairs lo, hi) */
struct mem_snap *mem_snapshot(int owner, const uint64_t *skip, int nskip, uint64_t limit);   /* NULL: over limit */
void mem_restore(struct mem_snap *s);
void mem_restore_keep(struct mem_snap *s, const uint64_t *keep, int nkeep);   /* except these lo/hi pairs */
uint64_t mem_snap_bytes(struct mem_snap *s);
void mem_snap_free(struct mem_snap *s);

/* running a program (main.c); several can run one after another in one process */
struct lxl_run_opts {
    const char *root;     /* directory used as / (NULL: the host's /) */
    const char *cwd;      /* working directory inside it (NULL: / with a root, else the current one) */
    char **argv;          /* program and arguments; argv[0] is looked up in PATH */
    char **env;           /* extra K=V, NULL-terminated, or NULL */
    int trace;            /* log every system call */
    int timeout_s;        /* 0: none */
};
int lxl_run(const struct lxl_run_opts *o);

/* the app's way (Polyglot for iOS): one session for the app's life, many programs at once, each started on its own
 * with its own stdin/stdout/stderr (host fds, or a terminal). Not together with lxl_run in one process. */
int lxl_session_open(const char *root);     /* once: 0 ok, -1 failed (logged) */
int lxl_mount(const char *guest, const char *host);   /* host directory seen as guest path (before programs run) */
struct lxl_spawn {
    char **argv;          /* program and arguments (argv[0]: looked up in PATH unless it has a /) */
    char **env;           /* the whole environment, K=V, NULL-terminated (NULL: lxl's default) */
    const char *cwd;      /* working directory inside the root */
    int fd[3];            /* host fds for 0, 1, 2 (duplicated; -1: /dev/null); ignored where tty is set */
    struct lxl_tty *tty;  /* run on this terminal (fds 0-2, controlling terminal, its foreground group) */
};
long lxl_spawn(const struct lxl_spawn *s);   /* its pid, or -1 (logged); it is a new session and process group */
int lxl_wait(long pid, int timeout_ms, int *code);   /* 0: ended (code: exit status, 128+n: signal n), 1: still runs
                                                         after timeout_ms (-1: wait for ever), -1: unknown pid */
void lxl_signal(long pid, int sig);          /* sig to every process of what pid started (9: stop it for sure) */
void lxl_dump(void);                         /* lxl_log: every process and where each thread is (a hang, before stopping it) */
/* iOS 26+ (TXM): code memory comes from the debugger, which answers only for a while after it attached. Right after
 * lxl_session_open, while it is fresh: lxl_plan_prepare (everything the plan at path says earlier launches used;
 * the plan is kept up to date there), then lxl_detach. After that programs get only prepared code memory; one that
 * finds none fails and is noted for the next launch (lxl_missing counts them: the app asks for a relaunch). */
int lxl_plan_prepare(const char *path, char *msg, size_t msgsz);   /* regions made; -1: some could not be */
void lxl_detach(void);
long lxl_missing(void);
void lxl_plan_save(void);                    /* now (it is also saved as programs end) */
struct lxl_tty *lxl_tty_new(int out_fd);     /* a terminal; what programs write (and echo) goes to out_fd */
int lxl_tty_fd(struct lxl_tty *t);
void lxl_tty_input(struct lxl_tty *t, const void *data, size_t n);   /* typed (^C: SIGINT to the foreground group) */
void lxl_tty_resize(struct lxl_tty *t, int rows, int cols);
void lxl_tty_set_session(struct lxl_tty *t, long sid);
void lxl_tty_close(struct lxl_tty *t);       /* hang up; t must not be used afterwards */
extern void (*lxl_log_hook)(const char *line);   /* also gets every lxl_log line (no "lxl: ", no newline) */   /* exit code; 128+n: killed by signal n; -1: did not start; -2: timed out */

/* sys.c: one program at a time */
void sys_begin_program(void);
int sys_wait_program(int timeout_s, int *code);   /* 0 ended, -1 timed out */
int sys_release_program(void);                     /* 0: all its memory given back, -1: threads still running */
void sys_program_thread_start(uint64_t host_sp);   /* this thread now runs the program */
_Noreturn void sys_program_fail(int code);         /* end the program from one of its threads */
int sys_is_program_thread(void);
int sys_mm_id(void);                               /* memory space of this thread's process (0: none) */
char *sys_cwd(void);                               /* its working directory */
void sys_guest_enter(void);                           /* this thread is about to run program code */
long sys_lerr(int e);                                 /* host errno -> -Linux errno */
long sys_fd_add(int h, int cloexec);                  /* takes host fd h: the program's new fd */
long ev_call(long nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);   /* events.c: epoll, eventfd */
int ev_owns(int h);                                   /* h is an eventfd: read/write go to ev_read/ev_write */
long ev_read(int h, void *buf, size_t n);
long ev_write(int h, const void *buf, size_t n);
void ev_dup(int from, int to);                        /* host fd from was duplicated as to */
void ev_forget(int h);                                /* host fd h is about to be closed */
void ev_touched(int h, int out);                      /* the program read (0) or wrote (1) h */
void ev_set_nonblock(int h, int on);
int ev_obj_new_ext(void *ext, void (*free_ext)(void *), int *wr);   /* an emulated file of another kind (tty.c) */
void *ev_obj_ext(int h);
struct lxl_tty;                                       /* tty.c: terminals */
struct lxl_tty *tty_of(int h);                        /* the terminal behind host fd h, or NULL */
long tty_read(struct lxl_tty *t, int h, void *buf, size_t n);
long tty_write(struct lxl_tty *t, const void *buf, size_t n);
long tty_ioctl(struct lxl_tty *t, unsigned long req, void *arg);
int tty_dup(struct lxl_tty *t);
void sys_signal_group(long id, int sig, int session);   /* sig to process group id (session: to session id) */
int sys_group_alive(long pgid);
int sys_signal_pending(void);                         /* this thread has a signal to take (or its process ended) */
void *sys_ctty(void);
void sys_set_ctty(void *t);
long sys_my_pgid(void);
long sys_my_sid(void);
long sys_spawn_proc(const int fd[3], const char *cwd, const char *exe, void *ctty);
int sys_spawn_thread_start(long pid, uint64_t host_sp);
int sys_spawn_wait(long pid, int timeout_ms, int *code);
void sys_dump_threads(void);
int sys_log_fd(void);                                 /* where lxl_log writes for this thread (its program's stderr) */
long net_call(long nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);   /* net.c: sockets */
int sys_host_fd(int g);                               /* the host fd behind the program's fd g, -1: none */
_Noreturn void lxl_exec_image(const char *prog, int argc, char **argv, int envc, char **envp);   /* main.c */
uint64_t lxl_host_stack(void);
_Noreturn void lxl_crash_exit(int sig);

/* path.c: paths as the program sees them, inside the root directory */
extern char lxl_root[4096];
extern char lxl_cwd[4096];          /* the first process's working directory */
int path_host(int dirfd, const char *gpath, char *out, size_t outsz, int follow_last);
int path_guest_of_host(const char *host, char *out, size_t outsz);

static inline uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static inline uint64_t round_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }
