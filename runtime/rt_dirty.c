#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Bounded Dirty / Blocking FFI Thread Pool (2 * ncpu threads, lazy spawn)
// Every job owns a heap-allocated DirtyTask with deep-copied inputs so even
// if the calling actor is brutally killed mid-blocking-op, the dirty pthread
// never touches actor-stack or GC-heap memory and frees the task safely.
// ---------------------------------------------------------------------------
typedef struct DirtyTask {
    void (*fn)(void *ud);
    void (*cancel)(void *ud);
    RtDirtyCleanupFn cleanup;
    void *ud;
    RtSched *sched;       // owning worker box of caller
    InstarProc *caller;     // protected by sched->wake_mu; NULL if caller died
    bool done;            // protected by sched->wake_mu
    bool parked;          // protected by sched->wake_mu; true once caller parks
} DirtyTask;

typedef struct DirtyPool {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t *threads;
    int worker_limit;
    int worker_count;
    int busy_workers;
    bool stop;

    DirtyTask **queue;
    int cap;
    int head;
    int tail;
    int len;
    int inflight;

    _Atomic int64_t stat_ops;
    int64_t stat_rejected;
} DirtyPool;

static DirtyPool g_dirty;
static bool g_dirty_inited = false;
void (*rt_sql_cleanup_hook)(void) = NULL;

static void *dirty_worker_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_dirty.mu);
        while (!g_dirty.stop && g_dirty.len == 0) {
            pthread_cond_wait(&g_dirty.cv, &g_dirty.mu);
        }
        if (g_dirty.stop && g_dirty.len == 0) {
            pthread_mutex_unlock(&g_dirty.mu);
            return NULL;
        }
        DirtyTask *task = g_dirty.queue[g_dirty.head];
        g_dirty.head = (g_dirty.head + 1) % g_dirty.cap;
        g_dirty.len--;
        g_dirty.busy_workers++;
        pthread_mutex_unlock(&g_dirty.mu);

        if (task->fn) task->fn(task->ud);
        // Count the completed op before waking the caller so callers observe it immediately.
        atomic_fetch_add_explicit(&g_dirty.stat_ops, 1, memory_order_release);

        pthread_mutex_lock(&g_dirty.mu);
        g_dirty.busy_workers--;
        pthread_mutex_unlock(&g_dirty.mu);

        RtSched *s = task->sched;
        bool caller_gone = false;
        if (s) {
            bool notify_wake = false;
            pthread_mutex_lock(&s->wake_mu);
            task->done = true;
            InstarProc *caller = task->caller;
            if (!caller) {
                caller_gone = true;
            } else if (task->parked) {
                rt_io_ready_add_locked(s, caller);
                notify_wake = true;
            }
            pthread_mutex_unlock(&s->wake_mu);
            if (notify_wake && s->wake_pipe[1] >= 0)
                rt_notify_pipe(s->wake_pipe[1]);
        } else {
            caller_gone = true;
        }

        // Decrement inflight ONLY after publishing completion to io_ready + wake_pipe,
        // paired with rt_io_has_pending() reading inflight BEFORE io_ready_len.
        pthread_mutex_lock(&g_dirty.mu);
        g_dirty.inflight--;
        pthread_mutex_unlock(&g_dirty.mu);

        // If caller died before we finished, we own cleanup!
        if (caller_gone) {
            if (task->cleanup) task->cleanup(task->ud);
            free(task);
        }
    }
}

void rt_dirty_init(int workers, int queue_cap) {
    memset(&g_dirty, 0, sizeof(g_dirty));
    pthread_mutex_init(&g_dirty.mu, NULL);
    pthread_cond_init(&g_dirty.cv, NULL);
    g_dirty.worker_limit = workers > 0 ? workers : 4;
    g_dirty.cap = queue_cap > 0 ? queue_cap : 1024;
    g_dirty.queue = (DirtyTask **)calloc((size_t)g_dirty.cap, sizeof(DirtyTask *));
    atomic_init(&g_dirty.stat_ops, 0);
    g_dirty_inited = true;
}

