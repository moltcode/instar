#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Socket Handle Table (Generational, Refcounted, Full-Duplex)
// ---------------------------------------------------------------------------

// The 512-slot table is fixed-size. Per-connection read buffers are allocated
// on demand. Separate read and write mutexes let both directions run at once.
// Shutdown wakes listeners through pipes and interrupts connected sockets.
enum { RT_NET_MAX_FDS = 512 };

static pthread_mutex_t g_net_mu = PTHREAD_MUTEX_INITIALIZER;
static RtNetSlot g_net_slots[RT_NET_MAX_FDS];
static int g_net_stop_pipe[2] = {-1, -1};
static volatile bool g_net_stopping = false;

static int net_pipe(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC | O_NONBLOCK);
#else
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; i++) {
        (void)fcntl(fds[i], F_SETFL, O_NONBLOCK);
        (void)fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    }
    return 0;
#endif
}

static void net_ensure_stop_pipe_locked(void) {
    if (g_net_stop_pipe[0] >= 0) return;
    if (net_pipe(g_net_stop_pipe) != 0) g_net_stop_pipe[0] = g_net_stop_pipe[1] = -1;
}

static int net_get_stop_fd(void) {
    pthread_mutex_lock(&g_net_mu);
    net_ensure_stop_pipe_locked();
    int fd = g_net_stop_pipe[0];
    pthread_mutex_unlock(&g_net_mu);
    return fd;
}

void rt_net_signal_shutdown(void) {
    pthread_mutex_lock(&g_net_mu);
    g_net_stopping = true;
    int wfd = g_net_stop_pipe[1];
    for (int i = 0; i < RT_NET_MAX_FDS; i++) {
        RtNetSlot *s = &g_net_slots[i];
        if (s->in_use) {
            s->closing = true;
            if (s->fd >= 0 && !s->is_listener) (void)shutdown(s->fd, SHUT_RDWR);
            if (s->wake_pipe[1] >= 0)
                rt_notify_pipe(s->wake_pipe[1]);
        }
    }
    pthread_mutex_unlock(&g_net_mu);
    if (wfd >= 0)
        rt_notify_pipe(wfd);
}

void rt_net_cleanup_all(void) {
    pthread_mutex_lock(&g_net_mu);
    for (int i = 0; i < RT_NET_MAX_FDS; i++) {
        RtNetSlot *s = &g_net_slots[i];
        if (s->in_use) {
            if (s->fd >= 0) { close(s->fd); s->fd = -1; }
            if (s->wake_pipe[0] >= 0) { close(s->wake_pipe[0]); s->wake_pipe[0] = -1; }
            if (s->wake_pipe[1] >= 0) { close(s->wake_pipe[1]); s->wake_pipe[1] = -1; }
            free(s->rbuf);
            s->rbuf = NULL;
            s->rlen = s->rcap = 0;
            s->in_use = false;
            s->closing = false;
            s->active_ops = 0;
            s->gen++;
            if (s->gen == 0) s->gen = 1;
        }
    }
    if (g_net_stop_pipe[0] >= 0) { close(g_net_stop_pipe[0]); g_net_stop_pipe[0] = -1; }
    if (g_net_stop_pipe[1] >= 0) { close(g_net_stop_pipe[1]); g_net_stop_pipe[1] = -1; }
    g_net_stopping = false;
    pthread_mutex_unlock(&g_net_mu);
}

static int64_t net_pack_handle(uint32_t idx, uint32_t gen) {
    return (int64_t)(((uint64_t)gen << 16) | (uint64_t)(idx & 0xFFFFU));
}

