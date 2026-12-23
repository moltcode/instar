#ifndef INSTAR_RT_SYS_FS_INTERNAL_H
#define INSTAR_RT_SYS_FS_INTERNAL_H

#include "rt_internal.h"
#include <sys/stat.h>

static inline int64_t sys_stat_mtime_ns(const struct stat *st) {
#ifdef __APPLE__
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#endif
}

bool sys_random_bytes(uint8_t *out, size_t len);
char *sys_join2_heap(const char *a, const char *b);

#endif
