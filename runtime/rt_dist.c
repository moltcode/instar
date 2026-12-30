#include "rt_internal.h"
#include <sched.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Extension Profile A: Two-Node Distribution & Canonical Schema Verification
// ---------------------------------------------------------------------------

#define RT_DIST_SCHEMA_LRU_CAP 4096

typedef struct RtSchemaLruEntry {
    uint64_t hash;
    char *schema;
    struct RtSchemaLruEntry *prev;
    struct RtSchemaLruEntry *next;
} RtSchemaLruEntry;

// Marks a monitor that a disconnect has to fire. Its RtMonitor owns it and frees it on release.
// `node` is the watching side, or NULL once the record is off that node's list.
struct RtDistRemoteMon {
    uint64_t watcher_pid;
    uint64_t mon_id;
    RtDistNode *node;
    const RtDistNode *remote_node;
    RtDistRemoteMon *prev;
    RtDistRemoteMon *next;
};

typedef struct RtDistInflightCall {
    uint64_t id;
    uintptr_t tok_packed;
    uint64_t caller_pid;
    const RtDistNode *remote_node;
    struct RtDistInflightCall *prev;
    struct RtDistInflightCall *next;
} RtDistInflightCall;

typedef struct RtPeerLink {
    RtDistNode *peer;
    uint64_t peer_incarnation;
    bool connected;
    RtSchemaLruEntry *lru_head;
    RtSchemaLruEntry *lru_tail;
    int lru_len;
    struct RtPeerLink *next;
} RtPeerLink;

// A remote PID in a program holds the export's id and never its address, because the program
// can keep that PID after the node is destroyed.
typedef struct RtDistExport {
    uint64_t id;
    struct RtDistExport *next_by_id;
    RtDistNode *owner_node;
    uint64_t incarnation;
    V local_pid;
    uint64_t schema_hash;
    char *canonical_schema;
    struct RtDistExport *next;
} RtDistExport;

struct RtDistNode {
    char *name;
    char *auth_token;
    uint64_t incarnation;
    RtPeerLink *peers;
    RtDistExport *exports;
    RtDistRemoteMon *remote_mons;
    RtDistInflightCall *inflight_calls;
    RtDistNode *next;
};

static _Atomic uint32_t g_dist_busy = 0;
static RtDistNode *g_dist_nodes = NULL;
static uint64_t g_dist_incarnation_seq = 1;
static uint64_t g_dist_id_seq = 1; // exports and calls
enum { DIST_EXPORT_BUCKETS = 256 };
static RtDistExport *g_dist_exports[DIST_EXPORT_BUCKETS];

static inline void dist_lock(void) {
    uint32_t exp = 0;
    while (!atomic_compare_exchange_weak_explicit(&g_dist_busy, &exp, 1U,
                                                  memory_order_acquire, memory_order_relaxed)) {
        exp = 0;
        sched_yield();
    }
}

static inline void dist_unlock(void) {
    atomic_store_explicit(&g_dist_busy, 0U, memory_order_release);
}

