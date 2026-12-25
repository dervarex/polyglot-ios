/* The iPad test sequence as a command-line program: tests-cli BUNDLE_DIR DOCS_DIR [--reset] */
#include "tests.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int out_fd;

static void say(const char *line) {
    dprintf(out_fd, "%s\n", line);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: tests-cli BUNDLE_DIR DOCS_DIR [--reset]\n"); return 2; }
    out_fd = dup(1);   /* programs' output goes to files; results here */
    if (argc > 3 && !strcmp(argv[3], "--reset")) tests_reset(argv[2]);
    struct tests_env e = { argv[1], argv[2], say };
    tests_run(&e);
    return 0;
}
