// Cooperative watch and notification channels. The owner actor serializes
// registrations and updates; sleeping tasks use the runtime's call slots.
#include "rt_internal.h"

static V sync_request(V owner, const char *name, int count, V *fields) {
    V request = tag(name, count, fields);
    V result = rt_call_forever(owner, request);
    return is_tag(result, "Ok") ? at(result, 0) : rt_err(vs("channel closed"));
}

static V notify_pending(V waiters, bool all, bool wake, bool *delivered) {
    V slots[2] = {waiters, lm_list_sized(0)};
    LmFrame frame = {lm_top, slots, 2};
    lm_top = &frame;
    for (int i = 0; i < size(slots[0]); ++i) {
        V reply = at(slots[0], i);
        if (!rt_reply_pending(reply)) continue;
        if (wake) {
            (void)rt_reply(reply, rt_ok(VUNIT));
            if (delivered) *delivered = true;
            wake = all;
        } else {
            slots[1] = B_List_push(slots[1], reply);
        }
    }
    return lm_return(&frame, slots[1]);
}

static void notify_loop(void) {
    V slots[2] = {VUNIT, VUNIT};
    LmFrame frame = {lm_top, slots, 2};
    lm_top = &frame;
    slots[0] = lm_list_sized(0);
    int64_t generation = 0;
    bool permit = false;
    for (;;) {
        int selected = -1;
        slots[1] = rt_receive(-1, NULL, NULL, &selected);
        V msg = slots[1];
        if (is_tag(msg, "NotifyGeneration")) {
            (void)rt_reply(at(msg, 0), rt_ok(vi(generation)));
        } else if (is_tag(msg, "NotifyWait")) {
            V reply = at(msg, 1);
            if (!rt_reply_pending(reply)) continue;
            if (at(msg, 0).i != generation || permit) {
                if (at(msg, 0).i == generation) permit = false;
                (void)rt_reply(reply, rt_ok(VUNIT));
            } else {
                slots[0] = notify_pending(slots[0], false, false, NULL);
                slots[0] = B_List_push(slots[0], reply);
            }
        } else if (is_tag(msg, "NotifyOne")) {
            bool delivered = false;
            slots[0] = notify_pending(slots[0], false, true, &delivered);
            if (!delivered) permit = true;
        } else if (is_tag(msg, "NotifyAll")) {
            generation = generation == INT64_MAX ? 0 : generation + 1;
            slots[0] = notify_pending(slots[0], true, true, NULL);
        } else if (is_tag(msg, "SyncClose")) {
            break;
        }
    }
    lm_top = frame.prev;
}

static V notify_entry(V *env, V *args) {
    (void)env;
    (void)args;
    notify_loop();
    return VUNIT;
}

V instar_notify_new(int count, V *args) {
    (void)count;
    (void)args;
    return rt_spawn(false, notify_entry, 0, NULL);
}

V instar_notify_generation(int count, V *args) {
    (void)count;
    V fields[] = {VUNIT};
    return sync_request(args[0], "NotifyGeneration", 1, fields);
}

V instar_notify_wait(int count, V *args) {
    (void)count;
    V fields[] = {args[1], VUNIT};
    return sync_request(args[0], "NotifyWait", 2, fields);
}

V instar_notify_one(int count, V *args) {
    (void)count;
    (void)rt_send(args[0], tag("NotifyOne", 0, NULL));
    return VUNIT;
}

V instar_notify_all(int count, V *args) {
    (void)count;
    (void)rt_send(args[0], tag("NotifyAll", 0, NULL));
    return VUNIT;
}

V instar_notify_close(int count, V *args) {
    (void)count;
    (void)rt_send(args[0], tag("SyncClose", 0, NULL));
    return VUNIT;
}

