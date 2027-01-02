#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_fs_internal.h"
#include "rt_sys_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

// ---------------------------------------------------------------------------
// POSIX Metadata, Clonefile, and Generational Open-File Handles (std::fs)
// ---------------------------------------------------------------------------

enum {
    RT_FS_MAX_FDS = 512,
    RT_FS_MAX_IO_BYTES = 4 * 1024 * 1024,
};

typedef struct RtFsSlot {
    bool in_use;
    bool closing;
    uint32_t gen;
    int active_ops;
    int fd;
} RtFsSlot;

static pthread_mutex_t g_fs_fd_mu = PTHREAD_MUTEX_INITIALIZER;
static RtFsSlot g_fs_slots[RT_FS_MAX_FDS];

static int64_t fs_pack_handle(uint32_t idx, uint32_t gen) {
    return (int64_t)(((uint64_t)gen << 16) | (uint64_t)(idx & 0xFFFFU));
}

static int64_t fs_alloc_slot(int fd, char *err, size_t err_cap) {
    pthread_mutex_lock(&g_fs_fd_mu);
    int found = -1;
    for (int i = 0; i < RT_FS_MAX_FDS; i++) {
        if (!g_fs_slots[i].in_use) { found = i; break; }
    }
    if (found < 0) {
        pthread_mutex_unlock(&g_fs_fd_mu);
        snprintf(err, err_cap, "open file handle limit exceeded (%d)", RT_FS_MAX_FDS);
        return -1;
    }
    RtFsSlot *s = &g_fs_slots[found];
    s->gen++;
    if (s->gen == 0) s->gen = 1;
    s->in_use = true;
    s->closing = false;
    s->active_ops = 0;
    s->fd = fd;
    int64_t h = fs_pack_handle((uint32_t)found, s->gen);
    pthread_mutex_unlock(&g_fs_fd_mu);
    return h;
}

static RtFsSlot *fs_acquire(int64_t handle) {
    if (handle <= 0) return NULL;
    uint32_t idx = (uint32_t)((uint64_t)handle & 0xFFFFU);
    uint32_t gen = (uint32_t)((uint64_t)handle >> 16);
    if (idx >= RT_FS_MAX_FDS || gen == 0) return NULL;
    pthread_mutex_lock(&g_fs_fd_mu);
    RtFsSlot *s = &g_fs_slots[idx];
    if (!s->in_use || s->closing || s->gen != gen || s->fd < 0) {
        pthread_mutex_unlock(&g_fs_fd_mu);
        return NULL;
    }
    s->active_ops++;
    pthread_mutex_unlock(&g_fs_fd_mu);
    return s;
}

static void fs_release(RtFsSlot *s) {
    if (!s) return;
    int close_fd = -1;
    pthread_mutex_lock(&g_fs_fd_mu);
    if (s->active_ops > 0) s->active_ops--;
    if (s->closing && s->active_ops == 0 && s->in_use) {
        close_fd = s->fd;
        s->fd = -1;
        s->in_use = false;
        s->closing = false;
        s->gen++;
        if (s->gen == 0) s->gen = 1;
    }
    pthread_mutex_unlock(&g_fs_fd_mu);
    if (close_fd >= 0) close(close_fd);
}

static bool fs_close_handle(int64_t handle) {
    if (handle <= 0) return false;
    uint32_t idx = (uint32_t)((uint64_t)handle & 0xFFFFU);
    uint32_t gen = (uint32_t)((uint64_t)handle >> 16);
    if (idx >= RT_FS_MAX_FDS || gen == 0) return false;
    int close_fd = -1;
    pthread_mutex_lock(&g_fs_fd_mu);
    RtFsSlot *s = &g_fs_slots[idx];
    if (!s->in_use || s->closing || s->gen != gen) {
        pthread_mutex_unlock(&g_fs_fd_mu);
        return false;
    }
    s->closing = true;
    if (s->active_ops == 0) {
        close_fd = s->fd;
        s->fd = -1;
        s->in_use = false;
        s->closing = false;
        s->gen++;
        if (s->gen == 0) s->gen = 1;
    }
    pthread_mutex_unlock(&g_fs_fd_mu);
    if (close_fd >= 0) close(close_fd);
    return true;
}

