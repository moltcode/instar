// The library functions that the compiler calls by name: `fs::exists(p)` becomes B_fs_exists(p)
// and `m.get(k)` on a Map becomes B_Map_get(m, k). Nothing looks a name up while a program runs,
// and a name without a function here or in runtime/ fails to link.
static void need_kind(V v, int kind) {
    if ((int)v.kind != kind)
        lm_fail("builtin called on the wrong kind of value");
}

static void buffer_replace(Obj *o, int index, V value) {
    V prev = o->buf->items[index];
    o->buf->items[index] = value;
    lm_write_barrier_idx(o, index, prev, value);
}

static void buffer_truncate(Obj *o, int length) {
    for (int i = length; i < o->n; i++)
        buffer_replace(o, i, VUNIT);
    o->n = length;
    if (o->buf->dirty_items_hi > length)
        o->buf->dirty_items_hi = length;
    if (o->buf->dirty_items_lo >= o->buf->dirty_items_hi)
        o->buf->dirty_items_lo = o->buf->dirty_items_hi = 0;
}

V B_text(V number) {
    char tmp[24];
    return literal(tmp, (size_t)snprintf(tmp, sizeof tmp, "%" PRId64, number.i));
}
V B_join(V parts, V sep) { return join(parts, sep); }
V B_panic(V reason) { lm_fail(str(reason)); }

#ifdef INSTAR_TOOL
#include <setjmp.h>

extern bool lm_collect_diagnostics;
extern _Noreturn void lm_stop_input(void);
extern V L_recovery_step(V *, V *);
extern void lm_report(const char *, const char *, int, int, int, int, const char *, int, int,
                      const char *, const char *, bool);

// The bootstrap subset has no function values. One compiler entry point dispatches the
// recoverable operations. Undo writes to its shared map and keep old values rooted.
static struct Recovery {
    jmp_buf jump;
    struct Recovery *parent;
    Obj *state, *undo;
} *recovery;
static bool probing_signature;

bool lm_probing_signature(void) { return probing_signature; }

static void rollback_recovery(struct Recovery *at, int checkpoint, int tokens) {
    for (int i = at->undo->n - 2; i >= checkpoint; i -= 2) {
        V key = at->undo->buf->items[i], old = at->undo->buf->items[i + 1];
        if (key.kind == V_INT) {
            buffer_replace(at->state, (int)key.i, old);
            continue;
        }
        Entry *entry = bucket(at->state->buf, buffer_key(key));
        int idx = buffer_bin_index((int)(entry - at->state->buf->bins));
        lm_write_barrier_idx(at->state, idx, entry->val, old);
        entry->val = old;
    }
    buffer_truncate(at->undo, checkpoint);
    buffer_truncate(at->state, tokens);
}

_Noreturn void lm_abort_diagnostic(void) {
    if (recovery) longjmp(recovery->jump, 1);
    lm_stop_input();
}

V B_poison(void) { lm_abort_diagnostic(); }

V B_edit_distance(V left, V right) {
    int n = size(left), m = size(right);
    if (n > 128 || m > 128 || abs(n - m) > 2) return vi(3);
    const char *a = str(left), *b = str(right);
    int row[129];
    for (int j = 0; j <= m; j++) row[j] = j;
    for (int i = 1; i <= n; i++) {
        int diagonal = row[0];
        row[0] = i;
        for (int j = 1; j <= m; j++) {
            int above = row[j];
            int edit = (above < row[j - 1] ? above : row[j - 1]) + 1;
            int replace = diagonal + (a[i - 1] != b[j - 1]);
            row[j] = edit < replace ? edit : replace;
            diagonal = above;
        }
    }
    return vi(row[m]);
}

V B_recover(V state, V output, V operation, V detail, V tail) {
    V args[] = {state, output, operation, detail, tail};
    bool probe = !strcmp(str(operation), "infer");
    bool was_probing = probing_signature;
    if (!probe && !was_probing && !lm_collect_diagnostics)
        return L_recovery_step(NULL, args);

    struct Recovery at = {.parent = recovery, .state = obj(state)};
    LmFrame *parent_frame = lm_top;
    V undo = recovery ? (V){V_BUFFER, .ptr = recovery->undo} : buffer();
    LmFrame frame = {parent_frame, &undo, 1};
    lm_top = &frame;
    at.undo = obj(undo);
    int checkpoint = at.undo->n;
    int tokens = obj(state)->n, written = obj(output)->n;
    recovery = &at;
    probing_signature = probe || was_probing;
    if (setjmp(at.jump)) {
        lm_top = &frame;
        rollback_recovery(&at, checkpoint, tokens);
        buffer_truncate(obj(output), written);
        recovery = at.parent;
        probing_signature = was_probing;
        lm_top = parent_frame;
        return vs("");
    }
    V result = L_recovery_step(NULL, args);
    if (probe) rollback_recovery(&at, checkpoint, tokens);
    else if (!at.parent) buffer_truncate(at.undo, checkpoint);
    recovery = at.parent;
    probing_signature = was_probing;
    lm_top = parent_frame;
    return result.kind ? result : vs("");
}

