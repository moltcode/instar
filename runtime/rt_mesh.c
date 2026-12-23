#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Lock-Free Wakeup Notification & Lazy SPSC Ring Mesh
// ---------------------------------------------------------------------------
void rt_worker_wake(RtSched *w) {
    if (!w) return;
    if (atomic_load_explicit(&w->is_parked, memory_order_seq_cst)) {
        if (!atomic_exchange_explicit(&w->wake_notified, true, memory_order_acq_rel)) {
            if (w->wake_pipe[1] >= 0) {
                char b = 1;
                (void)write(w->wake_pipe[1], &b, 1);
            }
        }
    }
}

static void rt_worker_drain_wake_pipe(RtSched *w) {
    if (w->wake_pipe[0] >= 0) {
        char drain[64];
        while (read(w->wake_pipe[0], drain, sizeof(drain)) > 0) {}
    }
    atomic_store_explicit(&w->wake_notified, false, memory_order_release);
}

static RtSpscRing *rt_get_or_create_ring(RtEngine *eng, uint16_t src_w, uint16_t dst_w) {
    RtSpscRing *r = atomic_load_explicit(&eng->rings[src_w][dst_w], memory_order_relaxed);
    if (__builtin_expect(r != NULL, 1))
        return r;
    void *mem = NULL;
    if (posix_memalign(&mem, 64, sizeof(RtSpscRing)) != 0 || !mem)
        rt_panic("out of memory allocating SPSC worker ring");
    memset(mem, 0, sizeof(RtSpscRing));
    r = (RtSpscRing *)mem;
    atomic_store_explicit(&eng->rings[src_w][dst_w], r, memory_order_release);
    return r;
}

static bool rt_spsc_try_push(RtSpscRing *r, const RtEnvelope *env) {
    uint64_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    if (tail - r->cached_head >= RT_SPSC_RING_CAP) {
        r->cached_head = atomic_load_explicit(&r->head, memory_order_acquire);
        if (tail - r->cached_head >= RT_SPSC_RING_CAP)
            return false;
    }
    r->slots[tail & RT_SPSC_RING_MASK] = *env;
    atomic_store_explicit(&r->tail, tail + 1U, memory_order_release);
    return true;
}

static void *rt_worker_thread_main(void *arg) {
    RtSched *w = (RtSched *)arg;
    rt_sched = w;
    int page_cap = 64 / (int)w->engine->worker_count;
    if (page_cap < 8) page_cap = 8;
    lm_set_thread_page_cache_cap(page_cap);

    rt_worker_loop(w);
    rt_worker_run_shutdown(w);

    lm_thread_cleanup();
    rt_sched = NULL;
    return NULL;
}

