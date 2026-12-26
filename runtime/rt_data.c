#include "rt_internal.h"
#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>

// Lightweight per-instance atomic ticket guard (never held across a coroutine yield;
// protects dedicated custom LmHeap & hash buckets when a Table/Registry handle is
// shared across actors running on different worker boxes).
static inline void rt_spin_acquire(_Atomic uint32_t *flag) {
    uint32_t exp = 0;
    while (!atomic_compare_exchange_weak_explicit(flag, &exp, 1U,
                                                  memory_order_acquire, memory_order_relaxed)) {
        exp = 0;
        sched_yield();
    }
}

static inline void rt_spin_release(_Atomic uint32_t *flag) {
    atomic_store_explicit(flag, 0U, memory_order_release);
}

static inline bool rt_pid_val_alive(V pid) {
    return pid.kind == V_PID && rt_pid_is_alive_raw((uint64_t)pid.i);
}

// ---------------------------------------------------------------------------
// Typed Registry<K, M> (auto-unregisters on exit matching exact identity)
// ---------------------------------------------------------------------------
typedef struct RtRegEntry {
    V key;
    V pid;
    uint64_t hash;
    uint64_t hook_id;
    uint64_t payer_packed;
    int64_t charged_bytes;
    struct RtRegEntry *bucket_next;
    struct RtRegEntry *all_prev;
    struct RtRegEntry *all_next;
} RtRegEntry;

struct RtRegistry {
    _Atomic uint32_t busy;
    char *name;
    LmHeap *heap;
    size_t gc_threshold;
    size_t last_heap_bytes;
    RtRegEntry *gc_cursor;
    bool gc_active;
    RtRegEntry **buckets;
    int bucket_cap;
    RtRegEntry *all_head;
    int64_t count;
    RtRegistry *prev;
    RtRegistry *next;
};

static bool rt_reg_mark_step(void *ud, size_t root_budget) {
    RtRegistry *r = (RtRegistry *)ud;
    size_t n = 0;
    while (r->gc_cursor && n < root_budget) {
        lm_mark(r->gc_cursor->key);
        r->gc_cursor = r->gc_cursor->all_next;
        n++;
    }
    return r->gc_cursor == NULL;
}

static void rt_reg_gc_full(RtRegistry *r) {
    if (!r || !r->heap) return;
    if (r->gc_active) {
        while (!lm_step_custom_heap(r->heap, 1024U, rt_reg_mark_step, r)) {}
        r->gc_active = false;
        r->gc_cursor = NULL;
    }
    r->gc_active = true;
    r->gc_cursor = r->all_head;
    while (!lm_step_custom_heap(r->heap, 1024U, rt_reg_mark_step, r)) {}
    r->gc_active = false;
    r->gc_cursor = NULL;
    size_t live = (size_t)lm_heap_live_bytes(r->heap);
    r->gc_threshold = live * 2U + 65536U;
    r->last_heap_bytes = live;
}

static void rt_reg_maybe_gc(RtRegistry *r) {
    if (!r || !r->heap) return;
    if (rt_engine && atomic_load_explicit(&rt_engine->shutting_down, memory_order_relaxed))
        return;
    size_t cur = (size_t)lm_heap_live_bytes(r->heap);
    if (!r->gc_active && cur < r->gc_threshold) {
        r->last_heap_bytes = cur;
        return;
    }
    size_t delta = cur > r->last_heap_bytes ? cur - r->last_heap_bytes : 0;
    size_t units = 1U + delta / 4096U;
    if (!r->gc_active) {
        r->gc_active = true;
        r->gc_cursor = r->all_head;
    }
    if (lm_step_custom_heap(r->heap, units, rt_reg_mark_step, r)) {
        r->gc_active = false;
        r->gc_cursor = NULL;
        size_t live = (size_t)lm_heap_live_bytes(r->heap);
        r->gc_threshold = live * 2U + 65536U;
        r->last_heap_bytes = live;
    } else {
        r->last_heap_bytes = (size_t)lm_heap_live_bytes(r->heap);
    }
}

static uint64_t rt_require_hash(V key) {
    bool ok = false;
    uint64_t h = v_hash(key, &ok);
    if (!ok) rt_panic("key type is not hashable (Floats, closures, and reply tokens are forbidden)");
    return h;
}

static bool rt_has_order(V key) {
    bool ok = false;
    (void)v_cmp(key, key, &ok);
    return ok;
}

static void rt_require_order(V key) {
    if (!rt_has_order(key)) rt_panic("table key has no order (it holds a map, a function or a handle)");
}

static void rt_reg_unlink_entry(RtRegistry *r, RtRegEntry *e) {
    uint64_t bi = e->hash & (uint64_t)(r->bucket_cap - 1);
    RtRegEntry **pp = &r->buckets[bi];
    while (*pp) {
        if (*pp == e) {
            *pp = e->bucket_next;
            break;
        }
        pp = &(*pp)->bucket_next;
    }
    if (r->gc_cursor == e) r->gc_cursor = e->all_next;
    if (e->all_prev) e->all_prev->all_next = e->all_next;
    else r->all_head = e->all_next;
    if (e->all_next) e->all_next->all_prev = e->all_prev;
    if (e->charged_bytes > 0 && e->payer_packed != 0) {
        RtSlot *pst = rt_slot_lookup_live(e->payer_packed);
        if (pst)
            atomic_fetch_sub_explicit(&pst->table_bytes, e->charged_bytes, memory_order_acq_rel);
    }
    r->count--;
    free(e);
}

static void rt_reg_on_exit(void *ud, V exiting_pid, V reason) {
    (void)reason;
    RtRegistry *r = (RtRegistry *)ud;
    if (!r) return;
    if (rt_engine && atomic_load_explicit(&rt_engine->shutting_down, memory_order_relaxed))
        return;
    rt_spin_acquire(&r->busy);
    if (r->heap) {
        bool removed = false;
        RtRegEntry *e = r->all_head;
        while (e) {
            RtRegEntry *nx = e->all_next;
            if (equal(e->pid, exiting_pid)) {
                e->hook_id = 0;
                rt_reg_unlink_entry(r, e);
                removed = true;
            }
            e = nx;
        }
        if (removed) {
            if (r->count == 0 && lm_heap_live_bytes(r->heap) > 0)
                rt_reg_gc_full(r);
            else
                rt_reg_maybe_gc(r);
        }
    }
    rt_spin_release(&r->busy);
}