static uint64_t fnv1a_64(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static V dist_node_id(const char *node_name) {
    V nm = vs(node_name);
    return tag("NodeId", 1, &nm);
}

static bool dist_node_exists(const RtDistNode *node) {
    for (RtDistNode *n = g_dist_nodes; n; n = n->next) {
        if (n == node) return true;
    }
    return false;
}

static RtDistExport **dist_export_link(uint64_t id) {
    RtDistExport **pp = &g_dist_exports[id % DIST_EXPORT_BUCKETS];
    while (*pp && (*pp)->id != id) pp = &(*pp)->next_by_id;
    return pp;
}

static void peer_lru_clear(RtPeerLink *pl) {
    RtSchemaLruEntry *e = pl->lru_head;
    while (e) {
        RtSchemaLruEntry *nx = e->next;
        free(e->schema);
        free(e);
        e = nx;
    }
    pl->lru_head = pl->lru_tail = NULL;
    pl->lru_len = 0;
}

static bool peer_lru_check_and_insert(RtPeerLink *pl, uint64_t sender_hash, const char *sender_schema,
                                      uint64_t target_hash, const char *target_schema) {
    if (sender_hash != target_hash) return false;

    for (RtSchemaLruEntry *e = pl->lru_head; e; e = e->next) {
        if (e->hash == sender_hash && strcmp(e->schema, sender_schema) == 0) {
            if (strcmp(sender_schema, target_schema) != 0) return false;
            if (e != pl->lru_head) {
                if (e->prev) e->prev->next = e->next;
                if (e->next) e->next->prev = e->prev;
                if (e == pl->lru_tail) pl->lru_tail = e->prev;
                e->prev = NULL;
                e->next = pl->lru_head;
                if (pl->lru_head) pl->lru_head->prev = e;
                pl->lru_head = e;
            }
            return true;
        }
    }

    if (strcmp(sender_schema, target_schema) != 0)
        return false;

    if (pl->lru_len >= RT_DIST_SCHEMA_LRU_CAP && pl->lru_tail) {
        RtSchemaLruEntry *evict = pl->lru_tail;
        pl->lru_tail = evict->prev;
        if (pl->lru_tail) pl->lru_tail->next = NULL;
        else pl->lru_head = NULL;
        free(evict->schema);
        free(evict);
        pl->lru_len--;
    }

    RtSchemaLruEntry *ne = (RtSchemaLruEntry *)calloc(1, sizeof(RtSchemaLruEntry));
    ne->hash = sender_hash;
    ne->schema = strdup(sender_schema);
    ne->next = pl->lru_head;
    if (pl->lru_head) pl->lru_head->prev = ne;
    else pl->lru_tail = ne;
    pl->lru_head = ne;
    pl->lru_len++;
    return true;
}

static RtPeerLink *node_find_peer(RtDistNode *a, RtDistNode *b) {
    for (RtPeerLink *pl = a->peers; pl; pl = pl->next) {
        if (pl->peer == b) return pl;
    }
    return NULL;
}

RtDistNode *rt_dist_node_create(const char *name, const char *auth_token) {
    RtDistNode *n = (RtDistNode *)calloc(1, sizeof(RtDistNode));
    n->name = strdup(name ? name : "node");
    n->auth_token = strdup(auth_token ? auth_token : "");
    dist_lock();
    n->incarnation = g_dist_incarnation_seq++;
    n->next = g_dist_nodes;
    g_dist_nodes = n;
    dist_unlock();
    return n;
}

// What a disconnect reports once the lock is released: the calls that were waiting on `gone`
// and the monitors that were watching it. Everything is copied, because by then both nodes and
// every monitor record may be freed.
typedef struct DistDown {
    char *gone;
    RtDistInflightCall *calls;
    struct { uint64_t watcher_pid, mon_id; } *mons;
    size_t mon_count;
    struct DistDown *next;
} DistDown;

// Call this and the next two functions with the lock held.
static void dist_unlink_mon(RtDistRemoteMon *rm) {
    if (rm->prev) rm->prev->next = rm->next;
    else rm->node->remote_mons = rm->next;
    if (rm->next) rm->next->prev = rm->prev;
    rm->prev = rm->next = NULL;
    rm->node = NULL;
}

static void dist_collect_down(RtDistNode *local, RtDistNode *remote, DistDown **downs) {
    DistDown *d = (DistDown *)calloc(1, sizeof(DistDown));
    d->gone = strdup(remote->name);
    for (RtDistInflightCall *ic = local->inflight_calls, *nx; ic; ic = nx) {
        nx = ic->next;
        if (ic->remote_node != remote) continue;
        if (ic->prev) ic->prev->next = ic->next;
        else local->inflight_calls = ic->next;
        if (ic->next) ic->next->prev = ic->prev;
        ic->prev = NULL;
        ic->next = d->calls;
        d->calls = ic;
    }
    size_t cap = 0;
    for (RtDistRemoteMon *rm = local->remote_mons, *nx; rm; rm = nx) {
        nx = rm->next;
        if (rm->remote_node != remote) continue;
        if (d->mon_count == cap) {
            cap = cap ? cap * 2 : 8;
            d->mons = realloc(d->mons, cap * sizeof(*d->mons));
        }
        d->mons[d->mon_count].watcher_pid = rm->watcher_pid;
        d->mons[d->mon_count++].mon_id = rm->mon_id;
        dist_unlink_mon(rm);
    }
    d->next = *downs;
    *downs = d;
}

static void dist_disconnect_locked(RtDistNode *a, RtDistNode *b, DistDown **downs) {
    RtPeerLink *links[2] = { node_find_peer(a, b), node_find_peer(b, a) };
    for (int i = 0; i < 2; i++) {
        if (!links[i]) continue;
        links[i]->connected = false;
        peer_lru_clear(links[i]);
    }
    dist_collect_down(a, b, downs);
    dist_collect_down(b, a, downs);
}

static void dist_report_downs(DistDown *downs);

void rt_dist_node_destroy(RtDistNode *node) {
    if (!node) return;
    DistDown *downs = NULL;
    dist_lock();
    RtDistNode **pp = &g_dist_nodes;
    while (*pp && *pp != node) pp = &(*pp)->next;
    if (!*pp) { // another thread destroyed it first
        dist_unlock();
        return;
    }
    *pp = node->next;
    // Nothing outside the node may point at it once the lock is released.
    for (RtDistNode *other = g_dist_nodes; other; other = other->next) {
        for (RtPeerLink **pl = &other->peers; *pl; pl = &(*pl)->next) {
            if ((*pl)->peer != node) continue;
            if ((*pl)->connected) dist_disconnect_locked(node, other, &downs);
            RtPeerLink *gone = *pl;
            *pl = gone->next;
            peer_lru_clear(gone);
            free(gone);
            break;
        }
    }
    for (RtDistExport *ex = node->exports; ex; ex = ex->next)
        *dist_export_link(ex->id) = ex->next_by_id;
    dist_unlock();
    dist_report_downs(downs);

    while (node->peers) {
        RtPeerLink *pl = node->peers;
        node->peers = pl->next;
        peer_lru_clear(pl);
        free(pl);
    }
    while (node->exports) {
        RtDistExport *ex = node->exports;
        node->exports = ex->next;
        free(ex->canonical_schema);
        free(ex);
    }
    free(node->name);
    free(node->auth_token);
    free(node);
}

uint64_t rt_dist_incarnation(RtDistNode *node) {
    if (!node) return 0;
    dist_lock();
    uint64_t inc = dist_node_exists(node) ? node->incarnation : 0;
    dist_unlock();
    return inc;
}

bool rt_dist_connect(RtDistNode *a, RtDistNode *b, const char *auth_token) {
    if (!a || !b || a == b || !auth_token) return false;
    dist_lock();
    if (!dist_node_exists(a) || !dist_node_exists(b) || strcmp(a->auth_token, auth_token) != 0 ||
        strcmp(b->auth_token, auth_token) != 0) {
        dist_unlock();
        return false;
    }
    RtPeerLink *pa = node_find_peer(a, b);
    RtPeerLink *pb = node_find_peer(b, a);
    if ((pa && !pa->connected) || (pb && !pb->connected)) {
        a->incarnation = g_dist_incarnation_seq++;
        b->incarnation = g_dist_incarnation_seq++;
    }

    if (!pa) {
        pa = (RtPeerLink *)calloc(1, sizeof(RtPeerLink));
        pa->peer = b;
        pa->next = a->peers;
        a->peers = pa;
    }
    if (!pb) {
        pb = (RtPeerLink *)calloc(1, sizeof(RtPeerLink));
        pb->peer = a;
        pb->next = b->peers;
        b->peers = pb;
    }
    peer_lru_clear(pa);
    peer_lru_clear(pb);
    pa->peer_incarnation = b->incarnation;
    pb->peer_incarnation = a->incarnation;
    pa->connected = true;
    pb->connected = true;
    dist_unlock();
    return true;
}

static void dist_wake_caller(uint16_t caller_w, uint64_t caller_pid) {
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

static void dist_report_down(DistDown *d) {
    while (d->calls) {
        RtDistInflightCall *cur = d->calls;
        d->calls = cur->next;
        uint32_t tgen = 0;
        RtCallSlot *slot = rt_call_slot_lookup_packed(cur->tok_packed, &tgen);
        if (slot) {
            uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
            if (gs == rt_call_pack_gs(tgen, CALL_OPEN)) {
                if (rt_call_slot_expired_gen(slot, tgen)) {
                    uint64_t exp = rt_call_pack_gs(tgen, CALL_OPEN);
                    if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                                rt_call_pack_gs(tgen, CALL_TIMEDOUT),
                                                                memory_order_acq_rel, memory_order_acquire))
                        dist_wake_caller(slot->caller_worker, cur->caller_pid);
                } else {
                    RtSlot *cst = rt_slot_lookup_live(cur->caller_pid);
                    InstarProc *caller_lp = (rt_sched && slot->caller_worker == rt_sched->worker_id)
                        ? rt_lookup_local(v_pid_make(cur->caller_pid))
                        : NULL;
                    LmHeap *th = NULL;
                    V nid_val = VUNIT;
                    if (caller_lp) {
                        int64_t before = lm_heap_live_bytes(caller_lp->heap);
                        nid_val = lm_copy_to_heap(caller_lp->heap, dist_node_id(d->gone));
                        if (caller_lp != rt_sched->current)
                            rt_charge_arrived(caller_lp, lm_heap_live_bytes(caller_lp->heap) - before);
                    } else {
                        th = lm_heap_new(LM_ALLOC_HEAP, 0);
                        LmHeap *prev = lm_set_heap(th);
                        nid_val = dist_node_id(d->gone);
                        lm_set_heap(prev);
                        if (cst) {
                            rt_slot_add_inflight(cst, rt_pid_gen24(cur->caller_pid),
                                                 lm_heap_live_bytes(th));
                        }
                    }
                    uint64_t exp = rt_call_pack_gs(tgen, CALL_OPEN);
                    if (atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                                rt_call_pack_gs(tgen, CALL_CLAIMING),
                                                                memory_order_acq_rel, memory_order_acquire)) {
                        slot->exit_reason = nid_val;
                        slot->outcome_heap = th;
                        atomic_store_explicit(&slot->gen_state, rt_call_pack_gs(tgen, CALL_NETDOWN), memory_order_release);
                        dist_wake_caller(slot->caller_worker, cur->caller_pid);
                    } else if (th) {
                        if (cst) {
                            rt_slot_add_inflight(cst, rt_pid_gen24(cur->caller_pid),
                                                 -lm_heap_live_bytes(th));
                        }
                        lm_heap_destroy(th);
                    }
                }
            }
        }
        free(cur);
    }

    for (size_t i = 0; i < d->mon_count; i++) {
        uint64_t watcher_pid = d->mons[i].watcher_pid, mon_id = d->mons[i].mon_id;
        int whw = rt_pid_home_worker(watcher_pid);
        if (whw < 0) continue;
        if (rt_sched && whw == (int)rt_sched->worker_id) {
            rt_mon_deliver_down_local(rt_sched, watcher_pid, mon_id, rt_exit_node_down(d->gone), NULL);
            continue;
        }
        LmHeap *th = lm_heap_new(LM_ALLOC_HEAP, 0);
        LmHeap *prev = lm_set_heap(th);
        V down_r = rt_exit_node_down(d->gone);
        lm_set_heap(prev);
        RtEnvelope env = {
            .op = ENV_MON_DOWN,
            .src_worker = rt_sched ? rt_sched->worker_id : 0,
            .target_pid = watcher_pid,
            .aux_u64 = mon_id,
            .transit_ptr = th,
            .val1 = down_r,
        };
        rt_mesh_send((uint16_t)whw, &env);
    }
}

