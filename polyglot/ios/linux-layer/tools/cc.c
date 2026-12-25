/* cc for lxl: links like gcc does, by running ld (binutils' ld.bfd) with the start files and default libraries
 * gcc would add. It only links: Debian's gcc, collect2 and cc1 are fixed-address programs (ET_EXEC), which
 * cannot run under lxl on macOS/iOS (the low 4 GB are reserved there); ld.bfd is position-independent.
 * Enough for rustc (which runs `cc` to link) and for linking object files by hand.
 * Built as a Linux arm64 program (ci/macos.sh) and put into the root as /usr/local/bin/cc. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TRIPLE "aarch64-linux-gnu"
#define LIBDIR "/usr/lib/" TRIPLE

static char **out;
static int nout, capout;

static void add(const char *s) {
    if (nout + 2 > capout) {
        capout = capout ? capout * 2 : 256;
        out = realloc(out, (size_t)capout * sizeof *out);
        if (!out) { perror("cc"); exit(1); }
    }
    out[nout++] = strdup(s);
    out[nout] = NULL;
}

static void add_split(const char *list) {   /* -Wl,a,b,c */
    char *c = strdup(list), *save = NULL;
    for (char *t = strtok_r(c, ",", &save); t; t = strtok_r(NULL, ",", &save)) add(t);
    free(c);
}

/* the newest /usr/lib/gcc/TRIPLE/<version> with crtbeginS.o */
static void gcc_dir(char *dir, size_t n) {
    const char *base = "/usr/lib/gcc/" TRIPLE;
    DIR *d = opendir(base);
    int best = -1;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s/crtbeginS.o", base, e->d_name);
        int v = atoi(e->d_name);
        if (v > best && access(p, R_OK) == 0) { best = v; snprintf(dir, n, "%s/%s", base, e->d_name); }
    }
    if (d) closedir(d);
    if (best < 0) { fprintf(stderr, "cc: no gcc support files in %s (libgcc-*-dev)\n", base); exit(1); }
}

/* @file: arguments separated by white space, with '...', "..." and backslashes, as gcc reads them */
static char **read_response(const char *path, int *n) {
    FILE *f = fopen(path, "r");
    if (!f) { perror(path); exit(1); }
    char **v = NULL;
    int k = 0, cap = 0;
    size_t len = 0, bcap = 256;
    char *buf = malloc(bcap);
    int c, in = 0, q = 0;
    for (;;) {
        c = fgetc(f);
        int end = c == EOF || (!q && (c == ' ' || c == '\t' || c == '\n' || c == '\r'));
        if (end) {
            if (in) {
                buf[len] = 0;
                if (k == cap) { cap = cap ? cap * 2 : 64; v = realloc(v, (size_t)cap * sizeof *v); }
                v[k++] = strdup(buf);
                len = 0;
                in = 0;
            }
            if (c == EOF) break;
            continue;
        }
        in = 1;
        if (c == '\\') { int d = fgetc(f); if (d != EOF) c = d; }
        else if (!q && (c == '\'' || c == '"')) { q = c; continue; }
        else if (q && c == q) { q = 0; continue; }
        if (len + 2 > bcap) buf = realloc(buf, bcap *= 2);
        buf[len++] = (char)c;
    }
    fclose(f);
    free(buf);
    *n = k;
    return v;
}

