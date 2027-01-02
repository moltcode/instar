#include "rt_internal.h"
#include <sched.h>
#include <stdlib.h>

// ---------------------------------------------------------------------------
// Pointer-Stable 2-Level Chunked Call-Slot Pool & Worker-Local Death Watches
// ---------------------------------------------------------------------------
static RtCallSlot *rt_call_slot_raw(uint16_t caller_w, uint32_t idx) {
    RtEngine *eng = rt_engine;
    if (!eng || caller_w >= eng->worker_count || idx == 0 || idx > 0xFFFFFFU)
        return NULL;
    RtSched *cw = &eng->workers[caller_w];
    uint32_t l1 = (idx >> 16) & 0xFFU;
    uint32_t l2 = (idx >> 8) & 0xFFU;
    uint32_t off = idx & 0xFFU;
    RtCallL2 *t2 = atomic_load_explicit(&cw->call_l1[l1], memory_order_acquire);
    if (!t2) return NULL;
    RtCallSlot *chunk = atomic_load_explicit(&t2->chunks[l2], memory_order_acquire);
    if (!chunk) return NULL;
    return &chunk[off];
}

RtCallSlot *rt_call_slot_alloc(InstarProc *caller, uint64_t target_pid, V *tok_out) {
    RtSched *s = rt_sched;
    if (s->call_free_head == 0) {
        uint32_t chunk_idx = s->call_high_water >> RT_POOL_CHUNK_SHIFT;
        uint32_t base = chunk_idx << RT_POOL_CHUNK_SHIFT;
        if (base >= 0xFFFFFFU)
            rt_panic("call slot table limit exceeded");
        uint32_t l1 = (chunk_idx >> 8) & 0xFFU;
        uint32_t l2 = chunk_idx & 0xFFU;
        RtCallL2 *t2 = atomic_load_explicit(&s->call_l1[l1], memory_order_relaxed);
        if (!t2) {
            t2 = (RtCallL2 *)calloc(1, sizeof(RtCallL2));
            atomic_store_explicit(&s->call_l1[l1], t2, memory_order_release);
        }
        RtCallSlot *chunk = (RtCallSlot *)calloc(RT_POOL_CHUNK_SIZE, sizeof(RtCallSlot));
        uint32_t start = (chunk_idx == 0) ? 1U : 0U;
        for (uint32_t i = start; i < RT_POOL_CHUNK_SIZE; i++) {
            chunk[i].idx = base + i;
            chunk[i].gen = 1U;
            chunk[i].caller_worker = s->worker_id;
            chunk[i].next_free = (i + 1U < RT_POOL_CHUNK_SIZE) ? (base + i + 1U) : 0U;
            atomic_init(&chunk[i].gen_state, rt_call_pack_gs(1U, CALL_INACTIVE));
        }
        atomic_store_explicit(&t2->chunks[l2], chunk, memory_order_release);
        s->call_high_water = base + RT_POOL_CHUNK_SIZE;
        s->call_free_head = base + start;
    }

    uint32_t idx = s->call_free_head;
    RtCallSlot *slot = rt_call_slot_raw(s->worker_id, idx);
    s->call_free_head = slot->next_free;
    if (slot->gen == 0) slot->gen = 1U;
    slot->caller_worker = s->worker_id;
    atomic_store_explicit(&slot->has_deadline, false, memory_order_relaxed);
    atomic_store_explicit(&slot->deadline_ms, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->caller_pid, caller ? caller->packed_pid : 0, memory_order_relaxed);
    atomic_store_explicit(&slot->target_pid, target_pid, memory_order_relaxed);
    slot->reply_val = VUNIT;
    slot->exit_reason = VUNIT;
    slot->outcome_heap = NULL;
    slot->prev_active = NULL;
    atomic_store_explicit(&slot->gen_state, rt_call_pack_gs(slot->gen, CALL_OPEN), memory_order_release);

    if (tok_out) {
        uintptr_t packed = ((uintptr_t)slot->gen << 32) |
                           ((uintptr_t)(s->worker_id & 0xFFU) << 24) |
                           (uintptr_t)(slot->idx & 0xFFFFFFU);
        *tok_out = v_reply_make((void *)packed);
    }
    return slot;
}

RtCallSlot *rt_call_slot_lookup_packed(uintptr_t packed, uint32_t *tok_gen_out) {
    if (!rt_engine || packed == 0) return NULL;
    uint32_t gen = (uint32_t)(packed >> 32);
    uint16_t cw = (uint16_t)((packed >> 24) & 0xFFU);
    uint32_t idx = (uint32_t)(packed & 0xFFFFFFU);
    if (gen == 0 || idx == 0) return NULL;
    RtCallSlot *slot = rt_call_slot_raw(cw, idx);
    if (!slot) return NULL;
    uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    if ((uint32_t)(gs >> 8) != gen || (gs & 0xFFU) == CALL_INACTIVE)
        return NULL;
    if (tok_gen_out) *tok_gen_out = gen;
    return slot;
}