void sys_fs_fd_cleanup_all(void) {
    pthread_mutex_lock(&g_fs_fd_mu);
    for (int i = 0; i < RT_FS_MAX_FDS; i++) {
        RtFsSlot *s = &g_fs_slots[i];
        if (s->in_use) {
            if (s->fd >= 0) { close(s->fd); s->fd = -1; }
            s->in_use = false;
            s->closing = false;
            s->active_ops = 0;
            s->gen++;
            if (s->gen == 0) s->gen = 1;
        }
    }
    pthread_mutex_unlock(&g_fs_fd_mu);
}

static const char *stat_kind_name(mode_t m) {
    if (S_ISREG(m)) return "file";
    if (S_ISDIR(m)) return "dir";
    if (S_ISLNK(m)) return "symlink";
    if (S_ISFIFO(m)) return "fifo";
    if (S_ISSOCK(m)) return "socket";
    if (S_ISCHR(m)) return "char";
    if (S_ISBLK(m)) return "block";
    return "other";
}

static int64_t stat_atime_ns(const struct stat *st) {
#ifdef __APPLE__
    return (int64_t)st->st_atimespec.tv_sec * 1000000000LL + st->st_atimespec.tv_nsec;
#else
    return (int64_t)st->st_atim.tv_sec * 1000000000LL + st->st_atim.tv_nsec;
#endif
}

static int64_t stat_ctime_ns(const struct stat *st) {
#ifdef __APPLE__
    return (int64_t)st->st_ctimespec.tv_sec * 1000000000LL + st->st_ctimespec.tv_nsec;
#else
    return (int64_t)st->st_ctim.tv_sec * 1000000000LL + st->st_ctim.tv_nsec;
#endif
}

static V stat_to_record(const struct stat *st) {
    static const char *keys[11] = {
        "kind", "mode", "size", "nlink", "uid", "gid",
        "ino", "dev", "atime_ns", "mtime_ns", "ctime_ns"
    };
    V vals[11] = {
        VUNIT,
        vi((int64_t)st->st_mode),
        vi((int64_t)st->st_size),
        vi((int64_t)st->st_nlink),
        vi((int64_t)st->st_uid),
        vi((int64_t)st->st_gid),
        vi((int64_t)st->st_ino),
        vi((int64_t)st->st_dev),
        vi(stat_atime_ns(st)),
        vi(sys_stat_mtime_ns(st)),
        vi(stat_ctime_ns(st)),
    };
    LmFrame fr = {lm_top, vals, 11};
    lm_top = &fr;
    vals[0] = vs(stat_kind_name(st->st_mode));
    return lm_return(&fr, record("StatInfo", 11, keys, vals, VUNIT));
}

// ---------------------------------------------------------------------------
// Dirty-pool worker for POSIX metadata & file handle operations
// ---------------------------------------------------------------------------

typedef enum {
    FSX_LSTAT,
    FSX_STAT,
    FSX_FSTAT,
    FSX_CHMOD,
    FSX_SYMLINK,
    FSX_LINK,
    FSX_READLINK,
    FSX_TRUNCATE,
    FSX_UTIMES,
    FSX_MKDIR,
    FSX_CLONE,
    FSX_OPEN,
    FSX_PREAD,
    FSX_PWRITE,
    FSX_FTRUNCATE,
    FSX_FSYNC,
    FSX_FLOCK,
} FsPosixKind;

typedef struct FsPosixJob {
    FsPosixKind op;
    char *p1;
    char *p2;
    RtFsSlot *slot;
    int64_t a1;
    int64_t a2;
    int64_t a3;
    uint8_t *buf;
    size_t len;
    struct stat st;
    int64_t handle_out;
    int64_t num_out;
    bool bool_out;
    int err;
    char err_msg[256];
} FsPosixJob;

