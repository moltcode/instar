#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <stdlib.h>
#include <time.h>

// ---------------------------------------------------------------------------
// Monotonic & Virtual Clock
// ---------------------------------------------------------------------------
static int64_t rt_os_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

int64_t rt_now_ms(void) {
    if (rt_engine && rt_engine->use_vclock) {
        return atomic_load_explicit(&rt_engine->vclock_ms, memory_order_acquire);
    }
    return rt_os_now_ms();
}

void rt_vclock_advance(int64_t delta_ms) {
    if (!rt_engine || !rt_engine->use_vclock) return;
    if (delta_ms > 0) {
        atomic_fetch_add_explicit(&rt_engine->vclock_ms, delta_ms, memory_order_acq_rel);
    }
    rt_timers_fire_due();
}

void rt_vclock_set(int64_t ms) {
    if (!rt_engine || !rt_engine->use_vclock) return;
    int64_t cur = atomic_load_explicit(&rt_engine->vclock_ms, memory_order_relaxed);
    while (ms > cur) {
        if (atomic_compare_exchange_weak_explicit(&rt_engine->vclock_ms, &cur, ms,
                                                  memory_order_acq_rel, memory_order_relaxed))
            break;
    }
    rt_timers_fire_due();
}

// ---------------------------------------------------------------------------
// Indexed Binary Min-Heap for Timers (Worker-Local, O(log N), Zero Locks)
// ---------------------------------------------------------------------------
static bool rt_timer_less(const RtTimer *a, const RtTimer *b) {
    if (a->deadline_ms != b->deadline_ms) return a->deadline_ms < b->deadline_ms;
    return a->seq < b->seq;
}

static void rt_timer_swap(int i, int j) {
    RtSched *s = rt_sched;
    RtTimer *tmp = s->timers[i];
    s->timers[i] = s->timers[j];
    s->timers[j] = tmp;
    s->timers[i]->heap_idx = i;
    s->timers[j]->heap_idx = j;
}

static void rt_timer_sift_up(int i) {
    RtSched *s = rt_sched;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (!rt_timer_less(s->timers[i], s->timers[p])) break;
        rt_timer_swap(i, p);
        i = p;
    }
}

static void rt_timer_sift_down(int i) {
    RtSched *s = rt_sched;
    for (;;) {
        int l = 2 * i + 1;
        int r = 2 * i + 2;
        int best = i;
        if (l < s->timer_len && rt_timer_less(s->timers[l], s->timers[best])) best = l;
        if (r < s->timer_len && rt_timer_less(s->timers[r], s->timers[best])) best = r;
        if (best == i) break;
        rt_timer_swap(i, best);
        i = best;
    }
}

void rt_timer_add(RtTimer *t, int64_t deadline_ms) {
    RtSched *s = rt_sched;
    if (!s) return;
    if (t->active) rt_timer_cancel(t);
    if (s->timer_len == s->timer_cap) {
        int ncap = s->timer_cap ? s->timer_cap * 2 : 64;
        s->timers = (RtTimer **)realloc(s->timers, (size_t)ncap * sizeof(RtTimer *));
        s->timer_cap = ncap;
    }
    t->deadline_ms = deadline_ms;
    t->seq = ++s->timer_seq;
    t->active = true;
    int idx = s->timer_len++;
    t->heap_idx = idx;
    s->timers[idx] = t;
    rt_timer_sift_up(idx);
    atomic_store_explicit(&s->next_timer_ms, s->timers[0]->deadline_ms, memory_order_release);
}

void rt_timer_cancel(RtTimer *t) {
    RtSched *s = rt_sched;
    if (!s || !t->active || t->heap_idx < 0) return;
    int idx = t->heap_idx;
    int last = --s->timer_len;
    t->active = false;
    t->heap_idx = -1;
    if (idx != last) {
        s->timers[idx] = s->timers[last];
        s->timers[idx]->heap_idx = idx;
        rt_timer_sift_up(idx);
        rt_timer_sift_down(idx);
    }
    int64_t next_t = s->timer_len > 0 ? s->timers[0]->deadline_ms : INT64_MAX;
    atomic_store_explicit(&s->next_timer_ms, next_t, memory_order_release);
}

void rt_timers_fire_due(void) {
    RtSched *s = rt_sched;
    if (!s) return;
    int64_t now = rt_now_ms();
    if (s->timer_len > 0 && s->timers[0]->deadline_ms <= now) {
        // Mark worker active BEFORE popping due timers so s->next_timer_ms never
        // transitions to INT64_MAX while s->is_idle is still true!
        atomic_store_explicit(&s->is_idle, false, memory_order_seq_cst);
        atomic_fetch_add_explicit(&s->engine->activity_epoch, 1U, memory_order_seq_cst);
    }
    while (s->timer_len > 0 && s->timers[0]->deadline_ms <= now) {
        RtTimer *t = s->timers[0];
        rt_timer_cancel(t);
        if (t->proc && t->proc->state != PROC_DEAD && t->proc->state != PROC_EXITING) {
            rt_wake(t->proc);
        }
    }
}

V rt_sleep(int64_t ms) {
    if (!rt_sched || !rt_sched->current) return VUNIT;
    if (ms <= 0) {
        rt_yield_slow();
        return VUNIT;
    }
    InstarProc *self = rt_sched->current;
    int64_t deadline = rt_deadline_add(rt_now_ms(), ms);
    while (rt_now_ms() < deadline) {
        rt_check_pending_exit();
        if (rt_heap_over_limit(self)) rt_oom();
        rt_timer_add(&self->timer, deadline);
        self->state = PROC_SLEEPING;
        rt_switch_to_sched(self);
    }
    rt_check_pending_exit();
    return VUNIT;
}
