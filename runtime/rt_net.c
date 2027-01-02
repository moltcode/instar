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

enum { NET_PAGE_SIZE = 1024, NET_PAGES = 64, NET_MAX_SLOTS = NET_PAGES * NET_PAGE_SIZE };

// On 64-bit targets the page directory takes 512 B and the slot budget is
// NET_MAX_SLOTS * sizeof(RtNetSlot), about 10 MiB fully paged in. Read buffers
// and poller deadline entries are allocated separately on demand.
pthread_mutex_t rt_net_mu = PTHREAD_MUTEX_INITIALIZER;
static RtNetSlot *g_net_pages[NET_PAGES];
static unsigned g_net_page_count;
static unsigned g_net_free = NET_MAX_SLOTS;
static uint64_t g_net_generation;
static int g_net_stop_pipe[2] = {-1, -1};
static bool g_net_stopping;

// Duplicated descriptors keep one set of logical blocking and timeout options.
struct RtSharedSocketOptions {
    unsigned slots;
    RtSocketOptions options;
};

RtNetSlot *net_slot_at_locked(uint16_t index) {
    RtNetSlot *page = g_net_pages[index / NET_PAGE_SIZE];
    return page ? &page[index % NET_PAGE_SIZE] : NULL;
}

static bool add_page_locked(void) {
    if (g_net_page_count == NET_PAGES) return false;
    RtNetSlot *page = calloc(NET_PAGE_SIZE, sizeof(*page));
    if (!page) return false;
    unsigned first = g_net_page_count * NET_PAGE_SIZE;
    for (unsigned i = 0; i < NET_PAGE_SIZE; i++) {
        page[i].index = (uint16_t)(first + i);
        page[i].next_free = i + 1 < NET_PAGE_SIZE ? first + i + 1 : g_net_free;
    }
    g_net_pages[g_net_page_count++] = page;
    g_net_free = first;
    return true;
}

static RtNetSlot *lookup_any_locked(int64_t handle) {
    if (handle <= 0) return NULL;
    RtNetSlot *s = net_slot_at_locked((uint16_t)handle);
    return s && s->in_use && s->gen == ((uint64_t)handle >> 16) ? s : NULL;
}

static RtNetSlot *lookup_locked(int64_t handle) {
    RtNetSlot *s = lookup_any_locked(handle);
    return s && !s->closing ? s : NULL;
}

static void reclaim_locked(RtNetSlot *s) {
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
        free(s->rbuf);
        if (s->free_transport) s->free_transport(s->transport);
        if (s->socket_shared && --s->socket_shared->slots == 0) free(s->socket_shared);
        s->socket_shared = NULL;
    }
    if (s->http_children) return; // Keep the listener identity until its children close.

    s->in_use = false;
    s->next_free = g_net_free;
    g_net_free = s->index;
}

static void close_slot_locked(RtNetSlot *s) {
    s->closing = true;
    rt_netpoll_close_locked(s);
    // Closing one duplicated descriptor must leave the other descriptors live.
    if (!s->is_listener && !s->socket_shared) (void)shutdown(s->fd, SHUT_RDWR);
    RtNetSlot *parent = s->http_parent;
    if (parent) {
        if (s->http_prev) s->http_prev->http_next = s->http_next;
        else parent->http_children = s->http_next;
        if (s->http_next) s->http_next->http_prev = s->http_prev;
        s->http_parent = NULL;
        if (parent->closing && !parent->active_ops) reclaim_locked(parent);
    }
    if (!s->active_ops) reclaim_locked(s);
}

bool net_http_attach(int64_t listener, int64_t client) {
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *server = lookup_locked(listener), *conn = lookup_locked(client);
    bool attached = server && server->is_listener && conn && !conn->is_listener && !conn->http_parent;
    if (attached) {
        conn->http_parent = server;
        conn->http_next = server->http_children;
        if (conn->http_next) conn->http_next->http_prev = conn;
        server->http_children = conn;
    }
    pthread_mutex_unlock(&rt_net_mu);
    return attached;
}

void net_http_stop(int64_t listener) {
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *s = lookup_any_locked(listener);
    if (s && s->is_listener) {
        if (!s->closing) close_slot_locked(s);
        for (RtNetSlot *conn = s->http_children, *next; conn; conn = next) {
            next = conn->http_next;
            if (!conn->http_active) close_slot_locked(conn);
        }
    }
    pthread_mutex_unlock(&rt_net_mu);
}

bool net_http_pending(int64_t listener, bool abort_clients) {
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *s = lookup_any_locked(listener);
    bool pending = s && s->is_listener && (s->fd >= 0 || s->http_children);
    if (pending && abort_clients)
        while (s->http_children) close_slot_locked(s->http_children);
    pthread_mutex_unlock(&rt_net_mu);
    return pending;
}

