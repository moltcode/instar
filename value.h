#ifndef INSTAR_VALUE_H
#define INSTAR_VALUE_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int64_t kind;
    union {
        int64_t i;
        double f;
        void *ptr;
    };
} V;
enum {
    V_UNIT,
    V_INT,
    V_FLOAT,
    V_BOOL,
    V_DURATION,
    V_STRING,
    V_BYTES,
    V_TAG,
    V_RECORD,
    V_LIST,
    V_FN,
    V_PID,
    V_REPLY,
    V_RESOURCE,
    V_BUFFER,
    V_MAP,
    V_TUPLE,
    V_REF,
    V_DYN
};
typedef V (*InstarFn)(V *, V *);
// An immutable table owned by the compiled program. Boxed values own one
// ordinary actor-heap payload and share only this table across local heaps.
typedef const InstarFn *LmVtable;
V lm_dyn_new(V value, V dictionary);
V lm_dyn_call(V box, int method, V *args);
V B_Ref_new(V value);
V B_Ref_get(V ref);
V B_Ref_set(V ref, V value);
V B_Ref_update(V ref, V update);
V lm_weakable_ref(V value);
V lm_ref_downgrade(V ref);
V lm_ref_upgrade(V weak);
#define VUNIT ((V){0})
static inline V lm_trait_evidence(LmVtable table) { return (V){V_UNIT, .ptr = (void *)table}; }
static inline InstarFn lm_trait_method(V dict, int method) { return ((LmVtable)dict.ptr)[method]; }
static inline V vi(int64_t i) { return (V){V_INT, .i = i}; }
static inline V vb(bool b) { return (V){V_BOOL, .i = b}; }
static inline V vf(double f) { return (V){V_FLOAT, .f = f}; }
static inline V vd(int64_t ms) { return (V){V_DURATION, .i = ms}; }
static inline V B_Duration_ms(V number) { return vd(number.i); }
// The same, stored through a pointer. In a debug build each call of the ones above takes stack
// space in its caller, which adds up over a long list literal.
static inline void lm_put_vi(V *to, int64_t i) { *to = vi(i); }
static inline void lm_put_vb(V *to, bool b) { *to = vb(b); }
static inline void lm_put_vf(V *to, double f) { *to = vf(f); }
static inline void lm_put_vd(V *to, int64_t ms) { *to = vd(ms); }
V vs(const char *);
V lm_display(V);
int lm_format_float(char buf[64], double x);
typedef struct {
    const char *bytes;
    int length;
} LmStaticString;
static inline V lm_static_string(const LmStaticString *text) {
    // The low bit distinguishes a read-only literal from a heap object.
    return (V){V_STRING, .ptr = (char *)text + 1};
}
static inline bool lm_is_static_string(V v) {
    return v.kind == V_STRING && ((uintptr_t)v.ptr & 1U) != 0;
}
// A variant without fields is the same for every use, so it is a constant like a string literal.
typedef struct {
    const char *name;
} LmStaticTag;
static inline V lm_static_tag(const LmStaticTag *variant) {
    return (V){V_TAG, .ptr = (char *)variant + 1};
}
static inline bool lm_is_managed(V v) {
    return ((v.kind >= V_STRING && v.kind <= V_FN) || v.kind >= V_RESOURCE)
        && ((uintptr_t)v.ptr & 1U) == 0;
}
V lm_interpolate(int, const V *);
const char *str(V);
V tag(const char *, int, V *);
V lm_tuple(int, V *);
const char *name(V);
V at(V, int);
V lm_bytes_at(V, int64_t);
V lm_vec_at(V, int64_t);
V lm_vec_to_list(V);
V lm_map_pair_at(V, int64_t);
int lm_map_len(V);
V lm_map_from(V);
V lm_map_pairs(V);
void lm_list_store(V, int64_t, V);
V *lm_list_items(V);
void lm_list_filled(V);
void lm_list_trim(V, int64_t);
V lm_list_sort(V, V);
V lm_list_from(V, int64_t);
bool lm_text_starts(V, V);
V lm_text_from(V, V);
void set_at(V, int, V);
V field(V, const char *);
V opt_field(V, const char *);
typedef struct {
    const char *name;
    int count;
    const char *const *keys;
    const int *order;
} LmRecordLayout;
V lm_record_new(const LmRecordLayout *, V *);
V lm_record_update(V, const LmRecordLayout *, int, const int *, const V *);
V lm_record_field(V, const LmRecordLayout *, int);
const LmRecordLayout *lm_record_layout(V);
V invoke(V, int, V *);
bool equal(V, V);
V record(const char *, int, const char **, V *, V);
V closure(InstarFn, int, V *, int);
// `n` empty slots for n.map and n.keep. Like the other counted blocks, n < 1 means no items.
V lm_list_sized(int64_t n);
V sequence(int, V *);
V op(const char *, V, V);
bool lm_same(V, V);
V literal(const char *, size_t);
// Text or bytes of n zeroes, to fill in before anything else sees the value. With no buffer in
// between, nothing is left behind when the allocation runs the actor out of memory.
V lm_text_sized(size_t n, char **data);
V lm_bytes_sized(size_t n, uint8_t **data);
V unquote(V);
typedef struct LmSchema {
    const char *kind, *name;
    int count;
    const char **keys;
    const struct LmSchema **children;
    const LmRecordLayout *layout;
} LmSchema;
V lm_json_read_as(V, const LmSchema *, bool);
V lm_json_write_as(V, const LmSchema *, bool);
V lm_json_decode(V);
V lm_json_decode_bounded(V input, int max_bytes, const char *limit_error);
V lm_json_member(V object, const char *key);
V lm_json_encode(V);
const char *lm_json_try_encode(V, V *text);
void show(FILE *, V);

