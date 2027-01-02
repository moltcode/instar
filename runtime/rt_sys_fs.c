#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_csprng.h"
#include "rt_sys_fs_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Extended Filesystem Operations (std::fs — offloaded to dirty pool)
// ---------------------------------------------------------------------------

#define RT_SYS_MAX_FILE_BYTES  (64ULL * 1024ULL * 1024ULL)

typedef enum {
    FS_READ,
    FS_WRITE,
    FS_WRITE_ATOMIC,
    FS_APPEND,
    FS_REMOVE,
    FS_REMOVE_FILE,
    FS_REMOVE_DIR,
    FS_TRY_EXISTS,
    FS_REMOVE_ALL,
    FS_RENAME,
    FS_COPY,
    FS_TEMP_DIR,
    FS_STAT,
} SysFsOpKind;

typedef struct SysFsOp {
    SysFsOpKind op;
    char *p1;
    char *p2;
    uint8_t *buf;
    size_t len;
    int64_t num_out;
    int err;
} SysFsOp;

char *sys_join2_heap(const char *a, const char *b) {
    if (!a || !a[0]) return strdup(b ? b : "");
    if (!b || !b[0]) return strdup(a);
    size_t al = strlen(a), bl = strlen(b);
    char *out = (char *)malloc(al + bl + 2);
    memcpy(out, a, al);
    out[al] = '/';
    memcpy(out + al + 1, b, bl + 1);
    return out;
}

static int sys_rm_rf(const char *path, int depth) {
    if (depth > 64) return ELOOP;
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : errno;
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0 ? 0 : errno;
    }
    DIR *d = opendir(path);
    if (!d) return errno;
    struct dirent *de;
    int err = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char *child = sys_join2_heap(path, de->d_name);
        err = sys_rm_rf(child, depth + 1);
        free(child);
        if (err != 0) break;
    }
    closedir(d);
    if (err == 0 && rmdir(path) != 0) err = errno;
    return err;
}

static int sys_write_all_fd(int fd, const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        off += (size_t)w;
    }
    return 0;
}

