#include "rt_internal.h"
#undef rt_panic
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PANIC_LOG_LIMIT = 1024, PANIC_C_REASON_LIMIT = 4096, PANIC_NAME_LIMIT = 256 };

static bool panic_reason(V reason) {
    return is_tag(reason, "Panic") && size(reason) >= 1 && at(reason, 0).kind == V_STRING;
}

static const char *frame_name(const char *name) {
    if (!name) return "unknown";
    if ((name[0] == 'L' || name[0] == 'S') && name[1] == '_') return name + 2;
    return name;
}

static void report_panic(InstarProc *p, const char *msg, const char *function) {
    size_t length = strnlen(msg, PANIC_LOG_LIMIT + 1);
    bool truncated = length > PANIC_LOG_LIMIT;
    if (truncated) length = PANIC_LOG_LIMIT;
    flockfile(stderr);
    fprintf(stderr, "instar: panic: %.*s%s\n", (int)length, msg, truncated ? " [truncated]" : "");
    if (p)
        fprintf(stderr, "  actor: %.*s (pid=%" PRIu64 ")\n",
                PANIC_NAME_LIMIT, p->entry_name ? frame_name(p->entry_name) : "anonymous", p->packed_pid);
    fprintf(stderr, "  frame: %.*s\n", PANIC_NAME_LIMIT, frame_name(function));
    funlockfile(stderr);
}

// ---------------------------------------------------------------------------
// Exit Hooks (for Registry auto-unregister, Table owner/heir & cross-worker watches)
// ---------------------------------------------------------------------------
RtExitHook *rt_add_exit_hook(InstarProc *p, RtExitHookFn fn, void *ud) {
    if (!p || p->state == PROC_DEAD || p->state == PROC_EXITING) return NULL;
    RtExitHook *h = (RtExitHook *)calloc(1, sizeof(RtExitHook));
    h->hook_id = rt_engine
        ? (atomic_fetch_add_explicit(&rt_engine->next_hook_id, 1U, memory_order_relaxed) + 1U)
        : 1U;
    h->fn = fn;
    h->ud = ud;
    h->next = p->exit_hooks;
    if (p->exit_hooks) p->exit_hooks->prev = h;
    p->exit_hooks = h;
    return h;
}

void rt_remove_exit_hook(InstarProc *p, RtExitHook *hook) {
    if (!p || !hook) return;
    if (hook->prev) hook->prev->next = hook->next;
    else p->exit_hooks = hook->next;
    if (hook->next) hook->next->prev = hook->prev;
    free(hook);
}

uint64_t rt_add_exit_hook_pid(uint64_t target_pid, RtExitHookFn fn, void *ud) {
    if (!rt_engine || target_pid == 0) return 0;
    InstarProc *local_p = rt_lookup_local(v_pid_make(target_pid));
    if (local_p) {
        RtExitHook *h = rt_add_exit_hook(local_p, fn, ud);
        return h ? h->hook_id : 0;
    }
    int hw = rt_pid_home_worker(target_pid);
    if (hw < 0) {
        if (fn) fn(ud, v_pid_make(target_pid), VUNIT);
        return 0;
    }
    uint64_t hid = atomic_fetch_add_explicit(&rt_engine->next_hook_id, 1U, memory_order_relaxed) + 1U;
    RtEnvelope env = {
        .op = ENV_ADD_HOOK,
        .src_worker = rt_sched ? rt_sched->worker_id : 0,
        .target_pid = target_pid,
        .aux_u64 = hid,
        .val1 = { V_INT, .ptr = (void *)(uintptr_t)fn },
        .val2 = { V_INT, .ptr = ud },
    };
    rt_mesh_send((uint16_t)hw, &env);
    return hid;
}

