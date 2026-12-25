/* Paths: the program sees the root directory as "/". Symlinks are resolved here, component by component,
 * so that absolute links inside the root (/lib/ld-linux-aarch64.so.1 -> /usr/lib/...) stay inside it. */
#include "lxl.h"
#include "linux_abi.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

char lxl_root[4096];      /* host directory that is "/" for the program; "" = the host's own / */
char lxl_cwd[4096] = "/"; /* program's working directory, as it sees it */

static int fd_host_path(int fd, char *out, size_t outsz) {
#ifdef __APPLE__
    char buf[4096]; /* F_GETPATH needs MAXPATHLEN */
    if (fcntl(fd, F_GETPATH, buf) != 0) return -errno;
    snprintf(out, outsz, "%s", buf);
    return 0;
#else
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, out, outsz - 1);
    if (n < 0) return -errno;
    out[n] = 0;
    return 0;
#endif
}

/* other host directories seen inside the root (like bind mounts): the app's projects folder as /root/projects */
static struct { char guest[1024], host[4096]; size_t gl, hl; } mounts[8];
static int nmounts;
int lxl_mount(const char *guest, const char *host) {
    if (nmounts == 8 || guest[0] != '/') return -1;
    char h[4096];
    if (!realpath(host, h)) return -1;
    snprintf(mounts[nmounts].guest, sizeof mounts[0].guest, "%s", guest);
    snprintf(mounts[nmounts].host, sizeof mounts[0].host, "%s", h);
    mounts[nmounts].gl = strlen(mounts[nmounts].guest);
    mounts[nmounts].hl = strlen(mounts[nmounts].host);
    nmounts++;
    return 0;
}
static void host_of(const char *g, char *out, size_t outsz) {   /* a resolved program path -> host path */
    for (int i = 0; i < nmounts; i++)
        if (!strncmp(g, mounts[i].guest, mounts[i].gl) && (g[mounts[i].gl] == '/' || !g[mounts[i].gl])) {
            snprintf(out, outsz, "%s%s", mounts[i].host, g + mounts[i].gl);
            return;
        }
    snprintf(out, outsz, "%s%s", lxl_root, g[0] ? g : "/");
}

/* host path -> the path the program sees (strip the root); outside the root it stays as it is */
int path_guest_of_host(const char *host, char *out, size_t outsz) {
    for (int i = 0; i < nmounts; i++)
        if (!strncmp(host, mounts[i].host, mounts[i].hl) && (host[mounts[i].hl] == '/' || !host[mounts[i].hl])) {
            snprintf(out, outsz, "%s%s", mounts[i].guest, host + mounts[i].hl);
            return 0;
        }
    size_t n = strlen(lxl_root);
    if (n && !strncmp(host, lxl_root, n) && (host[n] == '/' || host[n] == 0))
        snprintf(out, outsz, "%s", host[n] ? host + n : "/");
    else
        snprintf(out, outsz, "%s", host);
    return 0;
}

/* /proc files lxl writes itself (rest: the path after "/proc"; 1: out names a fresh copy in the host's temp
 * folder). The mount table: the program's root, /proc, /dev and lxl_mount's folders, not the host's (dpkg's
 * script for Java checks `mountpoint -q /proc`; on Apple there is no /proc at all). meminfo: rustup sizes its
 * unpacking by it ("can't determine memory limit: sysinfo failure" without). */
static int own_proc_file(const char *rest, char *out, size_t outsz) {
    char name[64];
    const char *n = rest;
    while (*n == '/') n++;
    size_t l = strcspn(n, "/");
    int self = (l == 4 && !strncmp(n, "self", 4)) || (l == 11 && !strncmp(n, "thread-self", 11)) ||
               (l > 0 && strspn(n, "0123456789") == l);
    if (self) {   /* /proc/self/x, /proc/<pid>/x */
        n += l;
        while (*n == '/') n++;
        if (strcmp(n, "mountinfo") && strcmp(n, "mounts")) return 0;
    } else if (strcmp(n, "mounts") && strcmp(n, "meminfo")) return 0;
    snprintf(name, sizeof name, "%s", n);
    const char *tmp = getenv("TMPDIR");
    char dir[4096], part[4200];
    snprintf(dir, sizeof dir, "%s/lxl-proc-%d", tmp && *tmp ? tmp : "/tmp", (int)getpid());
    mkdir(dir, 0700);
    snprintf(part, sizeof part, "%s/.%s.%p", dir, name, (void *)&name);   /* (per thread: its stack address) */
    FILE *f = fopen(part, "w");
    if (!f) return 0;
    if (!strcmp(name, "meminfo")) {
        unsigned long long kb = (unsigned long long)(lxl_ram_bytes() >> 10), avail = kb / 2;   /* (as sysinfo says) */
        fprintf(f, "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\n"
                   "Buffers:               0 kB\nCached:                0 kB\nSwapCached:            0 kB\n"
                   "SwapTotal:             0 kB\nSwapFree:              0 kB\nShmem:                 0 kB\n", kb, avail, avail);
    } else if (!strcmp(name, "mountinfo")) {
        fprintf(f, "1 0 0:1 / / rw,relatime - lxl root rw\n2 1 0:2 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw\n"
                   "3 1 0:3 / /dev rw,nosuid,relatime - devtmpfs dev rw\n");
        for (int i = 0; i < nmounts; i++) fprintf(f, "%d 1 0:%d / %s rw,relatime - lxl mount%d rw\n", 4 + i, 4 + i, mounts[i].guest, i);
    } else {
        fprintf(f, "root / lxl rw,relatime 0 0\nproc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
                   "dev /dev devtmpfs rw,nosuid,relatime 0 0\n");
        for (int i = 0; i < nmounts; i++) fprintf(f, "mount%d %s lxl rw,relatime 0 0\n", i, mounts[i].guest);
    }
    fclose(f);
    snprintf(out, outsz, "%s/%s", dir, name);
    if (rename(part, out) != 0) { unlink(part); return 0; }
    return 1;
}