// The compiler's own vocabulary: tokens, diagnostics and text it builds up in buffers.
static const LmStaticString tool_empty = {"", 0};
#define TOOL_BYTE(n) {(const char *)(const unsigned char[]){(n), 0}, 1}
#define TOOL_BYTE_ROW(n) \
    TOOL_BYTE((n) + 0), TOOL_BYTE((n) + 1), TOOL_BYTE((n) + 2), TOOL_BYTE((n) + 3), \
    TOOL_BYTE((n) + 4), TOOL_BYTE((n) + 5), TOOL_BYTE((n) + 6), TOOL_BYTE((n) + 7), \
    TOOL_BYTE((n) + 8), TOOL_BYTE((n) + 9), TOOL_BYTE((n) + 10), TOOL_BYTE((n) + 11), \
    TOOL_BYTE((n) + 12), TOOL_BYTE((n) + 13), TOOL_BYTE((n) + 14), TOOL_BYTE((n) + 15)
static const LmStaticString tool_bytes[256] = {
    TOOL_BYTE_ROW(0x00), TOOL_BYTE_ROW(0x10), TOOL_BYTE_ROW(0x20), TOOL_BYTE_ROW(0x30),
    TOOL_BYTE_ROW(0x40), TOOL_BYTE_ROW(0x50), TOOL_BYTE_ROW(0x60), TOOL_BYTE_ROW(0x70),
    TOOL_BYTE_ROW(0x80), TOOL_BYTE_ROW(0x90), TOOL_BYTE_ROW(0xa0), TOOL_BYTE_ROW(0xb0),
    TOOL_BYTE_ROW(0xc0), TOOL_BYTE_ROW(0xd0), TOOL_BYTE_ROW(0xe0), TOOL_BYTE_ROW(0xf0),
};
#undef TOOL_BYTE_ROW
#undef TOOL_BYTE

extern void lm_found(const char *, const char *, int, int);
extern const char *lm_library_home(const char *);
extern const char *lm_source_module(int);
V B_read_line(void) {
    char line[65538];
    int n = 0;
    for (;;) {
        int c = fgetc(lm_input);
        if (c == EOF)
            break;
        if (!c || n == 65536)
            lm_fail("L002 invalid byte or line exceeds 64 KiB");
        line[n++] = (char)c;
        if (c == '\n')
            break;
    }
    if (ferror(lm_input) || !instar_valid_utf8((const unsigned char *)line, n))
        lm_fail("L002 cannot read UTF-8 input");
    return literal(line, n);
}
V B_mode(void) { return vs(lm_mode); }
V B_query(void) { return vs(lm_query); }
V B_emit(V text) {
    if (fwrite(str(text), 1, size(text), lm_output) != (size_t)size(text))
        lm_fail("write failed");
    return VUNIT;
}
V B_source_module(V line) { return vs(lm_source_module(line.i)); }
V B_source_position(V line, V col, V start, V end) {
    source_line = line.i;
    source_col = col.i;
    source_start = start.i;
    source_end = end.i;
    return VUNIT;
}
V B_error_at(V code, V text, V line, V col, V start, V end) {
    lm_report(str(code), str(text), line.i, col.i, start.i, end.i, "", 0, 0, "", "", false);
    return VUNIT;
}
V B_error_fix(V code, V text, V line, V col, V start, V end, V hint,
              V from, V to, V replacement, V description, V resume) {
    lm_report(str(code), str(text), line.i, col.i, start.i, end.i, str(hint), from.i, to.i,
              str(replacement), str(description), resume.i);
    return VUNIT;
}
extern bool lm_diagnostic_features(void);
extern void lm_diagnostic_details(const char *, const char *, const char *);
extern void lm_unused(const char *, int, int, int, int);
extern void lm_semantic(const char *, const char *, const char *, const char *, int, int, int, int);
V B_diagnostic_features(void) { return vb(lm_diagnostic_features()); }
V B_diagnostic_details(V expected, V found, V candidates) {
    if (!probing_signature) lm_diagnostic_details(str(expected), str(found), str(candidates));
    return VUNIT;
}
V B_unused(V name, V line, V col, V start, V end) {
    lm_unused(str(name), line.i, col.i, start.i, end.i);
    return VUNIT;
}
V B_semantic(V kind, V name, V owner, V type, V line, V col, V start, V end) {
    lm_semantic(str(kind), str(name), str(owner), str(type), line.i, col.i, start.i, end.i);
    return VUNIT;
}
V B_found(V kind, V text, V line, V col) {
    lm_found(str(kind), str(text), line.i, col.i);
    return VUNIT;
}
V B_library_home(V name) { return vs(lm_library_home(str(name))); }

