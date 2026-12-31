#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

static ssize_t net_recv(RtNetSlot *s, uint8_t *dst, size_t len, int64_t deadline_ms) {
    for (;;) {
        if (s->closing) return -1;
        if (deadline_ms >= 0 && rt_netpoll_now_ms() >= deadline_ms) return -2;
        ssize_t n = recv(s->fd, dst, len, MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        int ready = rt_netpoll_wait(s, RT_NET_READ, deadline_ms);
        if (ready <= 0) return ready == 0 ? -2 : -1;
    }
}

// This scratch buffer is written by a successful recv and copied before the
// actor can yield again. Idle readers need neither a large stack nor an rbuf.
static _Thread_local uint8_t read_scratch[32768];

// Buffered socket reader (caller holds the read lane).
// Returns: >0 bytes read, 0 = EOF, -2 = timeout, -1 = error/closed.
static ssize_t net_rbuf_fill_bounded(RtNetSlot *s, int64_t deadline_ms, size_t limit) {
    if (s->rlen >= limit) return -1;
    size_t avail = limit - s->rlen;
    size_t want = avail < sizeof(read_scratch) ? avail : sizeof(read_scratch);
    ssize_t n = s->read_transport ? s->read_transport(s, read_scratch, want, deadline_ms)
                                  : net_recv(s, read_scratch, want, deadline_ms);
    if (n <= 0) return n;

    if (s->rlen + (size_t)n > s->rcap) {
        size_t ncap = s->rcap ? s->rcap * 2 : 4096;
        while (ncap < s->rlen + (size_t)n) ncap *= 2;
        if (ncap > limit) ncap = limit;
        uint8_t *p = (uint8_t *)realloc(s->rbuf, ncap);
        if (!p) return -1;
        s->rbuf = p;
        s->rcap = ncap;
    }
    memcpy(s->rbuf + s->rlen, read_scratch, (size_t)n);
    s->rlen += (size_t)n;
    return n;
}

ssize_t net_rbuf_fill(RtNetSlot *s, int64_t deadline_ms) {
    return net_rbuf_fill_bounded(s, deadline_ms, RT_NET_MAX_FRAME_BYTES);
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

// Read exact `need` bytes into `dst` (caller holds the read lane).
// Returns: 1 = ok, 0 = clean EOF before any byte (when allow_eof_at_zero), -2 = timeout, -1 = error.
int net_read_exact(RtNetSlot *s, uint8_t *dst, size_t need, int64_t deadline_ms,
                          bool allow_eof_at_zero) {
    // WebSocket payloads can exceed the ordinary stream read limit.
    size_t limit = need > RT_NET_MAX_FRAME_BYTES ? need : RT_NET_MAX_FRAME_BYTES;
    while (s->rlen < need) {
        ssize_t r = net_rbuf_fill_bounded(s, deadline_ms, limit);
        if (r == 0) return s->rlen == 0 && allow_eof_at_zero ? 0 : -1;
        if (r < 0) return (int)r;
    }
    if (need > 0) memcpy(dst, s->rbuf, need);
    net_rbuf_consume(s, need);
    return 1;
}

// Write all bytes to socket (caller holds the write lane).
bool net_write_all(RtNetSlot *s, const uint8_t *data, size_t len, int64_t deadline_ms) {
    if (s->write_transport) return s->write_transport(s, data, len, deadline_ms);
    size_t off = 0;
    // Runtime sockets are O_NONBLOCK; MSG_DONTWAIT also guards any raw fd passed directly.
    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (off < len) {
        if (s->closing || (deadline_ms >= 0 && rt_netpoll_now_ms() >= deadline_ms)) return false;
        ssize_t n = send(s->fd, data + off, len - off, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (rt_netpoll_wait(s, RT_NET_WRITE, deadline_ms) <= 0) return false;
            continue;
        }
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

typedef struct NetReadJob {
    RtNetOp op;
    size_t max_bytes;
    uint8_t *data;
    size_t len;
    bool eof;
    bool ok;
    char err[256];
} NetReadJob;

static void net_read_cleanup(void *ud) {
    NetReadJob *j = (NetReadJob *)ud;
    if (!j) return;
    net_op_release(&j->op);
    free(j->data);
    free(j);
}

static void net_read_run(NetReadJob *j, int64_t deadline) {
    RtNetSlot *s = j->op.slot;

    if (s->rlen == 0) {
        ssize_t r = net_rbuf_fill(s, deadline);
        if (r == 0) {
            j->eof = true;
            j->ok = true;
            return;
        }
        if (r == -2) {
            snprintf(j->err, sizeof(j->err), "timeout");
            return;
        }
        if (r < 0) {
            snprintf(j->err, sizeof(j->err), "socket read failed");
            return;
        }
    }
    size_t take = s->rlen < j->max_bytes ? s->rlen : j->max_bytes;
    j->data = (uint8_t *)malloc(take ? take : 1);
    if (!j->data) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        return;
    }
    memcpy(j->data, s->rbuf, take);
    j->len = take;
    net_rbuf_consume(s, take);
    j->ok = true;
}

void net_write_cleanup(void *ud) {
    NetWriteJob *j = (NetWriteJob *)ud;
    if (!j) return;
    if (j->writing) (void)shutdown(j->op.slot->fd, SHUT_WR);
    net_op_release(&j->op);
    free(j->data);
    free(j);
}

static void net_write_run_timed(NetWriteJob *j, int64_t timeout_ms) {
    rt_hold(net_write_cleanup, j);
    RtNetSlot *s = j->op.slot;
    int64_t deadline = net_make_deadline(timeout_ms);
    if (rt_netpoll_lock(&j->op, RT_NET_WRITE, deadline) == 1) {
        j->writing = true;
        j->ok = net_write_all(s, j->data, j->len, deadline);
        // Part of a message may be out. The peer would read the next one as the rest of it.
        if (!j->ok) (void)shutdown(s->fd, SHUT_WR);
        j->writing = false;
        rt_netpoll_unlock(&j->op);
    }
    if (!j->ok) snprintf(j->err, sizeof(j->err), "socket write failed");
}

void net_write_run(NetWriteJob *j) {
    net_write_run_timed(j, 30000);
}

static void net_read_exact_run(NetReadJob *j, int64_t deadline) {
    j->data = (uint8_t *)malloc(j->max_bytes);
    if (!j->data) {
        snprintf(j->err, sizeof(j->err), "out of memory");
        return;
    }
    int r = net_read_exact(j->op.slot, j->data, j->max_bytes, deadline, true);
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

static V net_read_result(RtNetSlot *s, size_t count, int64_t timeout_ms, bool exact) {
    NetReadJob *job = (NetReadJob *)calloc(1, sizeof(*job));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    job->max_bytes = count;
    rt_hold(net_read_cleanup, job);

    int64_t deadline = net_make_deadline(timeout_ms);
    int ready = rt_netpoll_lock(&job->op, RT_NET_READ, deadline);
    if (ready == 1) {
        if (exact) net_read_exact_run(job, deadline);
        else net_read_run(job, deadline);
        rt_netpoll_unlock(&job->op);
    } else {
        snprintf(job->err, sizeof(job->err), "%s", ready == 0 ? "timeout" : "socket read failed");
    }
    V res;
    if (!job->ok) res = rt_err(vs(job->err));
    else if (job->eof) res = rt_ok(rt_none());
    else res = rt_ok(rt_some(v_bytes(job->data, job->len)));
    rt_release();
    return res;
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

    return net_read_result(s, (size_t)max_b, args[2].i, false);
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

    if (need == 0) {
        net_release(s);
        return rt_ok(rt_some(v_bytes((const uint8_t *)"", 0)));
    }
    return net_read_result(s, (size_t)need, args[2].i, true);
}

static V net_write(int n, V *args, int64_t timeout_ms) {
    if (n < 2 || args[0].kind != V_INT || (args[1].kind != V_BYTES && args[1].kind != V_STRING)) {
        return rt_err(vs("net::write expects (handle, bytes)"));
    }
    size_t len = (size_t)size(args[1]);
    if (len > RT_NET_MAX_FRAME_BYTES) return rt_err(vs("net::write exceeds 4 MiB"));
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));

    NetWriteJob *job = (NetWriteJob *)calloc(1, sizeof(NetWriteJob));
    if (!job) { net_release(s); return rt_err(vs("out of memory")); }
    job->op.slot = s;
    job->len = len;
    if (len > 0) {
        job->data = (uint8_t *)malloc(len);
        if (!job->data) { net_write_cleanup(job); return rt_err(vs("out of memory")); }
        memcpy(job->data, str(args[1]), len);
    }

    net_write_run_timed(job, timeout_ms);
    V res = job->ok ? rt_ok(vi((int64_t)len)) : rt_err(vs(job->err));
    rt_release();
    return res;
}

V instar_net_write(int n, V *args) {
    return net_write(n, args, 30000);
}

V instar_net_write_timeout(int n, V *args) {
    if (n < 3 || args[2].kind != V_INT) return rt_err(vs("net::write_all_timeout expects a timeout"));
    return net_write(n, args, args[2].i);
}

V net_write_buf(int64_t handle, NetBuf *out) {
    RtNetSlot *s = net_acquire(handle);
    NetWriteJob *job = s ? (NetWriteJob *)calloc(1, sizeof(NetWriteJob)) : NULL;
    if (!job) {
        net_release(s);
        nb_free(out);
        return rt_err(vs(s ? "out of memory" : "invalid or closed socket handle"));
    }
    job->op.slot = s;
    job->data = out->data;
    job->len = out->len;
    nb_init(out, 0);

    net_write_run(job);
    V res = job->ok ? rt_ok(VUNIT) : rt_err(vs(job->err));
    rt_release();
    return res;
}
