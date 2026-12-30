#include "rt_internal.h"
#include <stdlib.h>

// ---------------------------------------------------------------------------
// Worker-Local Message Queue Pool & Helpers
// ---------------------------------------------------------------------------
RtMsgNode *rt_msg_alloc(V msg, uint64_t seq, uint64_t mon_id) {
    RtSched *s = rt_sched;
    RtMsgNode *n;
    if (s && s->msg_free) {
        n = s->msg_free;
        s->msg_free = n->next;
    } else {
        n = (RtMsgNode *)malloc(sizeof(RtMsgNode));
    }
    n->msg = msg;
    n->seq = seq;
    n->skipped_in_gen = 0;
    n->mon_id = mon_id;
    n->prev = n->next = NULL;
    return n;
}

void rt_msg_free(RtMsgNode *n) {
    if (!n) return;
    n->msg = VUNIT;
    n->prev = NULL;
    if (rt_sched) {
        n->next = rt_sched->msg_free;
        rt_sched->msg_free = n;
    } else {
        free(n);
    }
}

// A variant without fields takes no memory of its own. Its place in the queue counts instead, so
// that a flood of them still reaches the owner's max_heap_bytes.
static void rt_q_charge(InstarProc *owner, V msg, int64_t nodes) {
    if (lm_is_managed(msg)) return;
    int64_t bytes = nodes * (int64_t)sizeof(RtMsgNode);
    owner->heap_bytes += bytes;
    if (owner->heap_bytes < 0) owner->heap_bytes = 0;
    lm_heap_count_outside(owner->heap, bytes);
    if (owner->max_heap_bytes > 0) lm_heap_charged(owner->heap);
}

static void rt_q_push(InstarProc *owner, RtMsgQueue *q, RtMsgNode *n) {
    rt_q_charge(owner, n->msg, 1);
    n->prev = q->tail;
    n->next = NULL;
    if (q->tail) q->tail->next = n;
    else q->head = n;
    q->tail = n;
    q->len++;
}

static void rt_q_unlink(InstarProc *owner, RtMsgQueue *q, RtMsgNode *n) {
    rt_q_charge(owner, n->msg, -1);
    if (n->prev) n->prev->next = n->next;
    else q->head = n->next;
    if (n->next) n->next->prev = n->prev;
    else q->tail = n->prev;
    n->prev = n->next = NULL;
    q->len--;
}

static void rt_q_clear(RtMsgQueue *q) {
    RtMsgNode *cur = q->head;
    while (cur) {
        RtMsgNode *nx = cur->next;
        rt_msg_free(cur);
        cur = nx;
    }
    q->head = q->tail = NULL;
    q->len = 0;
}

// ---------------------------------------------------------------------------
// Signal Queueing & Watcher-Context Materialization (Worker-Local)
// ---------------------------------------------------------------------------
void rt_queue_signal_local(InstarProc *watcher, V tagger_in_w, V reason_in_w, uint64_t mon_id) {
    if (!watcher || watcher->state == PROC_DEAD || watcher->state == PROC_EXITING) return;
    RtSignalNode *sn = (RtSignalNode *)malloc(sizeof(RtSignalNode));
    sn->tagger = tagger_in_w;
    sn->reason = reason_in_w;
    sn->seq = ++watcher->enqueue_seq;
    sn->mon_id = mon_id;
    sn->next = NULL;
    if (watcher->sig_tail) watcher->sig_tail->next = sn;
    else watcher->sig_head = sn;
    watcher->sig_tail = sn;
    rt_wake(watcher);
}

void rt_queue_signal(InstarProc *watcher, V tagger, V reason, uint64_t mon_id) {
    if (!watcher || watcher->state == PROC_DEAD || watcher->state == PROC_EXITING) return;
    int64_t before = lm_heap_live_bytes(watcher->heap);
    V w_tagger = lm_copy_to_heap(watcher->heap, tagger);
    V w_reason = lm_copy_to_heap(watcher->heap, reason);
    if (!rt_sched || watcher != rt_sched->current)
        rt_charge_arrived(watcher, lm_heap_live_bytes(watcher->heap) - before);
    rt_queue_signal_local(watcher, w_tagger, w_reason, mon_id);
}

#define SIGNAL_IS_EVENT UINT64_MAX // in place of a monitor's id

static void rt_deliver_user_msg_at(InstarProc *target, V isolated_msg, uint64_t seq);

