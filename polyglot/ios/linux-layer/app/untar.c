/* Unpacks a .tar.gz (ustar, GNU long names, pax headers) with zlib: the Linux root directory shipped
 * inside the iPad app. Regular files, directories, symlinks and hard links; names with ".." are refused.
 * Modification times are kept: apt asks the server "changed since <the list's time>?", so lists shipped in the
 * image that got the time of unpacking were never fetched again (the iPad kept Debian's lists of the image's
 * build day until they expired, 2026-12-25). */
#include "untar.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

static int mkdirs(char *path, mode_t mode) {   /* mkdir -p of path (modified in place, restored) */
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(path, 0755) != 0 && errno != EEXIST) { *p = '/'; return -1; }
        *p = '/';
    }
    if (mkdir(path, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int parent_dirs(char *path) {
    char *slash = strrchr(path, '/');
    if (!slash || slash == path) return 0;
    *slash = 0;
    int r = mkdirs(path, 0755);
    *slash = '/';
    return r;
}

static unsigned long long octal(const char *p, size_t n) {
    if ((unsigned char)p[0] & 0x80) {   /* base-256 (GNU, big files) */
        unsigned long long v = 0;
        for (size_t i = 1; i < n; i++) v = v << 8 | (unsigned char)p[i];
        return v;
    }
    unsigned long long v = 0;
    for (size_t i = 0; i < n && p[i]; i++) {
        if (p[i] == ' ') continue;
        if (p[i] < '0' || p[i] > '7') break;
        v = v * 8 + (unsigned long long)(p[i] - '0');
    }
    return v;
}

static int safe_name(const char *n) {
    if (!n[0]) return 0;
    const char *p = n;
    while (*p) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len == 2 && p[0] == '.' && p[1] == '.') return 0;
        if (!e) break;
        p = e + 1;
    }
    return 1;
}

static const char *clean(const char *n) {   /* "./a/b" -> "a/b", "/a" -> "a" */
    while (n[0] == '/' || (n[0] == '.' && n[1] == '/')) n += n[0] == '/' ? 1 : 2;
    return n;
}

static int read_full(gzFile z, void *buf, unsigned len) {
    unsigned got = 0;
    while (got < len) {
        int n = gzread(z, (char *)buf + got, len - got);
        if (n <= 0) return -1;
        got += (unsigned)n;
    }
    return 0;
}

static int skip(gzFile z, unsigned long long n) {
    char buf[65536];
    while (n) {
        unsigned k = n > sizeof buf ? sizeof buf : (unsigned)n;
        if (read_full(z, buf, k) != 0) return -1;
        n -= k;
    }
    return 0;
}

static char *read_data(gzFile z, unsigned long long size) {   /* a long name or pax record, padded to 512 */
    if (size > (1u << 20)) return NULL;
    unsigned long long padded = (size + 511) & ~511ull;
    char *b = malloc(padded + 1);
    if (!b || read_full(z, b, (unsigned)padded) != 0) { free(b); return NULL; }
    b[size] = 0;
    return b;
}

static void pax(const char *rec, char **path, char **link, unsigned long long *size, long long *mtime) {
    const char *p = rec;
    while (*p) {
        char *end;
        long len = strtol(p, &end, 10);
        if (len <= 0 || *end != ' ') return;
        const char *kv = end + 1, *stop = p + len;
        const char *eq = memchr(kv, '=', (size_t)(stop - kv));
        if (eq) {
            size_t kl = (size_t)(eq - kv), vl = (size_t)(stop - eq - 2);   /* minus "=" and "\n" */
            char *v = strndup(eq + 1, vl);
            if (kl == 4 && !memcmp(kv, "path", 4)) { free(*path); *path = v; }
            else if (kl == 8 && !memcmp(kv, "linkpath", 8)) { free(*link); *link = v; }
            else {
                if (kl == 4 && !memcmp(kv, "size", 4)) *size = strtoull(v, NULL, 10);
                else if (kl == 5 && !memcmp(kv, "mtime", 5)) *mtime = strtoll(v, NULL, 10);   /* (seconds.fraction) */
                free(v);
            }
        }
        p = stop;
    }
}

