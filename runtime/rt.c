#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define INSTAR_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define INSTAR_ASAN 1
#endif
#endif

#ifdef INSTAR_ASAN
#include <sanitizer/common_interface_defs.h>
static _Thread_local void *g_asan_sched_fake = NULL;
static _Thread_local const void *g_asan_sched_stack = NULL;
static _Thread_local size_t g_asan_sched_size = 0;
#endif

_Thread_local RtSched *rt_sched = NULL;
RtEngine *rt_engine = NULL;

int rt_worker_count(void) {
    return rt_engine ? (int)rt_engine->worker_count : 1;
}

int rt_current_worker_id(void) {
    return rt_sched ? (int)rt_sched->worker_id : 0;
}

// ---------------------------------------------------------------------------
// Worker-Local FIFO Run Queue & Coroutine Switch
// ---------------------------------------------------------------------------
void rt_attach_on_home(RtSched *w, InstarProc *p) {
    if (!w || !p || p->home_attached || p->state == PROC_DEAD || p->state == PROC_EXITING)
        return;
    p->home_attached = true;
    p->alive_prev = w->alive_tail;
    p->alive_next = NULL;
    if (w->alive_tail) w->alive_tail->alive_next = p;
    else w->alive_head = p;
    w->alive_tail = p;
    atomic_fetch_add_explicit(&w->live_count, 1, memory_order_relaxed);
    rt_enqueue(p);
}

void rt_enqueue(InstarProc *p) {
    RtSched *s = rt_sched;
    if (!s || !p || p->in_runq || p->state == PROC_DEAD || p->state == PROC_EXITING)
        return;
    if (!p->home_attached) {
        rt_attach_on_home(s, p);
        return;
    }
    if (atomic_load_explicit(&s->is_idle, memory_order_relaxed))
        atomic_store_explicit(&s->is_idle, false, memory_order_seq_cst);
    p->in_runq = true;
    p->rq_next = NULL;
    if (s->rq_tail) {
        s->rq_tail->rq_next = p;
        s->rq_tail = p;
    } else {
        s->rq_head = s->rq_tail = p;
    }
}

void rt_wake(InstarProc *p) {
    if (!p) return;
    if (p->state == PROC_WAITING || p->state == PROC_CALL_WAITING ||
        p->state == PROC_SLEEPING || p->state == PROC_DIRTY_WAITING ||
        p->state == PROC_COPY_WAITING || p->state == PROC_NET_WAITING) {
        rt_timer_cancel(&p->timer);
        p->state = PROC_RUNNABLE;
        rt_proc_publish_snap(p);
        rt_enqueue(p);
    }
}

void rt_flush_current_reductions(RtSched *s) {
    if (!s || !s->current) return;
    int32_t cur_red = instar_red;
    int32_t spent = s->slice_red_start - cur_red;
    if (spent > 0) {
        s->current->total_reductions += spent;
        atomic_fetch_add_explicit(&s->stat_reductions, spent, memory_order_relaxed);
    }
    s->slice_red_start = cur_red;
}

void rt_switch_to_sched(InstarProc *p) {
    RtSched *s = rt_sched;
    rt_flush_current_reductions(s);
    p->saved_lm_top = lm_top;
    p->saved_red = instar_red;
    rt_proc_publish_snap(p);
    s->current = NULL;
    lm_top = NULL;
    lm_heap_set_owner(p->heap, NULL);
    lm_set_heap(NULL);
    instar_stack_low = 0;
    atomic_fetch_add_explicit(&s->stat_switches, 1, memory_order_relaxed);
#ifdef INSTAR_ASAN
    void *fake = NULL;
    __sanitizer_start_switch_fiber(p->state == PROC_EXITING ? NULL : &fake,
                                   g_asan_sched_stack, g_asan_sched_size);
    instar_ctx_switch(&p->ctx, &s->ctx);
    __sanitizer_finish_switch_fiber(fake, NULL, NULL);
#else
    instar_ctx_switch(&p->ctx, &s->ctx);
#endif
}

