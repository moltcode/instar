#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static ssize_t net_recv(RtNetSlot *s, uint8_t *dst, size_t len, int64_t deadline_ms) {
    ssize_t n;
    do {
        int pr = net_poll_fd(s, s->fd, POLLIN, deadline_ms);
        if (pr <= 0) return pr == 0 ? -2 : -1;
        n = recv(s->fd, dst, len, MSG_DONTWAIT);
    } while (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK));
    return n;
}

// Buffered socket reader (caller holds s->read_mu).
// Returns: >0 bytes read, 0 = EOF, -2 = timeout, -1 = error/closed.
ssize_t net_rbuf_fill(RtNetSlot *s, int64_t deadline_ms) {
    if (s->rlen >= RT_NET_MAX_FRAME_BYTES) return -1;
    uint8_t tmp[32768];
    size_t avail = RT_NET_MAX_FRAME_BYTES - s->rlen;
    size_t want = avail < sizeof(tmp) ? avail : sizeof(tmp);
    ssize_t n = s->read_transport ? s->read_transport(s, tmp, want, deadline_ms)
                                  : net_recv(s, tmp, want, deadline_ms);
    if (n <= 0) return n;

    if (s->rlen + (size_t)n > s->rcap) {
        size_t ncap = s->rcap ? s->rcap * 2 : 4096;
        while (ncap < s->rlen + (size_t)n) ncap *= 2;
        if (ncap > RT_NET_MAX_FRAME_BYTES) ncap = RT_NET_MAX_FRAME_BYTES;
        uint8_t *p = (uint8_t *)realloc(s->rbuf, ncap);
        if (!p) return -1;
        s->rbuf = p;
        s->rcap = ncap;
    }
    memcpy(s->rbuf + s->rlen, tmp, (size_t)n);
    s->rlen += (size_t)n;
    return n;
}

void net_rbuf_consume(RtNetSlot *s, size_t n) {
    if (n >= s->rlen) {
        free(s->rbuf);
        s->rbuf = NULL;
        s->rlen = s->rcap = 0;
    } else if (n > 0) {
        memmove(s->rbuf, s->rbuf + n, s->rlen - n);
        s->rlen -= n;
    }
}

// Read exact `need` bytes into `dst` (caller holds s->read_mu).
// Returns: 1 = ok, 0 = clean EOF before any byte (when allow_eof_at_zero), -2 = timeout, -1 = error.
int net_read_exact(RtNetSlot *s, uint8_t *dst, size_t need, int64_t deadline_ms,
                          bool allow_eof_at_zero) {
    while (s->rlen < need) {
        ssize_t r = net_rbuf_fill(s, deadline_ms);
        if (r == 0) return s->rlen == 0 && allow_eof_at_zero ? 0 : -1;
        if (r < 0) return (int)r;
    }
    if (need > 0) memcpy(dst, s->rbuf, need);
    net_rbuf_consume(s, need);
    return 1;
}

