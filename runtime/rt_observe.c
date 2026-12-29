#include "rt_internal.h"
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Lock-Free Bounded Trace Ring Buffer (Bundled RtTraceBuf, <= 4 Retired Max)
// ---------------------------------------------------------------------------
static inline void rt_trace_lock(RtEngine *eng) {
    while (atomic_exchange_explicit(&eng->trace_busy, true, memory_order_acquire))
        sched_yield();
}

static inline void rt_trace_unlock(RtEngine *eng) {
    atomic_store_explicit(&eng->trace_busy, false, memory_order_release);
}

static uint32_t rt_trace_round_alloc_cap(uint32_t cap) {
    uint32_t a = 4096U;
    while (a < cap && a < 65536U)
        a <<= 1U;
    return a;
}

void rt_trace_enable(bool on, int cap) {
    RtEngine *eng = rt_engine;
    if (!eng) return;
    rt_trace_lock(eng);
    if (!on) {
        atomic_store_explicit(&eng->trace_on, false, memory_order_release);
        uint64_t cur_w = atomic_load_explicit(&eng->trace_write_seq, memory_order_acquire);
        atomic_store_explicit(&eng->trace_base_seq, cur_w, memory_order_release);
        rt_trace_unlock(eng);
        return;
    }
    if (cap <= 0) cap = 4096;
    if (cap > 65536) cap = 65536;
    uint32_t lcap = (uint32_t)cap;
    RtTraceBuf *cur = atomic_load_explicit(&eng->trace_buf, memory_order_relaxed);
    if (cur && lcap <= cur->alloc_cap) {
        atomic_store_explicit(&cur->cap, lcap, memory_order_release);
        uint64_t cur_w = atomic_load_explicit(&eng->trace_write_seq, memory_order_acquire);
        atomic_store_explicit(&eng->trace_base_seq, cur_w, memory_order_release);
        atomic_store_explicit(&eng->trace_on, true, memory_order_release);
        rt_trace_unlock(eng);
        return;
    }
    uint32_t acap = rt_trace_round_alloc_cap(lcap);
    RtTraceBuf *nb = (RtTraceBuf *)calloc(1, sizeof(RtTraceBuf) + (size_t)acap * sizeof(RtTraceSlot));
    if (!nb) {
        rt_trace_unlock(eng);
        return;
    }
    nb->alloc_cap = acap;
    atomic_init(&nb->cap, lcap);
    nb->retired_next = NULL;
    if (cur) {
        cur->retired_next = eng->retired_trace_bufs;
        eng->retired_trace_bufs = cur;
    }
    uint64_t cur_w = atomic_load_explicit(&eng->trace_write_seq, memory_order_acquire);
    atomic_store_explicit(&eng->trace_base_seq, cur_w, memory_order_release);
    atomic_store_explicit(&eng->trace_buf, nb, memory_order_release);
    atomic_store_explicit(&eng->trace_on, true, memory_order_release);
    rt_trace_unlock(eng);
}

void rt_trace_emit(const char *kind, uint64_t pid, uint64_t target, const char *detail) {
    RtEngine *eng = rt_engine;
    if (!eng || !__builtin_expect(atomic_load_explicit(&eng->trace_on, memory_order_acquire), 0))
        return;
    RtTraceBuf *tb = atomic_load_explicit(&eng->trace_buf, memory_order_acquire);
    if (!tb || tb->alloc_cap == 0) return;

    uint64_t idx = atomic_fetch_add_explicit(&eng->trace_write_seq, 1U, memory_order_acq_rel);
    RtTraceSlot *sl = &tb->slots[idx & (tb->alloc_cap - 1U)];
    uint64_t stamp = (idx + 1U) * 2U;
    atomic_store_explicit(&sl->seq, stamp - 1U, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&sl->ts_ms, rt_now_ms(), memory_order_relaxed);
    atomic_store_explicit(&sl->kind, kind, memory_order_relaxed);
    atomic_store_explicit(&sl->pid, pid, memory_order_relaxed);
    atomic_store_explicit(&sl->target, target, memory_order_relaxed);
    atomic_store_explicit(&sl->detail, detail ? detail : "", memory_order_relaxed);
    atomic_store_explicit(&sl->seq, stamp, memory_order_release);
}

