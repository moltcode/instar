#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Stack Pool (mmap + hardware guard page, O(1) per-worker reuse, bounded cap)
// ---------------------------------------------------------------------------
#define RT_STACK_POOL_MAX 256

static size_t rt_page_size(void) {
    static _Atomic size_t ps = 0;
    size_t v = atomic_load_explicit(&ps, memory_order_relaxed);
    if (v == 0) {
        long r = sysconf(_SC_PAGESIZE);
        v = (r > 0) ? (size_t)r : 4096;
        atomic_store_explicit(&ps, v, memory_order_relaxed);
    }
    return v;
}

static size_t rt_align_page(size_t n) {
    size_t ps = rt_page_size();
    return (n + ps - 1) & ~(ps - 1);
}

static void *rt_stack_alloc(size_t usable_bytes, size_t *out_total, bool *out_mmap) {
    RtSched *s = rt_sched;
    // Compact slab-packed stacks for high-density actor profiles (<= 8 KiB)
    if (s && usable_bytes <= 8192 && usable_bytes == s->cfg.actor_stack_bytes) {
        size_t slot_sz = (usable_bytes + 15) & ~(size_t)15;
        if (slot_sz < 2048) slot_sz = 2048;
        if (s->compact_free_len == 0) {
            size_t chunk_sz = 2 * 1024 * 1024;
            void *chunk = mmap(NULL, chunk_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (chunk == MAP_FAILED) { *out_total = 0; *out_mmap = false; return NULL; }
            if (s->slab_chunk_count == s->slab_chunk_cap) {
                int ncap = s->slab_chunk_cap ? s->slab_chunk_cap * 2 : 16;
                s->slab_chunks = (void **)realloc(s->slab_chunks, (size_t)ncap * sizeof(void *));
                s->slab_chunk_cap = ncap;
            }
            s->slab_chunks[s->slab_chunk_count++] = chunk;
            s->slab_chunk_bytes = chunk_sz;
            int count = (int)(chunk_sz / slot_sz);
            if (s->compact_free_len + count > s->compact_free_cap) {
                int ncap = s->compact_free_cap ? s->compact_free_cap * 2 : count;
                while (ncap < s->compact_free_len + count) ncap *= 2;
                s->compact_free = (void **)realloc(s->compact_free, (size_t)ncap * sizeof(void *));
                s->compact_free_cap = ncap;
            }
            for (int i = count - 1; i >= 0; i--) {
                s->compact_free[s->compact_free_len++] = (char *)chunk + (size_t)i * slot_sz;
            }
        }
        *out_total = slot_sz;
        *out_mmap = false; // slab-owned by creator_worker, returned via ENV_FREE_SLOT
        return s->compact_free[--s->compact_free_len];
    }

    size_t ps = rt_page_size();
    size_t aligned = rt_align_page(usable_bytes < ps ? ps : usable_bytes);
    size_t total = aligned + ps; // 1 guard page at bottom

    if (s && aligned == rt_align_page(s->cfg.actor_stack_bytes) && s->stack_pool_len > 0) {
        *out_total = total;
        *out_mmap = true;
        return s->stack_pool[--s->stack_pool_len];
    }

    void *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) {
        *out_total = 0;
        *out_mmap = false;
        return NULL;
    }
    mprotect(mem, ps, PROT_NONE);
    *out_total = total;
    *out_mmap = true;
    return mem;
}

#if defined(__SANITIZE_ADDRESS__)
#define INSTAR_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define INSTAR_HAS_ASAN 1
#endif
#endif

#ifdef INSTAR_HAS_ASAN
void __asan_unpoison_memory_region(void const volatile *addr, size_t size);
static void rt_asan_unpoison_stack(void *base, size_t total, bool is_mmap) {
    if (is_mmap) {
        size_t ps = rt_page_size();
        if (total > ps) __asan_unpoison_memory_region((char *)base + ps, total - ps);
    } else {
        __asan_unpoison_memory_region(base, total);
    }
}
#else
static void rt_asan_unpoison_stack(void *base, size_t total, bool is_mmap) {
    (void)base; (void)total; (void)is_mmap;
}
#endif

