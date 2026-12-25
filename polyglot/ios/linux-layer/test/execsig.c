/* execve resets caught signals to default (the handler's address means nothing in the new program), keeps
 * ignored ones: run as `execsig` (sets a SIGCHLD handler and SIGUSR2 ignored, execs itself, argv[0] a full path, with "child") */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static void h(int s) { (void)s; }
int main(int argc, char **argv) {
    if (argc > 1) {
        struct sigaction a;
        sigaction(SIGCHLD, NULL, &a);
        int dfl = a.sa_handler == SIG_DFL;
        sigaction(SIGUSR2, NULL, &a);
        int ign = a.sa_handler == SIG_IGN;
        if (fork() == 0) _exit(0);   /* its SIGCHLD must not run the old handler address */
        wait(NULL);
        printf("execsig: handler reset %s, ignored kept %s\n", dfl ? "ok" : "FAIL", ign ? "ok" : "FAIL");
        return dfl && ign ? 0 : 1;
    }
    signal(SIGCHLD, h);
    signal(SIGUSR2, SIG_IGN);
    execl(argv[0], argv[0], "child", (char *)NULL);
    perror("execl");
    return 1;
}
