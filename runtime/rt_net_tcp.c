#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int net_socket(int domain, int type, int protocol) {
#ifdef __linux__
    return socket(domain, type | SOCK_CLOEXEC | SOCK_NONBLOCK, protocol);
#else
    int fd = socket(domain, type, protocol);
    if (fd >= 0) {
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return fd;
#endif
}

static int net_accept_fd(int listener) {
#ifdef __linux__
    return accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
#else
    int fd = accept(listener, NULL, NULL);
    if (fd >= 0) {
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    return fd;
#endif
}

static void net_tune_socket(int fd) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

typedef struct NetListenJob {
    char host[256];
    int port;
    int64_t handle;
    bool ok;
    char err[256];
} NetListenJob;

static void net_listen_cleanup(void *ud) {
    net_close_handle(((NetListenJob *)ud)->handle);
    free(ud);
}

static void net_listen_worker(void *ud) {
    NetListenJob *j = (NetListenJob *)ud;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", j->port);
    const char *node = j->host[0] ? j->host : "127.0.0.1";
    int gai = getaddrinfo(node, port_s, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(j->err, sizeof(j->err), "listen resolve failed: %s", gai_strerror(gai));
        return;
    }

    int fd = -1;
    int last_err = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int s = net_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) { last_err = errno; continue; }
        int one = 1;
        (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(s, ai->ai_addr, ai->ai_addrlen) == 0 && listen(s, 128) == 0) {
            fd = s;
            break;
        }
        last_err = errno;
        close(s);
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(j->err, sizeof(j->err), "listen bind/listen failed: %s", strerror(last_err));
        return;
    }

    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    uint16_t bound_port = (uint16_t)j->port;
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0) {
        if (ss.ss_family == AF_INET) {
            bound_port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        } else if (ss.ss_family == AF_INET6) {
            bound_port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        }
    }

    int64_t h = net_alloc_slot(fd, true, false, bound_port, j->err, sizeof(j->err));
    if (h < 0) {
        close(fd);
        return;
    }
    j->handle = h;
    j->ok = true;
}

typedef struct NetAcceptJob {
    RtNetOp op;
    int64_t timeout_ms;
    int64_t client_handle;
    bool timed_out;
    bool ok;
    char err[256];
} NetAcceptJob;

static void net_accept_cleanup(void *ud) {
    NetAcceptJob *j = (NetAcceptJob *)ud;
    if (!j) return;
    net_op_release(&j->op);
    net_close_handle(j->client_handle);
    free(j);
}

static void net_accept_run(NetAcceptJob *j) {
    RtNetSlot *s = j->op.slot;
    int64_t deadline = net_make_deadline(j->timeout_ms);
    int pr = rt_netpoll_lock(&j->op, RT_NET_READ, deadline);
    int cfd = -1, accept_err = 0;
    while (pr == 1) {
        if (s->closing) { pr = -1; break; }
        if (deadline >= 0 && rt_netpoll_now_ms() >= deadline) { pr = 0; break; }
        cfd = net_accept_fd(s->fd);
        if (cfd >= 0) break;
        accept_err = errno;
        if (accept_err == EINTR || accept_err == ECONNABORTED) continue;
        if (accept_err != EAGAIN && accept_err != EWOULDBLOCK) break;
        pr = rt_netpoll_wait(s, RT_NET_READ, deadline);
    }
    rt_netpoll_unlock(&j->op);

    if (cfd < 0) {
        if (pr == 0) j->timed_out = j->ok = true;
        else if (pr < 0) snprintf(j->err, sizeof(j->err), "listener closed");
        else snprintf(j->err, sizeof(j->err), "accept failed: %s", strerror(accept_err));
        return;
    }
    net_tune_socket(cfd);
    int64_t ch = net_alloc_slot(cfd, false, false, 0, j->err, sizeof(j->err));
    if (ch < 0) {
        close(cfd);
        return;
    }
    j->client_handle = ch;
    j->ok = true;
}

