#pragma once

struct tests_env {
    const char *bundle;   /* holds rootfs.tar.gz */
    const char *docs;     /* writable: state, rootfs/, out/ */
    void (*say)(const char *line);
};

void tests_run(struct tests_env *env);
void tests_reset(const char *docs);   /* forget which steps ended the app before */