static void dist_report_downs(DistDown *downs) {
    while (downs) {
        DistDown *d = downs;
        downs = d->next;
        dist_report_down(d);
        free(d->mons);
        free(d->gone);
        free(d);
    }
}

void rt_dist_disconnect(RtDistNode *a, RtDistNode *b) {
    if (!a || !b) return;
    DistDown *downs = NULL;
    dist_lock();
    if (dist_node_exists(a) && dist_node_exists(b)) dist_disconnect_locked(a, b, &downs);
    dist_unlock();
    dist_report_downs(downs);
}

V rt_dist_export_pid(RtDistNode *node, V local_pid, const char *canonical_schema, uint64_t schema_hash_override) {
    if (!node || !canonical_schema) rt_panic("rt_dist_export_pid invalid args");
    RtDistExport *ex = (RtDistExport *)calloc(1, sizeof(RtDistExport));
    ex->owner_node = node;
    ex->local_pid = local_pid;
    ex->canonical_schema = strdup(canonical_schema);
    ex->schema_hash = schema_hash_override ? schema_hash_override : fnv1a_64(canonical_schema);
    dist_lock();
    uint64_t id = ex->id = g_dist_id_seq++;
    bool exists = dist_node_exists(node);
    if (exists) {
        ex->incarnation = node->incarnation;
        ex->next = node->exports;
        node->exports = ex;
        *dist_export_link(id) = ex;
    }
    dist_unlock();
    if (!exists) { // the id then finds nothing, like any PID of a destroyed node
        free(ex->canonical_schema);
        free(ex);
    }
    return v_resource(RT_RES_DIST_PID, (void *)(uintptr_t)id);
}