static void rt_reg_rehash(RtRegistry *r, int new_cap) {
    RtRegEntry **nb = (RtRegEntry **)calloc((size_t)new_cap, sizeof(RtRegEntry *));
    for (RtRegEntry *e = r->all_head; e; e = e->all_next) {
        uint64_t bi = e->hash & (uint64_t)(new_cap - 1);
        e->bucket_next = nb[bi];
        nb[bi] = e;
    }
    free(r->buckets);
    r->buckets = nb;
    r->bucket_cap = new_cap;
}

V rt_registry_new(V name_v) {
    if (!rt_sched) rt_panic("Registry::new called outside rt_run");
    RtRegistry *r = (RtRegistry *)calloc(1, sizeof(RtRegistry));
    atomic_init(&r->busy, 0U);
    r->name = strdup(name_v.kind == V_STRING ? str(name_v) : "");
    r->heap = lm_heap_new(LM_ALLOC_HEAP, 0);
    r->gc_threshold = 65536U;
    r->bucket_cap = 32;
    r->buckets = (RtRegEntry **)calloc((size_t)r->bucket_cap, sizeof(RtRegEntry *));

    r->next = rt_sched->regs_head;
    if (rt_sched->regs_head) rt_sched->regs_head->prev = r;
    rt_sched->regs_head = r;
    return v_resource(RT_RES_REGISTRY, r);
}

static RtRegistry *rt_get_reg(V reg_v) {
    if (reg_v.kind != V_RESOURCE || v_res_kind(reg_v) != RT_RES_REGISTRY || !v_res_ptr(reg_v)) {
        rt_panic("expected Registry handle");
    }
    return (RtRegistry *)v_res_ptr(reg_v);
}

V rt_registry_register(V reg_v, V key, V pid) {
    RtRegistry *r = rt_get_reg(reg_v);
    if (!rt_pid_val_alive(pid))
        return rt_err(tag("Dead", 0, NULL));

    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    if (self && self->max_heap_bytes > 0 &&
        (key.kind == V_STRING || key.kind == V_BYTES) &&
        (int64_t)size(key) > self->max_heap_bytes)
        rt_oom();

    uint64_t h = rt_require_hash(key);
    uint64_t payer = self ? self->packed_pid : (uint64_t)pid.i;
    rt_spin_acquire(&r->busy);
    uint64_t bi = h & (uint64_t)(r->bucket_cap - 1);
    for (RtRegEntry *e = r->buckets[bi]; e; e = e->bucket_next) {
        if (e->hash == h && equal(e->key, key)) {
            if (rt_pid_val_alive(e->pid)) {
                rt_spin_release(&r->busy);
                return rt_err(tag("AlreadyRegistered", 0, NULL));
            }
            rt_reg_unlink_entry(r, e);
            break;
        }
    }

    if (r->count * 4 >= (int64_t)r->bucket_cap * 3) {
        rt_reg_rehash(r, r->bucket_cap * 2);
        bi = h & (uint64_t)(r->bucket_cap - 1);
    }

    RtRegEntry *e = (RtRegEntry *)calloc(1, sizeof(RtRegEntry));
    int64_t before = lm_heap_live_bytes(r->heap);
    e->key = lm_copy_to_heap(r->heap, key);
    int64_t key_bytes = lm_heap_live_bytes(r->heap) - before;
    if (key_bytes < 0) key_bytes = 0;
    e->pid = pid;
    e->hash = h;
    e->payer_packed = payer;
    e->charged_bytes = key_bytes + (int64_t)sizeof(RtRegEntry);
    RtSlot *pst = rt_slot_lookup_live(payer);
    if (pst && e->charged_bytes > 0)
        atomic_fetch_add_explicit(&pst->table_bytes, e->charged_bytes, memory_order_acq_rel);
    e->bucket_next = r->buckets[bi];
    r->buckets[bi] = e;
    e->all_next = r->all_head;
    if (r->all_head) r->all_head->all_prev = e;
    r->all_head = e;
    r->count++;
    rt_reg_maybe_gc(r);
    rt_spin_release(&r->busy);

    if (self && self->max_heap_bytes > 0) {
        V roots[3] = { reg_v, key, pid };
        RT_GC_PUSH(rf, roots, 3);
        rt_proc_sync_table_bytes(self);
        if (self->heap) lm_heap_charged(self->heap);
        bool over = rt_heap_over_limit(self);
        pid = roots[2];
        RT_GC_POP(rf);
        if (over) {
            rt_spin_acquire(&r->busy);
            for (RtRegEntry *cur = r->all_head; cur; cur = cur->all_next) {
                if (cur == e) {
                    rt_reg_unlink_entry(r, cur);
                    if (r->count == 0 && lm_heap_live_bytes(r->heap) > 0)
                        rt_reg_gc_full(r);
                    else
                        rt_reg_maybe_gc(r);
                    break;
                }
            }
            rt_spin_release(&r->busy);
            rt_oom();
        }
    }

    uint64_t hid = rt_add_exit_hook_pid((uint64_t)pid.i, rt_reg_on_exit, r);
    if (hid != 0) {
        rt_spin_acquire(&r->busy);
        for (RtRegEntry *cur = r->all_head; cur; cur = cur->all_next) {
            if (cur == e) {
                cur->hook_id = hid;
                break;
            }
        }
        rt_spin_release(&r->busy);
    }
    return rt_ok(VUNIT);
}

V rt_registry_lookup(V reg_v, V key) {
    RtRegistry *r = rt_get_reg(reg_v);
    uint64_t h = rt_require_hash(key);
    rt_spin_acquire(&r->busy);
    uint64_t bi = h & (uint64_t)(r->bucket_cap - 1);
    for (RtRegEntry *e = r->buckets[bi]; e; e = e->bucket_next) {
        if (e->hash == h && equal(e->key, key)) {
            if (rt_pid_val_alive(e->pid)) {
                V found = e->pid;
                rt_spin_release(&r->busy);
                return rt_some(found);
            }
            rt_reg_unlink_entry(r, e);
            rt_spin_release(&r->busy);
            return rt_none();
        }
    }
    rt_spin_release(&r->busy);
    return rt_none();
}

