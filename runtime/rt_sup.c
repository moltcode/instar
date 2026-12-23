#include "rt_internal.h"
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Supervisor & DynamicSupervisor (BEAM-faithful typed supervision trees)
// Zero global lists: each supervisor actor owns its SupState via p->sup_state.
// ---------------------------------------------------------------------------

typedef enum {
    SUP_ONE_FOR_ONE = 0,
    SUP_ONE_FOR_ALL = 1,
    SUP_REST_FOR_ONE = 2,
} SupStrategy;

typedef enum {
    SUP_PERMANENT = 0,
    SUP_TRANSIENT = 1,
    SUP_TEMPORARY = 2,
} SupRestart;

enum { SUP_MAX_RESTARTS = 65536 }; // 512 KiB of restart times

typedef struct SupChild {
    char *id;
    V start_fn;
    SupRestart restart;
    int64_t shutdown_ms;
    V pid;
    V mon_ref;
    bool alive;
    bool stopping;
} SupChild;

struct SupState {
    bool is_dynamic;
    SupStrategy strategy;
    int64_t max_restarts;
    int64_t within_ms;

    SupChild *children;
    int child_count;
    int child_cap;
    int64_t dynamic_started; // names dynamic children in errors

    // Ring of the restarts inside the window: 8 bytes each, at most SUP_MAX_RESTARTS + 1.
    int64_t *restart_times;
    int restart_cap;
    int restart_head;
    int restart_len;

    V boot_reply_tok;
    bool booted;
};

static void sup_free(void *ud) {
    SupState *st = (SupState *)ud;
    if (!st) return;
    for (int i = 0; i < st->child_count; i++) {
        free(st->children[i].id);
    }
    free(st->children);
    free(st->restart_times);
    free(st);
}

static void sup_on_actor_exit(void *ud, V exiting_pid, V reason) {
    (void)exiting_pid;
    (void)reason;
    SupState *st = (SupState *)ud;
    sup_free(st);
}

void rt_sup_roots(void) {
    // Every active SupState is owned and rooted by its supervisor actor (p->sup_state).
}

void rt_sup_actor_roots(InstarProc *p) {
    SupState *st = p ? p->sup_state : NULL;
    if (!st) return;
    lm_mark(st->boot_reply_tok);
    for (int i = 0; i < st->child_count; i++) {
        lm_mark(st->children[i].start_fn);
        lm_mark(st->children[i].pid);
        lm_mark(st->children[i].mon_ref);
    }
}

void rt_sup_cleanup_all(void) {
    // Cleaned up via sup_on_actor_exit when supervisor actors exit during shutdown.
}

// ---------------------------------------------------------------------------
// Isolated child-factory launcher actor (catches start() panics cleanly)
// ---------------------------------------------------------------------------
static V sup_launcher_actor(V *env, V *args) {
    (void)env;
    V factory = args[0];
    int sel = -1;
    V req = rt_receive(-1, NULL, NULL, &sel);
    V rtok = at(req, 0);

    LmFrame f;
    V slots[2] = { factory, rtok };
    f.prev = lm_top;
    f.slots = slots;
    f.count = 2;
    lm_top = &f;

    V child_pid = invoke(slots[0], 0, NULL);
    // Unlink from launcher before launcher exits Normal so trap_exit children
    // never observe a spurious exit from the temporary launcher.
    if (child_pid.kind == V_PID) {
        rt_unlink(child_pid);
    }
    rt_reply(slots[1], child_pid);

    lm_top = f.prev;
    rt_stop();
}

// Monitor tagger closure: |reason| __SupDown(pid, reason)
static V sup_down_tagger_fn(V *env, V *args) {
    V fields[2] = { env[0], args[0] };
    return tag("__SupDown", 2, fields);
}

// Trap-exit tagger closure: |reason| __SupExit(reason)
static V sup_exit_tagger_fn(V *env, V *args) {
    (void)env;
    return tag("__SupExit", 1, &args[0]);
}

