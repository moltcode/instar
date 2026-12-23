#include "rt_internal.h"
#include <stdlib.h>

// ---------------------------------------------------------------------------
// Pointer-Stable 2-Level Chunked Monitor Pool (Watcher-Local, Zero Closure Copies)
// ---------------------------------------------------------------------------
static RtMonitor *rt_mon_raw(uint16_t watcher_w, uint32_t idx) {
    RtEngine *eng = rt_engine;
    if (!eng || watcher_w >= eng->worker_count || idx == 0 || idx > 0xFFFFFFU)
        return NULL;
    RtSched *ww = &eng->workers[watcher_w];
    uint32_t l1 = (idx >> 16) & 0xFFU;
    uint32_t l2 = (idx >> 8) & 0xFFU;
    uint32_t off = idx & 0xFFU;
    RtMonL2 *t2 = atomic_load_explicit(&ww->mon_l1[l1], memory_order_acquire);
    if (!t2) return NULL;
    RtMonitor *chunk = atomic_load_explicit(&t2->chunks[l2], memory_order_acquire);
    if (!chunk) return NULL;
    return &chunk[off];
}

static RtMonitor *rt_mon_alloc(uintptr_t *packed_out) {
    RtSched *s = rt_sched;
    if (s->mon_free_head == 0) {
        uint32_t chunk_idx = s->mon_high_water >> RT_POOL_CHUNK_SHIFT;
        uint32_t base = chunk_idx << RT_POOL_CHUNK_SHIFT;
        if (base >= 0xFFFFFFU)
            rt_panic("monitor table limit exceeded");
        uint32_t l1 = (chunk_idx >> 8) & 0xFFU;
        uint32_t l2 = chunk_idx & 0xFFU;
        RtMonL2 *t2 = atomic_load_explicit(&s->mon_l1[l1], memory_order_relaxed);
        if (!t2) {
            t2 = (RtMonL2 *)calloc(1, sizeof(RtMonL2));
            atomic_store_explicit(&s->mon_l1[l1], t2, memory_order_release);
        }
        RtMonitor *chunk = (RtMonitor *)calloc(RT_POOL_CHUNK_SIZE, sizeof(RtMonitor));
        uint32_t start = (chunk_idx == 0) ? 1U : 0U;
        for (uint32_t i = start; i < RT_POOL_CHUNK_SIZE; i++) {
            chunk[i].idx = base + i;
            chunk[i].gen = 1U;
            chunk[i].watcher_worker = s->worker_id;
            chunk[i].next_free = (i + 1U < RT_POOL_CHUNK_SIZE) ? (base + i + 1U) : 0U;
        }
        atomic_store_explicit(&t2->chunks[l2], chunk, memory_order_release);
        s->mon_high_water = base + RT_POOL_CHUNK_SIZE;
        s->mon_free_head = base + start;
    }
    uint32_t idx = s->mon_free_head;
    RtMonitor *m = rt_mon_raw(s->worker_id, idx);
    s->mon_free_head = m->next_free;
    if (m->gen == 0) m->gen = 1U;
    m->watcher_worker = s->worker_id;
    uintptr_t packed = ((uintptr_t)m->gen << 32) |
                       ((uintptr_t)(s->worker_id & 0xFFU) << 24) |
                       (uintptr_t)(m->idx & 0xFFFFFFU);
    m->id = (uint64_t)packed;
    m->watcher_pid = 0;
    m->target_pid = 0;
    m->tagger = VUNIT;
    m->active = false;
    m->w_prev = m->w_next = NULL;
    m->remote = NULL;
    if (packed_out)
        *packed_out = packed;
    return m;
}

RtMonitor *rt_mon_lookup_local(V mon_ref) {
    if (!rt_sched || mon_ref.kind != V_RESOURCE || v_res_kind(mon_ref) != RT_RES_MONITOR)
        return NULL;
    uintptr_t packed = (uintptr_t)v_res_ptr(mon_ref);
    uint32_t gen = (uint32_t)(packed >> 32);
    uint16_t ww = (uint16_t)((packed >> 24) & 0xFFU);
    uint32_t idx = (uint32_t)(packed & 0xFFFFFFU);
    if (gen == 0 || idx == 0 || ww != rt_sched->worker_id)
        return NULL;
    RtMonitor *m = rt_mon_raw(ww, idx);
    if (!m || m->gen != gen)
        return NULL;
    return m;
}

