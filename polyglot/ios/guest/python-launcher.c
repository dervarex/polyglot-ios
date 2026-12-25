/* python3.X for Debian under lxl (Polyglot on iOS). Debian builds /usr/bin/python3.X as a fixed-address program
 * (not PIE), which lxl cannot load; the same interpreter is in libpython3.X.so (package libpython3.X), so this
 * position-independent launcher loads that and calls its main. Installed with dpkg-divert over /usr/bin/python3.X
 * (the original is kept as /usr/bin/python3.X.distrib). The version comes from the name it is run as. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *name = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
    char lib[64] = "libpython3.13.so.1.0";
    if (!strncmp(name, "python3.", 8) && strlen(name) < 20) snprintf(lib, sizeof lib, "lib%s.so.1.0", name);
    void *h = dlopen(lib, RTLD_NOW | RTLD_GLOBAL);   /* (global: extension modules take their symbols from it) */
    if (!h) { fprintf(stderr, "%s: %s (install package lib%s)\n", name, dlerror(), name); return 127; }
    int (*m)(int, char **) = (int (*)(int, char **))dlsym(h, "Py_BytesMain");
    if (!m) { fprintf(stderr, "%s: no Py_BytesMain in %s\n", name, lib); return 127; }
    return m(argc, argv);
}