typedef enum { DIST_ROUTED, DIST_GONE, DIST_DOWN, DIST_MISMATCH } DistRouteState;
// Everything a send, call or monitor needs from the node tables, copied out under one lock.
// `owner` may be freed as soon as the lock is released, so it is only ever compared.
typedef struct {
    DistRouteState state;
    V local_pid;
    const RtDistNode *owner;
    uint64_t incarnation;
    char *down_name; // the unreachable node's name, set for DIST_DOWN
} DistRoute;

// `sender_schema` is NULL when no message is sent, which skips the schema check.
static DistRoute dist_route(RtDistNode *from, V remote_pid, const char *sender_schema, uint64_t sender_hash) {
    DistRoute r = { .state = DIST_GONE, .local_pid = VUNIT };
    if (!from || remote_pid.kind != V_RESOURCE || v_res_kind(remote_pid) != RT_RES_DIST_PID) return r;
    if (sender_schema && !sender_hash) sender_hash = fnv1a_64(sender_schema);
    dist_lock();
    RtDistExport *ex = *dist_export_link((uint64_t)(uintptr_t)v_res_ptr(remote_pid));
    if (ex && dist_node_exists(from)) {
        RtPeerLink *pl = node_find_peer(from, ex->owner_node);
        if (!pl || !pl->connected) {
            r.state = DIST_DOWN;
            r.down_name = strdup(ex->owner_node->name);
        } else if (ex->incarnation == pl->peer_incarnation) {
            bool fits = !sender_schema || peer_lru_check_and_insert(pl, sender_hash, sender_schema,
                                                                    ex->schema_hash, ex->canonical_schema);
            r.state = fits ? DIST_ROUTED : DIST_MISMATCH;
            r.local_pid = ex->local_pid;
            r.owner = ex->owner_node;
            r.incarnation = ex->incarnation;
        }
    }
    dist_unlock();
    return r;
}

