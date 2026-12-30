// Structural equality and hashing, value display, and primitive operators.
//
// A value nests as deeply as the program that built it, while an actor's C stack is
// 256 KiB. These walks therefore keep their own frames: the first few on the C stack,
// the rest in malloc. They count the bytes they read, and the actor's turn gets that much shorter.
// A small value can take hours to read when its parts are shared: Two(x, x) of Two(y, y) and so on
// doubles with each level. So a walk that `pauses` lets other actors run on the way. Only a caller
// whose values are rooted and that holds no lock may ask for that.
enum { WALK_INLINE = 16, WALK_STEP = 16, WALK_PAUSE = 1 << 20, WALK_DEBT = 1 << 20 };
typedef struct {
    size_t bytes;
    bool pauses;
} Walk;
static void walk_done(const Walk *w) {
#ifndef INSTAR_TOOL
    if (w->bytes >= 256) {
        int64_t left = lm_thread.reductions - (int64_t)(w->bytes / 256);
        lm_thread.reductions = left < -WALK_DEBT ? -WALK_DEBT : (int32_t)left;
    }
#else
    (void)w; // the compiler takes no turns
#endif
}
static inline void walk_turn(Walk *w, void *frames, const void *inline_frames) {
#ifndef INSTAR_TOOL
    if (w->bytes < WALK_PAUSE || !w->pauses)
        return;
    int32_t cost = w->bytes / 256 < WALK_DEBT ? (int32_t)(w->bytes / 256) : WALK_DEBT;
    w->bytes = 0;
    rt_charge_holding(cost, frames != inline_frames ? frames : NULL);
#else
    (void)w, (void)frames, (void)inline_frames;
#endif
}
// Like memcmp, but text that differs near the start counts for little.
static int compare_bytes(const char *a, const char *b, int n, Walk *w) {
    int c = 0;
    for (int from = 0, step; !c && from < n; from += step) {
        step = n - from < 4096 ? n - from : 4096;
        c = memcmp(a + from, b + from, (size_t)step);
        w->bytes += (size_t)step;
    }
    return c;
}
static void *walk_room(void *frames, const void *inline_frames, int len, int *cap, size_t size) {
    if (len < *cap)
        return frames;
    void *grown = malloc((size_t)*cap * 2 * size);
    if (!grown) {
        if (frames != inline_frames)
            free(frames);
        lm_oom();
    }
    memcpy(grown, frames, (size_t)len * size);
    if (frames != inline_frames)
        free(frames);
    *cap *= 2;
    return grown;
}

// value/map.inc gives a flat map an even size and a trie an odd one.
static bool map_is_trie(V map) { return size(map) % 2 != 0; }
static bool flat_map(V v) { return v.kind == V_MAP && !map_is_trie(v); }
typedef enum { EQ_NO, EQ_YES, EQ_DEEP, EQ_NEVER } Equality;
// Compare two values without looking at their children. EQ_DEEP leaves those to the caller.
static Equality equal_shallow(V a, V b, Walk *w) {
    w->bytes += WALK_STEP;
    if (a.kind != b.kind)
        return EQ_NO;
    switch (a.kind) {
    case V_UNIT:
        return EQ_YES;
    case V_FLOAT:
        return a.f == b.f ? EQ_YES : EQ_NO;
    case V_STRING:
    case V_BYTES: {
        if (a.ptr == b.ptr)
            return EQ_YES;
        int n = size(a);
        return n == size(b) && !compare_bytes(str(a), str(b), n, w) ? EQ_YES : EQ_NO;
    }
    case V_FN:
    case V_REPLY:
    case V_RESOURCE:
    case V_BUFFER:
    case V_REF:
    case V_DYN:
        return EQ_NEVER;
    case V_TAG:
    case V_LIST:
    case V_TUPLE:
    case V_RECORD:
    case V_MAP:
        if (size(a) != size(b) || strcmp(name(a), name(b)))
            return EQ_NO;
        return size(a) ? EQ_DEEP : EQ_YES;
    default:
        return a.i == b.i ? EQ_YES : EQ_NO;
    }
}
// Child `i` of `a` is being compared with child `j` of `b`. Flat map entries alternate key
// and value, and a key is tried against every key of `b` in turn.
typedef struct {
    V a, b;
    int i, j;
} EqualFrame;
// Record the result for the current children and move to the next pair. EQ_DEEP means the
// frame has more to compare, anything else is the answer for the whole frame.
static Equality equal_step(EqualFrame *f, Equality child) {
    bool map = flat_map(f->a), key = map && f->i % 2 == 0;
    if (child == EQ_NO) {
        if (!key)
            return EQ_NO;
        f->j += 2;
        return f->j < size(f->b) ? EQ_DEEP : EQ_NO;
    }
    f->i++;
    if (f->i == size(f->a))
        return EQ_YES;
    f->j = !map ? f->i : key ? f->j + 1 : 0;
    return EQ_DEEP;
}
static bool equal_walk(V a, V b, Walk *w) {
    Equality result = equal_shallow(a, b, w);
    if (result == EQ_NEVER)
        lm_fail("value has no equality");
    if (result != EQ_DEEP)
        return result == EQ_YES;
    EqualFrame first[WALK_INLINE], *frames = first;
    int n = 1, cap = WALK_INLINE;
    first[0] = (EqualFrame){a, b, 0, 0};
    while (n > 0) {
        walk_turn(w, frames, first);
        EqualFrame *f = &frames[n - 1];
        int j = f->j;
        if (f->a.kind == V_RECORD && keys(f->a) != keys(f->b))
            j = locate(f->b, keys(f->a)[f->i]);
        V x = at(f->a, f->i), y = j < 0 ? VUNIT : at(f->b, j);
        result = j < 0 ? EQ_NO : equal_shallow(x, y, w);
        if (result == EQ_NEVER) {
            if (frames != first)
                free(frames);
            lm_fail("value has no equality");
        }
        if (result == EQ_DEEP) {
            frames = walk_room(frames, first, n, &cap, sizeof *frames);
            frames[n++] = (EqualFrame){x, y, 0, 0};
            continue;
        }
        // A finished frame is itself a child result for the frame below it.
        while (n > 0 && (result = equal_step(&frames[n - 1], result)) != EQ_DEEP)
            n--;
    }
    if (frames != first)
        free(frames);
    return result == EQ_YES;
}
bool equal(V a, V b) {
    Walk w = {0, false};
    bool same = equal_walk(a, b, &w);
    walk_done(&w);
    return same;
}
static uint64_t hash_bytes(const void *s, size_t n) {
    const uint8_t *p = s;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}
