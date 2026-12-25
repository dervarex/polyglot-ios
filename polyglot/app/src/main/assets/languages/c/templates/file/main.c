#include <stdio.h>

static void greet(const char *name) {
    printf("Hello from %s!\n", name);
}

int main(void) {
    greet("C");
    return 0;
}
