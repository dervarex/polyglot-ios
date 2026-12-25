/* Small system calls real programs need at start (HotSpot: getcpu; dpkg: sync_file_range; apt: mincore;
 * coreutils install: fsetxattr; grep: mincore's ENOMEM for unmapped memory; Java's dpkg script: /proc in the mount
 * table; rustup: /proc/meminfo), and the start stack's strings laid out as Linux does (argv[0] lowest, each
 * string right after the one before, then the environment: libuv's process title in node relies on it).
 * Run with an argument or two. Prints "misc: ok". */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

static int bad;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s (errno %d)\n", what, errno); bad = 1; } } while (0)

extern char **environ;

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++)
        CHECK(argv[i] == argv[i - 1] + strlen(argv[i - 1]) + 1, "argv strings one after another, argv[0] first");
    CHECK(!environ[0] || environ[0] == argv[argc - 1] + strlen(argv[argc - 1]) + 1, "environment right after argv");
    unsigned cpu = 99, node = 99;
    CHECK(syscall(SYS_getcpu, &cpu, &node, NULL) == 0 && node == 0 && cpu < 4096, "getcpu");
    long pg = sysconf(_SC_PAGESIZE);
    char *m = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char vec[3] = {0, 0, 0};
    m[0] = 1;
    CHECK(mincore(m, 3 * pg, vec) == 0 && (vec[0] & 1), "mincore");
    /* unmapped memory: ENOMEM, as on Linux (gnulib's stack finder in grep probes upwards until it gets that) */
    char *gone = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(gone, pg);
    errno = 0;
    CHECK(mincore(gone, pg, vec) == -1 && errno == ENOMEM, "mincore of unmapped memory: ENOMEM");
    errno = 0;
    CHECK(mincore((void *)(1ull << 50), 1 << 24, vec) == -1 && errno == ENOMEM, "mincore far above user memory: ENOMEM");
    int fd = open("/tmp/misc-test", O_CREAT | O_RDWR | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1, "open/write");
    CHECK(sync_file_range(fd, 0, 1, SYNC_FILE_RANGE_WRITE) == 0, "sync_file_range");
    errno = 0;
    CHECK(fsetxattr(fd, "user.test", "v", 1, 0) == -1 && errno == EOPNOTSUPP, "fsetxattr: not supported");
    errno = 0;
    CHECK(fgetxattr(fd, "user.test", NULL, 0) == -1 && errno == ENODATA, "fgetxattr: no data");
    close(fd);
    unlink("/tmp/misc-test");
    /* lxl's own /proc files (src/path.c), the same on every host */
    char line[512];
    int proc = 0, total = 0;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    while (f && fgets(line, sizeof line, f)) proc |= strstr(line, " / /proc ") != NULL;
    if (f) fclose(f);
    CHECK(proc, "/proc/self/mountinfo lists /proc (mountpoint -q /proc)");
    f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof line, f)) { unsigned long kb; if (sscanf(line, "MemTotal: %lu kB", &kb) == 1 && kb > 0) total = 1; }
    if (f) fclose(f);
    CHECK(total, "/proc/meminfo has MemTotal");
    if (!bad) printf("misc: ok\n");
    return bad;
}