static bool nested(V v) {
    return v.kind == V_LIST || v.kind == V_TUPLE || v.kind == V_TAG ||
           v.kind == V_RECORD || v.kind == V_MAP;
}
// `key` holds a flat map key's hash until its value has been hashed too.
typedef struct {
    V v;
    uint64_t h, key;
    int i;
} HashFrame;
static void hash_child(HashFrame *f, uint64_t x) {
    if (flat_map(f->v)) {
        if (f->i % 2 == 0)
            f->key = x;
        else
            f->h += f->key * 31 + x;
    } else if (f->v.kind == V_RECORD) {
        const char *label = keys(f->v)[f->i];
        f->h += hash_bytes(label, strlen(label)) * 31 + x;
    } else
        f->h = f->h * 31 + x;
    f->i++;
}
static uint64_t hash_walk(V v, bool *ok, Walk *w) {
    HashFrame first[WALK_INLINE], *frames = first;
    int n = 0, cap = WALK_INLINE;
    uint64_t x = 0;
    *ok = true;
    for (;;) {
        walk_turn(w, frames, first);
        w->bytes += WALK_STEP;
        if (nested(v)) {
            frames = walk_room(frames, first, n, &cap, sizeof *frames);
            const char *label = v.kind == V_TUPLE ? "Tuple" : name(v);
            frames[n++] = (HashFrame){v, hash_bytes(label, strlen(label)), 0, 0};
        } else {
            *ok = v.kind != V_FLOAT && v.kind != V_FN && v.kind != V_REPLY &&
                  v.kind != V_RESOURCE && v.kind != V_BUFFER;
            if (!*ok)
                break;
            if (v.kind == V_STRING || v.kind == V_BYTES) {
                x = hash_bytes(str(v), size(v));
                w->bytes += (size_t)size(v);
            } else {
                x = v.kind == V_UNIT ? 0 : hash_bytes(&v.i, sizeof v.i);
            }
            if (n > 0)
                hash_child(&frames[n - 1], x);
        }
        while (n > 0 && frames[n - 1].i == size(frames[n - 1].v)) {
            x = frames[--n].h;
            if (n > 0)
                hash_child(&frames[n - 1], x);
        }
        if (n == 0)
            break;
        v = at(frames[n - 1].v, frames[n - 1].i);
    }
    if (frames != first)
        free(frames);
    return *ok ? x : 0;
}
uint64_t v_hash(V v, bool *ok) {
    Walk w = {0, false};
    uint64_t hash = hash_walk(v, ok, &w);
    walk_done(&w);
    return hash;
}
// Order two values without looking at their children. Those decide when the answer is 0 and
// `a` is nested. `ok` is false for a kind that has no order.
static int cmp_shallow(V a, V b, bool *ok, Walk *w) {
    w->bytes += WALK_STEP;
    *ok = a.kind == b.kind;
    if (!*ok)
        return 0;
    switch (a.kind) {
    case V_FLOAT:
        // NaN comes after every number, so that a sort has one right answer.
        if (isnan(a.f) || isnan(b.f))
            return !!isnan(a.f) - !!isnan(b.f);
        return (a.f > b.f) - (a.f < b.f);
    case V_UNIT:
    case V_INT:
    case V_DURATION:
    case V_BOOL:
    case V_PID:
        return (a.i > b.i) - (a.i < b.i);
    case V_STRING:
    case V_BYTES: {
        int x = size(a), y = size(b), c = compare_bytes(str(a), str(b), x < y ? x : y, w);
        return c ? c : (x > y) - (x < y);
    }
    case V_LIST:
    case V_TUPLE:
        return 0;
    case V_TAG:
    case V_RECORD:
        return strcmp(name(a), name(b));
    default:
        *ok = false;
        return 0;
    }
}
typedef struct {
    V a, b;
    int i;
} CmpFrame;
// Lists and tuples compare item by item, records in declared field order, and
// variants by name before payload. Maps, functions and handles have no order.
static int cmp_walk(V a, V b, bool *ok, Walk *w) {
    int c = cmp_shallow(a, b, ok, w);
    if (!*ok || c || !nested(a))
        return c;
    CmpFrame first[WALK_INLINE], *frames = first;
    int n = 1, cap = WALK_INLINE;
    first[0] = (CmpFrame){a, b, 0};
    while (!c && n > 0) {
        walk_turn(w, frames, first);
        CmpFrame *f = &frames[n - 1];
        int x = size(f->a), y = size(f->b), i = f->i++, j = i;
        if (i >= x || i >= y) {
            c = (x > y) - (x < y);
            n--;
            continue;
        }
        if (f->a.kind == V_RECORD && keys(f->a) != keys(f->b)) {
            // Only a record that the runtime built has its own list of keys.
            if (obj(f->a)->flags & OBJ_STATIC_RECORD)
                j = locate(f->b, keys(f->a)[i]);
            else
                i = locate(f->a, keys(f->b)[j]);
        }
        *ok = i >= 0 && j >= 0;
        if (!*ok)
            break;
        V l = at(f->a, i), r = at(f->b, j);
        c = cmp_shallow(l, r, ok, w);
        if (!*ok)
            break;
        if (!c && nested(l)) {
            frames = walk_room(frames, first, n, &cap, sizeof *frames);
            frames[n++] = (CmpFrame){l, r, 0};
        }
    }
    if (frames != first)
        free(frames);
    return *ok ? c : 0;
}
int v_cmp(V a, V b, bool *ok) {
    Walk w = {0, false};
    int c = cmp_walk(a, b, ok, &w);
    walk_done(&w);
    return c;
}
#ifndef INSTAR_TOOL
static void show_flat(FILE *f, V v) {
    switch (v.kind) {
    case V_UNIT:
        fputs("()", f);
        break;
    case V_BOOL:
        fputs(v.i ? "true" : "false", f);
        break;
    case V_STRING:
    case V_BYTES:
        fwrite(str(v), 1, size(v), f);
        break;
    case V_INT:
        fprintf(f, "%" PRId64, v.i);
        break;
    case V_DURATION:
        fprintf(f, "%" PRId64 "ms", v.i);
        break;
    case V_FLOAT: {
        char buf[64];
        lm_format_float(buf, v.f);
        fputs(buf, f);
        break;
    }
    case V_PID:
        fprintf(f, "Pid(%" PRId64 ")", v.i);
        break;
    default:
        fputs("<opaque>", f);
    }
}
typedef struct {
    V v;
    int i;
    char close;
} ShowFrame;
void show(FILE *f, V v) {
    ShowFrame first[WALK_INLINE], *frames = first;
    int n = 0, cap = WALK_INLINE;
    for (;;) {
        if (nested(v)) {
            fputs(name(v), f);
            if (v.kind != V_TAG || size(v)) {
                bool parens = v.kind == V_TAG || v.kind == V_TUPLE;
                fputc(v.kind == V_LIST ? '[' : parens ? '(' : '{', f);
                char close = v.kind == V_LIST ? ']' : parens ? ')' : '}';
                if (v.kind == V_MAP)
                    v = lm_map_pairs(v);
                frames = walk_room(frames, first, n, &cap, sizeof *frames);
                frames[n++] = (ShowFrame){v, 0, close};
            }
        } else
            show_flat(f, v);
        while (n > 0 && frames[n - 1].i == size(frames[n - 1].v))
            fputc(frames[--n].close, f);
        if (n == 0)
            break;
        ShowFrame *top = &frames[n - 1];
        int i = top->i++;
        if (i)
            fputs(", ", f);
        if (top->v.kind == V_RECORD) {
            i = record_display_offset(top->v, i);
            fprintf(f, "%s: ", keys(top->v)[i]);
        }
        v = at(top->v, i);
    }
    if (frames != first)
        free(frames);
}
#endif

