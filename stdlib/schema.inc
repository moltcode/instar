// Descriptors point at static tables in the generated program. Traverse the
// input once, root partially constructed containers, and stop at the first
// shape error. Unknown object members are ignored for wire version skew.
typedef struct {
    int nodes;
    char error[256];
} DecodeState;

static bool shape(const LmSchema *s, const char *kind) {
    return s && !strcmp(s->kind, kind);
}
static V member(V node, const char *key) {
    if (!is_tag(node, "Object")) return VUNIT;
    V map = at(node, 0);
    size_t len = strlen(key);
    if (map_is_trie(map)) {
        V k = literal(key, len);
        const V *found = map_find(map, k, map_hash(k));
        return found ? *found : VUNIT;
    }
    for (int i = 0; i < size(map); i += 2) {
        V k = at(map, i);
        if ((size_t)size(k) == len && !memcmp(str(k), key, len)) return at(map, i + 1);
    }
    return VUNIT;
}
static const LmSchema *variant_schema(const LmSchema *s, const char *label) {
    for (int i = 0; i < s->count; i++)
        if (!strcmp(label, s->keys[i])) return s->children[i];
    return NULL;
}
static V read_as(V j, const LmSchema *s, DecodeState *state, int depth, const char *field_name);

static V read_container(V j, const LmSchema *s, DecodeState *state, int depth) {
    bool row = shape(s, "struct"), map = shape(s, "Map"), sum = shape(s, "case");
    bool tuple = shape(s, "Tuple");
    V source = map ? lm_map_pairs(at(j, 0)) : at(j, 0);
    int n = row ? s->count : size(source);
    if ((map ? n / 2 : n) > JSON_NODES - state->nodes || size(source) > 2 * JSON_NODES) {
        strcpy(state->error, "JSON projection limit exceeded");
        return VUNIT;
    }
    int kind = row ? V_RECORD : sum ? V_TAG : tuple ? V_TUPLE : map ? map_draft_kind(n) : V_LIST;
    V dst = row && s->layout ? lm_record_new(s->layout, NULL)
        : group(kind,
                row || sum ? s->name : NULL, n, NULL, row ? n * sizeof(char *) : 0);
    V slots[] = {dst, source};
    LmFrame f = {lm_top, slots, 2};
    lm_top = &f;
    for (int i = 0; i < n && !*state->error; i++) {
        const LmSchema *child = s->children[row || sum || tuple ? i : 0];
        if (map) {
            lm_init_slot(obj(dst), i, at(source, i));
            i++;
        }
        if (row && !s->layout)
            inline_keys(obj(dst))[i] = s->keys[i];
        V item = row ? member(j, s->keys[i]) : at(source, i);
        V val = read_as(item, child, state, depth + 1, row ? s->keys[i] : s->name);
        lm_init_slot(obj(dst), i, val);
    }
    return lm_return(&f, map && !*state->error ? lm_map_from(dst) : dst);
}
static V read_as(V j, const LmSchema *s, DecodeState *state, int depth, const char *field_name) {
    if (depth > JSON_DEPTH || ++state->nodes > JSON_NODES) {
        strcpy(state->error, "JSON projection limit exceeded");
        return VUNIT;
    }
    if (!(state->nodes % 128)) lm_poll();
    if (shape(s, "Option")) {
        if (j.kind == V_UNIT || is_tag(j, "Null")) return lm_static_tag(&none_tag);
        V value = read_as(j, s->children[0], state, depth + 1, field_name);
        return tag("Some", 1, &value);
    }
    if (j.kind != V_UNIT && shape(s, "Json")) return j;
    if (shape(s, "Unit") && is_tag(j, "Null")) return VUNIT;
    if ((shape(s, "Int") && is_tag(j, "Integer")) ||
        (shape(s, "String") && is_tag(j, "Text")) ||
        (shape(s, "Bool") && is_tag(j, "Boolean")) ||
        (shape(s, "Float") && is_tag(j, "Decimal"))) return at(j, 0);
    if (shape(s, "Float") && is_tag(j, "Integer")) return vf((double)at(j, 0).i);
    if (((shape(s, "struct") || shape(s, "Map")) && is_tag(j, "Object")) ||
        (is_tag(j, "Array") && (shape(s, "List") ||
         (shape(s, "Tuple") && size(at(j, 0)) == s->count))))
        return read_container(j, s, state, depth);
    if (shape(s, "type")) {
        V label = member(j, "tag"), fields = member(j, "fields");
        if (is_tag(label, "Text") && is_tag(fields, "Array")) {
            V text = at(label, 0);
            if ((size_t)size(text) == strlen(str(text))) {
                const LmSchema *variant = variant_schema(s, str(text));
                if (variant && size(at(fields, 0)) == variant->count)
                    return read_container(fields, variant, state, depth);
            }
        }
    }
    snprintf(state->error, sizeof state->error, "expected %s at %s", s->name, field_name);
    return VUNIT;
}
V lm_json_read_as(V input, const LmSchema *schema, bool parse) {
    V j = input;
    if (parse) {
        V result = lm_json_decode(input);
        if (is_tag(result, "Err")) return result;
        j = at(result, 0);
    }
    LmFrame frame = {lm_top, &j, 1};
    lm_top = &frame;
    DecodeState state = {0};
    V value = read_as(j, schema, &state, 0, schema->name);
    if (*state.error) value = vs(state.error);
    return lm_return(&frame, tag(*state.error ? "Err" : "Ok", 1, &value));
}