static void rt_drain_signals_through(InstarProc *p, uint64_t last_seq) {
    if (!p) return;
    rt_check_pending_exit();
    while (p->sig_head && p->sig_head->seq <= last_seq) {
        RtSignalNode *sn = p->sig_head;
        p->sig_head = sn->next;
        if (!p->sig_head) p->sig_tail = NULL;

        V roots[2] = { sn->tagger, sn->reason };
        uint64_t seq = sn->seq;
        uint64_t mon_id = sn->mon_id;
        free(sn);
        // It is off the queue, so it can no longer be dropped to make room. Its tagger may send to
        // this very mailbox.
        if (mon_id == SIGNAL_IS_EVENT) p->pending_events--;

        RT_GC_PUSH(frame, roots, 2);
        int mark = lm_enter_heap();
        V mapped = roots[0].kind == V_FN ? invoke(roots[0], 1, &roots[1]) : roots[1];
        lm_leave_heap(mark);
        RT_GC_POP(frame);

        if (mon_id == SIGNAL_IS_EVENT) {
            rt_deliver_user_msg_at(p, mapped, seq);
            rt_check_pending_exit();
            continue;
        }
        RtMsgNode *node = rt_msg_alloc(mapped, seq, mon_id);
        rt_q_push(p, &p->ctrl_q, node);
        rt_proc_publish_snap(p);
        rt_check_pending_exit();
    }
}

void rt_drain_signals(InstarProc *p) {
    rt_drain_signals_through(p, UINT64_MAX);
}

void rt_deliver_exit_local(InstarProc *target, V reason, bool untrappable_kill) {
    if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) return;
    if (untrappable_kill) {
        target->pending_kill = true;
        rt_wake(target);
        return;
    }
    if (target->trapping_exit) {
        rt_queue_signal(target, target->trap_tagger, reason, 0);
        return;
    }
    // Without trapping, a linked/explicit Normal exit from another process is ignored.
    if (is_tag(reason, "Normal")) return;
    if (!target->pending_fatal_exit) {
        target->pending_fatal_exit = true;
        int64_t before = lm_heap_live_bytes(target->heap);
        target->pending_fatal_reason = lm_copy_to_heap(target->heap, reason);
        if (!rt_sched || target != rt_sched->current)
            rt_charge_arrived(target, lm_heap_live_bytes(target->heap) - before);
    }
    rt_wake(target);
}

void rt_deliver_exit_pid(uint64_t target_pid, V reason, bool untrappable_kill,
                         bool from_link, uint64_t sender_pid) {
    int hw = rt_pid_home_worker(target_pid);
    if (hw < 0) return;

    if (rt_sched && hw == (int)rt_sched->worker_id) {
        InstarProc *target = rt_lookup_local(v_pid_make(target_pid));
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING)
            return;
        if (from_link && !rt_link_fire(target, sender_pid))
            return;
        rt_deliver_exit_local(target, reason, untrappable_kill);
        return;
    }

    uint8_t flags = 0;
    if (untrappable_kill) flags |= ENV_FLAG_UNTRAPPABLE;
    if (from_link) flags |= ENV_FLAG_FROM_LINK;

    LmHeap *th = NULL;
    V isolated_reason = VUNIT;
    if (!untrappable_kill) {
        if (lm_is_managed(reason)) {
            th = lm_heap_new(LM_ALLOC_HEAP, 0);
            isolated_reason = lm_copy_to_heap(th, reason);
        } else {
            isolated_reason = reason;
        }
    }
    RtEnvelope env = {
        .op = ENV_EXIT_SIG,
        .flags = flags,
        .src_worker = rt_sched ? rt_sched->worker_id : 0,
        .target_pid = target_pid,
        .aux_u64 = sender_pid,
        .transit_ptr = th,
        .val1 = isolated_reason,
    };
    rt_mesh_send((uint16_t)hw, &env);
}

