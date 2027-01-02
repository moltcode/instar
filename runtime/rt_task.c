#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <stdio.h>
#include <unistd.h>

V instar_task_cores(int n, V *args) {
    (void)n; (void)args;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    return vi(cores > 0 ? (int64_t)cores : 1);
}

static V task_down_tagger(V *env, V *args) {
    (void)env;
    V r = args[0];
    return tag("TaskDown", 1, &r);
}

static V task_owner_tagger(V *env, V *args) {
    (void)env; (void)args;
    return tag("TaskOwnerDown", 0, NULL);
}

static V task_waiter_tagger(V *env, V *args) {
    (void)env; (void)args;
    return tag("TaskWaiterDown", 0, NULL);
}

static V task_worker_entry(V *env, V *args) {
    (void)env;
    V slots[3] = {args[0], args[1], VUNIT}; // [0]=holder_pid, [1]=work_fn, [2]=result
    LmFrame f = {lm_top, slots, 3};
    lm_top = &f;
    slots[2] = invoke(slots[1], 0, NULL);
    V done = tag("TaskDone", 1, &slots[2]);
    (void)rt_send(slots[0], done);
    return lm_return(&f, VUNIT);
}

static V task_format_exit(V reason) {
    if (is_tag(reason, "TaskFailed") && size(reason) == 1) return at(reason, 0);
    if (is_tag(reason, "Panic") && size(reason) == 1 && at(reason, 0).kind == V_STRING) {
        char buf[256];
        snprintf(buf, sizeof(buf), "task panicked: %.*s",
                 size(at(reason, 0)) > 220 ? 220 : size(at(reason, 0)), str(at(reason, 0)));
        return vs(buf);
    }
    if (reason.kind == V_TAG) {
        char buf[128];
        snprintf(buf, sizeof(buf), "task exited: %s", name(reason));
        return vs(buf);
    }
    return vs("task exited abnormally");
}

static V task_holder_entry(V *env, V *args) {
    (void)env;
    V slots[5] = {args[0], VUNIT, VUNIT, VUNIT, VUNIT};
    // [0]=work_fn, [1]=worker_pid, [2]=mon_ref, [3]=outcome(Result), [4]=waiter_reply
    LmFrame f = {lm_top, slots, 5};
    lm_top = &f;

    V tagger = closure(task_down_tagger, 0, NULL, 1);
    V wargs[2] = {rt_self(), slots[0]};
    slots[1] = rt_spawn_monitored(task_worker_entry, 2, wargs, tagger, &slots[2]);
    slots[0] = VUNIT; // release work_fn reference from holder once spawned
    (void)rt_monitor(args[1], closure(task_owner_tagger, 0, NULL, 1));

    bool finished = false;
    bool has_waiter = false;
    bool owner_gone = false; // then nobody may ever await, so don't keep the result

    for (;;) {
        int sel = -1;
        V msg = rt_receive(-1, NULL, NULL, &sel);
        if (is_tag(msg, "TaskDone") && size(msg) == 1) {
            if (!finished) {
                V val = at(msg, 0);
                slots[3] = rt_ok(val);
                finished = true;
                (void)rt_demonitor(slots[2]);
            }
        } else if (is_tag(msg, "TaskDown") && size(msg) == 1) {
            V reason = at(msg, 0);
            // Control lane has priority over user_q, so Down(Normal) may arrive
            // right before TaskDone(val) is popped from user_q. Ignore Normal!
            if (!finished && !is_tag(reason, "Normal")) {
                slots[3] = rt_err(task_format_exit(reason));
                finished = true;
            }
        } else if (is_tag(msg, "TaskOwnerDown")) {
            owner_gone = true;
        } else if (is_tag(msg, "TaskAwait") && size(msg) == 1) {
            if (has_waiter) {
                (void)rt_reply(at(msg, 0), rt_err(vs("task already awaited")));
            } else {
                slots[4] = at(msg, 0);
                has_waiter = true;
                uint64_t waiter = rt_reply_waiter(slots[4]);
                if (waiter) {
                    (void)rt_monitor(v_pid_make(waiter), closure(task_waiter_tagger, 0, NULL, 1));
                } else {
                    (void)rt_kill(slots[1]);
                    break;
                }
            }
        } else if (is_tag(msg, "TaskGiveUp") && has_waiter && rt_reply_pending(slots[4])) {
            // Another process gave up. The one that awaits the task still wants it.
        } else if (is_tag(msg, "TaskCancel") || is_tag(msg, "TaskGiveUp") || is_tag(msg, "TaskWaiterDown")) {
            (void)rt_kill(slots[1]);
            if (has_waiter) (void)rt_reply(slots[4], rt_err(vs("task cancelled")));
            break;
        }
        if (finished && (has_waiter || owner_gone)) {
            if (has_waiter) (void)rt_reply(slots[4], slots[3]);
            break;
        }
    }
    lm_top = f.prev;
    rt_stop();
}

