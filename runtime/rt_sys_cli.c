#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// CLI & Local IPC Primitives (std::cli)
//
// RAM accounting (Golden Rule 2):
//   - Zero static or global allocations.
//   - Stdin reads are strictly bounded:
//       INSTAR_CLI_MAX_STDIN_BYTES = 4 MiB (4,194,304 B; matches Json codec cap)
//       INSTAR_CLI_MAX_FRAME_BYTES = 1 MiB (1,048,576 B; Chrome Native Host cap)
//   - Temporary read buffer is freed immediately after constructing V_BYTES.
//   - Unix domain sockets reuse the bounded RtNetSlot pool (zero extra slots).
// ---------------------------------------------------------------------------

#define INSTAR_CLI_MAX_STDIN_BYTES (4 * 1024 * 1024)
#define INSTAR_CLI_MAX_FRAME_BYTES (1 * 1024 * 1024)

V instar_cli_exit(int n, V *args) {
    int code = (n >= 1 && args[0].kind == V_INT) ? (int)(args[0].i & 0xFF) : 1;
    fflush(stdout);
    fflush(stderr);
    exit(code);
}

V instar_cli_pid(int n, V *args) {
    (void)n;
    (void)args;
    return vi((int64_t)getpid());
}

V instar_cli_chmod(int n, V *args) {
    if (n < 2 || args[0].kind != V_STRING || args[1].kind != V_INT)
        return rt_err(vs("cli::chmod expects (path: String, mode: Int)"));
    size_t plen = (size_t)size(args[0]);
    const char *p = str(args[0]);
    if (plen == 0 || plen > 4096 || memchr(p, '\0', plen))
        return rt_err(vs("cli::chmod invalid path"));
    char buf[4097];
    memcpy(buf, p, plen);
    buf[plen] = '\0';
    if (chmod(buf, (mode_t)(args[1].i & 07777)) != 0)
        return rt_err(vs(strerror(errno)));
    return rt_ok(VUNIT);
}

typedef struct CliStdinJob {
    size_t max_bytes;
    bool exact;
    uint8_t *buf;
    size_t len;
    bool eof_at_zero;
    bool ok;
    char err[128];
} CliStdinJob;

static void cli_stdin_cleanup(void *ud) {
    CliStdinJob *j = (CliStdinJob *)ud;
    if (!j) return;
    free(j->buf);
    free(j);
}

static void cli_stdin_worker(void *ud) {
    CliStdinJob *j = (CliStdinJob *)ud;
    if (j->exact) {
        if (j->max_bytes == 0) {
            j->ok = true;
            return;
        }
        j->buf = (uint8_t *)malloc(j->max_bytes);
        if (!j->buf) {
            snprintf(j->err, sizeof(j->err), "out of memory");
            return;
        }
        size_t got = 0;
        while (got < j->max_bytes) {
            ssize_t r = read(STDIN_FILENO, j->buf + got, j->max_bytes - got);
            if (r < 0) {
                if (errno == EINTR) continue;
                snprintf(j->err, sizeof(j->err), "stdin read failed: %s", strerror(errno));
                return;
            }
            if (r == 0) {
                if (got == 0) {
                    j->eof_at_zero = true;
                    j->ok = true;
                } else {
                    snprintf(j->err, sizeof(j->err), "unexpected eof on stdin frame");
                }
                return;
            }
            got += (size_t)r;
        }
        j->len = got;
        j->ok = true;
        return;
    }

    size_t cap = j->max_bytes < 16384 ? (j->max_bytes + 1) : 16384;
    j->buf = (uint8_t *)malloc(cap);
    if (!j->buf) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        return;
    }
    size_t got = 0;
    for (;;) {
        if (got == cap) {
            size_t next_cap = cap * 2;
            if (next_cap > j->max_bytes + 1) next_cap = j->max_bytes + 1;
            if (next_cap <= cap) {
                snprintf(j->err, sizeof(j->err), "stdin exceeds max_bytes limit");
                return;
            }
            uint8_t *nb = (uint8_t *)realloc(j->buf, next_cap);
            if (!nb) {
                snprintf(j->err, sizeof(j->err), "out of memory");
                return;
            }
            j->buf = nb;
            cap = next_cap;
        }
        ssize_t r = read(STDIN_FILENO, j->buf + got, cap - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            snprintf(j->err, sizeof(j->err), "stdin read failed: %s", strerror(errno));
            return;
        }
        if (r == 0) break;
        got += (size_t)r;
        if (got > j->max_bytes) {
            snprintf(j->err, sizeof(j->err), "stdin exceeds max_bytes limit");
            return;
        }
    }
    j->len = got;
    j->ok = true;
}

V instar_cli_read_stdin(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT)
        return rt_err(vs("cli::read_stdin expects max_bytes"));
    int64_t lim = args[0].i;
    if (lim < 0 || lim > INSTAR_CLI_MAX_STDIN_BYTES)
        return rt_err(vs("cli::read_stdin max_bytes must be 0..4194304"));
    CliStdinJob *j = (CliStdinJob *)calloc(1, sizeof(CliStdinJob));
    if (!j) return rt_err(vs("out of memory"));
    j->max_bytes = (size_t)lim;
    j->exact = false;
    if (!rt_dirty_submit_owned(cli_stdin_worker, cli_stdin_cleanup, j)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = j->ok ? rt_ok(v_bytes(j->buf, j->len)) : rt_err(vs(j->err));
    rt_release();
    return res;
}