static Buffer *builder(V v) {
    need_kind(v, V_BUFFER);
    return obj(v)->buf;
}
V B_buffer(void) { return buffer(); }
V B_cursor(V v) { return vi(builder(v)->cursor); }
V B_set_cursor(V v, V i) {
    builder(v)->cursor = i.i;
    return VUNIT;
}
V B_mark_token(V v, V line, V col, V start) {
    Buffer *buf = builder(v);
    Obj *o = obj(v);
    if (o->n >= buf->span_cap) {
        int cap = buf->span_cap ? buf->span_cap * 2 : 256;
        grow(o, (cap - buf->span_cap) * sizeof *buf->spans);
        void *mem = realloc(buf->spans, (size_t)cap * sizeof *buf->spans);
        if (!mem) lm_oom();
        buf->spans = mem;
        buf->span_cap = cap;
    }
    int *span = buf->spans[o->n];
    span[0] = (int)line.i;
    span[1] = (int)col.i;
    span[2] = (int)start.i;
    return VUNIT;
}
V B_token_at(V v, V i, V part) {
    Buffer *buf = builder(v);
    if (i.i < 0 || i.i > size(v) || i.i >= buf->span_cap || part.i < 0 || part.i > 2)
        return vi(0);
    return vi(buf->spans[i.i][part.i]);
}
V B_push(V v, V x) {
    need_kind(v, V_BUFFER);
    push(obj(v), x);
    return VUNIT;
}
V B_put(V v, V key, V x) {
    need_kind(v, V_BUFFER);
    Obj *o = obj(v);
    if (recovery && o == recovery->state) {
        V old = o->buf->used ? bucket(o->buf, buffer_key(key))->val : VUNIT;
        push(recovery->undo, key);
        push(recovery->undo, old);
    }
    store(o, key, x);
    return VUNIT;
}
V B_lookup(V v, V key) {
    Buffer *buf = builder(v);
    V found = buf->used ? bucket(buf, buffer_key(key))->val : VUNIT;
    return found.kind ? found : lm_static_string(&tool_empty);
}
V B_subbuffer(V v, V key) {
    Buffer *buf = builder(v);
    V found = buf->used ? bucket(buf, buffer_key(key))->val : VUNIT;
    if (found.kind)
        return found;
    found = buffer();
    if (probing_signature && recovery->state == obj(v)) B_put(v, key, found);
    else store(obj(v), key, found);
    return found;
}
V B_len(V v) { return vi(size(v)); }
V B_item(V v, V i) { return i.i < 0 || i.i >= size(v) ? lm_static_string(&tool_empty) : at(v, i.i); }
V B_set(V v, V i, V x) {
    need_kind(v, V_BUFFER);
    if (i.i < 0 || i.i >= size(v))
        lm_fail("index out of range");
    if (probing_signature && recovery->state == obj(v)) {
        push(recovery->undo, i);
        push(recovery->undo, at(v, (int)i.i));
    }
    buffer_replace(obj(v), (int)i.i, x);
    return VUNIT;
}
V B_truncate(V v, V len) {
    need_kind(v, V_BUFFER);
    if (len.i < 0 || len.i > size(v))
        lm_fail("invalid length");
    buffer_truncate(obj(v), (int)len.i);
    return VUNIT;
}
static _Noreturn void bad_literal(const char *message) {
    lm_report("L002", message, source_line, source_col, source_start, source_end,
              "", 0, 0, "", "", false);
    lm_abort_diagnostic();
}
V B_num(V text) {
    if (!size(text))
        return vi(0);
    const char *s = str(text);
    char *end;
    errno = 0;
    int64_t x;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        if (!s[2]) bad_literal("invalid or out-of-range integer");
        x = strtoll(s + 2, &end, 16);
    } else if (s[0] == '0' && (s[1] == 'o' || s[1] == 'O')) {
        if (!s[2]) bad_literal("invalid or out-of-range integer");
        x = strtoll(s + 2, &end, 8);
    } else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        if (!s[2]) bad_literal("invalid or out-of-range integer");
        x = strtoll(s + 2, &end, 2);
    } else {
        x = strtoll(s, &end, 10);
    }
    if (errno || *end)
        bad_literal("invalid or out-of-range integer");
    return vi(x);
}
V B_unquote(V text) {
    V decoded = try_unquote(text);
    if (decoded.kind != V_STRING) bad_literal("invalid string escape or surrogate");
    return decoded;
}
V B_unquote_if_valid(V text) {
    V decoded = try_unquote(text);
    return decoded.kind == V_STRING ? decoded : lm_static_string(&tool_empty);
}
V B_quote(V v) {
    int n = size(v), j = 0;
    const unsigned char *s = v_bytes_ptr(v);
    if (n > INT_MAX / 4 - 2)
        lm_fail("string too large");
    V r = literal(NULL, 4 * n + 2);
    char *q = (char *)str(r);
    q[j++] = '"';
    for (int i = 0; i < n; i++) {
        unsigned c = s[i];
        if (c < 32 || c > 126 || c == '?' || c == '\\' || c == '"') {
            snprintf(q + j, 5, "\\%03o", c);
            j += 4;
        } else
            q[j++] = c;
    }
    q[j++] = '"';
    set_str_len(r, j);
    return r;
}
V B_char_at(V text, V i) {
    if (i.i < 0 || i.i >= size(text))
        return lm_static_string(&tool_empty);
    return lm_static_string(&tool_bytes[(unsigned char)str(text)[i.i]]);
}
V B_part(V text, V from, V to) {
    if (from.i < 0 || from.i > to.i || to.i > size(text))
        lm_fail("invalid substring");
    if (from.i == to.i)
        return lm_static_string(&tool_empty);
    return literal(str(text) + from.i, to.i - from.i);
}
V B_index_of(V text, V needle) { return vi(find_text(text, needle)); }
V B_has_word(V words, V word) {
    int length = size(words), n = size(word);
    if (!n || n > length)
        return vb(false);
    const char *list = str(words), *s = str(word);
    for (int i = 0; i <= length - n; i++) {
        if ((i == 0 || list[i - 1] == ' ') && (i + n == length || list[i + n] == ' ') &&
            memcmp(list + i, s, (size_t)n) == 0)
            return vb(true);
    }
    return vb(false);
}
#else
V B_print(V v) {
    show(stdout, v);
    putchar('\n');
    return VUNIT;
}
V B_Int_to_float(V number) { return vf((double)number.i); }