static void rt_mon_unlink_watcher(InstarProc *w, RtMonitor *m) {
    if (!w || !m->active) return;
    if (m->w_prev) m->w_prev->w_next = m->w_next;
    else w->monitors_out = m->w_next;
    if (m->w_next) m->w_next->w_prev = m->w_prev;
    m->w_prev = m->w_next = NULL;
    w->monitor_out_count--;
    m->active = false;
}

static void rt_mon_release(RtMonitor *m) {
    if (!m || !rt_sched) return;
    if (m->remote) rt_dist_mon_release(m->remote);
    m->remote = NULL;
    m->active = false;
    m->tagger = VUNIT;
    m->watcher_pid = 0;
    m->target_pid = 0;
    uint32_t next_gen = m->gen + 1U;
    if (next_gen == 0) next_gen = 1U;
    m->gen = next_gen;
    m->next_free = rt_sched->mon_free_head;
    rt_sched->mon_free_head = m->idx;
}

// ---------------------------------------------------------------------------
// Worker-Local Links & Target Monitor-In Lists (PID-Based, Zero Raw Pointers)
// ---------------------------------------------------------------------------
bool rt_link_has_local(InstarProc *a, uint64_t peer_pid) {
    for (RtLinkNode *n = a->links; n; n = n->next) {
        if (n->peer_pid == peer_pid) return true;
    }
    return false;
}

void rt_link_add_local(InstarProc *a, uint64_t peer_pid) {
    if (!a || peer_pid == 0 || a->packed_pid == peer_pid) return;
    if (rt_link_has_local(a, peer_pid)) return;
    RtLinkNode *n = (RtLinkNode *)malloc(sizeof(RtLinkNode));
    n->peer_pid = peer_pid;
    n->to_child = false;
    n->prev = NULL;
    n->next = a->links;
    if (a->links) a->links->prev = n;
    a->links = n;
    a->link_count++;
}

bool rt_link_remove_local(InstarProc *a, uint64_t peer_pid) {
    if (!a || peer_pid == 0) return false;
    for (RtLinkNode *n = a->links; n; n = n->next) {
        if (n->peer_pid == peer_pid) {
            if (n->prev) n->prev->next = n->next;
            else a->links = n->next;
            if (n->next) n->next->prev = n->prev;
            free(n);
            a->link_count--;
            return true;
        }
    }
    return false;
}

// A linked process exited, which ends the link. True when `a` should get the exit signal.
bool rt_link_fire(InstarProc *a, uint64_t peer_pid) {
    RtLinkNode *n = a->links;
    while (n && n->peer_pid != peer_pid) n = n->next;
    if (!n) return false;
    bool heard = !n->to_child;
    rt_link_remove_local(a, peer_pid);
    rt_proc_publish_snap(a);
    return heard;
}

void rt_mon_in_add_local(InstarProc *target, uint64_t watcher_pid, uint64_t mon_id) {
    if (!target || watcher_pid == 0 || mon_id == 0) return;
    RtSched *s = rt_sched;
    RtMonInNode *mn;
    if (s && s->mon_in_free) {
        mn = s->mon_in_free;
        s->mon_in_free = mn->next;
    } else {
        mn = (RtMonInNode *)malloc(sizeof(RtMonInNode));
    }
    mn->watcher_pid = watcher_pid;
    mn->mon_id = mon_id;
    mn->prev = NULL;
    mn->next = target->monitors_in;
    if (target->monitors_in) target->monitors_in->prev = mn;
    target->monitors_in = mn;
    target->monitor_in_count++;
}

void rt_mon_in_remove_local(InstarProc *target, uint64_t watcher_pid, uint64_t mon_id) {
    if (!target || mon_id == 0) return;
    RtSched *s = rt_sched;
    for (RtMonInNode *mn = target->monitors_in; mn; mn = mn->next) {
        if (mn->mon_id == mon_id && (watcher_pid == 0 || mn->watcher_pid == watcher_pid)) {
            if (mn->prev) mn->prev->next = mn->next;
            else target->monitors_in = mn->next;
            if (mn->next) mn->next->prev = mn->prev;
            mn->prev = NULL;
            target->monitor_in_count--;
            if (s) {
                mn->next = s->mon_in_free;
                s->mon_in_free = mn;
            } else {
                free(mn);
            }
            return;
        }
    }
}