int main(int argc, char **argv) {
    /* expand @files first */
    char **args = NULL;
    int nargs = 0, cap = 0;
    for (int i = 1; i < argc; i++) {
        char **v = &argv[i];
        int k = 1;
        if (argv[i][0] == '@' && argv[i][1]) v = read_response(argv[i] + 1, &k);
        for (int j = 0; j < k; j++) {
            if (nargs == cap) { cap = cap ? cap * 2 : 256; args = realloc(args, (size_t)cap * sizeof *args); }
            args[nargs++] = v[j];
        }
    }

    int shared = 0, stat = 0, nopie = 0, nostart = 0, nodefault = 0, verbose = 0;
    for (int i = 0; i < nargs; i++) {
        const char *a = args[i];
        if (!strcmp(a, "-shared")) shared = 1;
        else if (!strcmp(a, "-static") || !strcmp(a, "-static-pie")) stat = 1;
        else if (!strcmp(a, "-no-pie")) nopie = 1;
        else if (!strcmp(a, "-nostartfiles")) nostart = 1;
        else if (!strcmp(a, "-nodefaultlibs")) nodefault = 1;
        else if (!strcmp(a, "-nostdlib")) nostart = nodefault = 1;
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (!strcmp(a, "--version") || !strcmp(a, "-dumpversion")) { puts("lxl-cc 1 (links with ld; no C compiler)"); return 0; }
        else if (!strcmp(a, "-c") || !strcmp(a, "-S") || !strcmp(a, "-E")) {
            fprintf(stderr, "cc: this cc only links (no C compiler here)\n");
            return 1;
        } else if (a[0] != '-') {
            const char *dot = strrchr(a, '.');
            if (dot && (!strcmp(dot, ".c") || !strcmp(dot, ".cc") || !strcmp(dot, ".cpp") || !strcmp(dot, ".s") || !strcmp(dot, ".S"))) {
                fprintf(stderr, "cc: %s: this cc only links (no C compiler here)\n", a);
                return 1;
            }
        }
    }
    int pie = !shared && !nopie && !stat;
    char gdir[512], p[640];
    gcc_dir(gdir, sizeof gdir);

    add("ld");
    add("--build-id");
    add("--eh-frame-hdr");
    add("--hash-style=gnu");
    add("-m");
    add("aarch64linux");
    add("--fix-cortex-a53-843419");
    if (shared) add("-shared");
    else if (stat) add("-static");
    else {
        if (pie) add("-pie");
        add("-dynamic-linker");
        add("/lib/ld-linux-aarch64.so.1");
    }
    add("-X");
    add("-EL");
    add("-z");
    add("relro");
    if (!nostart) {
        if (!shared) { snprintf(p, sizeof p, LIBDIR "/%s", pie ? "Scrt1.o" : "crt1.o"); add(p); }
        add(LIBDIR "/crti.o");
        snprintf(p, sizeof p, "%s/%s", gdir, shared || pie ? "crtbeginS.o" : stat ? "crtbeginT.o" : "crtbegin.o");
        add(p);
    }
    snprintf(p, sizeof p, "-L%s", gdir);
    add(p);
    add("-L" LIBDIR);
    add("-L/usr/lib");
    add("-L/lib/" TRIPLE);
    add("-L/lib");

    for (int i = 0; i < nargs; i++) {
        const char *a = args[i];
        if (!strncmp(a, "-Wl,", 4)) add_split(a + 4);
        else if (!strcmp(a, "-Xlinker") && i + 1 < nargs) add(args[++i]);
        else if ((!strcmp(a, "-o") || !strcmp(a, "-L") || !strcmp(a, "-l") || !strcmp(a, "-T")) && i + 1 < nargs) {
            add(a);
            add(args[++i]);
        } else if (!strncmp(a, "-L", 2) || !strncmp(a, "-l", 2) || !strncmp(a, "-T", 2)) add(a);
        else if (!strcmp(a, "-rdynamic")) add("-export-dynamic");
        else if (!strcmp(a, "-s")) add("-s");
        else if (!strcmp(a, "-pthread")) { if (!nodefault) add("-lpthread"); }
        else if (a[0] == '-') {
            /* compiler options (-O, -g, -f..., -m..., -pie, -shared, -static, -nodefaultlibs, -fuse-ld=...):
             * either handled above or nothing to do for linking */
            if ((!strcmp(a, "-B") || !strcmp(a, "-x") || !strcmp(a, "-MF")) && i + 1 < nargs) i++;
        } else add(a);   /* object files, archives, shared libraries */
    }

    if (!nodefault) {
        if (stat) {
            add("--start-group");
            add("-lgcc");
            add("-lgcc_eh");
            add("-lc");
            add("--end-group");
        } else {
            const char *dflt[] = { "-lgcc", "--push-state", "--as-needed", "-lgcc_s", "--pop-state", "-lc",
                                   "-lgcc", "--push-state", "--as-needed", "-lgcc_s", "--pop-state" };
            for (size_t i = 0; i < sizeof dflt / sizeof dflt[0]; i++) add(dflt[i]);
        }
    }
    if (!nostart) {
        snprintf(p, sizeof p, "%s/%s", gdir, shared || pie ? "crtendS.o" : "crtend.o");
        add(p);
        add(LIBDIR "/crtn.o");
    }
    if (verbose) {
        for (int i = 0; i < nout; i++) fprintf(stderr, "%s%s", i ? " " : "", out[i]);
        fputc('\n', stderr);
    }
    execvp("ld", out);
    perror("cc: ld");
    return 1;
}