RtCallSlot *rt_call_slot_lookup(V tok) {
    if (tok.kind != V_REPLY || !tok.ptr) return NULL;
    return rt_call_slot_lookup_packed((uintptr_t)tok.ptr, NULL);
}

void rt_call_watch_add_local(InstarProc *target, uintptr_t tok_packed, uint64_t caller_pid) {
    if (!target || tok_packed == 0) return;
    // A delegated reply can close the slot before the watch reaches this worker.
    uint32_t gen;
    RtCallSlot *slot = rt_call_slot_lookup_packed(tok_packed, &gen);
    if (!slot || atomic_load_explicit(&slot->gen_state, memory_order_acquire) !=
                 rt_call_pack_gs(gen, CALL_OPEN))
        return;
    for (RtCallWatchNode *cur = target->call_watches; cur; cur = cur->next) {
        if (cur->tok_packed == tok_packed)
            return;
    }
    RtSched *s = rt_sched;
    RtCallWatchNode *wn;
    if (s && s->watch_free) {
        wn = s->watch_free;
        s->watch_free = wn->next;
    } else {
        wn = (RtCallWatchNode *)malloc(sizeof(RtCallWatchNode));
    }
    wn->tok_packed = tok_packed;
    wn->caller_pid = caller_pid;
    wn->prev = NULL;
    wn->next = target->call_watches;
    if (target->call_watches) target->call_watches->prev = wn;
    target->call_watches = wn;
}

void rt_call_watch_remove_local(InstarProc *target, uintptr_t tok_packed) {
    if (!target || tok_packed == 0) return;
    RtSched *s = rt_sched;
    for (RtCallWatchNode *wn = target->call_watches; wn; wn = wn->next) {
        if (wn->tok_packed == tok_packed) {
            if (wn->prev) wn->prev->next = wn->next;
            else target->call_watches = wn->next;
            if (wn->next) wn->next->prev = wn->prev;
            wn->prev = NULL;
            if (s) {
                wn->next = s->watch_free;
                s->watch_free = wn;
            } else {
                free(wn);
            }
            return;
        }
    }
}

static void rt_call_detach_target_watch(uint64_t target_pid, uintptr_t tok_packed) {
    if (target_pid == 0 || tok_packed == 0) return;
    InstarProc *local_t = rt_lookup_local(v_pid_make(target_pid));
    if (local_t) {
        rt_call_watch_remove_local(local_t, tok_packed);
        return;
    }
    int hw = rt_pid_home_worker(target_pid);
    if (hw >= 0) {
        RtEnvelope env = {
            .op = ENV_CALL_DETACH,
            .src_worker = rt_sched ? rt_sched->worker_id : 0,
            .target_pid = target_pid,
            .aux_u64 = (uint64_t)tok_packed,
        };
        rt_mesh_send((uint16_t)hw, &env);
    }
}

static void rt_call_wake_caller(uint16_t caller_w, uint64_t caller_pid) {
    if (caller_pid == 0) return;
    if (rt_sched && caller_w == rt_sched->worker_id) {
        InstarProc *c = rt_lookup_local(v_pid_make(caller_pid));
        if (c && c->state == PROC_CALL_WAITING)
            rt_wake(c);
        return;
    }
    RtEnvelope env = {
        .op = ENV_CALL_WAKE,
        .src_worker = rt_sched ? rt_sched->worker_id : 0,
        .target_pid = caller_pid,
    };
    rt_mesh_send(caller_w, &env);
}

bool rt_call_slot_fail_noproc(uintptr_t tok_packed, uint64_t caller_pid) {
    uint32_t tgen = 0;
    RtCallSlot *slot = rt_call_slot_lookup_packed(tok_packed, &tgen);
    if (!slot) return false;
    RtCallState fail_st = rt_call_slot_expired_gen(slot, tgen) ? CALL_TIMEDOUT : CALL_NOPROC;
    uint64_t exp = rt_call_pack_gs(tgen, CALL_OPEN);
    if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                rt_call_pack_gs(tgen, fail_st),
                                                memory_order_acq_rel, memory_order_acquire)) {
        rt_call_wake_caller(slot->caller_worker, caller_pid);
        return true;
    }
    return false;
}

