/* dpkg-deb for Debian under lxl (Polyglot on iOS). Installed in the root with dpkg-divert, so the original is
 * kept as /usr/bin/dpkg-deb.distrib and package upgrades do not replace this one.
 *
 * Why: Debian's dpkg-deb unpacks a package by forking two children that never call exec (one copies the archive
 * member into a pipe, one decompresses it into the next). Under lxl a forked child shares the parent's memory, so
 * the parent waits until the child execs or exits, and a child that fills a pipe nobody reads yet waits forever.
 * This one does the same work in one process: the ar archive is read here, xz/gzip/zstd are decompressed with the
 * root's own liblzma/zlib/libzstd (dlopen, so it builds without their headers), and only `tar` is started as a
 * separate program (it execs at once).
 *
 * Supported: --fsys-tarfile, --ctrl-tarfile, -e/--control, -x/--extract, -X/--vextract, -f/--field, -I/--info,
 * -c/--contents, -W/--show, --version. Anything else goes to the original (dpkg-deb.distrib). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *me = "dpkg-deb";
static void die(const char *fmt, const char *a) {
    fprintf(stderr, "%s: error: ", me);
    fprintf(stderr, fmt, a);
    fputc('\n', stderr);
    exit(2);
}

/* ---- ar ---- */
struct member { char name[17]; long off, size; };
static int find_member(FILE *f, const char *prefix, struct member *m) {
    char magic[8], h[60];
    if (fseek(f, 0, SEEK_SET) || fread(magic, 1, 8, f) != 8 || memcmp(magic, "!<arch>\n", 8)) return -1;
    for (;;) {
        if (fread(h, 1, 60, f) != 60) return 0;
        memcpy(m->name, h, 16);
        m->name[16] = 0;
        for (int i = 15; i >= 0 && (m->name[i] == ' ' || m->name[i] == '/'); i--) m->name[i] = 0;
        char sz[11];
        memcpy(sz, h + 48, 10);
        sz[10] = 0;
        m->size = strtol(sz, NULL, 10);
        m->off = ftell(f);
        if (!strncmp(m->name, prefix, strlen(prefix))) return 1;
        if (fseek(f, m->size + (m->size & 1), SEEK_CUR)) return 0;
    }
}

/* ---- decompression (the root's libraries) ---- */
typedef struct {
    const uint8_t *next_in; size_t avail_in; uint64_t total_in;
    uint8_t *next_out; size_t avail_out; uint64_t total_out;
    const void *allocator; void *internal;
    void *r1, *r2, *r3, *r4; uint64_t i1, i2; size_t i3, i4; int e1, e2;
} lzma_stream;
typedef struct {
    const uint8_t *next_in; unsigned avail_in; unsigned long total_in;
    uint8_t *next_out; unsigned avail_out; unsigned long total_out;
    char *msg; void *state; void *zalloc, *zfree, *opaque; int data_type; unsigned long adler, reserved;
} z_stream;
typedef struct { const void *src; size_t size, pos; } zin;
typedef struct { void *dst; size_t size, pos; } zout;

static void *lib(const char *name) {
    void *h = dlopen(name, RTLD_NOW);
    if (!h) die("cannot load %s", name);
    return h;
}
#define SYM(h, n) ({ void *s_ = dlsym(h, n); if (!s_) die("missing %s", n); s_; })

