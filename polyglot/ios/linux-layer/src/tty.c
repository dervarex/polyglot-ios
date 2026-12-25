/* lxl: terminals for programs, as Linux's pseudo-terminals and line discipline give them (iOS apps cannot open
 * /dev/ptmx, and a host terminal would send ^C to the app itself).
 *
 * The app makes a terminal (lxl_tty_new) with a host fd its output goes to (a pipe the app reads and shows), types
 * into it (lxl_tty_input) and starts programs on it (lxl_spawn with .tty). Programs get a duplicate of the
 * terminal's fd, an emulated file (events.c): reads, writes and ioctls on it come here. Like Linux:
 *  - input: ICRNL/INLCR/IGNCR, canonical mode (a line at a time; erase, word erase, kill line, ^D), echo (^X for
 *    control characters), ISIG (^C SIGINT, ^\ SIGQUIT to the foreground process group);
 *  - output: OPOST/ONLCR (\n becomes \r\n);
 *  - termios (TCGETS/TCSETS*, also the termios2 variants), window size, foreground process group, session;
 *  - poll/epoll see it readable when a read would not wait (its pipe holds one byte then).
 * Not done: flow control (^S/^Q), ^Z (stop signals are not supported), ^V, ECHOPRT, parity, break. */
#include "lxl.h"
#include "linux_abi.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { IGNCR = 0200, ICRNL = 0400, INLCR = 0100, IXON = 02000, IUTF8 = 040000 };
enum { OPOST = 01, ONLCR = 04 };
enum { ISIG = 01, ICANON = 02, ECHO = 010, ECHOE = 020, ECHOK = 040, ECHONL = 0100, NOFLSH = 0200, ECHOCTL = 01000, ECHOKE = 04000, IEXTEN = 0100000 };
enum { VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, VSWTC, VSTART, VSTOP, VSUSP, VEOL, VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2 };

struct lxl_tty {
    pthread_mutex_t lk;
    pthread_cond_t cv;
    int fd, mark, out;            /* ours (programs get duplicates), the pipe's write end, the app's output fd */
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line, cc[19];
    unsigned short rows, cols;
    long fg, sid;
    char typed[4096];             /* canonical mode: the line being typed */
    int ntyped;
    char *ready;                  /* what programs can read */
    size_t nready, cap;
    int eofs;                     /* ^D at the start of a line: that many reads return 0 */
    int hung, marked;
    long last_intr;               /* (ms) a second ^C soon after one the program did not stop for: SIGKILL */
};

static long ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static void free_tty(void *p) {
    struct lxl_tty *t = p;
    if (t->out >= 0) close(t->out);
    free(t->ready);
    pthread_mutex_destroy(&t->lk);
    pthread_cond_destroy(&t->cv);
    free(t);
}

static void remark(struct lxl_tty *t) {   /* lk held: the pipe holds a byte exactly while a read would not wait */
    int want = t->nready > 0 || t->eofs > 0 || t->hung;
    if (want && !t->marked) { char c = 1; if (write(t->mark, &c, 1) == 1) t->marked = 1; }
    else if (!want && t->marked) {
        char c;
        struct pollfd p = { t->fd, POLLIN, 0 };
        while (poll(&p, 1, 0) == 1 && (p.revents & POLLIN) && read(t->fd, &c, 1) == 1) {}
        t->marked = 0;
    }
    pthread_cond_broadcast(&t->cv);
}

struct lxl_tty *lxl_tty_new(int out_fd) {
    struct lxl_tty *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    pthread_mutex_init(&t->lk, NULL);
    pthread_cond_init(&t->cv, NULL);
    t->out = fcntl(out_fd, F_DUPFD_CLOEXEC, 3);
    t->iflag = ICRNL | IXON | IUTF8;
    t->oflag = OPOST | ONLCR;
    t->cflag = 0277;   /* B38400 | CS8 | CREAD */
    t->lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    static const uint8_t cc[19] = { 3, 034, 0177, 025, 4, 0, 1, 0, 021, 023, 032, 0, 022, 017, 027, 026, 0 };
    memcpy(t->cc, cc, sizeof cc);
    t->rows = 24;
    t->cols = 80;
    t->fd = ev_obj_new_ext(t, free_tty, &t->mark);
    if (t->fd < 0) { if (t->out >= 0) close(t->out); free(t); return NULL; }
    fcntl(t->fd, F_SETFL, 0);   /* (programs see a blocking file until they ask otherwise) */
    return t;
}