void rt_call_slot_release(RtCallSlot *slot) {
    RtSched *s = rt_sched;
    if (!s || !slot) return;
    uint32_t cur_gen = slot->gen;
    uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    // Atomically close CALL_OPEN first so no concurrent rt_reply / rt_calls_on_exit can claim after us!
    while ((uint32_t)(gs >> 8) == cur_gen && (gs & 0xFFU) == CALL_OPEN) {
        if (atomic_compare_exchange_weak_explicit(&slot->gen_state, &gs,
                                                  rt_call_pack_gs(cur_gen, CALL_TIMEDOUT),
                                                  memory_order_acq_rel, memory_order_acquire)) {
            gs = rt_call_pack_gs(cur_gen, CALL_TIMEDOUT);
            break;
        }
    }
    // Wait out any ~2 ns concurrent CALL_CLAIMING publisher before freeing outcome_heap & bumping gen
    while ((uint32_t)(gs >> 8) == cur_gen && (gs & 0xFFU) == CALL_CLAIMING) {
        sched_yield();
        gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    }
    if ((gs & 0xFFU) == CALL_INACTIVE)
        return;
    if (slot->outcome_heap) {
        uint64_t cpid = atomic_load_explicit(&slot->caller_pid, memory_order_relaxed);
        RtSlot *self_st = rt_slot_lookup_any(cpid);
        if (self_st) {
            int64_t b = lm_heap_live_bytes(slot->outcome_heap);
            rt_slot_add_inflight(self_st, rt_pid_gen24(cpid), -b);
        }
        rt_reap_or_destroy_heap(s, slot->outcome_heap);
        slot->outcome_heap = NULL;
    }
    uint32_t next_gen = slot->gen + 1U;
    if (next_gen == 0) next_gen = 1U;
    slot->gen = next_gen;
    atomic_store_explicit(&slot->gen_state, rt_call_pack_gs(next_gen, CALL_INACTIVE), memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    atomic_store_explicit(&slot->has_deadline, false, memory_order_relaxed);
    atomic_store_explicit(&slot->deadline_ms, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->caller_pid, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->target_pid, 0, memory_order_relaxed);
    slot->reply_val = VUNIT;
    slot->exit_reason = VUNIT;
    slot->prev_active = NULL;
    slot->next_free = s->call_free_head;
    s->call_free_head = slot->idx;
}

static V call_local(V pid, V msg_or_builder, int64_t timeout_ms, bool timed) {
    RtSched *s = rt_sched;
    if (!s || !s->current) rt_panic("call invoked outside actor context");
    InstarProc *self = s->current;

    if (timed && timeout_ms <= 0)
        return rt_err(tag("Timeout", 0, NULL));
    if (pid.kind != V_PID)
        return rt_err(tag("NoProc", 0, NULL));

    uint64_t target_packed = (uint64_t)pid.i;
    uint32_t target_gen = rt_pid_gen24(target_packed);
    RtSlot *target_st = rt_slot_lookup_live(target_packed);
    if (!target_st)
        return rt_err(tag("NoProc", 0, NULL));

    // Pre-check admission limit before allocating reply slot or building message
    int64_t t_lim = atomic_load_explicit(&target_st->mbox_limit, memory_order_relaxed);
    uint8_t t_ov = atomic_load_explicit(&target_st->overflow, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&target_st->live_gen, memory_order_relaxed) != target_gen)
        return rt_err(tag("NoProc", 0, NULL));
    if (t_lim > 0 && rt_slot_read_mbox(target_st, target_gen) >= t_lim) {
        if (t_ov == RT_OVERFLOW_REJECT)
            return rt_err(tag("MailboxFull", 0, NULL));
        if (t_ov == RT_OVERFLOW_KILL_ACTOR) {
            V ov = rt_exit_mailbox_overflow();
            rt_deliver_exit_pid(target_packed, ov, false, false, 0);
            return rt_err(tag("Exited", 1, &ov));
        }
    }

    int64_t deadline = timed ? rt_deadline_add(rt_now_ms(), timeout_ms) : 0;
    V tok = VUNIT;
    RtCallSlot *slot = rt_call_slot_alloc(self, target_packed, &tok);
    uintptr_t tok_packed = (uintptr_t)tok.ptr;
    uint32_t slot_gen = slot->gen;
    atomic_store_explicit(&slot->deadline_ms, deadline, memory_order_relaxed);
    atomic_store_explicit(&slot->has_deadline, timed, memory_order_release);
    slot->prev_active = self->active_call;
    self->active_call = slot;

    V roots[2] = { msg_or_builder, tok };
    V msg = VUNIT;
    RT_GC_PUSH(frame, roots, 2);
    if (roots[0].kind == V_FN) {
        msg = invoke(roots[0], 1, &roots[1]);
    } else if (roots[0].kind == V_TAG) {
        int ar = size(roots[0]);
        if (ar <= 0) {
            msg = tag(name(roots[0]), 1, &roots[1]);
        } else {
            V stack_fields[16];
            V *fields = ar <= 16 ? stack_fields : (V *)malloc((size_t)ar * sizeof(V));
            if (fields != stack_fields) rt_hold(free, fields);
            for (int i = 0; i < ar - 1; i++) fields[i] = at(roots[0], i);
            fields[ar - 1] = roots[1];
            msg = tag(name(roots[0]), ar, fields);
            if (fields != stack_fields) rt_release();
        }
    } else {
        RT_GC_POP(frame);
        self->active_call = slot->prev_active;
        slot->prev_active = NULL;
        rt_call_slot_release(slot);
        rt_panic("call requires a request variant or builder closure");
    }
    RT_GC_POP(frame);

    bool killed = false;
    bool aborted = false;
    if (!rt_send_to_pid_internal(target_packed, msg, slot, tok, &killed, &aborted)) {
        uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
        while ((uint32_t)(gs >> 8) == slot_gen && (gs & 0xFFU) == CALL_OPEN) {
            if (atomic_compare_exchange_weak_explicit(&slot->gen_state, &gs,
                                                      rt_call_pack_gs(slot_gen, CALL_TIMEDOUT),
                                                      memory_order_acq_rel, memory_order_acquire)) {
                gs = rt_call_pack_gs(slot_gen, CALL_TIMEDOUT);
                break;
            }
        }
        while ((uint32_t)(gs >> 8) == slot_gen && (gs & 0xFFU) == CALL_CLAIMING) {
            sched_yield();
            gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
        }
        RtCallState early_st = (RtCallState)(gs & 0xFFU);
        if (early_st == CALL_EXITED && slot->outcome_heap) {
            size_t ad = lm_heap_adopt_young(self->heap, slot->outcome_heap);
            RtSlot *self_st = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);
            if (self_st)
                rt_slot_add_inflight(self_st, self->gen, -(int64_t)ad);
            rt_charge_arrived(self, (int64_t)ad);
            slot->outcome_heap = NULL;
        }
        V early_err = slot->exit_reason;
        self->active_call = slot->prev_active;
        slot->prev_active = NULL;
        rt_call_slot_release(slot);
        if (early_st == CALL_EXITED) {
            RT_GC_PUSH(err_frame, &early_err, 1);
            rt_room_for_arrived(self);
            RT_GC_POP(err_frame);
            return rt_err(tag("Exited", 1, &early_err));
        }
        if (timed && rt_now_ms() >= deadline)
            return rt_err(tag("Timeout", 0, NULL));
        if (killed) {
            V ov = rt_exit_mailbox_overflow();
            return rt_err(tag("Exited", 1, &ov));
        }
        if (aborted || early_st == CALL_NOPROC)
            return rt_err(tag("NoProc", 0, NULL));
        return rt_err(tag("MailboxFull", 0, NULL));
    }
    rt_trace_emit("send", self->packed_pid, target_packed, "call");

    for (;;) {
        uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
        if ((gs & 0xFFU) != CALL_OPEN)
            break;

        RtSlot *self_st = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);
        if (self_st && atomic_load_explicit(&self_st->async_kill, memory_order_relaxed))
            self->pending_kill = true;
        if (self->pending_kill || self->pending_fatal_exit || rt_heap_over_limit(self)) {
            uint64_t exp = rt_call_pack_gs(slot_gen, CALL_OPEN);
            (void)atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                          rt_call_pack_gs(slot_gen, CALL_TIMEDOUT),
                                                          memory_order_acq_rel, memory_order_acquire);
            rt_call_detach_target_watch(target_packed, tok_packed);
            self->active_call = slot->prev_active;
            slot->prev_active = NULL;
            rt_call_slot_release(slot);
            rt_check_pending_exit();
            rt_oom();
        }
        if (timed && rt_now_ms() >= deadline) {
            uint64_t exp = rt_call_pack_gs(slot_gen, CALL_OPEN);
            if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                        rt_call_pack_gs(slot_gen, CALL_TIMEDOUT),
                                                        memory_order_acq_rel, memory_order_acquire))
                break;
            // Replier/exit transitioned gen_state right before timeout CAS; read its outcome!
            break;
        }
        if (timed) rt_timer_add(&self->timer, deadline);
        self->state = PROC_CALL_WAITING;
        rt_switch_to_sched(self);
    }

    rt_timer_cancel(&self->timer);
    uint64_t final_gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    while ((final_gs & 0xFFU) == CALL_CLAIMING) {
        sched_yield();
        final_gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    }
    RtCallState st = (RtCallState)(final_gs & 0xFFU);

    if (st == CALL_TIMEDOUT)
        rt_call_detach_target_watch(target_packed, tok_packed);

    if (slot->outcome_heap) {
        if (st == CALL_REPLIED || st == CALL_EXITED || st == CALL_NETDOWN) {
            size_t ad = lm_heap_adopt_young(self->heap, slot->outcome_heap);
            RtSlot *self_st = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);
            if (self_st)
                rt_slot_add_inflight(self_st, self->gen, -(int64_t)ad);
            rt_charge_arrived(self, (int64_t)ad);
        } else {
            uint64_t cpid = atomic_load_explicit(&slot->caller_pid, memory_order_relaxed);
            RtSlot *self_st = rt_slot_lookup_any(cpid);
            if (self_st)
                rt_slot_add_inflight(self_st, rt_pid_gen24(cpid), -lm_heap_live_bytes(slot->outcome_heap));
            rt_reap_or_destroy_heap(s, slot->outcome_heap);
        }
        slot->outcome_heap = NULL;
    }

    self->active_call = slot->prev_active;
    slot->prev_active = NULL;
    V got[] = {slot->reply_val, slot->exit_reason};
    rt_call_slot_release(slot);
    RT_GC_PUSH(got_frame, got, 2);
    rt_room_for_arrived(self);
    RT_GC_POP(got_frame);
    V res_val = got[0], err_val = got[1];

    switch (st) {
    case CALL_REPLIED:
        return rt_ok(res_val);
    case CALL_EXITED:
        return rt_err(tag("Exited", 1, &err_val));
    case CALL_NETDOWN:
        return rt_err(tag("NodeUnreachable", 1, &err_val));
    case CALL_NOPROC:
        return rt_err(tag("NoProc", 0, NULL));
    case CALL_TIMEDOUT:
    default:
        return rt_err(tag("Timeout", 0, NULL));
    }
}

