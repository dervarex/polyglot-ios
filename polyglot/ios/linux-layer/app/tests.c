/* The iPad test run: what the device allows (JIT ways), then Linux programs through lxl. Each step is written
 * to a state file before it starts and after it ends, so a step that killed the app is known (and skipped) at
 * the next launch. Results go to say() as short lines, meant to be copied back. Also runs as a command-line
 * program (tests-cli.c) on Linux (qemu) and macOS. */
#ifndef __APPLE__
#define _GNU_SOURCE   /* nftw */
#endif
#include "tests.h"
#include "untar.h"
#include "../src/lxl.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#if __has_include(<os/proc.h>) && TARGET_OS_IPHONE
#include <os/proc.h>
#define HAVE_OS_PROC 1
#endif
extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#endif

#ifndef LXL_BUILD
#define LXL_BUILD "dev"
#endif

static struct tests_env *E;
static char state_path[4096], rootfs[2048], outdir[2048];
static char crashed[64][64];
static int ncrashed;

static void say(const char *fmt, ...) {
    char b[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    E->say(b);
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static long footprint_mb(void) {
#ifdef __APPLE__
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) == KERN_SUCCESS) return (long)(vi.phys_footprint >> 20);
    return -1;
#else
    long pages = 0, res = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0; fclose(f); }
    return res * (long)sysconf(_SC_PAGESIZE) >> 20;
#endif
}

static long va_mb(void) {   /* address space in use */
#ifdef __APPLE__
    task_vm_info_data_t vi;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) == KERN_SUCCESS) return (long)(vi.virtual_size >> 20);
    return -1;
#else
    long pages = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%ld", &pages) != 1) pages = 0; fclose(f); }
    return pages * (long)sysconf(_SC_PAGESIZE) >> 20;
#endif
}

static long available_mb(void) {
#ifdef HAVE_OS_PROC
    return (long)(os_proc_available_memory() >> 20);
#else
    return -1;
#endif
}

