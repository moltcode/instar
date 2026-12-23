// The library functions that the compiler calls by name: `fs::exists(p)` becomes B_fs_exists(p)
// and `m.get(k)` on a Map becomes B_Map_get(m, k). Nothing looks a name up while a program runs,
// and a name without a function here or in runtime/ fails to link.
static void need_kind(V v, int kind) {
    if ((int)v.kind != kind)
        lm_fail("builtin called on the wrong kind of value");
}

V B_text(V number) {
    char tmp[24];
    return literal(tmp, (size_t)snprintf(tmp, sizeof tmp, "%" PRId64, number.i));
}
V B_join(V parts, V sep) { return join(parts, sep); }
V B_panic(V reason) { lm_fail(str(reason)); }

#ifdef INSTAR_TOOL
// The compiler's own vocabulary: tokens, diagnostics and text it builds up in buffers.
extern void lm_found(const char *, const char *, int, int);
extern const char *lm_library_home(const char *);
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
V B_source_position(V line, V col, V start, V end) {
    source_line = line.i;
    source_col = col.i;
    source_start = start.i;
    source_end = end.i;
    return VUNIT;
}
V B_error_at(V code, V text, V line, V col, V start, V end) {
    lm_error(str(code), str(text), line.i, col.i, start.i, end.i);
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
    store(obj(v), key, x);
    return VUNIT;
}
V B_lookup(V v, V key) {
    Buffer *buf = builder(v);
    V found = buf->used ? bucket(buf, key)->val : VUNIT;
    return found.kind ? found : vs("");
}
V B_len(V v) { return vi(size(v)); }
V B_item(V v, V i) { return i.i < 0 || i.i >= size(v) ? vs("") : at(v, i.i); }
V B_set(V v, V i, V x) {
    Buffer *buf = builder(v);
    if (i.i < 0 || i.i >= size(v))
        lm_fail("index out of range");
    V prev = buf->items[i.i];
    buf->items[i.i] = x;
    lm_write_barrier(obj(v), prev, x);
    return VUNIT;
}
V B_truncate(V v, V len) {
    Buffer *buf = builder(v);
    if (len.i < 0 || len.i > size(v))
        lm_fail("invalid length");
    for (int i = (int)len.i; i < size(v); i++) {
        lm_write_barrier(obj(v), buf->items[i], VUNIT);
        buf->items[i] = VUNIT;
    }
    obj(v)->n = (int32_t)len.i;
    return VUNIT;
}
V B_num(V text) {
    if (!size(text))
        return vi(0);
    char *end;
    errno = 0;
    int64_t x = strtoll(str(text), &end, 10);
    if (errno || *end)
        lm_fail("L002 invalid or out-of-range integer");
    return vi(x);
}
V B_unquote(V text) { return unquote(text); }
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
    return i.i < 0 || i.i >= size(text) ? vs("") : literal(str(text) + i.i, 1);
}
V B_part(V text, V from, V to) {
    if (from.i < 0 || from.i > to.i || to.i > size(text))
        lm_fail("invalid substring");
    return literal(str(text) + from.i, to.i - from.i);
}
V B_index_of(V text, V needle) { return vi(find_text(text, needle)); }
#else
V B_print(V v) {
    show(stdout, v);
    putchar('\n');
    return VUNIT;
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
#endif