void rt_remove_exit_hook_pid(uint64_t target_pid, uint64_t hook_id) {
    if (!rt_engine || target_pid == 0 || hook_id == 0) return;
    InstarProc *local_p = rt_lookup_local(v_pid_make(target_pid));
    if (local_p) {
        for (RtExitHook *h = local_p->exit_hooks; h; h = h->next) {
            if (h->hook_id == hook_id) {
                rt_remove_exit_hook(local_p, h);
                return;
            }
        }
        return;
    }
    int hw = rt_pid_home_worker(target_pid);
    if (hw >= 0) {
        RtEnvelope env = {
            .op = ENV_REM_HOOK,
            .src_worker = rt_sched ? rt_sched->worker_id : 0,
            .target_pid = target_pid,
            .aux_u64 = hook_id,
        };
        rt_mesh_send((uint16_t)hw, &env);
    }
}

// ---------------------------------------------------------------------------
// Process Termination & O(1) Slab Cleanup (runs on home_worker scheduler stack)
// ---------------------------------------------------------------------------
void rt_finish_exit(InstarProc *p) {
    RtSched *s = rt_sched;
    RtEngine *eng = rt_engine;
    if (!s || !eng || p->state == PROC_DEAD) return;
    p->state = PROC_DEAD;
    V reason = p->exit_reason;
    V exiting_pid = v_pid_make(p->packed_pid);

    rt_trace_emit(is_tag(reason, "Panic") ? "crash" : "exit", p->packed_pid, 0,
                  is_tag(reason, "Normal") ? "Normal" :
                  is_tag(reason, "Shutdown") ? "Shutdown" :
                  is_tag(reason, "Killed") ? "Killed" : name(reason));

    rt_timer_cancel(&p->timer);

    // Mark live_gen = 0 BEFORE propagating call/monitor/link completions so any
    // woken peer checking is_alive(p) immediately observes false across all cores!
    RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
    rt_slot_mark_dead(p);

    // Unlink from worker-local alive list
    if (p->home_attached) {
        if (p->alive_prev) p->alive_prev->alive_next = p->alive_next;
        else s->alive_head = p->alive_next;
        if (p->alive_next) p->alive_next->alive_prev = p->alive_prev;
        else s->alive_tail = p->alive_prev;
        p->alive_prev = p->alive_next = NULL;
        p->home_attached = false;
        atomic_fetch_sub_explicit(&s->live_count, 1, memory_order_relaxed);
    }

    // Detach active dirty FFI job if killed mid-blocking-call (prevents UAF)
    if (p->active_dirty) {
        rt_dirty_detach_proc(p);
    }
    if (p->active_net_wait) rt_netpoll_detach_proc(p);
    rt_release_on_exit(p);

    // Release any held or queued sliced-copy permit and outgoing stack root on p
    if (p->waiting_copy_ticket)
        rt_copy_ticket_abort_on_exit(p);
    if (p->holds_copy_slot)
        rt_copy_slot_release(p);
    if (p->outgoing_copy)
        rt_unlink_incoming_copy(p->outgoing_copy);

    // Detach any in-flight same-worker sliced copies targeting p->heap before heap teardown
    while (p->incoming_copies) {
        RtIncomingCopy *ic = p->incoming_copies;
        p->incoming_copies = ic->next;
        InstarProc *sender = ic->sender;
        if (sender && sender->outgoing_copy == ic)
            sender->outgoing_copy = NULL;
        ic->target = NULL;
        ic->sender = NULL;
        ic->root = VUNIT;
        ic->prev = ic->next = NULL;
        if (sender)
            rt_wake(sender);
    }

    // Run exit hooks FIRST (Registry auto-unregister, Table heir transfer / destroy,
    // OS subprocess auto-reap, copy wakes) BEFORE notifying call/monitor/link observers
    // on other cores so every observer sees owned resources already cleaned up!
    while (p->exit_hooks) {
        RtExitHook *h = p->exit_hooks;
        p->exit_hooks = h->next;
        if (p->exit_hooks) p->exit_hooks->prev = NULL;
        RtExitHookFn fn = h->fn;
        void *ud = h->ud;
        free(h);
        if (fn) fn(ud, exiting_pid, reason);
    }

    rt_calls_on_exit(p, reason);
    rt_monitors_and_links_on_exit(p, reason);

    // Clean up mailboxes, pending signals, and spawn args
    rt_mailbox_cleanup(p);
    if (st) {
        atomic_store_explicit(&st->max_heap_bytes, 0, memory_order_relaxed);
        atomic_store_explicit(&st->gen_mbox, rt_slot_pack_gc(p->gen, 0ULL), memory_order_relaxed);
        atomic_store_explicit(&st->gen_inflight, rt_slot_pack_gc(p->gen, 0ULL), memory_order_relaxed);
    }
    free(p->spawn_args);
    p->spawn_args = NULL;
    p->spawn_argc = 0;

    // Check root process exit BEFORE destroying p->heap (p->exit_reason lives in p->heap!)
    if (p->is_root) {
        s->root = NULL;
        if (is_tag(reason, "Normal")) {
            atomic_store_explicit(&eng->root_exit_code, 0, memory_order_release);
        } else {
            atomic_store_explicit(&eng->root_exit_code, 1, memory_order_release);
            if (panic_reason(reason)) {
                if (!p->panic_reported) report_panic(p, str(at(reason, 0)), "actor exit");
            } else if (!is_tag(reason, "Shutdown")) {
                fprintf(stderr, "instar: main exited abnormally: ");
                show(stderr, reason);
                fprintf(stderr, "\n");
            }
        }
        (void)atomic_fetch_or_explicit(&eng->worker_gate, RT_WGATE_SHUTDOWN_BIT, memory_order_acq_rel);
        atomic_store_explicit(&eng->shutting_down, true, memory_order_release);
        for (uint16_t k = 1; k < eng->worker_count; k++)
            rt_worker_wake(&eng->workers[k]);
    }

    p->exit_reason = VUNIT;
    if (p->heap) {
        bool shutting = atomic_load_explicit(&eng->shutting_down, memory_order_relaxed);
        if (!shutting && atomic_load_explicit(&s->live_count, memory_order_relaxed) > 0) {
            if (!lm_heap_destroy_step(p->heap, 2048U)) {
                *lm_heap_reap_next_ptr(p->heap) = s->reap_heaps;
                s->reap_heaps = p->heap;
            }
        } else {
            lm_heap_destroy(p->heap);
        }
        p->heap = NULL;
    }

    uint16_t creator_w = p->creator_worker;
    uint32_t local_idx = p->local_slot_id;
    void *sbase = p->stack_base;
    size_t ssize = p->stack_size;
    bool smmap = p->stack_is_mmap;
    free(p);

    atomic_fetch_sub_explicit(&eng->total_live_procs, 1, memory_order_acq_rel);
    atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_relaxed);

    if (creator_w == s->worker_id) {
        if (sbase)
            rt_stack_free_to_worker(s, sbase, ssize, smmap);
        rt_slot_recycle_local(s, local_idx);
    } else {
        RtEnvelope env = {
            .op = ENV_FREE_SLOT,
            .flags = smmap ? 1U : 0U,
            .src_worker = s->worker_id,
            .aux_u32 = (uint32_t)ssize,
            .aux_u64 = (uint64_t)local_idx,
            .transit_ptr = sbase,
        };
        rt_mesh_send(creator_w, &env);
    }
}