// ---------------------------------------------------------------------------
// Lock-Free Generational Mailbox Reservation & Sliced Cross-Actor Message Copy
// ---------------------------------------------------------------------------
static bool rt_try_reserve_mbox(RtSlot *st, uint64_t target_pid, bool *killed_target) {
    uint32_t g24 = rt_pid_gen24(target_pid);
    if (atomic_load_explicit(&st->live_gen, memory_order_acquire) != g24)
        return false;
    int64_t lim = atomic_load_explicit(&st->mbox_limit, memory_order_relaxed);
    uint8_t ov = atomic_load_explicit(&st->overflow, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    uint64_t cur = atomic_load_explicit(&st->gen_mbox, memory_order_acquire);
    for (;;) {
        if ((uint32_t)(cur >> 40) != g24 ||
            atomic_load_explicit(&st->live_gen, memory_order_acquire) != g24)
            return false;
        uint64_t cnt = cur & RT_SLOT_CNT_MASK;
        if (lim > 0 && ov != RT_OVERFLOW_UNBOUNDED && ov != RT_OVERFLOW_DROP_OLDEST &&
            (int64_t)cnt >= lim) {
            if (ov == RT_OVERFLOW_KILL_ACTOR) {
                rt_deliver_exit_pid(target_pid, rt_exit_mailbox_overflow(), false, false, 0);
                if (killed_target) *killed_target = true;
            }
            return false;
        }
        if (atomic_compare_exchange_weak_explicit(&st->gen_mbox, &cur,
                                                  rt_slot_pack_gc(g24, cnt + 1ULL),
                                                  memory_order_acq_rel, memory_order_acquire))
            return true;
    }
}

static void rt_drop_oldest_event(InstarProc *p) {
    RtSignalNode *prev = NULL, *sn = p->sig_head;
    while (sn && sn->mon_id != SIGNAL_IS_EVENT) {
        prev = sn;
        sn = sn->next;
    }
    if (!sn) return;
    if (prev) prev->next = sn->next;
    else p->sig_head = sn->next;
    if (p->sig_tail == sn) p->sig_tail = prev;
    free(sn);
    p->pending_events--;
}

// Make room for one more in a full mailbox that drops its oldest message.
static void rt_drop_oldest_if_full(InstarProc *target) {
    if (target->mailbox_limit <= 0 || target->overflow != RT_OVERFLOW_DROP_OLDEST ||
        target->user_q.len + target->pending_events < target->mailbox_limit) return;
    RtMsgNode *old = target->user_q.head;
    if (old) {
        rt_q_unlink(target, &target->user_q, old);
        rt_msg_free(old);
    } else {
        rt_drop_oldest_event(target);
    }
    RtSlot *st = rt_slot_lookup_raw(target->creator_worker, target->local_slot_id);
    if (st)
        rt_slot_sub_mbox(st, target->gen, 1ULL);
}

void rt_queue_event(InstarProc *owner, V tagger_in_owner, V event) {
    if (owner->state == PROC_DEAD || owner->state == PROC_EXITING) return;
    RtSlot *st = rt_slot_lookup_raw(owner->creator_worker, owner->local_slot_id);
    if (!st || !rt_try_reserve_mbox(st, owner->packed_pid, NULL)) return;
    rt_drop_oldest_if_full(owner);
    owner->pending_events++;
    rt_queue_signal_local(owner, tagger_in_owner, lm_copy_to_heap(owner->heap, event), SIGNAL_IS_EVENT);
}

static void rt_deliver_user_msg_at(InstarProc *target, V isolated_msg, uint64_t seq) {
    rt_drop_oldest_if_full(target);
    RtMsgNode *node = rt_msg_alloc(isolated_msg, seq, 0);
    rt_q_push(target, &target->user_q, node);
    rt_proc_publish_snap(target);
    rt_wake(target);
}

void rt_deliver_user_msg_local(InstarProc *target, V isolated_msg) {
    if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) return;
    rt_deliver_user_msg_at(target, isolated_msg, ++target->enqueue_seq);
}

typedef struct {
    InstarProc *self;
    RtSlot *self_st;
    uint64_t target_pid;
    RtSlot *target_st;
    bool same_worker;
    RtIncomingCopy *ic; // non-NULL iff same_worker
    RtCallSlot *call_slot;
    size_t transit_charged;
    int32_t copy_reds;
    bool ever_switched;
    bool self_exiting;
    bool self_oom;
    bool aborted;
} RtSendCopyCtx;

static bool rt_send_self_killed(RtSendCopyCtx *yc) {
    if (yc->self->pending_kill || yc->self->pending_fatal_exit)
        return true;
    if (yc->self_st && atomic_load_explicit(&yc->self_st->async_kill, memory_order_relaxed)) {
        yc->self->pending_kill = true;
        return true;
    }
    return false;
}

static bool rt_send_call_cancelled(const RtSendCopyCtx *yc) {
    if (!yc->call_slot) return false;
    uint64_t gs = atomic_load_explicit(&yc->call_slot->gen_state, memory_order_acquire);
    return ((gs & 0xFFU) != CALL_OPEN) || rt_call_slot_expired(yc->call_slot);
}

static bool rt_send_target_alive(const RtSendCopyCtx *yc) {
    if (yc->same_worker)
        return yc->ic && yc->ic->target != NULL;
    return rt_pid_is_alive_raw(yc->target_pid);
}