int lxl_tty_fd(struct lxl_tty *t) { return t->fd; }

void lxl_tty_set_session(struct lxl_tty *t, long sid) {
    pthread_mutex_lock(&t->lk);
    t->sid = t->fg = sid;
    pthread_mutex_unlock(&t->lk);
}

static void put_out(struct lxl_tty *t, const char *s, size_t n) {   /* raw, to the app */
    while (n > 0) {
        ssize_t w = write(t->out, s, n);
        if (w < 0) { if (errno == EINTR) continue; return; }
        s += w;
        n -= (size_t)w;
    }
}

/* program output (and echo): \n -> \r\n with OPOST|ONLCR */
static void emit(struct lxl_tty *t, const char *s, size_t n) {
    if (!(t->oflag & OPOST) || !(t->oflag & ONLCR)) { put_out(t, s, n); return; }
    char buf[8192];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (k + 2 > sizeof buf) { put_out(t, buf, k); k = 0; }
        if (s[i] == '\n') buf[k++] = '\r';
        buf[k++] = s[i];
    }
    put_out(t, buf, k);
}

static void echo_char(struct lxl_tty *t, unsigned char c) {
    if (!(t->lflag & ECHO)) { if (c == '\n' && (t->lflag & ECHONL)) emit(t, "\n", 1); return; }
    if ((t->lflag & ECHOCTL) && ((c < 32 && c != '\t' && c != '\n') || c == 0177)) {
        char s[2] = { '^', (char)(c == 0177 ? '?' : c + 64) };
        emit(t, s, 2);
    } else emit(t, (const char *)&c, 1);
}

static void make_ready(struct lxl_tty *t, const char *s, size_t n) {
    if (t->nready + n > t->cap) {
        size_t c = t->cap ? t->cap : 4096;
        while (c < t->nready + n) c *= 2;
        char *r = realloc(t->ready, c);
        if (!r) return;
        t->ready = r;
        t->cap = c;
    }
    memcpy(t->ready + t->nready, s, n);
    t->nready += n;
}

static int erase_one(struct lxl_tty *t) {   /* the last character of the typed line (UTF-8 aware); 1 if any */
    if (!t->ntyped) return 0;
    int k = t->ntyped - 1;
    while (k > 0 && ((unsigned char)t->typed[k] & 0xC0) == 0x80) k--;
    unsigned char c = (unsigned char)t->typed[k];
    t->ntyped = k;
    if ((t->lflag & ECHO) && (t->lflag & ECHOE)) {
        int w = (t->lflag & ECHOCTL) && (c < 32 || c == 0177) && c != '\t' ? 2 : 1;
        for (int i = 0; i < w; i++) emit(t, "\b \b", 3);
    }
    return 1;
}