static int passthrough(const char *g) {   /* used from the host as they are */
    return !strcmp(g, "/dev") || !strncmp(g, "/dev/", 5)
#ifndef __APPLE__
        || !strcmp(g, "/proc") || !strncmp(g, "/proc/", 6) || !strncmp(g, "/sys/", 5)
#endif
        ;
}

/* Program path (relative to dirfd, a Linux fd or L_AT_FDCWD) -> host path in out. follow_last: resolve a
 * symlink in the last component too. Returns 0 or -Linux errno. */
int path_host(int dirfd, const char *gpath, char *out, size_t outsz, int follow_last) {
    char abs[8192];
    if (!gpath) return -LE_FAULT;
    /* the program's own fds by name (rustc's jobserver reopens the pipe cargo gave it as /dev/fd/N): the host
     * fds differ, so the name has to say the host one */
    int g = -1;
    const char *num = !strncmp(gpath, "/dev/fd/", 8) ? gpath + 8 : !strncmp(gpath, "/proc/self/fd/", 14) ? gpath + 14 : NULL;
    if (num && *num >= '0' && *num <= '9' && strspn(num, "0123456789") == strlen(num)) g = atoi(num);
    else if (!strcmp(gpath, "/dev/stdin")) g = 0;
    else if (!strcmp(gpath, "/dev/stdout")) g = 1;
    else if (!strcmp(gpath, "/dev/stderr")) g = 2;
    if (g >= 0) {
        int h = sys_host_fd(g);
        if (h < 0) return -LE_NOENT;
        snprintf(out, outsz, "/dev/fd/%d", h);
        return 0;
    }
    if (gpath[0] == '/') snprintf(abs, sizeof abs, "%s", gpath);
    else {
        char base[4096];
        if (dirfd == L_AT_FDCWD) snprintf(base, sizeof base, "%s", sys_cwd());
        else {
            char host[4096];
            int e = fd_host_path(dirfd, host, sizeof host);
            if (e) return -LE_BADF;
            path_guest_of_host(host, base, sizeof base);
        }
        snprintf(abs, sizeof abs, "%s/%s", base, gpath);
    }
    if (!lxl_root[0]) { snprintf(out, outsz, "%s", abs); return 0; }

    /* resolve: `done` is the resolved prefix (as the program sees it), `rest` what is left */
    char done[4096] = "", rest[8192];
    snprintf(rest, sizeof rest, "%s", abs);
    int links = 0;
    char *p = rest;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *end = strchr(p, '/');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char comp[256];
        if (len >= sizeof comp) return -LE_NAMETOOLONG;
        memcpy(comp, p, len);
        comp[len] = 0;
        p += len;
        int last = 1;
        for (char *q = p; *q; q++) if (*q != '/') { last = 0; break; }
        if (!strcmp(comp, ".")) continue;
        if (!strcmp(comp, "..")) {
            char *s = strrchr(done, '/');
            if (s) *s = 0;
            continue;
        }
        size_t dl = strlen(done);
        if (dl + 1 + len + 1 > sizeof done) return -LE_NAMETOOLONG;
        done[dl] = '/';
        memcpy(done + dl + 1, comp, len + 1);
        if (!strcmp(done, "/proc") && own_proc_file(p, out, outsz)) return 0;
        if (passthrough(done)) {   /* /dev/... from the host, rest unresolved */
            snprintf(out, outsz, "%s%s", done, p);
            return 0;
        }
        if (last && !follow_last) break;
        char host[8192], target[4096];
        host_of(done, host, sizeof host);
        ssize_t n = readlink(host, target, sizeof target - 1);
        if (n < 0) continue;   /* not a link (or missing: the call itself will say so) */
        target[n] = 0;
        if (++links > 40) return -LE_LOOP;
        char next[8192];
        if (target[0] == '/') {
            snprintf(next, sizeof next, "%s%s", target, p);
            done[0] = 0;
        } else {
            done[dl] = 0;   /* drop the link's own component */
            snprintf(next, sizeof next, "%s/%s%s", done, target, p);
            done[0] = 0;
        }
        snprintf(rest, sizeof rest, "%s", next);
        p = rest;
    }
    host_of(done, out, outsz);
    return 0;
}