/* ---- step markers ---- */
static void mark(const char *what, const char *key) {
    int fd = open(state_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char line[256];
    int n = snprintf(line, sizeof line, "%s %s\n", what, key);
    (void)!write(fd, line, (size_t)n);
    fsync(fd);
    close(fd);
}

static void load_state(void) {
    ncrashed = 0;
    FILE *f = fopen(state_path, "r");
    if (!f) return;
    char started[256][64];
    int ns = 0;
    char what[16], key[64];
    while (fscanf(f, "%15s %63s", what, key) == 2) {
        if (!strcmp(what, "start") && ns < 256) snprintf(started[ns++], 64, "%s", key);
        else if (!strcmp(what, "done"))
            for (int i = 0; i < ns; i++) if (!strcmp(started[i], key)) started[i][0] = 0;
    }
    fclose(f);
    for (int i = 0; i < ns && ncrashed < 64; i++)
        if (started[i][0]) snprintf(crashed[ncrashed++], 64, "%.63s", started[i]);
    unlink(state_path);   /* this launch writes its own; crashes from last time are remembered here */
    for (int i = 0; i < ncrashed; i++) { mark("start", crashed[i]); mark("crashed", crashed[i]); }
}

static int crashed_before(const char *key) {
    for (int i = 0; i < ncrashed; i++) if (!strcmp(crashed[i], key)) return 1;
    return 0;
}

static int begin(const char *key) {   /* 0: skip it */
    const char *only = getenv("LXL_TESTS_ONLY");   /* (tests-cli: "key,key,..." runs just these Linux programs) */
    if (only && strncmp(key, "jit", 3) && strcmp(key, "tsd") && strcmp(key, "extract")) {
        size_t n = strlen(key);
        const char *f = only;
        while ((f = strstr(f, key)) && ((f != only && f[-1] != ',') || (f[n] && f[n] != ','))) f += n;
        if (!f) return 0;
    }
    if (crashed_before(key)) {
        say("SKIP %s: it ended the app last time (Reset to try again)", key);
        return 0;
    }
    mark("start", key);
    return 1;
}
static void end(const char *key) { mark("done", key); }

/* ---- device ---- */
static int debugger_attached(void) {
#ifdef __APPLE__
    uint32_t flags = 0;
    if (csops(getpid(), 0, &flags, sizeof flags) != 0) return 0;
    return (flags & 0x10000000u) != 0;   /* CS_DEBUGGED */
#else
    return 0;
#endif
}

static void info(void) {
    struct utsname u;
    uname(&u);
    say("lxl iPad test, build %s", LXL_BUILD);
#ifdef __APPLE__
    char model[64] = "?", os[64] = "?";
    size_t n = sizeof model;
    sysctlbyname("hw.machine", model, &n, NULL, 0);
    n = sizeof os;
    sysctlbyname("kern.osproductversion", os, &n, NULL, 0);
    uint64_t mem = 0;
    n = sizeof mem;
    sysctlbyname("hw.memsize", &mem, &n, NULL, 0);
    uint32_t flags = 0;
    csops(getpid(), 0, &flags, sizeof flags);
    say("device %s, OS %s, Darwin %s, %ld CPUs, %llu MB RAM, page %ld",
        model, os, u.release, sysconf(_SC_NPROCESSORS_ONLN), (unsigned long long)(mem >> 20), (long)getpagesize());
    struct kinfo_proc kp;
    size_t kn = sizeof kp;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    int traced = sysctl(mib, 4, &kp, &kn, NULL, 0) == 0 && kn ? (kp.kp_proc.p_flag & 0x800) != 0 : -1;
    say("code signing flags %#x (debugger attached: %s, traced: %d), LiveContainer: %s",
        flags, debugger_attached() ? "yes" : "no", traced, getenv("LC_HOME_PATH") ? "yes" : "no");
#else
    say("%s %s %s, %ld CPUs, page %ld", u.sysname, u.release, u.machine, sysconf(_SC_NPROCESSORS_ONLN), (long)getpagesize());
#endif
    say("memory: footprint %ld MB, available %ld MB, address space %ld MB", footprint_mb(), available_mb(), va_mb());
}

/* ---- ways to get executable memory ---- */
static const uint32_t ret42[2] = { 0x52800540u, 0xD65F03C0u };   /* mov w0, #42 ; ret */

static int call_at(uint8_t *p) { return ((int (*)(void))(uintptr_t)p)(); }

static int try_debugger_region(void) {
    double t0 = now();
    uint8_t *rw, *rx = code_txm_region(NULL, 1u << 20, &rw);
    double t = now() - t0;
    if (!rx) { say("FAIL jit-debugger: no code memory from the debugger (%.2f s)", t); return 0; }
    say("     jit-debugger: 1 MB at %p (writable at %p) in %.2f s", rx, rw, t);
    memcpy(rw, ret42, 8);
    memcpy(rw + (1u << 20) - 16384, ret42, 8);
    __builtin___clear_cache((char *)rx, (char *)rx + (1u << 20));
    int a = call_at(rx), b = call_at(rx + (1u << 20) - 16384);
    say("%s jit-debugger: code written through the alias returned %d and %d (want 42)", a == 42 && b == 42 ? "ok  " : "FAIL", a, b);
    /* can ordinary memory replace part of a debugger region? (lxl 7f3f5ac put library data there: EPERM on iOS) */
    void *m = mmap(rx + (1u << 20) - 16384, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    say("     jit-debugger: ordinary memory over the region's last page: %s", m == MAP_FAILED ? strerror(errno) : "allowed");
    return a == 42 && b == 42;
}

/* what lxl does now: its own reservation, a part of it made read+exec and prepared there, data around it */
static int try_region_at(void) {
    size_t q = 256u << 10;
    uint8_t *res = mmap(NULL, 4 * q, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (res == MAP_FAILED) { say("FAIL jit-at: reservation: %s", strerror(errno)); return 0; }
    double t0 = now();
    uint8_t *rw, *rx = code_txm_region(res + q, q, &rw);
    double t = now() - t0;
    if (!rx) { say("FAIL jit-at: the debugger did not prepare %p (%.2f s; see lxl lines)", res + q, t); return 0; }
    memcpy(rw, ret42, 8);
    memcpy(rw + q - 16384, ret42, 8);
    __builtin___clear_cache((char *)rx, (char *)rx + q);
    int a = call_at(rx), b = call_at(rx + q - 16384);
    void *before = mmap(res, q, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    void *after = mmap(res + 2 * q, q, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    int data = before != MAP_FAILED && after != MAP_FAILED;
    if (data) { memset(before, 1, q); memset(after, 2, q); }
    int ok = rx == res + q && a == 42 && b == 42 && data;
    say("%s jit-at: prepared at %p (asked %p) in %.2f s, returned %d and %d (want 42), data next to it: %s",
        ok ? "ok  " : "FAIL", rx, res + q, t, a, b, data ? "ok" : strerror(errno));
    return ok;
}

/* code memory far up (the third rustc of build f371a9e got its library at 0x70_0000_0000 and died on its first
 * instruction there); last in the run: if the debugger hangs on it, nothing else is lost */
static void try_high(void) {
    size_t q = 256u << 10;
    uint8_t *res = mmap((void *)0x7000000000ull, 4 * q, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (res == MAP_FAILED) { say("     jit-high: no reservation: %s", strerror(errno)); return; }
    if ((uint64_t)(uintptr_t)res < 0x1000000000ull) { say("     jit-high: got %p, not a high address; not tested", res); return; }
    double t0 = now();
    uint8_t *rw, *rx = code_txm_region(res + q, q, &rw);
    if (!rx) { say("FAIL jit-high: the debugger did not prepare %p (see lxl lines)", res + q); return; }
    memcpy(rw, ret42, 8);
    __builtin___clear_cache((char *)rx, (char *)rx + q);
    lxl_catch_probe(rx, rx + q);   /* a fault there comes back as -1 (instead of reaching the debugger) */
    int a = call_at(rx);
    lxl_catch_probe(NULL, NULL);
    /* known on the iPad (2026-12-24): code above 64 GB faults even when prepared; lxl keeps code below that.
     * A note either way, so that a change shows up without making the run look failed */
    if (a == 42) say("NOTE jit-high: code at %p ran (returned 42): high addresses work now, %.2f s", rx, now() - t0);
    else if (a == -1) say("     jit-high: code at %p faulted, as known (lxl keeps code below 64 GB)", rx);
    else say("FAIL jit-high: code at %p returned %d (want 42, or -1 if it faulted)", rx, a);
}

__attribute__((unused)) static void debugger_speed(void) {
    double t0 = now();
    uint8_t *rw, *rx = code_txm_region(NULL, 64u << 20, &rw);
    double t = now() - t0;
    if (!rx) { say("FAIL jit-speed: 64 MB not given (%.2f s)", t); return; }
    say("ok   jit-speed: 64 MB of code memory in %.2f s (%.0f MB/s); footprint now %ld MB", t, 64 / (t > 0 ? t : 1e-9), footprint_mb());
#ifdef __APPLE__
    vm_deallocate(mach_task_self(), (vm_address_t)rw, 64u << 20);
#else
    munmap(rw, 64u << 20);
#endif
    munmap(rx, 64u << 20);
}

static int try_mprotect(void) {
    uint8_t *p = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { say("FAIL jit-mprotect: mmap %s", strerror(errno)); return 0; }
    memcpy(p, ret42, 8);
    if (mprotect(p, 16384, PROT_READ | PROT_EXEC) != 0) { say("FAIL jit-mprotect: mprotect RX: %s", strerror(errno)); return 0; }
    __builtin___clear_cache((char *)p, (char *)p + 16384);
    int a = call_at(p);
    say("%s jit-mprotect: written then made read+exec, returned %d (want 42)", a == 42 ? "ok  " : "FAIL", a);
    return a == 42;
}

static void try_map_jit(void) {
#ifdef MAP_JIT
    void *p = mmap(NULL, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) say("     jit-mapjit: MAP_JIT refused (%s)", strerror(errno));
    else { say("     jit-mapjit: MAP_JIT allowed"); munmap(p, 16384); }
#endif
}

/* ---- the Linux root ---- */
static int rm_one(const char *p, const struct stat *s, int flag, struct FTW *f) {
    (void)s; (void)flag; (void)f;
    remove(p);
    return 0;
}

static int prepare_root(void) {
    char tgz[4096], done_path[4096], want[128], have[128] = "";
    snprintf(tgz, sizeof tgz, "%s/rootfs.tar.gz", E->bundle);
    snprintf(done_path, sizeof done_path, "%s/.lxl-complete", rootfs);
    struct stat st;
    if (stat(tgz, &st) != 0) { say("FAIL extract: %s missing", tgz); return 0; }
    snprintf(want, sizeof want, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    FILE *f = fopen(done_path, "r");
    if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
    if (!strcmp(have, want)) { say("ok   extract: Linux root already there"); return 1; }
    if (!begin("extract")) return 0;
    nftw(rootfs, rm_one, 64, FTW_DEPTH | FTW_PHYS);
    double t0 = now();
    struct untar_stats us;
    char err[512] = "";
    int r = untar_gz(tgz, rootfs, &us, err, sizeof err);
    double t = now() - t0;
    if (r != 0) { say("FAIL extract: %s", err); end("extract"); return 0; }
    mkdir(outdir, 0755);
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s/tmp", rootfs);
    mkdir(tmp, 01777);
    f = fopen(done_path, "w");
    if (f) { fputs(want, f); fclose(f); }
    say("ok   extract: %ld files, %llu MB in %.1f s", us.files, us.bytes >> 20, t);
    end("extract");
    return 1;
}

/* ---- Linux programs ---- */
enum check { OUT_HAS, FILE_EXISTS, EXIT_IS };

static int file_has(const char *path, const char *needle) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[4096];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) found = strstr(line, needle) != NULL;
    fclose(f);
    return found;
}

static void show_lines(const char *path, int tail, int lxl_only) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    static char lines[64][300];
    int n = 0, total = 0;
    char line[300];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (lxl_only) {
            if (!strncmp(line, "lxl: exit", 9) || !strncmp(line, "lxl: waited", 11) || !strncmp(line, "lxl: timed out", 14) ||
                !strncmp(line, "lxl: program crashed", 20) || strstr(line, "still running") || strstr(line, "given back") ||
                strstr(line, "debugger is gone") || strstr(line, "debugger answered") || strstr(line, "for the debugger:"))
                say("       %s", line);
            continue;
        }
        snprintf(lines[n % 64], sizeof lines[0], "%s", line);
        n++;
        total++;
    }
    fclose(f);
    if (lxl_only) return;
    int start = total > tail ? total - tail : 0;
    for (int i = start; i < total; i++) say("     | %s", lines[i % 64]);
}

static const char *run_cwd;   /* working directory of the next programs (NULL: /) */
static char **run_env;        /* their extra K=V (NULL: none) */

static void program(const char *key, int timeout, enum check how, const char *arg, int want_exit, const char *const *argv) {
    if (!begin(key)) return;
    const char *cap = getenv("LXL_TESTS_MAX_S");   /* (the Mac CI: it is fast there) */
    if (cap && atoi(cap) > 0 && timeout > atoi(cap)) timeout = atoi(cap);
    char out[4096];
    snprintf(out, sizeof out, "%s/%s.txt", outdir, key);
    if (how == FILE_EXISTS) {
        char p[4096];
        snprintf(p, sizeof p, "%s%s", rootfs, arg);
        unlink(p);
    }
    fflush(stdout);
    fflush(stderr);
    int s1 = dup(1), s2 = dup(2);
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    long m0 = footprint_mb();
    double t0 = now();
    struct lxl_run_opts o = { .root = rootfs, .cwd = run_cwd, .env = run_env, .argv = (char **)argv, .timeout_s = timeout };
    int code = lxl_run(&o);
    double t = now() - t0;
    fflush(stdout);
    fflush(stderr);
    dup2(s1, 1);
    dup2(s2, 2);
    close(s1);
    close(s2);
    int ok = code == want_exit;
    if (ok && how == OUT_HAS) ok = file_has(out, arg);
    if (ok && how == FILE_EXISTS) {
        char p[4096];
        struct stat st;
        snprintf(p, sizeof p, "%s%s", rootfs, arg);
        ok = stat(p, &st) == 0 && st.st_size > 0;
    }
    say("%s %s: exit %d (want %d), %.2f s, footprint %ld -> %ld MB, address space %ld MB", ok ? "ok  " : "FAIL", key, code,
        want_exit, t, m0, footprint_mb(), va_mb());
    show_lines(out, 0, 1);
    if (!ok) show_lines(out, 24, 0);
    end(key);
}

void tests_reset(const char *docs) {
    char p[4096];
    snprintf(p, sizeof p, "%s/lxl-state.txt", docs);
    unlink(p);
}

void tests_run(struct tests_env *env) {
    E = env;
    snprintf(state_path, sizeof state_path, "%s/lxl-state.txt", env->docs);
    snprintf(rootfs, sizeof rootfs, "%s/rootfs", env->docs);
    snprintf(outdir, sizeof outdir, "%s/out", env->docs);
    mkdir(outdir, 0755);
    signal(SIGPIPE, SIG_IGN);
    setenv("LXL_STATS", "1", 1);
    load_state();
    info();
    for (int i = 0; i < ncrashed; i++) say("NOTE last launch ended during step %s", crashed[i]);

    if (begin("tsd")) {
        int ok = code_init() == 0;
        say("%s tsd: per-thread slots for the thread pointer and x18%s", ok ? "ok  " : "FAIL", ok ? "" : " (see lxl lines)");
        end("tsd");
        if (!ok) return;
    }

    /* executable memory: the debugger's way (iOS 26+ with TXM), else write + mprotect */
    int mode = 0;   /* 1 debugger regions, 2 plain */
    int fake = getenv("LXL_FAKE_TXM") != NULL;
    if (debugger_attached() || fake) {
        code_set_txm(1);
        if (begin("jit-debugger")) {
            if (try_debugger_region()) mode = 1;
            end("jit-debugger");
        }
        if (mode == 1) {   /* (skipped because it ended the app before: no Linux programs either) */
            if (begin("jit-at")) { if (!try_region_at()) mode = 0; end("jit-at"); }
            else mode = 0;
        }
        if (crashed_before("jit-debugger"))
            say("NOTE jit-debugger ended the app last time: the debugger did not answer brk #0xf00d "
                "(is the universal.js script assigned to this app in LiveContainer?)");
        /* (no speed test any more: iOS never gives a region's address range back; known: ~480 MB/s) */
        if (mode != 1) code_set_txm(0);
    } else {
        say("NOTE no debugger attached: start the app with JIT (StikDebug) for the code memory tests");
    }
    if (mode == 0) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
        if (debugger_attached() && begin("jit-mprotect")) { if (try_mprotect()) mode = 2; end("jit-mprotect"); }
#else
        if (begin("jit-mprotect")) { if (try_mprotect()) mode = 2; end("jit-mprotect"); }
#endif
    }
    if (begin("jit-mapjit")) { try_map_jit(); end("jit-mapjit"); }
    if (mode == 0) { say("STOP no way to run generated code here, so no Linux programs"); return; }
    say("     code memory: %s", mode == 1 ? "debugger-prepared regions + writable alias" : "write, then mprotect read+exec");

    if (!prepare_root()) return;

    static const char *const hello[] = { "/root/hello", "a", "b", NULL };
    static const char *const threads[] = { "/root/threads", NULL };
    static const char *const ls[] = { "ls", "-la", "/usr", NULL };
    static const char *const rv[] = { "/opt/rust/bin/rustc", "--version", NULL };
    static const char *const ro[] = { "/opt/rust/bin/rustc", "--emit=obj", "-o", "/tmp/main.o", "/root/hello-rs/main.rs", NULL };
    static const char *const rO[] = { "/opt/rust/bin/rustc", "-O", "--emit=obj", "-o", "/tmp/main-O.o", "/root/hello-rs/main.rs", NULL };
    static const char *const r2[] = { "/opt/rust/bin/rustc", "--emit=obj", "-o", "/tmp/again.o", "/root/hello-rs/main.rs", NULL };
    static const char *const crash[] = { "/root/crash", NULL };
    static const char *const spawn[] = { "/root/spawn", NULL };
    static const char *const rl[] = { "/opt/rust/bin/rustc", "-o", "/tmp/hello-rs", "/root/hello-rs/main.rs", NULL };
    static const char *const rlO[] = { "/opt/rust/bin/rustc", "-O", "-o", "/tmp/hello-rs-O", "/root/hello-rs/main.rs", NULL };
    static const char *const hr[] = { "/tmp/hello-rs", NULL };
    static const char *const hrO[] = { "/tmp/hello-rs-O", NULL };
    program("hello", 60, OUT_HAS, "done", 3, hello);
    program("threads", 120, OUT_HAS, ": ok", 0, threads);
    program("ls", 60, OUT_HAS, "share", 0, ls);
    program("rustc-version", 600, OUT_HAS, "rustc 1.", 0, rv);
    program("rustc-obj", 900, FILE_EXISTS, "/tmp/main.o", 0, ro);
    program("rustc-obj-O", 900, FILE_EXISTS, "/tmp/main-O.o", 0, rO);
    program("rustc-obj-again", 900, FILE_EXISTS, "/tmp/again.o", 0, r2);
    /* processes: posix_spawn, fork, vfork, execve, a script, a shell pipeline */
    program("spawn", 120, OUT_HAS, "spawn: ok", 0, spawn);
    /* fork + exec from 4 threads at once while 2 others start and join threads (what cargo does, harder) */
    static const char *const fstress[] = { "/root/forkstress", NULL };
    program("forkstress", 300, OUT_HAS, "forkstress: ok", 0, fstress);
    /* small tests that broke rustup/cargo/rustc 1.101 (also in ci/macos.sh): every x18 form lxl rewrites (Apple
       clears the real register, so this is where they count), fork while a thread waits in epoll_wait,
       edge-triggered epoll read from another thread */
    static const char *const x18t[] = { "/root/x18", NULL };
    program("x18", 60, OUT_HAS, "x18: ok", 0, x18t);
    static const char *const fept[] = { "/root/forkepoll", NULL };
    program("forkepoll", 60, OUT_HAS, "forkepoll: ok", 0, fept);
    static const char *const eett[] = { "/root/epollet", NULL };
    program("epollet", 60, OUT_HAS, "epollet: ok", 0, eett);
    /* JIT memory (what Java's server VM needs): write+exec memory becomes debugger-prepared code memory written
       through an alias, store places get stubs, faults reach the program's handler with every register */
    static const char *const jitt[] = { "/root/jit", NULL };
    program("jit", 120, OUT_HAS, "jit: ok", 0, jitt);
    static const char *const faultt[] = { "/root/fault", NULL };
    program("fault", 60, OUT_HAS, "fault: ok", 0, faultt);
    /* linking: rustc runs cc (lxl's tools/cc.c), which runs ld; then the program it made */
    program("rustc-link", 900, FILE_EXISTS, "/tmp/hello-rs", 0, rl);
    program("hello-rs", 60, OUT_HAS, "sum = 55", 0, hr);
    program("rustc-link-O", 900, FILE_EXISTS, "/tmp/hello-rs-O", 0, rlO);   /* (code memory reused) */
    program("hello-rs-O", 60, OUT_HAS, "sum = 55", 0, hrO);
    /* cargo: a package with a path dependency, a build script and a test (cargo forks rustc from its threads) */
    static const char *const cv[] = { "cargo", "--version", NULL };
    static const char *const cclean[] = { "cargo", "clean", "--offline", NULL };
    static const char *const cb[] = { "cargo", "build", "--offline", NULL };
    static const char *const cr[] = { "cargo", "run", "--offline", NULL };
    static const char *const ct[] = { "cargo", "test", "--offline", NULL };
    static const char *const crel[] = { "cargo", "run", "--release", "--offline", NULL };
    program("cargo-version", 120, OUT_HAS, "cargo 1.", 0, cv);
    run_cwd = "/root/cargo-test";
    program("cargo-clean", 120, EXIT_IS, NULL, 0, cclean);
    program("cargo-build", 900, FILE_EXISTS, "/root/cargo-test/target/debug/cargo-test", 0, cb);
    program("cargo-run", 300, OUT_HAS, "sum = 55, built by build.rs", 0, cr);
    program("cargo-test", 900, OUT_HAS, "test result: ok. 1 passed", 0, ct);
    program("cargo-release", 900, OUT_HAS, "sum = 55, built by build.rs", 0, crel);
    run_cwd = NULL;
    /* network: TCP/UDP on 127.0.0.1, names through lxl's DNS, a TCP connection to crates.io; then cargo downloads
     * a crate from crates.io (HTTPS) into an empty CARGO_HOME, builds and runs the package using it */
    static const char *const net[] = { "/root/net", "crates.io", "443", NULL };
    static const char *const nclean[] = { "/bin/rm", "-rf", "/tmp/cargo-home", "/root/cargo-net/target", NULL };
    static const char *const cnet[] = { "cargo", "run", NULL };
    static char *const cnet_env[] = { "CARGO_HOME=/tmp/cargo-home", NULL };
    program("net", 120, OUT_HAS, "net: ok", 0, net);
    program("cargo-net-clean", 60, EXIT_IS, NULL, 0, nclean);
    run_cwd = "/root/cargo-net";
    run_env = (char **)cnet_env;
    program("cargo-net", 900, OUT_HAS, "itoa from crates.io says 49152", 0, cnet);
    run_cwd = NULL;
    run_env = NULL;
    program("hello-again", 60, OUT_HAS, "done", 3, hello);
    program("crash", 60, OUT_HAS, "about to crash", 139, crash);   /* last: a crash under the debugger is the unknown */
#ifdef __APPLE__
    if (begin("catch")) {   /* faults of our own threads caught before a debugger sees them */
        uint8_t *nx = mmap(NULL, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (nx != MAP_FAILED) {
            lxl_catch_probe(nx, nx + 16384);
            int r = call_at(nx);
            lxl_catch_probe(NULL, NULL);
            say("%s catch: a call into memory without access came back with %d (want -1), %ld program faults caught",
                r == -1 ? "ok  " : "FAIL", r, lxl_caught());
        }
        end("catch");
    }
#endif
    if (mode == 1 && begin("jit-high")) { try_high(); end("jit-high"); }
    say("done; footprint %ld MB, available %ld MB, address space %ld MB", footprint_mb(), available_mb(), va_mb());
}
