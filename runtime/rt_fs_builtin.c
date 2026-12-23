#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include "../utf8.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// Blocking filesystem jobs own their inputs until the worker returns.
typedef struct FsReadJob {
    char *path;
    char *data;
    size_t len;
    int err;
} FsReadJob;

static void cleanup_fs_read(void *ud) {
    FsReadJob *j = (FsReadJob *)ud;
    free(j->path);
    free(j->data);
    free(j);
}

#define RT_FS_MAX_READ_BYTES (64ULL * 1024ULL * 1024ULL)

static void job_fs_read(void *ud) {
    FsReadJob *j = (FsReadJob *)ud;
    FILE *f = fopen(j->path, "rb");
    if (!f) { j->err = errno; return; }
    struct stat st;
    if (fstat(fileno(f), &st) == 0 && S_ISDIR(st.st_mode)) { j->err = EISDIR; fclose(f); return; }
    if (fseek(f, 0, SEEK_END) != 0) { j->err = errno; fclose(f); return; }
    long sz = ftell(f);
    if (sz < 0) { j->err = errno; fclose(f); return; }
    if ((uint64_t)sz > RT_FS_MAX_READ_BYTES) { j->err = EFBIG; fclose(f); return; }
    rewind(f);
    j->data = (char *)malloc((size_t)sz + 1);
    if (!j->data) { j->err = ENOMEM; fclose(f); return; }
    size_t got = fread(j->data, 1, (size_t)sz, f);
    if (ferror(f)) j->err = errno ? errno : EIO;
    j->data[got] = '\0';
    j->len = got;
    fclose(f);
}

typedef struct FsWriteJob {
    char *path;
    char *data;
    size_t len;
    int err;
} FsWriteJob;

static void cleanup_fs_write(void *ud) {
    FsWriteJob *j = (FsWriteJob *)ud;
    free(j->path);
    free(j->data);
    free(j);
}

static void job_fs_write(void *ud) {
    FsWriteJob *j = (FsWriteJob *)ud;
    FILE *f = fopen(j->path, "wb");
    if (!f) { j->err = errno; return; }
    if (j->len > 0 && fwrite(j->data, 1, j->len, f) != j->len) {
        j->err = errno ? errno : EIO;
    }
    if (fclose(f) != 0 && j->err == 0) j->err = errno;
}

typedef struct FsListJob {
    char *path;
    char **names;
    int count;
    int err;
} FsListJob;

static void cleanup_fs_list(void *ud) {
    FsListJob *j = (FsListJob *)ud;
    for (int i = 0; i < j->count; i++) free(j->names[i]);
    free(j->names);
    free(j->path);
    free(j);
}

static void job_fs_list(void *ud) {
    FsListJob *j = (FsListJob *)ud;
    DIR *d = opendir(j->path);
    if (!d) { j->err = errno; return; }
    int cap = 16;
    j->names = (char **)malloc((size_t)cap * sizeof(char *));
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (j->count == cap) {
            cap *= 2;
            j->names = (char **)realloc(j->names, (size_t)cap * sizeof(char *));
        }
        j->names[j->count++] = strdup(ent->d_name);
    }
    closedir(d);
}

typedef struct FsStatJob {
    char *path;
    bool exists;
    bool is_dir;
} FsStatJob;

static void cleanup_fs_stat(void *ud) {
    FsStatJob *j = (FsStatJob *)ud;
    free(j->path);
    free(j);
}

static void job_fs_stat(void *ud) {
    FsStatJob *j = (FsStatJob *)ud;
    struct stat st;
    if (stat(j->path, &st) == 0) {
        j->exists = true;
        j->is_dir = S_ISDIR(st.st_mode);
    }
}

static int mkdir_p(const char *path) {
    if (!*path) return ENOENT;
    char *tmp = strdup(path);
    size_t len = strlen(tmp);
    if (len > 1 && tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                int e = errno; free(tmp); return e;
            }
            *p = '/';
        }
    }
    int err = mkdir(tmp, 0755) == 0 ? 0 : errno;
    struct stat st;
    if (err == EEXIST && stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) err = 0;
    free(tmp);
    return err;
}

