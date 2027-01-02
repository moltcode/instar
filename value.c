#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "value.h"
#include "utf8.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#ifndef INSTAR_TOOL
#include "runtime/rt.h"
#endif

#ifndef INSTAR_TOOL
_Thread_local LmThread lm_thread = {.reductions = INSTAR_DEFAULT_REDUCTIONS};
#else
_Thread_local LmThread lm_thread = {.reductions = INT32_MAX};
#endif
FILE *lm_input, *lm_output;
const char *lm_path = "", *lm_mode = "", *lm_query = "";
int lm_json;
#ifdef INSTAR_TOOL
extern _Noreturn void lm_error(const char *, const char *, int, int, int, int);
static int source_line = 1, source_col = 1, source_start, source_end;
static uintptr_t compiler_stack;
static uint64_t compiler_heap_limit = (uint64_t)LM_COMPILER_HEAP_DEFAULT_MB << 20;

void lm_configure_compiler_heap(void) {
    const char *setting = getenv("INSTAR_COMPILER_HEAP_LIMIT_MB");
    if (!setting || !*setting || setting[strspn(setting, "0123456789")])
        return;
    // strtoull saturates on overflow, which also takes the configured maximum.
    unsigned long long mb = strtoull(setting, NULL, 10);
    if (mb > LM_COMPILER_HEAP_MAX_MB) mb = LM_COMPILER_HEAP_MAX_MB;
    if (mb > 0) compiler_heap_limit = (uint64_t)mb << 20;
}
#endif

_Noreturn void lm_fail(const char *s) {
#ifndef INSTAR_TOOL
    if (rt_in_actor())
        rt_panic(s);
#else
    lm_error("L002", strncmp(s, "L002 ", 5) ? s : s + 5, source_line, source_col, source_start,
             source_end);
#endif
    fprintf(stderr, "%s%s%s\n", *lm_path ? lm_path : "", *lm_path ? ": " : "", s);
    exit(1);
}

#ifndef INSTAR_TOOL
_Noreturn void lm_fail_at(const char *message, const char *function) {
    rt_panic_at(message, function);
}

_Noreturn V lm_panic_at(V reason, const char *function) {
    rt_panic_value(reason, function);
}
#define lm_fail(message) lm_fail_at((message), __func__)
#endif

static _Noreturn void lm_oom(void);

typedef struct Obj Obj;
typedef struct {
    V key, val;
    uint32_t hash;
} Entry;

#define BUFFER_CARD_BINS 64
#define BUFFER_CARD_WORD_BINS (64 * BUFFER_CARD_BINS)

typedef struct {
    uint64_t bits;
    int next; // One-based index of the next nonempty word, or zero.
} BufferCardWord;

static inline size_t buffer_card_words(int buckets) {
    return (size_t)(buckets + BUFFER_CARD_WORD_BINS - 1) / BUFFER_CARD_WORD_BINS;
}

typedef struct {
    V *items;
    int (*spans)[3];
    int span_cap;
    Entry *bins;
    int cap, used, buckets;
    int dirty_items_lo, dirty_items_hi;
    BufferCardWord *dirty_bin_words;
    int dirty_bin_head;
    bool dirty_bins_all;
#ifdef INSTAR_TOOL
    int64_t cursor;
#endif
} Buffer;

static inline const LmStaticString *static_string(V v) {
    return (const LmStaticString *)((const char *)v.ptr - 1);
}

static inline Obj *obj(V v) {
    if (!lm_is_managed(v) || !v.ptr)
        lm_fail("expected heap value");
    return (Obj *)v.ptr;
}

static void *zalloc(size_t n) {
    void *p = calloc(1, n);
    if (!p)
        lm_oom();
    return p;
}

#include "value/heap.inc"
#include "value/region.inc"