bool rt_worker_ensure_started(RtEngine *eng, uint16_t wid) {
    if (!eng || wid >= eng->worker_count)
        return false;
    if (wid == 0)
        return true;
    RtSched *w = &eng->workers[wid];
    uint8_t ts = atomic_load_explicit(&w->thread_state, memory_order_acquire);
    if (__builtin_expect(ts == WORKER_RUNNING, 1))
        return true;
    if ((atomic_load_explicit(&eng->worker_gate, memory_order_acquire) & RT_WGATE_SHUTDOWN_BIT) != 0 ||
        atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) {
        while (ts == WORKER_STARTING) {
            sched_yield();
            ts = atomic_load_explicit(&w->thread_state, memory_order_acquire);
        }
        return ts == WORKER_RUNNING;
    }

    uint8_t expected = WORKER_UNSTARTED;
    if (!atomic_compare_exchange_strong_explicit(&w->thread_state, &expected, WORKER_STARTING,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        while (expected == WORKER_STARTING) {
            sched_yield();
            expected = atomic_load_explicit(&w->thread_state, memory_order_acquire);
        }
        return expected == WORKER_RUNNING;
    }

    uint32_t gate = atomic_load_explicit(&eng->worker_gate, memory_order_acquire);
    for (;;) {
        if ((gate & RT_WGATE_SHUTDOWN_BIT) != 0 ||
            atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) {
            atomic_store_explicit(&w->thread_state, WORKER_UNSTARTED, memory_order_release);
            return false;
        }
        if (atomic_compare_exchange_weak_explicit(&eng->worker_gate, &gate, gate + 1U,
                                                  memory_order_acq_rel, memory_order_acquire))
            break;
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    (void)pthread_attr_setstacksize(&attr, 512 * 1024);
    int rc = pthread_create(&w->thread, &attr, rt_worker_thread_main, w);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        rt_panic("failed to start scheduler worker pthread");
    atomic_store_explicit(&w->thread_state, WORKER_RUNNING, memory_order_release);
    return true;
}

static uint64_t rt_engine_started_worker_mask(RtEngine *eng, bool wait_starting) {
    uint64_t mask = 0;
    for (uint16_t i = 0; i < eng->worker_count; i++) {
        uint8_t ts = atomic_load_explicit(&eng->workers[i].thread_state, memory_order_acquire);
        while (wait_starting && ts == WORKER_STARTING) {
            sched_yield();
            ts = atomic_load_explicit(&eng->workers[i].thread_state, memory_order_acquire);
        }
        if (ts == WORKER_RUNNING || (!wait_starting && ts == WORKER_STARTING))
            mask |= (1ULL << i);
    }
    return mask;
}

bool rt_mesh_outbox_pressured(RtSched *w, uint16_t dst_worker) {
    if (!w || dst_worker >= w->engine->worker_count || dst_worker == w->worker_id)
        return false;
    if (w->outbox_stage[dst_worker].len >= RT_OUTBOX_BACKPRESSURE)
        return true;
    return false;
}

void rt_mesh_flush_outboxes(RtSched *w) {
    uint64_t mask = w->outbox_nonempty_mask;
    if (__builtin_expect(mask == 0, 1))
        return;
    RtEngine *eng = w->engine;
    while (mask != 0) {
        int dst = __builtin_ctzll(mask);
        mask &= (mask - 1ULL);
        RtOutboxStage *st = &w->outbox_stage[dst];
        if (!st->head) {
            w->outbox_nonempty_mask &= ~(1ULL << dst);
            continue;
        }
        RtSpscRing *r = rt_get_or_create_ring(eng, w->worker_id, (uint16_t)dst);
        bool pushed_any = false;
        while (st->head) {
            RtOutboxNode *n = st->head;
            if (!rt_spsc_try_push(r, &n->env))
                break;
            st->head = n->next;
            if (!st->head) st->tail = NULL;
            st->len--;
            n->next = w->outbox_node_free;
            w->outbox_node_free = n;
            pushed_any = true;
        }
        if (!st->head)
            w->outbox_nonempty_mask &= ~(1ULL << dst);
        if (pushed_any) {
            RtSched *dst_w = &eng->workers[dst];
            atomic_fetch_or_explicit(&dst_w->pending_from_mask, 1ULL << w->worker_id, memory_order_seq_cst);
            rt_worker_wake(dst_w);
        }
    }
}

void rt_mesh_send(uint16_t dst_worker, const RtEnvelope *env) {
    RtSched *w = rt_sched;
    RtEngine *eng = rt_engine;
    if (!eng || dst_worker >= eng->worker_count)
        return;

    if (env->op != ENV_FREE_SLOT &&
        !atomic_load_explicit(&eng->shutting_down, memory_order_relaxed) &&
        (atomic_load_explicit(&eng->worker_gate, memory_order_relaxed) & RT_WGATE_SHUTDOWN_BIT) == 0)
        rt_worker_ensure_started(eng, dst_worker);

    if (w)
        rt_flush_current_reductions(w);
    atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_relaxed);

    // Safe MPSC fallback when invoked from a non-worker thread (e.g. external C test/FFI thread):
    // never touch any worker's private SPSC producer ring or outbox_stage!
    if (!w) {
        RtSched *dst_w = &eng->workers[dst_worker];
        RtOutboxNode *n = (RtOutboxNode *)malloc(sizeof(RtOutboxNode));
        if (!n)
            rt_panic("out of memory allocating external envelope");
        n->env = *env;
        n->next = NULL;
        pthread_mutex_lock(&dst_w->wake_mu);
        if (dst_w->ext_inbox_tail) dst_w->ext_inbox_tail->next = n;
        else dst_w->ext_inbox_head = n;
        dst_w->ext_inbox_tail = n;
        atomic_store_explicit(&dst_w->has_ext_inbox, true, memory_order_seq_cst);
        pthread_mutex_unlock(&dst_w->wake_mu);
        rt_worker_wake(dst_w);
        return;
    }

    if (dst_worker == w->worker_id) {
        // Direct local loopback if ever targeted at self
        RtSpscRing *r = rt_get_or_create_ring(eng, w->worker_id, dst_worker);
        if (w->outbox_stage[dst_worker].head == NULL && rt_spsc_try_push(r, env)) {
            atomic_fetch_or_explicit(&w->pending_from_mask, 1ULL << w->worker_id, memory_order_seq_cst);
            return;
        }
    }

    RtOutboxStage *st = &w->outbox_stage[dst_worker];
    RtSpscRing *r = rt_get_or_create_ring(eng, w->worker_id, dst_worker);
    if (__builtin_expect(st->head == NULL, 1) && rt_spsc_try_push(r, env)) {
        RtSched *dst_w = &eng->workers[dst_worker];
        atomic_fetch_or_explicit(&dst_w->pending_from_mask, 1ULL << w->worker_id, memory_order_seq_cst);
        rt_worker_wake(dst_w);
        return;
    }

    RtOutboxNode *n;
    if (w->outbox_node_free) {
        n = w->outbox_node_free;
        w->outbox_node_free = n->next;
    } else {
        n = (RtOutboxNode *)malloc(sizeof(RtOutboxNode));
    }
    n->env = *env;
    n->next = NULL;
    if (st->tail) st->tail->next = n;
    else st->head = n;
    st->tail = n;
    st->len++;
    w->outbox_nonempty_mask |= (1ULL << dst_worker);

    RtSched *dst_w = &eng->workers[dst_worker];
    rt_worker_wake(dst_w);
}

void rt_reap_or_destroy_heap(RtSched *w, LmHeap *h) {
    if (!h) return;
    if (w && !atomic_load_explicit(&w->engine->shutting_down, memory_order_relaxed)) {
        if (!lm_heap_destroy_step(h, 2048U)) {
            *lm_heap_reap_next_ptr(h) = w->reap_heaps;
            w->reap_heaps = h;
        }
    } else {
        lm_heap_destroy(h);
    }
}

static void rt_mesh_discard_envelope(RtSched *w, const RtEnvelope *env) {
    switch (env->op) {
    case ENV_SPAWN: {
        RtSlot *st = rt_slot_lookup_live(env->target_pid);
        InstarProc *p = st ? st->proc : NULL;
        if (p && !p->home_attached) {
            RtEngine *eng = w->engine;
            atomic_store_explicit(&st->live_gen, 0U, memory_order_release);
            st->proc = NULL;
            while (p->exit_hooks) {
                RtExitHook *h = p->exit_hooks;
                p->exit_hooks = h->next;
                RtExitHookFn fn = h->fn;
                void *ud = h->ud;
                free(h);
                if (fn) fn(ud, v_pid_make(env->target_pid), VUNIT);
            }
            while (p->links) {
                RtLinkNode *ln = p->links;
                p->links = ln->next;
                free(ln);
            }
            while (p->monitors_in) {
                RtMonInNode *mn = p->monitors_in;
                p->monitors_in = mn->next;
                free(mn);
            }
            while (p->call_watches) {
                RtCallWatchNode *cw = p->call_watches;
                p->call_watches = cw->next;
                free(cw);
            }
            rt_mailbox_cleanup(p);
            free(p->spawn_args);
            if (p->heap)
                lm_heap_destroy(p->heap);
            RtSched *cw = &eng->workers[p->creator_worker];
            if (p->stack_base)
                rt_stack_free_to_worker(cw, p->stack_base, p->stack_size, p->stack_is_mmap);
            rt_slot_recycle_local(cw, p->local_slot_id);
            free(p);
            atomic_fetch_sub_explicit(&eng->total_live_procs, 1, memory_order_relaxed);
        }
        break;
    }
    case ENV_ADD_HOOK: {
        RtExitHookFn fn = (RtExitHookFn)(uintptr_t)env->val1.ptr;
        void *ud = env->val2.ptr;
        if (fn)
            fn(ud, v_pid_make(env->target_pid), VUNIT);
        break;
    }
    case ENV_FREE_SLOT:
        if (env->transit_ptr)
            rt_stack_free_to_worker(w, env->transit_ptr, env->aux_u32, (env->flags & 1U) != 0);
        rt_slot_recycle_local(w, (uint32_t)env->aux_u64);
        break;
    case ENV_USER_MSG:
    case ENV_CALL_REQ:
    case ENV_EXIT_SIG:
    case ENV_MON_DOWN:
        if (!(env->flags & ENV_FLAG_INLINE_TAG) && env->transit_ptr)
            lm_heap_destroy((LmHeap *)env->transit_ptr);
        break;
    default:
        break;
    }
}

static void rt_mesh_handle_envelope(RtSched *w, const RtEnvelope *env) {
    switch (env->op) {
    case ENV_SPAWN: {
        InstarProc *p = rt_lookup_local(v_pid_make(env->target_pid));
        if (p)
            rt_attach_on_home(w, p);
        break;
    }
    case ENV_FREE_SLOT: {
        if (env->transit_ptr)
            rt_stack_free_to_worker(w, env->transit_ptr, env->aux_u32, (env->flags & 1U) != 0);
        rt_slot_recycle_local(w, (uint32_t)env->aux_u64);
        break;
    }
    case ENV_USER_MSG: {
        bool inl_tag = (env->flags & ENV_FLAG_INLINE_TAG) != 0;
        LmHeap *th = inl_tag ? NULL : (LmHeap *)env->transit_ptr;
        uint32_t tgen = rt_pid_gen24(env->target_pid);
        RtSlot *raw_st = rt_slot_lookup_any(env->target_pid);
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            if (th) {
                if (raw_st) {
                    int64_t b = lm_heap_live_bytes(th);
                    (void)rt_slot_add_inflight(raw_st, tgen, -b);
                }
                rt_reap_or_destroy_heap(w, th);
            }
            if (env->aux_u32 && raw_st)
                (void)rt_slot_sub_mbox(raw_st, tgen, 1ULL);
            break;
        }
        rt_attach_on_home(w, target);
        V msg_val = env->val1;
        if (inl_tag) {
            int ar = (int)((env->flags >> 4) & 3U);
            V fields[2] = { env->val1, env->val2 };
            size_t charged = 0;
            msg_val = lm_tag_in_persistent_heap(target->heap, (const char *)env->transit_ptr,
                                                ar, fields, &charged);
            rt_charge_arrived(target, (int64_t)charged);
        } else if (th) {
            size_t adopted = lm_heap_adopt_young(target->heap, th);
            if (raw_st)
                (void)rt_slot_add_inflight(raw_st, tgen, -(int64_t)adopted);
            rt_charge_arrived(target, (int64_t)adopted);
        }
        rt_deliver_user_msg_local(target, msg_val);
        break;
    }
    case ENV_CALL_REQ: {
        bool inl_tag = (env->flags & ENV_FLAG_INLINE_TAG) != 0;
        LmHeap *th = inl_tag ? NULL : (LmHeap *)env->transit_ptr;
        uintptr_t tok_packed = (uintptr_t)env->val2.ptr;
        uint64_t caller_pid = env->aux_u64;
        uint32_t tgen = rt_pid_gen24(env->target_pid);
        RtSlot *raw_st = rt_slot_lookup_any(env->target_pid);
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            if (th) {
                if (raw_st) {
                    int64_t b = lm_heap_live_bytes(th);
                    (void)rt_slot_add_inflight(raw_st, tgen, -b);
                }
                rt_reap_or_destroy_heap(w, th);
            }
            if (env->aux_u32 && raw_st)
                (void)rt_slot_sub_mbox(raw_st, tgen, 1ULL);
            (void)rt_call_slot_fail_noproc(tok_packed, caller_pid);
            break;
        }
        rt_attach_on_home(w, target);
        V msg_val = env->val1;
        if (inl_tag) {
            int ar = (int)((env->flags >> 4) & 3U);
            V fields[2] = { env->val1, env->val2 };
            size_t charged = 0;
            msg_val = lm_tag_in_persistent_heap(target->heap, (const char *)env->transit_ptr,
                                                ar, fields, &charged);
            rt_charge_arrived(target, (int64_t)charged);
        } else if (th) {
            size_t adopted = lm_heap_adopt_young(target->heap, th);
            if (raw_st)
                (void)rt_slot_add_inflight(raw_st, tgen, -(int64_t)adopted);
            rt_charge_arrived(target, (int64_t)adopted);
        }
        rt_call_watch_add_local(target, tok_packed, caller_pid);
        rt_deliver_user_msg_local(target, msg_val);
        break;
    }
    case ENV_CALL_WAKE: {
        InstarProc *caller = rt_lookup_local(v_pid_make(env->target_pid));
        if (caller && caller->state == PROC_CALL_WAITING)
            rt_wake(caller);
        break;
    }
    case ENV_CALL_WATCH: {
        uintptr_t tok_packed = (uintptr_t)env->val2.ptr;
        uint64_t caller_pid = env->aux_u64;
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            (void)rt_call_slot_fail_noproc(tok_packed, caller_pid);
            break;
        }
        rt_attach_on_home(w, target);
        rt_call_watch_add_local(target, tok_packed, caller_pid);
        break;
    }
    case ENV_CALL_DETACH: {
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (target)
            rt_call_watch_remove_local(target, (uintptr_t)env->aux_u64);
        break;
    }
    case ENV_EXIT_SIG: {
        LmHeap *th = (LmHeap *)env->transit_ptr;
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            if (th) rt_reap_or_destroy_heap(w, th);
            break;
        }
        rt_attach_on_home(w, target);
        if ((env->flags & ENV_FLAG_FROM_LINK) && !rt_link_fire(target, env->aux_u64)) {
            if (th) rt_reap_or_destroy_heap(w, th);
            break;
        }
        if (env->flags & ENV_FLAG_UNTRAPPABLE) {
            if (th) rt_reap_or_destroy_heap(w, th);
            target->pending_kill = true;
            rt_wake(target);
            break;
        }
        if (th) {
            size_t adopted = lm_heap_adopt_young(target->heap, th);
            rt_charge_arrived(target, (int64_t)adopted);
        }
        rt_deliver_exit_local(target, env->val1, false);
        break;
    }
    case ENV_LINK_REQ: {
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            LmHeap *th = lm_heap_new(LM_ALLOC_HEAP, 0);
            LmHeap *prev = lm_set_heap(th);
            V noproc = rt_exit_custom("noproc");
            lm_set_heap(prev);
            RtEnvelope back = {
                .op = ENV_EXIT_SIG,
                .flags = ENV_FLAG_FROM_LINK,
                .src_worker = w->worker_id,
                .target_pid = env->aux_u64,
                .aux_u64 = env->target_pid,
                .transit_ptr = th,
                .val1 = noproc,
            };
            rt_mesh_send(env->src_worker, &back);
            break;
        }
        rt_attach_on_home(w, target);
        rt_link_add_local(target, env->aux_u64);
        rt_proc_publish_snap(target);
        break;
    }
    case ENV_UNLINK_REQ: {
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (target) {
            rt_link_remove_local(target, env->aux_u64);
            rt_proc_publish_snap(target);
        }
        break;
    }
    case ENV_MON_REQ: {
        uint64_t watcher_pid = env->aux_u64;
        uint64_t mon_id = (uint64_t)env->val1.i;
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            LmHeap *th = lm_heap_new(LM_ALLOC_HEAP, 0);
            LmHeap *prev = lm_set_heap(th);
            V noproc = rt_exit_custom("noproc");
            lm_set_heap(prev);
            RtEnvelope back = {
                .op = ENV_MON_DOWN,
                .src_worker = w->worker_id,
                .target_pid = watcher_pid,
                .aux_u64 = mon_id,
                .transit_ptr = th,
                .val1 = noproc,
            };
            rt_mesh_send(env->src_worker, &back);
            break;
        }
        rt_attach_on_home(w, target);
        rt_mon_in_add_local(target, watcher_pid, mon_id);
        rt_proc_publish_snap(target);
        break;
    }
    case ENV_DEMON_REQ: {
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (target) {
            rt_mon_in_remove_local(target, env->aux_u64, (uint64_t)env->val1.i);
            rt_proc_publish_snap(target);
        }
        break;
    }
    case ENV_MON_DOWN: {
        rt_mon_deliver_down_local(w, env->target_pid, env->aux_u64,
                                  env->val1, (LmHeap *)env->transit_ptr);
        break;
    }
    case ENV_COPY_GRANT: {
        InstarProc *waiter = rt_lookup_local(v_pid_make(env->target_pid));
        if (waiter && waiter->state == PROC_COPY_WAITING)
            rt_wake(waiter);
        break;
    }
    case ENV_ADD_HOOK: {
        RtExitHookFn fn = (RtExitHookFn)(uintptr_t)env->val1.ptr;
        void *ud = env->val2.ptr;
        uint64_t hid = env->aux_u64;
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            if (fn) fn(ud, v_pid_make(env->target_pid), VUNIT);
            break;
        }
        rt_attach_on_home(w, target);
        RtExitHook *h = rt_add_exit_hook(target, fn, ud);
        if (h) h->hook_id = hid;
        break;
    }
    case ENV_REM_HOOK: {
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (target && env->aux_u64 != 0) {
            for (RtExitHook *h = target->exit_hooks; h; h = h->next) {
                if (h->hook_id == env->aux_u64) {
                    rt_remove_exit_hook(target, h);
                    break;
                }
            }
        }
        break;
    }
    case ENV_CHECK_LIMIT: {
        InstarProc *target = rt_lookup_local(v_pid_make(env->target_pid));
        if (target && target->max_heap_bytes > 0) {
            int64_t total = rt_proc_total_bytes(target);
            if (target->heap) lm_heap_charged(target->heap);
            if (total > target->max_heap_bytes &&
                (target->state == PROC_WAITING || target->state == PROC_SLEEPING ||
                 target->state == PROC_CALL_WAITING)) {
                rt_wake(target);
            }
        }
        break;
    }
    default:
        break;
    }
}

