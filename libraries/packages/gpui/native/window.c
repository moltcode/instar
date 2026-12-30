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