static void sys_fs_worker(void *ud) {
    SysFsOp *op = (SysFsOp *)ud;
    switch (op->op) {
    case FS_READ: { // read_bytes (chunked 32 KiB)
        int fd = open(op->p1, O_RDONLY | O_CLOEXEC);
        if (fd < 0) { op->err = errno; return; }
        struct stat st;
        if (fstat(fd, &st) != 0) { op->err = errno; close(fd); return; }
        if ((uint64_t)st.st_size > RT_SYS_MAX_FILE_BYTES) { op->err = EFBIG; close(fd); return; }
        size_t cap = st.st_size > 0 ? (size_t)st.st_size : 4096;
        op->buf = (uint8_t *)malloc(cap + 1);
        if (!op->buf) { op->err = ENOMEM; close(fd); return; }
        uint8_t chunk[32768];
        for (;;) {
            ssize_t r = read(fd, chunk, sizeof(chunk));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { op->err = errno; break; }
            if (r == 0) break;
            if (op->len + (size_t)r > RT_SYS_MAX_FILE_BYTES) { op->err = EFBIG; break; }
            if (op->len + (size_t)r > cap) {
                while (op->len + (size_t)r > cap) cap *= 2;
                uint8_t *next = realloc(op->buf, cap + 1);
                if (!next) { op->err = ENOMEM; break; }
                op->buf = next;
            }
            memcpy(op->buf + op->len, chunk, (size_t)r);
            op->len += (size_t)r;
        }
        close(fd);
        break;
    }
    case FS_WRITE: { // write_bytes
        int fd = open(op->p1, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) { op->err = errno; return; }
        op->err = sys_write_all_fd(fd, op->buf, op->len);
        close(fd);
        break;
    }
    case FS_WRITE_ATOMIC: { // write_atomic
        uint8_t rnd[6];
        if (!rt_csprng_fill(rnd, sizeof(rnd))) { op->err = EIO; return; }
        char tmp_path[PATH_MAX];
        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%02x%02x%02x%02x%02x%02x",
                 op->p1, rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
        int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0) { op->err = errno; return; }
        op->err = sys_write_all_fd(fd, op->buf, op->len);
        if (op->err == 0 && fsync(fd) != 0) op->err = errno;
        close(fd);
        if (op->err != 0) {
            unlink(tmp_path);
            return;
        }
        if (rename(tmp_path, op->p1) != 0) {
            op->err = errno;
            unlink(tmp_path);
        }
        break;
    }
    case FS_APPEND: { // append
        int fd = open(op->p1, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) { op->err = errno; return; }
        op->err = sys_write_all_fd(fd, op->buf, op->len);
        close(fd);
        break;
    }
    case FS_REMOVE: { // remove
        struct stat st;
        if (lstat(op->p1, &st) != 0) { op->err = errno; return; }
        int rc = S_ISDIR(st.st_mode) ? rmdir(op->p1) : unlink(op->p1);
        if (rc != 0) op->err = errno;
        break;
    }
    case FS_REMOVE_FILE:
        if (unlink(op->p1) != 0) op->err = errno;
        break;
    case FS_REMOVE_DIR:
        if (rmdir(op->p1) != 0) op->err = errno;
        break;
    case FS_TRY_EXISTS: {
        struct stat st;
        if (stat(op->p1, &st) == 0) {
            op->num_out = 1;
        } else if (errno != ENOENT && errno != ENOTDIR) {
            op->err = errno;
        }
        break;
    }
    case FS_REMOVE_ALL: { // remove_all
        op->err = sys_rm_rf(op->p1, 0);
        break;
    }
    case FS_RENAME: { // rename
        if (rename(op->p1, op->p2) != 0) op->err = errno;
        break;
    }
    case FS_COPY: { // copy (32 KiB streaming chunks -> O(1) memory)
        int sfd = open(op->p1, O_RDONLY | O_CLOEXEC);
        if (sfd < 0) { op->err = errno; return; }
        struct stat st, dt;
        if (fstat(sfd, &st) != 0) op->err = errno;
        else if (S_ISDIR(st.st_mode)) op->err = EISDIR;
        if (op->err != 0) { close(sfd); return; }
        int dfd = open(op->p2, O_WRONLY | O_CREAT | O_CLOEXEC, st.st_mode & 0777);
        if (dfd < 0) { op->err = errno; close(sfd); return; }
        // Emptying the target first would lose a file that is copied onto itself, under this
        // name or another. It already holds what the copy should.
        if (fstat(dfd, &dt) != 0) op->err = errno;
        bool same = op->err == 0 && st.st_dev == dt.st_dev && st.st_ino == dt.st_ino;
        if (op->err == 0 && !same && S_ISREG(dt.st_mode) && ftruncate(dfd, 0) != 0) op->err = errno;
        if (same || op->err != 0) { close(dfd); close(sfd); return; }
        uint8_t chunk[32768];
        for (;;) {
            ssize_t r = read(sfd, chunk, sizeof(chunk));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { op->err = errno; break; }
            if (r == 0) break;
            op->err = sys_write_all_fd(dfd, chunk, (size_t)r);
            if (op->err != 0) break;
        }
        close(dfd);
        close(sfd);
        break;
    }
    case FS_TEMP_DIR: { // temp_dir
        const char *tmp_base = getenv("TMPDIR");
        if (!tmp_base || !tmp_base[0]) tmp_base = "/tmp";
        size_t bl = strlen(tmp_base);
        while (bl > 1 && tmp_base[bl - 1] == '/') bl--;
        char tmpl[PATH_MAX];
        snprintf(tmpl, sizeof(tmpl), "%.*s/%sXXXXXX", (int)bl, tmp_base,
                 (op->p1 && op->p1[0]) ? op->p1 : "instar-");
        char *res = mkdtemp(tmpl);
        if (!res) op->err = errno;
        else op->p2 = strdup(res);
        break;
    }
    case FS_STAT: { // size / mtime_ms
        struct stat st;
        if (stat(op->p1, &st) != 0) { op->err = errno; return; }
        op->num_out = (op->len == 1) ? (sys_stat_mtime_ns(&st) / 1000000LL) : (int64_t)st.st_size;
        break;
    }
    }
}

static void sys_fs_free(SysFsOp *op) {
    free(op->p1);
    free(op->p2);
    free(op->buf);
    free(op);
}

static void sys_fs_cleanup(void *ud) {
    if (ud) sys_fs_free((SysFsOp *)ud);
}

// `p2` is VUNIT for the operations that take one path.
static V sys_run_fs_unit(SysFsOpKind code, V p1, V p2, const uint8_t *data, size_t len) {
    if (!rt_c_string(p1) || (p2.kind != V_UNIT && !rt_c_string(p2))) return rt_err(vs(RT_ERR_NUL));
    SysFsOp *op = (SysFsOp *)calloc(1, sizeof(SysFsOp));
    op->op = code;
    op->p1 = strdup(str(p1));
    if (p2.kind != V_UNIT) op->p2 = strdup(str(p2));
    if (data && len > 0) {
        op->buf = (uint8_t *)malloc(len);
        memcpy(op->buf, data, len);
        op->len = len;
    }
    if (!rt_dirty_submit_owned(sys_fs_worker, sys_fs_cleanup, op)) return rt_err(vs("dirty pool overloaded"));
    int err = op->err;
    rt_release();
    return err == 0 ? rt_ok(VUNIT) : rt_err(vs(strerror(err)));
}

