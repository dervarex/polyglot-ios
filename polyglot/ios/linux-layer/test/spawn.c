/* Processes under lxl: posix_spawn with a pipe, fork + exec, vfork + _exit, a missing program, a #! script,
 * and a shell pipeline (dash forks for it). Prints "spawn: ok" when all of them behave. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static int bad;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) bad++;
}

/* run argv with stdout into a pipe; returns the exit status, output in out */
static int run(char *const argv[], char *out, size_t n) {
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    pid_t pid;
    int e = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    if (e) { close(p[0]); errno = e; return -1; }
    size_t got = 0;
    ssize_t k;
    while (got + 1 < n && (k = read(p[0], out + got, n - 1 - got)) > 0) got += (size_t)k;
    out[got] = 0;
    close(p[0]);
    int st;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return st;
}

int main(void) {
    char out[4096];
    int st;

    char *echo[] = { "echo", "spawned", NULL };
    st = run(echo, out, sizeof out);
    check(st == 0 && !strcmp(out, "spawned\n"), "posix_spawn echo, output through a pipe");

    pid_t pid = fork();
    if (pid == 0) { execl("/usr/bin/false", "false", (char *)NULL); _exit(99); }
    check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 1, "fork + exec false: exit 1");

    pid = vfork();
    if (pid == 0) _exit(5);
    check(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 5, "vfork + _exit(5)");

    char *missing[] = { "/no/such/program", NULL };
    pid_t p2;
    int e = posix_spawn(&p2, missing[0], NULL, NULL, missing, environ);
    check(e == ENOENT, "posix_spawn of a missing program: ENOENT");

    FILE *f = fopen("/tmp/lxl-script.sh", "w");
    if (f) { fputs("#!/bin/sh\necho script:$1\n", f); fclose(f); chmod("/tmp/lxl-script.sh", 0755); }
    char *script[] = { "/tmp/lxl-script.sh", "x", NULL };
    st = run(script, out, sizeof out);
    check(st == 0 && !strcmp(out, "script:x\n"), "#! script");

    char *pipeline[] = { "sh", "-c", "echo nested | cat; exit 4", NULL };
    st = run(pipeline, out, sizeof out);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 4 && !strcmp(out, "nested\n"), "sh -c 'echo nested | cat; exit 4'");

    check(waitpid(-1, &st, WNOHANG) == -1 && errno == ECHILD, "no children left");
    printf("spawn: %s\n", bad ? "FAILED" : "ok");
    return bad;
}
