#include "instar_ffi.h"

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
V ui_native_open(int argc, V *args);
V ui_native_select(int argc, V *args);
V ui_native_pump(int argc, V *args);
V ui_native_close(int argc, V *args);
V ui_native_present(int argc, V *args);
V ui_native_sample(int argc, V *args);
V ui_native_image_handle(int argc, V *args);

V gpui_native_image_handle(int argc, V *args) { return ui_native_image_handle(argc, args); }

V gpui_shell_sample(int argc, V *args) { return ui_native_sample(argc, args); }

V gpui_shell_open(int argc, V *args) { return ui_native_open(argc, args); }
V gpui_shell_select(int argc, V *args) { return ui_native_select(argc, args); }
V gpui_shell_pump(int argc, V *args) { return ui_native_pump(argc, args); }
V gpui_shell_close(int argc, V *args) { return ui_native_close(argc, args); }
V gpui_shell_present(int argc, V *args) { return ui_native_present(argc, args); }

V ui_native_cursor(int argc, V *args);
V ui_native_clipboard(int argc, V *args);
V ui_native_pasteboard(int argc, V *args);

#if defined(__APPLE__) || defined(__linux__)
void ui_wait_frame(bool active);
void ui_wake_frame(void);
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
    ui_wait_frame(instar_ffi_as_bool(args[0]));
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
