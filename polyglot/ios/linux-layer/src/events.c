/* lxl: epoll and eventfd, which macOS/iOS do not have, emulated over poll and pipes.
 *
 * Objects behind host fds. An emulated file (an epoll instance, an eventfd, a terminal from tty.c) is the read
 * end of a host pipe, so close, dup, fork and poll work on it like on any fd; what makes it special is kept in
 * `objs`, indexed by host fd. sys.c tells this file about every host fd it duplicates (ev_dup) and every one it
 * closes (ev_forget), so an object lives as long as some fd refers to it.
 *
 * eventfd: a counter. The pipe holds one byte while the counter is above zero, so poll/epoll see it readable
 * exactly then; read and write on it are done here (ev_read, ev_write).
 *
 * epoll: an interest list of (program fd, events, data); epoll_pwait polls the host fds behind them, plus the
 * instance's own pipe, which epoll_ctl writes to so a waiting thread picks up changes. Edge-triggered entries
 * (EPOLLET, used by Rust's mio/tokio) are reported once and then left out of the poll until the program reads
 * or writes that fd again (ev_touched), which is what they wait for: reporting them every time would make
 * such programs spin, and never again would make them hang.
 * The read usually comes from another thread while the reporting one is already back in poll without that
 * fd (tokio: a worker reads, the I/O driver waits), so the first read or write after a report also writes to
 * the pipe of the epoll that reported it: the waiting thread wakes and polls the fd again. (Without that,
 * new data waited until something else woke it: rustup's downloads stalled for minutes; test/epollet.c.)
 * Only the last epoll that reported an fd is woken; one fd edge-triggered in several epolls is not seen. */
#include "lxl.h"
#include "linux_abi.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define NH 4096   /* host fds known here */

enum { K_EPOLL = 1, K_EVENTFD = 2 };
enum { LEPOLLIN = 0x001, LEPOLLPRI = 0x002, LEPOLLOUT = 0x004, LEPOLLERR = 0x008, LEPOLLHUP = 0x010,
       LEPOLLRDNORM = 0x040, LEPOLLWRNORM = 0x100, LEPOLLRDHUP = 0x2000,
       LEPOLLET = 1u << 31, LEPOLLONESHOT = 1u << 30 };
enum { L_EPOLL_CTL_ADD = 1, L_EPOLL_CTL_DEL = 2, L_EPOLL_CTL_MOD = 3 };
struct l_epoll_event { uint32_t events, pad; uint64_t data; };   /* (arm64: not packed) */
_Static_assert(sizeof(struct l_epoll_event) == 16, "epoll_event");

struct entry { int g; dev_t dev; ino_t ino; uint32_t events; uint64_t data; int off, rep; };   /* rep: LEPOLLIN/OUT/HUP reported (ET) */
struct obj {
    int kind, refs, wr;           /* wr: the pipe's write end (ours) */
    int nonblock, semaphore;      /* eventfd */
    uint64_t count;
    struct entry *e;              /* epoll */
    int n, cap;
    void *ext;                    /* other kinds (tty.c) */
    void (*free_ext)(void *);
};
static struct obj *objs[NH];
static uint8_t touched[NH];       /* 1: read since the last report, 2: written (atomic) */
static int waker[NH];             /* host fd + 1 of the epoll that last reported this fd edge-triggered (atomic) */
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

static void obj_free(struct obj *o) {
    if (o->wr >= 0) close(o->wr);
    if (o->free_ext) o->free_ext(o->ext);
    free(o->e);
    free(o);
}

void ev_dup(int from, int to) {
    if (from < 0 || from >= NH || to < 0 || to >= NH) return;
    pthread_mutex_lock(&lk);
    struct obj *o = objs[from], *old = objs[to];
    objs[to] = o;
    if (o) o->refs++;
    if (old && --old->refs == 0) obj_free(old);
    pthread_mutex_unlock(&lk);
}

void ev_forget(int h) {
    if (h < 0 || h >= NH) return;
    pthread_mutex_lock(&lk);
    struct obj *o = objs[h];
    objs[h] = NULL;
    __atomic_store_n(&touched[h], 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&waker[h], 0, __ATOMIC_SEQ_CST);
    if (o && --o->refs == 0) obj_free(o);
    pthread_mutex_unlock(&lk);
}

int ev_owns(int h) { return h >= 0 && h < NH && objs[h] && (objs[h]->kind == K_EVENTFD); }