void rt_mon_deliver_down_local(RtSched *w, uint64_t watcher_pid, uint64_t mon_id,
                               V reason, LmHeap *transit) {
    InstarProc *watcher = rt_lookup_local(v_pid_make(watcher_pid));
    if (!watcher || watcher->state == PROC_DEAD || watcher->state == PROC_EXITING) {
        if (transit) rt_reap_or_destroy_heap(w, transit);
        return;
    }
    RtMonitor *found = NULL;
    for (RtMonitor *m = watcher->monitors_out; m; m = m->w_next) {
        if (m->id == mon_id && m->active) {
            found = m;
            break;
        }
    }
    // If watcher already called demonitor(mon_ref), discard raced Down cleanly!
    if (!found) {
        if (transit) rt_reap_or_destroy_heap(w, transit);
        return;
    }

    V tagger = found->tagger;
    rt_mon_unlink_watcher(watcher, found);
    rt_mon_release(found);

    V w_reason = reason;
    if (transit) {
        size_t ad = lm_heap_adopt_young(watcher->heap, transit);
        rt_charge_arrived(watcher, (int64_t)ad);
    } else {
        int64_t before = lm_heap_live_bytes(watcher->heap);
        w_reason = lm_copy_to_heap(watcher->heap, reason);
        if (watcher != w->current)
            rt_charge_arrived(watcher, lm_heap_live_bytes(watcher->heap) - before);
    }
    rt_proc_publish_snap(watcher);
    rt_queue_signal_local(watcher, tagger, w_reason, mon_id);
}

RtMonitor *rt_mon_alloc_for_watcher(InstarProc *watcher, V tagger_fn, uintptr_t *packed_out) {
    tagger_fn = lm_copy_to_heap(watcher->heap, tagger_fn);
    RtMonitor *m = rt_mon_alloc(packed_out);
    m->tagger = tagger_fn;
    m->active = true;
    m->watcher_pid = watcher->packed_pid;
    m->w_next = watcher->monitors_out;
    if (watcher->monitors_out) watcher->monitors_out->w_prev = m;
    watcher->monitors_out = m;
    watcher->monitor_out_count++;
    return m;
}
V rt_link(V pid) {
    if (!rt_sched || !rt_sched->current) return VUNIT;
    InstarProc *self = rt_sched->current;
    if (pid.kind != V_PID) {
        rt_deliver_exit_local(self, rt_exit_custom("noproc"), false);
        rt_drain_signals(self);
        return VUNIT;
    }
    uint64_t target_packed = (uint64_t)pid.i;
    if (target_packed == self->packed_pid) return VUNIT;

    int hw = rt_pid_home_worker(target_packed);
    if (hw < 0) {
        rt_deliver_exit_local(self, rt_exit_custom("noproc"), false);
        rt_drain_signals(self);
        return VUNIT;
    }
    if (hw == (int)rt_sched->worker_id) {
        InstarProc *target = rt_lookup_local(pid);
        if (!target) {
            rt_deliver_exit_local(self, rt_exit_custom("noproc"), false);
            rt_drain_signals(self);
            return VUNIT;
        }
        rt_link_add_local(self, target_packed);
        rt_link_add_local(target, self->packed_pid);
        rt_proc_publish_snap(self);
        rt_proc_publish_snap(target);
        return VUNIT;
    }

    if (!rt_link_has_local(self, target_packed)) {
        rt_link_add_local(self, target_packed);
        rt_proc_publish_snap(self);
        RtEnvelope env = {
            .op = ENV_LINK_REQ,
            .src_worker = rt_sched->worker_id,
            .target_pid = target_packed,
            .aux_u64 = self->packed_pid,
        };
        rt_mesh_send((uint16_t)hw, &env);
    }
    return VUNIT;
}

// Link the current supervisor to its child, so that the child stops when the supervisor does.
// The child's own exit is left to the supervisor's monitor. A supervisor that also got it as an
// exit signal could not tell a child that stopped from an order to stop itself.
void rt_link_child(V pid) {
    InstarProc *self = rt_sched->current;
    uint64_t packed = (uint64_t)pid.i;
    int hw = rt_pid_home_worker(packed);
    bool local = hw == (int)rt_sched->worker_id;
    InstarProc *child = local ? rt_lookup_local(pid) : NULL;
    if (hw < 0 || (local && !child)) return;
    rt_link_add_local(self, packed);
    for (RtLinkNode *n = self->links; n; n = n->next) {
        if (n->peer_pid == packed) n->to_child = true;
    }
    rt_proc_publish_snap(self);
    if (local) {
        rt_link_add_local(child, self->packed_pid);
        rt_proc_publish_snap(child);
        return;
    }
    RtEnvelope env = {
        .op = ENV_LINK_REQ,
        .src_worker = rt_sched->worker_id,
        .target_pid = packed,
        .aux_u64 = self->packed_pid,
    };
    rt_mesh_send((uint16_t)hw, &env);
}