int64_t net_alloc_slot(int fd, bool is_listener, bool is_client_ws, uint16_t local_port,
                              char *err, size_t err_cap) {
    int wpipe[2] = {-1, -1};
    if (is_listener) {
        if (net_pipe(wpipe) != 0) {
            snprintf(err, err_cap, "pipe failed: %s", strerror(errno));
            return -1;
        }
    }
    // Keep every runtime socket non-blocking: on macOS, send(..., MSG_DONTWAIT) on a
    // blocking socket still sleeps in sosend() once a write exceeds the send buffer.
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    pthread_mutex_lock(&g_net_mu);
    net_ensure_stop_pipe_locked();
    int found = -1;
    for (int i = 0; i < RT_NET_MAX_FDS; i++) {
        if (!g_net_slots[i].in_use) { found = i; break; }
    }
    if (found < 0) {
        pthread_mutex_unlock(&g_net_mu);
        if (wpipe[0] >= 0) close(wpipe[0]);
        if (wpipe[1] >= 0) close(wpipe[1]);
        snprintf(err, err_cap, "socket handle limit exceeded (%d)", RT_NET_MAX_FDS);
        return -1;
    }

    RtNetSlot *s = &g_net_slots[found];
    if (!s->mus_inited) {
        pthread_mutex_init(&s->read_mu, NULL);
        pthread_mutex_init(&s->write_mu, NULL);
        s->mus_inited = true;
    }
    s->gen++;
    if (s->gen == 0) s->gen = 1;
    s->in_use = true;
    s->closing = false;
    s->is_listener = is_listener;
    s->is_client_ws = is_client_ws;
    s->active_ops = 0;
    s->fd = fd;
    s->local_port = local_port;
    s->wake_pipe[0] = wpipe[0];
    s->wake_pipe[1] = wpipe[1];
    s->rbuf = NULL;
    s->rlen = s->rcap = 0;
    s->read_state = RT_NET_READ_OPEN;
    int64_t h = net_pack_handle((uint32_t)found, s->gen);
    pthread_mutex_unlock(&g_net_mu);
    return h;
}

RtNetSlot *net_acquire(int64_t handle) {
    if (handle <= 0) return NULL;
    uint32_t idx = (uint32_t)((uint64_t)handle & 0xFFFFU);
    uint32_t gen = (uint32_t)((uint64_t)handle >> 16);
    if (idx >= RT_NET_MAX_FDS || gen == 0) return NULL;

    pthread_mutex_lock(&g_net_mu);
    RtNetSlot *s = &g_net_slots[idx];
    if (!s->in_use || s->closing || s->gen != gen) {
        pthread_mutex_unlock(&g_net_mu);
        return NULL;
    }
    s->active_ops++;
    pthread_mutex_unlock(&g_net_mu);
    return s;
}

void net_release(RtNetSlot *s) {
    if (!s) return;
    int close_fd = -1, wp0 = -1, wp1 = -1;
    uint8_t *rbuf_free = NULL;

    pthread_mutex_lock(&g_net_mu);
    if (s->active_ops > 0) s->active_ops--;
    if (s->closing && s->active_ops == 0) {
        close_fd = s->fd; s->fd = -1;
        wp0 = s->wake_pipe[0]; s->wake_pipe[0] = -1;
        wp1 = s->wake_pipe[1]; s->wake_pipe[1] = -1;
        rbuf_free = s->rbuf; s->rbuf = NULL;
        s->rlen = s->rcap = 0;
        s->in_use = false;
        s->closing = false;
    }
    pthread_mutex_unlock(&g_net_mu);

    if (close_fd >= 0) close(close_fd);
    if (wp0 >= 0) close(wp0);
    if (wp1 >= 0) close(wp1);
    free(rbuf_free);
}

static void net_close_held(void *handle) { net_close_handle((int64_t)(intptr_t)handle); }

V net_give_handle(int64_t handle) {
    rt_hold(net_close_held, (void *)(intptr_t)handle);
    V res = rt_ok(vi(handle));
    rt_keep();
    return res;
}

static bool net_slot_closed(RtNetSlot *s) {
    if (g_net_stopping) return true;
    pthread_mutex_lock(&g_net_mu);
    bool c = s->closing;
    pthread_mutex_unlock(&g_net_mu);
    return c;
}