int untar_gz(const char *tgz, const char *dest, struct untar_stats *st, char *err, size_t errsz) {
    memset(st, 0, sizeof *st);
    gzFile z = gzopen(tgz, "rb");
    if (!z) { snprintf(err, errsz, "cannot open %s", tgz); return -1; }
    gzbuffer(z, 1u << 20);
    char dpath[4096];
    snprintf(dpath, sizeof dpath, "%s", dest);
    if (mkdirs(dpath, 0755) != 0) { snprintf(err, errsz, "mkdir %s: %s", dest, strerror(errno)); gzclose(z); return -1; }
    char *longname = NULL, *longlink = NULL;
    unsigned long long paxsize = 0;
    long long paxmtime = -1;
    int have_paxsize = 0, zeros = 0, rc = -1;
    struct dirtime { char *path; long long mtime; } *dirs = NULL;   /* set at the end: entries change them */
    size_t ndirs = 0, capdirs = 0;
    char *buf = malloc(1u << 20);
    if (!buf) { gzclose(z); return -1; }
    for (;;) {
        unsigned char h[512];
        if (read_full(z, h, 512) != 0) { if (zeros) rc = 0; else snprintf(err, errsz, "archive ends early"); break; }
        int empty = 1;
        for (int i = 0; i < 512; i++) if (h[i]) { empty = 0; break; }
        if (empty) { if (++zeros == 2) { rc = 0; break; } continue; }
        zeros = 0;
        char type = (char)h[156];
        unsigned long long size = octal((char *)h + 124, 12);
        if (type == 'L' || type == 'K' || type == 'x') {
            char *d = read_data(z, size);
            if (!d) { snprintf(err, errsz, "bad long name"); break; }
            if (type == 'L') { free(longname); longname = d; }
            else if (type == 'K') { free(longlink); longlink = d; }
            else { unsigned long long ps = 0; pax(d, &longname, &longlink, &ps, &paxmtime); if (ps) { paxsize = ps; have_paxsize = 1; } free(d); }
            continue;
        }
        if (type == 'g') { if (skip(z, (size + 511) & ~511ull) != 0) break; continue; }
        if (have_paxsize) { size = paxsize; have_paxsize = 0; }
        long long mtime = paxmtime >= 0 ? paxmtime : (long long)octal((char *)h + 136, 12);
        paxmtime = -1;
        struct timespec times[2] = { { .tv_sec = mtime, .tv_nsec = 0 }, { .tv_sec = mtime, .tv_nsec = 0 } };
        char name[1024], lname[1024];
        if (longname) snprintf(name, sizeof name, "%s", longname);
        else if (h[345] && !memcmp(h + 257, "ustar", 5)) snprintf(name, sizeof name, "%.155s/%.100s", (char *)h + 345, (char *)h);
        else snprintf(name, sizeof name, "%.100s", (char *)h);
        if (longlink) snprintf(lname, sizeof lname, "%s", longlink);
        else snprintf(lname, sizeof lname, "%.100s", (char *)h + 157);
        free(longname); longname = NULL;
        free(longlink); longlink = NULL;
        mode_t mode = (mode_t)(octal((char *)h + 100, 8) & 07777);
        const char *rel = clean(name);
        size_t rl = strlen(rel);
        while (rl && rel[rl - 1] == '/') rl--;
        char relc[1024];
        snprintf(relc, sizeof relc, "%.*s", (int)rl, rel);
        if (!relc[0]) { if (skip(z, (size + 511) & ~511ull) != 0) break; continue; }   /* "./" itself */
        if (!safe_name(relc)) { snprintf(err, errsz, "unsafe name %s", name); break; }
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", dest, relc);
        if (parent_dirs(path) != 0) { snprintf(err, errsz, "mkdir for %s: %s", path, strerror(errno)); break; }
        if (type == '5') {
            if (mkdirs(path, mode ? mode | 0700 : 0755) != 0) { snprintf(err, errsz, "mkdir %s: %s", path, strerror(errno)); break; }
            st->dirs++;
            if (ndirs == capdirs) {
                capdirs = capdirs ? 2 * capdirs : 1024;
                struct dirtime *nd = realloc(dirs, capdirs * sizeof *dirs);
                if (!nd) { snprintf(err, errsz, "out of memory"); break; }
                dirs = nd;
            }
            dirs[ndirs].path = strdup(path);
            dirs[ndirs++].mtime = mtime;
        } else if (type == '2') {
            unlink(path);
            if (symlink(lname, path) != 0) { snprintf(err, errsz, "symlink %s: %s", path, strerror(errno)); break; }
            utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW);
            st->links++;
        } else if (type == '1') {
            char target[4096];
            const char *lr = clean(lname);
            if (!safe_name(lr)) { snprintf(err, errsz, "unsafe link %s", lname); break; }
            snprintf(target, sizeof target, "%s/%s", dest, lr);
            unlink(path);
            if (link(target, path) != 0) { snprintf(err, errsz, "link %s: %s", path, strerror(errno)); break; }
            st->links++;
        } else if (type == '0' || type == 0 || type == '7') {
            unlink(path);
            int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode | 0600 : 0644);
            if (fd < 0) { snprintf(err, errsz, "create %s: %s", path, strerror(errno)); break; }
            unsigned long long left = size;
            int bad = 0;
            while (left) {
                unsigned k = left > (1u << 20) ? (1u << 20) : (unsigned)left;
                if (read_full(z, buf, k) != 0 || write(fd, buf, k) != (ssize_t)k) { bad = 1; break; }
                left -= k;
            }
            if (!bad) futimens(fd, times);
            close(fd);
            if (bad) { snprintf(err, errsz, "write %s failed", path); break; }
            if (skip(z, ((size + 511) & ~511ull) - size) != 0) break;
            st->files++;
            st->bytes += size;
        } else {
            if (skip(z, (size + 511) & ~511ull) != 0) break;   /* devices, fifos: not needed */
        }
    }
    for (size_t i = ndirs; i-- > 0;) {
        if (dirs[i].path) {
            struct timespec t[2] = { { .tv_sec = dirs[i].mtime, .tv_nsec = 0 }, { .tv_sec = dirs[i].mtime, .tv_nsec = 0 } };
            if (rc == 0) utimensat(AT_FDCWD, dirs[i].path, t, 0);
            free(dirs[i].path);
        }
    }
    free(dirs);
    free(buf);
    free(longname);
    free(longlink);
    gzclose(z);
    return rc;
}