V rt_trace_drain(int64_t *dropped_out) {
    RtEngine *eng = rt_engine;
    RtTraceBuf *tb = eng ? atomic_load_explicit(&eng->trace_buf, memory_order_acquire) : NULL;
    uint32_t cap = tb ? atomic_load_explicit(&tb->cap, memory_order_acquire) : 0U;
    if (!eng || !tb || tb->alloc_cap == 0 || cap == 0) {
        if (dropped_out) *dropped_out = 0;
        return v_list(0, NULL);
    }
    if (cap > tb->alloc_cap) cap = tb->alloc_cap;
    uint64_t end_seq = atomic_load_explicit(&eng->trace_write_seq, memory_order_acquire);
    uint64_t base_seq = atomic_exchange_explicit(&eng->trace_base_seq, end_seq, memory_order_acq_rel);
    if (end_seq <= base_seq) {
        if (dropped_out) *dropped_out = 0;
        return v_list(0, NULL);
    }
    uint64_t total = end_seq - base_seq;
    uint64_t dropped = total > cap ? (total - cap) : 0;
    uint64_t start = total > cap ? (end_seq - cap) : base_seq;
    int cnt = (int)(end_seq - start);
    if (dropped_out) *dropped_out = (int64_t)dropped;

    V *items = cnt > 0 ? (V *)malloc((size_t)cnt * sizeof(V)) : NULL;
    rt_hold(free, items);
    const char *keys[5] = { "ts_ms", "kind", "pid", "target", "detail" };
    int out_i = 0;
    uint32_t mask = tb->alloc_cap - 1U;
    for (uint64_t s = start; s < end_seq; s++) {
        RtTraceSlot *sl = &tb->slots[s & mask];
        uint64_t want = (s + 1U) * 2U;
        uint64_t g1 = atomic_load_explicit(&sl->seq, memory_order_acquire);
        if (g1 != want) continue;
        int64_t ts = atomic_load_explicit(&sl->ts_ms, memory_order_relaxed);
        const char *kd = atomic_load_explicit(&sl->kind, memory_order_relaxed);
        uint64_t pid = atomic_load_explicit(&sl->pid, memory_order_relaxed);
        uint64_t tgt = atomic_load_explicit(&sl->target, memory_order_relaxed);
        const char *dt = atomic_load_explicit(&sl->detail, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        uint64_t g2 = atomic_load_explicit(&sl->seq, memory_order_relaxed);
        if (g2 != want) continue;
        V vals[5] = {
            vi(ts),
            vs(kd ? kd : ""),
            v_pid_make(pid),
            v_pid_make(tgt),
            vs(dt ? dt : ""),
        };
        items[out_i++] = v_record(5, keys, vals);
    }
    V out = v_list(out_i, items);
    rt_release();
    return out;
}

// ---------------------------------------------------------------------------
// Lock-Free Observability: sys::workers, sys::processes & sys::info
// ---------------------------------------------------------------------------
static const char *rt_state_name(RtProcState st) {
    switch (st) {
    case PROC_RUNNABLE: return "runnable";
    case PROC_RUNNING: return "running";
    case PROC_WAITING: return "waiting";
    case PROC_CALL_WAITING: return "call_waiting";
    case PROC_SLEEPING: return "sleeping";
    case PROC_DIRTY_WAITING: return "dirty_waiting";
    case PROC_NET_WAITING: return "net_waiting";
    case PROC_COPY_WAITING: return "copy_waiting";
    case PROC_EXITING: return "exiting";
    case PROC_DEAD: return "dead";
    }
    return "unknown";
}

V rt_sys_workers(void) {
    return vi(rt_worker_count());
}

V std_metrics_runtime_uptime_ms(int n, V *args) {
    (void)n;
    (void)args;
    return vi(rt_engine ? rt_now_ms() - rt_engine->started_ms : 0);
}

V std_metrics_registry_owner(int n, V *args) {
    (void)n;
    (void)args;
    uint64_t pid = atomic_load_explicit(&rt_engine->metrics_pid, memory_order_acquire);
    return pid && rt_slot_lookup_live(pid) ? rt_some(v_pid_make(pid)) : rt_none();
}

V std_metrics_claim_registry(int n, V *args) {
    (void)n;
    uint64_t seen = atomic_load_explicit(&rt_engine->metrics_pid, memory_order_acquire);
    do {
        if (seen && rt_slot_lookup_live(seen)) return v_pid_make(seen);
    } while (!atomic_compare_exchange_weak_explicit(&rt_engine->metrics_pid, &seen, (uint64_t)args[0].i,
                                                    memory_order_acq_rel, memory_order_acquire));
    return args[0];
}

V rt_sys_processes(void) {
    RtEngine *eng = rt_engine;
    if (!eng) return v_list(0, NULL);

    size_t cap = 64;
    int64_t est = atomic_load_explicit(&eng->total_live_procs, memory_order_relaxed);
    if (est > 0 && (size_t)est + 16U > cap)
        cap = (size_t)est + 16U;
    V *items = (V *)malloc(cap * sizeof(V));
    size_t count = 0;

    for (uint16_t cw = 0; cw < eng->worker_count; cw++) {
        uint32_t hw = atomic_load_explicit(&eng->workers[cw].slot_high_water, memory_order_acquire);
        for (uint32_t idx = 1; idx < hw; idx++) {
            RtSlot *st = rt_slot_lookup_raw(cw, idx);
            if (!st) continue;
            uint32_t lg = atomic_load_explicit(&st->live_gen, memory_order_acquire);
            if (lg == 0) continue;
            uint32_t slot24 = (eng->worker_bits ? ((uint32_t)cw << eng->slot_idx_bits) : 0U) | idx;
            if (count == cap) {
                cap *= 2U;
                items = (V *)realloc(items, cap * sizeof(V));
            }
            items[count++] = v_pid_make(rt_pack_pid(0, lg, slot24));
        }
    }
    rt_hold(free, items);
    V out = v_list((int)count, items);
    rt_release();
    return out;
}

V rt_sys_info(V pid) {
    if (!rt_engine || pid.kind != V_PID) return rt_none();
    uint64_t packed = (uint64_t)pid.i;
    uint32_t pid_gen = (uint32_t)((packed >> 24) & 0xFFFFFFU);
    RtSlot *st = rt_slot_lookup_live(packed);
    if (!st) return rt_none();

    int32_t state_i = PROC_RUNNABLE;
    int32_t pinned_v = 0;
    int64_t mbox_len = rt_slot_read_mbox(st, pid_gen);
    int64_t inflight_b = rt_slot_read_inflight(st, pid_gen);
    if (mbox_len < 0) mbox_len = 0;
    if (inflight_b < 0) inflight_b = 0;
    int64_t def_len = 0, ctrl_len = 0, reds = 0, yields = 0, heap_b = 0, links = 0, mons = 0;
    uint16_t hw_u16 = atomic_load_explicit(&st->home_worker, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&st->live_gen, memory_order_relaxed) != pid_gen)
        return rt_none();
    int64_t home_w = (int64_t)hw_u16;

    if (rt_sched && hw_u16 == rt_sched->worker_id) {
        rt_flush_current_reductions(rt_sched);
        InstarProc *p = st->proc;
        if (!p || p->state == PROC_DEAD || p->state == PROC_EXITING)
            return rt_none();
        state_i = (int32_t)p->state;
        pinned_v = p->pinned_versions;
        if (p->user_q.len > mbox_len) mbox_len = p->user_q.len;
        def_len = p->deferred_len;
        ctrl_len = p->ctrl_q.len;
        reds = p->total_reductions;
        yields = p->total_yields;
        heap_b = rt_proc_total_bytes(p) + inflight_b;
        links = p->link_count;
        mons = p->monitor_in_count + p->monitor_out_count;
    } else {
        for (;;) {
            uint64_t s1 = atomic_load_explicit(&st->snap_seq, memory_order_acquire);
            if (s1 & 1U) continue;
            state_i = atomic_load_explicit(&st->snap.state, memory_order_relaxed);
            pinned_v = atomic_load_explicit(&st->snap.pinned_versions, memory_order_relaxed);
            def_len = atomic_load_explicit(&st->snap.deferred_len, memory_order_relaxed);
            ctrl_len = atomic_load_explicit(&st->snap.ctrl_len, memory_order_relaxed);
            reds = atomic_load_explicit(&st->snap.reductions, memory_order_relaxed);
            yields = atomic_load_explicit(&st->snap.yields, memory_order_relaxed);
            heap_b = atomic_load_explicit(&st->snap.heap_bytes, memory_order_relaxed);
            links = atomic_load_explicit(&st->snap.links, memory_order_relaxed);
            mons = atomic_load_explicit(&st->snap.monitors, memory_order_relaxed);
            atomic_thread_fence(memory_order_acquire);
            uint64_t s2 = atomic_load_explicit(&st->snap_seq, memory_order_relaxed);
            if (s1 == s2) break;
        }
        if (atomic_load_explicit(&st->live_gen, memory_order_acquire) != pid_gen)
            return rt_none();
        if (state_i == PROC_DEAD || state_i == PROC_EXITING)
            return rt_none();
        heap_b += inflight_b;
    }

    const char *keys[12] = {
        "pid", "status", "worker", "mailbox_len", "deferred_len", "control_len",
        "reductions", "yields", "heap_bytes", "links", "monitors", "pinned_versions"
    };
    V vals[12] = {
        v_pid_make(packed),
        vs(rt_state_name((RtProcState)state_i)),
        vi(home_w),
        vi(mbox_len),
        vi(def_len),
        vi(ctrl_len),
        vi(reds),
        vi(yields),
        vi(heap_b),
        vi(links),
        vi(mons),
        vi(pinned_v),
    };
    return rt_some(v_record(12, keys, vals));
}