V rt_registry_unregister(V reg_v, V key) {
    RtRegistry *r = rt_get_reg(reg_v);
    uint64_t h = rt_require_hash(key);
    uint64_t rm_pid = 0;
    uint64_t rm_hid = 0;
    rt_spin_acquire(&r->busy);
    uint64_t bi = h & (uint64_t)(r->bucket_cap - 1);
    for (RtRegEntry *e = r->buckets[bi]; e; e = e->bucket_next) {
        if (e->hash == h && equal(e->key, key)) {
            rm_pid = e->pid.kind == V_PID ? (uint64_t)e->pid.i : 0;
            rm_hid = e->hook_id;
            rt_reg_unlink_entry(r, e);
            rt_reg_maybe_gc(r);
            break;
        }
    }
    rt_spin_release(&r->busy);
    if (rm_pid && rm_hid)
        rt_remove_exit_hook_pid(rm_pid, rm_hid);
    return VUNIT;
}

// The list that `items` holds, which this frees.
static V rt_data_list(V *items, int n) {
    rt_hold(free, items);
    V out = v_list(n, items);
    rt_release();
    return out;
}

static void rt_data_charge_or_oom_after_unlock(size_t copied_bytes, int list_len, V *items_to_free) {
    if (rt_sched && rt_sched->current) {
        InstarProc *self = rt_sched->current;
        if (copied_bytes > 0)
            rt_charge_arrived(self, (int64_t)copied_bytes);
        if (self->max_heap_bytes > 0) {
            size_t list_bytes = list_len >= 0 ? (sizeof(int64_t) * 8U + (size_t)list_len * sizeof(V)) : 0U;
            if (items_to_free)
                rt_hold(free, items_to_free);
            if (rt_proc_total_bytes(self) + (int64_t)list_bytes > self->max_heap_bytes) {
                if (items_to_free && list_len > 0) {
                    RT_GC_PUSH(df, items_to_free, list_len);
                    lm_collect();
                    RT_GC_POP(df);
                } else {
                    lm_collect();
                }
                if (rt_proc_total_bytes(self) + (int64_t)list_bytes > self->max_heap_bytes)
                    rt_tables_collect_owned(self);
                if (rt_proc_total_bytes(self) + (int64_t)list_bytes > self->max_heap_bytes)
                    rt_oom();
            }
            if (items_to_free && list_len > 0) {
                RT_GC_PUSH(df2, items_to_free, list_len);
                lm_heap_poll_room(self->heap);
                RT_GC_POP(df2);
            } else {
                lm_heap_poll_room(self->heap);
            }
            if (items_to_free)
                rt_keep();
        }
    }
}

V rt_registry_list(V reg_v) {
    RtRegistry *r = rt_get_reg(reg_v);
    LmHeap *dst_h = lm_get_heap();
    size_t copied_bytes = 0;
    rt_spin_acquire(&r->busy);
    int n = (int)r->count;
    V *items = n > 0 ? (V *)malloc((size_t)n * sizeof(V)) : NULL;
    int i = 0;
    for (RtRegEntry *e = r->all_head; e && i < n; e = e->all_next) {
        if (rt_pid_val_alive(e->pid)) {
            size_t cb = 0;
            items[i++] = lm_copy_to_heap_uncharged(dst_h, e->key, &cb);
            copied_bytes += cb;
        }
    }
    rt_spin_release(&r->busy);
    rt_data_charge_or_oom_after_unlock(copied_bytes, i, items);
    return rt_data_list(items, i);
}

V rt_registry_match_prefix(V reg_v, V prefix) {
    RtRegistry *r = rt_get_reg(reg_v);
    LmHeap *dst_h = lm_get_heap();
    size_t copied_bytes = 0;
    const char *pre = prefix.kind == V_STRING ? str(prefix) : "";
    size_t plen = prefix.kind == V_STRING ? (size_t)size(prefix) : 0;
    rt_spin_acquire(&r->busy);
    int n = (int)r->count;
    V *items = n > 0 ? (V *)malloc((size_t)n * sizeof(V)) : NULL;
    int i = 0;
    for (RtRegEntry *e = r->all_head; e && i < n; e = e->all_next) {
        if (e->key.kind == V_STRING && (size_t)size(e->key) >= plen &&
            memcmp(str(e->key), pre, plen) == 0 &&
            rt_pid_val_alive(e->pid)) {
            size_t cb = 0;
            items[i++] = lm_copy_to_heap_uncharged(dst_h, e->key, &cb);
            copied_bytes += cb;
        }
    }
    rt_spin_release(&r->busy);
    rt_data_charge_or_oom_after_unlock(copied_bytes, i, items);
    return rt_data_list(items, i);
}

// ---------------------------------------------------------------------------
// Actor-Owned Typed Table<K, V> (ETS: Hash or Ordered, heir transfer, limits)
// ---------------------------------------------------------------------------
typedef struct RtTblEntry {
    V key;
    V val;
    uint64_t hash;
    struct RtTblEntry *bucket_next;
    struct RtTblEntry *all_prev;
    struct RtTblEntry *all_next;
} RtTblEntry;

struct RtTable {
    _Atomic uint32_t busy;
    _Atomic uint32_t refcount;
    bool ordered;
    _Atomic bool closed;
    int64_t max_entries; // -1 = unlimited
    LmHeap *heap;
    size_t gc_threshold;
    size_t last_heap_bytes;
    int64_t charged_bytes;
    int64_t dead_ops;
    int64_t dead_bytes_est;
    RtTblEntry *gc_cursor;
    bool gc_active;
    bool has_garbage;
    V owner_pid;
    _Atomic uint64_t owner_packed;
    uint64_t owner_hook_id;
    bool has_heir;
    V heir_pid;

    RtTblEntry **buckets;
    int bucket_cap;
    RtTblEntry *all_head;
    int64_t count;
};

static inline int64_t rt_val_dead_est(V v) {
    if (!lm_is_managed(v) || !v.ptr) return 0;
    if (v.kind == V_STRING || v.kind == V_BYTES)
        return (int64_t)size(v) + 48;
    return 64;
}

static bool rt_tbl_mark_step(void *ud, size_t root_budget) {
    RtTable *t = (RtTable *)ud;
    size_t n = 0;
    while (t->gc_cursor && n < root_budget) {
        lm_mark(t->gc_cursor->key);
        lm_mark(t->gc_cursor->val);
        t->gc_cursor = t->gc_cursor->all_next;
        n++;
    }
    return t->gc_cursor == NULL;
}

