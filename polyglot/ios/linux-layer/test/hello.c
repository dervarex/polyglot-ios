/* Test program for lxl: prints what it sees, touches files, memory and time. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    printf("hello from Linux arm64\n");
    for (int i = 0; i < argc; i++) printf("argv[%d] = %s\n", i, argv[i]);
    struct utsname u;
    uname(&u);
    printf("uname: %s %s %s\n", u.sysname, u.release, u.machine);
    char cwd[256];
    printf("cwd: %s\n", getcwd(cwd, sizeof cwd));
    printf("HOME=%s\n", getenv("HOME"));
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    printf("time: %s", t.tv_sec > 1700000000 ? "plausible\n" : "WRONG\n");
    size_t n = 64u << 20;   /* big malloc: mmap */
    char *big = malloc(n);
    memset(big, 7, n);
    long sum = 0;
    for (size_t i = 0; i < n; i += 4096) sum += big[i];
    printf("malloc 64 MB: %s\n", sum == 7 * (long)(n / 4096) ? "ok" : "WRONG");
    free(big);
    FILE *f = fopen("/tmp/lxl-test.txt", "w");
    fprintf(f, "written by lxl\n");
    fclose(f);
    char line[64] = "";
    f = fopen("/tmp/lxl-test.txt", "r");
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    printf("file: %s", line);
    struct stat st;
    stat("/tmp/lxl-test.txt", &st);
    printf("stat size: %lld, regular: %d\n", (long long)st.st_size, S_ISREG(st.st_mode));
    unlink("/tmp/lxl-test.txt");
    DIR *d = opendir("/");
    int entries = 0, has_usr = 0;
    struct dirent *e;
    while ((e = readdir(d))) { entries++; if (!strcmp(e->d_name, "usr")) has_usr = 1; }
    closedir(d);
    printf("ls /: %d entries, usr %s\n", entries, has_usr ? "found" : "MISSING");
    printf("done\n");
    return 3;
}