void rt_stack_free_to_worker(RtSched *s, void *base, size_t total, bool is_mmap) {
    if (!base) return;
    rt_asan_unpoison_stack(base, total, is_mmap);
    bool shutting = !s || atomic_load_explicit(&s->engine->shutting_down, memory_order_relaxed);
    if (!is_mmap) {
        if (s && !shutting) {
            if (s->compact_free_len == s->compact_free_cap) {
                int ncap = s->compact_free_cap ? s->compact_free_cap * 2 : 256;
                s->compact_free = (void **)realloc(s->compact_free, (size_t)ncap * sizeof(void *));
                s->compact_free_cap = ncap;
            }
            s->compact_free[s->compact_free_len++] = base;
        }
        return;
    }
    int pool_cap = s ? (RT_STACK_POOL_MAX / (int)s->engine->worker_count) : 16;
    if (pool_cap < 16) pool_cap = 16;
    size_t ps = rt_page_size();
    size_t actor_total = s ? (rt_align_page(s->cfg.actor_stack_bytes) + ps) : 0;
    if (s && !shutting && total == actor_total && s->stack_pool_len < pool_cap) {
        if (s->stack_pool_len == s->stack_pool_cap) {
            int ncap = s->stack_pool_cap ? s->stack_pool_cap * 2 : 32;
            if (ncap > pool_cap) ncap = pool_cap;
            s->stack_pool = (void **)realloc(s->stack_pool, (size_t)ncap * sizeof(void *));
            s->stack_pool_cap = ncap;
        }
        s->stack_pool[s->stack_pool_len++] = base;
        return;
    }
    munmap(base, total);
}

void rt_stack_cleanup(RtSched *s) {
    for (int i = 0; i < s->stack_pool_len; i++) {
        size_t total = rt_align_page(s->cfg.actor_stack_bytes) + rt_page_size();
        munmap(s->stack_pool[i], total);
    }
    free(s->stack_pool);
    for (int i = 0; i < s->slab_chunk_count; i++) {
        munmap(s->slab_chunks[i], s->slab_chunk_bytes);
    }
    free(s->slab_chunks);
    free(s->compact_free);
}

// ---------------------------------------------------------------------------
// Pointer-Stable 2-Level Chunked Process Slot Table & Packed PIDs
// ---------------------------------------------------------------------------
uint64_t rt_pack_pid(uint16_t node, uint32_t gen, uint32_t slot24) {
    return ((uint64_t)node << 48) | ((uint64_t)(gen & 0xFFFFFFU) << 24) | (uint64_t)(slot24 & 0xFFFFFFU);
}

RtSlot *rt_slot_lookup_raw(uint16_t creator_w, uint32_t local_idx) {
    RtEngine *eng = rt_engine;
    if (!eng || creator_w >= eng->worker_count || local_idx == 0 || local_idx > eng->slot_idx_mask)
        return NULL;
    RtSched *cw = &eng->workers[creator_w];
    uint32_t l1 = (local_idx >> 16) & 0xFFU;
    uint32_t l2 = (local_idx >> 8) & 0xFFU;
    uint32_t off = local_idx & 0xFFU;
    RtSlotL2 *t2 = atomic_load_explicit(&cw->slot_l1[l1], memory_order_acquire);
    if (!t2) return NULL;
    RtSlot *chunk = atomic_load_explicit(&t2->chunks[l2], memory_order_acquire);
    if (!chunk) return NULL;
    return &chunk[off];
}

RtSlot *rt_slot_lookup_any(uint64_t packed_pid) {
    RtEngine *eng = rt_engine;
    if (!eng || packed_pid == 0) return NULL;
    uint16_t node = (uint16_t)((packed_pid >> 48) & 0xFFFFU);
    if (node != 0) return NULL;
    uint32_t gen = (uint32_t)((packed_pid >> 24) & 0xFFFFFFU);
    uint32_t slot24 = (uint32_t)(packed_pid & 0xFFFFFFU);
    if (gen == 0 || slot24 == 0) return NULL;
    uint16_t creator_w = eng->worker_bits ? (uint16_t)(slot24 >> eng->slot_idx_bits) : 0;
    uint32_t local_idx = slot24 & eng->slot_idx_mask;
    return rt_slot_lookup_raw(creator_w, local_idx);
}