_Noreturn void rt_terminate_current(V reason) {
    RtSched *s = rt_sched;
    if (!s || !s->current) {
        if (panic_reason(reason)) report_panic(NULL, str(at(reason, 0)), "runtime");
        exit(is_tag(reason, "Normal") ? 0 : 1);
    }
    InstarProc *p = s->current;
    p->exit_reason = reason;
    p->state = PROC_EXITING;
    rt_switch_to_sched(p);
    abort();
}

bool rt_in_actor(void) {
    return rt_sched != NULL && rt_sched->current != NULL;
}

_Noreturn void rt_panic_at(const char *msg, const char *function) {
    InstarProc *p = rt_sched ? rt_sched->current : NULL;
    if (!msg) msg = "panic";
    report_panic(p, msg, function);
    if (!p) exit(1);
    p->panic_reported = true;
    // A full Fixed or Ring region could not hold the reason, and the message may live in one.
    char text[PANIC_C_REASON_LIMIT + 1];
    size_t length = strnlen(msg, PANIC_C_REASON_LIMIT);
    memcpy(text, msg, length);
    text[length] = 0;
    lm_drop_regions();
    rt_terminate_current(rt_exit_panic(text));
}

_Noreturn void rt_panic_value(V message, const char *function) {
    InstarProc *p = rt_sched ? rt_sched->current : NULL;
    report_panic(p, str(message), function);
    if (!p) exit(1);
    p->panic_reported = true;
    // Preserve the original reason for monitors and calls. The copy is a
    // no-op for persistent strings, and retains the blob for large strings.
    message = lm_copy_to_heap(p->heap, message);
    lm_drop_regions();
    LmFrame root = {lm_top, &message, 1};
    lm_top = &root;
    rt_terminate_current(tag("Panic", 1, &message));
}

