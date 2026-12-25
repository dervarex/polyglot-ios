/* terminal modes as readline uses them: raw mode, select, 1-byte reads (lxl-session ROOT type TEXT /root/ttyraw) */
#include <stdio.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>
int main(void) {
    struct termios t, r;
    if (tcgetattr(0, &t)) { perror("tcgetattr"); return 1; }
    printf("start: lflag %o iflag %o vmin %d vtime %d\r\n", t.c_lflag, t.c_iflag, t.c_cc[VMIN], t.c_cc[VTIME]);
    r = t;
    r.c_lflag &= ~(ICANON | ECHO);
    r.c_iflag &= ~(ICRNL | INLCR);
    r.c_cc[VMIN] = 1; r.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSADRAIN, &r)) { perror("tcsetattr"); return 1; }
    tcgetattr(0, &r);
    printf("raw: lflag %o iflag %o\r\n", r.c_lflag, r.c_iflag);
    fflush(stdout);
    for (int i = 0; i < 40; i++) {
        fd_set rd; FD_ZERO(&rd); FD_SET(0, &rd);
        struct timeval tv = { 5, 0 };
        int n = select(1, &rd, NULL, NULL, &tv);
        if (n <= 0) { printf("select %d\r\n", n); break; }
        unsigned char c;
        if (read(0, &c, 1) != 1) { printf("read failed\r\n"); break; }
        printf("[%d]", c); fflush(stdout);
        if (c == '\r' || c == '\n') break;
    }
    tcsetattr(0, TCSADRAIN, &t);
    printf("\r\ndone\r\n");
    return 0;
}