void ev_touched(int h, int out) {
    if (h < 0 || h >= NH) return;
    uint8_t bit = out ? 2 : 1;
    if (__atomic_fetch_or(&touched[h], bit, __ATOMIC_SEQ_CST) & bit) return;   /* not the first since the report */
    int w = __atomic_load_n(&waker[h], __ATOMIC_SEQ_CST) - 1;
    if (w < 0) return;
    pthread_mutex_lock(&lk);   /* its waiting thread may poll without this fd: it looks again */
    struct obj *o = w < NH ? objs[w] : NULL;
    if (o && o->kind == K_EPOLL && o->wr >= 0) { char c = 1; if (write(o->wr, &c, 1) < 0) {} }
    pthread_mutex_unlock(&lk);
}

void ev_set_nonblock(int h, int on) {
    pthread_mutex_lock(&lk);
    if (h >= 0 && h < NH && objs[h]) objs[h]->nonblock = on;
    pthread_mutex_unlock(&lk);
}

/* a new object: the read end of a new pipe (returned, or -errno) */
static int obj_new(int kind, struct obj **out) {
    int p[2];
    if (pipe(p) != 0) return -errno;
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(p[1], F_SETFL, O_NONBLOCK);
    if (p[0] >= NH) { close(p[0]); close(p[1]); return -EMFILE; }
    struct obj *o = calloc(1, sizeof *o);
    if (!o) { close(p[0]); close(p[1]); return -ENOMEM; }
    o->kind = kind;
    o->refs = 1;
    o->wr = p[1];
    pthread_mutex_lock(&lk);
    struct obj *old = objs[p[0]];   /* (stale: its fd was closed behind our back) */
    objs[p[0]] = o;
    __atomic_store_n(&touched[p[0]], 0, __ATOMIC_SEQ_CST);
    if (old && --old->refs == 0) obj_free(old);
    pthread_mutex_unlock(&lk);
    *out = o;
    return p[0];
}

/* for tty.c: an object of another kind; returns the host fd (read end), its write end in *wr */
int ev_obj_new_ext(void *ext, void (*free_ext)(void *), int *wr) {
    struct obj *o;
    int h = obj_new(99, &o);
    if (h < 0) return h;
    o->ext = ext;
    o->free_ext = free_ext;
    *wr = o->wr;
    return h;
}
void *ev_obj_ext(int h) {
    pthread_mutex_lock(&lk);
    void *x = h >= 0 && h < NH && objs[h] && objs[h]->kind == 99 ? objs[h]->ext : NULL;
    pthread_mutex_unlock(&lk);
    return x;
}

static void drain(int fd) { char b[64]; while (read(fd, b, sizeof b) > 0) {} }

/* ---- eventfd ---- */
long ev_read(int h, void *buf, size_t n) {
    if (n < 8) return -LE_INVAL;
    for (;;) {
        pthread_mutex_lock(&lk);
        struct obj *o = objs[h];
        if (!o) { pthread_mutex_unlock(&lk); return -LE_BADF; }
        if (o->count > 0) {
            uint64_t v = o->semaphore ? 1 : o->count;
            o->count -= v;
            if (o->count == 0) drain(h);
            pthread_mutex_unlock(&lk);
            memcpy(buf, &v, 8);
            return 8;
        }
        int nb = o->nonblock;
        pthread_mutex_unlock(&lk);
        if (nb) return -LE_AGAIN;
        struct pollfd p = { h, POLLIN, 0 };
        if (poll(&p, 1, -1) < 0 && errno == EINTR) return -LE_INTR;
    }
}

long ev_write(int h, const void *buf, size_t n) {
    if (n < 8) return -LE_INVAL;
    uint64_t v;
    memcpy(&v, buf, 8);
    if (v == UINT64_MAX) return -LE_INVAL;
    pthread_mutex_lock(&lk);
    struct obj *o = objs[h];
    if (!o) { pthread_mutex_unlock(&lk); return -LE_BADF; }
    if (v > UINT64_MAX - 1 - o->count) { pthread_mutex_unlock(&lk); return -LE_AGAIN; }   /* (would block on Linux) */
    if (o->count == 0 && v > 0) { char c = 1; if (write(o->wr, &c, 1) < 0) {} }
    o->count += v;
    pthread_mutex_unlock(&lk);
    return 8;
}