void lxl_tty_input(struct lxl_tty *t, const void *data, size_t n) {
    const unsigned char *s = data;
    int sig = 0, kill9 = 0;
    long fg = 0;
    pthread_mutex_lock(&t->lk);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = s[i];
        if (c == '\r') { if (t->iflag & IGNCR) continue; if (t->iflag & ICRNL) c = '\n'; }
        else if (c == '\n' && (t->iflag & INLCR)) c = '\r';
        if (t->lflag & ISIG) {
            int which = c == t->cc[VINTR] ? 2 : c == t->cc[VQUIT] ? 3 : c == t->cc[VSUSP] ? 20 : 0;
            if (which) {
                if (!(t->lflag & NOFLSH)) { t->nready = 0; t->ntyped = 0; t->eofs = 0; }
                echo_char(t, c);
                if (which != 20) {
                    long now = ms_now();
                    if (which == 2 && t->last_intr && now - t->last_intr < 3000) kill9 = 1;   /* (not the shell itself: see below) */
                    t->last_intr = which == 2 ? now : t->last_intr;
                    sig = which;
                    fg = t->fg;
                }
                continue;
            }
        }
        if (t->lflag & ICANON) {
            if (c == t->cc[VERASE] || c == '\b') { erase_one(t); continue; }
            if (c == t->cc[VWERASE] && (t->lflag & IEXTEN)) {
                while (t->ntyped && t->typed[t->ntyped - 1] == ' ') erase_one(t);
                while (t->ntyped && t->typed[t->ntyped - 1] != ' ') erase_one(t);
                continue;
            }
            if (c == t->cc[VKILL]) { while (erase_one(t)) {} continue; }
            if (c == t->cc[VEOF]) {
                if (t->ntyped) { make_ready(t, t->typed, (size_t)t->ntyped); t->ntyped = 0; }
                else t->eofs++;
                continue;
            }
            if (c == t->cc[VREPRINT] && (t->lflag & IEXTEN)) { emit(t, "^R\n", 3); emit(t, t->typed, (size_t)t->ntyped); continue; }
            if (t->ntyped < (int)sizeof t->typed - 1 || c == '\n') {
                if (t->ntyped < (int)sizeof t->typed) t->typed[t->ntyped++] = (char)c;
                echo_char(t, c);
            }
            if (c == '\n' || (t->cc[VEOL] && c == t->cc[VEOL])) { make_ready(t, t->typed, (size_t)t->ntyped); t->ntyped = 0; }
        } else {
            make_ready(t, (const char *)&c, 1);
            echo_char(t, c);
        }
    }
    remark(t);
    pthread_mutex_unlock(&t->lk);
    if (sig && fg > 0) {
        sys_signal_group(fg, kill9 ? 9 : sig, kill9 && fg == t->sid ? 2 : 0);   /* (a shell without job control: its children) */
        if (kill9) { static const char m[] = "\r\n[stopped: it did not stop on ^C]\r\n"; put_out(t, m, sizeof m - 1); }
    }
}

void lxl_tty_resize(struct lxl_tty *t, int rows, int cols) {
    pthread_mutex_lock(&t->lk);
    int changed = t->rows != rows || t->cols != cols;
    t->rows = (unsigned short)rows;
    t->cols = (unsigned short)cols;
    long fg = t->fg;
    pthread_mutex_unlock(&t->lk);
    if (changed && fg > 0) sys_signal_group(fg, 28, 0);   /* SIGWINCH */
}

void lxl_tty_close(struct lxl_tty *t) {   /* hang up: reads return 0; t is gone for the app afterwards */
    pthread_mutex_lock(&t->lk);
    t->hung = 1;
    remark(t);
    int fd = t->fd;
    pthread_mutex_unlock(&t->lk);
    ev_forget(fd);
    close(fd);
}

/* ---- the program side (sys.c) ---- */
struct lxl_tty *tty_of(int h) { return ev_obj_ext(h); }

long tty_read(struct lxl_tty *t, int h, void *buf, size_t n) {
    if (!n) return 0;
    int nonblock = (fcntl(h, F_GETFL) & O_NONBLOCK) != 0;
    long deadline = 0;
    pthread_mutex_lock(&t->lk);
    if (!(t->lflag & ICANON) && t->cc[VMIN] == 0 && t->cc[VTIME] > 0) deadline = ms_now() + t->cc[VTIME] * 100;
    for (;;) {
        if (t->nready > 0) {
            size_t k = t->nready < n ? t->nready : n;
            if (t->lflag & ICANON) {   /* one line at most */
                char *nl = memchr(t->ready, '\n', k);
                if (nl) k = (size_t)(nl - t->ready) + 1;
            }
            memcpy(buf, t->ready, k);
            memmove(t->ready, t->ready + k, t->nready - k);
            t->nready -= k;
            remark(t);
            pthread_mutex_unlock(&t->lk);
            return (long)k;
        }
        if (t->eofs > 0) { t->eofs--; remark(t); pthread_mutex_unlock(&t->lk); return 0; }
        if (t->hung) { pthread_mutex_unlock(&t->lk); return 0; }
        if (!(t->lflag & ICANON) && t->cc[VMIN] == 0 && (t->cc[VTIME] == 0 || ms_now() >= deadline)) { pthread_mutex_unlock(&t->lk); return 0; }
        if (nonblock) { pthread_mutex_unlock(&t->lk); return -LE_AGAIN; }
        if (sys_signal_pending()) { pthread_mutex_unlock(&t->lk); return -LE_INTR; }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 100 * 1000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&t->cv, &t->lk, &until);
    }
}