// The error for a route that is not DIST_ROUTED. `gone` is what the caller names a dead target.
static V dist_route_err(DistRoute r, const char *gone) {
    if (r.state == DIST_MISMATCH) return rt_err(tag("ProtocolMismatch", 0, NULL));
    if (r.state != DIST_DOWN) return rt_err(tag(gone, 0, NULL));
    V nid = dist_node_id(r.down_name ? r.down_name : "");
    free(r.down_name);
    return rt_err(tag("NodeUnreachable", 1, &nid));
}

// Call with the lock held. A route goes stale when its node disconnects, even if it reconnects.
static bool dist_route_is_current(RtDistNode *from, const DistRoute *r) {
    if (!dist_node_exists(from)) return false;
    for (RtPeerLink *pl = from->peers; pl; pl = pl->next) {
        if (pl->peer == r->owner) return pl->connected && pl->peer_incarnation == r->incarnation;
    }
    return false;
}

// Process-local values stay on their node. A payload nests as deeply as the program
// built it, so the walk keeps its own frames instead of using the actor's 256 KiB stack.
static bool dist_payload_is_sendable(V v) {
    enum { INLINE_FRAMES = 16 };
    typedef struct { V v; int next; } Frame;
    Frame first[INLINE_FRAMES], *frames = first;
    int n = 0, cap = INLINE_FRAMES;
    bool sendable = true;
    for (;;) {
        if (v.kind == V_FN || v.kind == V_RESOURCE || v.kind == V_BUFFER ||
            v.kind == V_REF || v.kind == V_DYN) {
            sendable = false;
            break;
        }
        if (v.kind == V_TAG || v.kind == V_LIST || v.kind == V_TUPLE ||
            v.kind == V_RECORD || v.kind == V_MAP) {
            if (n == cap) {
                Frame *grown = (Frame *)malloc((size_t)cap * 2 * sizeof(Frame));
                if (grown) memcpy(grown, frames, (size_t)n * sizeof(Frame));
                if (frames != first) free(frames);
                if (!grown) rt_oom();
                frames = grown;
                cap *= 2;
            }
            frames[n++] = (Frame){ v, 0 };
        }
        while (n > 0 && frames[n - 1].next >= size(frames[n - 1].v)) n--;
        if (n == 0) break;
        v = at(frames[n - 1].v, frames[n - 1].next++);
    }
    if (frames != first) free(frames);
    return sendable;
}