void rt_net_signal_shutdown(void) {
    pthread_mutex_lock(&rt_net_mu);
    if (!g_net_stopping) {
        g_net_stopping = true;
        for (unsigned i = 0; i < g_net_page_count; i++)
            for (unsigned j = 0; j < NET_PAGE_SIZE; j++) {
                RtNetSlot *s = &g_net_pages[i][j];
                if (s->in_use && !s->closing) close_slot_locked(s);
            }
        rt_netpoll_stop_locked();
        http_idle_expire_locked(INT64_MAX);
        if (g_net_stop_pipe[1] >= 0) {
            char byte = 1;
            while (write(g_net_stop_pipe[1], &byte, 1) < 0 && errno == EINTR) {}
        }
    }
    pthread_mutex_unlock(&rt_net_mu);
}

void rt_net_cleanup_all(void) {
    rt_netpoll_cleanup();
    pthread_mutex_lock(&rt_net_mu);
    for (unsigned i = 0; i < g_net_page_count; i++) {
        RtNetSlot *page = g_net_pages[i];
        for (unsigned j = 0; j < NET_PAGE_SIZE; j++)
            if (page[j].in_use) reclaim_locked(&page[j]);
        free(page);
        g_net_pages[i] = NULL;
    }
    g_net_page_count = 0;
    g_net_free = NET_MAX_SLOTS;
    if (g_net_stop_pipe[0] >= 0) close(g_net_stop_pipe[0]);
    if (g_net_stop_pipe[1] >= 0) close(g_net_stop_pipe[1]);
    g_net_stop_pipe[0] = g_net_stop_pipe[1] = -1;
    g_net_stopping = false;
    pthread_mutex_unlock(&rt_net_mu);
}

int64_t net_alloc_slot(int fd, bool is_listener, bool is_client_ws, uint16_t local_port,
                       char *err, size_t err_cap) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || (!(flags & O_NONBLOCK) && fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)) {
        snprintf(err, err_cap, "failed to make socket non-blocking: %s", strerror(errno));
        return -1;
    }

    pthread_mutex_lock(&rt_net_mu);
    if (g_net_stopping || (g_net_free == NET_MAX_SLOTS && !add_page_locked())) {
        if (g_net_stopping) snprintf(err, err_cap, "network is shutting down");
        else if (g_net_page_count == NET_PAGES)
            snprintf(err, err_cap, "socket handle limit exceeded (%d)", NET_MAX_SLOTS);
        else snprintf(err, err_cap, "out of memory");
        pthread_mutex_unlock(&rt_net_mu);
        return -1;
    }

    uint16_t index = (uint16_t)g_net_free;
    RtNetSlot *s = net_slot_at_locked(index);
    g_net_free = s->next_free;
    // Keep generations distinct across page teardown and repeated rt_run calls.
    if (g_net_generation == (INT64_MAX >> 16)) g_net_generation = 0;
    *s = (RtNetSlot){
        .in_use = true, .is_listener = is_listener, .is_client_ws = is_client_ws,
        .gen = ++g_net_generation, .fd = fd, .local_port = local_port, .index = index,
    };
    int64_t handle = (int64_t)((s->gen << 16) | index);
    pthread_mutex_unlock(&rt_net_mu);
    return handle;
}

static InstarProc *net_current_proc(void) {
    return rt_sched ? rt_sched->current : NULL;
}

static bool net_has_access(const RtNetSlot *s, const InstarProc *proc) {
    return !s->owner || (proc && s->owner == proc->packed_pid);
}

RtNetSlot *net_acquire(int64_t handle) {
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *s = lookup_locked(handle);
    if (s && !net_has_access(s, net_current_proc())) s = NULL;
    if (s) s->active_ops++;
    pthread_mutex_unlock(&rt_net_mu);
    return s;
}

static void net_owner_exit(void *handle, V pid, V reason) {
    (void)pid;
    (void)reason;
    net_close_handle((int64_t)(intptr_t)handle);
}

bool net_claim_handle(int64_t handle) {
    InstarProc *proc = net_current_proc();
    if (!proc) return false;
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *s = lookup_locked(handle);
    bool ok = s && !s->owner && !s->is_listener;
    if (ok) {
        s->owner_hook = rt_add_exit_hook(proc, net_owner_exit, (void *)(intptr_t)handle);
        ok = s->owner_hook != NULL;
        if (ok) s->owner = proc->packed_pid;
    }
    pthread_mutex_unlock(&rt_net_mu);
    return ok;
}

void net_release(RtNetSlot *s) {
    if (!s) return;
    pthread_mutex_lock(&rt_net_mu);
    if (--s->active_ops == 0 && s->closing) reclaim_locked(s);
    pthread_mutex_unlock(&rt_net_mu);
}

void net_op_release(RtNetOp *op) {
    rt_netpoll_unlock(op);
    net_release(op->slot);
}

static void net_close_held(void *handle) { net_close_handle((int64_t)(intptr_t)handle); }

V net_give_handle(int64_t handle) {
    rt_hold(net_close_held, (void *)(intptr_t)handle);
    V res = rt_ok(vi(handle));
    rt_keep();
    return res;
}