static SupStrategy sup_parse_strategy(V v) {
    if (is_tag(v, "OneForAll")) return SUP_ONE_FOR_ALL;
    if (is_tag(v, "RestForOne")) return SUP_REST_FOR_ONE;
    return SUP_ONE_FOR_ONE;
}

static SupRestart sup_parse_restart(V v) {
    if (is_tag(v, "Transient")) return SUP_TRANSIENT;
    if (is_tag(v, "Temporary")) return SUP_TEMPORARY;
    return SUP_PERMANENT;
}

// Start one child via local launcher; links and monitors it under current supervisor.
static bool sup_start_one_child(SupChild *c, V *err_reason) {
    V launcher_args[1] = { c->start_fn };
    V launcher = rt_spawn_on_self(false, sup_launcher_actor, 1, launcher_args);
    V req_slot = VUNIT;
    V req = tag("__Launch", 1, &req_slot);
    V res = rt_call(launcher, req, 30000);

    if (is_tag(res, "Err")) {
        V ce = at(res, 0);
        if (is_tag(ce, "Exited") && size(ce) >= 1) {
            *err_reason = at(ce, 0);
        } else {
            *err_reason = rt_exit_custom(name(ce));
        }
        return false;
    }

    V child_pid = at(res, 0);
    if (child_pid.kind != V_PID || !rt_pid_is_alive_raw((uint64_t)child_pid.i)) {
        *err_reason = rt_exit_custom("child_exited_on_start");
        return false;
    }

    // Establish ownership: link + monitor BEFORE reporting startup success (spec §6)
    rt_link_child(child_pid);
    V env_pid[1] = { child_pid };
    V tagger = closure(sup_down_tagger_fn, 1, env_pid, 1);
    V mref = rt_monitor(child_pid, tagger);

    if (!rt_pid_is_alive_raw((uint64_t)child_pid.i)) {
        rt_demonitor(mref);
        *err_reason = rt_exit_custom("child_exited_on_start");
        return false;
    }

    c->pid = child_pid;
    c->mon_ref = mref;
    c->alive = true;
    c->stopping = false;
    return true;
}

static int sup_select_target_down(V msg, V *env) {
    if (is_tag(msg, "__SupDown") && size(msg) >= 2 && equal(at(msg, 0), env[0])) {
        return 0;
    }
    return -1;
}

static int sup_select_boot_msg(V msg, V *env) {
    (void)env;
    return (is_tag(msg, "__SupBoot") && size(msg) >= 1) ? 0 : -1;
}

static void sup_stop_one_child(SupChild *c) {
    if (!c->alive) return;
    c->stopping = true;
    V target = c->pid;
    rt_unlink(target);

    if (target.kind == V_PID && rt_pid_is_alive_raw((uint64_t)target.i)) {
        rt_exit(target, rt_exit_shutdown());
        int sel = -1;
        V env[1] = { target };
        int64_t wait_ms = c->shutdown_ms > 0 ? c->shutdown_ms : 1;
        (void)rt_receive(wait_ms, sup_select_target_down, env, &sel);
        if (sel < 0 && rt_pid_is_alive_raw((uint64_t)target.i)) {
            rt_kill(target);
            (void)rt_receive(5000, sup_select_target_down, env, &sel);
        }
    }
    rt_demonitor(c->mon_ref);
    c->mon_ref = VUNIT;
    c->pid = VUNIT;
    c->alive = false;
    c->stopping = false;
}

static void sup_stop_range_reverse(SupState *st, int from_idx, int to_idx) {
    for (int i = to_idx; i >= from_idx; i--) {
        if (i >= 0 && i < st->child_count) {
            sup_stop_one_child(&st->children[i]);
        }
    }
}

static bool sup_record_restart(SupState *st) {
    int64_t now = rt_now_ms();
    int64_t cutoff = now - st->within_ms;

    while (st->restart_len > 0) {
        int64_t oldest = st->restart_times[st->restart_head];
        if (oldest < cutoff) {
            st->restart_head = (st->restart_head + 1) % st->restart_cap;
            st->restart_len--;
        } else {
            break;
        }
    }
    if (st->restart_len >= st->max_restarts)
        return false;

    int pos = (st->restart_head + st->restart_len) % st->restart_cap;
    st->restart_times[pos] = now;
    st->restart_len++;
    return true;
}