// `==` in compiled code, which keeps both operands in its slots. A receive guard uses `op`
// instead: a pause there could let the mailbox drop the very message it looks at.
bool lm_same(V a, V b) {
    Walk w = {0, true};
    bool same = equal_walk(a, b, &w);
    walk_done(&w);
    return same;
}
// The same for part of a list or text. A receive guard is the only caller, so these never pause.
bool lm_rest_same(LmRest a, LmRest b) {
    int n = lm_rest_len(a);
    if (a.of.kind != b.of.kind || n != lm_rest_len(b))
        return false;
    Walk w = {0, false};
    bool same = true;
    if (a.of.kind == V_LIST)
        for (int i = 0; same && i < n; i++)
            same = equal_walk(at(a.of, a.from + i), at(b.of, b.from + i), &w);
    else
        same = !compare_bytes(str(a.of) + a.from, str(b.of) + b.from, n, &w);
    walk_done(&w);
    return same;
}
int lm_rest_order(LmRest a, LmRest b) {
    int n = lm_rest_len(a), m = lm_rest_len(b);
    Walk w = {0, false};
    int c = compare_bytes(str(a.of) + a.from, str(b.of) + b.from, n < m ? n : m, &w);
    walk_done(&w);
    return c ? c : (n > m) - (n < m);
}
V op(const char *s, V a, V b) {
    if (!strcmp(s, "=="))
        return vb(equal(a, b));
    if (!strcmp(s, "!="))
        return vb(!equal(a, b));
    if (*s == '!')
        return vb(!a.i);
    if (!strcmp(s, "<<"))
        return vi(lm_int_shl(a.i, b.i));
    if (!strcmp(s, ">>"))
        return vi(lm_int_shr(a.i, b.i));
    if (!strcmp(s, "**")) {
        if (a.kind != V_INT || b.kind != V_INT)
            lm_fail("integer power requires Int operands");
        return vi(lm_int_pow(a.i, b.i));
    }
    if (*s == '<' || *s == '>') {
        if (a.kind == V_FLOAT && (isnan(a.f) || isnan(b.f)))
            return vb(false);
        bool ok;
        int k = v_cmp(a, b, &ok);
        if (!ok)
            lm_fail("unordered values");
        return vb((*s == '<' ? k < 0 : k > 0) || (s[1] == '=' && !k));
    }
    if (a.kind == V_STRING && *s == '+') {
        size_t n = size(a), m = size(b);
        V v = literal(NULL, n + m);
        char *dst = raw_str(v);
        memcpy(dst, str(a), n);
        memcpy(dst + n, str(b), m);
        dst[n + m] = '\0';
        return v;
    }
    if (a.kind == V_LIST && *s == '+') {
        int n = size(a), m = size(b);
        V v = sequence(n + m, NULL);
        for (int i = 0; i < n; i++)
            lm_init_slot(obj(v), i, obj(a)->data[i]);
        for (int i = 0; i < m; i++)
            lm_init_slot(obj(v), n + i, obj(b)->data[i]);
        return v;
    }
    if (a.kind == V_FLOAT) {
        switch (*s) {
        case '+':
            return vf(a.f + b.f);
        case '-':
            return vf(b.kind ? a.f - b.f : -a.f);
        case '*':
            return vf(a.f * b.f);
        case '/':
            return vf(a.f / b.f);
        }
    }
    int64_t x = a.i, y = b.i;
    switch (*s) {
    case '+':
        return vi(lm_int_add(x, y));
    case '-':
        return vi(b.kind ? lm_int_sub(x, y) : lm_int_sub(0, x));
    case '*':
        return vi(lm_int_mul(x, y));
    case '/':
    case '%':
        return vi(lm_int_divmod(x, y, *s == '%'));
    case '&':
        return vi(lm_int_band(x, y));
    case '|':
        return vi(lm_int_bor(x, y));
    case '^':
        return vi(lm_int_bxor(x, y));
    case '~':
        return vi(lm_int_bnot(x));
    default:
        lm_fail("unknown operator");
    }
}