void rt_switch_to_proc(RtSched *s, InstarProc *next) {
    s->slice_red_start = instar_red;
    lm_set_heap(next->heap);
    lm_heap_set_owner(next->heap, next);
    instar_stack_low = next->stack_low;
#ifdef INSTAR_ASAN
    const void *st_bot = (const void *)next->stack_low;
    size_t guard_size = next->stack_low - (uintptr_t)next->stack_base;
    size_t st_sz = next->stack_size - guard_size;
    __sanitizer_start_switch_fiber(&g_asan_sched_fake, st_bot, st_sz);
    instar_ctx_switch(&s->ctx, &next->ctx);
    __sanitizer_finish_switch_fiber(g_asan_sched_fake, NULL, NULL);
#else
    instar_ctx_switch(&s->ctx, &next->ctx);
#endif
}

// ---------------------------------------------------------------------------
// Actor Coroutine Entry Point & Preemptive Reduction Yield
// ---------------------------------------------------------------------------
static void rt_proc_entry(void *arg) {
#ifdef INSTAR_ASAN
    __sanitizer_finish_switch_fiber(NULL, &g_asan_sched_stack, &g_asan_sched_size);
#endif
    InstarProc *p = (InstarProc *)arg;
    rt_check_pending_exit();
    // What it was given to start with counts too.
    if (rt_heap_over_limit(p)) rt_oom();

    if (p->entry_is_closure) {
        (void)invoke(p->entry_closure, p->spawn_argc, p->spawn_args);
    } else if (p->entry_fn) {
        (void)p->entry_fn(NULL, p->spawn_args);
    }
    rt_terminate_current(rt_exit_normal());
}

void rt_ctx_init(InstarProc *p) {
    uintptr_t top = ((uintptr_t)p->stack_base + p->stack_size) & ~(uintptr_t)15;
    memset(&p->ctx, 0, sizeof(p->ctx));
#if defined(__aarch64__) || defined(_M_ARM64)
    p->ctx.sp = (uint64_t)top;
    p->ctx.fp = 0;
    p->ctx.lr = (uint64_t)(uintptr_t)instar_ctx_trampoline;
    p->ctx.x19 = (uint64_t)(uintptr_t)rt_proc_entry;
    p->ctx.x20 = (uint64_t)(uintptr_t)p;
#elif defined(__x86_64__)
    p->ctx.rsp = (uint64_t)top;
    p->ctx.rbp = 0;
    p->ctx.rip = (uint64_t)(uintptr_t)instar_ctx_trampoline;
    p->ctx.r12 = (uint64_t)(uintptr_t)rt_proc_entry;
    p->ctx.r13 = (uint64_t)(uintptr_t)p;
#endif
}

void rt_check_pending_exit(void) {
    RtSched *s = rt_sched;
    if (!s || !s->current) return;
    InstarProc *p = s->current;
    RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
    if (st && atomic_load_explicit(&st->async_kill, memory_order_relaxed))
        p->pending_kill = true;
    if (p->pending_kill) {
        p->pending_kill = false;
        rt_terminate_current(rt_exit_killed());
    }
    if (p->pending_fatal_exit) {
        p->pending_fatal_exit = false;
        V r = p->pending_fatal_reason;
        p->pending_fatal_reason = VUNIT;
        rt_terminate_current(r);
    }
}

static bool rt_yield_cooperative(bool resume_after_inbox) {
    RtSched *s = rt_sched;
    if (!s || !s->current) {
        instar_red = INSTAR_DEFAULT_REDUCTIONS;
        return true;
    }
    InstarProc *p = s->current;
    RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
    if (st && atomic_load_explicit(&st->async_kill, memory_order_relaxed))
        p->pending_kill = true;
    if (p->pending_kill || p->pending_fatal_exit)
        return false;

    p->total_yields++;
    atomic_fetch_add_explicit(&s->stat_yields, 1, memory_order_relaxed);
    rt_trace_emit("yield", p->packed_pid, 0, "");

    p->state = PROC_RUNNABLE;
    if (resume_after_inbox)
        s->inbox_resume = p;
    else
        rt_enqueue(p);
    rt_switch_to_sched(p);

    if (st && atomic_load_explicit(&st->async_kill, memory_order_relaxed))
        p->pending_kill = true;
    if (p->pending_kill || p->pending_fatal_exit)
        return false;
    return true;
}

bool rt_yield_cooperative_clean(void) {
    return rt_yield_cooperative(false);
}

void rt_yield_for_inbox(void) {
    // Charge each handoff against the current slice. Continuous traffic must
    // still let actors that are already runnable take their turn.
    const int32_t cost = 32;
    rt_check_pending_exit();
    instar_red -= cost;
    if (!rt_yield_cooperative(instar_red > 0))
        rt_check_pending_exit();
}