V instar_cli_read_exact_stdin(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT)
        return rt_err(vs("cli::read_exact_stdin expects byte_count"));
    int64_t lim = args[0].i;
    if (lim < 0 || lim > INSTAR_CLI_MAX_FRAME_BYTES)
        return rt_err(vs("cli::read_exact_stdin byte_count must be 0..1048576"));
    CliStdinJob *j = (CliStdinJob *)calloc(1, sizeof(CliStdinJob));
    if (!j) return rt_err(vs("out of memory"));
    j->max_bytes = (size_t)lim;
    j->exact = true;
    if (!rt_dirty_submit_owned(cli_stdin_worker, cli_stdin_cleanup, j)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res;
    if (!j->ok) res = rt_err(vs(j->err));
    else if (j->eof_at_zero) res = rt_ok(rt_none());
    else res = rt_ok(rt_some(v_bytes(j->buf, j->len)));
    rt_release();
    return res;
}

V instar_cli_write_stdout(int n, V *args) {
    if (n < 1 || args[0].kind != V_BYTES)
        return rt_err(vs("cli::write_stdout_bytes expects Bytes"));
    const uint8_t *p = v_bytes_ptr(args[0]);
    size_t len = v_bytes_len(args[0]);
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(STDOUT_FILENO, p + sent, len - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            return rt_err(vs(strerror(errno)));
        }
        sent += (size_t)w;
    }
    fflush(stdout);
    return rt_ok(VUNIT);
}

V instar_cli_bytes_concat(int n, V *args) {
    if (n < 2 || args[0].kind != V_BYTES || args[1].kind != V_BYTES)
        return v_bytes(NULL, 0);
    size_t a = v_bytes_len(args[0]), b = v_bytes_len(args[1]);
    if (a + b == 0) return v_bytes(NULL, 0);
    uint8_t *data;
    V out = lm_bytes_sized(a + b, &data);
    if (a) memcpy(data, v_bytes_ptr(args[0]), a);
    if (b) memcpy(data + a, v_bytes_ptr(args[1]), b);
    return out;
}

V instar_cli_u32_bytes(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_BOOL)
        return v_bytes(NULL, 0);
    uint32_t v = (uint32_t)(args[0].i & 0xFFFFFFFFULL);
    uint8_t b[4];
    if (args[1].i) {
        b[0] = (uint8_t)(v >> 24);
        b[1] = (uint8_t)(v >> 16);
        b[2] = (uint8_t)(v >> 8);
        b[3] = (uint8_t)(v);
    } else {
        b[0] = (uint8_t)(v);
        b[1] = (uint8_t)(v >> 8);
        b[2] = (uint8_t)(v >> 16);
        b[3] = (uint8_t)(v >> 24);
    }
    return v_bytes(b, 4);
}

V instar_unix_listen(int n, V *args) {
    if (n < 1 || args[0].kind != V_STRING)
        return rt_err(vs("cli::unix_listen expects socket path"));
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    size_t plen = (size_t)size(args[0]);
    const char *p = str(args[0]);
    if (plen == 0 || plen >= sizeof(su.sun_path) || memchr(p, '\0', plen))
        return rt_err(vs("unix socket path too long or invalid"));
    memcpy(su.sun_path, p, plen);
    // A listener that crashed leaves its socket behind. Replace that, and nothing else.
    struct stat st;
    if (lstat(su.sun_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) return rt_err(vs("path exists and is not a socket"));
        (void)unlink(su.sun_path);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return rt_err(vs(strerror(errno)));
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (bind(fd, (struct sockaddr *)&su, sizeof(su)) != 0) {
        int e = errno;
        close(fd);
        return rt_err(vs(strerror(e)));
    }
    // Nobody can connect before listen, so the mode is set first.
    if (chmod(su.sun_path, 0600) != 0 || listen(fd, 64) != 0) {
        int e = errno;
        (void)unlink(su.sun_path);
        close(fd);
        return rt_err(vs(strerror(e)));
    }
    char err[256] = {0};
    int64_t h = net_alloc_slot(fd, true, false, 0, err, sizeof(err));
    if (h < 0) {
        (void)unlink(su.sun_path);
        close(fd);
        return rt_err(vs(err[0] ? err : "net slot table full"));
    }
    return net_give_handle(h);
}

V instar_unix_connect(int n, V *args) {
    if (n < 2 || args[0].kind != V_STRING || args[1].kind != V_INT)
        return rt_err(vs("cli::unix_connect expects (path, timeout_ms)"));
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    size_t plen = (size_t)size(args[0]);
    const char *p = str(args[0]);
    if (plen == 0 || plen >= sizeof(su.sun_path) || memchr(p, '\0', plen))
        return rt_err(vs("unix socket path too long or invalid"));
    memcpy(su.sun_path, p, plen);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return rt_err(vs(strerror(errno)));
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&su, sizeof(su));
    if (rc != 0) {
        if (errno != EINPROGRESS) {
            int e = errno;
            close(fd);
            return rt_err(vs(strerror(e)));
        }
        struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
        int tms = args[1].i > INT32_MAX ? INT32_MAX : args[1].i > 0 ? (int)args[1].i : 2000;
        int pr = poll(&pfd, 1, tms);
        if (pr <= 0) {
            close(fd);
            return rt_err(vs(pr == 0 ? "unix connect timeout" : strerror(errno)));
        }
        int so_err = 0;
        socklen_t sl = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 || so_err != 0) {
            close(fd);
            return rt_err(vs(strerror(so_err ? so_err : errno)));
        }
    }
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags);
    char err[256] = {0};
    int64_t h = net_alloc_slot(fd, false, false, 0, err, sizeof(err));
    if (h < 0) {
        close(fd);
        return rt_err(vs(err[0] ? err : "net slot table full"));
    }
    return net_give_handle(h);
}