// Finding the thread costs a call on macOS, so whoever has the heap already passes it on.
static Obj *alloc_obj_in(LmHeap *h, int kind, int n, size_t payload_bytes, size_t charged_bytes) {
    if (n < 0 || payload_bytes > INT_MAX || charged_bytes > (size_t)INT_MAX + sizeof(Obj))
        lm_fail("value too large");
#ifdef INSTAR_TOOL
    if (charged_bytes > compiler_heap_limit || h->live_bytes > compiler_heap_limit - charged_bytes)
        lm_fail("compiler memory limit exceeded");
#endif
    Obj *o = NULL;
    if (h->region_depth > 0) {
        LmRegion *reg = &h->regions[h->region_depth - 1];
        if (reg->kind != LM_ALLOC_HEAP) {
            o = region_alloc_obj(h, reg, sizeof(Obj) + payload_bytes, charged_bytes);
            o->kind = (uint8_t)kind;
            o->n = n;
            return o;
        }
    }
    o = alloc_in_persistent_heap(h, kind, n, payload_bytes, charged_bytes);
    sync_actor_bytes(h, (int64_t)charged_bytes);
    return o;
}
static Obj *alloc_obj_charged(int kind, int n, size_t payload_bytes, size_t charged_bytes) {
    return alloc_obj_in(cur_heap(), kind, n, payload_bytes, charged_bytes);
}

static V alloc_raw_value(int kind, int n, size_t payload_bytes) {
    Obj *o = alloc_obj_charged(kind, n, payload_bytes, sizeof(Obj) + payload_bytes);
    if (payload_bytes > 0)
        memset(o->data, 0, payload_bytes);
    return (V){ kind, .ptr = o };
}

void lm_collect(void) {
    LmHeap *h = cur_heap();
    // A collection that is under way keeps what died since it began, so it only ends here.
    if (h->inc_phase != INC_IDLE)
        heap_collect_full(h);
    heap_collect_full(h);
    // After the heap, because a dead container there holds on to what it points at in a Pool.
    region_recycle_all(h);
}

bool lm_is_blob(V v) {
    return lm_is_managed(v) && v.ptr != NULL && (obj(v)->flags & OBJ_BLOB) != 0;
}

// Makes room in a heap that nears its limit. True if a whole collection has to follow, because the
// short one left more than a quarter of what could be free.
static bool heap_make_room(LmHeap *h) {
    h->nursery_limit = LM_DEFAULT_NURSERY_LIMIT;
    collect_minor(h);
    region_recycle_all(h);
    if (heap_growth(h) <= heap_room(h) / 3)
        return false;
    if (h->inc_phase == INC_IDLE)
        inc_begin_mark(h);
    return true;
}

void lm_poll_work(int32_t cost) {
#ifndef INSTAR_TOOL
    rt_check_stack(65536);
    lm_thread.reductions -= cost;
    if (lm_thread.reductions <= 0)
        rt_next_turn();
#else
    (void)cost;
    uintptr_t here = (uintptr_t)&here;
    if (!compiler_stack)
        compiler_stack = here;
    if (compiler_stack > here + (3U << 20))
        lm_fail("program nested too deeply");
    if (lm_thread.reductions <= 0)
        lm_thread.reductions = INT32_MAX; // the compiler takes no turns
#endif
    LmHeap *h = cur_heap();
    if (__builtin_expect(h->region_depth > 0, 0)) {
        LmRegion *top = &h->regions[h->region_depth - 1];
        if (top->alloc_since_recycle > 0) {
            if (top->kind == LM_ALLOC_RING && top->cap_bytes > 0 &&
                (top->used_bytes >= top->recycle_limit ||
                 (top->slabs && top->slabs->used > top->last_head_used &&
                  (top->slabs->cap - top->slabs->used) <=
                      (top->slabs->cap - top->last_head_used) / 2U)))
                region_recycle_dead(h, top);
            else if (top->kind == LM_ALLOC_POOL && top->used_bytes >= top->recycle_limit)
                region_recycle_dead(h, top);
        }
    }
    bool finish = false;
    if (__builtin_expect(h->young_bytes >= h->nursery_limit, 0)) {
        if (h->nursery_limit == 0)
            finish = heap_make_room(h);
        else
            collect_minor(h);
    }
    if (__builtin_expect(h->inc_phase != INC_IDLE || h->old_bytes >= h->old_limit, 0)) {
        size_t gc_carry = 0;
        for (;;) {
            size_t pbudget = h->old_debt_bytes > 0 ? 8U : LM_INC_SWEEP_PAGES;
            size_t units = inc_step(h, LM_INC_MARK_BUDGET, pbudget, LM_INC_SWEEP_LARGE);
            bool idle = h->inc_phase == INC_IDLE;
            if (finish ? idle : h->old_debt_bytes == 0 || (idle && h->old_bytes < h->old_limit))
                break;
#ifndef INSTAR_TOOL
            gc_carry += units;
            if (gc_carry >= 512U) {
                int32_t cost = (int32_t)(gc_carry / 512U);
                gc_carry &= 511U;
                rt_charge(cost);
                h = cur_heap();
            }
#else
            (void)units;
            (void)gc_carry;
#endif
        }
    }
    if (finish)
        region_recycle_all(h); // containers that held on to a Pool's garbage are gone now
#ifndef INSTAR_TOOL
    if (__builtin_expect(h->max_bytes > 0, 0))
        rt_check_limit_at_poll();
#endif
}