void rt_yield_slow(void) {
    RtSched *s = rt_sched;
    if (!s || !s->current) {
        instar_red = INSTAR_DEFAULT_REDUCTIONS;
        return;
    }
    rt_check_pending_exit();
    if (!rt_yield_cooperative_clean())
        rt_check_pending_exit();
}

// The end of a turn in compiled code, where everything the actor uses is rooted. Messages may have
// arrived meanwhile, and an actor that only computes has no other place to notice its limit.
void rt_next_turn(void) {
    rt_yield_slow();
    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    if (self && rt_heap_over_limit(self)) rt_oom();
}

// ---------------------------------------------------------------------------
// Multi-Worker Engine Lifecycle (rt_run / rt_run_with)
// ---------------------------------------------------------------------------
static uint8_t rt_ceil_log2_u16(uint16_t n) {
    uint8_t b = 0;
    while ((1U << b) < (uint32_t)n)
        b++;
    return b;
}

static int run_engine(InstarFn main_fn, const RtConfig *cfg, const char *name) {
    void *eng_mem = NULL;
    if (posix_memalign(&eng_mem, 64, sizeof(RtEngine)) != 0 || !eng_mem) {
        fprintf(stderr, "instar: out of memory allocating engine\n");
        return 1;
    }
    RtEngine *eng = (RtEngine *)eng_mem;
    memset(eng, 0, sizeof(*eng));

    RtConfig eff = cfg ? *cfg : (RtConfig){0};
    if (eff.actor_stack_bytes == 0) {
        const char *env_kb = getenv("INSTAR_STACK_KB");
        if (env_kb && atoi(env_kb) > 0) {
            eff.actor_stack_bytes = (size_t)atoi(env_kb) * 1024;
        } else {
            eff.actor_stack_bytes = INSTAR_DEFAULT_ACTOR_STACK;
        }
    }
    if (eff.main_stack_bytes == 0) eff.main_stack_bytes = INSTAR_DEFAULT_MAIN_STACK;
    if (eff.default_mailbox_limit == 0 && (!cfg || cfg->default_mailbox_limit == 0)) {
        eff.default_mailbox_limit = INSTAR_DEFAULT_MAILBOX_LIMIT;
    }
    if (eff.reductions_per_slice <= 0) eff.reductions_per_slice = INSTAR_DEFAULT_REDUCTIONS;

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int hw_cores = (ncpu > 0) ? (int)ncpu : 2;

    if (eff.workers <= 0) {
        if (eff.virtual_clock) {
            eff.workers = 1;
        } else {
            const char *env_w = getenv("INSTAR_WORKERS");
            if (env_w && atoi(env_w) > 0) {
                eff.workers = atoi(env_w);
            } else {
                eff.workers = hw_cores;
            }
        }
    }
    if (eff.workers < 1) eff.workers = 1;
    if (eff.workers > RT_MAX_WORKERS) eff.workers = RT_MAX_WORKERS;

    if (eff.dirty_workers <= 0) {
        int dw = hw_cores * 2;
        if (dw < 2) dw = 2;
        if (dw > 32) dw = 32;
        eff.dirty_workers = dw;
    }
    if (eff.dirty_queue_cap <= 0) eff.dirty_queue_cap = 1024;
    if (eff.max_inflight_copies <= 0) eff.max_inflight_copies = INSTAR_DEFAULT_MAX_INFLIGHT_COPIES;

    eng->cfg = eff;
    eng->worker_count = (uint16_t)eff.workers;
    eng->worker_bits = rt_ceil_log2_u16(eng->worker_count);
    eng->slot_idx_bits = (uint8_t)(24U - eng->worker_bits);
    eng->slot_idx_mask = (1U << eng->slot_idx_bits) - 1U;
    eng->use_vclock = eff.virtual_clock;
    atomic_init(&eng->vclock_ms, 0);
    atomic_init(&eng->metrics_pid, 0);
    atomic_init(&eng->running, true);
    atomic_init(&eng->shutting_down, false);
    atomic_init(&eng->root_exit_code, 0);
    atomic_init(&eng->worker_gate, 1U);
    atomic_init(&eng->shutdown_phase1_done, 0);
    atomic_init(&eng->shutdown_phase2_done, 0);
    atomic_init(&eng->total_live_procs, 0);
    atomic_init(&eng->activity_epoch, 0);
    atomic_init(&eng->next_hook_id, 0);
    atomic_init(&eng->trace_on, false);
    atomic_init(&eng->trace_busy, false);
    atomic_init(&eng->trace_buf, NULL);
    eng->retired_trace_bufs = NULL;
    atomic_init(&eng->trace_write_seq, 0);
    atomic_init(&eng->trace_base_seq, 0);

    rt_copy_gate_init(&eng->copy_gate, eff.max_inflight_copies);
    for (uint16_t i = 0; i < eng->worker_count; i++)
        rt_worker_init(eng, i);

    rt_engine = eng;
    rt_sched = &eng->workers[0];
    eng->started_ms = rt_now_ms();

    int page_cap = 64 / (int)eng->worker_count;
    if (page_cap < 8) page_cap = 8;
    lm_set_thread_page_cache_cap(page_cap);

    if (eff.trace_cap > 0) rt_trace_enable(true, eff.trace_cap);
    rt_dirty_init(eff.dirty_workers, eff.dirty_queue_cap);

    // Spawn root process running main_fn on Worker 0
    eng->workers[0].root = rt_spawn_internal(false, true, 0, eff.main_stack_bytes,
                                             eff.default_mailbox_limit, RT_OVERFLOW_REJECT, 0,
                                             LM_ALLOC_HEAP, 0, main_fn, false, VUNIT, 0, NULL, NULL, name);

    // Run Worker 0 scheduler loop on the calling thread
    rt_worker_loop(&eng->workers[0]);

    // Freeze started_workers count atomically and signal orderly shutdown across all active boxes
    (void)atomic_fetch_or_explicit(&eng->worker_gate, RT_WGATE_SHUTDOWN_BIT, memory_order_acq_rel);
    atomic_store_explicit(&eng->shutting_down, true, memory_order_release);
    for (uint16_t i = 1; i < eng->worker_count; i++) {
        if (atomic_load_explicit(&eng->workers[i].thread_state, memory_order_acquire) != WORKER_UNSTARTED)
            rt_worker_wake(&eng->workers[i]);
    }
    rt_worker_run_shutdown(&eng->workers[0]);

    for (uint16_t i = 1; i < eng->worker_count; i++) {
        uint8_t ts = atomic_load_explicit(&eng->workers[i].thread_state, memory_order_acquire);
        if (ts == WORKER_UNSTARTED)
            continue;
        while (ts == WORKER_STARTING) {
            sched_yield();
            ts = atomic_load_explicit(&eng->workers[i].thread_state, memory_order_acquire);
        }
        if (ts == WORKER_RUNNING)
            pthread_join(eng->workers[i].thread, NULL);
    }

    // All worker threads have joined; drain leftover cross-worker envelopes first
    // while subsystem state & all worker slot/stack pools are still intact.
    for (uint16_t i = 0; i < eng->worker_count; i++)
        rt_worker_drain_leftover_envelopes(&eng->workers[i]);
    rt_sys_cleanup_all();
    rt_dirty_shutdown();
    rt_sup_cleanup_all();
    for (uint16_t i = 0; i < eng->worker_count; i++)
        rt_data_cleanup_worker(&eng->workers[i]);
    for (uint16_t i = 0; i < eng->worker_count; i++)
        rt_worker_drain_leftover_envelopes(&eng->workers[i]);
    for (uint16_t i = 0; i < eng->worker_count; i++)
        rt_worker_destroy_pools(&eng->workers[i]);

    rt_copy_gate_destroy(&eng->copy_gate);
    free(atomic_load_explicit(&eng->trace_buf, memory_order_relaxed));
    while (eng->retired_trace_bufs) {
        RtTraceBuf *rn = eng->retired_trace_bufs->retired_next;
        free(eng->retired_trace_bufs);
        eng->retired_trace_bufs = rn;
    }
    lm_set_thread_page_cache_cap(64);

    int code = atomic_load_explicit(&eng->root_exit_code, memory_order_acquire);
    rt_sched = NULL;
    rt_engine = NULL;
    free(eng);
    return code;
}

int rt_run_with(InstarFn main_fn, const RtConfig *cfg) {
    return run_engine(main_fn, cfg, "main");
}

int rt_run_named(InstarFn main_fn, const char *name) {
    return run_engine(main_fn, NULL, name);
}

int rt_run(InstarFn main_fn) {
    return rt_run_named(main_fn, "main");
}