int net_connect_raw(const char *host, int port, int64_t deadline, char *err, size_t err_cap) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    int gai = getaddrinfo(host, port_s, &hints, &res);
    if (gai != 0 || !res) {
        snprintf(err, err_cap, "connect resolve failed: %s", gai_strerror(gai));
        return -1;
    }

    int fd = -1;
    int last_err = ECONNREFUSED;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int s = net_socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) { last_err = errno; continue; }

        int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            fd = s;
            break;
        }
        if (errno == EINPROGRESS) {
            int pr = net_poll_raw(s, RT_NET_WRITE, deadline);
            if (pr == 1) {
                int so_err = 0;
                socklen_t elen = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &elen) == 0 && so_err == 0) {
                    fd = s;
                    break;
                }
                last_err = so_err ? so_err : ECONNREFUSED;
            } else if (pr == 0) {
                last_err = ETIMEDOUT;
            } else {
                last_err = ECANCELED;
            }
        } else {
            last_err = errno;
        }
        close(s);
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, err_cap, "connect failed: %s", strerror(last_err));
        return -1;
    }
    net_tune_socket(fd);
    return fd;
}

typedef struct NetConnectJob {
    char host[256];
    int port;
    int64_t timeout_ms;
    int64_t handle;
    bool ok;
    char err[256];
} NetConnectJob;

static void net_connect_cleanup(void *ud) {
    net_close_handle(((NetConnectJob *)ud)->handle);
    free(ud);
}

static void net_connect_worker(void *ud) {
    NetConnectJob *j = (NetConnectJob *)ud;
    int fd = net_connect_raw(j->host, j->port, net_make_deadline(j->timeout_ms), j->err, sizeof(j->err));
    if (fd < 0) return;
    int64_t h = net_alloc_slot(fd, false, false, 0, j->err, sizeof(j->err));
    if (h < 0) { close(fd); return; }
    j->handle = h;
    j->ok = true;
}