static bool sup_should_restart(SupRestart policy, V reason) {
    switch (policy) {
    case SUP_PERMANENT:
        return true;
    case SUP_TRANSIENT:
        return !is_tag(reason, "Normal") && !is_tag(reason, "Shutdown");
    case SUP_TEMPORARY:
        return false;
    }
    return false;
}

static int sup_find_child_by_pid(SupState *st, V pid) {
    for (int i = 0; i < st->child_count; i++) {
        if (st->children[i].alive && equal(st->children[i].pid, pid)) {
            return i;
        }
    }
    return -1;
}

// A dynamic child that won't restart is gone for good, so its factory must not stay rooted.
static void sup_forget_child(SupState *st, int idx) {
    free(st->children[idx].id);
    st->child_count--;
    memmove(&st->children[idx], &st->children[idx + 1],
            (size_t)(st->child_count - idx) * sizeof(SupChild));
}

static V sup_actor_loop(V *env, V *args) {
    (void)env;
    SupState *st = (SupState *)v_res_ptr(args[0]);
    V specs = args[1];

    InstarProc *self = rt_sched->current;
    self->sup_state = st;
    self->has_ext_roots = true;

    if (!st->is_dynamic && specs.kind == V_LIST) {
        int count = v_list_len(specs);
        if (count > 0) {
            st->children = (SupChild *)calloc((size_t)count, sizeof(SupChild));
            st->child_count = count;
            st->child_cap = count;
            for (int i = 0; i < count; i++) {
                V spec = v_list_at(specs, i);
                st->children[i].id = strdup(str(field(spec, "id")));
                st->children[i].start_fn = field(spec, "start");
                V vr = field(spec, "restart");
                st->children[i].restart = (vr.kind == V_TAG) ? sup_parse_restart(vr) : SUP_PERMANENT;
                V vsh = field(spec, "shutdown");
                st->children[i].shutdown_ms = (vsh.kind == V_DURATION || vsh.kind == V_INT) ? vsh.i : 5000;
            }
        }
    }

    int boot_sel = -1;
    V boot_msg = rt_receive(-1, sup_select_boot_msg, NULL, &boot_sel);
    st->boot_reply_tok = at(boot_msg, 0);

    V exit_tagger = closure(sup_exit_tagger_fn, 0, NULL, 1);
    rt_trap_exit(exit_tagger);

    for (int i = 0; i < st->child_count; i++) {
        V err_reason = VUNIT;
        if (!sup_start_one_child(&st->children[i], &err_reason)) {
            sup_stop_range_reverse(st, 0, i - 1);
            V fields[2] = { vs(st->children[i].id), err_reason };
            V err = rt_err(tag("StartFailed", 2, fields));
            rt_reply(st->boot_reply_tok, err);
            st->boot_reply_tok = VUNIT;
            rt_stop();
        }
    }

    st->booted = true;
    rt_reply(st->boot_reply_tok, rt_ok(rt_self()));
    st->boot_reply_tok = VUNIT;

    // Generated actors collect garbage at every transition. This loop has to do it itself, with
    // the current message rooted: it holds the factory, reply token and exit reason used below.
    V msg = VUNIT;
    RT_GC_PUSH(frame, &msg, 1);
    for (;;) {
        msg = VUNIT;
        lm_poll();
        int sel = -1;
        msg = rt_receive(-1, NULL, NULL, &sel);

        if (is_tag(msg, "Stop")) {
            sup_stop_range_reverse(st, 0, st->child_count - 1);
            if (size(msg) >= 1 && at(msg, 0).kind == V_REPLY) {
                rt_reply(at(msg, 0), VUNIT);
            }
            RT_GC_POP(frame);
            rt_stop();
        }

        if (is_tag(msg, "__SupExit") && size(msg) >= 1) {
            // Never about a child, see rt_link_child. Like any actor, a supervisor stops when it is
            // told to or when a process it is linked to fails, such as the supervisor above it.
            if (is_tag(at(msg, 0), "Normal")) continue;
            sup_stop_range_reverse(st, 0, st->child_count - 1);
            V reason = at(msg, 0);
            RT_GC_POP(frame);
            rt_stop_reason(reason);
        }

        if (is_tag(msg, "__DynStartChild") && size(msg) >= 2 && st->is_dynamic) {
            V factory = at(msg, 0);
            V rtok = at(msg, 1);
            if (st->child_count == st->child_cap) {
                int ncap = st->child_cap ? st->child_cap * 2 : 8;
                st->children = (SupChild *)realloc(st->children, (size_t)ncap * sizeof(SupChild));
                st->child_cap = ncap;
            }
            SupChild *c = &st->children[st->child_count];
            memset(c, 0, sizeof(*c));
            char idbuf[32];
            snprintf(idbuf, sizeof(idbuf), "dyn_%lld", (long long)st->dynamic_started++);
            c->id = strdup(idbuf);
            c->start_fn = factory;
            c->restart = SUP_TRANSIENT;
            c->shutdown_ms = 5000;
            V err_reason = VUNIT;
            if (!sup_start_one_child(c, &err_reason)) {
                free(c->id);
                c->id = NULL;
                V fields[2] = { vs(idbuf), err_reason };
                rt_reply(rtok, rt_err(tag("StartFailed", 2, fields)));
            } else {
                st->child_count++;
                rt_reply(rtok, rt_ok(c->pid));
            }
            continue;
        }

        if (is_tag(msg, "__SupDown") && size(msg) >= 2) {
            V dead_pid = at(msg, 0);
            V reason = at(msg, 1);
            int idx = sup_find_child_by_pid(st, dead_pid);
            if (idx < 0) continue;

            SupChild *c = &st->children[idx];
            c->alive = false;
            c->pid = VUNIT;
            c->mon_ref = VUNIT;

            if (c->stopping) continue;
            if (!sup_should_restart(c->restart, reason)) {
                if (st->is_dynamic) sup_forget_child(st, idx);
                continue;
            }

            int start_idx = idx;
            int end_idx = idx;
            if (st->strategy == SUP_ONE_FOR_ALL) {
                start_idx = 0;
                end_idx = st->child_count - 1;
            } else if (st->strategy == SUP_REST_FOR_ONE) {
                start_idx = idx;
                end_idx = st->child_count - 1;
            }

            for (;;) {
                lm_poll();
                if (!sup_record_restart(st)) {
                    sup_stop_range_reverse(st, 0, st->child_count - 1);
                    RT_GC_POP(frame);
                    rt_stop_reason(rt_exit_custom("max_restarts_exceeded"));
                }

                sup_stop_range_reverse(st, start_idx, end_idx);

                bool all_ok = true;
                for (int j = start_idx; j <= end_idx; j++) {
                    if (st->children[j].restart == SUP_TEMPORARY) continue;
                    V err_r = VUNIT;
                    if (!sup_start_one_child(&st->children[j], &err_r)) {
                        sup_stop_range_reverse(st, start_idx, j - 1);
                        all_ok = false;
                        break;
                    }
                }
                if (all_ok) break;
            }
        }
    }
}