static int64_t rt_tbl_bytes_locked(const RtTable *t) {
    if (!t || !t->heap) return 0;
    return (int64_t)sizeof(RtTable) +
           (int64_t)lm_heap_struct_size() +
           lm_heap_live_bytes(t->heap) +
           t->count * (int64_t)sizeof(RtTblEntry) +
           (int64_t)t->bucket_cap * (int64_t)sizeof(RtTblEntry *);
}

static void rt_tbl_gc_full(RtTable *t) {
    if (!t || !t->heap) return;
    if (t->gc_active) {
        while (!lm_step_custom_heap(t->heap, 1024U, rt_tbl_mark_step, t)) {}
        t->gc_active = false;
        t->gc_cursor = NULL;
    }
    t->gc_active = true;
    t->gc_cursor = t->all_head;
    while (!lm_step_custom_heap(t->heap, 1024U, rt_tbl_mark_step, t)) {}
    t->gc_active = false;
    t->gc_cursor = NULL;
    t->has_garbage = false;
    t->dead_ops = 0;
    t->dead_bytes_est = 0;
    size_t live = (size_t)lm_heap_live_bytes(t->heap);
    t->gc_threshold = live * 2U + 65536U;
    t->last_heap_bytes = live;
}

static void rt_tbl_maybe_gc(RtTable *t) {
    if (!t || !t->heap) return;
    size_t cur = (size_t)lm_heap_live_bytes(t->heap);
    if (!t->gc_active && (!t->has_garbage || cur < t->gc_threshold)) {
        t->last_heap_bytes = cur;
        return;
    }
    size_t delta = cur > t->last_heap_bytes ? cur - t->last_heap_bytes : 0;
    size_t units = 1U + delta / 4096U;
    if (units > 16U) units = 16U;
    if (!t->gc_active) {
        t->gc_active = true;
        t->gc_cursor = t->all_head;
        t->has_garbage = false;
    }
    if (lm_step_custom_heap(t->heap, units, rt_tbl_mark_step, t)) {
        t->gc_active = false;
        t->gc_cursor = NULL;
        size_t live = (size_t)lm_heap_live_bytes(t->heap);
        t->gc_threshold = live * 2U + 65536U;
        t->last_heap_bytes = live;
    } else {
        t->last_heap_bytes = (size_t)lm_heap_live_bytes(t->heap);
    }
}

static int64_t rt_tbl_sync_charge_locked(RtTable *t, uint64_t *owner_pid_out,
                                         int64_t *owner_max_out, int64_t *cur_out,
                                         bool *owner_over_out) {
    uint64_t opid = atomic_load_explicit(&t->owner_packed, memory_order_relaxed);
    RtSlot *st = rt_slot_lookup_live(opid);
    int64_t omax = st ? atomic_load_explicit(&st->max_heap_bytes, memory_order_acquire) : 0;

    int64_t cur = rt_tbl_bytes_locked(t);
    int64_t delta = cur - t->charged_bytes;
    bool over = false;
    if (omax > 0 && delta > 0) {
        int64_t approx = st ? atomic_load_explicit(&st->snap.heap_bytes, memory_order_relaxed) : 0;
        int64_t tb_now = st ? atomic_load_explicit(&st->table_bytes, memory_order_relaxed) : 0;
        if (rt_sched && rt_sched->current && rt_sched->current->packed_pid == opid) {
            approx = rt_sched->current->heap_bytes + tb_now;
        } else if (approx < tb_now) {
            approx = tb_now;
        }
        if ((t->has_garbage || t->gc_active) && (cur > omax || approx + delta > omax)) {
            rt_tbl_gc_full(t);
            cur = rt_tbl_bytes_locked(t);
            delta = cur - t->charged_bytes;
        }
        if (cur > omax || (delta > 0 && approx + delta > omax))
            over = true;
    }
    if (delta != 0) {
        t->charged_bytes = cur;
        if (st) atomic_fetch_add_explicit(&st->table_bytes, delta, memory_order_acq_rel);
    }
    if (owner_pid_out) *owner_pid_out = opid;
    if (owner_max_out) *owner_max_out = omax;
    if (cur_out) *cur_out = cur;
    if (owner_over_out) *owner_over_out = over;
    return delta;
}

static void rt_tbl_after_unlock(V *keep_val, size_t caller_charged, uint64_t owner_pid,
                                int64_t owner_max, int64_t delta, int64_t cur_bytes,
                                bool owner_over) {
    InstarProc *self = rt_sched ? rt_sched->current : NULL;
    if (!self) return;
    if (caller_charged > 0)
        rt_charge_arrived(self, (int64_t)caller_charged);
    RT_GC_PUSH(tf, keep_val, keep_val ? 1 : 0);
    if (self->packed_pid == owner_pid) {
        if (self->max_heap_bytes > 0) {
            rt_proc_sync_table_bytes(self);
            if (self->heap) lm_heap_charged(self->heap);
            rt_room_for_arrived(self);
        }
    } else {
        if (caller_charged > 0)
            rt_room_for_arrived(self);
        if (delta > 0 && owner_max > 0 && (owner_over || cur_bytes > owner_max)) {
            rt_notify_limit_pid(owner_pid);
            if (cur_bytes > owner_max) {
                if (rt_pid_home_worker(owner_pid) != rt_sched->worker_id &&
                    rt_engine && !rt_engine->use_vclock) {
                    // Let the remote worker drain ENV_CHECK_LIMIT and close or transfer the table
                    // instead of letting a foreign writer flood past owner_max in microseconds.
                    (void)rt_sleep(1);
                } else {
                    (void)rt_yield_cooperative_clean();
                }
                rt_check_pending_exit();
            }
        }
    }
    RT_GC_POP(tf);
}

static void rt_tbl_clear(RtTable *t) {
    t->gc_cursor = NULL;
    t->gc_active = false;
    t->has_garbage = false;
    t->dead_ops = 0;
    t->dead_bytes_est = 0;
    RtTblEntry *e = t->all_head;
    while (e) {
        RtTblEntry *nx = e->all_next;
        free(e);
        e = nx;
    }
    t->all_head = NULL;
    if (t->buckets) memset(t->buckets, 0, (size_t)t->bucket_cap * sizeof(RtTblEntry *));
    t->count = 0;
    t->charged_bytes = 0;
    if (t->heap) {
        lm_heap_destroy(t->heap);
        t->heap = NULL;
    }
}