// Values in generated code stay in explicit slots across allocation and polls.
typedef struct LmFrame {
    struct LmFrame *prev;
    V *slots;
    int count;
} LmFrame;
typedef struct LmHeap LmHeap;
enum {
    LM_ALLOC_HEAP = 0,
    LM_ALLOC_ARENA = 1,
    LM_ALLOC_POOL = 2,
    LM_ALLOC_FIXED = 3,
    LM_ALLOC_RING = 4,
    LM_ALLOC_TURN_ARENA = 5,
};
// What generated code and the scheduler touch all the time. An actor never changes its thread, and
// finding a thread-local costs a call on macOS, so one struct means one lookup for all of it.
typedef struct {
    LmFrame *top;
    LmHeap *heap;        // NULL until an actor runs: then it is the thread's root heap
    int region_depth;    // of the heap in use
    int32_t reductions;  // left in the actor's turn
    uintptr_t stack_low; // 0 outside actors
} LmThread;
extern _Thread_local LmThread lm_thread;
#define lm_top lm_thread.top
#define lm_region_depth lm_thread.region_depth
void lm_mark(V);
void lm_mark_stack(LmFrame *);
void lm_collect(void);
bool lm_is_blob(V v);
void lm_cleanup(void);
void lm_thread_cleanup(void);
void lm_set_thread_page_cache_cap(int cap);
void lm_poll(void);
enum { LM_LOOP_BATCH = 1024 };
void lm_poll_work(int32_t);
// Only loops that allocate nothing count their rounds in batches, so the turn is all there is to
// check. The stack was checked where the function that holds the loop, or its caller, was entered.
static inline void lm_loop_charge(int32_t cost) {
    lm_thread.reductions -= cost;
    if (__builtin_expect(lm_thread.reductions <= 0, 0))
        lm_poll_work(0);
}

static inline void lm_loop_flush(unsigned *remaining) {
    if (*remaining != LM_LOOP_BATCH) {
        int32_t cost = LM_LOOP_BATCH - (int32_t)*remaining;
        *remaining = LM_LOOP_BATCH;
        lm_loop_charge(cost);
    }
}
_Noreturn void lm_fail(const char *);