static V float_to_checked_int(double n) {
    // INT64_MAX rounds up as a double. The upper endpoint must be exclusive.
    if (!(n >= -0x1p63 && n < 0x1p63))
        lm_fail("Float out of Int range");
    return vi((int64_t)n);
}
V B_Float_to_int(V number) { return float_to_checked_int(number.f); }
V B_Float_round(V number) { return float_to_checked_int(round(number.f)); }

V instar_math_sqrt(int argc, V *args) {
    (void)argc;
    return vf(sqrt(args[0].f));
}

V B_Json_decode(V text) { return lm_json_decode(text); }
V B_Json_encode(V json) { return lm_json_encode(json); }

V B_Alloc_collect(void) {
    lm_collect();
    return VUNIT;
}

V B_Map_new(void) { return group(V_MAP, NULL, 0, NULL, 0); }
V B_Map_get(V map, V key) {
    need_kind(map, V_MAP);
    const V *found = map_find(map, key, map_hash(key));
    return optional(found != NULL, found ? *found : VUNIT);
}
V B_Map_contains(V map, V key) {
    need_kind(map, V_MAP);
    return vb(map_find(map, key, map_hash(key)) != NULL);
}
V B_insert(V map, V key, V value) {
    need_kind(map, V_MAP);
    return map_put(map, key, value);
}
V B_remove(V map, V key) {
    need_kind(map, V_MAP);
    return map_drop(map, key);
}

V B_List_build(V n, V fn) { return build_list(n.i, fn); }
V B_List_get(V list, V i) {
    bool ok = i.i >= 0 && i.i < size(list);
    return optional(ok, ok ? at(list, i.i) : VUNIT);
}
V B_List_push(V list, V x) {
    need_kind(list, V_LIST);
    int n = size(list);
    V out = sequence(n + 1, NULL);
    memcpy(obj(out)->data, obj(list)->data, (size_t)n * sizeof(V));
    obj(out)->data[n] = x;
    lm_check_escape_range(obj(out), obj(out)->data, n + 1);
    return out;
}
V B_List_contains(V list, V x) {
    V roots[] = {list, x};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    Progress progress = PROGRESS_START;
    int i = 0;
    while (i < size(list) && !equal_walk(at(list, i), x, &progress.walk)) {
        i++;
        order_progress(&progress);
    }
    return lm_return(&f, vb(i < size(list)));
}
// The index of the first item whose `test` gives `want`, or -1. The caller roots both values.
static int first_item(V list, V test, bool want) {
    for (int i = 0; i < size(list); i++) {
        V x = at(list, i);
        if ((invoke(test, 1, &x).i != 0) == want)
            return i;
    }
    return -1;
}
V B_List_find(V list, V test) {
    V roots[] = {list, test};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    int i = first_item(list, test, true);
    return lm_return(&f, optional(i >= 0, i >= 0 ? at(list, i) : VUNIT));
}
V B_List_any(V list, V test) {
    V roots[] = {list, test};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    return lm_return(&f, vb(first_item(list, test, true) >= 0));
}
V B_List_all(V list, V test) {
    V roots[] = {list, test};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    return lm_return(&f, vb(first_item(list, test, false) < 0));
}
V B_List_filter(V list, V test) {
    V roots[] = {list, test, VUNIT};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    roots[2] = sequence(size(list), NULL);
    int count = 0;
    for (int i = 0; i < size(list); i++) {
        V x = at(list, i);
        if (invoke(test, 1, &x).i)
            lm_init_slot(obj(roots[2]), count++, x);
    }
    obj(roots[2])->n = count;
    return lm_return(&f, roots[2]);
}