void rt_table_retain(void *ptr) {
    RtTable *t = (RtTable *)ptr;
    if (!t) return;
    atomic_fetch_add_explicit(&t->refcount, 1U, memory_order_relaxed);
}

void rt_table_release(void *ptr) {
    RtTable *t = (RtTable *)ptr;
    if (!t) return;
    if (atomic_fetch_sub_explicit(&t->refcount, 1U, memory_order_acq_rel) == 1U) {
        rt_tbl_clear(t);
        free(t->buckets);
        free(t);
    }
}

static void rt_tbl_on_owner_exit(void *ud, V exiting_pid, V reason) {
    (void)exiting_pid;
    (void)reason;
    RtTable *t = (RtTable *)ud;
    if (!t) return;
    if (rt_engine && atomic_load_explicit(&rt_engine->shutting_down, memory_order_relaxed)) {
        rt_spin_acquire(&t->busy);
        bool was_open = !atomic_exchange_explicit(&t->closed, true, memory_order_acq_rel);
        if (was_open) {
            rt_tbl_clear(t);
            free(t->buckets);
            t->buckets = NULL;
            t->bucket_cap = 0;
        }
        rt_spin_release(&t->busy);
        if (was_open)
            rt_table_release(t);
        return;
    }

    uint64_t next_heir_packed = 0;
    bool notify_heir = false;
    rt_spin_acquire(&t->busy);
    if (atomic_load_explicit(&t->closed, memory_order_relaxed)) {
        rt_spin_release(&t->busy);
        return;
    }
    uint64_t old_owner = atomic_load_explicit(&t->owner_packed, memory_order_relaxed);
    int64_t held_bytes = t->charged_bytes;
    if (held_bytes > 0) {
        RtSlot *old_st = rt_slot_lookup_live(old_owner);
        if (old_st)
            atomic_fetch_sub_explicit(&old_st->table_bytes, held_bytes, memory_order_acq_rel);
    }
    t->owner_hook_id = 0;
    if (t->has_heir && rt_pid_val_alive(t->heir_pid)) {
        t->owner_pid = t->heir_pid;
        next_heir_packed = (uint64_t)t->heir_pid.i;
        atomic_store_explicit(&t->owner_packed, next_heir_packed, memory_order_release);
        t->has_heir = false;
        t->heir_pid = VUNIT;
        RtSlot *heir_st = rt_slot_lookup_live(next_heir_packed);
        if (heir_st && held_bytes > 0) {
            atomic_fetch_add_explicit(&heir_st->table_bytes, held_bytes, memory_order_acq_rel);
            if (atomic_load_explicit(&heir_st->max_heap_bytes, memory_order_acquire) > 0)
                notify_heir = true;
        }
        // Keep t alive across rt_add_exit_hook_pid in case the heir died concurrently.
        rt_table_retain(t);
        rt_spin_release(&t->busy);
        uint64_t hid = rt_add_exit_hook_pid(next_heir_packed, rt_tbl_on_owner_exit, t);
        rt_spin_acquire(&t->busy);
        if (!atomic_load_explicit(&t->closed, memory_order_relaxed)) t->owner_hook_id = hid;
        rt_spin_release(&t->busy);
        rt_table_release(t);
        if (notify_heir)
            rt_notify_limit_pid(next_heir_packed);
        return;
    }
    atomic_store_explicit(&t->closed, true, memory_order_release);
    rt_tbl_clear(t);
    free(t->buckets);
    t->buckets = NULL;
    t->bucket_cap = 0;
    rt_spin_release(&t->busy);
    rt_table_release(t);
}

static void rt_tbl_rehash(RtTable *t, int new_cap) {
    RtTblEntry **nb = (RtTblEntry **)calloc((size_t)new_cap, sizeof(RtTblEntry *));
    for (RtTblEntry *e = t->all_head; e; e = e->all_next) {
        uint64_t bi = e->hash & (uint64_t)(new_cap - 1);
        e->bucket_next = nb[bi];
        nb[bi] = e;
    }
    free(t->buckets);
    t->buckets = nb;
    t->bucket_cap = new_cap;
}

static RtTable *rt_get_tbl_raw(V tbl_v) {
    if (tbl_v.kind != V_RESOURCE || v_res_kind(tbl_v) != RT_RES_TABLE || !v_res_ptr(tbl_v)) {
        rt_panic("expected Table handle");
    }
    return (RtTable *)v_res_ptr(tbl_v);
}

static void rt_tbl_lock_open(RtTable *t) {
    rt_spin_acquire(&t->busy);
    if (atomic_load_explicit(&t->closed, memory_order_acquire)) {
        rt_spin_release(&t->busy);
        rt_panic("table closed (owner exited without live heir)");
    }
}

V rt_table_new(V opts) {
    if (!rt_sched || !rt_sched->current) rt_panic("Table::new called outside actor");
    V limit = opts.kind == V_RECORD ? field(opts, "max_entries") : VUNIT;
    bool limited = is_tag(limit, "Some") && size(limit) >= 1;
    if (limited && at(limit, 0).i < 0) rt_panic("Table::new max_entries is negative");
    RtTable *t = (RtTable *)calloc(1, sizeof(RtTable));
    atomic_init(&t->busy, 0U);
    atomic_init(&t->refcount, 1U); // held by the open owner exit hook
    t->ordered = false;
    atomic_init(&t->closed, false);
    t->max_entries = -1;
    t->heap = lm_heap_new(LM_ALLOC_HEAP, 0);
    t->gc_threshold = 65536U;
    t->bucket_cap = 32;
    t->buckets = (RtTblEntry **)calloc((size_t)t->bucket_cap, sizeof(RtTblEntry *));

    if (opts.kind == V_RECORD) {
        V kind = field(opts, "kind");
        if (is_tag(kind, "Ordered")) t->ordered = true;

        V heir = field(opts, "heir");
        if (is_tag(heir, "Some") && size(heir) >= 1) {
            t->has_heir = true;
            t->heir_pid = at(heir, 0);
        }

        if (limited) t->max_entries = at(limit, 0).i;
    }

    InstarProc *owner = rt_sched->current;
    t->owner_pid = v_pid_make(owner->packed_pid);
    atomic_init(&t->owner_packed, owner->packed_pid);
    t->charged_bytes = rt_tbl_bytes_locked(t);
    RtSlot *ost = rt_slot_lookup_raw(owner->creator_worker, owner->local_slot_id);
    if (ost && t->charged_bytes > 0)
        atomic_fetch_add_explicit(&ost->table_bytes, t->charged_bytes, memory_order_acq_rel);
    RtExitHook *hk = rt_add_exit_hook(owner, rt_tbl_on_owner_exit, t);
    t->owner_hook_id = hk ? hk->hook_id : 0;

    V handle = v_resource(RT_RES_TABLE, t);
    if (owner->max_heap_bytes > 0) {
        RT_GC_PUSH(hf, &handle, 1);
        rt_proc_sync_table_bytes(owner);
        lm_heap_charged(owner->heap);
        rt_room_for_arrived(owner);
        RT_GC_POP(hf);
    }
    return handle;
}

