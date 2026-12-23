#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void net_tune_socket(int fd) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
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
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) { last_err = errno; continue; }
        int one = 1;
        (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        (void)fcntl(s, F_SETFD, FD_CLOEXEC);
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
    RtNetSlot *slot;
    int64_t timeout_ms;
    int64_t client_handle;
    bool timed_out;
    bool ok;
    char err[256];
} NetAcceptJob;

static void net_accept_cleanup(void *ud) {
    NetAcceptJob *j = (NetAcceptJob *)ud;
    if (!j) return;
    if (j->slot) net_release(j->slot);
    net_close_handle(j->client_handle);
    free(j);
}

static void net_accept_worker(void *ud) {
    NetAcceptJob *j = (NetAcceptJob *)ud;
    RtNetSlot *s = j->slot;
    int64_t deadline = net_make_deadline(j->timeout_ms);

    pthread_mutex_lock(&s->read_mu);
    int pr = net_poll_fd(s, s->fd, POLLIN, deadline);
    if (pr == 0) {
        j->timed_out = true;
        j->ok = true;
        pthread_mutex_unlock(&s->read_mu);
        return;
    }
    if (pr < 0) {
        snprintf(j->err, sizeof(j->err), "listener closed");
        pthread_mutex_unlock(&s->read_mu);
        return;
    }

    int cfd;
    do {
        cfd = accept(s->fd, NULL, NULL);
    } while (cfd < 0 && errno == EINTR);
    pthread_mutex_unlock(&s->read_mu);

    if (cfd < 0) {
        snprintf(j->err, sizeof(j->err), "accept failed: %s", strerror(errno));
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

int net_connect_raw(const char *host, int port, int64_t timeout_ms, char *err, size_t err_cap) {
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

    int64_t deadline = net_make_deadline(timeout_ms);
    int fd = -1;
    int last_err = ECONNREFUSED;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) { last_err = errno; continue; }
        int orig_flags = fcntl(s, F_GETFL, 0);
        (void)fcntl(s, F_SETFL, orig_flags | O_NONBLOCK);
        (void)fcntl(s, F_SETFD, FD_CLOEXEC);

        int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            (void)fcntl(s, F_SETFL, orig_flags);
            fd = s;
            break;
        }
        if (errno == EINPROGRESS) {
            int pr = net_poll_fd(NULL, s, POLLOUT, deadline);
            if (pr == 1) {
                int so_err = 0;
                socklen_t elen = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &elen) == 0 && so_err == 0) {
                    (void)fcntl(s, F_SETFL, orig_flags);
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
    int fd = net_connect_raw(j->host, j->port, j->timeout_ms, j->err, sizeof(j->err));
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
    job->slot = s;
    job->timeout_ms = args[1].i;

    if (!rt_dirty_submit_owned(net_accept_worker, net_accept_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res;
    if (!job->ok) res = rt_err(vs(job->err));
    else if (job->timed_out) res = rt_ok(rt_none());
    else res = rt_ok(rt_some(vi(job->client_handle)));
    job->client_handle = 0; // the program has it now
    rt_release();
    return res;
}

V instar_net_connect(int n, V *args) {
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
    V res = job->ok ? rt_ok(vi(job->handle)) : rt_err(vs(job->err));
    job->handle = 0; // the program has it now
    rt_release();
    return res;
}