void lm_poll(void) { lm_poll_work(1); }

// For an actor that is about to take what arrived. The code that gets it may allocate before it
// polls, so the room is made here. The caller roots what it still needs, and other actors may run.
void lm_heap_poll_room(LmHeap *h) {
    if (h->nursery_limit == 0) lm_poll_work(0);
}

void lm_thread_cleanup(void) {
    if (g_root_heap_inited) {
        lm_heap_destroy(&g_root_heap_storage);
        g_root_heap_inited = false;
    }
    page64k_cache_drain();
    lm_thread.heap = NULL;
    lm_top = NULL;
    lm_region_depth = 0;
}

void lm_cleanup(void) {
    lm_thread_cleanup();
#ifdef INSTAR_TOOL
    compiler_stack = 0;
#endif
}

V v_resource(int kind, void *p) {
    LmHeap *h = cur_heap();
    Obj *o = alloc_obj_in(h, V_RESOURCE, 0, 0, sizeof(Obj));
    o->arity = (uint16_t)kind;
    o->ptr = p;
#ifndef INSTAR_TOOL
    if (retained_resource(o)) {
        resource_retain(kind, p);
        if (o->region_id == 0)
            heap_note_external(h, o);
        else if (h->region_depth > 0)
            region_track_external(&h->regions[h->region_depth - 1], o);
    }
#endif
    return (V){ V_RESOURCE, .ptr = o };
}
int v_res_kind(V v) { return v.kind == V_RESOURCE ? (int)obj(v)->arity : -1; }
void *v_res_ptr(V v) { return v.kind == V_RESOURCE ? obj(v)->ptr : NULL; }

static char *raw_str(V v) {
    if (v.kind != V_STRING && v.kind != V_BYTES)
        lm_fail("expected string");
    Obj *o = obj(v);
    return (o->flags & OBJ_BLOB) ? (char *)o->blob->bytes : (char *)o->data;
}

static void set_str_len(V v, int len) {
    Obj *o = obj(v);
    o->n = len;
    raw_str(v)[len] = '\0';
}

static V string(int kind, const void *s, size_t n) {
    if (n >= INT_MAX)
        lm_fail("string too large");
    LmHeap *h = cur_heap();
    if (n >= LM_BLOB_THRESHOLD) {
        Obj *o = alloc_obj_in(h, kind, (int)n, 0, sizeof(Obj) + n + 1);
        o->blob = blob_new(n, s);
        o->flags |= OBJ_BLOB;
        if (o->region_id == 0)
            heap_note_external(h, o);
        else if (h->region_depth > 0)
            region_track_external(&h->regions[h->region_depth - 1], o);
        return (V){ kind, .ptr = o };
    }
    Obj *o = alloc_obj_in(h, kind, (int)n, n + 1, sizeof(Obj) + n + 1);
    if (n && s) {
        memcpy(o->data, s, n);
        ((char *)o->data)[n] = '\0';
    } else {
        memset(o->data, 0, n + 1);
    }
    return (V){ kind, .ptr = o };
}