static V watch_entry(V *env, V *args) {
    (void)env;
    enum { VALUE, CURSORS, WAITERS, MESSAGE, KEPT, SLOT_COUNT };
    V slots[SLOT_COUNT] = {args[0], VUNIT, VUNIT, VUNIT, VUNIT};
    LmFrame frame = {lm_top, slots, SLOT_COUNT};
    lm_top = &frame;
    int64_t version = 0, next_id = 1;
    slots[CURSORS] = B_insert(B_Map_new(), vi(0), vi(0));
    slots[WAITERS] = lm_list_sized(0);
    for (;;) {
        int selected = -1;
        slots[MESSAGE] = rt_receive(-1, NULL, NULL, &selected);
        V msg = slots[MESSAGE];
        if (is_tag(msg, "WatchSubscribe")) {
            if (next_id == INT64_MAX) {
                (void)rt_reply(at(msg, 1), rt_err(vs("watch receiver ID limit")));
            } else {
                V id = vi(next_id++);
                V seen = B_Map_get(slots[CURSORS], at(msg, 0));
                V cursor = is_tag(seen, "Some") ? at(seen, 0) : vi(version);
                slots[CURSORS] = B_insert(slots[CURSORS], id, cursor);
                (void)rt_reply(at(slots[MESSAGE], 1), rt_ok(id));
            }
        } else if (is_tag(msg, "WatchRead") || is_tag(msg, "WatchReadUpdate")) {
            if (is_tag(msg, "WatchReadUpdate"))
                slots[CURSORS] = B_insert(slots[CURSORS], at(msg, 0), vi(version));
            (void)rt_reply(at(slots[MESSAGE], 1), rt_ok(slots[VALUE]));
        } else if (is_tag(msg, "WatchWait")) {
            V id = at(msg, 0);
            V seen = B_Map_get(slots[CURSORS], id);
            if (!rt_reply_pending(at(slots[MESSAGE], 1))) continue;
            if (is_tag(seen, "Some") && at(seen, 0).i != version) {
                slots[CURSORS] = B_insert(slots[CURSORS], id, vi(version));
                (void)rt_reply(at(slots[MESSAGE], 1), rt_ok(VUNIT));
            } else {
                slots[KEPT] = lm_list_sized(0);
                for (int i = 0; i < size(slots[WAITERS]); ++i) {
                    V waiter = at(slots[WAITERS], i);
                    if (rt_reply_pending(at(waiter, 1)))
                        slots[KEPT] = B_List_push(slots[KEPT], waiter);
                }
                slots[WAITERS] = B_List_push(slots[KEPT], slots[MESSAGE]);
                slots[KEPT] = VUNIT;
            }
        } else if (is_tag(msg, "WatchSend") || is_tag(msg, "WatchReplace") || is_tag(msg, "WatchModify")) {
            bool replace = is_tag(msg, "WatchReplace");
            if (is_tag(msg, "WatchModify")) {
                slots[KEPT] = B_Ref_new(slots[VALUE]);
                (void)invoke(at(slots[MESSAGE], 0), 1, &slots[KEPT]);
                slots[VALUE] = B_Ref_get(slots[KEPT]);
                slots[KEPT] = VUNIT;
                (void)rt_reply(at(slots[MESSAGE], 1), rt_ok(VUNIT));
            } else {
                V old = slots[VALUE];
                slots[VALUE] = at(msg, 0);
                (void)rt_reply(at(msg, 1), rt_ok(replace ? old : VUNIT));
            }
            version = version == INT64_MAX ? 0 : version + 1;
            for (int i = 0; i < size(slots[WAITERS]); ++i) {
                V waiter = at(slots[WAITERS], i);
                if (!rt_reply_pending(at(waiter, 1))) continue;
                slots[CURSORS] = B_insert(slots[CURSORS], at(waiter, 0), vi(version));
                (void)rt_reply(at(at(slots[WAITERS], i), 1), rt_ok(VUNIT));
            }
            slots[WAITERS] = lm_list_sized(0);
        } else if (is_tag(msg, "SyncClose")) {
            break;
        }
    }
    return lm_return(&frame, VUNIT);
}

V instar_watch_new(int count, V *args) {
    (void)count;
    return rt_spawn(false, watch_entry, 1, args);
}

V instar_watch_subscribe(int count, V *args) {
    (void)count;
    V fields[] = {args[1], VUNIT};
    return sync_request(args[0], "WatchSubscribe", 2, fields);
}

V instar_watch_read(int count, V *args) {
    (void)count;
    V fields[] = {args[1], VUNIT};
    return sync_request(args[0], args[2].i ? "WatchReadUpdate" : "WatchRead", 2, fields);
}

V instar_watch_wait(int count, V *args) {
    (void)count;
    V fields[] = {args[1], VUNIT};
    return sync_request(args[0], "WatchWait", 2, fields);
}

V instar_watch_write(int count, V *args) {
    (void)count;
    V fields[] = {args[1], VUNIT};
    return sync_request(args[0], args[2].i ? "WatchReplace" : "WatchSend", 2, fields);
}

V instar_watch_close(int count, V *args) {
    return instar_notify_close(count, args);
}

V instar_watch_modify(int count, V *args) {
    (void)count;
    V fields[] = {args[1], VUNIT};
    return sync_request(args[0], "WatchModify", 2, fields);
}