void rt_mesh_yield_for_inbox(RtSched *w) {
    // Leave the batch on the scheduler stack so an actor exit cannot interrupt it.
    if (atomic_load_explicit(&w->pending_from_mask, memory_order_acquire) != 0 ||
        atomic_load_explicit(&w->has_ext_inbox, memory_order_acquire))
        rt_yield_for_inbox();
}

static void rt_mesh_drain_inbox(RtSched *w) {
    uint64_t mask = atomic_load_explicit(&w->pending_from_mask, memory_order_relaxed);
    bool ext = atomic_load_explicit(&w->has_ext_inbox, memory_order_relaxed);
    if (__builtin_expect(mask == 0 && !ext, 1))
        return;
    RtEngine *eng = w->engine;
    // Mark worker active BEFORE clearing pending_from_mask / has_ext_inbox or advancing ring heads
    // so global quiescence / deadlock checks never observe an empty ring + idle gap!
    atomic_store_explicit(&w->is_idle, false, memory_order_seq_cst);
    atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_seq_cst);

    bool handled_any = false;
    if (mask != 0) {
        mask = atomic_exchange_explicit(&w->pending_from_mask, 0, memory_order_acq_rel);
        while (mask != 0) {
            int src = __builtin_ctzll(mask);
            mask &= (mask - 1ULL);
            RtSpscRing *r = atomic_load_explicit(&eng->rings[src][w->worker_id], memory_order_acquire);
            if (!r) continue;
            uint64_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
            uint64_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);
            while (head != tail) {
                RtEnvelope env = r->slots[head & RT_SPSC_RING_MASK];
                head++;
                atomic_store_explicit(&r->head, head, memory_order_release);
                rt_mesh_handle_envelope(w, &env);
                handled_any = true;
                if ((head & 63U) == 0U)
                    tail = atomic_load_explicit(&r->tail, memory_order_acquire);
            }
        }
    }

    if (ext || atomic_load_explicit(&w->has_ext_inbox, memory_order_acquire)) {
        RtOutboxNode *ext_list = NULL;
        pthread_mutex_lock(&w->wake_mu);
        ext_list = w->ext_inbox_head;
        w->ext_inbox_head = w->ext_inbox_tail = NULL;
        atomic_store_explicit(&w->has_ext_inbox, false, memory_order_release);
        pthread_mutex_unlock(&w->wake_mu);
        while (ext_list) {
            RtOutboxNode *nx = ext_list->next;
            rt_mesh_handle_envelope(w, &ext_list->env);
            free(ext_list);
            ext_list = nx;
            handled_any = true;
        }
    }

    if (handled_any)
        atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Lock-Free Ticket Copy-Permit Gate (Strict Global FIFO, Zero Mutexes)
