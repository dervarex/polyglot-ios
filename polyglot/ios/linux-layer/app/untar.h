#pragma once
#include <stddef.h>

struct untar_stats { long files, dirs, links; unsigned long long bytes; };

/* Unpack tgz into dest (created). 0 ok, -1 with a message in err. */
int untar_gz(const char *tgz, const char *dest, struct untar_stats *st, char *err, size_t errsz);