static LmCopyStatus rt_send_copy_yield_cb(void *ud, V partial_root, size_t slice_bytes,
                                          int32_t reductions, bool ctx_spilled, bool ctx_heavy,
                                          bool more_work) {
    RtSendCopyCtx *yc = (RtSendCopyCtx *)ud;
    if (!rt_send_target_alive(yc)) {
        yc->aborted = true;
        return LM_COPY_ABORT;
    }
    if (rt_send_self_killed(yc)) {
        yc->self_exiting = true;
        return LM_COPY_ABORT;
    }
    if (slice_bytes > 0) {
        if (yc->same_worker) {
            InstarProc *target = yc->ic->target;
            if (target == yc->self) {
                rt_charge_arrived(yc->self, (int64_t)slice_bytes);
                if (yc->self->max_heap_bytes > 0 && rt_proc_total_bytes(yc->self) > yc->self->max_heap_bytes) {
                    yc->self_oom = true;
                    return LM_COPY_ABORT;
                }
            } else {
                rt_charge_arrived(target, (int64_t)slice_bytes);
            }
        } else {
            yc->transit_charged += slice_bytes;
            if (yc->target_st) {
                rt_slot_add_inflight(yc->target_st, rt_pid_gen24(yc->target_pid), (int64_t)slice_bytes);
            }
        }
    }
    if (yc->ic)
        yc->ic->root = partial_root;
    yc->copy_reds += reductions;
    instar_red -= reductions;
    if (!more_work) {
        if (rt_send_call_cancelled(yc)) {
            yc->aborted = true;
            return LM_COPY_ABORT;
        }
        return LM_COPY_OK;
    }

    if (yc->ever_switched && ctx_spilled && !yc->self->holds_copy_slot) {
        if (rt_send_call_cancelled(yc)) {
            yc->aborted = true;
            return LM_COPY_ABORT;
        }
        if (!rt_copy_slot_try_acquire(yc->self)) {
            bool wait_exiting = false;
            if (!rt_copy_slot_acquire(yc->self, yc->target_pid, yc->call_slot, VUNIT, &wait_exiting)) {
                yc->self_exiting = wait_exiting;
                yc->aborted = !wait_exiting;
                return LM_COPY_ABORT;
            }
            if (!rt_send_target_alive(yc) || rt_send_call_cancelled(yc)) {
                yc->aborted = true;
                return LM_COPY_ABORT;
            }
            yc->ever_switched = true;
            return LM_COPY_SWITCHED;
        }
    }

    // Bound unslotted first-slice CopyCtx growth across W concurrent worker boxes
    if (!yc->ever_switched && ctx_heavy && !yc->self->holds_copy_slot) {
        if (rt_send_call_cancelled(yc)) {
            yc->aborted = true;
            return LM_COPY_ABORT;
        }
        if (!rt_copy_slot_try_acquire(yc->self))
            return LM_COPY_NEED_SLOT;
    }

    if (instar_red > 0)
        return LM_COPY_OK;
    if (!yc->ever_switched && !yc->self->holds_copy_slot) {
        int32_t full_slice = rt_sched ? rt_sched->cfg.reductions_per_slice : INSTAR_DEFAULT_REDUCTIONS;
        if (yc->copy_reds < full_slice)
            return LM_COPY_OK;
    }

    if (rt_send_self_killed(yc)) {
        yc->self_exiting = true;
        return LM_COPY_ABORT;
    }
    if (rt_send_call_cancelled(yc)) {
        yc->aborted = true;
        return LM_COPY_ABORT;
    }
    if (ctx_spilled && !yc->self->holds_copy_slot) {
        if (!rt_copy_slot_try_acquire(yc->self))
            return LM_COPY_NEED_SLOT;
    }

    if (!rt_yield_cooperative_clean()) {
        yc->self_exiting = true;
        return LM_COPY_ABORT;
    }
    if (!rt_send_target_alive(yc) || rt_send_call_cancelled(yc)) {
        yc->aborted = true;
        return LM_COPY_ABORT;
    }
    yc->ever_switched = true;
    return LM_COPY_SWITCHED;
}

static bool rt_try_pack_inline_tag(V msg, bool is_call, V call_tok,
                                   uint8_t *flags_out, const char **label_out,
                                   V *val1_out, V *val2_out) {
    if (msg.kind != V_TAG)
        return false;
    int ar = size(msg);
    if (ar < 0 || ar > 2)
        return false;
    const char *lbl = name(msg);
    if (!lbl)
        return false;
    if (!is_call) {
        V f0 = (ar >= 1) ? at(msg, 0) : VUNIT;
        V f1 = (ar >= 2) ? at(msg, 1) : VUNIT;
        if ((ar >= 1 && lm_is_managed(f0)) || (ar >= 2 && lm_is_managed(f1)))
            return false;
        *flags_out = (uint8_t)(ENV_FLAG_INLINE_TAG | ((uint8_t)ar << 4));
        *label_out = lbl;
        *val1_out = f0;
        *val2_out = f1;
        return true;
    }
    if (ar == 0) {
        *flags_out = (uint8_t)(ENV_FLAG_INLINE_TAG | (0U << 4));
        *label_out = lbl;
        *val1_out = VUNIT;
        *val2_out = call_tok;
        return true;
    }
    if (ar == 1) {
        V f0 = at(msg, 0);
        if (lm_is_managed(f0))
            return false;
        *flags_out = (uint8_t)(ENV_FLAG_INLINE_TAG | (1U << 4));
        *label_out = lbl;
        *val1_out = f0;
        *val2_out = call_tok;
        return true;
    }
    // ar == 2 on ENV_CALL_REQ: val2 carries call_tok, so field 1 must equal call_tok
    V f0 = at(msg, 0);
    V f1 = at(msg, 1);
    if (lm_is_managed(f0) || f1.kind != V_REPLY || f1.ptr != call_tok.ptr)
        return false;
    *flags_out = (uint8_t)(ENV_FLAG_INLINE_TAG | (2U << 4));
    *label_out = lbl;
    *val1_out = f0;
    *val2_out = call_tok;
    return true;
}