// ---------------------------------------------------------------------------
void rt_copy_gate_init(RtCopyGate *g, int max_permits) {
    memset(g, 0, sizeof(*g));
    g->max_permits = max_permits > 0 ? max_permits : INSTAR_DEFAULT_MAX_INFLIGHT_COPIES;
}

void rt_copy_gate_destroy(RtCopyGate *g) {
    for (uint32_t c = 0; c < RT_GATE_CHUNKS; c++) {
        RtGateTicket *chunk = atomic_load_explicit(&g->chunks[c], memory_order_relaxed);
        free(chunk);
        atomic_store_explicit(&g->chunks[c], NULL, memory_order_relaxed);
    }
}

static RtGateTicket *rt_gate_slot(RtCopyGate *g, uint64_t ticket) {
    uint32_t idx = (uint32_t)(ticket & RT_GATE_RING_MASK);
    uint32_t c = idx / RT_GATE_CHUNK_SIZE;
    uint32_t off = idx % RT_GATE_CHUNK_SIZE;
    RtGateTicket *chunk = atomic_load_explicit(&g->chunks[c], memory_order_acquire);
    if (__builtin_expect(chunk == NULL, 0)) {
        RtGateTicket *nc = (RtGateTicket *)calloc(RT_GATE_CHUNK_SIZE, sizeof(RtGateTicket));
        if (!nc) rt_panic("out of memory allocating copy gate chunk");
        uint32_t base = c * RT_GATE_CHUNK_SIZE;
        for (uint32_t i = 0; i < RT_GATE_CHUNK_SIZE; i++)
            atomic_init(&nc[i].turn, (uint64_t)(base + i) * 2ULL);
        RtGateTicket *exp = NULL;
        if (!atomic_compare_exchange_strong_explicit(&g->chunks[c], &exp, nc,
                                                     memory_order_acq_rel, memory_order_acquire)) {
            free(nc);
            chunk = exp;
        } else {
            chunk = nc;
        }
    }
    return &chunk[off];
}

static void rt_gate_note_peak(RtCopyGate *g, int cur) {
    int pk = atomic_load_explicit(&g->peak_permits, memory_order_relaxed);
    while (cur > pk) {
        if (atomic_compare_exchange_weak_explicit(&g->peak_permits, &pk, cur,
                                                  memory_order_relaxed, memory_order_relaxed))
            break;
    }
}

static void rt_gate_dispatch(RtEngine *eng) {
    RtCopyGate *g = &eng->copy_gate;
    for (;;) {
        int cur = atomic_load_explicit(&g->active_permits, memory_order_seq_cst);
        if (cur >= g->max_permits)
            return;
        uint64_t d = atomic_load_explicit(&g->deq_pos, memory_order_seq_cst);
        uint64_t e = atomic_load_explicit(&g->enq_pos, memory_order_seq_cst);
        if (d >= e)
            return;
        if (!atomic_compare_exchange_weak_explicit(&g->active_permits, &cur, cur + 1,
                                                   memory_order_seq_cst, memory_order_seq_cst))
            continue;
        rt_gate_note_peak(g, cur + 1);

        // We hold 1 permit; hand it to the first live GATE_WAITING ticket or return permit.
        bool handed_off = false;
        while (!handed_off) {
            d = atomic_load_explicit(&g->deq_pos, memory_order_seq_cst);
            e = atomic_load_explicit(&g->enq_pos, memory_order_seq_cst);
            if (d >= e) {
                atomic_fetch_sub_explicit(&g->active_permits, 1, memory_order_seq_cst);
                if (atomic_load_explicit(&g->deq_pos, memory_order_seq_cst) <
                    atomic_load_explicit(&g->enq_pos, memory_order_seq_cst))
                    break; // Re-enter outer loop to avoid missed racer
                return;
            }
            if (!atomic_compare_exchange_weak_explicit(&g->deq_pos, &d, d + 1U,
                                                       memory_order_seq_cst, memory_order_seq_cst))
                continue;

            RtGateTicket *ts = rt_gate_slot(g, d);
            while (atomic_load_explicit(&ts->turn, memory_order_acquire) != d * 2ULL + 1ULL) {
                sched_yield();
            }
            uint64_t wpid = ts->waiter_pid;
            int exp = GATE_WAITING;
            if (atomic_compare_exchange_strong_explicit(&ts->status, &exp, GATE_GRANTED,
                                                        memory_order_acq_rel, memory_order_acquire)) {
                atomic_fetch_sub_explicit(&g->waiting_count, 1, memory_order_seq_cst);
                handed_off = true;
                int hw = rt_pid_home_worker(wpid);
                if (hw >= 0) {
                    if (rt_sched && hw == (int)rt_sched->worker_id) {
                        InstarProc *lp = rt_lookup_local(v_pid_make(wpid));
                        if (lp && lp->state == PROC_COPY_WAITING)
                            rt_wake(lp);
                    } else {
                        RtEnvelope wake_env = {
                            .op = ENV_COPY_GRANT,
                            .src_worker = rt_sched ? rt_sched->worker_id : 0,
                            .target_pid = wpid,
                        };
                        rt_mesh_send((uint16_t)hw, &wake_env);
                    }
                }
            } else {
                // Waiter already aborted first; dispatcher is the second party so recycle slot turn!
                atomic_store_explicit(&ts->turn, (d + RT_GATE_RING_CAP) * 2ULL, memory_order_release);
            }
        }
    }
}

bool rt_copy_slot_try_acquire(InstarProc *self) {
    RtEngine *eng = rt_engine;
    if (!eng || !self || self->holds_copy_slot)
        return true;
    RtCopyGate *g = &eng->copy_gate;
    if (atomic_load_explicit(&g->waiting_count, memory_order_seq_cst) > 0 ||
        atomic_load_explicit(&g->deq_pos, memory_order_seq_cst) <
        atomic_load_explicit(&g->enq_pos, memory_order_seq_cst))
        return false;

    int cur = atomic_load_explicit(&g->active_permits, memory_order_seq_cst);
    while (cur < g->max_permits) {
        if (atomic_compare_exchange_weak_explicit(&g->active_permits, &cur, cur + 1,
                                                  memory_order_seq_cst, memory_order_seq_cst)) {
            rt_gate_note_peak(g, cur + 1);
            self->holds_copy_slot = true;
            return true;
        }
    }
    return false;
}

static bool rt_copy_wait_aborted(InstarProc *self, uint64_t target_pid,
                                 RtCallSlot *call_slot, V reply_tok,
                                 bool *self_exiting_out) {
    RtSlot *self_st = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);
    if (self->pending_kill || self->pending_fatal_exit ||
        (self_st && atomic_load_explicit(&self_st->async_kill, memory_order_relaxed))) {
        if (self_st && atomic_load_explicit(&self_st->async_kill, memory_order_relaxed))
            self->pending_kill = true;
        *self_exiting_out = true;
        return true;
    }
    if (!rt_pid_is_alive_raw(target_pid))
        return true;
    if (call_slot) {
        if (reply_tok.kind == V_REPLY) {
            uint32_t tgen = 0;
            RtCallSlot *cur = rt_call_slot_lookup_packed((uintptr_t)reply_tok.ptr, &tgen);
            if (cur != call_slot)
                return true;
            uint64_t gs = atomic_load_explicit(&cur->gen_state, memory_order_acquire);
            if (gs != rt_call_pack_gs(tgen, CALL_OPEN) || rt_call_slot_expired_gen(cur, tgen))
                return true;
        } else {
            uint64_t gs = atomic_load_explicit(&call_slot->gen_state, memory_order_acquire);
            if ((gs & 0xFFU) != CALL_OPEN || rt_call_slot_expired_gen(call_slot, (uint32_t)(gs >> 8)))
                return true;
        }
    }
    return false;
}

