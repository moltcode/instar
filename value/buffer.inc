// Mutable builders shared by the bootstrap compiler and JSON parser.
static V buffer(void) {
    LmHeap *h = cur_heap();
    Obj *o = alloc_obj_charged(V_BUFFER, 0, 0, sizeof(Obj) + sizeof(Buffer));
    o->buf = zalloc(sizeof(Buffer));
    if (o->region_id == 0)
        heap_note_external(h, o);
    else if (h->region_depth > 0)
        region_track_external(&h->regions[h->region_depth - 1], o);
    return (V){ V_BUFFER, .ptr = o };
}
static void grow(Obj *o, size_t n) {
    LmHeap *h = cur_heap();
#ifdef INSTAR_TOOL
    if (n > compiler_heap_limit || h->live_bytes > compiler_heap_limit - n)
        lm_fail("compiler buffer limit exceeded");
#endif
    if (o->region_id != 0) {
        for (int r = h->region_depth - 1; r >= 0; r--) {
            LmRegion *reg = &h->regions[r];
            if (reg->id == o->region_id) {
                if (region_is_block(reg) && reg->used_bytes + (int64_t)n > reg->cap_bytes) {
                    region_oom(h, "allocator buffer limit exceeded");
                }
                reg->used_bytes += (int64_t)n;
                reg->alloc_since_recycle += (int64_t)n;
                if (region_is_block(reg)) { // counted as a whole when it was taken
                    o->bytes += (uint32_t)n;
                    return;
                }
                break;
            }
        }
        h->region_bytes += n;
    } else if (o->flags & OBJ_OLD) {
        heap_add_old_bytes(h, n);
    } else {
        h->young_bytes += n;
    }
    o->bytes += (uint32_t)n;
    h->live_bytes += n;
    sync_actor_bytes(h, (int64_t)n);
}
typedef struct {
    V value;
    const char *bytes;
    int length;
    uint32_t hash;
} BufferKey;

static BufferKey buffer_key(V value) {
    const char *bytes = str(value);
    int length = size(value);
    return (BufferKey){value, bytes, length, (uint32_t)hash_bytes(bytes, (size_t)length)};
}

static bool key_matches(const Entry *e, BufferKey k) {
    if (e->hash != k.hash || e->key.kind != k.value.kind)
        return false;
    if (e->key.ptr == k.value.ptr)
        return true;
    if (size(e->key) != k.length)
        return false;
#ifdef INSTAR_TOOL
    return memcmp(str(e->key), k.bytes, (size_t)k.length) == 0;
#else
    Walk w = {WALK_STEP, false};
    bool same = compare_bytes(str(e->key), k.bytes, k.length, &w) == 0;
    walk_done(&w);
    return same;
#endif
}

static Entry *bucket(Buffer *b, BufferKey k) {
    unsigned mask = (unsigned)(b->buckets - 1), i = k.hash & mask;
    while (b->bins[i].key.kind && !key_matches(&b->bins[i], k))
        i = (i + 1) & mask;
    return &b->bins[i];
}
static void store(Obj *o, V k, V v) {
    Buffer *b = o->buf;
    if (2 * b->used >= b->buckets) {
        int n = b->buckets;
        if (n >= 1 << 22)
            lm_fail("buffer key limit exceeded");
        Entry *old = b->bins;
        b->buckets = n ? 2 * n : 16;
        size_t words = buffer_card_words(b->buckets);
        size_t old_words = buffer_card_words(n);
        grow(o, (size_t)(b->buckets - n) * sizeof(Entry)
                + (words - old_words) * sizeof(*b->dirty_bin_words));
        free(b->dirty_bin_words);
        b->dirty_bin_words = NULL;
        b->dirty_bin_words = zalloc(words * sizeof(*b->dirty_bin_words));
        b->dirty_bin_head = 0;
        b->bins = zalloc((size_t)b->buckets * sizeof(Entry));
        unsigned mask = (unsigned)(b->buckets - 1);
        for (int i = 0; i < n; i++) {
            if (old[i].key.kind) {
                // Rehash can move a bin behind the major mark cursor. A young
                // key or value also invalidates the old minor card positions.
                lm_write_barrier_idx(o, -1, VUNIT, old[i].key);
                lm_write_barrier_idx(o, -1, VUNIT, old[i].val);
                unsigned j = old[i].hash & mask;
                while (b->bins[j].key.kind)
                    j = (j + 1) & mask;
                b->bins[j] = old[i];
            }
        }
        free(old);
    }
    BufferKey key = buffer_key(k);
    Entry *e = bucket(b, key);
    V prev_k = e->key, prev_v = e->val;
    if (!e->key.kind)
        b->used++;
    *e = (Entry){k, v, key.hash};
    int idx = buffer_bin_index((int)(e - b->bins));
    lm_write_barrier_idx(o, idx, prev_k, k);
    lm_write_barrier_idx(o, idx, prev_v, v);
}
static void push(Obj *o, V v) {
    Buffer *b = o->buf;
    if (o->n >= b->cap) {
        int cap = b->cap ? 2 * b->cap : 16;
#ifdef INSTAR_TOOL
        if (cap > 1 << 24)
#else
        if (cap > 1 << 22)
#endif
            lm_fail("buffer item limit exceeded");
        size_t delta = (size_t)(cap - b->cap) * sizeof(V);
        grow(o, delta);
        V *p = realloc(b->items, (size_t)cap * sizeof(V));
        if (!p)
            lm_oom();
        memset(p + b->cap, 0, delta);
        b->cap = cap;
        b->items = p;
    }
    int i = o->n++;
    b->items[i] = v;
    lm_write_barrier_idx(o, i, VUNIT, v);
}
