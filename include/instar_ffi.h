#ifndef INSTAR_FFI_H
#define INSTAR_FFI_H

#include "../value.h"
#include "../runtime/rt.h"

// An extern adapter implements V package_function(int argc, V *args).
// Treat args as read-only. They are rooted for the call. Keep additional live
// values in an LmFrame across allocations and calls that can yield. Views into
// String and Bytes are borrowed from the value. Copy data that must outlive it.

static inline V instar_ffi_unit(void) { return VUNIT; }
static inline V instar_ffi_int(int64_t value) { return vi(value); }
static inline V instar_ffi_float(double value) { return vf(value); }
static inline V instar_ffi_bool(bool value) { return vb(value); }
// Copies len bytes of UTF-8, including embedded NULs.
static inline V instar_ffi_string(const char *data, size_t len) { return literal(data, len); }
static inline V instar_ffi_bytes(const uint8_t *data, size_t len) { return v_bytes(data, len); }
// Copies the items into an Instar list. Keep referenced values rooted during the call.
static inline V instar_ffi_list(const V *items, int count) { return v_list(count, items); }
static inline V instar_ffi_none(void) { return tag("None", 0, NULL); }
static inline V instar_ffi_some(V value) { return tag("Some", 1, &value); }
static inline V instar_ffi_ok(V value) { return tag("Ok", 1, &value); }
static inline V instar_ffi_err(V value) { return tag("Err", 1, &value); }

// Accessors accept values of the indicated Instar type. The checked variant
// and list accessors leave the output alone and return false on a mismatch.
static inline bool instar_ffi_is_unit(V value) { return value.kind == V_UNIT; }
static inline int64_t instar_ffi_as_int(V value) { return value.i; }
static inline double instar_ffi_as_float(V value) { return value.f; }
static inline bool instar_ffi_as_bool(V value) { return value.i != 0; }
static inline const char *instar_ffi_as_string(V value, size_t *len) {
    *len = (size_t)size(value);
    return str(value);
}
static inline const uint8_t *instar_ffi_as_bytes(V value, size_t *len) {
    *len = v_bytes_len(value);
    return v_bytes_ptr(value);
}
static inline int instar_ffi_list_len(V value) { return v_list_len(value); }
static inline bool instar_ffi_list_get(V value, int index, V *out) {
    if (value.kind != V_LIST || index < 0 || index >= v_list_len(value)) return false;
    *out = v_list_at(value, index);
    return true;
}
static inline bool instar_ffi_is_none(V value) { return is_tag(value, "None") && size(value) == 0; }
static inline bool instar_ffi_variant(V value, const char *variant, V *out) {
    if (!is_tag(value, variant) || size(value) != 1) return false;
    *out = at(value, 0);
    return true;
}
static inline bool instar_ffi_as_some(V value, V *out) { return instar_ffi_variant(value, "Some", out); }
static inline bool instar_ffi_as_ok(V value, V *out) { return instar_ffi_variant(value, "Ok", out); }
static inline bool instar_ffi_as_err(V value, V *out) { return instar_ffi_variant(value, "Err", out); }

static inline uint64_t instar_ffi_pid(V value) { return (uint64_t)value.i; }
// Sends a local actor a value matching its message type. Returns true if the
// runtime accepted it. The runtime copies managed data before returning.
// Foreign threads must keep the runtime live and quiesce callbacks before
// shutdown. Pass scalars or values owned and kept live by the calling thread.
// Never retain a borrowed actor value for delivery by a later callback.
bool instar_ffi_send_raw(uint64_t pid, V message);

#endif