static void rt_copy_target_exit_wake_cb(void *ud, V exiting_pid, V reason) {
    (void)exiting_pid;
    (void)reason;
    uint64_t waiter_pid = (uint64_t)(uintptr_t)ud;
    int hw = rt_pid_home_worker(waiter_pid);
    if (hw < 0) return;
    if (rt_sched && hw == (int)rt_sched->worker_id) {
        InstarProc *lp = rt_lookup_local(v_pid_make(waiter_pid));
        if (lp && lp->state == PROC_COPY_WAITING)
            rt_wake(lp);
    } else {
        RtEnvelope wake_env = {
            .op = ENV_COPY_GRANT,
            .src_worker = rt_sched ? rt_sched->worker_id : 0,
            .target_pid = waiter_pid,
        };
        rt_mesh_send((uint16_t)hw, &wake_env);
    }
}

void rt_copy_ticket_abort_on_exit(InstarProc *p) {
    RtEngine *eng = rt_engine;
    if (!eng || !p || !p->waiting_copy_ticket)
        return;
    RtCopyGate *g = &eng->copy_gate;
    uint64_t t = p->copy_ticket;
    p->waiting_copy_ticket = false;
    RtGateTicket *ts = rt_gate_slot(g, t);
    int exp = GATE_WAITING;
    if (atomic_compare_exchange_strong_explicit(&ts->status, &exp, GATE_ABORTED,
                                                memory_order_acq_rel, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&g->waiting_count, 1, memory_order_seq_cst);
        rt_gate_dispatch(eng);
    } else if (exp == GATE_GRANTED) {
        // Gate already handed us a permit before exit; waiter is second party so recycle slot turn!
        atomic_store_explicit(&ts->turn, (t + RT_GATE_RING_CAP) * 2ULL, memory_order_release);
        p->holds_copy_slot = true;
    }
}

bool rt_copy_slot_acquire(InstarProc *self, uint64_t target_pid,
                          RtCallSlot *call_slot, V reply_tok,
                          bool *self_exiting_out) {
    RtEngine *eng = rt_engine;
    *self_exiting_out = false;
    if (!eng || !self || self->holds_copy_slot)
        return true;
    if (rt_copy_wait_aborted(self, target_pid, call_slot, reply_tok, self_exiting_out))
        return false;
    if (rt_copy_slot_try_acquire(self))
        return true;

    RtCopyGate *g = &eng->copy_gate;
    for (;;) {
        uint64_t cand = atomic_load_explicit(&g->enq_pos, memory_order_acquire);
        bool window_ready = (cand - atomic_load_explicit(&g->deq_pos, memory_order_acquire)) <
                            (RT_GATE_RING_CAP - (uint64_t)eng->worker_count * 2ULL);
        if (window_ready) {
            for (uint16_t k = 0; k < eng->worker_count; k++) {
                RtGateTicket *ck = rt_gate_slot(g, cand + k);
                if (atomic_load_explicit(&ck->turn, memory_order_acquire) != (cand + k) * 2ULL) {
                    window_ready = false;
                    break;
                }
            }
        }
        if (window_ready)
            break;
        if (rt_copy_wait_aborted(self, target_pid, call_slot, reply_tok, self_exiting_out))
            return false;
        if (!rt_yield_cooperative_clean()) {
            *self_exiting_out = true;
            return false;
        }
        if (rt_copy_slot_try_acquire(self))
            return true;
    }
    atomic_fetch_add_explicit(&g->waiting_count, 1, memory_order_seq_cst);
    uint64_t ticket = atomic_fetch_add_explicit(&g->enq_pos, 1U, memory_order_seq_cst);
    RtGateTicket *ts = rt_gate_slot(g, ticket);
    while (atomic_load_explicit(&ts->turn, memory_order_acquire) != ticket * 2ULL) {
        sched_yield();
    }
    ts->waiter_pid = self->packed_pid;
    atomic_store_explicit(&ts->status, GATE_WAITING, memory_order_relaxed);
    atomic_store_explicit(&ts->turn, ticket * 2ULL + 1ULL, memory_order_release);

    self->waiting_copy_ticket = true;
    self->copy_ticket = ticket;

    // Register cross-worker target death wakeup if target lives on another worker box
    uint64_t target_hook_id = 0;
    int target_hw = rt_pid_home_worker(target_pid);
    if (target_hw >= 0 && rt_sched && target_hw != (int)rt_sched->worker_id) {
        target_hook_id = rt_add_exit_hook_pid(target_pid, rt_copy_target_exit_wake_cb,
                                              (void *)(uintptr_t)self->packed_pid);
    }

    // Close race if last holder released right before our ticket published
    rt_gate_dispatch(eng);

    while (atomic_load_explicit(&ts->status, memory_order_acquire) == GATE_WAITING) {
        if (rt_copy_wait_aborted(self, target_pid, call_slot, reply_tok, self_exiting_out)) {
            int exp = GATE_WAITING;
            if (atomic_compare_exchange_strong_explicit(&ts->status, &exp, GATE_ABORTED,
                                                        memory_order_acq_rel, memory_order_acquire)) {
                atomic_fetch_sub_explicit(&g->waiting_count, 1, memory_order_seq_cst);
                self->waiting_copy_ticket = false;
                rt_timer_cancel(&self->timer);
                if (target_hook_id)
                    rt_remove_exit_hook_pid(target_pid, target_hook_id);
                rt_gate_dispatch(eng);
                return false;
            }
            // Granted concurrently! Break out to claim, recycle slot turn, & release below.
            break;
        }
        if (call_slot) {
            bool has_dl = atomic_load_explicit(&call_slot->has_deadline, memory_order_relaxed);
            int64_t dl_ms = atomic_load_explicit(&call_slot->deadline_ms, memory_order_relaxed);
            atomic_thread_fence(memory_order_acquire);
            bool valid_dl = has_dl;
            if (valid_dl && reply_tok.kind == V_REPLY) {
                uint32_t tgen = (uint32_t)((uintptr_t)reply_tok.ptr >> 32);
                uint64_t gs = atomic_load_explicit(&call_slot->gen_state, memory_order_relaxed);
                valid_dl = (gs == rt_call_pack_gs(tgen, CALL_OPEN));
            }
            if (valid_dl)
                rt_timer_add(&self->timer, dl_ms);
        }
        self->state = PROC_COPY_WAITING;
        rt_proc_publish_snap(self);
        rt_switch_to_sched(self);
    }

    // Waiter observed GATE_GRANTED; waiter is the second party so recycle slot turn for next lap!
    atomic_store_explicit(&ts->turn, (ticket + RT_GATE_RING_CAP) * 2ULL, memory_order_release);

    rt_timer_cancel(&self->timer);
    if (target_hook_id)
        rt_remove_exit_hook_pid(target_pid, target_hook_id);
    self->waiting_copy_ticket = false;
    self->holds_copy_slot = true;

    if (rt_copy_wait_aborted(self, target_pid, call_slot, reply_tok, self_exiting_out)) {
        rt_copy_slot_release(self);
        return false;
    }
    return true;
}

void rt_copy_slot_release(InstarProc *holder) {
    RtEngine *eng = rt_engine;
    if (!eng || !holder || !holder->holds_copy_slot)
        return;
    holder->holds_copy_slot = false;
    RtCopyGate *g = &eng->copy_gate;
    atomic_fetch_sub_explicit(&g->active_permits, 1, memory_order_seq_cst);
    rt_gate_dispatch(eng);
}