V literal(const char *s, size_t n) { return string(V_STRING, s, n); }
V vs(const char *s) { return literal(s, strlen(s)); }
V lm_text_sized(size_t n, char **data) {
    V v = string(V_STRING, NULL, n);
    *data = raw_str(v);
    return v;
}
V lm_bytes_sized(size_t n, uint8_t **data) {
    V v = string(V_BYTES, NULL, n);
    *data = (uint8_t *)raw_str(v);
    return v;
}
int lm_format_float(char buf[64], double x) {
    if (isnan(x)) {
        memcpy(buf, "nan", 4);
        return 3;
    }
    if (isinf(x)) {
        if (x < 0.0) {
            memcpy(buf, "-inf", 5);
            return 4;
        }
        memcpy(buf, "inf", 4);
        return 3;
    }
    if (x == 0.0) {
        if (signbit(x)) {
            memcpy(buf, "-0", 3);
            return 2;
        }
        buf[0] = '0';
        buf[1] = '\0';
        return 1;
    }
    int len = snprintf(buf, 64, "%.15g", x);
    if (len > 0 && len < 64 && strtod(buf, NULL) == x) {
        int sig = 0;
        for (int i = 0; i < len && buf[i] != 'e' && buf[i] != 'E'; i++) {
            if (buf[i] >= '0' && buf[i] <= '9') {
                if (sig > 0 || buf[i] != '0')
                    sig++;
            }
        }
        if (sig >= 14 || fabs(x) < 2.2250738585072014e-308) {
            bool has_e = strchr(buf, 'e') != NULL || strchr(buf, 'E') != NULL;
            int lo = 1, hi = sig > 15 ? 15 : sig;
            char best[64];
            memcpy(best, buf, (size_t)len + 1);
            int best_len = len;
            while (lo <= hi) {
                int mid = (lo + hi) / 2;
                char cand[64];
                int clen = snprintf(cand, sizeof cand, "%.*g", mid, x);
                if (clen > 0 && clen < 64 && strtod(cand, NULL) == x) {
                    bool cand_e = strchr(cand, 'e') != NULL || strchr(cand, 'E') != NULL;
                    if (cand_e == has_e && clen < best_len) {
                        memcpy(best, cand, (size_t)clen + 1);
                        best_len = clen;
                    }
                    hi = mid - 1;
                } else {
                    lo = mid + 1;
                }
            }
            memcpy(buf, best, (size_t)best_len + 1);
            return best_len;
        }
        return len;
    }
    len = snprintf(buf, 64, "%.16g", x);
    if (len > 0 && len < 64 && strtod(buf, NULL) == x)
        return len;
    len = snprintf(buf, 64, "%.17g", x);
    return (len > 0 && len < 64) ? len : 0;
}
static const char *interpolation_piece(V v, char buf[64], size_t *n) {
    int printed;
    switch (v.kind) {
    case V_STRING: *n = (size_t)size(v); return str(v);
    case V_BOOL: *n = v.i ? 4 : 5; return v.i ? "true" : "false";
    case V_FLOAT: printed = lm_format_float(buf, v.f); break;
    case V_INT: printed = snprintf(buf, 64, "%" PRId64, v.i); break;
    case V_DURATION: printed = snprintf(buf, 64, "%" PRId64 "ms", v.i); break;
    default: lm_fail("expected scalar for interpolation");
    }
    if (printed < 0 || printed >= 64)
        lm_fail("cannot format scalar");
    *n = (size_t)printed;
    return buf;
}
V lm_display(V v) {
    if (v.kind == V_STRING)
        return v;
    char buf[64];
    size_t n;
    const char *s = interpolation_piece(v, buf, &n);
    return literal(s, n);
}
V lm_interpolate(int count, const V *parts) {
    char buf[64];
    size_t total = 0;
    for (int i = 0; i < count; i++) {
        size_t n;
        interpolation_piece(parts[i], buf, &n);
        if (n >= (size_t)INT_MAX - total)
            lm_fail("string too large");
        total += n;
    }
    V out = literal(NULL, total);
    char *dst = raw_str(out);
    for (int i = 0; i < count; i++) {
        size_t n;
        const char *src = interpolation_piece(parts[i], buf, &n);
        memcpy(dst, src, n);
        dst += n;
    }
    return out;
}
V v_bytes(const uint8_t *p, size_t n) { return string(V_BYTES, p, n); }
const char *str(V v) { return lm_is_static_string(v) ? static_string(v)->bytes : raw_str(v); }