V B_String_contains(V text, V needle) { return vb(find_text(text, needle) >= 0); }
V B_String_find(V text, V needle) {
    int i = find_text(text, needle);
    return optional(i >= 0, vi(i));
}
V B_starts_with(V text, V prefix) { return vb(lm_text_starts(text, prefix)); }
V B_ends_with(V text, V suffix) {
    int n = size(text), m = size(suffix);
    return vb(n >= m && !memcmp(str(text) + n - m, str(suffix), (size_t)m));
}
V B_bytes(V text) {
    return v_bytes(v_bytes_ptr(text), size(text));
}
V B_utf8(V data) {
    bool ok = instar_valid_utf8(v_bytes_ptr(data), size(data));
    return optional(ok, ok ? literal(str(data), size(data)) : VUNIT);
}
V B_slice(V data, V from, V len) {
    int n = size(data);
    bool ok = from.i >= 0 && len.i >= 0 && from.i <= n && len.i <= n - from.i;
    return optional(ok, ok ? v_bytes(v_bytes_ptr(data) + from.i, len.i) : VUNIT);
}
V B_Bytes_get(V data, V i) { return B_List_get(data, i); }
V lm_bytes_at(V data, int64_t i) {
    if (i < 0 || i >= size(data))
        lm_fail("index out of bounds");
    return at(data, (int)i);
}

enum { INSTAR_MAX_BYTES_ALLOC = 64 * 1024 * 1024 };

// Match push()'s capacity steps so a reservation can grow to the same limit.
enum { VEC_MAX_ITEMS = 1 << 22 };

static V vec_buffer(V v) {
    V buf = field(v, "buf");
    need_kind(buf, V_BUFFER);
    return buf;
}

static V vec_buffer_new(int64_t capacity) {
    if (capacity < 0 || capacity > VEC_MAX_ITEMS)
        lm_fail("vec::with_capacity out of range");
    V roots[] = {buffer()};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    if (capacity > 0) {
        int cap = 16;
        while (cap < capacity)
            cap *= 2;
        size_t bytes = (size_t)cap * sizeof(V);
        Obj *o = obj(roots[0]);
        grow(o, bytes);
        o->buf->items = zalloc(bytes);
        o->buf->cap = cap;
    }
    return lm_return(&f, roots[0]);
}

static void vec_append_items(Obj *dest, V items) {
    int count = size(items);
    if (count > VEC_MAX_ITEMS - dest->n)
        lm_fail("vector item limit exceeded");
    for (int i = 0; i < count; i++)
        push(dest, at(items, i));
}

static V vec_copy_items(V items) {
    V roots[] = {items, VUNIT};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    roots[1] = vec_buffer_new(size(roots[0]));
    vec_append_items(obj(roots[1]), roots[0]);
    return lm_return(&f, roots[1]);
}

static bool vec_has_index(V buf, int64_t index) {
    return index >= 0 && index < size(buf);
}

static int vec_index(V buf, int64_t index) {
    if (!vec_has_index(buf, index))
        lm_fail("vector index out of range");
    return (int)index;
}

V instar_vec_with_capacity(int n, V *args) {
    (void)n;
    return vec_buffer_new(args[0].i);
}

V instar_vec_from_list(int n, V *args) {
    (void)n;
    need_kind(args[0], V_LIST);
    return vec_copy_items(args[0]);
}

V instar_vec_push(int n, V *args) {
    (void)n;
    push(obj(vec_buffer(args[0])), args[1]);
    return VUNIT;
}

V instar_vec_pop(int n, V *args) {
    (void)n;
    V buf = vec_buffer(args[0]);
    int length = size(buf);
    if (!length)
        return optional(false, VUNIT);
    // Once the slot is cleared, the removed value needs its own root.
    V roots[] = {at(buf, length - 1)};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    buffer_truncate(obj(buf), length - 1);
    return lm_return(&f, optional(true, roots[0]));
}

V instar_vec_get(int n, V *args) {
    (void)n;
    V buf = vec_buffer(args[0]);
    int64_t index = args[1].i;
    bool found = vec_has_index(buf, index);
    return optional(found, found ? at(buf, (int)index) : VUNIT);
}

V instar_vec_at(int n, V *args) {
    (void)n;
    return lm_vec_at(args[0], args[1].i);
}

V lm_vec_at(V vec, int64_t index) {
    V buf = vec_buffer(vec);
    return at(buf, vec_index(buf, index));
}

V instar_vec_set(int n, V *args) {
    (void)n;
    V buf = vec_buffer(args[0]);
    buffer_replace(obj(buf), vec_index(buf, args[1].i), args[2]);
    return VUNIT;
}