V instar_task_async(int n, V *args) {
    if (n < 1 || args[0].kind != V_FN) {
        lm_fail("task::async expects a zero-arg closure");
    }
    V holder_args[2] = {args[0], rt_self()};
    return rt_spawn_on_self(false, task_holder_entry, 2, holder_args);
}

static V task_await(V holder, bool timed, int64_t timeout_ms) {
    V dummy = VUNIT;
    V req = tag("TaskAwait", 1, &dummy);
    V res = timed ? rt_call(holder, req, timeout_ms) : rt_call_forever(holder, req);
    if (is_tag(res, "Ok") && size(res) == 1) {
        return at(res, 0);
    }
    // The holder stops the work, unless another process awaits it.
    (void)rt_send(holder, tag("TaskGiveUp", 0, NULL));
    if (is_tag(res, "Err") && size(res) == 1 && is_tag(at(res, 0), "Timeout")) {
        return rt_err(vs("task timeout"));
    }
    return rt_err(vs("task already awaited or cancelled"));
}

V instar_task_await(int n, V *args) {
    if (n < 2) return rt_err(vs("task::await expects (holder, timeout)"));
    return task_await(args[0], true, args[1].i);
}

V instar_task_await_result(int n, V *args) {
    (void)n;
    return task_await(args[0], false, 0);
}

V instar_task_value(int n, V *args) {
    (void)n;
    V value = at(args[0], 0);
    if (is_tag(args[0], "Ok")) return value;
    rt_stop_reason(tag("TaskFailed", 1, &value));
}

V instar_task_cancel(int n, V *args) {
    if (n < 1) return VUNIT;
    (void)rt_send(args[0], tag("TaskCancel", 0, NULL));
    return VUNIT;
}

V instar_task_pending(int n, V *args) {
    (void)n; (void)args;
    for (;;) {
        int sel = -1;
        (void)rt_receive(-1, NULL, NULL, &sel);
    }
}

enum { JS_OWNER, JS_RUNNING, JS_DONE, JS_WAITER, JS_MSG, JS_TMP, JS_SLOTS };

static V join_set_down(V *env, V *args) {
    V fields[2] = {env[0], args[0]};
    return tag("JoinSetDown", 2, fields);
}

static V join_set_work(V *env, V *args) {
    (void)env;
    V value = invoke(args[0], 0, NULL);
    rt_stop_reason(tag("JoinSetValue", 1, &value));
}

static void join_set_abort(V running) {
    for (int i = 0; i < lm_map_len(running); i++)
        (void)rt_kill(at(lm_map_pair_at(running, i), 1));
}