V rt_unlink(V pid) {
    if (!rt_sched || !rt_sched->current || pid.kind != V_PID) return VUNIT;
    InstarProc *self = rt_sched->current;
    uint64_t target_packed = (uint64_t)pid.i;
    if (rt_link_remove_local(self, target_packed))
        rt_proc_publish_snap(self);

    int hw = rt_pid_home_worker(target_packed);
    if (hw < 0) return VUNIT;
    if (hw == (int)rt_sched->worker_id) {
        InstarProc *target = rt_lookup_local(pid);
        if (target && rt_link_remove_local(target, self->packed_pid))
            rt_proc_publish_snap(target);
        return VUNIT;
    }
    RtEnvelope env = {
        .op = ENV_UNLINK_REQ,
        .src_worker = rt_sched->worker_id,
        .target_pid = target_packed,
        .aux_u64 = self->packed_pid,
    };
    rt_mesh_send((uint16_t)hw, &env);
    return VUNIT;
}

V rt_monitor(V target_pid, V tagger_fn) {
    if (!rt_sched || !rt_sched->current) rt_panic("monitor() called outside actor");
    InstarProc *watcher = rt_sched->current;
    tagger_fn = lm_copy_to_heap(watcher->heap, tagger_fn);
    uintptr_t packed = 0;
    RtMonitor *m = rt_mon_alloc(&packed);
    uint64_t mid = m->id;

    if (target_pid.kind != V_PID) {
        rt_mon_release(m);
        rt_queue_signal(watcher, tagger_fn, rt_exit_custom("noproc"), mid);
        return v_resource(RT_RES_MONITOR, (void *)packed);
    }

    uint64_t target_packed = (uint64_t)target_pid.i;
    int hw = rt_pid_home_worker(target_packed);
    if (hw < 0) {
        rt_mon_release(m);
        rt_queue_signal(watcher, tagger_fn, rt_exit_custom("noproc"), mid);
        return v_resource(RT_RES_MONITOR, (void *)packed);
    }

    m->tagger = tagger_fn;
    m->active = true;
    m->watcher_pid = watcher->packed_pid;
    m->target_pid = target_packed;
    m->w_next = watcher->monitors_out;
    if (watcher->monitors_out) watcher->monitors_out->w_prev = m;
    watcher->monitors_out = m;
    watcher->monitor_out_count++;
    rt_proc_publish_snap(watcher);

    if (hw == (int)rt_sched->worker_id) {
        InstarProc *target = rt_lookup_local(target_pid);
        if (!target || target->state == PROC_DEAD || target->state == PROC_EXITING) {
            rt_mon_unlink_watcher(watcher, m);
            rt_mon_release(m);
            rt_proc_publish_snap(watcher);
            rt_queue_signal(watcher, tagger_fn, rt_exit_custom("noproc"), mid);
            return v_resource(RT_RES_MONITOR, (void *)packed);
        }
        rt_mon_in_add_local(target, watcher->packed_pid, mid);
        rt_proc_publish_snap(target);
    } else {
        RtEnvelope env = {
            .op = ENV_MON_REQ,
            .src_worker = rt_sched->worker_id,
            .target_pid = target_packed,
            .aux_u64 = watcher->packed_pid,
            .val1 = vi((int64_t)mid),
        };
        rt_mesh_send((uint16_t)hw, &env);
    }
    return v_resource(RT_RES_MONITOR, (void *)packed);
}