bool rt_send_to_pid_internal(uint64_t target_pid, V msg, RtCallSlot *call_slot, V call_tok,
                             bool *killed_target, bool *aborted_target_or_timeout) {
    if (killed_target) *killed_target = false;
    if (aborted_target_or_timeout) *aborted_target_or_timeout = false;

    uint32_t target_gen = rt_pid_gen24(target_pid);
    RtSlot *target_st = rt_slot_lookup_live(target_pid);
    if (!target_st) {
        if (aborted_target_or_timeout) *aborted_target_or_timeout = true;
        return false;
    }

    uint16_t dst_w = atomic_load_explicit(&target_st->home_worker, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&target_st->live_gen, memory_order_relaxed) != target_gen) {
        if (aborted_target_or_timeout) *aborted_target_or_timeout = true;
        return false;
    }
    bool same_worker = (rt_sched != NULL && dst_w == rt_sched->worker_id);

    // Cooperative outbox backpressure on sustained cross-worker floods
    if (!same_worker && rt_in_actor() && rt_mesh_outbox_pressured(rt_sched, dst_w)) {
        if (!rt_yield_cooperative_clean()) {
            if (call_slot && rt_sched->current->active_call == call_slot) {
                rt_sched->current->active_call = call_slot->prev_active;
                call_slot->prev_active = NULL;
                rt_call_slot_release(call_slot);
            }
            rt_check_pending_exit();
        }
        target_st = rt_slot_lookup_live(target_pid);
        if (!target_st) {
            if (aborted_target_or_timeout) *aborted_target_or_timeout = true;
            return false;
        }
    }

    if (!rt_try_reserve_mbox(target_st, target_pid, killed_target)) {
        if (!rt_pid_is_alive_raw(target_pid) && aborted_target_or_timeout)
            *aborted_target_or_timeout = true;
        return false;
    }

    uint64_t caller_pid_val = call_slot ? atomic_load_explicit(&call_slot->caller_pid, memory_order_relaxed) : 0;

    // Non-actor caller (e.g. external event hook)
    if (!rt_in_actor()) {
        if (same_worker) {
            InstarProc *target = rt_lookup_local(v_pid_make(target_pid));
            if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
                rt_slot_sub_mbox(target_st, target_gen, 1ULL);
                if (aborted_target_or_timeout) *aborted_target_or_timeout = true;
                return false;
            }
            V isolated_msg = VUNIT;
            size_t rem_bytes = 0;
            (void)lm_copy_to_heap_sliced(target->heap, msg, &isolated_msg, NULL, &rem_bytes, NULL, NULL);
            rt_charge_arrived(target, (int64_t)rem_bytes);
            if (call_slot)
                rt_call_watch_add_local(target, (uintptr_t)call_tok.ptr, caller_pid_val);
            rt_deliver_user_msg_local(target, isolated_msg);
            return true;
        }
        LmHeap *th = NULL;
        V isolated_msg = msg;
        if (lm_is_managed(msg)) {
            th = lm_heap_new(LM_ALLOC_HEAP, 0);
            size_t rem_bytes = 0;
            (void)lm_copy_to_heap_sliced(th, msg, &isolated_msg, NULL, &rem_bytes, NULL, NULL);
            rt_slot_add_inflight(target_st, target_gen, (int64_t)rem_bytes);
        }
        RtEnvelope env = {
            .op = call_slot ? ENV_CALL_REQ : ENV_USER_MSG,
            .src_worker = rt_sched ? rt_sched->worker_id : 0,
            .aux_u32 = 1U,
            .target_pid = target_pid,
            .aux_u64 = caller_pid_val,
            .transit_ptr = th,
            .val1 = isolated_msg,
            .val2 = call_tok,
        };
        rt_mesh_send(dst_w, &env);
        return true;
    }

    InstarProc *self = rt_sched->current;
    RtSlot *self_st = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);

    // Zero-heap inline flat-tag & scalar fast path for cross-worker sends/calls
    if (!same_worker && instar_red > 0) {
        if (!lm_is_managed(msg)) {
            RtEnvelope env = {
                .op = call_slot ? ENV_CALL_REQ : ENV_USER_MSG,
                .src_worker = rt_sched->worker_id,
                .aux_u32 = 1U,
                .target_pid = target_pid,
                .aux_u64 = caller_pid_val,
                .transit_ptr = NULL,
                .val1 = msg,
                .val2 = call_tok,
            };
            rt_mesh_send(dst_w, &env);
            return true;
        }
        uint8_t inl_flags = 0;
        const char *inl_label = NULL;
        V inl_v1 = VUNIT, inl_v2 = VUNIT;
        if (rt_try_pack_inline_tag(msg, call_slot != NULL, call_tok,
                                   &inl_flags, &inl_label, &inl_v1, &inl_v2)) {
            RtEnvelope env = {
                .op = call_slot ? ENV_CALL_REQ : ENV_USER_MSG,
                .flags = inl_flags,
                .src_worker = rt_sched->worker_id,
                .aux_u32 = 1U,
                .target_pid = target_pid,
                .aux_u64 = caller_pid_val,
                .transit_ptr = (void *)(uintptr_t)inl_label,
                .val1 = inl_v1,
                .val2 = inl_v2,
            };
            rt_mesh_send(dst_w, &env);
            return true;
        }
    }

    V msg_root = msg;
    RT_GC_PUSH(frame, &msg_root, 1);

    RtIncomingCopy ic = {0};
    InstarProc *local_target = NULL;
    if (same_worker) {
        local_target = rt_lookup_local(v_pid_make(target_pid));
        if (!local_target || local_target->state == PROC_DEAD || local_target->state == PROC_EXITING) {
            RT_GC_POP(frame);
            rt_slot_sub_mbox(target_st, target_gen, 1ULL);
            if (aborted_target_or_timeout) *aborted_target_or_timeout = true;
            return false;
        }
        rt_link_incoming_copy(local_target, self, &ic);
        if (call_slot)
            rt_call_watch_add_local(local_target, (uintptr_t)call_tok.ptr, caller_pid_val);
    } else if (call_slot && lm_is_managed(msg_root)) {
        RtEnvelope wenv = {
            .op = ENV_CALL_WATCH,
            .src_worker = rt_sched->worker_id,
            .target_pid = target_pid,
            .aux_u64 = caller_pid_val,
            .val2 = call_tok,
        };
        rt_mesh_send(dst_w, &wenv);
    }

    RtSendCopyCtx yc = {0};
    V isolated_msg = VUNIT;
    LmHeap *transit_heap = NULL;
    size_t rem_bytes = 0;
    LmCopyStatus st = LM_COPY_OK;

    if (instar_red <= 0) {
        if (!rt_yield_cooperative_clean()) {
            yc.self_exiting = true;
            st = LM_COPY_ABORT;
        } else if ((same_worker && !ic.target) || (!same_worker && !rt_pid_is_alive_raw(target_pid))) {
            yc.aborted = true;
            st = LM_COPY_ABORT;
        } else if (call_slot && (((atomic_load_explicit(&call_slot->gen_state, memory_order_acquire) & 0xFFU) != CALL_OPEN) ||
                                 rt_call_slot_expired(call_slot))) {
            yc.aborted = true;
            st = LM_COPY_ABORT;
        }
    }

    if (st == LM_COPY_OK) {
        if (!same_worker && !lm_is_managed(msg_root)) {
            isolated_msg = msg_root;
            rem_bytes = 0;
        } else {
            if (!same_worker)
                transit_heap = lm_heap_new(LM_ALLOC_HEAP, 0);
            for (;;) {
                yc = (RtSendCopyCtx){
                    .self = self,
                    .self_st = self_st,
                    .target_pid = target_pid,
                    .target_st = target_st,
                    .same_worker = same_worker,
                    .ic = same_worker ? &ic : NULL,
                    .call_slot = call_slot,
                };
                isolated_msg = VUNIT;
                rem_bytes = 0;
                LmHeap *dst_heap = same_worker ? local_target->heap : transit_heap;
                st = lm_copy_to_heap_sliced(dst_heap, msg_root, &isolated_msg, NULL, &rem_bytes,
                                            rt_send_copy_yield_cb, &yc);
                if (st != LM_COPY_NEED_SLOT)
                    break;
                if (same_worker) {
                    if (rem_bytes > 0 && ic.target) {
                        if (ic.target == self) self->heap_bytes -= (int64_t)rem_bytes;
                        else ic.target->heap_bytes -= (int64_t)rem_bytes;
                    }
                    ic.root = VUNIT;
                } else if (yc.transit_charged > 0) {
                    rt_slot_add_inflight(target_st, target_gen, -(int64_t)yc.transit_charged);
                    yc.transit_charged = 0;
                }
                bool wait_exiting = false;
                if (!rt_copy_slot_acquire(self, target_pid, call_slot, VUNIT, &wait_exiting)) {
                    yc.self_exiting = wait_exiting;
                    yc.aborted = !wait_exiting;
                    st = LM_COPY_ABORT;
                    break;
                }
            }
        }
    }

    if (self->holds_copy_slot)
        rt_copy_slot_release(self);
    bool target_alive = same_worker ? (ic.target != NULL) : rt_pid_is_alive_raw(target_pid);
    if (same_worker)
        rt_unlink_incoming_copy(&ic);
    RT_GC_POP(frame);

    if (st != LM_COPY_OK || !target_alive) {
        if (call_slot) {
            if (same_worker && target_alive && local_target) {
                rt_call_watch_remove_local(local_target, (uintptr_t)call_tok.ptr);
            } else if (!same_worker && target_alive) {
                RtEnvelope denv = {
                    .op = ENV_CALL_DETACH,
                    .src_worker = rt_sched->worker_id,
                    .target_pid = target_pid,
                    .aux_u64 = (uint64_t)(uintptr_t)call_tok.ptr,
                };
                rt_mesh_send(dst_w, &denv);
            }
        }
        if (!same_worker) {
            if (yc.transit_charged > 0)
                rt_slot_add_inflight(target_st, target_gen, -(int64_t)yc.transit_charged);
            if (transit_heap)
                rt_reap_or_destroy_heap(rt_sched, transit_heap);
        }
        rt_slot_sub_mbox(target_st, target_gen, 1ULL);
        if (yc.self_oom) {
            if (call_slot && self->active_call == call_slot) {
                self->active_call = call_slot->prev_active;
                call_slot->prev_active = NULL;
                rt_call_slot_release(call_slot);
            }
            rt_oom();
        }
        if (yc.self_exiting) {
            if (call_slot && self->active_call == call_slot) {
                self->active_call = call_slot->prev_active;
                call_slot->prev_active = NULL;
                rt_call_slot_release(call_slot);
            }
            rt_check_pending_exit();
        }
        if (aborted_target_or_timeout) *aborted_target_or_timeout = true;
        return false;
    }

    if (same_worker) {
        if (rem_bytes > 0) {
            if (local_target == self) {
                rt_charge_arrived(self, (int64_t)rem_bytes);
                if (self->max_heap_bytes > 0 && rt_proc_total_bytes(self) > self->max_heap_bytes) {
                    if (call_slot)
                        rt_call_watch_remove_local(local_target, (uintptr_t)call_tok.ptr);
                    rt_slot_sub_mbox(target_st, target_gen, 1ULL);
                    if (call_slot && self->active_call == call_slot) {
                        self->active_call = call_slot->prev_active;
                        call_slot->prev_active = NULL;
                        rt_call_slot_release(call_slot);
                    }
                    rt_oom();
                }
            } else {
                rt_charge_arrived(local_target, (int64_t)rem_bytes);
            }
        }
        rt_deliver_user_msg_local(local_target, isolated_msg);
        return true;
    }

    if (rem_bytes > 0)
        rt_slot_add_inflight(target_st, target_gen, (int64_t)rem_bytes);
    RtEnvelope env = {
        .op = call_slot ? ENV_CALL_REQ : ENV_USER_MSG,
        .src_worker = rt_sched->worker_id,
        .aux_u32 = 1U,
        .target_pid = target_pid,
        .aux_u64 = caller_pid_val,
        .transit_ptr = transit_heap,
        .val1 = isolated_msg,
        .val2 = call_tok,
    };
    rt_mesh_send(dst_w, &env);
    return true;
}