V rt_call(V pid, V msg_or_builder, int64_t timeout_ms) {
    return call_local(pid, msg_or_builder, timeout_ms, true);
}

V rt_call_forever(V pid, V msg_or_builder) {
    return call_local(pid, msg_or_builder, 0, false);
}

uint64_t rt_reply_waiter(V tok) {
    if (tok.kind != V_REPLY) return 0;
    uint32_t gen;
    RtCallSlot *slot = rt_call_slot_lookup_packed((uintptr_t)tok.ptr, &gen);
    if (!slot) return 0;
    uint64_t caller = atomic_load_explicit(&slot->caller_pid, memory_order_relaxed);
    if (atomic_load_explicit(&slot->gen_state, memory_order_acquire) != rt_call_pack_gs(gen, CALL_OPEN) ||
        rt_call_slot_expired_gen(slot, gen) || !rt_pid_is_alive_raw(caller)) return 0;
    return caller;
}

bool rt_reply_pending(V tok) {
    return rt_reply_waiter(tok) != 0;
}

// ---------------------------------------------------------------------------
// Sliced Cross-Actor Reply Copy (Same-Worker Direct & Cross-Worker Transit)
// ---------------------------------------------------------------------------
typedef struct {
    InstarProc *self;
    RtSlot *self_st;
    uint64_t caller_pid;
    RtSlot *caller_st;
    bool same_worker;
    RtIncomingCopy *ic;
    RtCallSlot *slot;
    uint32_t tok_gen;
    V tok;
    size_t transit_charged;
    int32_t copy_reds;
    bool ever_switched;
    bool self_exiting;
    bool self_oom;
    bool aborted;
} RtReplyCopyCtx;