void rt_copy_stats(int *inflight_out, int *peak_out, int *waiting_out) {
    RtEngine *eng = rt_engine;
    int inflight = 0, peak = 0, waiting = 0;
    if (eng) {
        inflight = atomic_load_explicit(&eng->copy_gate.active_permits, memory_order_acquire);
        peak = atomic_load_explicit(&eng->copy_gate.peak_permits, memory_order_acquire);
        waiting = atomic_load_explicit(&eng->copy_gate.waiting_count, memory_order_acquire);
        if (waiting < 0) waiting = 0;
    }
    if (inflight_out) *inflight_out = inflight;
    if (peak_out) *peak_out = peak;
    if (waiting_out) *waiting_out = waiting;
}

// ---------------------------------------------------------------------------
// Lock-Free Double-Epoch Global Deadlock Detector & Worker Scheduler Loop
// ---------------------------------------------------------------------------
static bool rt_engine_quiescent_min_timer(RtEngine *eng, int64_t *min_timer_out) {
    uint16_t wc = eng->worker_count;
    int64_t min_t = INT64_MAX;
    for (uint16_t i = 0; i < wc; i++) {
        RtSched *wi = &eng->workers[i];
        if (atomic_load_explicit(&wi->thread_state, memory_order_acquire) == WORKER_UNSTARTED)
            continue;
        if (!atomic_load_explicit(&wi->is_idle, memory_order_acquire))
            return false;
        if (atomic_load_explicit(&wi->pending_from_mask, memory_order_acquire) != 0 ||
            atomic_load_explicit(&wi->has_ext_inbox, memory_order_acquire))
            return false;
        int64_t wt = atomic_load_explicit(&wi->next_timer_ms, memory_order_acquire);
        if (wt < min_t) min_t = wt;
        for (uint16_t j = 0; j < wc; j++) {
            RtSpscRing *r = atomic_load_explicit(&eng->rings[i][j], memory_order_acquire);
            if (r) {
                uint64_t h = atomic_load_explicit(&r->head, memory_order_acquire);
                uint64_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
                if (h != t) return false;
            }
        }
    }
    if (min_timer_out) *min_timer_out = min_t;
    return true;
}

static bool rt_check_global_quiescent(RtEngine *eng, int64_t *min_timer_out) {
    if (atomic_load_explicit(&eng->shutting_down, memory_order_acquire))
        return false;
    if (atomic_load_explicit(&eng->total_live_procs, memory_order_acquire) <= 0)
        return false;
    uint64_t e1 = atomic_load_explicit(&eng->activity_epoch, memory_order_acquire);
    if (rt_dirty_has_pending() || rt_sys_has_pending())
        return false;
    int64_t t1 = INT64_MAX;
    if (!rt_engine_quiescent_min_timer(eng, &t1))
        return false;
    atomic_thread_fence(memory_order_seq_cst);
    if (rt_dirty_has_pending() || rt_sys_has_pending())
        return false;
    int64_t t2 = INT64_MAX;
    if (!rt_engine_quiescent_min_timer(eng, &t2))
        return false;
    uint64_t e2 = atomic_load_explicit(&eng->activity_epoch, memory_order_acquire);
    if (e1 != e2 || t1 != t2)
        return false;
    if (min_timer_out) *min_timer_out = t2;
    return true;
}

static bool rt_check_global_deadlock(RtEngine *eng) {
    int64_t min_t = INT64_MAX;
    return rt_check_global_quiescent(eng, &min_t) && min_t == INT64_MAX;
}

static InstarProc *rt_worker_dequeue(RtSched *s) {
    InstarProc *p = s->inbox_resume;
    if (p) {
        s->inbox_resume = NULL;
        instar_red = p->saved_red;
        return p;
    }
    p = s->rq_head;
    if (!p) return NULL;
    s->rq_head = p->rq_next;
    if (!s->rq_head) s->rq_tail = NULL;
    p->rq_next = NULL;
    p->in_runq = false;
    instar_red = s->cfg.reductions_per_slice;
    return p;
}

static bool rt_worker_has_dirty_ready(RtSched *w) {
    pthread_mutex_lock(&w->wake_mu);
    bool r = (w->dirty_ready_len > 0 || w->sys_ev_head != NULL || w->ext_inbox_head != NULL);
    pthread_mutex_unlock(&w->wake_mu);
    return r;
}

