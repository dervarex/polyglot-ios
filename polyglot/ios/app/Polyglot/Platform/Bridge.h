/* What Swift calls in C: lxl's session API (linux-layer/src/lxl.h) and a few helpers around it. */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct lxl_tty;

/* executable memory for lxl: 0 none (no JIT), 1 debugger-prepared regions (iOS 26+ TXM, StikDebug),
 * 2 write then mprotect (older iOS with a debugger, the simulator, macOS). msg: why, for the user. */
int pg_jit_prepare(int allow_debugger_probe, char *msg, size_t msgsz);
int pg_debugger_attached(void);

/* TXM (mode 1): the code memory programs will need, from what earlier launches used (the plan file), asked for
 * now in one go; then the debugger is let go (pg_detach). After that no program asks it for anything, so StikDebug
 * stopping can no longer stop Polyglot. A program needing code memory that was not prepared fails, is noted in the
 * plan and pg_missing() counts it: the next launch through StikDebug prepares it. Other modes: nothing to do. */
int pg_plan_prepare(const char *plan, char *msg, size_t msgsz);
void pg_detach(void);
long pg_missing(void);
/* memory: what the app uses (phys_footprint), what iOS lets it use more (os_proc_available_memory; -1: unknown) */
long pg_footprint_mb(void);
long pg_available_mb(void);
void pg_plan_save(void);

int pg_session_open(const char *root);
int pg_mount(const char *guest, const char *host);
/* argv and env: strings one after another, each ending in \0 (counts given). fds: -1 for /dev/null. */
long pg_spawn(const char *argv, int argc, const char *env, int envc, const char *cwd, int in, int out, int err, struct lxl_tty *tty);
int pg_wait(long pid, int timeout_ms, int *code);
void pg_signal(long pid, int sig);
/* into the lxl log: every Linux process and where each of its threads is (called before a hung program is stopped) */
void pg_dump(void);

struct lxl_tty *pg_tty_new(int out_fd);
void pg_tty_input(struct lxl_tty *t, const void *data, size_t n);
void pg_tty_resize(struct lxl_tty *t, int rows, int cols);
void pg_tty_close(struct lxl_tty *t);

/* every lxl_log line, also lines from before Swift was ready (kept, up to 200) */
void pg_set_log_handler(void (*handler)(const char *line));
/* every lxl_log line is also appended to this file (written at once: it survives the app being ended) */
void pg_set_log_file(const char *path);

struct untar_stats { long files, dirs, links; unsigned long long bytes; };
int untar_gz(const char *tgz, const char *dest, struct untar_stats *st, char *err, size_t errsz);