/* member data -> out (decompressed by the suffix of its name) */
static void unpack(FILE *f, const struct member *m, int out) {
    const char *dot = strrchr(m->name, '.');
    const char *kind = dot && strcmp(dot, ".tar") ? dot + 1 : "";
    static uint8_t in[1 << 16], ob[1 << 17];
    long left = m->size;
    if (fseek(f, m->off, SEEK_SET)) die("cannot read %s", m->name);
#define WRITE_ALL(p, n) do { size_t n_ = (n); const uint8_t *p_ = (p); while (n_) { ssize_t w_ = write(out, p_, n_); \
        if (w_ < 0) { if (errno == EINTR) continue; if (errno == EPIPE) exit(0); die("write: %s", strerror(errno)); } p_ += w_; n_ -= (size_t)w_; } } while (0)
    if (!*kind) {
        while (left > 0) {
            size_t r = fread(in, 1, left < (long)sizeof in ? (size_t)left : sizeof in, f);
            if (!r) die("%s: truncated", m->name);
            WRITE_ALL(in, r);
            left -= (long)r;
        }
    } else if (!strcmp(kind, "xz") || !strcmp(kind, "lzma")) {
        void *h = lib("liblzma.so.5");
        int (*dec)(lzma_stream *, uint64_t, uint32_t) = SYM(h, !strcmp(kind, "xz") ? "lzma_stream_decoder" : "lzma_alone_decoder");
        int (*code)(lzma_stream *, int) = SYM(h, "lzma_code");
        lzma_stream s;
        memset(&s, 0, sizeof s);
        int e = !strcmp(kind, "xz") ? dec(&s, UINT64_MAX, 0x08 /* CONCATENATED */)
                                    : ((int (*)(lzma_stream *, uint64_t))(void *)dec)(&s, UINT64_MAX);
        if (e) die("%s: lzma init failed", m->name);
        for (int r = 0; r != 1;) {
            if (!s.avail_in && left > 0) {
                size_t n = fread(in, 1, left < (long)sizeof in ? (size_t)left : sizeof in, f);
                if (!n) die("%s: truncated", m->name);
                left -= (long)n;
                s.next_in = in; s.avail_in = n;
            }
            s.next_out = ob; s.avail_out = sizeof ob;
            r = code(&s, left > 0 || s.avail_in ? 0 : 3 /* RUN : FINISH */);
            if (r != 0 && r != 1) die("%s: xz data is corrupt", m->name);
            WRITE_ALL(ob, sizeof ob - s.avail_out);
        }
    } else if (!strcmp(kind, "gz")) {
        void *h = lib("libz.so.1");
        int (*init)(z_stream *, int, const char *, int) = SYM(h, "inflateInit2_");
        int (*inf)(z_stream *, int) = SYM(h, "inflate");
        z_stream s;
        memset(&s, 0, sizeof s);
        if (init(&s, 16 + 15, "1.2.13", (int)sizeof s)) die("%s: zlib init failed", m->name);
        for (int r = 0; r != 1;) {
            if (!s.avail_in) {
                if (left <= 0) die("%s: truncated", m->name);
                size_t n = fread(in, 1, left < (long)sizeof in ? (size_t)left : sizeof in, f);
                if (!n) die("%s: truncated", m->name);
                left -= (long)n;
                s.next_in = in; s.avail_in = (unsigned)n;
            }
            s.next_out = ob; s.avail_out = sizeof ob;
            r = inf(&s, 0);
            if (r != 0 && r != 1) die("%s: gzip data is corrupt", m->name);
            WRITE_ALL(ob, sizeof ob - s.avail_out);
        }
    } else if (!strcmp(kind, "zst")) {
        void *h = lib("libzstd.so.1");
        void *(*create)(void) = SYM(h, "ZSTD_createDCtx");
        size_t (*step)(void *, zout *, zin *) = SYM(h, "ZSTD_decompressStream");
        unsigned (*iserr)(size_t) = SYM(h, "ZSTD_isError");
        void *d = create();
        zin zi = { in, 0, 0 };
        while (left > 0 || zi.pos < zi.size) {
            if (zi.pos == zi.size) {
                size_t n = fread(in, 1, left < (long)sizeof in ? (size_t)left : sizeof in, f);
                if (!n) die("%s: truncated", m->name);
                left -= (long)n;
                zi.size = n; zi.pos = 0;
            }
            zout zo = { ob, sizeof ob, 0 };
            if (iserr(step(d, &zo, &zi))) die("%s: zstd data is corrupt", m->name);
            WRITE_ALL(ob, zo.pos);
        }
    } else {
        die("unknown compression of %s", m->name);
    }
}

static FILE *open_deb(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "%s: error: failed to read archive '%s': %s\n", me, path, strerror(errno)); exit(2); }
    return f;
}
static void member(FILE *f, const char *prefix, struct member *m, const char *path) {
    int r = find_member(f, prefix, m);
    if (r < 0) die("'%s' is not a Debian format archive", path);
    if (!r) die("archive has no %s member", prefix);
}