static bool rt_reply_self_killed(RtReplyCopyCtx *yc) {
    if (yc->self->pending_kill || yc->self->pending_fatal_exit)
        return true;
    if (yc->self_st && atomic_load_explicit(&yc->self_st->async_kill, memory_order_relaxed)) {
        yc->self->pending_kill = true;
        return true;
    }
    return false;
}

static bool rt_reply_slot_open(const RtReplyCopyCtx *yc) {
    uint64_t gs = atomic_load_explicit(&yc->slot->gen_state, memory_order_acquire);
    if (gs != rt_call_pack_gs(yc->tok_gen, CALL_OPEN))
        return false;
    if (rt_call_slot_expired_gen(yc->slot, yc->tok_gen))
        return false;
    return true;
}

static bool rt_reply_caller_alive(const RtReplyCopyCtx *yc) {
    if (yc->same_worker)
        return yc->ic && yc->ic->target != NULL;
    return rt_pid_is_alive_raw(yc->caller_pid);
}

static LmCopyStatus rt_reply_copy_yield_cb(void *ud, V partial_root, size_t slice_bytes,
                                           int32_t reductions, bool ctx_spilled, bool ctx_heavy,
                                           bool more_work) {
    RtReplyCopyCtx *yc = (RtReplyCopyCtx *)ud;
    if (!rt_reply_caller_alive(yc) || !rt_reply_slot_open(yc)) {
        yc->aborted = true;
        return LM_COPY_ABORT;
    }
    if (rt_reply_self_killed(yc)) {
        yc->self_exiting = true;
        return LM_COPY_ABORT;
    }
    if (slice_bytes > 0) {
        if (yc->same_worker) {
            InstarProc *caller = yc->ic->target;
            if (caller == yc->self) {
                rt_charge_arrived(yc->self, (int64_t)slice_bytes);
                if (yc->self->max_heap_bytes > 0 && rt_proc_total_bytes(yc->self) > yc->self->max_heap_bytes) {
                    yc->self_oom = true;
                    return LM_COPY_ABORT;
                }
            } else {
                rt_charge_arrived(caller, (int64_t)slice_bytes);
            }
        } else {
            yc->transit_charged += slice_bytes;
            if (yc->caller_st) {
                rt_slot_add_inflight(yc->caller_st, rt_pid_gen24(yc->caller_pid), (int64_t)slice_bytes);
            }
        }
    }
    if (yc->ic)
        yc->ic->root = partial_root;
    yc->copy_reds += reductions;
    instar_red -= reductions;
    if (!more_work)
        return LM_COPY_OK;

    if (yc->ever_switched && ctx_spilled && !yc->self->holds_copy_slot) {
        if (!rt_copy_slot_try_acquire(yc->self)) {
            bool wait_exiting = false;
            if (!rt_copy_slot_acquire(yc->self, yc->caller_pid, yc->slot, yc->tok, &wait_exiting)) {
                yc->self_exiting = wait_exiting;
                yc->aborted = !wait_exiting;
                return LM_COPY_ABORT;
            }
            if (!rt_reply_caller_alive(yc) || !rt_reply_slot_open(yc)) {
                yc->aborted = true;
                return LM_COPY_ABORT;
            }
            yc->ever_switched = true;
            return LM_COPY_SWITCHED;
        }
    }

    if (!yc->ever_switched && ctx_heavy && !yc->self->holds_copy_slot) {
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

    if (rt_reply_self_killed(yc)) {
        yc->self_exiting = true;
        return LM_COPY_ABORT;
    }
    if (!rt_reply_slot_open(yc)) {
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
    if (!rt_reply_caller_alive(yc) || !rt_reply_slot_open(yc)) {
        yc->aborted = true;
        return LM_COPY_ABORT;
    }
    yc->ever_switched = true;
    return LM_COPY_SWITCHED;
}

// The successful replier owns CALL_CLAIMING until it publishes the result.
static void rt_publish_reply(RtCallSlot *slot, uintptr_t tok_packed, uint64_t caller_pid,
                             V result, LmHeap *outcome_heap) {
    uint64_t target_pid = atomic_load_explicit(&slot->target_pid, memory_order_relaxed);
    uint32_t gen = (uint32_t)(tok_packed >> 32);
    uint16_t caller_worker = (uint16_t)((tok_packed >> 24) & 0xFFU);
    slot->reply_val = result;
    slot->outcome_heap = outcome_heap;
    atomic_store_explicit(&slot->gen_state, rt_call_pack_gs(gen, CALL_REPLIED), memory_order_release);

    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    if (!self || self->packed_pid != target_pid)
        rt_call_detach_target_watch(target_pid, tok_packed);
    rt_call_wake_caller(caller_worker, caller_pid);
}

V rt_reply(V tok, V val) {
    InstarProc *cur = rt_sched ? rt_sched->current : NULL;
    if (cur && cur->max_heap_bytes > 0 && rt_proc_total_bytes(cur) > cur->max_heap_bytes) {
        V roots[2] = { tok, val };
        RT_GC_PUSH(lf, roots, 2);
        bool over = rt_heap_over_limit(cur);
        tok = roots[0];
        val = roots[1];
        RT_GC_POP(lf);
        if (over) rt_oom();
    }
    if (tok.kind != V_REPLY)
        rt_panic("reply called with invalid reply token");
    uintptr_t tok_packed = (uintptr_t)tok.ptr;
    uint32_t tok_gen = 0;
    RtCallSlot *slot = rt_call_slot_lookup_packed(tok_packed, &tok_gen);
    if (!slot)
        return VUNIT;

    uint64_t caller_pid = atomic_load_explicit(&slot->caller_pid, memory_order_relaxed);
    uint64_t target_pid = atomic_load_explicit(&slot->target_pid, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    if (gs != rt_call_pack_gs(tok_gen, CALL_OPEN))
        return VUNIT;

    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    if (self && self->packed_pid == target_pid)
        rt_call_watch_remove_local(self, tok_packed);

    if (rt_call_slot_expired_gen(slot, tok_gen)) {
        uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
        if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                    rt_call_pack_gs(tok_gen, CALL_TIMEDOUT),
                                                    memory_order_acq_rel, memory_order_acquire)) {
            rt_call_wake_caller(slot->caller_worker, caller_pid);
        }
        return VUNIT;
    }

    uint32_t caller_gen = rt_pid_gen24(caller_pid);
    RtSlot *caller_st = rt_slot_lookup_live(caller_pid);
    if (!caller_st)
        return VUNIT;

    bool same_worker = (rt_sched != NULL && slot->caller_worker == rt_sched->worker_id);

    if (!rt_in_actor()) {
        LmHeap *th = NULL;
        V isolated = val;
        InstarProc *caller_lp = same_worker ? rt_lookup_local(v_pid_make(caller_pid)) : NULL;
        if (caller_lp) {
            size_t rem = 0;
            (void)lm_copy_to_heap_sliced(caller_lp->heap, val, &isolated, NULL, &rem, NULL, NULL);
            rt_charge_arrived(caller_lp, (int64_t)rem);
        } else if (lm_is_managed(val)) {
            th = lm_heap_new(LM_ALLOC_HEAP, 0);
            size_t rem = 0;
            (void)lm_copy_to_heap_sliced(th, val, &isolated, NULL, &rem, NULL, NULL);
            rt_slot_add_inflight(caller_st, caller_gen, (int64_t)rem);
        }
        uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
        if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                    rt_call_pack_gs(tok_gen, CALL_CLAIMING),
                                                    memory_order_acq_rel, memory_order_acquire)) {
            rt_publish_reply(slot, tok_packed, caller_pid, isolated, th);
        } else if (th) {
            int64_t b = lm_heap_live_bytes(th);
            rt_slot_add_inflight(caller_st, caller_gen, -b);
            lm_heap_destroy(th);
        }
        return VUNIT;
    }

    RtSlot *self_st = rt_slot_lookup_raw(self->creator_worker, self->local_slot_id);
    V val_root = val;
    RT_GC_PUSH(frame, &val_root, 1);

    RtIncomingCopy ic = {0};
    InstarProc *local_caller = NULL;
    if (same_worker) {
        local_caller = caller_st->proc;
        if (!local_caller || local_caller->state == PROC_DEAD || local_caller->state == PROC_EXITING) {
            RT_GC_POP(frame);
            return VUNIT;
        }
        rt_link_incoming_copy(local_caller, self, &ic);
    }

    RtReplyCopyCtx yc = {0};
    V isolated = VUNIT;
    LmHeap *transit_heap = NULL;
    size_t rem_bytes = 0;
    LmCopyStatus st = LM_COPY_OK;

    if (instar_red <= 0) {
        if (!rt_yield_cooperative_clean()) {
            yc.self_exiting = true;
            st = LM_COPY_ABORT;
        } else if ((same_worker && !ic.target) || (!same_worker && !rt_pid_is_alive_raw(caller_pid))) {
            yc.aborted = true;
            st = LM_COPY_ABORT;
        } else if (atomic_load_explicit(&slot->gen_state, memory_order_acquire) != rt_call_pack_gs(tok_gen, CALL_OPEN) ||
                   rt_call_slot_expired_gen(slot, tok_gen)) {
            yc.aborted = true;
            st = LM_COPY_ABORT;
        }
    }

    if (st == LM_COPY_OK) {
        if (!same_worker && !lm_is_managed(val_root)) {
            isolated = val_root;
            rem_bytes = 0;
        } else {
            if (!same_worker)
                transit_heap = lm_heap_new(LM_ALLOC_HEAP, 0);
            for (;;) {
                yc = (RtReplyCopyCtx){
                    .self = self,
                    .self_st = self_st,
                    .caller_pid = caller_pid,
                    .caller_st = caller_st,
                    .same_worker = same_worker,
                    .ic = same_worker ? &ic : NULL,
                    .slot = slot,
                    .tok_gen = tok_gen,
                    .tok = tok,
                };
                isolated = VUNIT;
                rem_bytes = 0;
                LmHeap *dst_heap = same_worker ? local_caller->heap : transit_heap;
                st = lm_copy_to_heap_sliced(dst_heap, val_root, &isolated, NULL, &rem_bytes,
                                            rt_reply_copy_yield_cb, &yc);
                if (st != LM_COPY_NEED_SLOT)
                    break;
                if (same_worker) {
                    if (rem_bytes > 0 && ic.target) {
                        if (ic.target == self) self->heap_bytes -= (int64_t)rem_bytes;
                        else ic.target->heap_bytes -= (int64_t)rem_bytes;
                    }
                    ic.root = VUNIT;
                } else if (yc.transit_charged > 0) {
                    rt_slot_add_inflight(caller_st, caller_gen, -(int64_t)yc.transit_charged);
                    yc.transit_charged = 0;
                }
                bool wait_exiting = false;
                if (!rt_copy_slot_acquire(self, caller_pid, slot, tok, &wait_exiting)) {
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
    bool caller_alive = same_worker ? (ic.target != NULL) : rt_pid_is_alive_raw(caller_pid);
    if (same_worker)
        rt_unlink_incoming_copy(&ic);
    RT_GC_POP(frame);

    if (st != LM_COPY_OK || !caller_alive) {
        if (!same_worker) {
            if (yc.transit_charged > 0)
                rt_slot_add_inflight(caller_st, caller_gen, -(int64_t)yc.transit_charged);
            if (transit_heap)
                rt_reap_or_destroy_heap(rt_sched, transit_heap);
        }
        if (yc.self_oom) rt_oom();
        if (yc.self_exiting) rt_check_pending_exit();
        if (rt_call_slot_expired_gen(slot, tok_gen)) {
            uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
            if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                        rt_call_pack_gs(tok_gen, CALL_TIMEDOUT),
                                                        memory_order_acq_rel, memory_order_acquire)) {
                rt_call_wake_caller(slot->caller_worker, caller_pid);
            }
        }
        return VUNIT;
    }

    if (same_worker && rem_bytes > 0) {
        if (local_caller == self) rt_charge_bytes((int64_t)rem_bytes);
        else rt_charge_arrived(local_caller, (int64_t)rem_bytes);
    }

    if (rt_call_slot_expired_gen(slot, tok_gen)) {
        if (!same_worker) {
            if (yc.transit_charged > 0)
                rt_slot_add_inflight(caller_st, caller_gen, -(int64_t)yc.transit_charged);
            if (transit_heap)
                rt_reap_or_destroy_heap(rt_sched, transit_heap);
        }
        uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
        if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                    rt_call_pack_gs(tok_gen, CALL_TIMEDOUT),
                                                    memory_order_acq_rel, memory_order_acquire)) {
            rt_call_wake_caller(slot->caller_worker, caller_pid);
        }
        return VUNIT;
    }

    if (!same_worker && rem_bytes > 0)
        rt_slot_add_inflight(caller_st, caller_gen, (int64_t)rem_bytes);

    uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
    if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                rt_call_pack_gs(tok_gen, CALL_CLAIMING),
                                                memory_order_acq_rel, memory_order_acquire)) {
        rt_publish_reply(slot, tok_packed, caller_pid, isolated, transit_heap);
    } else if (!same_worker && transit_heap) {
        int64_t total_b = (int64_t)(yc.transit_charged + rem_bytes);
        rt_slot_add_inflight(caller_st, caller_gen, -total_b);
        rt_reap_or_destroy_heap(rt_sched, transit_heap);
    }
    return VUNIT;
}