V instar_vec_len(int n, V *args) {
    (void)n;
    return vi(size(vec_buffer(args[0])));
}

V instar_vec_truncate(int n, V *args) {
    (void)n;
    V buf = vec_buffer(args[0]);
    int64_t length = args[1].i;
    if (length < 0)
        lm_fail("negative vector length");
    if (length < size(buf))
        buffer_truncate(obj(buf), (int)length);
    return VUNIT;
}

static void vec_swap_items(Obj *o, int a, int b) {
    V first = o->buf->items[a];
    buffer_replace(o, a, o->buf->items[b]);
    buffer_replace(o, b, first);
}

V instar_vec_swap(int n, V *args) {
    (void)n;
    V buf = vec_buffer(args[0]);
    int a = vec_index(buf, args[1].i), b = vec_index(buf, args[2].i);
    vec_swap_items(obj(buf), a, b);
    return VUNIT;
}

V instar_vec_reverse(int n, V *args) {
    (void)n;
    Obj *o = obj(vec_buffer(args[0]));
    for (int a = 0, b = o->n - 1; a < b; a++, b--)
        vec_swap_items(o, a, b);
    return VUNIT;
}

V instar_vec_extend(int n, V *args) {
    (void)n;
    need_kind(args[1], V_LIST);
    vec_append_items(obj(vec_buffer(args[0])), args[1]);
    return VUNIT;
}

V instar_vec_to_list(int n, V *args) {
    (void)n;
    return lm_vec_to_list(args[0]);
}

V lm_vec_to_list(V vec) {
    V roots[] = {vec_buffer(vec)};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    V list = sequence(size(roots[0]), NULL);
    Obj *o = obj(roots[0]);
    for (int i = 0; i < o->n; i++)
        lm_init_slot(obj(list), i, o->buf->items[i]);
    return lm_return(&f, list);
}

V instar_vec_clone(int n, V *args) {
    (void)n;
    return vec_copy_items(vec_buffer(args[0]));
}

// Item zero holds the byte length. The other items are String chunks. Keeping
// both in the item array lets standard Buffer copying carry all the state.
static size_t text_builder_length(Obj *o) {
    if (o->n < 1 || o->buf->items[0].kind != V_INT)
        lm_fail("invalid text builder");
    uint64_t length = (uint64_t)o->buf->items[0].i;
    if (length > INSTAR_MAX_BYTES_ALLOC)
        lm_fail("text builder exceeds size limit");
    return (size_t)length;
}

static Obj *text_builder_buffer(V buf) {
    need_kind(buf, V_BUFFER);
    return obj(buf);
}

V instar_text_builder_new(int n, V *args) {
    (void)n;
    (void)args;
    V roots[] = {buffer()};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    push(obj(roots[0]), vi(0));
    return lm_return(&f, roots[0]);
}

static V text_builder_append(V buf, V text, bool line) {
    static const LmStaticString lf = {"\n", 1};
    need_kind(text, V_STRING);
    Obj *o = text_builder_buffer(buf);
    size_t length = text_builder_length(o);
    size_t added = (size_t)size(text) + (size_t)line;
    if (added > INSTAR_MAX_BYTES_ALLOC - length)
        lm_fail("text builder exceeds size limit");
    if (size(text))
        push(o, text);
    if (line)
        push(o, lm_static_string(&lf));
    buffer_replace(o, 0, vi((int64_t)(length + added)));
    return VUNIT;
}

V instar_text_builder_push(int n, V *args) {
    (void)n;
    return text_builder_append(args[0], args[1], false);
}

V instar_text_builder_push_line(int n, V *args) {
    (void)n;
    return text_builder_append(args[0], args[1], true);
}

static V text_builder_push_number(V buf, V number) {
    V roots[] = {buf, VUNIT};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    roots[1] = lm_display(number);
    return lm_return(&f, text_builder_append(roots[0], roots[1], false));
}

V instar_text_builder_push_int(int n, V *args) {
    (void)n;
    return text_builder_push_number(args[0], args[1]);
}

V instar_text_builder_push_float(int n, V *args) {
    (void)n;
    return text_builder_push_number(args[0], args[1]);
}

V instar_text_builder_len(int n, V *args) {
    (void)n;
    return vi((int64_t)text_builder_length(text_builder_buffer(args[0])));
}

V instar_text_builder_clear(int n, V *args) {
    (void)n;
    Obj *o = text_builder_buffer(args[0]);
    (void)text_builder_length(o);
    buffer_truncate(o, 1);
    buffer_replace(o, 0, vi(0));
    return VUNIT;
}