static void fsx_cleanup(void *ud) {
    FsPosixJob *j = (FsPosixJob *)ud;
    if (!j) return;
    if (j->slot) fs_release(j->slot);
    if (j->handle_out > 0) (void)fs_close_handle(j->handle_out);
    free(j->p1);
    free(j->p2);
    free(j->buf);
    free(j);
}

static int fsx_copy_nofollow(const char *src, const char *dst) {
    int sfd = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (sfd < 0) return errno;
    struct stat st;
    if (fstat(sfd, &st) != 0) { int e = errno; close(sfd); return e; }
    if (!S_ISREG(st.st_mode)) { close(sfd); return EINVAL; }
    int dfd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, st.st_mode & 0777);
    if (dfd < 0) { int e = errno; close(sfd); return e; }
    uint8_t chunk[32768];
    int err = 0;
    for (;;) {
        ssize_t r = read(sfd, chunk, sizeof(chunk));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { err = errno; break; }
        if (r == 0) break;
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(dfd, chunk + off, (size_t)r - off);
            if (w < 0 && errno == EINTR) continue;
            if (w < 0) { err = errno; break; }
            off += (size_t)w;
        }
        if (err != 0) break;
    }
    close(dfd);
    close(sfd);
    if (err != 0) (void)unlink(dst);
    return err;
}

static void fsx_worker(void *ud) {
    FsPosixJob *j = (FsPosixJob *)ud;
    switch (j->op) {
    case FSX_LSTAT:
        if (lstat(j->p1, &j->st) != 0) j->err = errno;
        break;
    case FSX_STAT:
        if (stat(j->p1, &j->st) != 0) j->err = errno;
        break;
    case FSX_FSTAT:
        if (fstat(j->slot->fd, &j->st) != 0) j->err = errno;
        break;
    case FSX_CHMOD: {
        mode_t m = (mode_t)(j->a1 & 07777);
#ifdef __APPLE__
        if (fchmodat(AT_FDCWD, j->p1, m, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOTSUP) {
                if (chmod(j->p1, m) != 0) j->err = errno;
            } else {
                j->err = errno;
            }
        }
#else
        if (chmod(j->p1, m) != 0) j->err = errno;
#endif
        break;
    }
    case FSX_SYMLINK:
        if (symlink(j->p1, j->p2) != 0) j->err = errno;
        break;
    case FSX_LINK:
        if (link(j->p1, j->p2) != 0) j->err = errno;
        break;
    case FSX_READLINK: {
        char linkbuf[PATH_MAX + 1];
        ssize_t n = readlink(j->p1, linkbuf, PATH_MAX);
        if (n < 0) { j->err = errno; break; }
        linkbuf[n] = '\0';
        j->p2 = strdup(linkbuf);
        if (!j->p2) j->err = ENOMEM;
        break;
    }
    case FSX_TRUNCATE:
        if (truncate(j->p1, (off_t)j->a1) != 0) j->err = errno;
        break;
    case FSX_UTIMES: {
        struct timespec ts[2];
        if (j->a1 < 0) {
            ts[0].tv_sec = 0;
            ts[0].tv_nsec = UTIME_OMIT;
        } else {
            ts[0].tv_sec = (time_t)(j->a1 / 1000000000LL);
            ts[0].tv_nsec = (long)(j->a1 % 1000000000LL);
        }
        if (j->a2 < 0) {
            ts[1].tv_sec = 0;
            ts[1].tv_nsec = UTIME_OMIT;
        } else {
            ts[1].tv_sec = (time_t)(j->a2 / 1000000000LL);
            ts[1].tv_nsec = (long)(j->a2 % 1000000000LL);
        }
        if (utimensat(AT_FDCWD, j->p1, ts, AT_SYMLINK_NOFOLLOW) != 0) j->err = errno;
        break;
    }
    case FSX_MKDIR:
        if (mkdir(j->p1, (mode_t)(j->a1 & 07777)) != 0) j->err = errno;
        break;
    case FSX_CLONE: {
#ifdef __APPLE__
        if (clonefile(j->p1, j->p2, CLONE_NOFOLLOW) == 0) break;
        int ce = errno;
        if (ce != EXDEV && ce != ENOTSUP && ce != EINVAL && ce != EOPNOTSUPP) {
            j->err = ce;
            break;
        }
#endif
        j->err = fsx_copy_nofollow(j->p1, j->p2);
        break;
    }
    case FSX_OPEN: {
        int flags = (int)j->a1 | O_NOFOLLOW | O_CLOEXEC;
        mode_t mode = (mode_t)(j->a2 & 07777);
        int fd = open(j->p1, flags, mode);
        if (fd < 0) { j->err = errno; break; }
        int64_t h = fs_alloc_slot(fd, j->err_msg, sizeof(j->err_msg));
        if (h < 0) {
            close(fd);
            j->err = EMFILE;
            break;
        }
        j->handle_out = h;
        break;
    }
    case FSX_PREAD: {
        size_t want = j->len;
        if (want == 0) break;
        j->buf = (uint8_t *)malloc(want);
        if (!j->buf) { j->err = ENOMEM; break; }
        size_t got = 0;
        while (got < want) {
            ssize_t r = pread(j->slot->fd, j->buf + got, want - got, (off_t)(j->a1 + (int64_t)got));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) { j->err = errno; break; }
            if (r == 0) break;
            got += (size_t)r;
        }
        j->len = got;
        break;
    }
    case FSX_PWRITE: {
        size_t off = 0;
        while (off < j->len) {
            ssize_t w = pwrite(j->slot->fd, j->buf + off, j->len - off, (off_t)(j->a1 + (int64_t)off));
            if (w < 0 && errno == EINTR) continue;
            if (w < 0) { j->err = errno; break; }
            off += (size_t)w;
        }
        j->num_out = (int64_t)off;
        break;
    }
    case FSX_FTRUNCATE:
        if (ftruncate(j->slot->fd, (off_t)j->a1) != 0) j->err = errno;
        break;
    case FSX_FSYNC:
        if (fsync(j->slot->fd) != 0) j->err = errno;
        break;
    case FSX_FLOCK: {
        int op = (j->a1 ? LOCK_EX : LOCK_SH) | (j->a2 ? LOCK_NB : 0);
        int rc;
        do {
            rc = flock(j->slot->fd, op);
        } while (rc < 0 && errno == EINTR);
        if (rc == 0) {
            j->bool_out = true;
        } else if (errno == EWOULDBLOCK) {
            j->bool_out = false;
        } else {
            j->err = errno;
        }
        break;
    }
    }
}

