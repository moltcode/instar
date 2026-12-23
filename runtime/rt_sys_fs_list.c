#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_fs_internal.h"
#include <dirent.h>
#include <errno.h>
#include <glob.h>
#include <stdlib.h>
#include <string.h>

#define RT_SYS_MAX_WALK_FILES  16384

// Walk and glob return at most 16,384 paths.

typedef struct SysFsList {
    char *path;
    char **items;
    int item_count;
    int item_cap;
    int err;
} SysFsList;

static void sys_fs_push_item(SysFsList *op, const char *s) {
    if (op->item_count >= RT_SYS_MAX_WALK_FILES) return;
    if (op->item_count == op->item_cap) {
        int nc = op->item_cap ? op->item_cap * 2 : 64;
        op->items = (char **)realloc(op->items, (size_t)nc * sizeof(char *));
        op->item_cap = nc;
    }
    op->items[op->item_count++] = strdup(s);
}

static int sys_cmp_cstr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void sys_walk_rec(SysFsList *op, const char *base, const char *rel, int depth) {
    if (depth > 64 || op->item_count >= RT_SYS_MAX_WALK_FILES) return;
    char *dirpath = rel[0] ? sys_join2_heap(base, rel) : strdup(base);
    DIR *d = opendir(dirpath);
    free(dirpath);
    if (!d) {
        if (!rel[0]) op->err = errno;
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL && op->item_count < RT_SYS_MAX_WALK_FILES) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char *subrel = rel[0] ? sys_join2_heap(rel, de->d_name) : strdup(de->d_name);
        char *full = sys_join2_heap(base, subrel);
        struct stat st;
        int lrc = lstat(full, &st);
        free(full);
        if (lrc == 0) {
            if (S_ISDIR(st.st_mode)) {
                sys_walk_rec(op, base, subrel, depth + 1);
            } else if (S_ISREG(st.st_mode)) {
                sys_fs_push_item(op, subrel);
            }
        }
        free(subrel);
    }
    closedir(d);
}

static void sys_fs_walk_worker(void *ud) {
    SysFsList *op = ud;
    sys_walk_rec(op, op->path, "", 0);
    if (op->item_count > 1) qsort(op->items, (size_t)op->item_count, sizeof(char *), sys_cmp_cstr);
}

static void sys_fs_glob_worker(void *ud) {
    SysFsList *op = ud;
    glob_t gl;
    memset(&gl, 0, sizeof(gl));
    int rc = glob(op->path, 0, NULL, &gl);
    if (rc == 0) {
        for (size_t i = 0; i < gl.gl_pathc && op->item_count < RT_SYS_MAX_WALK_FILES; i++) {
            sys_fs_push_item(op, gl.gl_pathv[i]);
        }
    } else if (rc != GLOB_NOMATCH) {
        op->err = EINVAL;
    }
    globfree(&gl);
}

static void sys_fs_list_free(void *ud) {
    SysFsList *op = ud;
    free(op->path);
    for (int i = 0; i < op->item_count; i++) free(op->items[i]);
    free(op->items);
    free(op);
}

static V sys_run_fs_list(void (*worker)(void *), V arg) {
    if (!rt_c_string(arg)) return rt_err(vs(RT_ERR_NUL));
    SysFsList *op = (SysFsList *)calloc(1, sizeof(SysFsList));
    op->path = strdup(str(arg));
    bool ran = rt_dirty_submit_owned(worker, sys_fs_list_free, op);
    if (!ran || op->err != 0) {
        V e = rt_err(vs(!ran ? "dirty pool overloaded" : strerror(op->err)));
        rt_release();
        return e;
    }
    V out = VUNIT;
    LmFrame frame = {lm_top, &out, 1};
    lm_top = &frame;
    out = lm_list_sized(op->item_count);
    for (int i = 0; i < op->item_count; i++) lm_list_put(out, i, rt_text(op->items[i], strlen(op->items[i])));
    rt_release();
    return lm_return(&frame, rt_ok(out));
}

V instar_sys_fs_walk(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_run_fs_list(sys_fs_walk_worker, args[0]);
}

V instar_sys_fs_glob(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_run_fs_list(sys_fs_glob_worker, args[0]);
}