// Poll a socket fd along with the global stop pipe (and optional listener wake pipe).
// Returns: 1 = ready, 0 = timeout, -1 = closed/stopping/error.
int net_poll_fd(RtNetSlot *s, int fd, short events, int64_t deadline_ms) {
    int stop_fd = net_get_stop_fd();
    int wake_fd = (s && s->wake_pipe[0] >= 0) ? s->wake_pipe[0] : -1;

    for (;;) {
        if (g_net_stopping || (s && net_slot_closed(s))) return -1;
        int wait_ms = -1;
        if (deadline_ms >= 0) {
            int64_t now = rt_now_ms();
            if (now >= deadline_ms) return 0;
            int64_t rem = deadline_ms - now;
            wait_ms = rem > INT_MAX ? INT_MAX : (int)rem;
        }
        struct pollfd pfds[3];
        int nfds = 0;
        pfds[nfds].fd = fd; pfds[nfds].events = events; pfds[nfds].revents = 0; nfds++;
        if (stop_fd >= 0) {
            pfds[nfds].fd = stop_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        if (wake_fd >= 0) {
            pfds[nfds].fd = wake_fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++;
        }
        int r = poll(pfds, (nfds_t)nfds, wait_ms);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return 0;
        if (g_net_stopping || (s && net_slot_closed(s))) return -1;
        if (pfds[0].revents & (events | POLLHUP | POLLERR | POLLNVAL)) return 1;
        // Stop or wake pipe triggered.
        return -1;
    }
}

int64_t net_make_deadline(int64_t timeout_ms) {
    if (timeout_ms < 0) return -1;
    return rt_deadline_add(rt_now_ms(), timeout_ms);
}

V instar_net_local_port(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("net::local_port expects handle"));
    RtNetSlot *s = net_acquire(args[0].i);
    if (!s) return rt_err(vs("invalid or closed socket handle"));
    int64_t port = (int64_t)s->local_port;
    net_release(s);
    return rt_ok(vi(port));
}

void net_close_handle(int64_t handle) {
    if (handle <= 0) return;
    uint32_t idx = (uint32_t)((uint64_t)handle & 0xFFFFU);
    uint32_t gen = (uint32_t)((uint64_t)handle >> 16);
    if (idx >= RT_NET_MAX_FDS || gen == 0) return;

    int close_fd = -1, wp0 = -1, wp1 = -1;
    uint8_t *rbuf_free = NULL;

    pthread_mutex_lock(&g_net_mu);
    RtNetSlot *s = &g_net_slots[idx];
    if (!s->in_use || s->closing || s->gen != gen) {
        pthread_mutex_unlock(&g_net_mu);
        return;
    }
    s->gen++;
    if (s->gen == 0) s->gen = 1;
    s->closing = true;
    if (s->fd >= 0 && !s->is_listener) (void)shutdown(s->fd, SHUT_RDWR);
    if (s->wake_pipe[1] >= 0)
        rt_notify_pipe(s->wake_pipe[1]);
    if (s->active_ops == 0) {
        close_fd = s->fd; s->fd = -1;
        wp0 = s->wake_pipe[0]; s->wake_pipe[0] = -1;
        wp1 = s->wake_pipe[1]; s->wake_pipe[1] = -1;
        rbuf_free = s->rbuf; s->rbuf = NULL;
        s->rlen = s->rcap = 0;
        s->in_use = false;
        s->closing = false;
    }
    pthread_mutex_unlock(&g_net_mu);

    if (close_fd >= 0) close(close_fd);
    if (wp0 >= 0) close(wp0);
    if (wp1 >= 0) close(wp1);
    free(rbuf_free);
}

V instar_net_close(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("net::close expects handle"));
    net_close_handle(args[0].i);
    return rt_ok(VUNIT);
}