static V fsx_err_v(const FsPosixJob *j, bool ran) {
    if (!ran) return rt_err(vs("dirty pool overloaded"));
    if (j->err_msg[0]) return rt_err(vs(j->err_msg));
    return rt_err(vs(strerror(j->err)));
}

static V fsx_run_stat(FsPosixKind kind, V path_v) {
    if (!rt_c_string(path_v)) return rt_err(vs(RT_ERR_NUL));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = kind;
    j->p1 = strdup(str(path_v));
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    struct stat st = j->st;
    rt_release();
    return rt_ok(stat_to_record(&st));
}

V instar_sys_fs_lstat(int n, V *args) {
    if (n < 1) return rt_err(vs("fs::lstat expects (path)"));
    return fsx_run_stat(FSX_LSTAT, args[0]);
}

V instar_sys_fs_stat(int n, V *args) {
    if (n < 1) return rt_err(vs("fs::stat expects (path)"));
    return fsx_run_stat(FSX_STAT, args[0]);
}

V instar_sys_fs_fstat(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("fs::fstat expects (handle)"));
    RtFsSlot *s = fs_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed file handle"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) { fs_release(s); return rt_err(vs("out of memory")); }
    j->op = FSX_FSTAT;
    j->slot = s;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    struct stat st = j->st;
    rt_release();
    return rt_ok(stat_to_record(&st));
}