// ---------------------------------------------------------------------------
// Metrics Accessors (Aggregated Lock-Free Across All Worker Boxes)
// ---------------------------------------------------------------------------
int64_t rt_stat_yields(void) {
    if (!rt_engine) return 0;
    int64_t sum = 0;
    for (uint16_t i = 0; i < rt_engine->worker_count; i++)
        sum += atomic_load_explicit(&rt_engine->workers[i].stat_yields, memory_order_relaxed);
    return sum;
}

int64_t rt_stat_reductions(void) {
    if (!rt_engine) return 0;
    if (rt_sched) rt_flush_current_reductions(rt_sched);
    int64_t sum = 0;
    for (uint16_t i = 0; i < rt_engine->worker_count; i++)
        sum += atomic_load_explicit(&rt_engine->workers[i].stat_reductions, memory_order_acquire);
    return sum;
}

int64_t rt_stat_switches(void) {
    if (!rt_engine) return 0;
    int64_t sum = 0;
    for (uint16_t i = 0; i < rt_engine->worker_count; i++)
        sum += atomic_load_explicit(&rt_engine->workers[i].stat_switches, memory_order_relaxed);
    return sum;
}

int64_t rt_stat_live_procs(void) {
    return rt_engine ? atomic_load_explicit(&rt_engine->total_live_procs, memory_order_acquire) : 0;
}
