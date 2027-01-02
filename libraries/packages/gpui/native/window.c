#include "instar_ffi.h"
#include <inttypes.h>

V gpui_duration_millis(int argc, V *args) {
    (void)argc;
    return instar_ffi_int(args[0].i);
}

bool ui_dark_appearance(void);

V gpui_shell_dark_appearance(int argc, V *args) {
    (void)argc;
    (void)args;
    return instar_ffi_bool(ui_dark_appearance());
}

// Reuse the UI package's FFI bridge and its Platform message wire format.
V ui_native_open_gpui(int argc, V *args);
V ui_native_select(int argc, V *args);
V ui_native_pump(int argc, V *args);
V ui_native_close(int argc, V *args);
V ui_native_present(int argc, V *args);
V ui_native_sample(int argc, V *args);
V ui_native_image_handle(int argc, V *args);

V gpui_native_image_handle(int argc, V *args) { return ui_native_image_handle(argc, args); }

V gpui_shell_sample(int argc, V *args) { return ui_native_sample(argc, args); }

V gpui_shell_sample_turn(int argc, V *args) {
    (void)argc;
    fprintf(stderr, "INSTAR_UI_TURN %" PRId64 ",%" PRId64 "\n", args[0].i, args[1].i);
    return VUNIT;
}

V gpui_shell_open(int argc, V *args) {
    (void)argc;
    V fields[] = {args[0], args[1], args[2], rt_self(), args[3], args[4]};
    return ui_native_open_gpui(6, fields);
}
V gpui_shell_select(int argc, V *args) { return ui_native_select(argc, args); }
V gpui_shell_pump(int argc, V *args) { return ui_native_pump(argc, args); }
V gpui_shell_close(int argc, V *args) { return ui_native_close(argc, args); }
V gpui_shell_present(int argc, V *args) { return ui_native_present(argc, args); }

V ui_native_cursor(int argc, V *args);
V ui_native_clipboard(int argc, V *args);
V ui_native_pasteboard(int argc, V *args);

#if defined(__APPLE__) || defined(__linux__)
void ui_wait_frame(bool active, void (*yield_runtime)(void));
void ui_wake_frame(void);

static void yield_runtime(void) { (void)rt_sleep(0); }
#endif

V gpui_shell_is_paced(int argc, V *args) {
    (void)argc;
    (void)args;
#ifdef __APPLE__
    return instar_ffi_bool(true);
#else
    return instar_ffi_bool(false);
#endif
}

V gpui_shell_wait(int argc, V *args) {
    (void)argc;
    (void)args;
#if defined(__APPLE__) || defined(__linux__)
    ui_wait_frame(instar_ffi_as_bool(args[0]), yield_runtime);
    return instar_ffi_bool(true);
#else
    return instar_ffi_bool(false);
#endif
}

V gpui_shell_wake(int argc, V *args) {
    (void)argc;
    (void)args;
#if defined(__APPLE__) || defined(__linux__)
    ui_wake_frame();
#endif
    return VUNIT;
}

V gpui_turn_owner(int argc, V *args) {
    (void)argc; (void)args;
    return rt_self();
}

static int match_turn(V message, V *id) {
    return is_tag(message, "GpuiUiTurn") && at(message, 0).i == id->i ? 0 : -1;
}

static int match_platform(V message, V *id) {
    return is_tag(message, "GpuiPlatform") && at(message, 0).i == id->i ? 0 : -1;
}

V gpui_shell_next_event(int argc, V *args) {
    (void)argc;
    int ready;
    V message = rt_receive(0, match_platform, args, &ready);
    return ready < 0 ? instar_ffi_none() : instar_ffi_some(at(message, 1));
}

static V turn_owner_down(V *env, V *args) {
    (void)env; (void)args;
    return tag("GpuiTurnOwnerDown", 0, NULL);
}