V instar_text_builder_finish(int n, V *args) {
    (void)n;
    V roots[] = {args[0]};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    size_t length = text_builder_length(text_builder_buffer(roots[0]));
    char *dst;
    V out = lm_text_sized(length, &dst);
    Obj *o = obj(roots[0]);
    size_t written = 0;
    for (int i = 1; i < o->n; i++) {
        V part = o->buf->items[i];
        need_kind(part, V_STRING);
        size_t bytes = (size_t)size(part);
        if (bytes > length - written)
            lm_fail("invalid text builder length");
        memcpy(dst + written, str(part), bytes);
        written += bytes;
    }
    if (written != length)
        lm_fail("invalid text builder length");
    return lm_return(&f, out);
}

V instar_bytes_builder_new(int n, V *args) {
    (void)n; (void)args;
    return buffer();
}

static void bytes_builder_append(V buf_v, const uint8_t *src, size_t len) {
    if (len == 0) return;
    need_kind(buf_v, V_BUFFER);
    V roots[] = {buf_v, VUNIT};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    roots[1] = v_bytes(src, len);
    push(obj(roots[0]), roots[1]);
    lm_top = f.prev;
}

V instar_bytes_builder_push(int n, V *args) {
    if (n < 2) lm_fail("bytes::push expects (builder, bytes)");
    need_kind(args[0], V_BUFFER);
    need_kind(args[1], V_BYTES);
    if (size(args[1]) > 0) push(obj(args[0]), args[1]);
    return VUNIT;
}

V instar_bytes_builder_push_u8(int n, V *args) {
    if (n < 2) lm_fail("bytes::push_u8 expects (builder, int)");
    uint8_t b = (uint8_t)((uint64_t)args[1].i & 0xFFU);
    bytes_builder_append(args[0], &b, 1);
    return VUNIT;
}

V instar_bytes_builder_push_u16_be(int n, V *args) {
    if (n < 2) lm_fail("bytes::push_u16_be expects (builder, int)");
    uint16_t v = (uint16_t)((uint64_t)args[1].i & 0xFFFFU);
    uint8_t b[2] = {(uint8_t)(v >> 8), (uint8_t)v};
    bytes_builder_append(args[0], b, 2);
    return VUNIT;
}

V instar_bytes_builder_push_u32_be(int n, V *args) {
    if (n < 2) lm_fail("bytes::push_u32_be expects (builder, int)");
    uint32_t v = (uint32_t)((uint64_t)args[1].i & 0xFFFFFFFFU);
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    bytes_builder_append(args[0], b, 4);
    return VUNIT;
}