V instar_sys_fs_chmod(int n, V *args) {
    if (n < 2 || !rt_c_string(args[0]) || args[1].kind != V_INT)
        return rt_err(vs("fs::chmod expects (path, mode)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_CHMOD;
    j->p1 = strdup(str(args[0]));
    j->a1 = args[1].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_symlink(int n, V *args) {
    if (n < 2 || !rt_c_string(args[0]) || !rt_c_string(args[1]))
        return rt_err(vs("fs::symlink expects (target, link_path)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_SYMLINK;
    j->p1 = strdup(str(args[0]));
    j->p2 = strdup(str(args[1]));
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_link(int n, V *args) {
    if (n < 2 || !rt_c_string(args[0]) || !rt_c_string(args[1]))
        return rt_err(vs("fs::link expects (existing_path, link_path)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_LINK;
    j->p1 = strdup(str(args[0]));
    j->p2 = strdup(str(args[1]));
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_readlink(int n, V *args) {
    if (n < 1 || !rt_c_string(args[0])) return rt_err(vs("fs::readlink expects (path)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_READLINK;
    j->p1 = strdup(str(args[0]));
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0 || !j->p2) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    V res = rt_ok(rt_text(j->p2, strlen(j->p2)));
    rt_release();
    return res;
}

V instar_sys_fs_truncate(int n, V *args) {
    if (n < 2 || !rt_c_string(args[0]) || args[1].kind != V_INT || args[1].i < 0)
        return rt_err(vs("fs::truncate expects (path, non-negative size)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_TRUNCATE;
    j->p1 = strdup(str(args[0]));
    j->a1 = args[1].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_utimes(int n, V *args) {
    if (n < 3 || !rt_c_string(args[0]) || args[1].kind != V_INT || args[2].kind != V_INT)
        return rt_err(vs("fs::utimes expects (path, atime_ns, mtime_ns)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_UTIMES;
    j->p1 = strdup(str(args[0]));
    j->a1 = args[1].i;
    j->a2 = args[2].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_mkdir(int n, V *args) {
    if (n < 2 || !rt_c_string(args[0]) || args[1].kind != V_INT)
        return rt_err(vs("fs::mkdir expects (path, mode)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_MKDIR;
    j->p1 = strdup(str(args[0]));
    j->a1 = args[1].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_clone(int n, V *args) {
    if (n < 2 || !rt_c_string(args[0]) || !rt_c_string(args[1]))
        return rt_err(vs("fs::clone expects (src, dst)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_CLONE;
    j->p1 = strdup(str(args[0]));
    j->p2 = strdup(str(args[1]));
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_is_case_insensitive(int n, V *args) {
    if (n < 1 || !rt_c_string(args[0])) return vb(false);
#ifdef _PC_CASE_SENSITIVE
    long r = pathconf(str(args[0]), _PC_CASE_SENSITIVE);
    return vb(r == 0);
#else
    (void)args;
    return vb(false);
#endif
}

static V sys_fs_open_ro(int n, V *args, bool typed_error) {
    if (n < 1 || !rt_c_string(args[0]))
        return rt_err(typed_error ? vi(EINVAL) : vs("fs::open_ro expects (path)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(typed_error ? vi(ENOMEM) : vs("out of memory"));
    j->op = FSX_OPEN;
    j->p1 = strdup(str(args[0]));
    if (!j->p1) {
        free(j);
        return rt_err(typed_error ? vi(ENOMEM) : vs("out of memory"));
    }
    j->a1 = O_RDONLY;
    j->a2 = 0;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = typed_error ? rt_err(vi(ran ? j->err : EAGAIN)) : fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    int64_t h = j->handle_out;
    j->handle_out = 0;
    rt_release();
    return rt_ok(vi(h));
}

V instar_sys_fs_open_ro(int n, V *args) {
    return sys_fs_open_ro(n, args, false);
}

V instar_sys_fs_open_ro_errno(int n, V *args) {
    return sys_fs_open_ro(n, args, true);
}

V instar_sys_fs_open_rw(int n, V *args) {
    if (n < 4 || !rt_c_string(args[0]) || args[1].kind != V_BOOL || args[2].kind != V_BOOL || args[3].kind != V_INT)
        return rt_err(vs("fs::open_rw expects (path, create, excl, mode)"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) return rt_err(vs("out of memory"));
    j->op = FSX_OPEN;
    j->p1 = strdup(str(args[0]));
    int flags = O_RDWR;
    if (args[1].i) flags |= O_CREAT;
    if (args[2].i) flags |= O_EXCL;
    j->a1 = flags;
    j->a2 = args[3].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    int64_t h = j->handle_out;
    j->handle_out = 0;
    rt_release();
    return rt_ok(vi(h));
}

V instar_sys_fs_pread(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_INT || args[2].kind != V_INT)
        return rt_err(vs("fs::pread expects (handle, offset, count)"));
    if (args[1].i < 0 || args[2].i < 0 || args[2].i > RT_FS_MAX_IO_BYTES)
        return rt_err(vs("fs::pread offset or count out of range"));
    RtFsSlot *s = fs_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed file handle"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) { fs_release(s); return rt_err(vs("out of memory")); }
    j->op = FSX_PREAD;
    j->slot = s;
    j->a1 = args[1].i;
    j->len = (size_t)args[2].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    V res = rt_ok(v_bytes(j->buf ? j->buf : (const uint8_t *)"", j->len));
    rt_release();
    return res;
}

V instar_sys_fs_pwrite(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_INT || args[2].kind != V_BYTES)
        return rt_err(vs("fs::pwrite expects (handle, offset, bytes)"));
    size_t len = v_bytes_len(args[2]);
    if (args[1].i < 0 || len > RT_FS_MAX_IO_BYTES)
        return rt_err(vs("fs::pwrite offset or size out of range"));
    RtFsSlot *s = fs_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed file handle"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) { fs_release(s); return rt_err(vs("out of memory")); }
    j->op = FSX_PWRITE;
    j->slot = s;
    j->a1 = args[1].i;
    j->len = len;
    if (len > 0) {
        j->buf = (uint8_t *)malloc(len);
        if (!j->buf) { fsx_cleanup(j); return rt_err(vs("out of memory")); }
        memcpy(j->buf, v_bytes_ptr(args[2]), len);
    }
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    int64_t written = j->num_out;
    rt_release();
    return rt_ok(vi(written));
}

V instar_sys_fs_ftruncate(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT || args[1].i < 0)
        return rt_err(vs("fs::ftruncate expects (handle, non-negative size)"));
    RtFsSlot *s = fs_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed file handle"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) { fs_release(s); return rt_err(vs("out of memory")); }
    j->op = FSX_FTRUNCATE;
    j->slot = s;
    j->a1 = args[1].i;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_fsync(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT)
        return rt_err(vs("fs::fsync expects (handle)"));
    RtFsSlot *s = fs_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed file handle"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) { fs_release(s); return rt_err(vs("out of memory")); }
    j->op = FSX_FSYNC;
    j->slot = s;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    V res = (ran && j->err == 0) ? rt_ok(VUNIT) : fsx_err_v(j, ran);
    rt_release();
    return res;
}

V instar_sys_fs_flock(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_BOOL || args[2].kind != V_BOOL)
        return rt_err(vs("fs::flock expects (handle, exclusive, nonblocking)"));
    RtFsSlot *s = fs_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed file handle"));
    FsPosixJob *j = (FsPosixJob *)calloc(1, sizeof(FsPosixJob));
    if (!j) { fs_release(s); return rt_err(vs("out of memory")); }
    j->op = FSX_FLOCK;
    j->slot = s;
    j->a1 = args[1].i ? 1 : 0;
    j->a2 = args[2].i ? 1 : 0;
    bool ran = rt_dirty_submit_owned(fsx_worker, fsx_cleanup, j);
    if (!ran || j->err != 0) {
        V e = fsx_err_v(j, ran);
        rt_release();
        return e;
    }
    bool locked = j->bool_out;
    rt_release();
    return rt_ok(vb(locked));
}

V instar_sys_fs_close(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT)
        return rt_err(vs("fs::close expects (handle)"));
    if (!fs_close_handle(args[0].i))
        return rt_err(vs("invalid or already closed file handle"));
    return rt_ok(VUNIT);
}