static RtTblEntry *rt_tbl_find(RtTable *t, V key, uint64_t h) {
    uint64_t bi = h & (uint64_t)(t->bucket_cap - 1);
    for (RtTblEntry *e = t->buckets[bi]; e; e = e->bucket_next) {
        if (e->hash == h && equal(e->key, key)) return e;
    }
    return NULL;
}

V rt_table_get(V tbl_v, V key) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    uint64_t h = rt_require_hash(key);
    LmHeap *dst_h = lm_get_heap();
    size_t charged = 0;
    rt_tbl_lock_open(t);
    RtTblEntry *e = rt_tbl_find(t, key, h);
    bool hit = (e != NULL);
    V copied = hit ? lm_copy_to_heap_uncharged(dst_h, e->val, &charged) : VUNIT;
    rt_spin_release(&t->busy);
    if (charged > 0 && rt_sched && rt_sched->current) {
        RT_GC_PUSH(cf, &copied, 1);
        rt_charge_arrived(rt_sched->current, (int64_t)charged);
        rt_room_for_arrived(rt_sched->current);
        RT_GC_POP(cf);
    }
    return hit ? rt_some(copied) : rt_none();
}

static bool rt_tbl_needs_offlock_copy(V v) {
    if (!lm_is_managed(v) || !v.ptr) return false;
    if (v.kind == V_STRING || v.kind == V_BYTES)
        return !lm_is_blob(v) && size(v) >= 4096;
    return true;
}

typedef struct {
    RtTable *tbl;
    InstarProc *self;
    LmHeap *th;
    int64_t owner_max;
    bool self_is_owner;
    bool hit_closed;
    bool hit_oom;
    bool hit_exit;
} RtTblCopyCtx;

static LmCopyStatus rt_tbl_copy_yield(void *ud, V partial_root, size_t slice_bytes,
                                      int32_t reductions, bool ctx_spilled, bool ctx_heavy,
                                      bool more_work) {
    RtTblCopyCtx *c = (RtTblCopyCtx *)ud;
    (void)partial_root;
    (void)slice_bytes;
    (void)ctx_spilled;
    (void)ctx_heavy;
    (void)more_work;
    if (atomic_load_explicit(&c->tbl->closed, memory_order_acquire)) {
        c->hit_closed = true;
        return LM_COPY_ABORT;
    }
    if (c->self_is_owner && c->owner_max > 0 && lm_heap_live_bytes(c->th) > c->owner_max) {
        c->hit_oom = true;
        return LM_COPY_ABORT;
    }
    if (c->self) {
        int32_t cost = reductions * 32 + (int32_t)(slice_bytes / 512U);
        if (cost < 1) cost = 1;
        instar_red -= cost;
        if (instar_red <= 0) {
            if (!rt_yield_cooperative_clean()) {
                c->hit_exit = true;
                return LM_COPY_ABORT;
            }
            if (atomic_load_explicit(&c->tbl->closed, memory_order_acquire)) {
                c->hit_closed = true;
                return LM_COPY_ABORT;
            }
        }
    }
    return LM_COPY_OK;
}

V rt_table_put(V tbl_v, V key, V val) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    uint64_t h = rt_require_hash(key);
    if (t->ordered) rt_require_order(key);

    LmHeap *th = NULL;
    V ckey = key;
    V cval = val;
    bool have_ckey = false;
    bool have_cval = false;
    if (rt_tbl_needs_offlock_copy(key) || rt_tbl_needs_offlock_copy(val)) {
        if (atomic_load_explicit(&t->closed, memory_order_acquire))
            rt_panic("table closed (owner exited without live heir)");
        V copy_roots[3] = { tbl_v, key, val };
        RT_GC_PUSH(cf, copy_roots, 3);
        th = lm_heap_new(LM_ALLOC_HEAP, 0);
        InstarProc *self = rt_sched ? rt_sched->current : NULL;
        uint64_t opid = atomic_load_explicit(&t->owner_packed, memory_order_acquire);
        RtSlot *ost = rt_slot_lookup_live(opid);
        RtTblCopyCtx ctx = {
            .tbl = t,
            .self = self,
            .th = th,
            .owner_max = ost ? atomic_load_explicit(&ost->max_heap_bytes, memory_order_acquire) : 0,
            .self_is_owner = (self != NULL && self->packed_pid == opid),
        };
        LmCopyStatus st = LM_COPY_OK;
        if (lm_is_managed(copy_roots[1])) {
            st = lm_copy_to_heap_sliced(th, copy_roots[1], &ckey, NULL, NULL,
                                         rt_tbl_copy_yield, &ctx);
            have_ckey = (st == LM_COPY_OK);
        }
        if (st == LM_COPY_OK && lm_is_managed(copy_roots[2])) {
            st = lm_copy_to_heap_sliced(th, copy_roots[2], &cval, NULL, NULL,
                                         rt_tbl_copy_yield, &ctx);
            have_cval = (st == LM_COPY_OK);
        }
        key = copy_roots[1];
        val = copy_roots[2];
        RT_GC_POP(cf);
        if (st != LM_COPY_OK) {
            lm_heap_destroy(th);
            if (ctx.hit_exit) rt_check_pending_exit();
            if (ctx.hit_oom) rt_oom();
            rt_panic("table closed (owner exited without live heir)");
        }
    }

    LmHeap *dst_h = lm_get_heap();
    size_t charged = 0;
    rt_spin_acquire(&t->busy);
    if (atomic_load_explicit(&t->closed, memory_order_acquire)) {
        rt_spin_release(&t->busy);
        if (th) lm_heap_destroy(th);
        rt_panic("table closed (owner exited without live heir)");
    }
    RtTblEntry *e = rt_tbl_find(t, key, h);
    if (e) {
        if (th) {
            lm_heap_adopt_young(t->heap, th);
            th = NULL;
        }
        V prev = lm_copy_to_heap_uncharged(dst_h, e->val, &charged);
        t->dead_ops++;
        t->dead_bytes_est += rt_val_dead_est(e->val);
        e->val = have_cval ? cval : lm_copy_to_heap(t->heap, val);
        t->has_garbage = true;
        rt_tbl_maybe_gc(t);
        uint64_t opid = 0;
        int64_t omax = 0, cur_b = 0;
        bool over = false;
        int64_t delta = rt_tbl_sync_charge_locked(t, &opid, &omax, &cur_b, &over);
        rt_spin_release(&t->busy);
        rt_tbl_after_unlock(&prev, charged, opid, omax, delta, cur_b, over);
        return rt_some(prev);
    }

    if (t->max_entries >= 0 && t->count >= t->max_entries) {
        rt_spin_release(&t->busy);
        if (th) lm_heap_destroy(th);
        rt_panic("table max_entries capacity exceeded");
    }

    if (th) {
        lm_heap_adopt_young(t->heap, th);
        th = NULL;
    }

    if (t->count * 4 >= (int64_t)t->bucket_cap * 3) {
        rt_tbl_rehash(t, t->bucket_cap * 2);
    }

    RtTblEntry *ne = (RtTblEntry *)calloc(1, sizeof(RtTblEntry));
    ne->key = have_ckey ? ckey : lm_copy_to_heap(t->heap, key);
    ne->val = have_cval ? cval : lm_copy_to_heap(t->heap, val);
    ne->hash = h;

    uint64_t bi = h & (uint64_t)(t->bucket_cap - 1);
    ne->bucket_next = t->buckets[bi];
    t->buckets[bi] = ne;
    ne->all_next = t->all_head;
    if (t->all_head) t->all_head->all_prev = ne;
    t->all_head = ne;
    t->count++;
    rt_tbl_maybe_gc(t);
    uint64_t opid = 0;
    int64_t omax = 0, cur_b = 0;
    bool over = false;
    int64_t delta = rt_tbl_sync_charge_locked(t, &opid, &omax, &cur_b, &over);
    rt_spin_release(&t->busy);
    rt_tbl_after_unlock(NULL, 0, opid, omax, delta, cur_b, over);
    return rt_none();
}