V rt_send(V pid, V msg) {
    InstarProc *cur = rt_sched ? rt_sched->current : NULL;
    if (cur && cur->max_heap_bytes > 0 && rt_proc_total_bytes(cur) > cur->max_heap_bytes) {
        V roots[2] = { pid, msg };
        RT_GC_PUSH(lf, roots, 2);
        bool over = rt_heap_over_limit(cur);
        pid = roots[0];
        msg = roots[1];
        RT_GC_POP(lf);
        if (over) rt_oom();
    }
    if (!rt_engine || pid.kind != V_PID) return rt_err(tag("Dead", 0, NULL));
    uint64_t target_packed = (uint64_t)pid.i;
    if (!rt_pid_is_alive_raw(target_packed))
        return rt_err(tag("Dead", 0, NULL));

    bool killed = false;
    bool aborted = false;
    if (!rt_send_to_pid_internal(target_packed, msg, NULL, VUNIT, &killed, &aborted)) {
        if (killed || aborted) return rt_err(tag("Dead", 0, NULL));
        return rt_err(tag("MailboxFull", 0, NULL));
    }
    rt_trace_emit("send", (rt_sched && rt_sched->current) ? rt_sched->current->packed_pid : 0,
                  target_packed, "");
    return rt_ok(VUNIT);
}