static void rt_dirty_grow_locked(void) {
    // Cover the incoming job only if the queued jobs already need all idle workers.
    if (g_dirty.worker_count >= g_dirty.worker_limit ||
        g_dirty.len < g_dirty.worker_count - g_dirty.busy_workers) return;
    if (!g_dirty.threads)
        g_dirty.threads = calloc((size_t)g_dirty.worker_limit, sizeof(pthread_t));
    if (g_dirty.threads &&
        pthread_create(&g_dirty.threads[g_dirty.worker_count], NULL, dirty_worker_main, NULL) == 0)
        g_dirty.worker_count++;
}

void rt_dirty_shutdown(void) {
    if (!g_dirty_inited) return;
    rt_net_signal_shutdown();
    pthread_mutex_lock(&g_dirty.mu);
    g_dirty.stop = true;
    pthread_cond_broadcast(&g_dirty.cv);
    pthread_mutex_unlock(&g_dirty.mu);
    for (int i = 0; i < g_dirty.worker_count; i++) {
        pthread_join(g_dirty.threads[i], NULL);
    }
    free(g_dirty.threads);
    free(g_dirty.queue);
    g_dirty.queue = NULL;
    pthread_cond_destroy(&g_dirty.cv);
    pthread_mutex_destroy(&g_dirty.mu);
    g_dirty_inited = false;
    rt_net_cleanup_all();
    if (rt_sql_cleanup_hook) {
        rt_sql_cleanup_hook();
        rt_sql_cleanup_hook = NULL;
    }
}

void rt_dirty_detach_proc(InstarProc *p) {
    if (!p || !p->active_dirty) return;
    DirtyTask *task = p->active_dirty;
    RtSched *s = task->sched ? task->sched : rt_sched;
    if (!s) return;
    p->active_dirty = NULL;

    bool already_done = false;
    pthread_mutex_lock(&s->wake_mu);
    task->caller = NULL;
    already_done = task->done;
    if (!already_done && task->cancel) task->cancel(task->ud);
    // Remove any queued completion before the caller can be freed.
    rt_io_ready_remove_locked(s, p);
    pthread_mutex_unlock(&s->wake_mu);

    if (already_done) {
        if (task->cleanup) task->cleanup(task->ud);
        free(task);
    }
}

bool rt_io_has_pending(bool include_net) {
    if (include_net && rt_netpoll_has_pending()) return true;
    if (g_dirty_inited) {
        pthread_mutex_lock(&g_dirty.mu);
        bool p = g_dirty.inflight > 0;
        pthread_mutex_unlock(&g_dirty.mu);
        if (p) return true;
    }
    RtEngine *eng = rt_engine;
    if (eng) {
        for (uint16_t i = 0; i < eng->worker_count; i++) {
            RtSched *w = &eng->workers[i];
            if (atomic_load_explicit(&w->thread_state, memory_order_acquire) == WORKER_UNSTARTED)
                continue;
            pthread_mutex_lock(&w->wake_mu);
            bool ready = (w->io_ready_len > 0);
            pthread_mutex_unlock(&w->wake_mu);
            if (ready) return true;
        }
    }
    return false;
}

int64_t rt_stat_dirty_ops(void) {
    if (!g_dirty_inited) return 0;
    return atomic_load_explicit(&g_dirty.stat_ops, memory_order_acquire);
}

int64_t rt_stat_dirty_rejected(void) {
    if (!g_dirty_inited) return 0;
    pthread_mutex_lock(&g_dirty.mu);
    int64_t v = g_dirty.stat_rejected;
    pthread_mutex_unlock(&g_dirty.mu);
    return v;
}

int rt_dirty_worker_count(void) {
    if (!g_dirty_inited) return 0;
    pthread_mutex_lock(&g_dirty.mu);
    int count = g_dirty.worker_count;
    pthread_mutex_unlock(&g_dirty.mu);
    return count;
}