long tty_write(struct lxl_tty *t, const void *buf, size_t n) {
    pthread_mutex_lock(&t->lk);
    int hung = t->hung;
    if (!hung) emit(t, buf, n);
    pthread_mutex_unlock(&t->lk);
    return hung ? -LE_IO : (long)n;
}

long tty_ioctl(struct lxl_tty *t, unsigned long req, void *arg) {
    long r = 0;
    pthread_mutex_lock(&t->lk);
    switch (req) {
    case 0x5401: case 0x802c542a: {   /* TCGETS, TCGETS2 */
        uint8_t *o = arg;
        uint32_t f[4] = { t->iflag, t->oflag, t->cflag, t->lflag };
        memcpy(o, f, 16);
        o[16] = t->line;
        memcpy(o + 17, t->cc, 19);
        if (req != 0x5401) { uint32_t sp[2] = { 38400, 38400 }; memcpy(o + 36, sp, 8); }
        break;
    }
    case 0x5402: case 0x5403: case 0x5404: case 0x402c542b: case 0x402c542c: case 0x402c542d: {   /* TCSETS(W,F)(2) */
        const uint8_t *in = arg;
        uint32_t f[4];
        memcpy(f, in, 16);
        int was_canon = t->lflag & ICANON;
        t->iflag = f[0]; t->oflag = f[1]; t->cflag = f[2]; t->lflag = f[3];
        t->line = in[16];
        memcpy(t->cc, in + 17, 19);
        if (req == 0x5404 || req == 0x402c542d) { t->nready = 0; t->ntyped = 0; t->eofs = 0; }
        if (was_canon && !(t->lflag & ICANON) && t->ntyped) { make_ready(t, t->typed, (size_t)t->ntyped); t->ntyped = 0; }
        remark(t);
        break;
    }
    case 0x5413: { unsigned short w[4] = { t->rows, t->cols, 0, 0 }; memcpy(arg, w, 8); break; }   /* TIOCGWINSZ */
    case 0x5414: { unsigned short w[4]; memcpy(w, arg, 8); t->rows = w[0]; t->cols = w[1]; break; }   /* TIOCSWINSZ */
    case 0x540F: *(int *)arg = (int)t->fg; break;                         /* TIOCGPGRP */
    case 0x5410: t->fg = *(int *)arg; break;                              /* TIOCSPGRP */
    case 0x5429: *(int *)arg = (int)t->sid; break;                        /* TIOCGSID */
    case 0x540E: t->sid = sys_my_sid(); t->fg = sys_my_pgid(); sys_set_ctty(t); break;   /* TIOCSCTTY */
    case 0x5422: if (sys_ctty() == t) sys_set_ctty(NULL); break;          /* TIOCNOTTY */
    case 0x541B: *(int *)arg = (int)t->nready; break;                     /* FIONREAD */
    case 0x5411: *(int *)arg = 0; break;                                  /* TIOCOUTQ */
    case 0x540B: if ((long)arg != 1) { t->nready = 0; t->ntyped = 0; remark(t); } break;   /* TCFLSH */
    case 0x5409: case 0x540A: case 0x5425: break;                         /* TCSBRK (tcdrain), TCXONC, TCSBRKP */
    case 0x80045430: *(int *)arg = 0; break;                              /* TIOCGPTN */
    default: r = -LE_NOTTY;   /* (FIONBIO, FIOCLEX: sys.c) */
    }
    pthread_mutex_unlock(&t->lk);
    return r;
}

int tty_dup(struct lxl_tty *t) {   /* a new host fd for it (open("/dev/tty")) */
    int h = fcntl(t->fd, F_DUPFD_CLOEXEC, 3);
    if (h >= 0) ev_dup(t->fd, h);
    return h;
}