void rt_calls_on_exit(InstarProc *p, V reason) {
    RtSched *s = rt_sched;
    while (p->active_call) {
        RtCallSlot *cs = p->active_call;
        p->active_call = cs->prev_active;
        cs->prev_active = NULL;
        uint64_t target_pid = atomic_load_explicit(&cs->target_pid, memory_order_relaxed);
        uintptr_t tok_packed = ((uintptr_t)cs->gen << 32) |
                               ((uintptr_t)(cs->caller_worker & 0xFFU) << 24) |
                               (uintptr_t)(cs->idx & 0xFFFFFFU);
        uint64_t exp = rt_call_pack_gs(cs->gen, CALL_OPEN);
        (void)atomic_compare_exchange_strong_explicit(&cs->gen_state, &exp,
                                                      rt_call_pack_gs(cs->gen, CALL_TIMEDOUT),
                                                      memory_order_acq_rel, memory_order_acquire);
        rt_call_detach_target_watch(target_pid, tok_packed);
        rt_call_slot_release(cs);
    }

    while (p->call_watches) {
        RtCallWatchNode *wn = p->call_watches;
        p->call_watches = wn->next;
        if (p->call_watches) p->call_watches->prev = NULL;
        uintptr_t tok_packed = wn->tok_packed;
        uint64_t caller_pid = wn->caller_pid;
        if (s) {
            wn->prev = NULL;
            wn->next = s->watch_free;
            s->watch_free = wn;
        } else {
            free(wn);
        }

        uint32_t tok_gen = 0;
        RtCallSlot *cs = rt_call_slot_lookup_packed(tok_packed, &tok_gen);
        if (!cs) continue;
        uint64_t gs = atomic_load_explicit(&cs->gen_state, memory_order_acquire);
        if (gs != rt_call_pack_gs(tok_gen, CALL_OPEN))
            continue;

        if (rt_call_slot_expired_gen(cs, tok_gen)) {
            uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
            if (atomic_compare_exchange_strong_explicit(&cs->gen_state, &exp,
                                                        rt_call_pack_gs(tok_gen, CALL_TIMEDOUT),
                                                        memory_order_acq_rel, memory_order_acquire)) {
                rt_call_wake_caller(cs->caller_worker, caller_pid);
            }
            continue;
        }

        uint32_t caller_gen = rt_pid_gen24(caller_pid);
        RtSlot *caller_st = rt_slot_lookup_live(caller_pid);
        InstarProc *caller_lp = (s && cs->caller_worker == s->worker_id)
            ? rt_lookup_local(v_pid_make(caller_pid))
            : NULL;
        LmHeap *th = NULL;
        V copied_reason = reason;
        if (caller_lp) {
            int64_t before = lm_heap_live_bytes(caller_lp->heap);
            copied_reason = lm_copy_to_heap(caller_lp->heap, reason);
            if (caller_lp != s->current)
                rt_charge_arrived(caller_lp, lm_heap_live_bytes(caller_lp->heap) - before);
        } else if (lm_is_managed(reason)) {
            th = lm_heap_new(LM_ALLOC_HEAP, 0);
            copied_reason = lm_copy_to_heap(th, reason);
            if (caller_st)
                rt_slot_add_inflight(caller_st, caller_gen, lm_heap_live_bytes(th));
        }

        uint64_t exp = rt_call_pack_gs(tok_gen, CALL_OPEN);
        if (atomic_compare_exchange_strong_explicit(&cs->gen_state, &exp,
                                                    rt_call_pack_gs(tok_gen, CALL_CLAIMING),
                                                    memory_order_acq_rel, memory_order_acquire)) {
            cs->exit_reason = copied_reason;
            cs->outcome_heap = th;
            atomic_store_explicit(&cs->gen_state, rt_call_pack_gs(tok_gen, CALL_EXITED), memory_order_release);
            rt_call_wake_caller(cs->caller_worker, caller_pid);
        } else if (th) {
            if (caller_st)
                rt_slot_add_inflight(caller_st, caller_gen, -lm_heap_live_bytes(th));
            rt_reap_or_destroy_heap(s, th);
        }
    }
}