// The start of every heap value, for reads that are too frequent for a call. value/heap.inc holds
// the full layout and asserts that the two agree.
typedef struct {
    void *link;
    const void *info; // of a variant, its name
    int32_t n;
    uint32_t bytes;
    uint64_t gc;
    V items[];
} LmItems;
int lm_static_size(V);
static inline int size(V v) {
    if (!lm_is_managed(v))
        return lm_is_static_string(v) ? lm_static_size(v) : 0;
    if (!v.ptr)
        lm_fail("expected heap value");
    return ((const LmItems *)v.ptr)->n;
}
static inline const char *lm_tag_name(V v) {
    if (!lm_is_managed(v))
        return ((const LmStaticTag *)((const char *)v.ptr - 1))->name;
    if (!v.ptr)
        lm_fail("expected heap value");
    return ((const LmItems *)v.ptr)->info;
}
// Names come from string literals, which the linker mostly merges, so the first test usually
// decides a match and the second a mismatch.
static inline bool is_tag(V v, const char *s) {
    if (v.kind != V_TAG)
        return false;
    const char *name = lm_tag_name(v);
    return name == s || (*name == *s && !strcmp(name, s));
}
// A field of a tuple or a part of a variant or list after a shape test.
static inline V lm_part(V v, int i) {
    if ((v.kind != V_TAG && v.kind != V_LIST && v.kind != V_TUPLE) || !lm_is_managed(v) || !v.ptr || i < 0
        || i >= ((const LmItems *)v.ptr)->n)
        lm_fail("index out of range");
    return ((const LmItems *)v.ptr)->items[i];
}
// What ..rest or "--" + name stands for in a receive guard. The guard runs for every message that
// waits, each time the mailbox is scanned, so it reads the rest where it is instead of copying it.
typedef struct {
    V of;
    int from;
} LmRest;
static inline int lm_rest_len(LmRest r) { return size(r.of) - r.from; }
bool lm_rest_same(LmRest, LmRest);
int lm_rest_order(LmRest, LmRest);
static inline V lm_list_at(V v, int64_t i) {
    if (v.kind != V_LIST || !v.ptr || i < 0 || i >= ((const LmItems *)v.ptr)->n)
        lm_fail("index out of bounds");
    return ((const LmItems *)v.ptr)->items[i];
}
// Fills a slot of a list that a verb block has just made. The collector has to hear about a heap
// value in it, but not about a number.
static inline void lm_list_put(V v, int64_t i, V x) {
    if (lm_is_managed(x)) {
        lm_list_store(v, i, x);
        return;
    }
    if (v.kind != V_LIST || !v.ptr || i < 0 || i >= ((const LmItems *)v.ptr)->n)
        lm_fail("index out of bounds");
    ((LmItems *)v.ptr)->items[i] = x;
}

static inline int64_t lm_int_add(int64_t a, int64_t b) {
    int64_t result;
    if (__builtin_add_overflow(a, b, &result)) lm_fail("integer overflow");
    return result;
}

static inline int64_t lm_int_sub(int64_t a, int64_t b) {
    int64_t result;
    if (__builtin_sub_overflow(a, b, &result)) lm_fail("integer overflow");
    return result;
}

static inline int64_t lm_int_mul(int64_t a, int64_t b) {
    int64_t result;
    if (__builtin_mul_overflow(a, b, &result)) lm_fail("integer overflow");
    return result;
}

static inline int64_t lm_int_pow(int64_t base, int64_t exponent) {
    if (exponent < 0)
        lm_fail("negative integer exponent");
    int64_t result = 1;
    while (exponent) {
        if (exponent & 1)
            result = lm_int_mul(result, base);
        exponent >>= 1;
        if (exponent)
            base = lm_int_mul(base, base);
    }
    return result;
}

static inline int64_t lm_int_divmod(int64_t a, int64_t b, bool remainder) {
    if (b == 0) lm_fail("division by zero");
    if (a == INT64_MIN && b == -1) {
        if (remainder) return 0;
        lm_fail("integer overflow");
    }
    return remainder ? a % b : a / b;
}

static inline int64_t lm_int_band(int64_t a, int64_t b) {
    return (int64_t)((uint64_t)a & (uint64_t)b);
}

static inline int64_t lm_int_bor(int64_t a, int64_t b) {
    return (int64_t)((uint64_t)a | (uint64_t)b);
}

static inline int64_t lm_int_bxor(int64_t a, int64_t b) {
    return (int64_t)((uint64_t)a ^ (uint64_t)b);
}

static inline int64_t lm_int_bnot(int64_t a) {
    return (int64_t)(~(uint64_t)a);
}

static inline int64_t lm_int_shl(int64_t a, int64_t b) {
    if (b < 0 || b >= 64) lm_fail("shift count out of range");
    return (int64_t)((uint64_t)a << (unsigned)b);
}