void rt_worker_loop(RtSched *w) {
    RtEngine *eng = w->engine;
    while (!atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) {
        if (w->worker_id == 0 && atomic_load_explicit(&eng->total_live_procs, memory_order_acquire) <= 0)
            break;

        if (w->reap_heaps) {
            LmHeap *rh = w->reap_heaps;
            size_t rbudget = w->rq_head ? 2048U : 16384U;
            LmHeap *rnext = *lm_heap_reap_next_ptr(rh);
            if (lm_heap_destroy_step(rh, rbudget))
                w->reap_heaps = rnext;
        }

        rt_mesh_flush_outboxes(w);
        rt_mesh_drain_inbox(w);
        // Clear before draining: a completion queued after the drain sets the
        // hint again and ends the spin below.
        atomic_store_explicit(&w->wake_hint, false, memory_order_release);
        rt_dirty_drain_ready();
        rt_sys_drain_events();
        rt_timers_fire_due();

        int64_t next_t = w->timer_len > 0 ? w->timers[0]->deadline_ms : INT64_MAX;
        atomic_store_explicit(&w->next_timer_ms, next_t, memory_order_release);

        InstarProc *next = rt_worker_dequeue(w);
        if (next) {
            if (next->state == PROC_DEAD) continue;
            atomic_store_explicit(&w->is_idle, false, memory_order_relaxed);
            atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_relaxed);

            RtSlot *nst = rt_slot_lookup_raw(next->creator_worker, next->local_slot_id);
            if (nst && atomic_load_explicit(&nst->async_kill, memory_order_relaxed))
                next->pending_kill = true;

            next->state = PROC_RUNNING;
            w->current = next;
            rt_proc_publish_snap(next);
            lm_top = next->saved_lm_top;
            atomic_fetch_add_explicit(&w->stat_switches, 1, memory_order_relaxed);

            rt_switch_to_proc(w, next);

            if (next->state == PROC_EXITING) {
                rt_finish_exit(next);
            }
            continue;
        }

        // Run queue empty: re-check all local & incoming queues before parking
        rt_mesh_flush_outboxes(w);
        rt_mesh_drain_inbox(w);
        rt_dirty_drain_ready();
        rt_sys_drain_events();
        next_t = w->timer_len > 0 ? w->timers[0]->deadline_ms : INT64_MAX;
        atomic_store_explicit(&w->next_timer_ms, next_t, memory_order_release);

        if (w->rq_head || w->reap_heaps ||
            (w->outbox_nonempty_mask & rt_engine_started_worker_mask(eng, false)) != 0)
            continue;
        if (atomic_load_explicit(&eng->shutting_down, memory_order_acquire))
            break;
        if (w->worker_id == 0 && atomic_load_explicit(&eng->total_live_procs, memory_order_acquire) <= 0)
            break;

        // Bounded user-space spin before kernel poll() on multi-worker meshes. It ends early on a
        // message from another worker, an external envelope, or a finished blocking job (wake_hint).
        // The full spin measures about 100 us on Apple silicon, so anything it does not watch for
        // is delayed by that much.
        if (!eng->use_vclock &&
            (atomic_load_explicit(&eng->worker_gate, memory_order_relaxed) & RT_WGATE_COUNT_MASK) > 1U) {
#if defined(__aarch64__)
            const int max_spin = 32768;
#else
            const int max_spin = 4096;
#endif
            bool woke_in_spin = false;
            for (int spin = 0; spin < max_spin; spin++) {
                if (atomic_load_explicit(&w->pending_from_mask, memory_order_acquire) != 0 ||
                    atomic_load_explicit(&w->has_ext_inbox, memory_order_acquire) ||
                    atomic_load_explicit(&w->wake_hint, memory_order_acquire) ||
                    atomic_load_explicit(&eng->shutting_down, memory_order_relaxed) ||
                    (w->worker_id == 0 &&
                     atomic_load_explicit(&eng->total_live_procs, memory_order_relaxed) <= 0)) {
                    woke_in_spin = true;
                    break;
                }
                if ((spin & 255) == 255 && w->timer_len > 0 && w->timers[0]->deadline_ms <= rt_now_ms()) {
                    woke_in_spin = true;
                    break;
                }
#if defined(__aarch64__)
                __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
                __asm__ volatile("pause" ::: "memory");
#endif
            }
            if (woke_in_spin)
                continue;
        }

        atomic_store_explicit(&w->is_idle, true, memory_order_seq_cst);
        atomic_store_explicit(&w->is_parked, true, memory_order_seq_cst);

        // Dekker re-check after publishing is_parked = true
        if (atomic_load_explicit(&w->pending_from_mask, memory_order_seq_cst) != 0 ||
            atomic_load_explicit(&w->has_ext_inbox, memory_order_seq_cst) ||
            w->rq_head != NULL ||
            (w->outbox_nonempty_mask & rt_engine_started_worker_mask(eng, false)) != 0 ||
            atomic_load_explicit(&eng->shutting_down, memory_order_seq_cst) ||
            rt_worker_has_dirty_ready(w)) {
            atomic_store_explicit(&w->is_parked, false, memory_order_release);
            atomic_store_explicit(&w->is_idle, false, memory_order_relaxed);
            continue;
        }

        if (eng->use_vclock) {
            if (eng->worker_count == 1) {
                if (rt_dirty_has_pending() || rt_sys_has_pending()) {
                    if (w->wake_pipe[0] >= 0) {
                        struct pollfd pfd = { .fd = w->wake_pipe[0], .events = POLLIN };
                        poll(&pfd, 1, 5);
                    }
                    atomic_store_explicit(&w->is_parked, false, memory_order_release);
                    rt_worker_drain_wake_pipe(w);
                    continue;
                }
                if (w->timer_len > 0) {
                    atomic_store_explicit(&w->is_parked, false, memory_order_release);
                    atomic_store_explicit(&w->is_idle, false, memory_order_relaxed);
                    atomic_store_explicit(&eng->vclock_ms, w->timers[0]->deadline_ms, memory_order_release);
                    rt_timers_fire_due();
                    continue;
                }
                atomic_store_explicit(&w->is_parked, false, memory_order_release);
                int64_t live = atomic_load_explicit(&eng->total_live_procs, memory_order_acquire);
                if (live > 0) {
                    fprintf(stderr, "instar: deadlock — all %lld actors parked with no active timers\n",
                            (long long)live);
                    atomic_store_explicit(&eng->root_exit_code, 1, memory_order_release);
                }
                break;
            }
            if (w->worker_id == 0) {
                int64_t min_t = INT64_MAX;
                if (rt_check_global_quiescent(eng, &min_t)) {
                    atomic_store_explicit(&w->is_parked, false, memory_order_release);
                    if (min_t == INT64_MAX) {
                        int64_t live = atomic_load_explicit(&eng->total_live_procs, memory_order_acquire);
                        fprintf(stderr, "instar: deadlock — all %lld actors parked with no active timers\n",
                                (long long)live);
                        atomic_store_explicit(&eng->root_exit_code, 1, memory_order_release);
                        (void)atomic_fetch_or_explicit(&eng->worker_gate, RT_WGATE_SHUTDOWN_BIT, memory_order_acq_rel);
                        atomic_store_explicit(&eng->shutting_down, true, memory_order_release);
                        for (uint16_t k = 1; k < eng->worker_count; k++)
                            rt_worker_wake(&eng->workers[k]);
                        break;
                    }
                    int64_t cur_v = atomic_load_explicit(&eng->vclock_ms, memory_order_acquire);
                    if (min_t > cur_v)
                        atomic_store_explicit(&eng->vclock_ms, min_t, memory_order_release);
                    atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_relaxed);
                    for (uint16_t k = 1; k < eng->worker_count; k++) {
                        if (atomic_load_explicit(&eng->workers[k].next_timer_ms, memory_order_acquire) <= min_t)
                            rt_worker_wake(&eng->workers[k]);
                    }
                    rt_timers_fire_due();
                    continue;
                }
            }
            if (w->wake_pipe[0] >= 0) {
                struct pollfd pfd = { .fd = w->wake_pipe[0], .events = POLLIN };
                poll(&pfd, 1, w->worker_id == 0 ? 2 : 20);
            }
            atomic_store_explicit(&w->is_parked, false, memory_order_release);
            rt_worker_drain_wake_pipe(w);
            continue;
        }

        int timeout_ms = 10;
        if (w->timer_len > 0) {
            int64_t diff = w->timers[0]->deadline_ms - rt_now_ms();
            if (diff <= 0) {
                atomic_store_explicit(&w->is_parked, false, memory_order_release);
                atomic_store_explicit(&w->is_idle, false, memory_order_relaxed);
                rt_timers_fire_due();
                continue;
            }
            timeout_ms = (diff > 250) ? 250 : (int)diff;
        } else if (w->worker_id == 0) {
            if (rt_check_global_deadlock(eng)) {
                atomic_store_explicit(&w->is_parked, false, memory_order_release);
                int64_t live = atomic_load_explicit(&eng->total_live_procs, memory_order_acquire);
                fprintf(stderr, "instar: deadlock — all %lld actors parked with no active timers\n",
                        (long long)live);
                atomic_store_explicit(&eng->root_exit_code, 1, memory_order_release);
                (void)atomic_fetch_or_explicit(&eng->worker_gate, RT_WGATE_SHUTDOWN_BIT, memory_order_acq_rel);
                atomic_store_explicit(&eng->shutting_down, true, memory_order_release);
                for (uint16_t k = 1; k < eng->worker_count; k++)
                    rt_worker_wake(&eng->workers[k]);
                break;
            }
            timeout_ms = 5;
        } else {
            timeout_ms = 50;
        }

        if (w->wake_pipe[0] >= 0) {
            struct pollfd pfd = { .fd = w->wake_pipe[0], .events = POLLIN };
            poll(&pfd, 1, timeout_ms);
        } else if (timeout_ms > 0) {
            usleep((useconds_t)timeout_ms * 1000);
        }
        atomic_store_explicit(&w->is_parked, false, memory_order_release);
        rt_worker_drain_wake_pipe(w);
    }
    atomic_store_explicit(&w->is_parked, false, memory_order_release);
}

// ---------------------------------------------------------------------------
// Coordinated Two-Barrier Multi-Worker Shutdown
// ---------------------------------------------------------------------------
void rt_worker_run_shutdown(RtSched *w) {
    RtEngine *eng = w->engine;
    // Freeze worker_gate immediately so started_workers is immutable across both barriers
    uint32_t frozen_gate = atomic_fetch_or_explicit(&eng->worker_gate, RT_WGATE_SHUTDOWN_BIT,
                                                    memory_order_acq_rel);
    int started = (int)(frozen_gate & RT_WGATE_COUNT_MASK);
    uint64_t active_mask = rt_engine_started_worker_mask(eng, true);

    // 1. Deliver trappable Shutdown to all surviving actors on this worker box
    rt_mesh_drain_inbox(w);
    for (InstarProc *p = w->alive_head; p; p = p->alive_next) {
        rt_deliver_exit_local(p, rt_exit_shutdown(), false);
    }

    // 2. Bounded cooperative cleanup pass
    int steps = 0;
    int max_steps = started > 1 ? 1024 : 4096;
    while (atomic_load_explicit(&w->live_count, memory_order_relaxed) > 0 && steps < max_steps) {
        rt_mesh_flush_outboxes(w);
        rt_mesh_drain_inbox(w);
        rt_dirty_drain_ready();
        InstarProc *next = rt_worker_dequeue(w);
        if (!next) break;
        if (next->state == PROC_DEAD) continue;
        next->state = PROC_RUNNING;
        w->current = next;
        lm_top = next->saved_lm_top;
        rt_switch_to_proc(w, next);
        if (next->state == PROC_EXITING)
            rt_finish_exit(next);
        steps++;
    }
    rt_mesh_flush_outboxes(w);

    // Barrier 1: wait for all started workers to finish cooperative actor execution
    if (started > 1) {
        while ((w->outbox_nonempty_mask & active_mask) != 0) {
            rt_mesh_flush_outboxes(w);
            rt_mesh_drain_inbox(w);
            sched_yield();
        }
        atomic_fetch_add_explicit(&eng->shutdown_phase1_done, 1, memory_order_acq_rel);
        while (atomic_load_explicit(&eng->shutdown_phase1_done, memory_order_acquire) < started) {
            rt_mesh_flush_outboxes(w);
            rt_mesh_drain_inbox(w);
            sched_yield();
        }
    }
    rt_mesh_drain_inbox(w);

    // 3. Force-terminate any remaining parked actors on this worker box
    while (w->alive_head) {
        InstarProc *p = w->alive_head;
        p->exit_reason = rt_exit_killed();
        p->state = PROC_EXITING;
        rt_finish_exit(p);
    }
    rt_mesh_flush_outboxes(w);

    // Barrier 2: wait for all workers to terminate all actors & flush slot returns
    if (started > 1) {
        while ((w->outbox_nonempty_mask & active_mask) != 0) {
            rt_mesh_flush_outboxes(w);
            rt_mesh_drain_inbox(w);
            sched_yield();
        }
        atomic_fetch_add_explicit(&eng->shutdown_phase2_done, 1, memory_order_acq_rel);
        while (atomic_load_explicit(&eng->shutdown_phase2_done, memory_order_acquire) < started) {
            rt_mesh_flush_outboxes(w);
            rt_mesh_drain_inbox(w);
            sched_yield();
        }
    }

    // Drain any final incoming envelopes (e.g. ENV_FREE_SLOT) and local reap heaps
    rt_mesh_drain_inbox(w);
    while (w->reap_heaps) {
        LmHeap *rh = w->reap_heaps;
        w->reap_heaps = *lm_heap_reap_next_ptr(rh);
        lm_heap_destroy(rh);
    }
}