// Write all bytes to socket (caller holds s->write_mu).
bool net_write_all(RtNetSlot *s, const uint8_t *data, size_t len, int64_t deadline_ms) {
    size_t off = 0;
    // Runtime sockets are O_NONBLOCK; MSG_DONTWAIT also guards any raw fd passed directly.
    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (off < len) {
        int pr = net_poll_fd(s, s->fd, POLLOUT, deadline_ms);
        if (pr <= 0) return false;
        ssize_t n = send(s->fd, data + off, len - off, flags);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

typedef struct NetReadJob {
    RtNetSlot *slot;
    size_t max_bytes;
    int64_t timeout_ms;
    uint8_t *data;
    size_t len;
    bool eof;
    bool ok;
    char err[256];
} NetReadJob;

static void net_read_cleanup(void *ud) {
    NetReadJob *j = (NetReadJob *)ud;
    if (!j) return;
    if (j->slot) net_release(j->slot);
    free(j->data);
    free(j);
}

static void net_read_worker(void *ud) {
    NetReadJob *j = (NetReadJob *)ud;
    RtNetSlot *s = j->slot;
    int64_t deadline = net_make_deadline(j->timeout_ms);

    pthread_mutex_lock(&s->read_mu);
    if (s->rlen == 0) {
        ssize_t r = net_rbuf_fill(s, deadline);
        if (r == 0) {
            j->eof = true;
            j->ok = true;
            pthread_mutex_unlock(&s->read_mu);
            return;
        }
        if (r == -2) {
            snprintf(j->err, sizeof(j->err), "timeout");
            pthread_mutex_unlock(&s->read_mu);
            return;
        }
        if (r < 0) {
            snprintf(j->err, sizeof(j->err), "socket read failed");
            pthread_mutex_unlock(&s->read_mu);
            return;
        }
    }
    size_t take = s->rlen < j->max_bytes ? s->rlen : j->max_bytes;
    j->data = (uint8_t *)malloc(take ? take : 1);
    if (!j->data) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        pthread_mutex_unlock(&s->read_mu);
        return;
    }
    memcpy(j->data, s->rbuf, take);
    j->len = take;
    net_rbuf_consume(s, take);
    j->ok = true;
    pthread_mutex_unlock(&s->read_mu);
}

void net_write_cleanup(void *ud) {
    NetWriteJob *j = (NetWriteJob *)ud;
    if (!j) return;
    if (j->slot) net_release(j->slot);
    free(j->data);
    free(j);
}

void net_write_worker(void *ud) {
    NetWriteJob *j = (NetWriteJob *)ud;
    RtNetSlot *s = j->slot;
    pthread_mutex_lock(&s->write_mu);
    bool ok = net_write_all(s, j->data, j->len, net_make_deadline(30000));
    // Part of a message may be out. The peer would read the next one as the rest of it.
    if (!ok) (void)shutdown(s->fd, SHUT_WR);
    pthread_mutex_unlock(&s->write_mu);
    if (!ok) snprintf(j->err, sizeof(j->err), "socket write failed");
    j->ok = ok;
}

V instar_net_read(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_INT || args[2].kind != V_INT) {
        return rt_err(vs("net::read expects (handle, max_bytes, timeout_ms)"));
    }
    int64_t max_b = args[1].i;
    if (max_b <= 0 || max_b > RT_NET_MAX_FRAME_BYTES) {
        return rt_err(vs("net::read max_bytes out of range (1..4MiB)"));
    }
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));

    NetReadJob *job = (NetReadJob *)calloc(1, sizeof(NetReadJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->slot = s;
    job->max_bytes = (size_t)max_b;
    job->timeout_ms = args[2].i;

    if (!rt_dirty_submit_owned(net_read_worker, net_read_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res;
    if (!job->ok) res = rt_err(vs(job->err));
    else if (job->eof) res = rt_ok(rt_none());
    else res = rt_ok(rt_some(v_bytes(job->data, job->len)));
    rt_release();
    return res;
}

static void net_read_exact_worker(void *ud) {
    NetReadJob *j = (NetReadJob *)ud;
    RtNetSlot *s = j->slot;
    int64_t deadline = net_make_deadline(j->timeout_ms);
    if (j->max_bytes == 0) {
        j->ok = true;
        return;
    }
    j->data = (uint8_t *)malloc(j->max_bytes);
    if (!j->data) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        return;
    }
    pthread_mutex_lock(&s->read_mu);
    int r = net_read_exact(s, j->data, j->max_bytes, deadline, true);
    pthread_mutex_unlock(&s->read_mu);
    if (r == 1) {
        j->len = j->max_bytes;
        j->ok = true;
    } else if (r == 0) {
        j->eof = true;
        j->ok = true;
    } else if (r == -2) {
        snprintf(j->err, sizeof(j->err), "timeout");
    } else {
        snprintf(j->err, sizeof(j->err), "unexpected eof or socket read failed");
    }
}

V instar_net_read_exact(int n, V *args) {
    if (n < 3 || args[0].kind != V_INT || args[1].kind != V_INT || args[2].kind != V_INT) {
        return rt_err(vs("net::read_exact expects (handle, count, timeout_ms)"));
    }
    int64_t need = args[1].i;
    if (need < 0 || need > RT_NET_MAX_FRAME_BYTES) {
        return rt_err(vs("net::read_exact count out of range (0..4MiB)"));
    }
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));

    NetReadJob *job = (NetReadJob *)calloc(1, sizeof(NetReadJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->slot = s;
    job->max_bytes = (size_t)need;
    job->timeout_ms = args[2].i;

    if (!rt_dirty_submit_owned(net_read_exact_worker, net_read_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res;
    if (!job->ok) res = rt_err(vs(job->err));
    else if (job->eof) res = rt_ok(rt_none());
    else res = rt_ok(rt_some(v_bytes(job->data ? job->data : (const uint8_t *)"", job->len)));
    rt_release();
    return res;
}

V instar_net_write(int n, V *args) {
    if (n < 2 || args[0].kind != V_INT || (args[1].kind != V_BYTES && args[1].kind != V_STRING)) {
        return rt_err(vs("net::write expects (handle, bytes)"));
    }
    size_t len = (size_t)size(args[1]);
    if (len > RT_NET_MAX_FRAME_BYTES) return rt_err(vs("net::write exceeds 4 MiB"));
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));

    NetWriteJob *job = (NetWriteJob *)calloc(1, sizeof(NetWriteJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->slot = s;
    job->len = len;
    if (len > 0) {
        job->data = (uint8_t *)malloc(len);
        if (!job->data) { net_write_cleanup(job); return rt_err(vs("out of memory")); }
        memcpy(job->data, str(args[1]), len);
    }

    if (!rt_dirty_submit_owned(net_write_worker, net_write_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(vi((int64_t)len)) : rt_err(vs(job->err));
    rt_release();
    return res;
}

V net_write_buf(int64_t handle, NetBuf *out) {
    RtNetSlot *s = net_acquire(handle);
    NetWriteJob *job = s ? (NetWriteJob *)calloc(1, sizeof(NetWriteJob)) : NULL;
    if (!job) {
        net_release(s);
        nb_free(out);
        return rt_err(vs(s ? "out of memory" : "invalid or closed socket handle"));
    }
    job->slot = s;
    job->data = out->data;
    job->len = out->len;
    nb_init(out, 0);

    if (!rt_dirty_submit_owned(net_write_worker, net_write_cleanup, job)) {
        return rt_err(vs("dirty pool overloaded"));
    }
    V res = job->ok ? rt_ok(VUNIT) : rt_err(vs(job->err));
    rt_release();
    return res;
}