static inline int64_t lm_int_shr(int64_t a, int64_t b) {
    if (b < 0 || b >= 64) lm_fail("shift count out of range");
    if (a >= 0 || b == 0) return (int64_t)((uint64_t)a >> (unsigned)b);
    return (int64_t)(~((~(uint64_t)a) >> (unsigned)b));
}
LmHeap *lm_heap_new(int policy, int64_t max_bytes);
void lm_heap_set_policy(LmHeap *, int policy, int64_t policy_cap);
void lm_heap_destroy(LmHeap *);
bool lm_heap_destroy_step(LmHeap *, size_t budget);
size_t lm_heap_adopt_young(LmHeap *dst, LmHeap *src);
V lm_tag_in_persistent_heap(LmHeap *dst, const char *label, int n, const V *fields, size_t *charged_out);
LmHeap **lm_heap_reap_next_ptr(LmHeap *);
LmHeap *lm_set_heap(LmHeap *);
void lm_heap_set_owner(LmHeap *, void *actor);
LmHeap *lm_get_heap(void);
LmHeap *lm_root_heap(void);
int64_t lm_heap_live_bytes(const LmHeap *);
size_t lm_heap_struct_size(void);
void lm_heap_charged(LmHeap *);
void lm_heap_poll_room(LmHeap *);
void lm_heap_count_outside(LmHeap *, int64_t bytes);
void lm_heap_collect_soon(LmHeap *);
bool lm_step_custom_heap(LmHeap *, size_t work_units,
                         bool (*mark_step_fn)(void *ud, size_t root_budget), void *ud);
typedef enum {
    LM_COPY_OK = 0,
    LM_COPY_SWITCHED = 1,
    LM_COPY_ABORT = 2,
    LM_COPY_NEED_SLOT = 3,
} LmCopyStatus;
typedef LmCopyStatus (*LmCopyYieldFn)(void *ud, V partial_root, size_t slice_bytes,
                                      int32_t reductions, bool ctx_spilled, bool ctx_heavy,
                                      bool more_work);
size_t lm_copy_last_peak_work(void);
LmCopyStatus lm_copy_to_heap_sliced(LmHeap *dst, V, V *out_val, size_t *steps_out, size_t *rem_bytes_out,
                                    LmCopyYieldFn yield_fn, void *yield_ud);
V lm_copy_to_heap(LmHeap *dst, V);
V lm_copy_to_heap_uncharged(LmHeap *dst, V, size_t *bytes_out);
V lm_copy_to_heap_counted(LmHeap *dst, V, size_t *nodes_out);
int lm_parse_allocator(V spec, int64_t *cap_out);
int lm_region_mark(LmFrame *);
int lm_alloc_enter(LmFrame *, V spec, int slot_cut);
V lm_alloc_leave(LmFrame *, int mark, int slot_cut, int slot_end, V res);
V lm_alloc_unwind(LmFrame *, int mark, int slot_cut, int slot_end, V res);
// A value that the runtime keeps, such as a queued message, outlives the allocator scope that
// the actor has open. Between these two calls new values go to the heap itself.
int lm_enter_heap(void);
void lm_leave_heap(int mark);
void lm_unwind_tail(LmFrame *, int keep_slots);
// Free every region of the current heap. Only for an actor that is about to exit.
void lm_drop_regions(void);
V lm_unwind_return(LmFrame *, V);
int lm_turn_begin(LmFrame *);
void lm_turn_end(LmFrame *, int mark);
static inline V lm_return(LmFrame *f, V v) {
    if (__builtin_expect(lm_region_depth > 0, 0))
        return lm_unwind_return(f, v);
    lm_top = f->prev;
    return v;
}
// How a compiled function leaves. The compiler knows by then which of these it needs, and the
// constant it passes lets the C compiler drop the rest.
enum {
    LM_FRAMED = 1,  // it linked its frame
    LM_SCOPED = 2,  // it opened allocator scopes, which end with it
    LM_COUNTED = 4, // it repeats itself, and its last rounds are not counted yet
};
static inline V lm_leave(LmFrame *f, unsigned *loop_budget, int how, V v) {
    if (how & LM_COUNTED)
        lm_loop_flush(loop_budget);
    if (how & LM_SCOPED)
        return lm_return(f, v);
    if (how & LM_FRAMED)
        lm_top = f->prev;
    return v;
}
// The library functions that the compiler calls by name, see value/builtins.inc.
V B_text(V number);
V B_join(V parts, V sep);
V B_panic(V reason);
#ifndef INSTAR_TOOL
_Noreturn void lm_fail_at(const char *message, const char *function);
_Noreturn V lm_panic_at(V reason, const char *function);
#if defined(INSTAR_ENTRY_H)
// Generated C can keep the caller's name even when native symbols are stripped.
#define lm_fail(message) lm_fail_at((message), __func__)
#define B_panic(...) lm_panic_at((__VA_ARGS__), __func__)
#endif
#endif
#ifdef INSTAR_TOOL
#define LM_COMPILER_HEAP_DEFAULT_MB 8192
#define LM_COMPILER_HEAP_MAX_MB 8192
void lm_configure_compiler_heap(void);
V B_read_line(void);
V B_mode(void);
V B_query(void);
V B_emit(V text);
V B_source_module(V line);
V B_source_position(V line, V col, V start, V end);
V B_diagnostic_features(void);
V B_diagnostic_details(V expected, V found, V candidates);
V B_unused(V name, V line, V col, V start, V end);
V B_semantic(V kind, V name, V owner, V type, V line, V col, V start, V end);
V B_error_at(V code, V text, V line, V col, V start, V end);
V B_error_fix(V code, V text, V line, V col, V start, V end, V hint,
              V from, V to, V replacement, V description, V resume);