bool instar_ffi_send_raw(uint64_t pid, V message) {
    if (rt_in_actor()) return is_tag(rt_send(v_pid_make(pid), message), "Ok");
    return rt_engine && rt_send_to_pid_internal(pid, message, NULL, VUNIT, NULL, NULL);
}

// ---------------------------------------------------------------------------
// Selective & Fast-Path Receive (100% Worker-Local, Zero Locks)
// ---------------------------------------------------------------------------
static RtMsgNode *rt_scan_queue(InstarProc *p, RtMsgQueue *q, uint64_t scan_gen,
                                uint64_t entry_seq,
                                bool has_deadline, int64_t deadline_ms,
                                int (*select_fn)(V msg, V *env), V *env,
                                int *arm_out, bool *timed_out, bool *yielded) {
    *arm_out = -1;
    *timed_out = false;
    *yielded = false;

    RtMsgNode *cur = q->head;
    uint32_t batch = 0;
    while (cur) {
        RtMsgNode *next = cur->next;
        if (cur->skipped_in_gen == scan_gen) {
            cur = next;
            continue;
        }
        if (cur->seq > entry_seq) {
            cur = next;
            continue;
        }
        if (has_deadline && ((batch++ & 63U) == 0U) && rt_now_ms() >= deadline_ms) {
            *timed_out = true;
            return NULL;
        }

        int arm = 0;
        if (select_fn != NULL) {
            arm = select_fn(cur->msg, env);
        }
        if (arm >= 0) {
            if (has_deadline && rt_now_ms() >= deadline_ms) {
                *timed_out = true;
                return NULL;
            }
            *arm_out = arm;
            return cur;
        }

        cur->skipped_in_gen = scan_gen;
        p->deferred_len++;
        instar_red--;
        if (instar_red <= 0) {
            *yielded = true;
            return NULL;
        }
        cur = next;
    }
    return NULL;
}