static V join_set_entry(V *env, V *args) {
    (void)env;
    V slots[JS_SLOTS] = {args[0], VUNIT, VUNIT, VUNIT, VUNIT, VUNIT};
    LmFrame frame = {lm_top, slots, JS_SLOTS};
    lm_top = &frame;
    slots[JS_RUNNING] = lm_map_from(v_list(0, NULL));
    slots[JS_DONE] = lm_map_from(v_list(0, NULL));
    (void)rt_monitor(slots[JS_OWNER], closure(task_owner_tagger, 0, NULL, 1));
    int64_t next_id = 0, head = 0, tail = 0;
    for (;;) {
        int sel = -1;
        slots[JS_MSG] = rt_receive(-1, NULL, NULL, &sel);
        V msg = slots[JS_MSG];
        if (is_tag(msg, "TaskOwnerDown") || is_tag(msg, "JoinSetClose")) break;
        if (is_tag(msg, "JoinSetAdd")) {
            V id = vi(next_id++);
            V tagger = closure(join_set_down, 1, &id, 1);
            V work = at(slots[JS_MSG], 0);
            V monitor_ref = VUNIT;
            slots[JS_TMP] = rt_spawn_monitored(join_set_work, 1, &work, tagger, &monitor_ref);
            slots[JS_RUNNING] = B_insert(slots[JS_RUNNING], id, slots[JS_TMP]);
            (void)rt_reply(at(slots[JS_MSG], 1), slots[JS_TMP]);
        } else if (is_tag(msg, "JoinSetDown")) {
            V id = at(msg, 0);
            V reason = at(msg, 1);
            slots[JS_TMP] = is_tag(reason, "JoinSetValue") ? rt_ok(at(reason, 0)) : rt_err(task_format_exit(reason));
            slots[JS_RUNNING] = B_remove(slots[JS_RUNNING], id);
            slots[JS_DONE] = B_insert(slots[JS_DONE], vi(tail++), slots[JS_TMP]);
        } else if (is_tag(msg, "JoinSetNext")) {
            if (rt_reply_pending(slots[JS_WAITER])) {
                (void)rt_reply(at(msg, 0), rt_some(rt_err(vs("join set already has a waiter"))));
            } else {
                slots[JS_WAITER] = at(msg, 0);
            }
        } else if (is_tag(msg, "JoinSetLen")) {
            (void)rt_reply(at(msg, 0), vi(lm_map_len(slots[JS_RUNNING]) + tail - head));
        } else if (is_tag(msg, "JoinSetAbort")) {
            join_set_abort(slots[JS_RUNNING]);
        }

        if (rt_reply_pending(slots[JS_WAITER])) {
            if (head < tail) {
                V result = at(B_Map_get(slots[JS_DONE], vi(head)), 0);
                (void)rt_reply(slots[JS_WAITER], rt_some(result));
                slots[JS_DONE] = B_remove(slots[JS_DONE], vi(head++));
                slots[JS_WAITER] = VUNIT;
            } else if (lm_map_len(slots[JS_RUNNING]) == 0) {
                (void)rt_reply(slots[JS_WAITER], rt_none());
                slots[JS_WAITER] = VUNIT;
            }
        }
        slots[JS_MSG] = slots[JS_TMP] = VUNIT;
    }
    join_set_abort(slots[JS_RUNNING]);
    return lm_return(&frame, VUNIT);
}

V instar_join_set_new(int n, V *args) {
    (void)n; (void)args;
    V owner = rt_self();
    return rt_spawn_on_self(false, join_set_entry, 1, &owner);
}

static V join_set_call(V set, const char *operation, int count, V *fields) {
    V outcome = rt_call_forever(set, tag(operation, count, fields));
    if (is_tag(outcome, "Ok")) return at(outcome, 0);
    lm_fail("join set is closed");
}

V instar_join_set_add(int n, V *args) {
    (void)n;
    V fields[2] = {args[1], VUNIT};
    return join_set_call(args[0], "JoinSetAdd", 2, fields);
}

V instar_join_set_next(int n, V *args) {
    (void)n;
    V field = VUNIT;
    return join_set_call(args[0], "JoinSetNext", 1, &field);
}

V instar_join_set_len(int n, V *args) {
    (void)n;
    V field = VUNIT;
    return join_set_call(args[0], "JoinSetLen", 1, &field);
}

V instar_join_set_abort(int n, V *args) {
    (void)n;
    (void)rt_send(args[0], tag("JoinSetAbort", 0, NULL));
    return VUNIT;
}

V instar_join_set_close(int n, V *args) {
    (void)n;
    (void)rt_send(args[0], tag("JoinSetClose", 0, NULL));
    return VUNIT;
}