V rt_dist_send(RtDistNode *from_node, V remote_pid, const char *sender_schema, uint64_t sender_hash_override, V msg) {
    if (!sender_schema) return rt_err(tag("Dead", 0, NULL));
    if (!dist_payload_is_sendable(msg)) return rt_err(tag("ProtocolMismatch", 0, NULL));
    DistRoute r = dist_route(from_node, remote_pid, sender_schema, sender_hash_override);
    return r.state == DIST_ROUTED ? rt_send(r.local_pid, msg) : dist_route_err(r, "Dead");
}

// Returns the record's id, or 0 when the route went stale. A disconnect can free the record as
// soon as this returns.
static uint64_t dist_track_call(RtDistNode *from, const DistRoute *r, RtDistInflightCall *ic) {
    uint64_t id = 0;
    dist_lock();
    if (dist_route_is_current(from, r)) {
        id = ic->id = g_dist_id_seq++;
        ic->next = from->inflight_calls;
        if (from->inflight_calls) from->inflight_calls->prev = ic;
        from->inflight_calls = ic;
    }
    dist_unlock();
    return id;
}

static void dist_untrack_call(RtDistNode *from, uint64_t id) {
    dist_lock();
    RtDistInflightCall *ic = dist_node_exists(from) ? from->inflight_calls : NULL;
    while (ic && ic->id != id) ic = ic->next;
    if (ic) {
        if (ic->prev) ic->prev->next = ic->next;
        else from->inflight_calls = ic->next;
        if (ic->next) ic->next->prev = ic->prev;
    }
    dist_unlock();
    free(ic);
}

static void dist_end_call(InstarProc *self, RtCallSlot *slot) {
    self->active_call = slot->prev_active;
    slot->prev_active = NULL;
    rt_call_slot_release(slot);
}