V rt_table_delete(V tbl_v, V key) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    uint64_t h = rt_require_hash(key);
    LmHeap *dst_h = lm_get_heap();
    size_t charged = 0;
    rt_tbl_lock_open(t);
    uint64_t bi = h & (uint64_t)(t->bucket_cap - 1);
    RtTblEntry **pp = &t->buckets[bi];
    while (*pp) {
        RtTblEntry *e = *pp;
        if (e->hash == h && equal(e->key, key)) {
            V prev = lm_copy_to_heap_uncharged(dst_h, e->val, &charged);
            *pp = e->bucket_next;
            if (t->gc_cursor == e) t->gc_cursor = e->all_next;
            if (e->all_prev) e->all_prev->all_next = e->all_next;
            else t->all_head = e->all_next;
            if (e->all_next) e->all_next->all_prev = e->all_prev;
            t->dead_ops++;
            t->dead_bytes_est += rt_val_dead_est(e->key) + rt_val_dead_est(e->val);
            t->count--;
            free(e);
            t->has_garbage = true;
            rt_tbl_maybe_gc(t);
            uint64_t opid = atomic_load_explicit(&t->owner_packed, memory_order_relaxed);
            RtSlot *st = rt_slot_lookup_live(opid);
            int64_t omax = st ? atomic_load_explicit(&st->max_heap_bytes, memory_order_acquire) : 0;
            if (t->count == 0) {
                if (lm_heap_live_bytes(t->heap) > 0)
                    rt_tbl_gc_full(t);
                if (t->bucket_cap > 32)
                    rt_tbl_rehash(t, 32);
            } else if (omax > 0 && t->has_garbage &&
                       ((t->dead_ops >= 256 && t->dead_ops >= t->count) ||
                        t->dead_bytes_est >= omax / 4)) {
                rt_tbl_gc_full(t);
            }
            int64_t cur_b = 0;
            bool over = false;
            int64_t delta = rt_tbl_sync_charge_locked(t, &opid, &omax, &cur_b, &over);
            rt_spin_release(&t->busy);
            rt_tbl_after_unlock(&prev, charged, opid, omax, delta, cur_b, over);
            return rt_some(prev);
        }
        pp = &e->bucket_next;
    }
    rt_spin_release(&t->busy);
    return rt_none();
}

V rt_table_update_counter(V tbl_v, V key, int64_t delta) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    uint64_t h = rt_require_hash(key);
    if (t->ordered) rt_require_order(key);
    rt_tbl_lock_open(t);
    RtTblEntry *e = rt_tbl_find(t, key, h);
    int64_t cur = 0;
    if (e) {
        if (e->val.kind != V_INT) {
            rt_spin_release(&t->busy);
            rt_panic("update_counter target entry is not an Int");
        }
        cur = e->val.i;
    } else if (t->max_entries >= 0 && t->count >= t->max_entries) {
        rt_spin_release(&t->busy);
        rt_panic("table max_entries capacity exceeded");
    }

    int64_t next = 0;
    if (__builtin_add_overflow(cur, delta, &next)) {
        rt_spin_release(&t->busy);
        rt_panic("integer overflow in update_counter");
    }

    if (e) {
        e->val = vi(next);
        rt_spin_release(&t->busy);
    } else {
        if (t->count * 4 >= (int64_t)t->bucket_cap * 3)
            rt_tbl_rehash(t, t->bucket_cap * 2);
        RtTblEntry *ne = (RtTblEntry *)calloc(1, sizeof(RtTblEntry));
        ne->key = lm_copy_to_heap(t->heap, key);
        ne->val = vi(next);
        ne->hash = h;
        uint64_t bi = h & (uint64_t)(t->bucket_cap - 1);
        ne->bucket_next = t->buckets[bi];
        t->buckets[bi] = ne;
        ne->all_next = t->all_head;
        if (t->all_head) t->all_head->all_prev = ne;
        t->all_head = ne;
        t->count++;
        rt_tbl_maybe_gc(t);
        uint64_t opid = 0;
        int64_t omax = 0, cur_b = 0;
        bool over = false;
        int64_t cdelta = rt_tbl_sync_charge_locked(t, &opid, &omax, &cur_b, &over);
        rt_spin_release(&t->busy);
        rt_tbl_after_unlock(NULL, 0, opid, omax, cdelta, cur_b, over);
    }
    return vi(next);
}