static V group(int kind, const char *label, int n, V *a, size_t extra) {
    LmHeap *h = cur_heap();
    size_t slots_bytes = (size_t)n * sizeof(V);
    Obj *o = alloc_obj_in(h, kind, n, slots_bytes + extra, sizeof(Obj) + slots_bytes + extra);
    if (n > 0) {
        if (a) {
            memcpy(o->data, a, slots_bytes);
            if (h->region_depth > 0)
                lm_check_escape_range(o, a, n);
        } else {
            memset(o->data, 0, slots_bytes);
        }
    }
    if (extra > 0)
        memset((char *)(o->data + n), 0, extra);
    o->label = label;
    return (V){ kind, .ptr = o };
}

V sequence(int n, V *a) { return group(V_LIST, NULL, n, a, 0); }
V lm_tuple(int n, V *a) {
    if (n < 2 || n > 8)
        lm_fail("tuples need 2 to 8 elements");
    return group(V_TUPLE, NULL, n, a, 0);
}
V lm_list_sized(int64_t n) {
    if (n > INT_MAX)
        lm_fail("value too large");
    int count = n > 0 ? (int)n : 0;
    return sequence(count, NULL);
}
V tag(const char *s, int n, V *a) { return group(V_TAG, s, n, a, 0); }
V lm_tag_in_persistent_heap(LmHeap *dst, const char *label, int n, const V *fields, size_t *charged_out) {
    size_t slots_bytes = (size_t)n * sizeof(V);
    size_t charged = sizeof(Obj) + slots_bytes;
    Obj *o = alloc_in_persistent_heap(dst, V_TAG, n, slots_bytes, charged);
    if (n > 0) {
        if (fields)
            memcpy(o->data, fields, slots_bytes);
        else
            memset(o->data, 0, slots_bytes);
    }
    o->label = label;
    if (charged_out)
        *charged_out = charged;
    return (V){ V_TAG, .ptr = o };
}
const char *name(V v) {
    if (v.kind == V_TAG)
        return lm_tag_name(v);
    if (v.kind != V_RECORD)
        return "";
    Obj *o = obj(v);
    return o->flags & OBJ_STATIC_RECORD ? o->layout->name : o->label;
}
int lm_static_size(V v) { return static_string(v)->length; }
V at(V v, int i) {
    if (i < 0 || i >= size(v))
        lm_fail("index out of range");
    if (v.kind == V_BUFFER)
        return obj(v)->buf->items[i];
    if (v.kind == V_BYTES || v.kind == V_STRING)
        return vi((unsigned char)str(v)[i]);
    return obj(v)->data[i];
}
// Inline verb blocks fill a list they allocated before the loop, then trim it.
void lm_list_store(V v, int64_t i, V x) {
    if (v.kind != V_LIST || i < 0 || i >= size(v))
        lm_fail("index out of bounds");
    lm_init_slot(obj(v), (int)i, x);
}
// A long list literal writes its items straight into the new list. Nothing else runs until
// lm_list_filled has told the collector about them.
V *lm_list_items(V v) {
    if (v.kind != V_LIST)
        lm_fail("expected heap value");
    return obj(v)->data;
}
void lm_list_filled(V v) {
    Obj *o = obj(v);
    for (int i = 0; i < o->n; i++)
        lm_init_slot(o, i, o->data[i]);
}
void lm_list_trim(V v, int64_t n) {
    if (v.kind != V_LIST || n < 0 || n > size(v))
        lm_fail("invalid length");
    for (int i = (int)n; i < size(v); i++)
        lm_init_slot(obj(v), i, VUNIT);
    obj(v)->n = (int32_t)n;
}
// The rest of a list pattern [first, ..rest] is a copy of the remaining items.
V lm_list_from(V v, int64_t k) {
    int n = size(v);
    if (v.kind != V_LIST || k < 0 || k > n)
        lm_fail("index out of bounds");
    return sequence(n - (int)k, n > k ? obj(v)->data + k : NULL);
}
bool lm_text_starts(V s, V prefix) {
    int n = size(s), m = size(prefix);
    return n >= m && !memcmp(str(s), str(prefix), (size_t)m);
}
V lm_text_from(V s, V prefix) {
    int n = size(s), m = size(prefix);
    if (m > n)
        lm_fail("index out of bounds");
    return literal(str(s) + m, (size_t)(n - m));
}
void set_at(V v, int i, V x) {
    if (i < 0 || i >= size(v) || v.kind != V_TAG)
        lm_fail("invalid request field");
    lm_init_slot(obj(v), i, x);
}
static const char **inline_keys(Obj *o) { return (const char **)(o->data + o->n); }
static const char *const *keys(V v) {
    Obj *o = obj(v);
    return o->flags & OBJ_STATIC_RECORD ? o->layout->keys : inline_keys(o);
}
static int record_display_offset(V v, int i) {
    Obj *o = obj(v);
    if ((o->flags & OBJ_STATIC_RECORD) && o->layout->order)
        return o->layout->order[i];
    return i;
}
static int locate(V v, const char *s) {
    const char *const *labels = keys(v);
    for (int i = 0; i < size(v); i++)
        if (!strcmp(labels[i], s))
            return i;
    return -1;
}
V field(V v, const char *s) {
    if (v.kind != V_RECORD)
        lm_fail("expected record");
    int i = locate(v, s);
    if (i < 0)
        lm_fail("unknown field");
    return at(v, i);
}
V opt_field(V v, const char *s) {
    if (v.kind != V_RECORD)
        return VUNIT;
    int i = locate(v, s);
    return i >= 0 ? at(v, i) : VUNIT;
}
V lm_record_new(const LmRecordLayout *layout, V *a) {
    V v = group(V_RECORD, NULL, layout->count, a, 0);
    Obj *o = obj(v);
    o->layout = layout;
    o->flags |= OBJ_STATIC_RECORD;
    return v;
}
V lm_record_field(V v, const LmRecordLayout *layout, int offset) {
    if (v.kind == V_RECORD) {
        Obj *o = obj(v);
        if ((o->flags & OBJ_STATIC_RECORD) && o->layout->keys == layout->keys)
            return o->data[offset];
    }
    return field(v, layout->keys[offset]);
}
const LmRecordLayout *lm_record_layout(V v) {
    if (v.kind != V_RECORD) return NULL;
    Obj *o = obj(v);
    return o->flags & OBJ_STATIC_RECORD ? o->layout : NULL;
}
static V dynamic_record(const char *s, int n, V base) {
    int len = base.kind == V_RECORD ? size(base) : n;
    V v = group(V_RECORD, s, len, NULL, (size_t)len * sizeof(char *));
    if (base.kind == V_RECORD && len > 0) {
        for (int i = 0; i < len; i++) {
            int j = record_display_offset(base, i);
            inline_keys(obj(v))[i] = keys(base)[j];
            obj(v)->data[i] = obj(base)->data[j];
        }
    }
    return v;
}
V lm_record_update(V base, const LmRecordLayout *layout, int n,
                   const int *offsets, const V *values) {
    if (base.kind != V_RECORD)
        lm_fail("expected record");
    Obj *old = obj(base);
    bool same_layout = (old->flags & OBJ_STATIC_RECORD)
        && (old->layout == layout || (layout->keys && old->layout->keys == layout->keys));
    V v = same_layout ? lm_record_new(old->layout, old->data)
                      : dynamic_record(layout->name, 0, base);
    Obj *o = obj(v);
    for (int i = 0; i < n; i++) {
        int offset = offsets[i];
        if (!same_layout)
            offset = locate(v, layout->keys[offset]);
        if (offset < 0)
            lm_fail("unknown field in record update");
        o->data[offset] = values[i];
    }
    lm_check_escape_range(o, o->data, o->n);
    return v;
}
V record(const char *s, int n, const char **k, V *a, V base) {
    V v = dynamic_record(s, n, base);
    Obj *o = obj(v);
    const char **labels = inline_keys(o);
    for (int i = 0; i < n; i++) {
        int j = base.kind == V_RECORD ? locate(v, k[i]) : i;
        if (j < 0)
            lm_fail("unknown field in record update");
        labels[j] = k[i];
        o->data[j] = a[i];
    }
    lm_check_escape_range(o, o->data, o->n);
    return v;
}
V closure(InstarFn f, int n, V *env, int arity) {
    V v = group(V_FN, NULL, n, env, 0);
    obj(v)->fn = f;
    obj(v)->arity = (uint16_t)arity;
    return v;
}
V invoke(V v, int n, V *a) {
    if (v.kind != V_FN || (int)obj(v)->arity != n)
        lm_fail("invalid closure call");
    return obj(v)->fn(obj(v)->data, a);
}
V lm_dyn_new(V value, V dictionary) {
    V box = group(V_DYN, NULL, 1, &value, 0);
    obj(box)->vtable = (LmVtable)dictionary.ptr;
    return box;
}
V lm_dyn_call(V box, int method, V *args) {
    if (box.kind != V_DYN) lm_fail("expected boxed trait");
    Obj *o = obj(box);
    args[0] = o->data[0];
    return o->vtable[method](NULL, args);
}
V B_Ref_new(V value) { return group(V_REF, NULL, 1, &value, 0); }
V B_Ref_get(V ref) {
    if (ref.kind != V_REF) lm_fail("expected Ref");
    return obj(ref)->data[0];
}
V B_Ref_set(V ref, V value) {
    if (ref.kind != V_REF) lm_fail("expected Ref");
    lm_init_slot(obj(ref), 0, value);
    return VUNIT;
}
V B_Ref_update(V ref, V update) {
    V roots[] = {ref, update, B_Ref_get(ref)};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    V value = invoke(roots[1], 1, &roots[2]);
    return lm_return(&f, B_Ref_set(roots[0], value));
}
#ifndef INSTAR_TOOL
static const LmStaticTag none_tag = {"None"};
static V optional(bool some, V v) { return some ? tag("Some", 1, &v) : lm_static_tag(&none_tag); }