V rt_dist_call(RtDistNode *from_node, V remote_pid, const char *sender_schema,
               uint64_t sender_hash_override, V msg_or_builder, int64_t timeout_ms) {
    if (!rt_sched || !rt_sched->current) rt_panic("rt_dist_call outside actor");
    if (timeout_ms <= 0) return rt_err(tag("Timeout", 0, NULL));

    if (!sender_schema) return rt_err(tag("NoProc", 0, NULL));
    DistRoute r = dist_route(from_node, remote_pid, sender_schema, sender_hash_override);
    if (r.state != DIST_ROUTED) return dist_route_err(r, "NoProc");
    if (r.local_pid.kind != V_PID)
        return rt_err(tag("NoProc", 0, NULL));
    uint64_t target_packed = (uint64_t)r.local_pid.i;
    if (!rt_pid_is_alive_raw(target_packed))
        return rt_err(tag("NoProc", 0, NULL));

    InstarProc *self = rt_sched->current;
    int64_t deadline = rt_deadline_add(rt_now_ms(), timeout_ms);
    V tok = VUNIT;
    RtCallSlot *slot = rt_call_slot_alloc(self, target_packed, &tok);
    uintptr_t tok_packed = (uintptr_t)tok.ptr;
    uint32_t slot_gen = slot->gen;
    atomic_store_explicit(&slot->deadline_ms, deadline, memory_order_relaxed);
    atomic_store_explicit(&slot->has_deadline, true, memory_order_release);
    slot->prev_active = self->active_call;
    self->active_call = slot;

    RtDistInflightCall *ic = (RtDistInflightCall *)calloc(1, sizeof(RtDistInflightCall));
    ic->tok_packed = tok_packed;
    ic->caller_pid = self->packed_pid;
    ic->remote_node = r.owner;
    uint64_t call_id = dist_track_call(from_node, &r, ic);
    if (!call_id) {
        free(ic);
        dist_end_call(self, slot);
        return dist_route_err(dist_route(from_node, remote_pid, sender_schema, sender_hash_override), "NoProc");
    }

    V msg = VUNIT;
    if (msg_or_builder.kind == V_FN) {
        msg = invoke(msg_or_builder, 1, &tok);
    } else if (msg_or_builder.kind == V_TAG) {
        int ar = size(msg_or_builder);
        V tmp[16];
        V *f = ar <= 16 ? tmp : (V *)malloc((size_t)(ar > 0 ? ar : 1) * sizeof(V));
        if (f != tmp) rt_hold(free, f);
        for (int i = 0; i < ar - 1; i++) f[i] = at(msg_or_builder, i);
        f[ar > 0 ? ar - 1 : 0] = tok;
        msg = tag(name(msg_or_builder), ar > 0 ? ar : 1, f);
        if (f != tmp) rt_release();
    }

    if (!dist_payload_is_sendable(msg)) {
        dist_untrack_call(from_node, call_id);
        dist_end_call(self, slot);
        return rt_err(tag("ProtocolMismatch", 0, NULL));
    }

    bool killed = false, aborted = false;
    if (!rt_send_to_pid_internal(target_packed, msg, slot, tok, &killed, &aborted)) {
        dist_untrack_call(from_node, call_id);
        dist_end_call(self, slot);
        if (killed) {
            V ov = rt_exit_mailbox_overflow();
            return rt_err(tag("Exited", 1, &ov));
        }
        if (aborted) return rt_err(tag("NoProc", 0, NULL));
        return rt_err(tag("MailboxFull", 0, NULL));
    }

    for (;;) {
        uint64_t gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
        if ((gs & 0xFFU) != CALL_OPEN) break;
        if (rt_now_ms() >= deadline) {
            uint64_t exp = rt_call_pack_gs(slot_gen, CALL_OPEN);
            (void)atomic_compare_exchange_strong_explicit(&slot->gen_state, &exp,
                                                          rt_call_pack_gs(slot_gen, CALL_TIMEDOUT),
                                                          memory_order_acq_rel, memory_order_acquire);
            break;
        }
        rt_timer_add(&self->timer, deadline);
        self->state = PROC_CALL_WAITING;
        rt_switch_to_sched(self);
    }
    rt_timer_cancel(&self->timer);
    dist_untrack_call(from_node, call_id);

    uint64_t final_gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    while ((final_gs & 0xFFU) == CALL_CLAIMING) {
        sched_yield();
        final_gs = atomic_load_explicit(&slot->gen_state, memory_order_acquire);
    }
    RtCallState st = (RtCallState)(final_gs & 0xFFU);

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
            rt_reap_or_destroy_heap(rt_sched, slot->outcome_heap);
        }
        slot->outcome_heap = NULL;
    }

    V got[] = {slot->reply_val, slot->exit_reason};
    dist_end_call(self, slot);
    RT_GC_PUSH(got_frame, got, 2);
    rt_room_for_arrived(self);
    RT_GC_POP(got_frame);
    V rv = got[0], ev = got[1];

    if (st == CALL_REPLIED) return rt_ok(rv);
    if (st == CALL_EXITED) return rt_err(tag("Exited", 1, &ev));
    if (st == CALL_NETDOWN) return rt_err(tag("NodeUnreachable", 1, &ev));
    if (st == CALL_NOPROC) return rt_err(tag("NoProc", 0, NULL));
    return rt_err(tag("Timeout", 0, NULL));
}