typedef struct FsMkdirJob {
    char *path;
    int err;
} FsMkdirJob;

static void cleanup_fs_mkdir(void *ud) {
    FsMkdirJob *j = (FsMkdirJob *)ud;
    free(j->path);
    free(j);
}

static void job_fs_mkdir(void *ud) {
    FsMkdirJob *j = (FsMkdirJob *)ud;
    j->err = mkdir_p(j->path);
}

// The result of a job that has only an error to report. Gives the job back.
static V fs_done(int err) {
    V res = err ? rt_err(vs(strerror(err))) : rt_ok(VUNIT);
    rt_release();
    return res;
}

V B_fs_read_file(V path) {
    if (!rt_c_string(path)) return rt_err(vs(RT_ERR_NUL));
    FsReadJob *j = (FsReadJob *)calloc(1, sizeof(FsReadJob));
    j->path = strdup(str(path));
    if (!rt_dirty_submit_owned(job_fs_read, cleanup_fs_read, j)) return rt_err(vs("dirty pool overloaded"));
    if (j->err != 0) return fs_done(j->err);
    if (j->len > 0 && !instar_valid_utf8((const unsigned char *)j->data, j->len)) {
        rt_release();
        return rt_err(vs("invalid UTF-8"));
    }
    V res = rt_ok(literal(j->data ? j->data : "", j->len));
    rt_release();
    return res;
}

V B_fs_write_file(V path, V text) {
    if (!rt_c_string(path)) return rt_err(vs(RT_ERR_NUL));
    FsWriteJob *j = (FsWriteJob *)calloc(1, sizeof(FsWriteJob));
    j->path = strdup(str(path));
    j->len = (size_t)size(text);
    j->data = (char *)malloc(j->len + 1);
    if (j->len > 0) memcpy(j->data, str(text), j->len);
    j->data[j->len] = '\0';
    if (!rt_dirty_submit_owned(job_fs_write, cleanup_fs_write, j)) return rt_err(vs("dirty pool overloaded"));
    return fs_done(j->err);
}

V B_fs_list_dir(V path) {
    if (!rt_c_string(path)) return rt_err(vs(RT_ERR_NUL));
    FsListJob *j = (FsListJob *)calloc(1, sizeof(FsListJob));
    j->path = strdup(str(path));
    if (!rt_dirty_submit_owned(job_fs_list, cleanup_fs_list, j)) return rt_err(vs("dirty pool overloaded"));
    if (j->err != 0) return fs_done(j->err);
    V out = VUNIT;
    LmFrame frame = {lm_top, &out, 1};
    lm_top = &frame;
    out = lm_list_sized(j->count);
    for (int i = 0; i < j->count; i++) lm_list_put(out, i, rt_text(j->names[i], strlen(j->names[i])));
    rt_release();
    return lm_return(&frame, rt_ok(out));
}

V B_fs_mkdir_all(V path) {
    if (!rt_c_string(path)) return rt_err(vs(RT_ERR_NUL));
    FsMkdirJob *j = (FsMkdirJob *)calloc(1, sizeof(FsMkdirJob));
    j->path = strdup(str(path));
    if (!rt_dirty_submit_owned(job_fs_mkdir, cleanup_fs_mkdir, j)) return rt_err(vs("dirty pool overloaded"));
    return fs_done(j->err);
}

static V fs_stat(V path, bool want_dir) {
    if (!rt_c_string(path)) return vb(false);
    FsStatJob *j = (FsStatJob *)calloc(1, sizeof(FsStatJob));
    j->path = strdup(str(path));
    if (!rt_dirty_submit_owned(job_fs_stat, cleanup_fs_stat, j)) return vb(false);
    bool ans = want_dir ? j->is_dir : j->exists;
    rt_release();
    return vb(ans);
}
V B_fs_exists(V path) { return fs_stat(path, false); }
V B_fs_is_dir(V path) { return fs_stat(path, true); }
