#ifndef INSTAR_DRIVER_INTERNAL_H
#define INSTAR_DRIVER_INTERNAL_H

#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline _Noreturn void die(const char *s) {
    fprintf(stderr, "instar: %s\n", s);
    exit(2);
}
static inline _Noreturn void ioerr(const char *s) {
    perror(s);
    exit(1);
}

static inline void path(char *buf, const char *dir, const char *name) {
    if (snprintf(buf, PATH_MAX, "%s/%s", dir, name) >= PATH_MAX)
        die("path too long");
}

static inline bool ends(const char *s, const char *suffix) {
    size_t n = strlen(s), z = strlen(suffix);
    return n >= z && !strcmp(s + n - z, suffix);
}

struct NativePackage;

struct NativeBuild {
    const char *root;
    const char *target;
    bool release;
    int jobs;
    const struct NativePackage *packages;
    int link_count;
    char (*link_inputs)[PATH_MAX];
};

const char *instar_driver_canonical_target(const char *target);
void instar_driver_native(const struct NativeBuild *build, const char *cfile, const char *exe,
                          bool need_sql, bool need_crypto, bool need_tls, bool need_zlib, bool need_pg);

#endif
