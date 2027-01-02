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