V rt_receive(int64_t timeout_ms, int (*select_fn)(V msg, V *env), V *env, int *selected) {
    RtSched *s = rt_sched;
    if (!s || !s->current) rt_panic("receive invoked outside actor context");
    InstarProc *p = s->current;
    RtSlot *self_st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);

    bool has_deadline = (timeout_ms > 0);
    bool zero_timeout = (timeout_ms == 0);
    int64_t deadline_ms = has_deadline ? rt_deadline_add(rt_now_ms(), timeout_ms) : 0;

    // Include pending envelopes in the 0ms snapshot. Taggers run afterward and may send more.
    rt_mesh_yield_for_inbox(s);
    uint64_t entry_seq = zero_timeout ? p->enqueue_seq : UINT64_MAX;
    rt_drain_signals_through(p, entry_seq);
    uint64_t scan_gen = ++p->recv_gen;
    p->deferred_len = 0;

    for (bool resumed = false;; resumed = true) {
        if (resumed) {
            rt_mesh_yield_for_inbox(s);
            rt_drain_signals_through(p, entry_seq);
        }
        rt_room_for_arrived(p);

        if (has_deadline && rt_now_ms() >= deadline_ms) {
            if (selected) *selected = -1;
            return VUNIT;
        }

        int arm = -1;
        bool timed_out = false;
        bool yielded = false;

        // 1. Scan Reserved Control Lane first
        RtMsgNode *hit = rt_scan_queue(p, &p->ctrl_q, scan_gen, entry_seq,
                                       has_deadline, deadline_ms, select_fn, env,
                                       &arm, &timed_out, &yielded);
        if (hit) {
            V msg = hit->msg;
            rt_q_unlink(p, &p->ctrl_q, hit);
            rt_msg_free(hit);
            rt_proc_publish_snap(p);
            if (selected) *selected = arm;
            rt_trace_emit("receive", p->packed_pid, 0, "ctrl");
            return msg;
        }
        if (timed_out) {
            if (selected) *selected = -1;
            return VUNIT;
        }
        if (yielded) {
            rt_yield_slow();
            continue;
        }

        // 2. Scan User Mailbox Queue
        hit = rt_scan_queue(p, &p->user_q, scan_gen, entry_seq,
                            has_deadline, deadline_ms, select_fn, env,
                            &arm, &timed_out, &yielded);
        if (hit) {
            V msg = hit->msg;
            rt_q_unlink(p, &p->user_q, hit);
            rt_msg_free(hit);
            if (self_st)
                rt_slot_sub_mbox(self_st, p->gen, 1ULL);
            rt_proc_publish_snap(p);
            if (selected) *selected = arm;
            rt_trace_emit("receive", p->packed_pid, 0, "user");
            return msg;
        }
        if (timed_out) {
            if (selected) *selected = -1;
            return VUNIT;
        }
        if (yielded) {
            rt_yield_slow();
            continue;
        }

        // 3. No matching unskipped message
        if (zero_timeout) {
            if (selected) *selected = -1;
            return VUNIT;
        }
        if (has_deadline && rt_now_ms() >= deadline_ms) {
            if (selected) *selected = -1;
            return VUNIT;
        }

        if (has_deadline) {
            rt_timer_add(&p->timer, deadline_ms);
        }
        p->state = PROC_WAITING;
        rt_switch_to_sched(p);
    }
}

void rt_mailbox_cleanup(InstarProc *p) {
    rt_q_clear(&p->user_q);
    rt_q_clear(&p->ctrl_q);
    while (p->sig_head) {
        RtSignalNode *sn = p->sig_head;
        p->sig_head = sn->next;
        free(sn);
    }
    p->sig_tail = NULL;
}

void rt_flush_monitor_signals(InstarProc *self, uint64_t mid) {
    RtSignalNode **pp = &self->sig_head;
    RtSignalNode *prev = NULL;
    while (*pp) {
        RtSignalNode *cur = *pp;
        if (cur->mon_id == mid) {
            *pp = cur->next;
            if (cur == self->sig_tail) self->sig_tail = prev;
            free(cur);
        } else {
            prev = cur;
            pp = &cur->next;
        }
    }
    RtMsgNode *mn = self->ctrl_q.head;
    while (mn) {
        RtMsgNode *nx = mn->next;
        if (mn->mon_id == mid) {
            rt_q_unlink(self, &self->ctrl_q, mn);
            rt_msg_free(mn);
        }
        mn = nx;
    }
}