static V sup_start_failed(const char *label, V reason) {
    V f[2] = { vs(label), reason };
    return rt_err(tag("StartFailed", 2, f));
}

static void sup_unwanted(void *pid) { (void)rt_kill(v_pid_make((uint64_t)(uintptr_t)pid)); }

// Spawn the supervisor and wait until every child has started. A caller that ends before it gets
// the pid takes the supervisor along, because the program has no other way to stop it.
static V sup_boot(const char *label, SupState opts, V children) {
    if (opts.max_restarts > SUP_MAX_RESTARTS)
        return sup_start_failed(label, rt_exit_custom("max_restarts goes up to 65536"));
    SupState *st = (SupState *)malloc(sizeof(SupState));
    opts.restart_cap = (int)opts.max_restarts + 1;
    opts.restart_times = (int64_t *)calloc((size_t)opts.restart_cap, sizeof(int64_t));
    if (!st || !opts.restart_times) {
        free(st);
        free(opts.restart_times);
        return sup_start_failed(label, rt_exit_custom("out of memory"));
    }
    *st = opts;
    rt_hold(sup_free, st);

    V spawn_args[2] = { v_resource(RT_RES_SUP_HANDLE, st), children };
    V sup_pid = rt_spawn(false, sup_actor_loop, 2, spawn_args);
    rt_add_exit_hook_pid((uint64_t)sup_pid.i, sup_on_actor_exit, st);
    rt_keep();
    rt_hold(sup_unwanted, (void *)(uintptr_t)sup_pid.i);

    V boot_slot = VUNIT;
    V boot_res = rt_call(sup_pid, tag("__SupBoot", 1, &boot_slot), INT64_MAX / 2);
    rt_keep();
    if (is_tag(boot_res, "Ok") && size(boot_res) >= 1)
        return at(boot_res, 0);

    V ce = (is_tag(boot_res, "Err") && size(boot_res) >= 1) ? at(boot_res, 0) : rt_exit_custom("boot_failed");
    return sup_start_failed(label, (is_tag(ce, "Exited") && size(ce) >= 1) ? at(ce, 0) : rt_exit_custom(name(ce)));
}

