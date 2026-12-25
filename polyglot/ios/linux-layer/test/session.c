/* Host-side test of lxl's app API (what Polyglot for iOS uses): one session, programs started side by side, a
 * terminal with an interactive bash, ^C, window size, and a program that outlives another.
 * build.sh makes lxl-session in its output folder; run: lxl-session ROOT  (the root needs bash and python3) */
#include "../src/lxl.h"
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failed;
static void show_screen(void);
#define CHECK(c, what) do { if (c) printf("ok   %s\n", what); else { printf("FAIL %s\n", what); failed = 1; show_screen(); } fflush(stdout); } while (0)

/* everything the terminal printed, collected by a thread */
static char screen[1 << 16];
static size_t nscreen;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static void show_screen(void) {   /* (what the terminal shows since the last clear, at a failed check) */
    pthread_mutex_lock(&lk);
    printf("--- screen at this point:\n%s\n---\n", screen);
    pthread_mutex_unlock(&lk);
}
static void *reader(void *arg) {
    int fd = *(int *)arg;
    char b[4096];
    for (ssize_t n; (n = read(fd, b, sizeof b)) > 0;) {
        pthread_mutex_lock(&lk);
        if (nscreen + (size_t)n < sizeof screen - 1) { memcpy(screen + nscreen, b, (size_t)n); nscreen += (size_t)n; screen[nscreen] = 0; }
        pthread_mutex_unlock(&lk);
    }
    return NULL;
}
static int wait_for(const char *text, int seconds) {   /* 1 once the screen shows text */
    for (int i = 0; i < seconds * 20; i++) {
        pthread_mutex_lock(&lk);
        int ok = strstr(screen, text) != NULL;
        pthread_mutex_unlock(&lk);
        if (ok) return 1;
        usleep(50000);
    }
    return 0;
}
static void type(struct lxl_tty *t, const char *s) { lxl_tty_input(t, s, strlen(s)); }