V instar_net_listen(int n, V *args) {
    if (n < 2 || args[0].kind != V_STRING || args[1].kind != V_INT) {
        return rt_err(vs("net::listen expects (host, port)"));
    }
    if (args[1].i < 0 || args[1].i > 65535) return rt_err(vs("invalid port"));
    size_t hlen = (size_t)size(args[0]);
    if (hlen >= 256 || !rt_c_string(args[0])) return rt_err(vs("invalid host"));

    NetListenJob *job = (NetListenJob *)calloc(1, sizeof(NetListenJob));
    if (!job) return rt_err(vs("out of memory"));
    memcpy(job->host, str(args[0]), hlen);
    job->host[hlen] = '\0';
    job->port = (int)args[1].i;

    if (!rt_dirty_submit_owned(net_listen_worker, net_listen_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi(job->handle)) : rt_err(vs(job->err));
    job->handle = 0; // the program has it now
    rt_release();
    return res;
}

V instar_net_accept(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || args[1].kind != V_INT) {
        return rt_err(vs("net::accept expects (listener, timeout_ms)"));
    }
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed listener handle"));

    NetAcceptJob *job = (NetAcceptJob *)calloc(1, sizeof(NetAcceptJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    job->timeout_ms = args[1].i;

    rt_hold(net_accept_cleanup, job);
    net_accept_run(job);
    V res;
    if (!job->ok) res = rt_err(vs(job->err));
    else if (job->timed_out) res = rt_ok(rt_none());
    else res = rt_ok(rt_some(vi(job->client_handle)));
    job->client_handle = 0; // the program has it now
    rt_release();
    return res;
}

static V net_connect(int n, V *args, bool owned) {
    if (n < 3 || args[0].kind != V_STRING || args[1].kind != V_INT || args[2].kind != V_INT) {
        return rt_err(vs("net::connect expects (host, port, timeout_ms)"));
    }
    if (args[1].i <= 0 || args[1].i > 65535) return rt_err(vs("invalid port"));
    size_t hlen = (size_t)size(args[0]);
    if (hlen == 0 || hlen >= 256 || !rt_c_string(args[0])) return rt_err(vs("invalid host"));

    NetConnectJob *job = (NetConnectJob *)calloc(1, sizeof(NetConnectJob));
    if (!job) return rt_err(vs("out of memory"));
    memcpy(job->host, str(args[0]), hlen);
    job->host[hlen] = '\0';
    job->port = (int)args[1].i;
    job->timeout_ms = args[2].i;

    if (!rt_dirty_submit_owned(net_connect_worker, net_connect_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res;
    if (!job->ok) {
        res = rt_err(vs(job->err));
    } else {
        // Construct the result before installing the exit hook, while the job
        // still owns the socket if allocation terminates the actor.
        res = rt_ok(vi(job->handle));
        if (!owned || net_claim_handle(job->handle)) job->handle = 0;
        else res = rt_err(vs("could not claim actor-owned socket"));
    }
    rt_release();
    return res;
}

V instar_net_connect(int n, V *args) {
    return net_connect(n, args, false);
}

V instar_net_connect_owned(int n, V *args) {
    return net_connect(n, args, true);
}

typedef struct NetUnixListenJob {
    char path[256];
    int64_t handle;
    bool ok;
    char err[256];
} NetUnixListenJob;

static void net_unix_listen_cleanup(void *ud) {
    net_close_handle(((NetUnixListenJob *)ud)->handle);
    free(ud);
}

static void net_unix_listen_worker(void *ud) {
    NetUnixListenJob *j = (NetUnixListenJob *)ud;
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    size_t plen = strlen(j->path);
    if (plen == 0 || plen >= sizeof(su.sun_path)) {
        snprintf(j->err, sizeof(j->err), "unix socket path too long or empty");
        return;
    }
    memcpy(su.sun_path, j->path, plen);

    struct stat st;
    if (lstat(su.sun_path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            snprintf(j->err, sizeof(j->err), "path exists and is not a socket");
            return;
        }
        if (unlink(su.sun_path) != 0) {
            snprintf(j->err, sizeof(j->err), "unlink stale socket failed: %s", strerror(errno));
            return;
        }
    }

    int fd = net_socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(j->err, sizeof(j->err), "unix socket failed: %s", strerror(errno));
        return;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (bind(fd, (struct sockaddr *)&su, sizeof(su)) != 0) {
        snprintf(j->err, sizeof(j->err), "unix bind failed: %s", strerror(errno));
        close(fd);
        return;
    }
    if (chmod(su.sun_path, 0600) != 0) {
        snprintf(j->err, sizeof(j->err), "unix chmod 0600 failed: %s", strerror(errno));
        (void)unlink(su.sun_path);
        close(fd);
        return;
    }
    if (listen(fd, 128) != 0) {
        snprintf(j->err, sizeof(j->err), "unix listen failed: %s", strerror(errno));
        (void)unlink(su.sun_path);
        close(fd);
        return;
    }
    int64_t h = net_alloc_slot(fd, true, false, 0, j->err, sizeof(j->err));
    if (h < 0) {
        (void)unlink(su.sun_path);
        close(fd);
        return;
    }
    j->handle = h;
    j->ok = true;
}

V instar_net_listen_unix(int n, V *args) {
    if (n < 1 || args[0].kind != V_STRING) {
        return rt_err(vs("net::listen_unix expects (path)"));
    }
    size_t plen = (size_t)size(args[0]);
    if (plen == 0 || plen >= 256 || !rt_c_string(args[0])) {
        return rt_err(vs("invalid unix socket path"));
    }
    NetUnixListenJob *job = (NetUnixListenJob *)calloc(1, sizeof(NetUnixListenJob));
    if (!job) return rt_err(vs("out of memory"));
    memcpy(job->path, str(args[0]), plen);
    job->path[plen] = '\0';

    if (!rt_dirty_submit_owned(net_unix_listen_worker, net_unix_listen_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi(job->handle)) : rt_err(vs(job->err));
    job->handle = 0;
    rt_release();
    return res;
}

typedef struct NetUnixConnectJob {
    char path[256];
    int64_t timeout_ms;
    int64_t handle;
    bool ok;
    int error_code;
    char err[256];
} NetUnixConnectJob;

static void net_unix_connect_cleanup(void *ud) {
    net_close_handle(((NetUnixConnectJob *)ud)->handle);
    free(ud);
}

static void net_unix_connect_worker(void *ud) {
    NetUnixConnectJob *j = (NetUnixConnectJob *)ud;
    struct sockaddr_un su;
    memset(&su, 0, sizeof(su));
    su.sun_family = AF_UNIX;
    size_t plen = strlen(j->path);
    if (plen == 0 || plen >= sizeof(su.sun_path)) {
        j->error_code = EINVAL;
        snprintf(j->err, sizeof(j->err), "unix socket path too long or empty");
        return;
    }
    memcpy(su.sun_path, j->path, plen);

    int fd = net_socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        j->error_code = errno;
        snprintf(j->err, sizeof(j->err), "unix socket failed: %s", strerror(errno));
        return;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int rc = connect(fd, (struct sockaddr *)&su, sizeof(su));
    if (rc != 0) {
        if (errno != EINPROGRESS) {
            j->error_code = errno;
            snprintf(j->err, sizeof(j->err), "unix connect failed: %s", strerror(errno));
            close(fd);
            return;
        }
        int64_t deadline = net_make_deadline(j->timeout_ms);
        int pr = net_poll_raw(fd, RT_NET_WRITE, deadline);
        if (pr <= 0) {
            j->error_code = pr == 0 ? ETIMEDOUT : ECANCELED;
            snprintf(j->err, sizeof(j->err), "%s", pr == 0 ? "timeout" : "unix connect cancelled");
            close(fd);
            return;
        }
        int so_err = 0;
        socklen_t elen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &elen) != 0 || so_err != 0) {
            j->error_code = so_err ? so_err : errno;
            snprintf(j->err, sizeof(j->err), "unix connect failed: %s", strerror(so_err ? so_err : errno));
            close(fd);
            return;
        }
    }
    int64_t h = net_alloc_slot(fd, false, false, 0, j->err, sizeof(j->err));
    if (h < 0) {
        j->error_code = ENFILE;
        close(fd);
        return;
    }
    j->handle = h;
    j->ok = true;
}

static V net_connect_unix(int n, V *args, bool typed_error) {
    if (n < 2 || args[0].kind != V_STRING || args[1].kind != V_INT) {
        return rt_err(typed_error ? vi(EINVAL) : vs("net::connect_unix expects (path, timeout_ms)"));
    }
    size_t plen = (size_t)size(args[0]);
    if (plen == 0 || plen >= 256 || !rt_c_string(args[0])) {
        return rt_err(typed_error ? vi(EINVAL) : vs("invalid unix socket path"));
    }
    NetUnixConnectJob *job = (NetUnixConnectJob *)calloc(1, sizeof(NetUnixConnectJob));
    if (!job) return rt_err(typed_error ? vi(ENOMEM) : vs("out of memory"));
    memcpy(job->path, str(args[0]), plen);
    job->path[plen] = '\0';
    job->timeout_ms = args[1].i;

    if (!rt_dirty_submit_owned(net_unix_connect_worker, net_unix_connect_cleanup, job)) {
        return rt_err(typed_error ? vi(EAGAIN) : vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi(job->handle)) : rt_err(typed_error ? vi(job->error_code) : vs(job->err));
    job->handle = 0;
    rt_release();
    return res;
}

V instar_net_connect_unix(int n, V *args) {
    return net_connect_unix(n, args, false);
}

V instar_unix_stream_connect(int n, V *args) {
    return net_connect_unix(n, args, true);
}