static V forward_turns(V *env, V *args) {
    (void)env;
    V roots[] = {args[0], args[1], VUNIT, VUNIT};
    LmFrame frame = {lm_top, roots, 4};
    lm_top = &frame;
    rt_args_taken(args);
    (void)rt_monitor(roots[0], closure(turn_owner_down, 0, NULL, 1));
    for (;;) {
        int ready;
        roots[2] = rt_receive(-1, NULL, NULL, &ready);
        if (is_tag(roots[2], "GpuiStopTurns")) {
            rt_reply(at(roots[2], 0), VUNIT);
            break;
        }
        if (is_tag(roots[2], "GpuiTurnOwnerDown")) break;
        if (!is_tag(roots[2], "GpuiQueueTurn")) continue;
        V response = at(roots[2], 2);
        if (!rt_reply_pending(response)) continue;
        V fields[] = {roots[1], roots[2]};
        roots[3] = tag("GpuiUiTurn", 2, fields);
        if (is_tag(rt_send(roots[0], roots[3]), "Ok")) gpui_shell_wake(0, NULL);
        else rt_reply(response, instar_ffi_err(vs("app is closed or its turn queue is full")));
        roots[2] = roots[3] = VUNIT;
    }
    return lm_return(&frame, VUNIT);
}

V gpui_turn_worker(int argc, V *args) {
    (void)argc;
    V fields[] = {rt_self(), args[0]};
    return rt_spawn(false, forward_turns, 2, fields);
}

static V complete_turn(V *env, V *args) {
    return rt_reply(env[0], args[0]);
}

V gpui_next_turn(int argc, V *args) {
    (void)argc;
    V roots[] = {VUNIT, VUNIT};
    LmFrame frame = {lm_top, roots, 2};
    lm_top = &frame;
    for (;;) {
        int ready;
        roots[0] = rt_receive(0, match_turn, args, &ready);
        if (ready < 0) return lm_return(&frame, instar_ffi_none());
        V request = at(roots[0], 1);
        V response = at(request, 2);
        if (!rt_reply_pending(response)) continue;
        roots[1] = closure(complete_turn, 1, &response, 1);
        V fields[] = {at(request, 0), at(request, 1), roots[1]};
        roots[1] = tag("UiWork", 3, fields);
        return lm_return(&frame, instar_ffi_some(roots[1]));
    }
}

V gpui_request_turn(int argc, V *args) {
    (void)argc;
    if (rt_current_pid_raw() == instar_ffi_pid(args[1]))
        return instar_ffi_err(vs("async update requires a task actor"));
    V fields[] = {args[2], args[3], VUNIT};
    V result = rt_call_forever(args[0], tag("GpuiQueueTurn", 3, fields));
    return is_tag(result, "Ok") ? at(result, 0) : instar_ffi_err(vs("app is closed or its turn queue is full"));
}

V gpui_entity_ref(int argc, V *args) {
    (void)argc;
    return lm_weakable_ref(args[0]);
}

V gpui_downgrade_ref(int argc, V *args) {
    (void)argc;
    return lm_ref_downgrade(args[0]);
}

V gpui_upgrade_ref(int argc, V *args) {
    (void)argc;
    return lm_ref_upgrade(args[0]);
}


V gpui_shell_cursor(int argc, V *args) { return ui_native_cursor(argc, args); }
V gpui_shell_clipboard(int argc, V *args) { return ui_native_clipboard(argc, args); }
V gpui_shell_pasteboard(int argc, V *args) { return ui_native_pasteboard(argc, args); }

V ui_native_configure(int argc, V *args);
V ui_native_activate(int argc, V *args);

V gpui_shell_activate(int argc, V *args) { return ui_native_activate(argc, args); }

V gpui_shell_configure(int argc, V *args) { return ui_native_configure(argc, args); }

#include <stdatomic.h>

V gpui_next_id(int argc, V *args) {
    (void)argc;
    (void)args;
    static _Atomic int64_t next = 1;
    return instar_ffi_int(atomic_fetch_add_explicit(&next, 1, memory_order_relaxed));
}

// V is tagged at runtime. The typed GlobalKey owns the only access to its slot.
V gpui_erase_global(int argc, V *args) { return argc == 1 ? args[0] : VUNIT; }
V gpui_restore_global(int argc, V *args) { return gpui_erase_global(argc, args); }

#ifndef __APPLE__
V gpui_shell_visibility(int argc, V *args) {
    (void)argc;
    (void)args;
    return VUNIT;
}
#endif