V instar_socket_try_clone(int n, V *args) {
    (void)n;
    RtNetSlot *source = net_acquire(args[0].i);
    if (!source) return rt_err(vi(EBADF));

    int fd = fcntl(source->fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        int error = errno;
        net_release(source);
        return rt_err(vi(error));
    }
    char message[128];
    int64_t handle = net_alloc_slot(fd, false, false, 0, message, sizeof(message));
    if (handle < 0) {
        close(fd);
        net_release(source);
        return rt_err(vi(ENFILE));
    }

    int error = 0;
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *copy = lookup_locked(handle);
    if (source->closing || !copy) {
        error = EBADF;
    } else {
        if (!source->socket_shared) {
            source->socket_shared = malloc(sizeof(*source->socket_shared));
            if (source->socket_shared)
                *source->socket_shared = (RtSharedSocketOptions){1, source->socket_options};
        }
        if (source->socket_shared) {
            copy->socket_shared = source->socket_shared;
            copy->socket_shared->slots++;
        } else {
            error = ENOMEM;
        }
    }
    // A failed clone never shuts down the original open file description.
    if (error && copy) {
        copy->closing = true;
        reclaim_locked(copy);
    }
    pthread_mutex_unlock(&rt_net_mu);
    net_release(source);
    return error ? rt_err(vi(error)) : net_give_handle(handle);
}

static RtSocketOptions *socket_options_locked(RtNetSlot *s) {
    return s->socket_shared ? &s->socket_shared->options : &s->socket_options;
}

RtSocketOptions net_socket_options(RtNetSlot *s) {
    pthread_mutex_lock(&rt_net_mu);
    RtSocketOptions options = *socket_options_locked(s);
    pthread_mutex_unlock(&rt_net_mu);
    return options;
}

void net_set_socket_option(RtNetSlot *s, int option, int64_t value) {
    pthread_mutex_lock(&rt_net_mu);
    RtSocketOptions *options = socket_options_locked(s);
    if (option == 0) options->nonblocking = value != 0;
    else if (option == 1) options->read_ms = value;
    else options->write_ms = value;
    pthread_mutex_unlock(&rt_net_mu);
}

int net_wake_pipe(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC | O_NONBLOCK);
#else
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; i++) {
        if (fcntl(fds[i], F_SETFD, FD_CLOEXEC) == 0 &&
            fcntl(fds[i], F_SETFL, O_NONBLOCK) == 0) continue;
        close(fds[0]);
        close(fds[1]);
        fds[0] = fds[1] = -1;
        return -1;
    }
    return 0;
#endif
}

// Private outbound transports that still run on dirty workers need a blocking
// wait. A shared shutdown pipe interrupts them, including a connect in flight.
static int net_raw_stop_fd(void) {
    pthread_mutex_lock(&rt_net_mu);
    if (!g_net_stopping && g_net_stop_pipe[0] < 0) (void)net_wake_pipe(g_net_stop_pipe);
    int fd = g_net_stopping ? -1 : g_net_stop_pipe[0];
    pthread_mutex_unlock(&rt_net_mu);
    return fd;
}

int net_poll_raw(int fd, RtNetDirection direction, int64_t deadline_ms) {
    int stop_fd = net_raw_stop_fd();
    if (stop_fd < 0) return -1;
    struct pollfd fds[2] = {{.fd = fd, .events = direction == RT_NET_READ ? POLLIN : POLLOUT},
                            {.fd = stop_fd, .events = POLLIN}};
    for (;;) {
        int wait_ms = -1;
        if (deadline_ms >= 0) {
            int64_t left = deadline_ms - rt_netpoll_now_ms();
            if (left <= 0) return 0;
            wait_ms = left > INT_MAX ? INT_MAX : (int)left;
        }
        int rc = poll(fds, 2, wait_ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return rc;
        return fds[1].revents ? -1 : 1;
    }
}

int64_t net_make_deadline(int64_t timeout_ms) {
    if (timeout_ms < 0) return -1;
    return rt_deadline_add(rt_netpoll_now_ms(), timeout_ms);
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
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *s = lookup_locked(handle);
    if (s) close_slot_locked(s);
    pthread_mutex_unlock(&rt_net_mu);
}

V instar_net_close(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return rt_err(vs("net::close expects handle"));
    pthread_mutex_lock(&rt_net_mu);
    RtNetSlot *s = lookup_locked(args[0].i);
    InstarProc *proc = net_current_proc();
    bool denied = s && !net_has_access(s, proc);
    if (s && !denied) {
        if (s->owner_hook) rt_remove_exit_hook(proc, s->owner_hook);
        close_slot_locked(s);
    }
    pthread_mutex_unlock(&rt_net_mu);
    if (denied) return rt_err(vs("socket belongs to another actor"));
    return rt_ok(VUNIT);
}

V instar_net_owned_is_open(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return vb(false);
    RtNetSlot *s = net_acquire(args[0].i);
    bool open = s && s->owner;
    net_release(s);
    return vb(open);
}

V std_live_secure_transport(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return vb(false);
    RtNetSlot *s = net_acquire(args[0].i);
    bool secure = s && s->read_transport;
    net_release(s);
    return vb(secure);
}
