// Bounded codec for small client messages. All parser-owned collections are
// visible to the collector at scheduling points. Reject duplicate object keys.
enum { JSON_BYTES = 4 << 20, JSON_NODES = 65536, JSON_DEPTH = 128 };
typedef struct {
    const char *s;
    int i, n, nodes;
    const char *err;
} JsonReader;

static void json_spaces(JsonReader *r) {
    while (r->i < r->n) {
        char c = r->s[r->i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        r->i++;
    }
}
static bool json_eat(JsonReader *r, char c) {
    if (r->i >= r->n || r->s[r->i] != c)
        return false;
    r->i++;
    return true;
}
static V json_text(JsonReader *r) {
    int start = r->i;
    bool escaped = false;
    if (!json_eat(r, '"'))
        return VUNIT;
    while (r->i < r->n) {
        unsigned char c = r->s[r->i++];
        if (c == '"') {
            if (!escaped)
                return literal(r->s + start + 1, r->i - start - 2);
            return try_unquote(literal(r->s + start, r->i - start));
        }
        if (c < 32)
            return VUNIT;
        if (c == '\\') {
            if (r->i == r->n || !r->s[r->i])
                return VUNIT;
            escaped = true;
            r->i++;
        }
    }
    return VUNIT;
}
static bool json_digits(JsonReader *r) {
    int before = r->i;
    while (r->i < r->n && r->s[r->i] >= '0' && r->s[r->i] <= '9')
        r->i++;
    return before < r->i;
}
static V json_number(JsonReader *r) {
    int start = r->i;
    bool decimal = false;
    json_eat(r, '-');
    if (!json_eat(r, '0') && !json_digits(r))
        return VUNIT;
    if (json_eat(r, '.')) {
        decimal = true;
        if (!json_digits(r))
            return VUNIT;
    }
    if (json_eat(r, 'e') || json_eat(r, 'E')) {
        decimal = true;
        if (!json_eat(r, '+'))
            json_eat(r, '-');
        if (!json_digits(r))
            return VUNIT;
    }
    int n = r->i - start;
    if (n > 127)
        return VUNIT;
    char tmp[128];
    memcpy(tmp, r->s + start, n);
    tmp[n] = 0;
    char *end;
    errno = 0;
    V payload = decimal ? vf(strtod(tmp, &end)) : vi(strtoll(tmp, &end, 10));
    // strtod also reports ERANGE when a tiny number rounds to zero or a subnormal, which is valid.
    if (*end || (decimal ? !isfinite(payload.f) : errno != 0))
        return VUNIT;
    return tag(decimal ? "Decimal" : "Integer", 1, &payload);
}
static V read_json(JsonReader *r, int depth);
// The kind for `n` slots that lm_map_from will turn into a map. A small one is used as it is.
static int map_draft_kind(int n) { return n <= 2 * MAP_FLAT ? V_MAP : V_LIST; }

static V json_container(JsonReader *r, int depth, bool object) {
    char close = object ? '}' : ']';
    V items = buffer();
    LmFrame f = {lm_top, &items, 1};
    lm_top = &f;
    json_spaces(r);
    if (!json_eat(r, close)) {
        for (;;) {
            if (object) {
                json_spaces(r);
                V k = json_text(r);
                if (!k.kind)
                    return lm_return(&f, VUNIT);
                Buffer *b = obj(items)->buf;
                if (b->used && bucket(b, buffer_key(k))->key.kind)
                    return lm_return(&f, VUNIT);
                store(obj(items), k, vb(true));
                push(obj(items), k);
                json_spaces(r);
                if (!json_eat(r, ':'))
                    return lm_return(&f, VUNIT);
            }
            V child = read_json(r, depth + 1);
            if (!child.kind)
                return lm_return(&f, VUNIT);
            push(obj(items), child);
            json_spaces(r);
            if (json_eat(r, close))
                break;
            if (!json_eat(r, ','))
                return lm_return(&f, VUNIT);
        }
    }
    V contents = group(object ? map_draft_kind(size(items)) : V_LIST, NULL, size(items),
                       obj(items)->buf->items, 0);
    if (object)
        contents = lm_map_from(contents);
    return lm_return(&f, tag(object ? "Object" : "Array", 1, &contents));
}
static V read_json(JsonReader *r, int depth) {
    json_spaces(r);
    if (depth > JSON_DEPTH) {
        r->err = "JSON nesting depth exceeded";
        return VUNIT;
    }
    if (++r->nodes > JSON_NODES) {
        r->err = "JSON value limit exceeded";
        return VUNIT;
    }
    if (r->i == r->n)
        return VUNIT;
    if (!(r->nodes % 128))
        lm_poll();
    if (json_eat(r, '{'))
        return json_container(r, depth, true);
    if (json_eat(r, '['))
        return json_container(r, depth, false);
    if (r->s[r->i] == '"') {
        V s = json_text(r);
        return s.kind ? tag("Text", 1, &s) : VUNIT;
    }
    const char *p = r->s + r->i;
    if (!strncmp(p, "null", 4)) {
        r->i += 4;
        return tag("Null", 0, NULL);
    }
    if (!strncmp(p, "true", 4) || !strncmp(p, "false", 5)) {
        V b = vb(*p == 't');
        r->i += b.i ? 4 : 5;
        return tag("Boolean", 1, &b);
    }
    return json_number(r);
}
V lm_json_decode_bounded(V input, int max_bytes, const char *limit_error) {
    JsonReader r = {str(input), 0, size(input), 0, NULL};
    V value = VUNIT;
    LmFrame frame = {lm_top, &input, 1};
    lm_top = &frame;
    if (r.n > max_bytes) {
        r.err = limit_error;
    } else if (instar_valid_utf8(v_bytes_ptr(input), r.n)) {
        value = read_json(&r, 0);
        json_spaces(&r);
    }
    if (!value.kind || r.i != r.n) {
        char reason[96];
        if (r.err)
            snprintf(reason, sizeof reason, "%s", r.err);
        else
            snprintf(reason, sizeof reason, "invalid JSON at byte %d", r.i);
        V msg = vs(reason);
        return lm_return(&frame, tag("Err", 1, &msg));
    }
    return lm_return(&frame, tag("Ok", 1, &value));
}

V lm_json_decode(V input) {
    return lm_json_decode_bounded(input, JSON_BYTES, "JSON exceeds 4 MiB");
}

V lm_json_member(V object, const char *key) {
    if (!is_tag(object, "Object")) return VUNIT;
    V text = vs(key);
    const V *value = map_find(at(object, 0), text, map_hash(text));
    return value ? *value : VUNIT;
}

#ifndef INSTAR_TOOL
typedef struct {
    V data;
    int used, nodes;
    const char *err; // the first problem, after which nothing more is written
} JsonWriter;
static void json_fail(JsonWriter *w, const char *why) {
    if (!w->err)
        w->err = why;
}
static void json_write(JsonWriter *w, const char *p, int n) {
    if (n > JSON_BYTES - w->used)
        json_fail(w, "encoded JSON exceeds 4 MiB");
    if (w->err)
        return;
    if (size(w->data) < w->used + n) {
        int cap = size(w->data);
        while (cap < w->used + n)
            cap *= 2;
        V v = literal(NULL, cap);
        memcpy((void *)str(v), str(w->data), w->used);
        w->data = v;
    }
    memcpy((char *)str(w->data) + w->used, p, n);
    w->used += n;
}
static void json_quoted(JsonWriter *w, V v) {
    json_write(w, "\"", 1);
    const char *p = str(v);
    int start = 0;
    for (int i = 0; i < size(v); i++) {
        unsigned char c = p[i];
        if (c >= 32 && c != '"' && c != '\\')
            continue;
        json_write(w, p + start, i - start);
        if (c < 32) {
            const char *short_esc = NULL;
            switch (c) {
            case '\b': short_esc = "\\b"; break;
            case '\f': short_esc = "\\f"; break;
            case '\n': short_esc = "\\n"; break;
            case '\r': short_esc = "\\r"; break;
            case '\t': short_esc = "\\t"; break;
            default: break;
            }
            if (short_esc) {
                json_write(w, short_esc, 2);
            } else {
                char esc[7];
                snprintf(esc, sizeof esc, "\\u%04x", c);
                json_write(w, esc, 6);
            }
        } else {
            json_write(w, "\\", 1);
            json_write(w, p + i, 1);
        }
        start = i + 1;
    }
    json_write(w, p + start, size(v) - start);
    json_write(w, "\"", 1);
}
static void write_json(JsonWriter *w, V v, int depth) {
    if (depth > JSON_DEPTH || ++w->nodes > JSON_NODES)
        json_fail(w, "JSON depth or node limit exceeded");
    if (w->err)
        return;
    if (!(w->nodes % 128))
        lm_poll();
    if (is_tag(v, "Null")) {
        json_write(w, "null", 4);
        return;
    }
    V x = at(v, 0);
    if (is_tag(v, "Boolean")) {
        json_write(w, x.i ? "true" : "false", x.i ? 4 : 5);
        return;
    }
    if (is_tag(v, "Text")) {
        json_quoted(w, x);
        return;
    }
    if (is_tag(v, "Integer") || is_tag(v, "Decimal")) {
        char s[64];
        if (x.kind == V_FLOAT) {
            if (!isfinite(x.f))
                json_fail(w, "JSON requires a finite number");
            lm_format_float(s, x.f);
            if (!strpbrk(s, "eE."))
                strcat(s, ".0");
        } else
            snprintf(s, sizeof s, "%" PRId64, x.i);
        json_write(w, s, (int)strlen(s));
        return;
    }
    bool object = is_tag(v, "Object");
    if (!object && !is_tag(v, "Array")) {
        json_fail(w, "invalid JSON value");
        return;
    }
    if (object)
        x = lm_map_pairs(x);
    LmFrame frame = {lm_top, &x, 1};
    lm_top = &frame;
    json_write(w, object ? "{" : "[", 1);
    for (int i = 0; i < size(x) && !w->err; i++) {
        if (i)
            json_write(w, ",", 1);
        if (object) {
            json_quoted(w, at(x, i++));
            json_write(w, ":", 1);
        }
        write_json(w, at(x, i), depth + 1);
    }
    json_write(w, object ? "}" : "]", 1);
    lm_top = frame.prev;
}
// Why `v` has no JSON text, or NULL once *text holds it.
const char *lm_json_try_encode(V v, V *text) {
    JsonWriter w = {literal(NULL, 128), 0, 0, NULL};
    LmFrame input = {lm_top, &v, 1}, out = {&input, &w.data, 1};
    lm_top = &out;
    write_json(&w, v, 0);
    set_str_len(w.data, w.used);
    *text = lm_return(&input, w.data);
    return w.err;
}
V lm_json_encode(V v) {
    V text;
    const char *err = lm_json_try_encode(v, &text);
    if (err)
        lm_fail(err);
    return text;
}

#include "schema.inc"

// Project immutable DTO values in one pass. No successively copied maps.
static V project_json(V v, int depth, int *nodes, const LmSchema *schema, bool omit_none) {
    if (shape(schema, "Json")) return v;
    if (depth > JSON_DEPTH || ++*nodes > JSON_NODES)
        lm_fail("JSON depth or node limit exceeded");
    switch (v.kind) {
    case V_UNIT:
        return tag("Null", 0, NULL);
    case V_STRING:
        return tag("Text", 1, &v);
    case V_INT:
        return tag("Integer", 1, &v);
    case V_FLOAT:
        return tag("Decimal", 1, &v);
    case V_BOOL:
        return tag("Boolean", 1, &v);
    case V_TAG:
        if (shape(schema, "type")) {
            const LmSchema *variant = variant_schema(schema, name(v));
            if (!variant || variant->count != size(v)) lm_fail("invalid variant payload");
            V fields = sequence(size(v), NULL);
            LmFrame frame = {lm_top, &fields, 1};
            lm_top = &frame;
            for (int i = 0; i < size(v); i++) {
                V elem = project_json(at(v, i), depth + 1, nodes, variant->children[i], omit_none);
                lm_init_slot(obj(fields), i, elem);
            }
            V label = vs(name(v));
            V members[] = {vs("tag"), tag("Text", 1, &label), vs("fields"), tag("Array", 1, &fields)};
            V map = group(V_MAP, NULL, 4, members, 0);
            return lm_return(&frame, tag("Object", 1, &map));
        }
        if (is_tag(v, "None"))
            return tag("Null", 0, NULL);
        if (is_tag(v, "Some") && size(v) == 1)
            return project_json(at(v, 0), depth + 1, nodes, schema ? schema->children[0] : NULL, omit_none);
        break;
    case V_LIST:
    case V_TUPLE:
    case V_RECORD:
    case V_MAP: {
        bool array = v.kind == V_LIST || v.kind == V_TUPLE, map = v.kind == V_MAP;
        if (map)
            v = lm_map_pairs(v);
        int n = size(v);
        if (n > 2 * JSON_NODES)
            lm_fail("oversized JSON collection");
        int room = v.kind == V_RECORD ? n * 2 : n;
        V slots[] = {group(array ? V_LIST : map_draft_kind(room), NULL, room, NULL, 0), v};
        V *dst = &slots[0];
        LmFrame f = {lm_top, slots, 2};
        lm_top = &f;
        int j = 0;
        for (int i = 0; i < n; i++) {
            if (!(i % 128))
                lm_poll();
            const LmSchema *child = NULL;
            int offset = i;
            if (v.kind == V_RECORD) {
                offset = record_display_offset(v, i);
                const char *key = keys(v)[offset];
                if (schema) {
                    child = variant_schema(schema, key);
                    if (!child) lm_fail("unknown record member");
                    // Missing request options leave the receiver's defaults
                    // intact. A present Some(Null) is still an explicit null.
                    if (omit_none && shape(child, "Option") && is_tag(at(v, offset), "None"))
                        continue;
                }
                lm_init_slot(obj(*dst), j++, vs(key));
            } else if (schema) child = schema->children[v.kind == V_TUPLE ? i : 0];
            if (map) {
                V k = at(v, i++);
                offset = i;
                if (k.kind != V_STRING)
                    lm_fail("JSON object keys must be strings");
                lm_init_slot(obj(*dst), j++, k);
            }
            V pv = project_json(at(v, offset), depth + 1, nodes, child, omit_none);
            lm_init_slot(obj(*dst), j++, pv);
        }
        obj(*dst)->n = j;
        if (!array)
            *dst = lm_map_from(*dst);
        return lm_return(&f, tag(array ? "Array" : "Object", 1, dst));
    }
    }
    lm_fail("expected plain JSON-compatible data");
}

V lm_json_write_as(V input, const LmSchema *schema, bool omit_none) {
    int nodes = 0;
    LmFrame frame = {lm_top, &input, 1};
    lm_top = &frame;
    return lm_return(&frame, project_json(input, 0, &nodes, schema, omit_none));
}
#endif
