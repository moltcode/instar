#include "instar_ffi.h"

// Reuse the UI package's FFI bridge and its Platform message wire format.
V ui_native_open(int argc, V *args);
V ui_native_pump(int argc, V *args);
V ui_native_close(int argc, V *args);
V ui_native_present(int argc, V *args);

V gpui_shell_open(int argc, V *args) { return ui_native_open(argc, args); }
V gpui_shell_pump(int argc, V *args) { return ui_native_pump(argc, args); }
V gpui_shell_close(int argc, V *args) { return ui_native_close(argc, args); }
V gpui_shell_present(int argc, V *args) { return ui_native_present(argc, args); }

V ui_native_cursor(int argc, V *args);
V ui_native_clipboard(int argc, V *args);
V ui_native_pasteboard(int argc, V *args);

V gpui_shell_cursor(int argc, V *args) { return ui_native_cursor(argc, args); }
V gpui_shell_clipboard(int argc, V *args) { return ui_native_clipboard(argc, args); }
V gpui_shell_pasteboard(int argc, V *args) { return ui_native_pasteboard(argc, args); }

V ui_native_configure(int argc, V *args);

V gpui_shell_configure(int argc, V *args) { return ui_native_configure(argc, args); }
