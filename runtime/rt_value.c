#include "rt_internal.h"
#include "../utf8.h"
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Common Instar value constructors
// ---------------------------------------------------------------------------
V rt_ok(V val) { return tag("Ok", 1, &val); }
V rt_err(V err) { return tag("Err", 1, &err); }
V rt_some(V val) { return tag("Some", 1, &val); }
V rt_none(void) { return tag("None", 0, NULL); }

// Copy text with U+FFFD in place of every byte that is not UTF-8, and return its length.
static size_t utf8_repair(const char *s, size_t len, char *out) {
    size_t n = 0;
    for (size_t i = 0; i < len;) {
        size_t k = 1;
        while (k <= 4 && i + k <= len && !instar_valid_utf8((const unsigned char *)s + i, k)) k++;
        bool valid = k <= 4 && i + k <= len;
        size_t width = valid ? k : 3;
        if (out) memcpy(out + n, valid ? s + i : "\xEF\xBF\xBD", width);
        n += width;
        i += valid ? k : 1;
    }
    return n;
}

V rt_text(const char *s, size_t len) {
    if (instar_valid_utf8((const unsigned char *)s, len)) return literal(s, len);
    char *out;
    V v = lm_text_sized(utf8_repair(s, len, NULL), &out);
    utf8_repair(s, len, out);
    return v;
}

V rt_exit_normal(void) { return tag("Normal", 0, NULL); }
V rt_exit_shutdown(void) { return tag("Shutdown", 0, NULL); }
V rt_exit_killed(void) { return tag("Killed", 0, NULL); }
V rt_exit_oom(void) { return tag("OutOfMemory", 0, NULL); }
V rt_exit_mailbox_overflow(void) { return tag("MailboxOverflow", 0, NULL); }

V rt_exit_panic(const char *msg) {
    V s = vs(msg ? msg : "panic");
    return tag("Panic", 1, &s);
}

V rt_exit_custom(const char *msg) {
    V s = vs(msg ? msg : "");
    return tag("Custom", 1, &s);
}

V rt_exit_node_down(const char *node_name) {
    V n = vs(node_name ? node_name : "");
    V nid = tag("NodeId", 1, &n);
    return tag("NodeDown", 1, &nid);
}

// ---------------------------------------------------------------------------
// Chunked Reduction-Charged Structural Equality (16 KiB / 256 B chunks)
// ---------------------------------------------------------------------------
static bool rt_equal_chunked_rec(V a, V b, int32_t *chunk_bytes) {
    // This walk can yield, so it keeps no frames outside the actor's own stack.
    rt_check_stack(16384);
    if (a.kind != b.kind) return false;
    switch (a.kind) {
    case V_UNIT: return true;
    case V_INT:
    case V_BOOL:
    case V_DURATION:
    case V_PID:
        return a.i == b.i;
    case V_FLOAT:
        return a.f == b.f;
    case V_STRING:
    case V_BYTES: {
        size_t la = (size_t)size(a);
        size_t lb = (size_t)size(b);
        if (la != lb) return false;
        const uint8_t *pa = (const uint8_t *)str(a);
        const uint8_t *pb = (const uint8_t *)str(b);
        size_t off = 0;
        while (off < la) {
            size_t step = la - off;
            if (step > 16384) step = 16384;
            if (memcmp(pa + off, pb + off, step) != 0) return false;
            off += step;
            int32_t cost = (int32_t)((step + 255) / 256);
            rt_charge(cost);
        }
        return true;
    }
    case V_TAG: {
        if (strcmp(name(a), name(b)) != 0) return false;
        int n = size(a);
        if (n != size(b)) return false;
        *chunk_bytes += 32;
        if (*chunk_bytes >= 256) {
            rt_charge(*chunk_bytes / 256);
            *chunk_bytes %= 256;
        }
        for (int i = 0; i < n; i++) {
            if (!rt_equal_chunked_rec(at(a, i), at(b, i), chunk_bytes)) return false;
        }
        return true;
    }
    case V_LIST:
    case V_TUPLE: {
        int n = size(a);
        if (n != size(b)) return false;
        for (int i = 0; i < n; i++) {
            *chunk_bytes += 16;
            if (*chunk_bytes >= 256) {
                rt_charge(*chunk_bytes / 256);
                *chunk_bytes %= 256;
            }
            if (!rt_equal_chunked_rec(at(a, i), at(b, i), chunk_bytes)) return false;
        }
        return true;
    }
    default:
        rt_charge(1);
        return equal(a, b);
    }
}

bool rt_equal_chunked(V a, V b) {
    V roots[2] = { a, b };
    RT_GC_PUSH(frame, roots, 2);
    int32_t chunk = 0;
    bool res = rt_equal_chunked_rec(roots[0], roots[1], &chunk);
    RT_GC_POP(frame);
    return res;
}

// ---------------------------------------------------------------------------
// Precise GC Root Walker (called by value.c during collections)
// ---------------------------------------------------------------------------
static void rt_mark_proc_roots(InstarProc *p, bool is_current) {
    if (!p) return;
    if (!is_current) {
        lm_mark_stack(p->saved_lm_top);
    }
    if (p->entry_is_closure) lm_mark(p->entry_closure);
    for (int i = 0; i < p->spawn_argc; i++) lm_mark(p->spawn_args[i]);
    for (RtMsgNode *m = p->user_q.head; m; m = m->next) lm_mark(m->msg);
    for (RtMsgNode *m = p->ctrl_q.head; m; m = m->next) lm_mark(m->msg);
    for (RtIncomingCopy *ic = p->incoming_copies; ic; ic = ic->next) lm_mark(ic->root);
    for (RtSignalNode *sn = p->sig_head; sn; sn = sn->next) {
        lm_mark(sn->tagger);
        lm_mark(sn->reason);
    }
    for (RtMonitor *mon = p->monitors_out; mon; mon = mon->w_next) {
        lm_mark(mon->tagger);
    }
    if (p->trapping_exit) lm_mark(p->trap_tagger);
    if (p->pending_fatal_exit) lm_mark(p->pending_fatal_reason);
    lm_mark(p->exit_reason);
    for (RtCallSlot *cs = p->active_call; cs; cs = cs->prev_active) {
        uint64_t gs = atomic_load_explicit(&cs->gen_state, memory_order_acquire);
        RtCallState cst = (RtCallState)(gs & 0xFFU);
        if ((cst == CALL_REPLIED || cst == CALL_EXITED || cst == CALL_NETDOWN) &&
            cs->outcome_heap == NULL) {
            lm_mark(cs->reply_val);
            lm_mark(cs->exit_reason);
        }
    }
    if (p->has_ext_roots) {
        rt_sup_actor_roots(p);
        rt_dist_actor_roots(p);
        rt_upgrade_actor_roots(p);
        rt_sys_actor_roots(p);
    }
}

void rt_current_roots(void) {
    RtSched *s = rt_sched;
    if (!s || !s->current) return;
    // lm_top is already marked by value.c; mark only this actor's own runtime state!
    rt_mark_proc_roots(s->current, true);
}

void rt_roots(void) {
    RtSched *s = rt_sched;
    if (s) {
        for (InstarProc *p = s->alive_head; p; p = p->alive_next) {
            lm_mark(p->exit_reason);
        }
    }
    rt_data_roots();
    rt_sup_roots();
    rt_dist_roots();
    rt_upgrade_roots();
    rt_sys_roots();
}