_Noreturn void rt_panic(const char *msg) {
    rt_panic_at(msg, "runtime");
}

_Noreturn void rt_oom(void) {
    if (rt_sched && rt_sched->current) {
        InstarProc *p = rt_sched->current;
        p->max_heap_bytes = 0;
        RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
        if (st) atomic_store_explicit(&st->max_heap_bytes, 0, memory_order_relaxed);
    }
    rt_terminate_current(rt_exit_oom());
}

_Noreturn void rt_stop(void) {
    InstarProc *p = rt_sched ? rt_sched->current : NULL;
    if (p && p->max_heap_bytes > 0 && rt_proc_total_bytes(p) > p->max_heap_bytes) {
        if (rt_heap_over_limit(p)) rt_oom();
    }
    rt_terminate_current(rt_exit_normal());
}

_Noreturn void rt_stop_reason(V reason) {
    InstarProc *p = rt_sched ? rt_sched->current : NULL;
    if (p && p->max_heap_bytes > 0 && rt_proc_total_bytes(p) > p->max_heap_bytes &&
        !is_tag(reason, "OutOfMemory")) {
        RT_GC_PUSH(lf, &reason, 1);
        bool over = rt_heap_over_limit(p);
        RT_GC_POP(lf);
        if (over) rt_oom();
    }
    rt_terminate_current(reason);
}

_Noreturn void rt_stack_overflow(void) {
    instar_stack_low = 0;
    if (rt_sched && rt_sched->current) {
        InstarProc *p = rt_sched->current;
        p->max_heap_bytes = 0;
        RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
        if (st) atomic_store_explicit(&st->max_heap_bytes, 0, memory_order_relaxed);
    }
    rt_panic_at("stack too deep", "stack limit");
}

V rt_kill(V target_pid) {
    if (target_pid.kind != V_PID) return VUNIT;
    uint64_t packed = (uint64_t)target_pid.i;
    if (rt_sched && rt_sched->current && rt_sched->current->packed_pid == packed) {
        rt_terminate_current(rt_exit_killed());
    }
    if (!rt_pid_is_alive_raw(packed)) return VUNIT;
    // Route untrappable Killed through the per-pair SPSC signal lane so causal
    // ordering (e.g. monitor(p) followed immediately by kill(p)) is strictly FIFO.
    rt_deliver_exit_pid(packed, rt_exit_killed(), true, false, 0);
    return VUNIT;
}

V rt_exit(V target_pid, V reason) {
    if (target_pid.kind != V_PID) return VUNIT;
    uint64_t packed = (uint64_t)target_pid.i;
    if (rt_sched && rt_sched->current && rt_sched->current->packed_pid == packed) {
        rt_terminate_current(reason);
    }
    if (!rt_pid_is_alive_raw(packed)) return VUNIT;
    rt_deliver_exit_pid(packed, reason, false, false, 0);
    return VUNIT;
}