static V sys_fs_read_bytes(int n, V *args, bool typed_error) {
    if (n < 1) return rt_err(typed_error ? vi(EINVAL) : vs("invalid arguments"));
    if (!rt_c_string(args[0])) return rt_err(typed_error ? vi(EINVAL) : vs(RT_ERR_NUL));
    SysFsOp *op = (SysFsOp *)calloc(1, sizeof(SysFsOp));
    if (!op) return rt_err(typed_error ? vi(ENOMEM) : vs("out of memory"));
    op->op = FS_READ;
    op->p1 = strdup(str(args[0]));
    if (!op->p1) {
        free(op);
        return rt_err(typed_error ? vi(ENOMEM) : vs("out of memory"));
    }
    bool ran = rt_dirty_submit_owned(sys_fs_worker, sys_fs_cleanup, op);
    if (!ran || op->err != 0) {
        V e = rt_err(typed_error ? vi(ran ? op->err : EAGAIN) :
                                  vs(!ran ? "dirty pool overloaded" : strerror(op->err)));
        rt_release();
        return e;
    }
    V res = rt_ok(v_bytes(op->buf ? op->buf : (const uint8_t *)"", op->len));
    rt_release();
    return res;
}

V instar_sys_fs_read_bytes(int n, V *args) {
    return sys_fs_read_bytes(n, args, false);
}

V instar_sys_fs_read_bytes_errno(int n, V *args) {
    return sys_fs_read_bytes(n, args, true);
}

V instar_sys_fs_write_bytes(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_WRITE, args[0], VUNIT, v_bytes_ptr(args[1]), v_bytes_len(args[1]));
}

V instar_sys_fs_write_atomic(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_WRITE_ATOMIC, args[0], VUNIT, v_bytes_ptr(args[1]), v_bytes_len(args[1]));
}

V instar_sys_fs_append(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_APPEND, args[0], VUNIT, (const uint8_t *)str(args[1]), (size_t)size(args[1]));
}

V instar_sys_fs_remove(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_REMOVE, args[0], VUNIT, NULL, 0);
}

V instar_sys_fs_remove_file(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_REMOVE_FILE, args[0], VUNIT, NULL, 0);
}

V instar_sys_fs_remove_dir(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_REMOVE_DIR, args[0], VUNIT, NULL, 0);
}

V instar_sys_fs_try_exists(int n, V *args) {
    if (n < 1 || !rt_c_string(args[0])) return rt_err(vs("invalid path"));
    SysFsOp *op = (SysFsOp *)calloc(1, sizeof(SysFsOp));
    if (!op) return rt_err(vs("out of memory"));
    op->op = FS_TRY_EXISTS;
    op->p1 = strdup(str(args[0]));
    if (!op->p1) {
        free(op);
        return rt_err(vs("out of memory"));
    }
    if (!rt_dirty_submit_owned(sys_fs_worker, sys_fs_cleanup, op))
        return rt_err(vs("dirty pool overloaded"));
    int err = op->err;
    bool exists = op->num_out != 0;
    rt_release();
    return err ? rt_err(vs(strerror(err))) : rt_ok(vb(exists));
}

V instar_sys_fs_remove_all(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_REMOVE_ALL, args[0], VUNIT, NULL, 0);
}

V instar_sys_fs_rename(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_RENAME, args[0], args[1], NULL, 0);
}

V instar_sys_fs_copy(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    return sys_run_fs_unit(FS_COPY, args[0], args[1], NULL, 0);
}

V instar_sys_fs_temp_dir(int n, V *args) {
    // The prefix names the new directory. A separator would place it somewhere else.
    if (n >= 1 && (!rt_c_string(args[0]) || strchr(str(args[0]), '/')))
        return rt_err(vs("temp_dir prefix must not contain '/' or a NUL byte"));
    SysFsOp *op = (SysFsOp *)calloc(1, sizeof(SysFsOp));
    op->op = FS_TEMP_DIR;
    op->p1 = strdup(n >= 1 ? str(args[0]) : "instar-");
    bool ran = rt_dirty_submit_owned(sys_fs_worker, sys_fs_cleanup, op);
    if (!ran || op->err != 0 || !op->p2) {
        V e = rt_err(vs(!ran ? "dirty pool overloaded" : strerror(op->err)));
        rt_release();
        return e;
    }
    V res = rt_ok(rt_text(op->p2, strlen(op->p2)));
    rt_release();
    return res;
}

static V sys_fs_stat_num(V path, size_t mode_flag) {
    if (!rt_c_string(path)) return rt_err(vs(RT_ERR_NUL));
    SysFsOp *op = (SysFsOp *)calloc(1, sizeof(SysFsOp));
    op->op = FS_STAT;
    op->p1 = strdup(str(path));
    op->len = mode_flag;
    bool ran = rt_dirty_submit_owned(sys_fs_worker, sys_fs_cleanup, op);
    if (!ran || op->err != 0) {
        V e = rt_err(vs(!ran ? "dirty pool overloaded" : strerror(op->err)));
        rt_release();
        return e;
    }
    int64_t val = op->num_out;
    rt_release();
    return rt_ok(vi(val));
}

V instar_sys_fs_size(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_fs_stat_num(args[0], 0);
}

V instar_sys_fs_mtime_ms(int n, V *args) {
    if (n < 1) return rt_err(vs("invalid arguments"));
    return sys_fs_stat_num(args[0], 1);
}
