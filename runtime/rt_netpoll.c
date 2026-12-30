#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_net_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#ifdef __linux__
#include <sys/epoll.h>
#else
#include <sys/event.h>
#endif

enum { NET_PENDING = 2, NET_READ_MASK = 1 << RT_NET_READ, NET_WRITE_MASK = 1 << RT_NET_WRITE };

// The waiting continuation lives on the actor stack. The owner removes it
// under rt_net_mu before that stack can be reclaimed.
struct RtNetWait {
    InstarProc *proc;
    RtSched *worker;
    RtNetSlot *slot;
    RtNetOp *op; // non-NULL for a wait on the operation lane
    RtNetDirection direction;
    RtNetWait *prev;
    RtNetWait *next;
    int64_t deadline;
    size_t heap_index;
    int result;
};

static pthread_cond_t sync_wait_cv = PTHREAD_COND_INITIALIZER;

static struct {
    int fd;
    int wake[2];
    pthread_t thread;
    bool stopping;
    uint64_t sequence;
    RtNetWait **heap;
    size_t len;
    size_t cap;
    _Atomic size_t pending;
} poller = {.fd = -1, .wake = {-1, -1}};

int64_t rt_netpoll_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void notify_poller(void) {
    char byte = 1;
    while (write(poller.wake[1], &byte, 1) < 0 && errno == EINTR) {}
}

static void heap_store(size_t i, RtNetWait *wait) {
    poller.heap[i] = wait;
    wait->heap_index = i;
}

static void heap_up(size_t i, RtNetWait *wait) {
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (poller.heap[parent]->deadline <= wait->deadline) break;
        heap_store(i, poller.heap[parent]);
        i = parent;
    }
    heap_store(i, wait);
}

static bool heap_add(RtNetWait *wait) {
    if (wait->deadline < 0) return true;
    bool earliest = !poller.len || wait->deadline < poller.heap[0]->deadline;
    if (poller.len == poller.cap) {
        size_t cap = poller.cap ? poller.cap * 2 : 64;
        RtNetWait **heap = realloc(poller.heap, cap * sizeof(*heap));
        if (!heap) return false;
        poller.heap = heap;
        poller.cap = cap;
    }
    heap_up(poller.len++, wait);
    if (earliest) notify_poller();
    return true;
}

static void heap_remove(RtNetWait *wait) {
    size_t i = wait->heap_index;
    if (i == SIZE_MAX) return;
    wait->heap_index = SIZE_MAX;
    RtNetWait *last = poller.heap[--poller.len];
    if (i == poller.len) return;
    if (last->deadline < wait->deadline) {
        heap_up(i, last);
        return;
    }
    while (2 * i + 1 < poller.len) {
        size_t child = 2 * i + 1;
        if (child + 1 < poller.len && poller.heap[child + 1]->deadline < poller.heap[child]->deadline)
            child++;
        if (poller.heap[child]->deadline >= last->deadline) break;
        heap_store(i, poller.heap[child]);
        i = child;
    }
    heap_store(i, last);
}

#ifdef __linux__
typedef struct epoll_event NetEvent;

static int kernel_open(void) { return epoll_create1(EPOLL_CLOEXEC); }

static bool kernel_update(int fd, unsigned old, unsigned mask, uint64_t cookie) {
    struct epoll_event event = {.data.u64 = cookie};
    if (mask & NET_READ_MASK) event.events |= EPOLLIN | EPOLLRDHUP;
    if (mask & NET_WRITE_MASK) event.events |= EPOLLOUT;
    int op = !mask ? EPOLL_CTL_DEL : old ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    int rc;
    do { rc = epoll_ctl(poller.fd, op, fd, &event); } while (rc < 0 && errno == EINTR);
    return rc == 0;
}

static int kernel_wait(NetEvent *events, int count, int ms) {
    return epoll_wait(poller.fd, events, count, ms);
}

static uint64_t event_cookie(NetEvent event) { return event.data.u64; }