V B_recover(V state, V output, V operation, V detail, V tail);
V B_poison(void);
V B_edit_distance(V left, V right);
V B_found(V kind, V text, V line, V col);
V B_library_home(V name);
V B_buffer(void);
V B_cursor(V v);
V B_set_cursor(V v, V i);
V B_mark_token(V v, V line, V col, V start);
V B_token_at(V v, V i, V part);
V B_push(V v, V x);
V B_put(V v, V key, V x);
V B_lookup(V v, V key);
V B_subbuffer(V v, V key);
V B_len(V v);
V B_item(V v, V i);
V B_set(V v, V i, V x);
V B_truncate(V v, V len);
V B_num(V text);
V B_unquote(V text);
V B_unquote_if_valid(V text);
V B_quote(V text);
V B_char_at(V text, V i);
V B_part(V text, V from, V to);
V B_index_of(V text, V needle);
V B_has_word(V words, V word);
#else
V B_print(V v);
V B_Json_decode(V text);
V B_Json_encode(V json);
V B_Alloc_current(void);
V B_Alloc_stats(void);
V B_Alloc_collect(void);
V B_Map_new(void);
V B_Map_get(V map, V key);
V B_Map_contains(V map, V key);
V B_insert(V map, V key, V value);
V B_remove(V map, V key);
V B_List_build(V n, V fn);
V B_List_get(V list, V i);
V B_List_push(V list, V x);
V B_List_contains(V list, V x);
V B_List_find(V list, V test);
V B_List_any(V list, V test);
V B_List_all(V list, V test);
V B_List_filter(V list, V test);
V B_split_on(V text, V sep);
V B_split_lines(V text);
V B_split_words(V text);
V B_replace_all(V text, V old, V new);
V B_trim_space(V text);
V B_ascii_lower(V text);
V B_Int_to_float(V number);
V B_Float_to_int(V number);
V B_Float_round(V number);
V B_List_extreme(V list, V maximum);
V B_List_unique(V list);
V B_List_tally(V list);
V B_List_take(V list, V length);
V lm_map_entries(V map, const LmRecordLayout *layout);
V B_parse_decimal(V text);
V B_String_contains(V text, V needle);
V B_String_find(V text, V needle);
V B_starts_with(V text, V prefix);
V B_ends_with(V text, V suffix);
V B_bytes(V text);
V B_utf8(V data);
V B_slice(V data, V from, V len);
V B_Bytes_get(V data, V i);
#endif
extern FILE *lm_input, *lm_output;
extern const char *lm_path, *lm_mode, *lm_query;
extern int lm_json;
uint64_t v_hash(V, bool *);
int v_cmp(V, V, bool *);
V v_bytes(const uint8_t *, size_t);
static inline const uint8_t *v_bytes_ptr(V v) { return (const uint8_t *)str(v); }
static inline size_t v_bytes_len(V v) { return (size_t)size(v); }
static inline V v_list(int n, const V *p) { return sequence(n, (V *)p); }
static inline int v_list_len(V v) { return size(v); }
static inline V v_list_at(V v, int i) { return at(v, i); }
static inline V v_record(int n, const char **keys, const V *vals) {
    return record("", n, keys, (V *)vals, VUNIT);
}
static inline V v_pid_make(uint64_t id) { return (V){V_PID, .i = (int64_t)id}; }
static inline V v_reply_make(void *p) { return (V){V_REPLY, .ptr = p}; }
V v_resource(int, void *);
int v_res_kind(V);
void *v_res_ptr(V);
#endif