/* a program reading our output on its stdin (tar); returns the fd to write to, *pid set */
static int pipe_to(char *const argv[], pid_t *pid) {
    int p[2];
    if (pipe(p)) die("pipe: %s", strerror(errno));
    *pid = fork();
    if (*pid < 0) die("fork: %s", strerror(errno));
    if (*pid == 0) {
        dup2(p[0], 0);
        close(p[0]);
        close(p[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[0]);
    return p[1];
}
static int wait_ok(pid_t pid) {
    int st;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* control.tar -> a temporary directory (by tar); returns its path */
static char tmpdir[64];
static void cleanup(void) {
    if (!tmpdir[0]) return;
    char cmd[128];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmpdir);
    if (system(cmd)) {}
}
static void extract_control(FILE *f, const char *path, const char *dir) {
    struct member m;
    member(f, "control.tar", &m, path);
    char *argv[] = { "tar", "-x", "-f", "-", "-C", (char *)dir, "--no-same-owner", NULL };
    pid_t pid;
    int fd = pipe_to(argv, &pid);
    unpack(f, &m, fd);
    close(fd);
    if (!wait_ok(pid)) die("cannot extract control information of %s", path);
}
static const char *control_dir(FILE *f, const char *path) {
    snprintf(tmpdir, sizeof tmpdir, "/tmp/dpkg-deb.XXXXXX");
    if (!mkdtemp(tmpdir)) die("mkdtemp: %s", strerror(errno));
    atexit(cleanup);
    extract_control(f, path, tmpdir);
    return tmpdir;
}

static char *read_file(const char *p) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    size_t cap = 4096, n = 0;
    char *b = malloc(cap);
    for (size_t r; (r = fread(b + n, 1, cap - n - 1, f)) > 0;) { n += r; if (n + 1 >= cap) b = realloc(b, cap *= 2); }
    fclose(f);
    b[n] = 0;
    return b;
}

/* the value of a field (with continuation lines) of a control file, or NULL */
static char *field(const char *ctl, const char *name) {
    size_t l = strlen(name);
    for (const char *p = ctl; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (!strncasecmp(p, name, l) && p[l] == ':') {
            const char *v = p + l + 1, *e = v;
            while (*v == ' ') v++;
            for (;;) {
                const char *nl = strchr(e, '\n');
                if (!nl) { e += strlen(e); break; }
                if (nl[1] == ' ' || nl[1] == '\t') { e = nl + 1; continue; }
                e = nl;
                break;
            }
            return strndup(v, (size_t)(e - v));
        }
    }
    return NULL;
}

static void to_original(char **argv) {
    execv("/usr/bin/dpkg-deb.distrib", argv);
    die("cannot run the original dpkg-deb: %s", strerror(errno));
}

int main(int argc, char **argv) {
    int i = 1;
    while (i < argc && (!strcmp(argv[i], "--debug") || !strncmp(argv[i], "-D", 2) || !strcmp(argv[i], "--no-check") ||
                        !strncmp(argv[i], "--root-owner-group", 18))) i++;
    if (i >= argc) to_original(argv);
    const char *op = argv[i++];
    const char *deb = i < argc ? argv[i++] : NULL;
    if (!strcmp(op, "--version")) { puts("Debian 'dpkg-deb' package management program (lxl replacement)."); return 0; }
    if (!deb) to_original(argv);
    struct member m;
    if (!strcmp(op, "--fsys-tarfile") || !strcmp(op, "--ctrl-tarfile")) {
        FILE *f = open_deb(deb);
        member(f, op[2] == 'f' ? "data.tar" : "control.tar", &m, deb);
        unpack(f, &m, 1);
        return 0;
    }
    if (!strcmp(op, "-e") || !strcmp(op, "--control")) {
        const char *dir = i < argc ? argv[i] : "DEBIAN";
        mkdir(dir, 0755);
        extract_control(open_deb(deb), deb, dir);
        return 0;
    }
    if (!strcmp(op, "-x") || !strcmp(op, "--extract") || !strcmp(op, "-X") || !strcmp(op, "--vextract")) {
        if (i >= argc) die("--%s needs a target directory", "extract");
        const char *dir = argv[i];
        mkdir(dir, 0755);
        FILE *f = open_deb(deb);
        member(f, "data.tar", &m, deb);
        int verbose = op[1] == 'X' || !strcmp(op, "--vextract");
        char *av[] = { "tar", verbose ? "-xvf" : "-xf", "-", "-C", (char *)dir, NULL };
        pid_t pid;
        int fd = pipe_to(av, &pid);
        unpack(f, &m, fd);
        close(fd);
        return wait_ok(pid) ? 0 : 2;
    }
    if (!strcmp(op, "-c") || !strcmp(op, "--contents")) {
        FILE *f = open_deb(deb);
        member(f, "data.tar", &m, deb);
        char *av[] = { "tar", "-tvf", "-", NULL };
        pid_t pid;
        int fd = pipe_to(av, &pid);
        unpack(f, &m, fd);
        close(fd);
        return wait_ok(pid) ? 0 : 2;
    }
    if (!strcmp(op, "-f") || !strcmp(op, "--field") || !strcmp(op, "-I") || !strcmp(op, "--info") ||
        !strcmp(op, "-W") || !strcmp(op, "--show")) {
        FILE *f = open_deb(deb);
        const char *dir = control_dir(f, deb);
        char p[256];
        snprintf(p, sizeof p, "%s/control", dir);
        char *ctl = read_file(p);
        if (!ctl) die("%s has no control file", deb);
        if (op[1] == 'I' || !strcmp(op, "--info")) {
            if (i < argc) {   /* one control file */
                for (; i < argc; i++) {
                    snprintf(p, sizeof p, "%s/%s", dir, argv[i]);
                    char *c = read_file(p);
                    if (!c) die("%s: no such control file", argv[i]);
                    fputs(c, stdout);
                }
            } else {
                printf(" new Debian package, version 2.0.\n");
                for (const char *l = ctl; *l;) {
                    const char *nl = strchr(l, '\n');
                    printf(" %.*s\n", (int)(nl ? nl - l : (long)strlen(l)), l);
                    l = nl ? nl + 1 : l + strlen(l);
                }
            }
        } else if (op[1] == 'W' || !strcmp(op, "--show")) {
            char *pk = field(ctl, "Package"), *v = field(ctl, "Version");
            printf("%s\t%s\n", pk ? pk : "", v ? v : "");
        } else if (i == argc) {
            fputs(ctl, stdout);
        } else {
            int many = argc - i > 1;
            for (; i < argc; i++) {
                char *v = field(ctl, argv[i]);
                if (!v) continue;
                if (many) printf("%s: %s\n", argv[i], v); else printf("%s\n", v);
            }
        }
        return 0;
    }
    to_original(argv);
}