static _Thread_local RtHeld held_outside_actors;
static RtHeld *held_here(void) {
    return rt_sched && rt_sched->current ? &rt_sched->current->held : &held_outside_actors;
}
static void release_held(RtHeld *held) {
    RtHeld last = *held;
    *held = (RtHeld){0};
    if (last.cleanup) last.cleanup(last.ud);
}
void rt_hold(RtDirtyCleanupFn cleanup, void *ud) {
    RtHeld *held = held_here();
    if (held->ud != ud) release_held(held);
    *held = (RtHeld){cleanup, ud};
}
void rt_release(void) { release_held(held_here()); }
void rt_keep(void) { *held_here() = (RtHeld){0}; }
void rt_release_on_exit(InstarProc *p) { release_held(&p->held); }

void rt_charge_holding(int32_t cost, void *memory) {
    RtHeld *held = held_here();
    if (held->cleanup) {
        // Only one thing is held at a time, so the turn ends at the next poll instead.
        if (instar_red > -cost) instar_red -= cost;
        return;
    }
    if (memory) rt_hold(free, memory);
    rt_charge(cost);
    if (memory) rt_keep();
}

bool rt_dirty_submit_cancellable(void (*fn)(void *), void (*cancel)(void *),
                                 RtDirtyCleanupFn cleanup, void *ud) {
    rt_hold(cleanup, ud);
    if (!rt_sched || !rt_sched->current || !g_dirty_inited) {
        if (fn) fn(ud);
        return true;
    }

    InstarProc *self = rt_sched->current;
    DirtyTask *task = (DirtyTask *)calloc(1, sizeof(DirtyTask));
    if (!task) {
        rt_release();
        return false;
    }
    task->fn = fn;
    task->cancel = cancel;
    task->cleanup = cleanup;
    task->ud = ud;
    task->sched = rt_sched;
    task->caller = self;
    task->done = false;

    pthread_mutex_lock(&g_dirty.mu);
    if (!g_dirty.stop && g_dirty.queue && g_dirty.len < g_dirty.cap)
        rt_dirty_grow_locked();
    if (g_dirty.stop || !g_dirty.queue || g_dirty.len >= g_dirty.cap || g_dirty.worker_count == 0) {
        g_dirty.stat_rejected++;
        pthread_mutex_unlock(&g_dirty.mu);
        free(task);
        rt_release();
        return false; // Bounded admission overload failure (spec §7)
    }
    g_dirty.queue[g_dirty.tail] = task;
    g_dirty.tail = (g_dirty.tail + 1) % g_dirty.cap;
    g_dirty.len++;
    g_dirty.inflight++;
    pthread_cond_signal(&g_dirty.cv);
    pthread_mutex_unlock(&g_dirty.mu);

    self->active_dirty = task;
    self->held = (RtHeld){0}; // the task owns it while it runs

    for (;;) {
        if (self->pending_kill) {
            rt_dirty_detach_proc(self);
            self->pending_kill = false;
            rt_terminate_current(rt_exit_killed());
        }
        if (self->pending_fatal_exit) {
            rt_dirty_detach_proc(self);
            self->pending_fatal_exit = false;
            V r = self->pending_fatal_reason;
            self->pending_fatal_reason = VUNIT;
            rt_terminate_current(r);
        }

        pthread_mutex_lock(&rt_sched->wake_mu);
        bool done = task->done;
        if (done) {
            if (task->parked) {
                rt_io_ready_remove_locked(rt_sched, self);
            }
        } else {
            task->parked = true;
            self->state = PROC_DIRTY_WAITING;
        }
        pthread_mutex_unlock(&rt_sched->wake_mu);
        if (done) break;

        rt_switch_to_sched(self);
    }

    self->active_dirty = NULL;
    free(task);
    rt_hold(cleanup, ud);
    return true;
}

bool rt_dirty_run(void (*fn)(void *ud), void *ud) {
    return rt_dirty_submit_owned(fn, NULL, ud);
}

bool rt_dirty_submit_owned(void (*fn)(void *ud), RtDirtyCleanupFn cleanup, void *ud) {
    return rt_dirty_submit_cancellable(fn, NULL, cleanup, ud);
}