V lm_weakable_ref(V value) {
    LmHeap *heap = cur_heap();
    size_t bytes = sizeof(Obj) + sizeof(V);
    Obj *ref = alloc_in_persistent_heap(heap, V_REF, 1, sizeof(V), bytes);
    ref->data[0] = value;
    lm_check_escape(ref, value);
    sync_actor_bytes(heap, (int64_t)bytes);
    return (V){V_REF, .ptr = ref};
}

V lm_ref_downgrade(V value) {
    Obj *ref = obj(value);
    LmHeap *heap = cur_heap();
    if (ref->kind != V_REF || ref->region_id != 0 || obj_owner_heap(ref) != heap)
        lm_fail("weak reference requires an owned persistent Ref");
    LmWeakRef *weak = ref->ptr;
    if (!weak) {
        weak = zalloc(sizeof(*weak));
        atomic_init(&weak->refs, 1);
        weak->owner = rt_current_pid_raw();
        weak->target = ref;
        ref->ptr = weak;
        heap_note_external(heap, ref);
    }
    return v_resource(RT_RES_WEAK_REF, weak);
}

V lm_ref_upgrade(V value) {
    if (v_res_kind(value) != RT_RES_WEAK_REF) return optional(false, VUNIT);
    LmWeakRef *weak = v_res_ptr(value);
    LmHeap *heap = cur_heap();
    if (weak->owner != rt_current_pid_raw() || !weak->target) return optional(false, VUNIT);
    Obj *ref = weak->target;
    if (heap->inc_phase == INC_SWEEP && (ref->flags & OBJ_OLD) && !(ref->flags & OBJ_MARKED)) {
        LmOldPage *page = (LmOldPage *)((uintptr_t)ref & LM_PAGE_MASK);
        if (page->sweep_cycle != heap->sweep_cycle) return optional(false, VUNIT);
    }
    V target = {V_REF, .ptr = ref};
    if (heap->inc_phase == INC_MARK) mark_in(heap, target);
    return optional(true, target);
}
#endif

// Keep the heap representation and GC state private to this translation unit.
// Both the bootstrap tool and generated programs build this value implementation.
#include "value/operators.inc"
#include "value/text.inc"
#include "value/buffer.inc"
#include "value/map.inc"
#ifndef INSTAR_TOOL
#include "stdlib/collections.inc"
#include "stdlib/text.inc"
#include "stdlib/order.inc"
#endif
#include "stdlib/json.inc"
#include "value/builtins.inc"
