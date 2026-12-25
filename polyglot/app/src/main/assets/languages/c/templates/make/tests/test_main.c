#include <stdio.h>
#include <string.h>
#include "greet.h"

int main(void) {
    char buf[64];
    greet(buf, sizeof buf, "Ada");
    if (strcmp(buf, "Hello, Ada!") != 0) {
        printf("FAIL greet: got '%s'\n", buf);
        return 1;
    }
    puts("ok   greet");
    return 0;
}