static unsigned event_mask(NetEvent event) {
    if (event.events & (EPOLLERR | EPOLLHUP)) return NET_READ_MASK | NET_WRITE_MASK;
    return ((event.events & (EPOLLIN | EPOLLRDHUP)) ? NET_READ_MASK : 0) |
           ((event.events & EPOLLOUT) ? NET_WRITE_MASK : 0);
}
#else
typedef struct kevent NetEvent;

static int kernel_open(void) {
    int fd = kqueue();
    if (fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool kernel_update(int fd, unsigned old, unsigned mask, uint64_t cookie) {
    bool ok = true;
    for (unsigned dir = RT_NET_READ; dir <= RT_NET_WRITE; dir++) {
        unsigned bit = 1U << dir;
        if (!((old | mask) & bit)) continue;
        NetEvent event;
        EV_SET(&event, (uintptr_t)fd, dir == RT_NET_READ ? EVFILT_READ : EVFILT_WRITE,
               (mask & bit) ? EV_ADD : EV_DELETE, 0, 0, (void *)(uintptr_t)cookie);
        int rc;
        do { rc = kevent(poller.fd, &event, 1, NULL, 0, NULL); } while (rc < 0 && errno == EINTR);
        if (rc < 0 && !(!(mask & bit) && errno == ENOENT)) ok = false;
    }
    return ok;
}

static int kernel_wait(NetEvent *events, int count, int ms) {
    struct timespec timeout = {ms / 1000, (ms % 1000) * 1000000L};
    return kevent(poller.fd, NULL, 0, events, count, ms < 0 ? NULL : &timeout);
}

static uint64_t event_cookie(NetEvent event) { return (uint64_t)(uintptr_t)event.udata; }

static unsigned event_mask(NetEvent event) {
    return event.filter == EVFILT_READ ? NET_READ_MASK : NET_WRITE_MASK;
}
#endif

static void unlink_wait(RtNetWait *wait) {
    RtNetLane *lane = &wait->slot->lanes[wait->direction];
    if (wait->op) {
        if (wait->prev) wait->prev->next = wait->next;
        else lane->head = wait->next;
        if (wait->next) wait->next->prev = wait->prev;
        else lane->tail = wait->prev;
    } else {
        if (wait->prev) wait->prev->next = wait->next;
        else lane->io = wait->next;
        if (wait->next) wait->next->prev = wait->prev;
    }
    heap_remove(wait);
}

static void complete(RtNetWait *wait, int result) {
    unlink_wait(wait);
    wait->result = result;
    RtSched *worker = wait->worker;
    if (worker) {
        pthread_mutex_lock(&worker->wake_mu);
        rt_io_ready_add_locked(worker, wait->proc);
        pthread_mutex_unlock(&worker->wake_mu);
        rt_worker_wake(worker);
    } else {
        pthread_cond_broadcast(&sync_wait_cv);
    }
    // Publish readiness before dropping the count used to detect scheduler deadlock.
    atomic_fetch_sub_explicit(&poller.pending, 1, memory_order_release);
}

static void sync_interest(RtNetSlot *s) {
    unsigned mask = (s->lanes[RT_NET_READ].io ? NET_READ_MASK : 0) |
                    (s->lanes[RT_NET_WRITE].io ? NET_WRITE_MASK : 0);
    if (mask == s->poll_mask) return;

    // The low 16 bits index a stable slot. A fresh cookie on every interest
    // change rejects events copied out of the kernel before removal or FD reuse.
    uint64_t cookie = (++poller.sequence << 16) | s->index;
    if (kernel_update(s->fd, s->poll_mask, mask, cookie)) {
        s->poll_cookie = mask ? cookie : 0;
        s->poll_mask = mask;
        return;
    }
    (void)kernel_update(s->fd, s->poll_mask | mask, 0, 0);
    s->poll_cookie = 0;
    s->poll_mask = 0;
    for (unsigned dir = RT_NET_READ; dir <= RT_NET_WRITE; dir++)
        while (s->lanes[dir].io) complete(s->lanes[dir].io, -1);
}

static void *poll_loop(void *arg) {
    (void)arg;
    int timeout = -1;
    for (;;) {
        NetEvent events[64];
        int n = kernel_wait(events, 64, timeout);
        if (n < 0 && errno != EINTR) {
            rt_net_signal_shutdown();
            break;
        }

        pthread_mutex_lock(&rt_net_mu);
        if (poller.stopping) {
            pthread_mutex_unlock(&rt_net_mu);
            break;
        }

        int64_t now = rt_netpoll_now_ms();
        while (poller.len && poller.heap[0]->deadline <= now) {
            RtNetWait *wait = poller.heap[0];
            RtNetSlot *s = wait->slot;
            complete(wait, 0);
            sync_interest(s);
        }
        for (int i = 0; i < n; i++) {
            uint64_t cookie = event_cookie(events[i]);
            if (cookie == 0) {
                char buf[256];
                while (read(poller.wake[0], buf, sizeof(buf)) > 0) {}
                continue;
            }
            RtNetSlot *s = net_slot_at_locked((uint16_t)cookie);
            if (!s || cookie != s->poll_cookie) continue;
            unsigned ready = event_mask(events[i]);
            for (unsigned dir = RT_NET_READ; dir <= RT_NET_WRITE; dir++)
                while ((ready & (1U << dir)) && s->lanes[dir].io) complete(s->lanes[dir].io, 1);
            sync_interest(s);
        }
        int64_t expiry = http_idle_expire_locked(now);
        if (poller.len && (expiry < 0 || poller.heap[0]->deadline < expiry)) expiry = poller.heap[0]->deadline;
        int64_t left = expiry < 0 ? -1 : expiry - now;
        timeout = expiry < 0 ? -1 : left <= 0 ? 0 : left > INT_MAX ? INT_MAX : (int)left;
        pthread_mutex_unlock(&rt_net_mu);
    }
    return NULL;
}

static bool start_locked(void) {
    if (poller.stopping) return false;
    if (poller.fd >= 0) return true;
    poller.fd = kernel_open();
    if (poller.fd < 0) return false;
    if (net_wake_pipe(poller.wake) == 0 &&
        kernel_update(poller.wake[0], 0, NET_READ_MASK, 0) &&
        pthread_create(&poller.thread, NULL, poll_loop, NULL) == 0) return true;
    if (poller.wake[0] >= 0) close(poller.wake[0]);
    if (poller.wake[1] >= 0) close(poller.wake[1]);
    close(poller.fd);
    poller.wake[0] = poller.wake[1] = poller.fd = -1;
    return false;
}

bool rt_netpoll_wake_idle_locked(void) {
    if (!start_locked()) return false;
    notify_poller();
    return true;
}

static int park_locked(RtNetWait *wait) {
    InstarProc *self = wait->proc;
    if (self) self->active_net_wait = wait;
    atomic_fetch_add_explicit(&poller.pending, 1, memory_order_relaxed);
    RtNetLane *lane = &wait->slot->lanes[wait->direction];
    if (wait->op) {
        wait->prev = lane->tail;
        if (lane->tail) lane->tail->next = wait;
        else lane->head = wait;
        lane->tail = wait;
    } else {
        wait->next = lane->io;
        if (lane->io) lane->io->prev = wait;
        lane->io = wait;
        sync_interest(wait->slot);
    }

    if (!self) {
        while (wait->result == NET_PENDING) pthread_cond_wait(&sync_wait_cv, &rt_net_mu);
        return wait->result;
    }
    while (wait->result == NET_PENDING) {
        self->state = PROC_NET_WAITING;
        pthread_mutex_unlock(&rt_net_mu);
        rt_switch_to_sched(self);
        rt_check_pending_exit();
        pthread_mutex_lock(&rt_net_mu);
    }
    self->active_net_wait = NULL;
    pthread_mutex_lock(&wait->worker->wake_mu);
    rt_io_ready_remove_locked(wait->worker, self);
    pthread_mutex_unlock(&wait->worker->wake_mu);
    return wait->result;
}

static int register_locked(RtNetSlot *s, RtNetOp *op, RtNetDirection direction, int64_t deadline) {
    if (deadline >= 0 && deadline <= rt_netpoll_now_ms()) return 0;
    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    RtNetWait wait = {
        .proc = self, .worker = self ? rt_sched : NULL, .slot = s, .op = op,
        .direction = direction, .deadline = deadline, .heap_index = SIZE_MAX, .result = NET_PENDING,
    };
    if (!start_locked() || !heap_add(&wait)) return -1;
    return park_locked(&wait);
}

int rt_netpoll_wait(RtNetSlot *s, RtNetDirection direction, int64_t deadline) {
    if (!s->gen) return net_poll_raw(s->fd, direction, deadline);
    rt_check_pending_exit();
    pthread_mutex_lock(&rt_net_mu);
    int result = -1;
    if (!s->closing && !poller.stopping)
        result = register_locked(s, NULL, direction, deadline);
    pthread_mutex_unlock(&rt_net_mu);
    return result;
}

int rt_netpoll_lock(RtNetOp *op, RtNetDirection direction, int64_t deadline) {
    rt_check_pending_exit();
    RtNetSlot *s = op->slot;
    op->direction = direction;
    pthread_mutex_lock(&rt_net_mu);
    int result = -1;
    RtNetLane *lane = &s->lanes[direction];
    if (!s->closing && !poller.stopping) {
        if (!lane->busy) {
            lane->busy = op->locked = true;
            result = 1;
        } else {
            result = register_locked(s, op, direction, deadline);
        }
    }
    pthread_mutex_unlock(&rt_net_mu);
    return result;
}

void rt_netpoll_unlock(RtNetOp *op) {
    if (!op->locked) return;
    pthread_mutex_lock(&rt_net_mu);
    op->locked = false;
    RtNetSlot *s = op->slot;
    RtNetLane *lane = &s->lanes[op->direction];
    lane->busy = false;
    int64_t now = lane->head ? rt_netpoll_now_ms() : 0;
    while (lane->head && !s->closing && !poller.stopping) {
        RtNetWait *wait = lane->head;
        if (wait->deadline >= 0 && wait->deadline <= now) {
            complete(wait, 0);
            continue;
        }
        lane->busy = wait->op->locked = true;
        complete(wait, 1);
        break;
    }
    pthread_mutex_unlock(&rt_net_mu);
}

bool rt_netpoll_has_pending(void) {
    return atomic_load_explicit(&poller.pending, memory_order_acquire) != 0;
}

void rt_netpoll_detach_proc(InstarProc *p) {
    pthread_mutex_lock(&rt_net_mu);
    RtNetWait *wait = p->active_net_wait;
    if (wait->result == NET_PENDING) {
        unlink_wait(wait);
        sync_interest(wait->slot);
        atomic_fetch_sub_explicit(&poller.pending, 1, memory_order_release);
    } else {
        pthread_mutex_lock(&wait->worker->wake_mu);
        rt_io_ready_remove_locked(wait->worker, p);
        pthread_mutex_unlock(&wait->worker->wake_mu);
    }
    p->active_net_wait = NULL;
    pthread_mutex_unlock(&rt_net_mu);
}

void rt_netpoll_close_locked(RtNetSlot *s) {
    for (unsigned dir = RT_NET_READ; dir <= RT_NET_WRITE; dir++) {
        RtNetLane *lane = &s->lanes[dir];
        while (lane->io) complete(lane->io, -1);
        while (lane->head) complete(lane->head, -1);
    }
    sync_interest(s);
}

void rt_netpoll_stop_locked(void) {
    poller.stopping = true;
    if (poller.fd >= 0) notify_poller();
}

void rt_netpoll_cleanup(void) {
    if (poller.fd >= 0) {
        pthread_join(poller.thread, NULL);
        close(poller.fd);
        close(poller.wake[0]);
        close(poller.wake[1]);
        poller.wake[0] = poller.wake[1] = poller.fd = -1;
    }
    free(poller.heap);
    poller.heap = NULL;
    poller.cap = poller.len = 0;
    poller.stopping = false;
}