RtSlot *rt_slot_lookup_live(uint64_t packed_pid) {
    RtSlot *st = rt_slot_lookup_any(packed_pid);
    if (!st) return NULL;
    uint32_t gen = rt_pid_gen24(packed_pid);
    if (atomic_load_explicit(&st->live_gen, memory_order_acquire) != gen)
        return NULL;
    return st;
}

bool rt_pid_is_alive_raw(uint64_t packed_pid) {
    return rt_slot_lookup_live(packed_pid) != NULL;
}

int rt_pid_home_worker(uint64_t packed_pid) {
    RtSlot *st = rt_slot_lookup_live(packed_pid);
    if (!st) return -1;
    uint16_t hw = atomic_load_explicit(&st->home_worker, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&st->live_gen, memory_order_relaxed) != rt_pid_gen24(packed_pid))
        return -1;
    return (int)hw;
}

InstarProc *rt_lookup_local(V pid) {
    if (!rt_sched || pid.kind != V_PID) return NULL;
    uint64_t packed = (uint64_t)pid.i;
    RtSlot *st = rt_slot_lookup_live(packed);
    if (!st || atomic_load_explicit(&st->home_worker, memory_order_relaxed) != rt_sched->worker_id)
        return NULL;
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&st->live_gen, memory_order_relaxed) != rt_pid_gen24(packed))
        return NULL;
    InstarProc *p = st->proc;
    if (!p || p->state == PROC_DEAD || p->state == PROC_EXITING) return NULL;
    return p;
}

void rt_proc_publish_snap(InstarProc *p) {
    if (!p) return;
    RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
    if (!st) return;

    int64_t unchg = atomic_exchange_explicit(&st->uncharge_bytes, 0, memory_order_relaxed);
    if (unchg != 0) {
        p->heap_bytes -= unchg;
        if (p->heap_bytes < 0) p->heap_bytes = 0;
    }
    int64_t total_bytes = rt_proc_total_bytes(p);

    uint64_t seq = atomic_load_explicit(&st->snap_seq, memory_order_relaxed);
    atomic_store_explicit(&st->snap_seq, seq + 1U, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&st->snap.state, (int32_t)p->state, memory_order_relaxed);
    atomic_store_explicit(&st->snap.pinned_versions, (int32_t)p->pinned_versions, memory_order_relaxed);
    atomic_store_explicit(&st->snap.deferred_len, p->deferred_len, memory_order_relaxed);
    atomic_store_explicit(&st->snap.ctrl_len, p->ctrl_q.len, memory_order_relaxed);
    atomic_store_explicit(&st->snap.reductions, p->total_reductions, memory_order_relaxed);
    atomic_store_explicit(&st->snap.yields, p->total_yields, memory_order_relaxed);
    atomic_store_explicit(&st->snap.heap_bytes, total_bytes, memory_order_relaxed);
    atomic_store_explicit(&st->snap.links, p->link_count, memory_order_relaxed);
    atomic_store_explicit(&st->snap.monitors, p->monitor_in_count + p->monitor_out_count, memory_order_relaxed);
    atomic_store_explicit(&st->snap_seq, seq + 2U, memory_order_release);
}

static RtSlot *rt_slot_alloc(RtSched *s, InstarProc *p) {
    RtEngine *eng = s->engine;
    if (s->free_head == 0) {
        uint32_t cur_hw = atomic_load_explicit(&s->slot_high_water, memory_order_relaxed);
        uint32_t chunk_idx = cur_hw >> RT_SLOT_CHUNK_SHIFT;
        uint32_t base = chunk_idx << RT_SLOT_CHUNK_SHIFT;
        if (base >= eng->slot_idx_mask)
            return NULL;
        uint32_t l1 = (chunk_idx >> 8) & 0xFFU;
        uint32_t l2 = chunk_idx & 0xFFU;
        RtSlotL2 *t2 = atomic_load_explicit(&s->slot_l1[l1], memory_order_relaxed);
        if (!t2) {
            t2 = (RtSlotL2 *)calloc(1, sizeof(RtSlotL2));
            if (!t2) return NULL;
            atomic_store_explicit(&s->slot_l1[l1], t2, memory_order_release);
        }
        RtSlot *chunk = (RtSlot *)calloc(RT_SLOT_CHUNK_SIZE, sizeof(RtSlot));
        if (!chunk) return NULL;
        uint32_t start = (chunk_idx == 0) ? 1U : 0U;
        uint32_t limit = RT_SLOT_CHUNK_SIZE;
        if (base + limit - 1U > eng->slot_idx_mask)
            limit = eng->slot_idx_mask - base + 1U;
        for (uint32_t i = start; i < limit; i++) {
            chunk[i].gen = 1U;
            chunk[i].next_free = (i + 1U < limit) ? (base + i + 1U) : 0U;
        }
        atomic_store_explicit(&t2->chunks[l2], chunk, memory_order_release);
        atomic_store_explicit(&s->slot_high_water, base + limit, memory_order_release);
        s->free_head = base + start;
    }
    uint32_t local_idx = s->free_head;
    RtSlot *st = rt_slot_lookup_raw(s->worker_id, local_idx);
    s->free_head = st->next_free;

    p->creator_worker = s->worker_id;
    p->local_slot_id = local_idx;
    p->gen = st->gen;
    uint32_t slot24 = (eng->worker_bits ? ((uint32_t)s->worker_id << eng->slot_idx_bits) : 0U) | local_idx;
    p->packed_pid = rt_pack_pid(0, p->gen, slot24);
    return st;
}