V rt_dist_monitor(RtDistNode *from_node, V remote_pid, V tagger_fn) {
    if (!rt_sched || !rt_sched->current) rt_panic("rt_dist_monitor outside actor");
    InstarProc *watcher = rt_sched->current;
    DistRoute r = dist_route(from_node, remote_pid, NULL, 0);
    if (r.state == DIST_DOWN) {
        rt_queue_signal(watcher, tagger_fn, rt_exit_node_down(r.down_name), 0);
        free(r.down_name);
        return VUNIT;
    }
    if (r.state != DIST_ROUTED) return rt_monitor(VUNIT, tagger_fn);

    V mref = rt_monitor(r.local_pid, tagger_fn);
    RtMonitor *m = rt_mon_lookup_local(mref);
    if (!m || !m->active) return mref; // the target was already gone and its Down is queued
    uint64_t mon_id = m->id;
    RtDistRemoteMon *rm = (RtDistRemoteMon *)calloc(1, sizeof(RtDistRemoteMon));
    rm->watcher_pid = watcher->packed_pid;
    rm->mon_id = mon_id;
    rm->remote_node = r.owner;
    dist_lock();
    bool current = dist_route_is_current(from_node, &r);
    if (current) {
        m->remote = rm;
        rm->node = from_node;
        rm->next = from_node->remote_mons;
        if (from_node->remote_mons) from_node->remote_mons->prev = rm;
        from_node->remote_mons = rm;
    }
    dist_unlock();
    if (current) return mref;

    // The node disconnected in between, too early for the disconnect to find this monitor.
    free(rm);
    r = dist_route(from_node, remote_pid, NULL, 0);
    rt_mon_deliver_down_local(rt_sched, watcher->packed_pid, mon_id,
                              r.state == DIST_DOWN ? rt_exit_node_down(r.down_name) : rt_exit_custom("noproc"), NULL);
    free(r.down_name);
    return mref;
}

void rt_dist_mon_release(RtDistRemoteMon *rm) {
    dist_lock();
    if (rm->node) dist_unlink_mon(rm);
    dist_unlock();
    free(rm);
}

int rt_dist_mon_count(RtDistNode *node) {
    int n = 0;
    dist_lock();
    if (dist_node_exists(node)) {
        for (RtDistRemoteMon *rm = node->remote_mons; rm; rm = rm->next) n++;
    }
    dist_unlock();
    return n;
}

int rt_dist_schema_cache_len(RtDistNode *node, RtDistNode *peer) {
    if (!node || !peer) return 0;
    dist_lock();
    RtPeerLink *pl = dist_node_exists(node) ? node_find_peer(node, peer) : NULL;
    int len = pl ? pl->lru_len : 0;
    dist_unlock();
    return len;
}

void rt_dist_roots(void) {
    // Tagger closures live in watcher->monitors_out on watcher's own worker.
}

void rt_dist_actor_roots(InstarProc *p) {
    (void)p;
}