static long eventfd2(unsigned init, int flags) {
    struct obj *o;
    int h = obj_new(K_EVENTFD, &o);
    if (h < 0) return sys_lerr(-h);
    o->count = init;
    o->nonblock = (flags & LO_NONBLOCK) != 0;
    o->semaphore = (flags & 1) != 0;
    if (init) { char c = 1; if (write(o->wr, &c, 1) < 0) {} }
    return sys_fd_add(h, (flags & LO_CLOEXEC) != 0);
}

/* ---- epoll ---- */
static struct obj *epoll_of(int g) {   /* lk held */
    int h = sys_host_fd(g);
    return h >= 0 && h < NH && objs[h] && objs[h]->kind == K_EPOLL ? objs[h] : NULL;
}

static long epoll_create1(int flags) {
    struct obj *o;
    int h = obj_new(K_EPOLL, &o);
    if (h < 0) return sys_lerr(-h);
    return sys_fd_add(h, (flags & LO_CLOEXEC) != 0);
}

static long epoll_ctl(int epfd, int op, int g, const struct l_epoll_event *ev) {
    if (g == epfd) return -LE_INVAL;
    int h = sys_host_fd(g);
    if (h < 0) return -LE_BADF;
    struct stat st;
    if (fstat(h, &st) != 0) return -LE_BADF;
    if (op != L_EPOLL_CTL_DEL && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return -LE_PERM;   /* as on Linux */
    pthread_mutex_lock(&lk);
    struct obj *o = epoll_of(epfd);
    if (!o) { pthread_mutex_unlock(&lk); return sys_host_fd(epfd) < 0 ? -LE_BADF : -LE_INVAL; }
    int i = 0;
    while (i < o->n && o->e[i].g != g) i++;
    long r = 0;
    if (op == L_EPOLL_CTL_ADD) {
        if (i < o->n) r = -LE_EXIST;
        else if (o->n == o->cap && !(o->e = realloc(o->e, (size_t)(o->cap = o->cap ? o->cap * 2 : 8) * sizeof *o->e))) r = -LE_NOMEM;
        else o->e[o->n++] = (struct entry){ g, st.st_dev, st.st_ino, ev->events, ev->data, 0, 0 };
    } else if (i == o->n) {
        r = -LE_NOENT;
    } else if (op == L_EPOLL_CTL_DEL) {
        o->e[i] = o->e[--o->n];
    } else if (op == L_EPOLL_CTL_MOD) {
        o->e[i].events = ev->events; o->e[i].data = ev->data; o->e[i].off = 0; o->e[i].rep = 0;
    } else r = -LE_INVAL;
    if (r == 0) { char c = 1; if (write(o->wr, &c, 1) < 0) {} }   /* a waiting thread looks again */
    pthread_mutex_unlock(&lk);
    return r;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static long epoll_wait(int epfd, struct l_epoll_event *out, int max, double timeout_ms) {
    if (max <= 0) return -LE_INVAL;
    int eh = sys_host_fd(epfd);
    double until = timeout_ms < 0 ? -1 : now_ms() + timeout_ms;
    struct pollfd *pf = NULL;
    int *ix = NULL, cap = 0;
    for (;;) {
        pthread_mutex_lock(&lk);
        struct obj *o = epoll_of(epfd);
        if (!o) { pthread_mutex_unlock(&lk); free(pf); free(ix); return eh < 0 ? -LE_BADF : -LE_INVAL; }
        if (o->n + 1 > cap) {
            cap = o->n + 16;
            struct pollfd *np = realloc(pf, (size_t)cap * sizeof *pf);
            int *ni = np ? realloc(ix, (size_t)cap * sizeof *ix) : NULL;
            if (np) pf = np;
            if (!np || !ni) { pthread_mutex_unlock(&lk); free(pf); free(ni ? ni : ix); return -LE_NOMEM; }
            ix = ni;
        }
        int k = 0;
        pf[k++] = (struct pollfd){ eh, POLLIN, 0 };
        for (int i = 0; i < o->n; i++) {
            struct entry *e = &o->e[i];
            if (e->off) continue;
            int h = sys_host_fd(e->g);
            struct stat st;
            if (h < 0 || fstat(h, &st) != 0 || st.st_dev != e->dev || st.st_ino != e->ino) {   /* closed: dropped, as on Linux */
                o->e[i--] = o->e[--o->n];
                continue;
            }
            short want = 0;
            if (e->events & (LEPOLLIN | LEPOLLRDNORM)) want |= POLLIN;
            if (e->events & LEPOLLPRI) want |= POLLPRI;
            if (e->events & (LEPOLLOUT | LEPOLLWRNORM)) want |= POLLOUT;
            if (e->events & LEPOLLET) {
                uint8_t t = h < NH ? __atomic_load_n(&touched[h], __ATOMIC_SEQ_CST) : 3;
                if (t & 1) e->rep &= ~(LEPOLLIN | LEPOLLHUP | LEPOLLERR);
                if (t & 2) e->rep &= ~(LEPOLLOUT | LEPOLLHUP | LEPOLLERR);
                if (e->rep & LEPOLLIN) want &= ~POLLIN;
                if (e->rep & LEPOLLOUT) want &= ~POLLOUT;
                if (!want || (e->rep & (LEPOLLHUP | LEPOLLERR))) continue;   /* nothing new to wait for */
            }
            pf[k] = (struct pollfd){ h, want, 0 };
            ix[k++] = i;
        }
        pthread_mutex_unlock(&lk);
        int ms = until < 0 ? -1 : (int)(until - now_ms() + 0.999);
        if (until >= 0 && ms < 0) ms = 0;
        int r = poll(pf, (nfds_t)k, ms);
        if (r < 0) { int e = errno; free(pf); free(ix); return e == EINTR ? -LE_INTR : sys_lerr(e); }
        if (r > 0 && (pf[0].revents & POLLIN)) drain(eh);
        int n = 0;
        if (r > 0) {
            pthread_mutex_lock(&lk);
            o = epoll_of(epfd);
            for (int j = 1; o && j < k && n < max; j++) {
                short rv = pf[j].revents;
                if (!rv || (rv & POLLNVAL) || ix[j] >= o->n) continue;
                struct entry *e = &o->e[ix[j]];
                if (sys_host_fd(e->g) != pf[j].fd) continue;   /* (changed meanwhile) */
                uint32_t ev = 0;
                if (rv & POLLIN) ev |= LEPOLLIN | LEPOLLRDNORM;
                if (rv & POLLPRI) ev |= LEPOLLPRI;
                if (rv & POLLOUT) ev |= LEPOLLOUT | LEPOLLWRNORM;
                if (rv & POLLERR) ev |= LEPOLLERR;
                if (rv & POLLHUP) ev |= LEPOLLHUP | LEPOLLRDHUP;
                ev &= e->events | LEPOLLERR | LEPOLLHUP;
                if (!ev) continue;
                out[n].events = ev;
                out[n].pad = 0;
                out[n].data = e->data;
                n++;
                if (e->events & LEPOLLET) {
                    e->rep |= ev & (LEPOLLIN | LEPOLLOUT | LEPOLLHUP | LEPOLLERR);
                    if (pf[j].fd < NH) {
                        __atomic_store_n(&touched[pf[j].fd], 0, __ATOMIC_SEQ_CST);
                        __atomic_store_n(&waker[pf[j].fd], eh + 1, __ATOMIC_SEQ_CST);
                    }
                }
                if (e->events & LEPOLLONESHOT) e->off = 1;
            }
            pthread_mutex_unlock(&lk);
        }
        if (n > 0) { free(pf); free(ix); return n; }
        if (until >= 0 && now_ms() >= until) { free(pf); free(ix); return 0; }
    }
}

long ev_call(long nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a5;
    switch (nr) {
    case 19: return eventfd2((unsigned)a0, (int)a1);                        /* eventfd2 */
    case 20: return epoll_create1((int)a0);                                 /* epoll_create1 */
    case 21: return epoll_ctl((int)a0, (int)a1, (int)a2, (const struct l_epoll_event *)a3);   /* epoll_ctl */
    case 22: return epoll_wait((int)a0, (struct l_epoll_event *)a1, (int)a2, (int)a3 < 0 ? -1 : (double)(int)a3);   /* epoll_pwait */
    case 441: {                                                             /* epoll_pwait2: timespec */
        const struct timespec *t = (const struct timespec *)a3;
        return epoll_wait((int)a0, (struct l_epoll_event *)a1, (int)a2, t ? t->tv_sec * 1e3 + t->tv_nsec / 1e6 : -1);
    }
    }
    (void)a4;
    return -LE_NOSYS;
}