V rt_table_len(V tbl_v) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    rt_tbl_lock_open(t);
    int64_t cnt = t->count;
    rt_spin_release(&t->busy);
    return vi(cnt);
}

static int rt_qsort_v_cmp(const void *pa, const void *pb) {
    const V *a = (const V *)pa;
    const V *b = (const V *)pb;
    bool ok = false;
    int c = v_cmp(*a, *b, &ok);
    return ok ? c : 0;
}

V rt_table_keys(V tbl_v) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    LmHeap *dst_h = lm_get_heap();
    size_t copied_bytes = 0;
    rt_tbl_lock_open(t);
    bool ordered = t->ordered;
    int n = (int)t->count;
    V *items = n > 0 ? (V *)malloc((size_t)n * sizeof(V)) : NULL;
    int i = 0;
    for (RtTblEntry *e = t->all_head; e && i < n; e = e->all_next) {
        size_t cb = 0;
        items[i++] = lm_copy_to_heap_uncharged(dst_h, e->key, &cb);
        copied_bytes += cb;
    }
    rt_spin_release(&t->busy);

    rt_data_charge_or_oom_after_unlock(copied_bytes, i, items);
    if (ordered && i > 1) {
        qsort(items, (size_t)i, sizeof(V), rt_qsort_v_cmp);
    }
    V out = rt_data_list(items, i);
    if (i >= 64) {
        RT_GC_PUSH(of, &out, 1);
        rt_charge(i / 64);
        RT_GC_POP(of);
    }
    return out;
}

V rt_table_range(V tbl_v, V lo, V hi) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    rt_require_order(lo);
    rt_require_order(hi);
    LmHeap *dst_h = lm_get_heap();
    size_t copied_bytes = 0;
    rt_tbl_lock_open(t);
    int n = (int)t->count;
    V *items = n > 0 ? (V *)malloc((size_t)n * sizeof(V)) : NULL;
    int i = 0;
    int scanned = 0;
    for (RtTblEntry *e = t->all_head; e; e = e->all_next) {
        scanned++;
        bool ok1 = false, ok2 = false;
        int c1 = v_cmp(e->key, lo, &ok1);
        int c2 = v_cmp(e->key, hi, &ok2);
        if (ok1 && ok2 && c1 >= 0 && c2 <= 0 && i < n) {
            size_t cb = 0;
            items[i++] = lm_copy_to_heap_uncharged(dst_h, e->key, &cb);
            copied_bytes += cb;
        }
    }
    rt_spin_release(&t->busy);

    rt_data_charge_or_oom_after_unlock(copied_bytes, i, items);
    // An ordered table checked its keys when they were put in.
    for (int k = 0; k < i && !t->ordered; k++) {
        if (rt_has_order(items[k])) continue;
        V key = items[k];
        free(items);
        rt_require_order(key);
    }
    if (i > 1) {
        qsort(items, (size_t)i, sizeof(V), rt_qsort_v_cmp);
    }
    V out = rt_data_list(items, i);
    if (scanned >= 64) {
        RT_GC_PUSH(of, &out, 1);
        rt_charge(scanned / 64);
        RT_GC_POP(of);
    }
    return out;
}

V rt_table_scan_prefix(V tbl_v, V prefix) {
    RtTable *t = rt_get_tbl_raw(tbl_v);
    LmHeap *dst_h = lm_get_heap();
    size_t copied_bytes = 0;
    const char *pre = prefix.kind == V_STRING ? str(prefix) : "";
    size_t plen = prefix.kind == V_STRING ? (size_t)size(prefix) : 0;
    rt_tbl_lock_open(t);
    bool ordered = t->ordered;
    int n = (int)t->count;
    V *items = n > 0 ? (V *)malloc((size_t)n * sizeof(V)) : NULL;
    int i = 0;
    int scanned = 0;
    for (RtTblEntry *e = t->all_head; e; e = e->all_next) {
        scanned++;
        if (e->key.kind == V_STRING && (size_t)size(e->key) >= plen &&
            memcmp(str(e->key), pre, plen) == 0 && i < n) {
            size_t cb = 0;
            items[i++] = lm_copy_to_heap_uncharged(dst_h, e->key, &cb);
            copied_bytes += cb;
        }
    }
    rt_spin_release(&t->busy);

    rt_data_charge_or_oom_after_unlock(copied_bytes, i, items);
    if (ordered && i > 1) {
        qsort(items, (size_t)i, sizeof(V), rt_qsort_v_cmp);
    }
    V out = rt_data_list(items, i);
    if (scanned >= 64) {
        RT_GC_PUSH(of, &out, 1);
        rt_charge(scanned / 64);
        RT_GC_POP(of);
    }
    return out;
}

void rt_data_roots(void) {
    // Each Registry and Table owns its own dedicated LmHeap.
}

void rt_tables_collect_owned(InstarProc *p) {
    if (!p || rt_proc_sync_table_bytes(p) == 0) return;
    for (RtExitHook *h = p->exit_hooks; h; h = h->next) {
        if (h->fn != rt_tbl_on_owner_exit || !h->ud) continue;
        RtTable *t = (RtTable *)h->ud;
        rt_spin_acquire(&t->busy);
        if (!atomic_load_explicit(&t->closed, memory_order_relaxed) &&
            atomic_load_explicit(&t->owner_packed, memory_order_relaxed) == p->packed_pid) {
            rt_tbl_gc_full(t);
            (void)rt_tbl_sync_charge_locked(t, NULL, NULL, NULL, NULL);
        }
        rt_spin_release(&t->busy);
    }
    rt_proc_sync_table_bytes(p);
}

void rt_data_cleanup_worker(RtSched *w) {
    if (!w) return;
    while (w->regs_head) {
        RtRegistry *r = w->regs_head;
        w->regs_head = r->next;
        RtRegEntry *e = r->all_head;
        while (e) {
            RtRegEntry *nx = e->all_next;
            free(e);
            e = nx;
        }
        lm_heap_destroy(r->heap);
        free(r->buckets);
        free(r->name);
        free(r);
    }
}