V rt_demonitor(V mon_ref) {
    if (!rt_sched || !rt_sched->current) return VUNIT;
    if (mon_ref.kind != V_RESOURCE || v_res_kind(mon_ref) != RT_RES_MONITOR)
        return VUNIT;
    uintptr_t packed = (uintptr_t)v_res_ptr(mon_ref);
    uint16_t ww = (uint16_t)((packed >> 24) & 0xFFU);
    if (packed == 0 || ww != rt_sched->worker_id)
        return VUNIT;
    uint64_t mid = (uint64_t)packed;

    InstarProc *self = rt_sched->current;
    // Let the scheduler deliver pending Downs so demonitor can flush them too.
    rt_mesh_yield_for_inbox(rt_sched);

    RtMonitor *m = rt_mon_lookup_local(mon_ref);
    if (m) {
        if (m->watcher_pid != self->packed_pid)
            return VUNIT;
        uint64_t target_packed = m->target_pid;
        if (m->active) {
            rt_mon_unlink_watcher(self, m);
            rt_proc_publish_snap(self);
            if (target_packed != 0) {
                int hw = rt_pid_home_worker(target_packed);
                if (hw >= 0) {
                    if (hw == (int)rt_sched->worker_id) {
                        InstarProc *tlp = rt_lookup_local(v_pid_make(target_packed));
                        if (tlp) {
                            rt_mon_in_remove_local(tlp, self->packed_pid, mid);
                            rt_proc_publish_snap(tlp);
                        }
                    } else {
                        RtEnvelope env = {
                            .op = ENV_DEMON_REQ,
                            .src_worker = rt_sched->worker_id,
                            .target_pid = target_packed,
                            .aux_u64 = self->packed_pid,
                            .val1 = vi((int64_t)mid),
                        };
                        rt_mesh_send((uint16_t)hw, &env);
                    }
                }
            }
        }
        rt_mon_release(m);
    }
    // Always flush any pending Down/noproc signal tagged with mid, even if m already fired & recycled!
    rt_flush_monitor_signals(self, mid);
    return VUNIT;
}

V rt_trap_exit(V tagger_fn) {
    if (!rt_sched || !rt_sched->current) rt_panic("trap_exit() called outside actor");
    InstarProc *self = rt_sched->current;
    self->trapping_exit = true;
    self->trap_tagger = lm_copy_to_heap(self->heap, tagger_fn);
    return VUNIT;
}

void rt_monitors_and_links_on_exit(InstarProc *p, V reason) {
    RtSched *s = rt_sched;
    // 1. Fire incoming monitors watching this exiting process
    while (p->monitors_in) {
        RtMonInNode *mn = p->monitors_in;
        p->monitors_in = mn->next;
        if (p->monitors_in) p->monitors_in->prev = NULL;
        p->monitor_in_count--;
        uint64_t wpid = mn->watcher_pid;
        uint64_t mid = mn->mon_id;
        if (s) {
            mn->prev = NULL;
            mn->next = s->mon_in_free;
            s->mon_in_free = mn;
        } else {
            free(mn);
        }

        int whw = rt_pid_home_worker(wpid);
        if (whw < 0) continue;
        if (s && whw == (int)s->worker_id) {
            rt_mon_deliver_down_local(s, wpid, mid, reason, NULL);
        } else {
            LmHeap *th = NULL;
            V isolated_r = reason;
            if (lm_is_managed(reason)) {
                th = lm_heap_new(LM_ALLOC_HEAP, 0);
                isolated_r = lm_copy_to_heap(th, reason);
            }
            RtEnvelope env = {
                .op = ENV_MON_DOWN,
                .src_worker = s ? s->worker_id : 0,
                .target_pid = wpid,
                .aux_u64 = mid,
                .transit_ptr = th,
                .val1 = isolated_r,
            };
            rt_mesh_send((uint16_t)whw, &env);
        }
    }

    // 2. Cancel outgoing monitors owned by this exiting process
    while (p->monitors_out) {
        RtMonitor *m = p->monitors_out;
        uint64_t tpid = m->target_pid;
        uint64_t mid = m->id;
        rt_mon_unlink_watcher(p, m);
        rt_mon_release(m);
        int thw = rt_pid_home_worker(tpid);
        if (thw >= 0) {
            if (s && thw == (int)s->worker_id) {
                InstarProc *tlp = rt_lookup_local(v_pid_make(tpid));
                if (tlp)
                    rt_mon_in_remove_local(tlp, p->packed_pid, mid);
            } else {
                RtEnvelope env = {
                    .op = ENV_DEMON_REQ,
                    .src_worker = s ? s->worker_id : 0,
                    .target_pid = tpid,
                    .aux_u64 = p->packed_pid,
                    .val1 = vi((int64_t)mid),
                };
                rt_mesh_send((uint16_t)thw, &env);
            }
        }
    }

    // 3. Propagate exit signals to linked peers (Killed propagates as trappable Killed)
    while (p->links) {
        RtLinkNode *ln = p->links;
        uint64_t peer_pid = ln->peer_pid;
        p->links = ln->next;
        if (p->links) p->links->prev = NULL;
        free(ln);
        p->link_count--;
        rt_deliver_exit_pid(peer_pid, reason, false, true, p->packed_pid);
    }
}