V rt_supervisor_start(V opts, V children) {
    if (!rt_sched || !rt_sched->current) rt_panic("Supervisor::start called outside actor");
    int count = v_list_len(children);

    // 1. Validate duplicate child IDs BEFORE starting any child (spec §6)
    for (int i = 0; i < count; i++) {
        V ci = v_list_at(children, i);
        const char *id_i = str(field(ci, "id"));
        for (int j = 0; j < i; j++) {
            V cj = v_list_at(children, j);
            const char *id_j = str(field(cj, "id"));
            if (strcmp(id_i, id_j) == 0) {
                V dup = vs(id_i);
                return rt_err(tag("DuplicateChildId", 1, &dup));
            }
        }
    }

    SupState st = { .strategy = SUP_ONE_FOR_ONE, .max_restarts = 5, .within_ms = 10000 };
    if (opts.kind == V_RECORD) {
        V vs_strat = field(opts, "strategy");
        if (vs_strat.kind == V_TAG) st.strategy = sup_parse_strategy(vs_strat);
        V vs_max = field(opts, "max_restarts");
        if (vs_max.kind == V_INT) st.max_restarts = vs_max.i;
        V vs_within = field(opts, "within");
        if (vs_within.kind == V_DURATION || vs_within.kind == V_INT) st.within_ms = vs_within.i;
    }
    if (st.max_restarts < 0) st.max_restarts = 0;
    if (st.within_ms <= 0) st.within_ms = 1;
    return sup_boot("supervisor", st, children);
}

V rt_supervisor_stop(V sup_pid) {
    V slot = VUNIT;
    V msg = tag("Stop", 1, &slot);
    (void)rt_call(sup_pid, msg, 30000);
    return VUNIT;
}

V rt_dynsup_start(int64_t max_restarts, int64_t within_ms) {
    if (!rt_sched || !rt_sched->current) rt_panic("DynamicSupervisor::start called outside actor");
    SupState st = {
        .is_dynamic = true,
        .strategy = SUP_ONE_FOR_ONE,
        .max_restarts = max_restarts >= 0 ? max_restarts : 5,
        .within_ms = within_ms > 0 ? within_ms : 10000,
    };
    return sup_boot("dynamic_supervisor", st, VUNIT);
}

V rt_dynsup_start_child(V sup_pid, V factory_fn) {
    V fields[2] = { factory_fn, VUNIT };
    V msg = tag("__DynStartChild", 2, fields);
    V res = rt_call(sup_pid, msg, 30000);
    if (is_tag(res, "Err")) {
        V ce = at(res, 0);
        V f[2] = { vs("dynamic_child"), rt_exit_custom(name(ce)) };
        return rt_err(tag("StartFailed", 2, f));
    }
    return at(res, 0);
}