V instar_bytes_builder_push_u64_be(int n, V *args) {
    if (n < 2) lm_fail("bytes::push_u64_be expects (builder, int)");
    uint64_t v = (uint64_t)args[1].i;
    uint8_t b[8] = {
        (uint8_t)(v >> 56), (uint8_t)(v >> 48), (uint8_t)(v >> 40), (uint8_t)(v >> 32),
        (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v
    };
    bytes_builder_append(args[0], b, 8);
    return VUNIT;
}

V instar_bytes_builder_push_zeroes(int n, V *args) {
    if (n < 2) lm_fail("bytes::push_zeroes expects (builder, count)");
    need_kind(args[0], V_BUFFER);
    int64_t cnt = args[1].i;
    if (cnt <= 0) return VUNIT;
    if (cnt > INSTAR_MAX_BYTES_ALLOC) lm_fail("bytes::push_zeroes exceeds limit");
    V roots[] = {args[0], VUNIT};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    uint8_t *dst;
    roots[1] = lm_bytes_sized((size_t)cnt, &dst);
    push(obj(roots[0]), roots[1]);
    return lm_return(&f, VUNIT);
}

V instar_bytes_builder_len(int n, V *args) {
    if (n < 1) lm_fail("bytes::builder_len expects (builder)");
    need_kind(args[0], V_BUFFER);
    Obj *o = obj(args[0]);
    Buffer *b = o->buf;
    int64_t total = 0;
    for (int i = 0; i < o->n; i++) {
        if (b->items[i].kind == V_BYTES) total += size(b->items[i]);
    }
    return vi(total);
}

V instar_bytes_builder_finish(int n, V *args) {
    if (n < 1) lm_fail("bytes::finish expects (builder)");
    need_kind(args[0], V_BUFFER);
    V roots[] = {args[0]};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    Obj *o = obj(roots[0]);
    Buffer *b = o->buf;
    size_t total = 0;
    for (int i = 0; i < o->n; i++) {
        if (b->items[i].kind == V_BYTES) {
            size_t cl = (size_t)size(b->items[i]);
            if (cl > INSTAR_MAX_BYTES_ALLOC - total) lm_fail("bytes::finish exceeds limit");
            total += cl;
        }
    }
    if (total == 0) return lm_return(&f, v_bytes(NULL, 0));
    uint8_t *dst;
    V out = lm_bytes_sized(total, &dst);
    // Re-fetch after potential GC inside lm_bytes_sized.
    o = obj(roots[0]);
    b = o->buf;
    size_t off = 0;
    for (int i = 0; i < o->n; i++) {
        if (b->items[i].kind == V_BYTES) {
            size_t cl = (size_t)size(b->items[i]);
            if (cl > 0) {
                memcpy(dst + off, v_bytes_ptr(b->items[i]), cl);
                off += cl;
            }
        }
    }
    return lm_return(&f, out);
}

V instar_bytes_concat(int n, V *args) {
    if (n < 2) lm_fail("bytes::concat expects (a, b)");
    need_kind(args[0], V_BYTES);
    need_kind(args[1], V_BYTES);
    size_t la = (size_t)size(args[0]), lb = (size_t)size(args[1]);
    if (la == 0) return args[1];
    if (lb == 0) return args[0];
    if (lb > INSTAR_MAX_BYTES_ALLOC - la) lm_fail("bytes::concat exceeds limit");
    V roots[] = {args[0], args[1]};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    uint8_t *dst;
    V out = lm_bytes_sized(la + lb, &dst);
    memcpy(dst, v_bytes_ptr(roots[0]), la);
    memcpy(dst + la, v_bytes_ptr(roots[1]), lb);
    return lm_return(&f, out);
}

V instar_bytes_join(int n, V *args) {
    if (n < 1) lm_fail("bytes::join expects (parts)");
    need_kind(args[0], V_LIST);
    V roots[] = {args[0]};
    LmFrame f = {lm_top, roots, 1};
    lm_top = &f;
    int cnt = size(roots[0]);
    size_t total = 0;
    for (int i = 0; i < cnt; i++) {
        V item = at(roots[0], i);
        need_kind(item, V_BYTES);
        size_t cl = (size_t)size(item);
        if (cl > INSTAR_MAX_BYTES_ALLOC - total) lm_fail("bytes::join exceeds limit");
        total += cl;
    }
    if (total == 0) return lm_return(&f, v_bytes(NULL, 0));
    uint8_t *dst;
    V out = lm_bytes_sized(total, &dst);
    size_t off = 0;
    for (int i = 0; i < cnt; i++) {
        V item = at(roots[0], i);
        size_t cl = (size_t)size(item);
        if (cl > 0) {
            memcpy(dst + off, v_bytes_ptr(item), cl);
            off += cl;
        }
    }
    return lm_return(&f, out);
}

V instar_bytes_zeroes(int n, V *args) {
    if (n < 1) lm_fail("bytes::zeroes expects (n)");
    int64_t cnt = args[0].i;
    if (cnt < 0 || cnt > INSTAR_MAX_BYTES_ALLOC) lm_fail("bytes::zeroes invalid length");
    uint8_t *dst;
    return lm_bytes_sized((size_t)cnt, &dst);
}

V instar_bytes_index_of(int n, V *args) {
    if (n < 3) lm_fail("bytes::index_of_byte expects (data, byte, offset)");
    need_kind(args[0], V_BYTES);
    int len = size(args[0]);
    int64_t off = args[2].i;
    if (off < 0 || off >= len) return vi(-1);
    const uint8_t *p = v_bytes_ptr(args[0]);
    const uint8_t *found = (const uint8_t *)memchr(p + off, (int)(args[1].i & 0xFF), (size_t)(len - off));
    return vi(found ? (int64_t)(found - p) : -1);
}

V instar_bytes_read_u32_be(int n, V *args) {
    if (n < 2) lm_fail("bytes::read_u32_be expects (data, offset)");
    need_kind(args[0], V_BYTES);
    int len = size(args[0]);
    int64_t off = args[1].i;
    if (off < 0 || off > len - 4) return optional(false, VUNIT);
    const uint8_t *p = v_bytes_ptr(args[0]) + off;
    uint32_t v = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    return optional(true, vi((int64_t)v));
}

V instar_bytes_read_u64_be(int n, V *args) {
    if (n < 2) lm_fail("bytes::read_u64_be expects (data, offset)");
    need_kind(args[0], V_BYTES);
    int len = size(args[0]);
    int64_t off = args[1].i;
    if (off < 0 || off > len - 8) return optional(false, VUNIT);
    const uint8_t *p = v_bytes_ptr(args[0]) + off;
    uint64_t v = ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32)
               | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) | ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
    return optional(true, vi((int64_t)v));
}

V instar_bytes_u32_be(int n, V *args) {
    if (n < 1) lm_fail("bytes::u32_be expects (v)");
    uint32_t v = (uint32_t)((uint64_t)args[0].i & 0xFFFFFFFFU);
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    return v_bytes(b, 4);
}

V instar_bytes_u64_be(int n, V *args) {
    if (n < 1) lm_fail("bytes::u64_be expects (v)");
    uint64_t v = (uint64_t)args[0].i;
    uint8_t b[8] = {
        (uint8_t)(v >> 56), (uint8_t)(v >> 48), (uint8_t)(v >> 40), (uint8_t)(v >> 32),
        (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v
    };
    return v_bytes(b, 8);
}
#endif