void rt_slot_mark_dead(InstarProc *p) {
    if (!p) return;
    RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
    if (!st) return;
    atomic_store_explicit(&st->live_gen, 0U, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    st->proc = NULL;
}

void rt_slot_recycle_local(RtSched *creator_w, uint32_t local_idx) {
    if (!creator_w || local_idx == 0) return;
    RtSlot *st = rt_slot_lookup_raw(creator_w->worker_id, local_idx);
    if (!st) return;
    // PIDs can outlive their actors indefinitely. Leave exhausted slots dead.
    if (st->gen == RT_PID_GEN_MAX) return;
    st->gen++;
    st->next_free = creator_w->free_head;
    creator_w->free_head = local_idx;
}

static InstarProc *rt_spawn_internal_mon(bool link, bool is_root, int target_worker_hint,
                                       size_t stack_bytes, int64_t mailbox_limit, RtOverflowMode overflow,
                                       int64_t max_heap_bytes, int alloc_policy, int64_t alloc_cap,
                                       InstarFn body, bool is_closure, V closure_fn, int n, V *args,
                                       RtMonitor *pre_mon, uint64_t *packed_pid_out, const char *entry_name) {
    RtSched *s = rt_sched;
    RtEngine *eng = rt_engine;
    if (!s || !eng) rt_panic("spawn called outside rt_run");

    uint16_t home_w = 0;
    bool in_shutdown = atomic_load_explicit(&eng->shutting_down, memory_order_acquire) ||
                       (atomic_load_explicit(&eng->worker_gate, memory_order_acquire) & RT_WGATE_SHUTDOWN_BIT) != 0;
    if (is_root) {
        home_w = 0;
    } else if (in_shutdown) {
        home_w = s->worker_id;
    } else if (target_worker_hint >= 0) {
        home_w = (uint16_t)(target_worker_hint % (int)eng->worker_count);
    } else if (eng->worker_count > 1) {
        home_w = (uint16_t)((++s->rr_cursor) % eng->worker_count);
    }

    InstarProc *p = (InstarProc *)calloc(1, sizeof(InstarProc));
    if (!p) rt_panic("out of memory allocating process control block");

    size_t total_stack = 0;
    bool is_mmap = false;
    p->stack_base = rt_stack_alloc(stack_bytes, &total_stack, &is_mmap);
    if (!p->stack_base) {
        free(p);
        rt_panic("out of memory allocating actor stack");
    }
    p->stack_size = total_stack;
    p->stack_is_mmap = is_mmap;
    p->stack_low = (uintptr_t)p->stack_base + (is_mmap ? rt_page_size() : 0);

    RtSlot *st = rt_slot_alloc(s, p);
    if (!st) {
        rt_stack_free_to_worker(s, p->stack_base, p->stack_size, p->stack_is_mmap);
        free(p);
        rt_panic("process table limit exceeded");
    }

    p->home_worker = home_w;
    p->state = PROC_RUNNABLE;
    p->is_root = is_root;
    p->home_attached = false;
    p->entry_fn = body;
    p->entry_name = entry_name;
    p->entry_is_closure = is_closure;
    p->heap = lm_heap_new(alloc_policy, max_heap_bytes);
    lm_heap_set_policy(p->heap, alloc_policy, alloc_cap);
    p->entry_closure = is_closure ? lm_copy_to_heap(p->heap, closure_fn) : VUNIT;
    p->mailbox_limit = mailbox_limit;
    p->overflow = overflow;
    p->max_heap_bytes = max_heap_bytes;
    p->timer.proc = p;
    p->timer.heap_idx = -1;
    p->timer.active = false;
    p->trap_tagger = VUNIT;
    p->pending_fatal_reason = VUNIT;
    p->exit_reason = VUNIT;

    if (n > 0 && args) {
        p->spawn_args = (V *)malloc((size_t)n * sizeof(V));
        for (int i = 0; i < n; i++)
            p->spawn_args[i] = lm_copy_to_heap(p->heap, args[i]);
        p->spawn_argc = n;
    }
    p->heap_bytes = lm_heap_live_bytes(p->heap);

    // Establish bidirectional link / monitor atomically BEFORE child is published to home_worker
    if (link && s->current) {
        rt_link_add_local(s->current, p->packed_pid);
        rt_link_add_local(p, s->current->packed_pid);
        rt_proc_publish_snap(s->current);
    }
    if (pre_mon && s->current) {
        pre_mon->target_pid = p->packed_pid;
        RtMonInNode *mn = (RtMonInNode *)malloc(sizeof(RtMonInNode));
        mn->watcher_pid = s->current->packed_pid;
        mn->mon_id = pre_mon->id;
        mn->prev = NULL;
        mn->next = p->monitors_in;
        if (p->monitors_in) p->monitors_in->prev = mn;
        p->monitors_in = mn;
        p->monitor_in_count++;
        rt_proc_publish_snap(s->current);
    }

    rt_ctx_init(p);

    // Ensure remote target worker is actually running before publishing home_worker/live_gen;
    // if shutdown froze worker_gate after PCB/arg allocation, fall back locally so no live PID
    // can ever point to a WORKER_UNSTARTED box.
    if (home_w != s->worker_id && !rt_worker_ensure_started(eng, home_w)) {
        home_w = s->worker_id;
        p->home_worker = home_w;
    }

    // Publish slot snapshot & live_gen BEFORE dispatching to home_worker
    st->proc = p;
    atomic_store_explicit(&st->home_worker, home_w, memory_order_relaxed);
    atomic_store_explicit(&st->overflow, (uint8_t)overflow, memory_order_relaxed);
    atomic_store_explicit(&st->mbox_limit, mailbox_limit, memory_order_relaxed);
    atomic_store_explicit(&st->async_kill, 0, memory_order_relaxed);
    atomic_store_explicit(&st->gen_mbox, rt_slot_pack_gc(p->gen, 0ULL), memory_order_release);
    atomic_store_explicit(&st->gen_inflight, rt_slot_pack_gc(p->gen, 0ULL), memory_order_release);
    atomic_store_explicit(&st->uncharge_bytes, 0, memory_order_relaxed);
    atomic_store_explicit(&st->max_heap_bytes, max_heap_bytes, memory_order_relaxed);
    atomic_store_explicit(&st->table_bytes, 0, memory_order_relaxed);
    rt_proc_publish_snap(p);

    atomic_fetch_add_explicit(&eng->total_live_procs, 1, memory_order_acq_rel);
    atomic_fetch_add_explicit(&eng->activity_epoch, 1U, memory_order_relaxed);
    uint64_t child_packed = p->packed_pid;
    uint64_t parent_packed = s->current ? s->current->packed_pid : 0;
    if (packed_pid_out)
        *packed_pid_out = child_packed;
    atomic_store_explicit(&st->live_gen, p->gen, memory_order_release);

    if (home_w == s->worker_id) {
        rt_attach_on_home(s, p);
    } else {
        // Hand off exclusive ownership of p to home_w via lock-free SPSC ring!
        RtEnvelope env = {
            .op = ENV_SPAWN,
            .src_worker = s->worker_id,
            .target_pid = child_packed,
        };
        rt_mesh_send(home_w, &env);
    }

    rt_trace_emit("spawn", parent_packed, child_packed, "");
    return (home_w == s->worker_id) ? p : NULL;
}

InstarProc *rt_spawn_internal(bool link, bool is_root, int target_worker_hint,
                            size_t stack_bytes, int64_t mailbox_limit, RtOverflowMode overflow,
                            int64_t max_heap_bytes, int alloc_policy, int64_t alloc_cap,
                            InstarFn body, bool is_closure, V closure_fn, int n, V *args,
                            uint64_t *packed_pid_out, const char *entry_name) {
    return rt_spawn_internal_mon(link, is_root, target_worker_hint, stack_bytes,
                                 mailbox_limit, overflow, max_heap_bytes, alloc_policy, alloc_cap,
                                 body, is_closure, closure_fn, n, args, NULL, packed_pid_out, entry_name);
}

V rt_spawn_monitored(InstarFn body, int n, V *args, V tagger_fn, V *mon_ref_out) {
    RtSched *s = rt_sched;
    if (!s || !s->current) rt_panic("spawn_monitored called outside actor");
    uintptr_t mon_packed = 0;
    RtMonitor *m = rt_mon_alloc_for_watcher(s->current, tagger_fn, &mon_packed);
    uint64_t child_packed = 0;
    (void)rt_spawn_internal_mon(false, false, -1, s->cfg.actor_stack_bytes,
                                s->cfg.default_mailbox_limit, RT_OVERFLOW_REJECT, 0,
                                LM_ALLOC_HEAP, 0, body, false, VUNIT, n, args, m, &child_packed, NULL);
    if (mon_ref_out)
        *mon_ref_out = v_resource(RT_RES_MONITOR, (void *)mon_packed);
    return v_pid_make(child_packed);
}

V rt_spawn_named(bool link, InstarFn body, const char *name, int n, V *args) {
    RtSched *s = rt_sched;
    if (!s) rt_panic("spawn called outside rt_run");
    uint64_t packed = 0;
    (void)rt_spawn_internal(link, false, -1, s->cfg.actor_stack_bytes,
                            s->cfg.default_mailbox_limit, RT_OVERFLOW_REJECT, 0,
                            LM_ALLOC_HEAP, 0, body, false, VUNIT, n, args, &packed, name);
    return v_pid_make(packed);
}

V rt_spawn(bool link, InstarFn body, int n, V *args) {
    return rt_spawn_named(link, body, NULL, n, args);
}

V rt_spawn_on_self(bool link, InstarFn body, int n, V *args) {
    RtSched *s = rt_sched;
    if (!s) rt_panic("spawn called outside rt_run");
    uint64_t packed = 0;
    (void)rt_spawn_internal(link, false, (int)s->worker_id, s->cfg.actor_stack_bytes,
                            s->cfg.default_mailbox_limit, RT_OVERFLOW_REJECT, 0,
                            LM_ALLOC_HEAP, 0, body, false, VUNIT, n, args, &packed, NULL);
    return v_pid_make(packed);
}

V rt_spawn_with_named(bool link, V opts, InstarFn body, const char *name, int n, V *args) {
    RtSched *s = rt_sched;
    if (!s) rt_panic("spawn_with called outside rt_run");
    int64_t mlimit = s->cfg.default_mailbox_limit;
    RtOverflowMode ov = RT_OVERFLOW_REJECT;
    int64_t max_heap = 0;
    int alloc_policy = LM_ALLOC_HEAP;
    int64_t alloc_cap = 0;
    int worker_hint = -1;

    if (opts.kind == V_RECORD) {
        V v_lim = opt_field(opts, "mailbox_limit");
        if (is_tag(v_lim, "Some") && size(v_lim) >= 1) mlimit = at(v_lim, 0).i;
        else if (is_tag(v_lim, "None")) mlimit = 0;

        V v_ov = opt_field(opts, "overflow");
        if (v_ov.kind == V_TAG) {
            if (is_tag(v_ov, "Reject")) ov = RT_OVERFLOW_REJECT;
            else if (is_tag(v_ov, "DropOldest")) ov = RT_OVERFLOW_DROP_OLDEST;
            else if (is_tag(v_ov, "KillActor")) ov = RT_OVERFLOW_KILL_ACTOR;
            else if (is_tag(v_ov, "Unbounded")) { ov = RT_OVERFLOW_UNBOUNDED; mlimit = 0; }
        }

        V v_heap = opt_field(opts, "max_heap_bytes");
        if (is_tag(v_heap, "Some") && size(v_heap) >= 1) max_heap = at(v_heap, 0).i;

        V v_alloc = opt_field(opts, "allocator");
        if (is_tag(v_alloc, "Some") && size(v_alloc) >= 1) {
            alloc_policy = lm_parse_allocator(at(v_alloc, 0), &alloc_cap);
        }

        V v_wrk = opt_field(opts, "worker");
        if (is_tag(v_wrk, "Some") && size(v_wrk) >= 1) {
            int wc = (int)s->engine->worker_count;
            int64_t raw = at(v_wrk, 0).i;
            int64_t rem = raw % (int64_t)wc;
            if (rem < 0) rem += wc;
            worker_hint = (int)rem;
        }
    }

    uint64_t packed = 0;
    (void)rt_spawn_internal(link, false, worker_hint, s->cfg.actor_stack_bytes,
                            mlimit, ov, max_heap, alloc_policy, alloc_cap,
                            body, false, VUNIT, n, args, &packed, name);
    return v_pid_make(packed);
}

V rt_spawn_with(bool link, V opts, InstarFn body, int n, V *args) {
    return rt_spawn_with_named(link, opts, body, NULL, n, args);
}

void rt_args_taken(const V *args) {
    InstarProc *p = rt_sched ? rt_sched->current : NULL;
    if (!p || args != p->spawn_args) return;
    free(p->spawn_args);
    p->spawn_args = NULL;
    p->spawn_argc = 0;
}

V rt_self(void) {
    if (!rt_sched || !rt_sched->current) rt_panic("self() called outside actor");
    return v_pid_make(rt_sched->current->packed_pid);
}

V rt_any(V pid) {
    return pid;
}

V rt_is_alive(V target_pid) {
    if (target_pid.kind != V_PID) return vb(false);
    return vb(rt_pid_is_alive_raw((uint64_t)target_pid.i));
}

int64_t rt_proc_sync_table_bytes(InstarProc *p) {
    if (!p) return 0;
    RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
    int64_t tb = st ? atomic_load_explicit(&st->table_bytes, memory_order_acquire) : 0;
    if (tb < 0) tb = 0;
    if (tb != p->synced_table_bytes) {
        if (p->heap) lm_heap_count_outside(p->heap, tb - p->synced_table_bytes);
        p->synced_table_bytes = tb;
    }
    return tb;
}

int64_t rt_proc_total_bytes(InstarProc *p) {
    if (!p) return 0;
    return p->heap_bytes + rt_proc_sync_table_bytes(p);
}

void rt_notify_limit_pid(uint64_t packed_pid) {
    if (packed_pid == 0 || !rt_sched) return;
    InstarProc *local_p = rt_lookup_local(v_pid_make(packed_pid));
    if (local_p) {
        if (local_p->max_heap_bytes > 0) {
            int64_t total = rt_proc_total_bytes(local_p);
            if (local_p->heap) lm_heap_charged(local_p->heap);
            if (total > local_p->max_heap_bytes &&
                (local_p->state == PROC_WAITING || local_p->state == PROC_SLEEPING ||
                 local_p->state == PROC_CALL_WAITING)) {
                rt_wake(local_p);
            }
        }
        return;
    }
    int hw = rt_pid_home_worker(packed_pid);
    if (hw < 0) return;
    RtEnvelope env = {
        .op = ENV_CHECK_LIMIT,
        .src_worker = rt_sched->worker_id,
        .target_pid = packed_pid,
    };
    rt_mesh_send((uint16_t)hw, &env);
}

static void rt_charge_proc_bytes(InstarProc *p, int64_t delta) {
    if (p->state == PROC_EXITING || p->state == PROC_DEAD) return;
    p->heap_bytes += delta;
    if (p->heap_bytes < 0) p->heap_bytes = 0;
    if (p->max_heap_bytes <= 0) return;
    // Judge the limit at safe polls where collecting is safe; only end at once for a single
    // allocation larger than the whole limit (which can never fit) or an unpolled runaway loop.
    if (delta > 0) {
        int64_t hard = p->max_heap_bytes <= INT64_MAX / 4 ? p->max_heap_bytes * 4 : INT64_MAX;
        if (delta > p->max_heap_bytes || rt_proc_total_bytes(p) > hard) {
            // Clear limit BEFORE allocating ExitReason::OutOfMemory to avoid recursion!
            p->max_heap_bytes = 0;
            RtSlot *st = rt_slot_lookup_raw(p->creator_worker, p->local_slot_id);
            if (st) atomic_store_explicit(&st->max_heap_bytes, 0, memory_order_relaxed);
            rt_terminate_current(rt_exit_oom());
        }
    }
    lm_heap_charged(p->heap);
}

void rt_charge_bytes(int64_t delta) {
    if (rt_sched && rt_sched->current)
        rt_charge_proc_bytes(rt_sched->current, delta);
}

// Messages and replies arrive in a heap while its owner waits, so nothing checks them against the
// owner's limit until it runs again. Whoever waits asks here before it takes one. Garbage does not
// count. The caller roots what it still needs.
bool rt_heap_over_limit(InstarProc *self) {
    if (self->max_heap_bytes <= 0 || rt_proc_total_bytes(self) <= self->max_heap_bytes) return false;
    lm_collect();
    if (rt_proc_total_bytes(self) > self->max_heap_bytes)
        rt_tables_collect_owned(self);
    return rt_proc_total_bytes(self) > self->max_heap_bytes;
}

void rt_check_limit_at_poll(void) {
    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    if (!self || self->max_heap_bytes <= 0) return;
    if (rt_proc_total_bytes(self) > self->max_heap_bytes) {
        if (rt_heap_over_limit(self))
            rt_oom();
    }
}

void rt_charge_actor(void *actor, int64_t delta) { rt_charge_proc_bytes(actor, delta); }

uint64_t rt_current_pid_raw(void) {
    if (!rt_sched || !rt_sched->current) return 0;
    return rt_sched->current->packed_pid;
}

void rt_uncharge_pid_bytes(uint64_t packed_pid, int64_t bytes) {
    if (packed_pid == 0 || bytes <= 0) return;
    InstarProc *local_p = rt_lookup_local(v_pid_make(packed_pid));
    if (local_p) {
        local_p->heap_bytes -= bytes;
        if (local_p->heap_bytes < 0) local_p->heap_bytes = 0;
        return;
    }
    RtSlot *st = rt_slot_lookup_live(packed_pid);
    if (st) {
        atomic_fetch_add_explicit(&st->uncharge_bytes, bytes, memory_order_relaxed);
    }
}

void rt_io_ready_add_locked(RtSched *s, InstarProc *p) {
    if (s->io_ready_len == s->io_ready_cap) {
        int cap = s->io_ready_cap ? s->io_ready_cap * 2 : 32;
        s->io_ready = (InstarProc **)realloc(s->io_ready, (size_t)cap * sizeof(InstarProc *));
        s->io_ready_cap = cap;
    }
    s->io_ready[s->io_ready_len++] = p;
    atomic_store_explicit(&s->wake_hint, true, memory_order_release);
}

void rt_io_ready_remove_locked(RtSched *s, InstarProc *p) {
    int out = 0;
    for (int i = 0; i < s->io_ready_len; i++) {
        InstarProc *cur = s->io_ready[i];
        if (cur != p) {
            s->io_ready[out++] = cur;
        }
    }
    s->io_ready_len = out;
}

void rt_io_drain_ready(void) {
    RtSched *s = rt_sched;
    if (!s) return;
    pthread_mutex_lock(&s->wake_mu);
    int n = s->io_ready_len;
    if (n == 0) {
        pthread_mutex_unlock(&s->wake_mu);
        return;
    }
    atomic_store_explicit(&s->is_idle, false, memory_order_seq_cst);
    atomic_fetch_add_explicit(&s->engine->activity_epoch, 1U, memory_order_seq_cst);
    InstarProc *stack_buf[32];
    InstarProc **list = n <= 32 ? stack_buf : (InstarProc **)malloc((size_t)n * sizeof(InstarProc *));
    memcpy(list, s->io_ready, (size_t)n * sizeof(InstarProc *));
    s->io_ready_len = 0;
    pthread_mutex_unlock(&s->wake_mu);

    for (int i = 0; i < n; i++) {
        if (list[i]->state == PROC_DIRTY_WAITING || list[i]->state == PROC_NET_WAITING) {
            rt_wake(list[i]);
        }
    }
    if (list != stack_buf) free(list);
}