void rt_worker_init(RtEngine *eng, uint16_t wid) {
    RtSched *w = &eng->workers[wid];
    memset(w, 0, sizeof(*w));
    w->engine = eng;
    w->worker_id = wid;
    w->rr_cursor = wid;
    w->cfg = eng->cfg;
    atomic_init(&w->thread_state, wid == 0 ? WORKER_RUNNING : WORKER_UNSTARTED);
    atomic_init(&w->is_parked, false);
    atomic_init(&w->wake_notified, false);
    atomic_init(&w->is_idle, false);
    atomic_init(&w->has_ext_inbox, false);
    atomic_init(&w->next_timer_ms, INT64_MAX);
    atomic_init(&w->pending_from_mask, 0);
    atomic_init(&w->live_count, 0);
    atomic_init(&w->slot_high_water, 0);
    atomic_init(&w->stat_yields, 0);
    atomic_init(&w->stat_reductions, 0);
    atomic_init(&w->stat_switches, 0);
    pthread_mutex_init(&w->wake_mu, NULL);
    if (pipe(w->wake_pipe) == 0) {
        fcntl(w->wake_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(w->wake_pipe[1], F_SETFL, O_NONBLOCK);
    } else {
        w->wake_pipe[0] = w->wake_pipe[1] = -1;
    }
}

void rt_worker_drain_leftover_envelopes(RtSched *w) {
    RtEngine *eng = w->engine;
    // Drain any unpopped SPSC rings targeting w
    for (uint16_t src = 0; src < eng->worker_count; src++) {
        RtSpscRing *r = atomic_load_explicit(&eng->rings[src][w->worker_id], memory_order_relaxed);
        if (r) {
            uint64_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
            uint64_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
            while (h != t) {
                rt_mesh_discard_envelope(w, &r->slots[h & RT_SPSC_RING_MASK]);
                h++;
            }
            atomic_store_explicit(&r->head, h, memory_order_relaxed);
        }
    }
    // Drain any external MPSC inbox nodes targeting w
    while (w->ext_inbox_head) {
        RtOutboxNode *nx = w->ext_inbox_head->next;
        rt_mesh_discard_envelope(w, &w->ext_inbox_head->env);
        free(w->ext_inbox_head);
        w->ext_inbox_head = nx;
    }
    w->ext_inbox_tail = NULL;
    atomic_store_explicit(&w->has_ext_inbox, false, memory_order_relaxed);

    // Drain any leftover staged outboxes on w (routing to destination worker &eng->workers[dst]!)
    for (uint16_t dst = 0; dst < eng->worker_count; dst++) {
        RtSched *dst_w = &eng->workers[dst];
        RtOutboxNode *cur = w->outbox_stage[dst].head;
        while (cur) {
            RtOutboxNode *nx = cur->next;
            rt_mesh_discard_envelope(dst_w, &cur->env);
            free(cur);
            cur = nx;
        }
        w->outbox_stage[dst].head = w->outbox_stage[dst].tail = NULL;
        w->outbox_stage[dst].len = 0;
    }
    w->outbox_nonempty_mask = 0;
}

void rt_worker_destroy_pools(RtSched *w) {
    RtEngine *eng = w->engine;
    for (uint16_t src = 0; src < eng->worker_count; src++) {
        RtSpscRing *r = atomic_load_explicit(&eng->rings[src][w->worker_id], memory_order_relaxed);
        if (r) {
            free(r);
            atomic_store_explicit(&eng->rings[src][w->worker_id], NULL, memory_order_relaxed);
        }
    }
    while (w->outbox_node_free) {
        RtOutboxNode *nx = w->outbox_node_free->next;
        free(w->outbox_node_free);
        w->outbox_node_free = nx;
    }
    while (w->reap_heaps) {
        LmHeap *rh = w->reap_heaps;
        w->reap_heaps = *lm_heap_reap_next_ptr(rh);
        lm_heap_destroy(rh);
    }
    rt_stack_cleanup(w);
    while (w->msg_free) {
        RtMsgNode *nx = w->msg_free->next;
        free(w->msg_free);
        w->msg_free = nx;
    }
    while (w->watch_free) {
        RtCallWatchNode *nx = w->watch_free->next;
        free(w->watch_free);
        w->watch_free = nx;
    }
    while (w->mon_in_free) {
        RtMonInNode *nx = w->mon_in_free->next;
        free(w->mon_in_free);
        w->mon_in_free = nx;
    }
    for (uint32_t l1 = 0; l1 < RT_SLOT_L1_CAP; l1++) {
        RtSlotL2 *t2 = atomic_load_explicit(&w->slot_l1[l1], memory_order_relaxed);
        if (!t2) continue;
        for (uint32_t l2 = 0; l2 < RT_SLOT_L2_CAP; l2++) {
            free(atomic_load_explicit(&t2->chunks[l2], memory_order_relaxed));
        }
        free(t2);
    }
    for (uint32_t l1 = 0; l1 < RT_POOL_L1_CAP; l1++) {
        RtCallL2 *t2 = atomic_load_explicit(&w->call_l1[l1], memory_order_relaxed);
        if (!t2) continue;
        for (uint32_t l2 = 0; l2 < RT_POOL_L2_CAP; l2++) {
            RtCallSlot *chunk = atomic_load_explicit(&t2->chunks[l2], memory_order_relaxed);
            if (chunk) {
                for (uint32_t k = 0; k < RT_POOL_CHUNK_SIZE; k++) {
                    if (chunk[k].outcome_heap)
                        lm_heap_destroy(chunk[k].outcome_heap);
                }
                free(chunk);
            }
        }
        free(t2);
    }
    for (uint32_t l1 = 0; l1 < RT_POOL_L1_CAP; l1++) {
        RtMonL2 *t2 = atomic_load_explicit(&w->mon_l1[l1], memory_order_relaxed);
        if (!t2) continue;
        for (uint32_t l2 = 0; l2 < RT_POOL_L2_CAP; l2++) {
            free(atomic_load_explicit(&t2->chunks[l2], memory_order_relaxed));
        }
        free(t2);
    }
    free(w->timers);
    free(w->dirty_ready);
    if (w->wake_pipe[0] >= 0) close(w->wake_pipe[0]);
    if (w->wake_pipe[1] >= 0) close(w->wake_pipe[1]);
    pthread_mutex_destroy(&w->wake_mu);
}
