/* crashes on purpose (null write) after printing: lxl must end the program, not itself */
#include <stdio.h>
int main(int argc, char **argv) {
    printf("about to crash\n");
    fflush(stdout);
    volatile int *p = (int *)(argc > 5 ? argv : 0);
    *p = 1;
    return 0;
}