static char *run_capture(char **argv, int *code) {   /* a program with its output through a pipe */
    int p[2];
    if (pipe(p)) return NULL;
    struct lxl_spawn s = { .argv = argv, .cwd = "/root", .fd = { -1, p[1], p[1] } };
    long pid = lxl_spawn(&s);
    close(p[1]);
    static char out[8192];
    size_t n = 0;
    for (ssize_t r; (r = read(p[0], out + n, sizeof out - 1 - n)) > 0;) n += (size_t)r;
    out[n] = 0;
    close(p[0]);
    *code = pid < 0 ? -1 : (lxl_wait(pid, 60000, code) == 0 ? *code : -2);
    return out;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: lxl-session ROOT [tty | type TEXT PROG ARGS...]\n"); return 2; }
    if (getenv("LXL_FAKE_TXM")) code_set_txm(1);
    CHECK(lxl_session_open(argv[1]) == 0, "session opens");

    int code;
    if (argc > 4 && !strcmp(argv[2], "type")) {   /* lxl-session ROOT type TEXT PROG ARGS...: TEXT typed after 1 s
                                                     (TYPE_DELAY=seconds: later) */
        int p[2];
        if (pipe(p)) return 1;
        struct lxl_tty *t = lxl_tty_new(p[1]);
        close(p[1]);
        pthread_t th;
        pthread_create(&th, NULL, reader, &p[0]);
        lxl_tty_resize(t, 24, 80);
        struct lxl_spawn s = { .argv = argv + 4, .cwd = "/root", .tty = t };
        long pid = lxl_spawn(&s);
        sleep(getenv("TYPE_DELAY") ? (unsigned)atoi(getenv("TYPE_DELAY")) : 1);
        type(t, argv[3]);
        int r = lxl_wait(pid, 30000, &code);
        pthread_mutex_lock(&lk);
        printf("--- screen:\n%s\n--- %s %d\n", screen, r == 0 ? "exit" : "still running", code);
        pthread_mutex_unlock(&lk);
        fflush(stdout);
        _exit(0);
    }
    int only_tty = argc > 2 && !strcmp(argv[2], "tty");
    if (only_tty) goto tty;
    char *out = run_capture((char *[]){ "/bin/bash", "-c", "echo from bash; exit 3", NULL }, &code);
    CHECK(code == 3 && strstr(out, "from bash"), "a program with a pipe: output and exit code");
    out = run_capture((char *[]){ "no-such-program", NULL }, &code);
    CHECK(code == -1, "a missing program does not start");

    /* two at once: a sleeper is still running while another starts and ends */
    struct lxl_spawn s1 = { .argv = (char *[]){ "/bin/sleep", "30", NULL }, .cwd = "/", .fd = { -1, -1, -1 } };
    long sleeper = lxl_spawn(&s1);
    out = run_capture((char *[]){ "/bin/bash", "-c", "echo $((6*7))", NULL }, &code);
    CHECK(code == 0 && strstr(out, "42"), "a second program runs while the first one does");
    CHECK(lxl_wait(sleeper, 100, &code) == 1, "the first one still runs");
    lxl_signal(sleeper, 15);
    CHECK(lxl_wait(sleeper, 10000, &code) == 0 && code == 128 + 15, "lxl_signal(SIGTERM) ends it (exit 143)");

    /* a terminal with an interactive bash */
tty:;
    int p[2];
    if (pipe(p)) return 1;
    struct lxl_tty *t = lxl_tty_new(p[1]);
    close(p[1]);
    pthread_t th;
    pthread_create(&th, NULL, reader, &p[0]);
    lxl_tty_resize(t, 30, 100);
    char *env[] = { "PATH=/usr/local/bin:/usr/bin:/bin", "HOME=/root", "TERM=xterm-256color", "PS1=PROMPT> ", "LANG=C.UTF-8", NULL };
    struct lxl_spawn s2 = { .argv = (char *[]){ "/bin/bash", "--rcfile", "/opt/polyglot/ios/bashrc", "-i", NULL }, .env = env, .cwd = "/root", .tty = t };
    long sh = lxl_spawn(&s2);
    CHECK(sh > 0 && wait_for("# ", 60), "interactive bash shows its prompt");
    type(t, "PS1='PROM''PT> '\r");   /* (split: the echo of the typed line must not match) */
    CHECK(wait_for("PROMPT> ", 30), "a typed assignment runs (new prompt)");
    type(t, "stty size; tty; echo \"in $((2+3)) $(echo sub)\"\r");
    CHECK(wait_for("30 100", 30), "the window size reaches programs (stty size)");
    CHECK(wait_for("in 5 sub", 30), "a typed command line runs (Enter is \\r)");
    /* (the word python prints must differ from the typed line: its echo would match before python is up) */
    type(t, "python3 -c 'import time; print(\"sl\" + \"eeping\", flush=True); time.sleep(60)'\r");
    CHECK(wait_for("sleeping", 60), "python starts in the terminal");
    pthread_mutex_lock(&lk); nscreen = 0; screen[0] = 0; pthread_mutex_unlock(&lk);
    type(t, "\003");
    CHECK(wait_for("KeyboardInterrupt", 30), "^C reaches python (KeyboardInterrupt)");
    CHECK(wait_for("PROMPT> ", 30), "the prompt comes back after ^C");
    pthread_mutex_lock(&lk); nscreen = 0; screen[0] = 0; pthread_mutex_unlock(&lk);
    type(t, "read -p 'name? ' n; echo \"hello $n\"\r");
    CHECK(wait_for("name? ", 30), "read -p asks");
    type(t, "woxy\x7f\x7frld\r");
    CHECK(wait_for("hello world", 30), "erase works in a canonical read (woxy, 2x backspace, rld)");
    type(t, "sleep 60\r");
    usleep(500000);
    type(t, "\003");
    CHECK(wait_for("PROMPT> ", 30), "^C stops a program without a handler (sleep)");
    type(t, "exit 7\r");
    CHECK(lxl_wait(sh, 30000, &code) == 0 && code == 7, "exit 7 ends the shell with 7");
    if (failed) { pthread_mutex_lock(&lk); printf("--- terminal:\n%s\n---\n", screen); pthread_mutex_unlock(&lk); }
    printf("%s\n", failed ? "session: FAILED" : "session: ok");
    fflush(stdout);
    lxl_tty_close(t);
    _exit(failed);   /* (programs may still run: the process ends with them) */
}
