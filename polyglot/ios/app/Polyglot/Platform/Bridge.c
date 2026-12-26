/* The app's side of lxl: a check for executable memory, then sessions, programs, terminals. */
#include "Bridge.h"
#include "../../../linux-layer/src/lxl.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <TargetConditionals.h>
#include <mach/mach.h>
#if __has_include(<os/proc.h>) && TARGET_OS_IPHONE
#include <os/proc.h>
#define HAVE_OS_PROC 1
#endif

long pg_footprint_mb(void) {   /* (prepared code memory counts in full: every page of it is touched) */
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) == KERN_SUCCESS ? (long)(vi.phys_footprint >> 20) : -1;
}
long pg_available_mb(void) {
#ifdef HAVE_OS_PROC
    return (long)(os_proc_available_memory() >> 20);
#else
    return -1;
#endif
}

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

int pg_debugger_attached(void) {
    uint32_t flags = 0;
    if (csops(getpid(), 0, &flags, sizeof flags) != 0) return 0;
    return (flags & 0x10000000u) != 0;   /* CS_DEBUGGED */
}

static const uint32_t ret42[2] = { 0x52800540u, 0xD65F03C0u };   /* mov w0, #42 ; ret */
static int call_at(uint8_t *p) { return ((int (*)(void))(uintptr_t)p)(); }

static int try_mprotect(void) {
    uint8_t *p = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 0;
    memcpy(p, ret42, 8);
    if (mprotect(p, 16384, PROT_READ | PROT_EXEC) != 0) { munmap(p, 16384); return 0; }
    __builtin___clear_cache((char *)p, (char *)p + 16384);
    int ok = call_at(p) == 42;
    munmap(p, 16384);
    return ok;
}

int pg_jit_prepare(int allow_debugger_probe, char *msg, size_t msgsz) {
    static int mode = -1;
    if (mode >= 0) { snprintf(msg, msgsz, "ready"); return mode; }
    if (code_init() != 0) { snprintf(msg, msgsz, "this iOS keeps thread data where lxl cannot use it"); return mode = 0; }
#if TARGET_OS_SIMULATOR || TARGET_OS_OSX
    (void)allow_debugger_probe;
    if (try_mprotect()) { snprintf(msg, msgsz, "simulator: plain memory protection"); return mode = 2; }
    snprintf(msg, msgsz, "mprotect to read+exec was refused");
    return mode = 0;
#else
    if (!pg_debugger_attached()) { snprintf(msg, msgsz, "no debugger attached: start Polyglot with JIT (StikDebug)"); return 0; }
    if (allow_debugger_probe) {
        code_set_txm(1);
        uint8_t *rw = NULL, *rx = code_txm_region(NULL, 16384, &rw);
        if (rx) {
            memcpy(rw, ret42, 8);
            __builtin___clear_cache((char *)rx, (char *)rx + 16384);
            if (call_at(rx) == 42) { snprintf(msg, msgsz, "code memory from the debugger (TXM)"); return mode = 1; }
        }
        code_set_txm(0);
    }
    if (try_mprotect()) { snprintf(msg, msgsz, "code memory by mprotect (debugger attached)"); return mode = 2; }
    snprintf(msg, msgsz, "the debugger is attached but gives no code memory (is the StikDebug script assigned?)");
    return 0;   /* (not kept: may be tried again) */
#endif
}

int pg_plan_prepare(const char *plan, char *msg, size_t msgsz) { return lxl_plan_prepare(plan, msg, msgsz); }
void pg_detach(void) { lxl_detach(); }
long pg_missing(void) { return lxl_missing(); }
void pg_plan_save(void) { lxl_plan_save(); }

int pg_session_open(const char *root) { return lxl_session_open(root); }
int pg_mount(const char *guest, const char *host) { return lxl_mount(guest, host); }

static char **split(const char *s, int n) {
    char **v = calloc((size_t)n + 1, sizeof *v);
    for (int i = 0; i < n; i++) { v[i] = (char *)s; s += strlen(s) + 1; }
    return v;
}

long pg_spawn(const char *argv, int argc, const char *env, int envc, const char *cwd, int in, int out, int err, struct lxl_tty *tty) {
    char **a = split(argv, argc), **e = env ? split(env, envc) : NULL;
    struct lxl_spawn s = { .argv = a, .env = e, .cwd = cwd, .fd = { in, out, err }, .tty = tty };
    long pid = lxl_spawn(&s);   /* (copies what it keeps) */
    free(a);
    free(e);
    return pid;
}

int pg_wait(long pid, int timeout_ms, int *code) { return lxl_wait(pid, timeout_ms, code); }
void pg_signal(long pid, int sig) { lxl_signal(pid, sig); }
void pg_dump(void) { lxl_dump(); }
struct lxl_tty *pg_tty_new(int out_fd) { return lxl_tty_new(out_fd); }
void pg_tty_input(struct lxl_tty *t, const void *data, size_t n) { lxl_tty_input(t, data, n); }
void pg_tty_resize(struct lxl_tty *t, int rows, int cols) { lxl_tty_resize(t, rows, cols); }
void pg_tty_close(struct lxl_tty *t) { lxl_tty_close(t); }

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static void (*log_handler)(const char *);
static char *early[200];
static int nearly;

static FILE *log_file;   /* every line also goes here (pg_set_log_file): kept when the app is ended by force */

static void hook(const char *line) {
    pthread_mutex_lock(&log_lock);
    void (*h)(const char *) = log_handler;
    if (!h && nearly < 200) early[nearly++] = strdup(line);
    if (log_file) {   /* with the time of day: shows how long a step stood still */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        struct tm tm;
        localtime_r(&ts.tv_sec, &tm);
        fprintf(log_file, "%02d:%02d:%02d.%03ld %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000, line);
        fflush(log_file);
    }
    pthread_mutex_unlock(&log_lock);
    if (h) h(line);
}

void pg_set_log_file(const char *path) {
    FILE *f = fopen(path, "a");
    pthread_mutex_lock(&log_lock);
    if (log_file) fclose(log_file);
    log_file = f;
    for (int i = 0; f && i < nearly; i++) { fputs(early[i], f); fputc('\n', f); }   /* (lines from before) */
    if (f) fflush(f);
    pthread_mutex_unlock(&log_lock);
}

__attribute__((constructor)) static void install_hook(void) { lxl_log_hook = hook; }

void pg_set_log_handler(void (*handler)(const char *line)) {
    pthread_mutex_lock(&log_lock);
    log_handler = handler;
    int n = nearly;
    char *copy[200];
    memcpy(copy, early, sizeof copy);
    nearly = 0;
    pthread_mutex_unlock(&log_lock);
    for (int i = 0; i < n; i++) { handler(copy[i]); free(copy[i]); }
}
