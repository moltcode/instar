// Immutable maps. Up to MAP_FLAT entries are one array. A larger map is a hash trie, so a
// lookup reads a few nodes and a change copies the nodes on one path and shares the rest.
//
//   flat   V_MAP  [key, value, ...]                            an even size
//   trie   V_MAP  [count, next order, root]                    size 3
//   node   V_LIST [bitmaps, (key, value, order)..., child...]
//   clash  V_LIST [0, flat pairs, order...]                    keys with the same 64-bit hash
//
// `order` counts keys as they are first added, and a map is read in that order. It is stored
// as a unit value, which equality and hashing ignore. Two maps with the same keys have the
// same shape however they were built, and a map is flat exactly when it has at most MAP_FLAT
// entries. So equality, hashing, copying and GC treat a trie as ordinary nested data.
enum { MAP_FLAT = 8, MAP_BITS = 5, MAP_LEVELS = 13, MAP_HASH_BITS = 64 };

typedef struct {
    uint32_t entries, children;
} MapBits;
typedef struct {
    uint64_t hash;
    const V *pair;
    int64_t order;
} MapItem;
typedef struct {
    V node;
    int slot;
} MapStep;

int lm_map_len(V map) { return map_is_trie(map) ? (int)obj(map)->data[0].i : size(map) / 2; }

// v_hash mixes its low bits poorly, and those choose the first branches.
static uint64_t map_hash_walk(V key, Walk *w) {
    uint64_t h;
    if (key.kind == V_STRING || key.kind == V_BYTES) {
        int n = size(key);
        h = hash_bytes(str(key), (size_t)n);
        w->bytes += WALK_STEP + (size_t)n;
    } else {
        bool ok;
        h = hash_walk(key, &ok, w);
        if (!ok)
            lm_fail("invalid map key");
    }
    h = (h ^ (h >> 32)) * 0x9E3779B97F4A7C15ULL;
    return h ^ (h >> 29);
}
static uint64_t map_hash(V key) {
    Walk w = {0, false};
    uint64_t hash = map_hash_walk(key, &w);
    walk_done(&w);
    return hash;
}
static V map_order(int64_t i) { return (V){V_UNIT, .i = i}; }
static MapBits map_bits(V node) {
    uint64_t bits = (uint64_t)obj(node)->data[0].i;
    return (MapBits){(uint32_t)(bits >> 32), (uint32_t)bits};
}
static void map_set_bits(V node, MapBits b) {
    obj(node)->data[0] = vi((int64_t)((uint64_t)b.entries << 32 | b.children));
}
static uint32_t map_branch(uint64_t hash, int shift) { return 1U << (hash >> shift & 31U); }
static inline int map_popcount(uint32_t bits) {
#if defined(__x86_64__) && !defined(__POPCNT__)
    // The baseline x86-64 target uses a library call for the builtin.
    bits -= (bits >> 1) & 0x55555555U;
    bits = (bits & 0x33333333U) + ((bits >> 2) & 0x33333333U);
    bits = (bits + (bits >> 4)) & 0x0f0f0f0fU;
    return (int)((bits * 0x01010101U) >> 24);
#else
    return __builtin_popcount(bits);
#endif
}
static int map_entry_slot(MapBits b, uint32_t bit) {
    return 1 + 3 * map_popcount(b.entries & (bit - 1));
}
static int map_child_slot(MapBits b, uint32_t bit) {
    return 1 + 3 * map_popcount(b.entries) + map_popcount(b.children & (bit - 1));
}

#ifndef INSTAR_TOOL
// A copy of `v` with `drop` slots at `pos` replaced by `n` new ones.
static V map_splice(V v, int pos, int drop, int n, const V *add) {
    int rest = size(v) - pos - drop, len = pos + n + rest;
    size_t bytes = (size_t)len * sizeof(V);
    Obj *out = alloc_obj_charged((int)v.kind, len, bytes, sizeof(Obj) + bytes);
    out->label = NULL;
    V *to = out->data, *from = obj(v)->data;
    memcpy(to, from, (size_t)pos * sizeof(V));
    if (n > 0)
        memcpy(to + pos, add, (size_t)n * sizeof(V));
    memcpy(to + pos + n, from + pos + drop, (size_t)rest * sizeof(V));
    lm_check_escape_range(out, to, len);
    return (V){v.kind, .ptr = out};
}
#endif

static int map_flat_index(V pairs, V key) {
    for (int i = 0; i < size(pairs); i += 2)
        if (equal(obj(pairs)->data[i], key))
            return i;
    return -1;
}

#ifndef INSTAR_TOOL
static V map_flat_put(V pairs, int i, V key, V value) {
    V pair[] = {key, value};
    return i < 0 ? map_splice(pairs, size(pairs), 0, 2, pair) : map_splice(pairs, i + 1, 1, 1, &value);
}
#endif

// The value stored under `key`, or NULL.
static const V *map_find(V map, V key, uint64_t hash) {
    if (map_is_trie(map)) {
        V node = obj(map)->data[2];
        for (int shift = 0; shift < MAP_HASH_BITS; shift += MAP_BITS) {
            MapBits b = map_bits(node);
            uint32_t bit = map_branch(hash, shift);
            if (b.entries & bit) {
                const V *entry = &obj(node)->data[map_entry_slot(b, bit)];
                return equal(entry[0], key) ? entry + 1 : NULL;
            }
            if (!(b.children & bit))
                return NULL;
            node = obj(node)->data[map_child_slot(b, bit)];
        }
        map = obj(node)->data[1];
    }
    int i = map_flat_index(map, key);
    return i < 0 ? NULL : &obj(map)->data[i + 1];
}

// One node for `n` keys that agree on every hash bit below `shift`. `spare` is scratch space of
// the same length, and the two swap roles one level down.
static V map_build(MapItem *items, MapItem *spare, int n, int shift) {
    if (shift >= MAP_HASH_BITS) {
        V pairs = group(V_MAP, NULL, 2 * n, NULL, 0), node = sequence(2 + n, NULL);
        for (int i = 0; i < n; i++) {
            lm_init_slot(obj(pairs), 2 * i, items[i].pair[0]);
            lm_init_slot(obj(pairs), 2 * i + 1, items[i].pair[1]);
            lm_init_slot(obj(node), 2 + i, map_order(items[i].order));
        }
        lm_init_slot(obj(node), 0, vi(0));
        lm_init_slot(obj(node), 1, pairs);
        return node;
    }
    int starts[33] = {0}, next[32];
    for (int i = 0; i < n; i++)
        starts[(items[i].hash >> shift & 31U) + 1]++;
    MapBits b = {0, 0};
    for (int i = 0; i < 32; i++) {
        if (starts[i + 1] == 1)
            b.entries |= 1U << i;
        else if (starts[i + 1] > 1)
            b.children |= 1U << i;
        starts[i + 1] += starts[i];
        next[i] = starts[i];
    }
    for (int i = 0; i < n; i++)
        spare[next[items[i].hash >> shift & 31U]++] = items[i];
    int entry = 1, child = 1 + 3 * __builtin_popcount(b.entries);
    V node = sequence(child + __builtin_popcount(b.children), NULL);
    map_set_bits(node, b);
    for (int i = 0; i < 32; i++) {
        int from = starts[i], count = starts[i + 1] - from;
        if (count == 1) {
            lm_init_slot(obj(node), entry++, spare[from].pair[0]);
            lm_init_slot(obj(node), entry++, spare[from].pair[1]);
            lm_init_slot(obj(node), entry++, map_order(spare[from].order));
        } else if (count > 1) {
            V below = map_build(spare + from, items + from, count, shift + MAP_BITS);
            lm_init_slot(obj(node), child++, below);
        }
    }
    return node;
}

// Zeroed scratch memory. It belongs to the heap, so a failure part way through cannot leak it.
static void *map_scratch(size_t count, size_t size_each) {
    return raw_str(v_bytes(NULL, count * size_each));
}

// A map of distinct keys, in order. `items` has room for twice as many, for map_build to use.
static V map_from_items(MapItem *items, int count) {
    if (count <= MAP_FLAT) {
        V map = group(V_MAP, NULL, 2 * count, NULL, 0);
        for (int i = 0; i < 2 * count; i++)
            lm_init_slot(obj(map), i, items[i / 2].pair[i % 2]);
        return map;
    }
    V top[] = {vi(count), map_order(count), map_build(items, items + count, count, 0)};
    return group(V_MAP, NULL, 3, top, 0);
}
// A map from [key, value, ...] in a list or a flat map. The keys must already be distinct.
V lm_map_from(V pairs) {
    int count = size(pairs) / 2;
    if (count <= MAP_FLAT)
        return pairs.kind == V_MAP ? pairs : group(V_MAP, NULL, 2 * count, obj(pairs)->data, 0);
    MapItem *items = map_scratch((size_t)count * 2, sizeof *items);
    for (int i = 0; i < count; i++) {
        const V *pair = &obj(pairs)->data[2 * i];
        items[i] = (MapItem){map_hash(pair[0]), pair, i};
    }
    return map_from_items(items, count);
}

static void map_collect(V node, int shift, const V **found) {
    const V *slots = obj(node)->data;
    if (shift >= MAP_HASH_BITS) {
        for (int i = 2; i < size(node); i++)
            found[slots[i].i] = &obj(slots[1])->data[2 * (i - 2)];
        return;
    }
    int children = 1 + 3 * __builtin_popcount(map_bits(node).entries);
    for (int i = 1; i < children; i += 3)
        found[slots[i + 2].i] = &slots[i];
    for (int i = children; i < size(node); i++)
        map_collect(slots[i], shift + MAP_BITS, found);
}
// Every key and value as [key, value, ...], in order. C code reads maps through this. Root the
// result across a poll: a trie does not hold it.
V lm_map_pairs(V map) {
    if (!map_is_trie(map))
        return map;
    const V *top = obj(map)->data;
    size_t orders = (size_t)top[1].i;
    V out = sequence(2 * lm_map_len(map), NULL);
    const V **found = map_scratch(orders, sizeof *found);
    map_collect(top[2], 0, found);
    int n = 0;
    for (size_t i = 0; i < orders; i++)
        if (found[i]) {
            lm_init_slot(obj(out), n++, found[i][0]);
            lm_init_slot(obj(out), n++, found[i][1]);
        }
    return out;
}

V lm_map_pair_at(V pairs, int64_t index) {
    if (index < 0 || index >= size(pairs) / 2)
        lm_fail("index out of bounds");
    int offset = 2 * (int)index;
    V pair[] = {at(pairs, offset), at(pairs, offset + 1)};
    return lm_tuple(2, pair);
}

#ifndef INSTAR_TOOL
// Removals leave gaps in the order. Renumbering once most of it is gaps keeps reads linear in
// the number of entries, at a cost already paid for by the changes that made the gaps.
static V map_top(int64_t count, int64_t order, V root) {
    V top[] = {vi(count), map_order(order), root};
    V map = group(V_MAP, NULL, 3, top, 0);
    return count <= MAP_FLAT || order > 4 * count + 64 ? lm_map_from(lm_map_pairs(map)) : map;
}

static V map_put(V map, V key, V value) {
    uint64_t hash = map_hash(key);
    if (!map_is_trie(map))
        return lm_map_from(map_flat_put(map, map_flat_index(map, key), key, value));
    int64_t count = obj(map)->data[0].i, order = obj(map)->data[1].i;
    V node = obj(map)->data[2], entry[] = {key, value, map_order(order)};
    MapStep path[MAP_LEVELS];
    int depth = 0;
    bool added = true;
    for (int shift = 0;; shift += MAP_BITS) {
        V *slots = obj(node)->data;
        if (shift >= MAP_HASH_BITS) {
            int i = map_flat_index(slots[1], key);
            V pairs = map_flat_put(slots[1], i, key, value);
            added = i < 0;
            node = map_splice(node, size(node), 0, added, &entry[2]);
            lm_init_slot(obj(node), 1, pairs);
            break;
        }
        MapBits b = map_bits(node);
        uint32_t bit = map_branch(hash, shift);
        if (b.children & bit) {
            int slot = map_child_slot(b, bit);
            path[depth++] = (MapStep){node, slot};
            node = slots[slot];
            continue;
        }
        int slot = map_entry_slot(b, bit);
        if (!(b.entries & bit)) {
            node = map_splice(node, slot, 0, 3, entry);
            b.entries |= bit;
        } else if (equal(slots[slot], key)) {
            node = map_splice(node, slot + 1, 1, 1, &value);
            added = false;
        } else {
            MapItem items[4] = {{map_hash(slots[slot]), &slots[slot], slots[slot + 2].i},
                                {hash, entry, order}};
            V below = map_build(items, items + 2, 2, shift + MAP_BITS);
            node = map_splice(node, slot, 3, 0, NULL);
            b.entries &= ~bit;
            node = map_splice(node, map_child_slot(b, bit), 0, 1, &below);
            b.children |= bit;
        }
        map_set_bits(node, b);
        break;
    }
    while (depth-- > 0)
        node = map_splice(path[depth].node, path[depth].slot, 1, 1, &node);
    return map_top(count + added, order + added, node);
}

static V map_drop(V map, V key) {
    uint64_t hash = map_hash(key);
    if (!map_is_trie(map)) {
        int i = map_flat_index(map, key);
        return i < 0 ? map : map_splice(map, i, 2, 0, NULL);
    }
    V node = obj(map)->data[2];
    MapStep path[MAP_LEVELS];
    int depth = 0;
    for (int shift = 0;; shift += MAP_BITS) {
        V *slots = obj(node)->data;
        if (shift >= MAP_HASH_BITS) {
            int i = map_flat_index(slots[1], key);
            if (i < 0)
                return map;
            V pairs = map_splice(slots[1], i, 2, 0, NULL);
            node = map_splice(node, 2 + i / 2, 1, 0, NULL);
            lm_init_slot(obj(node), 1, pairs);
            if (size(pairs) == 2) {
                // The last of them no longer clashes. Shape it as a lone entry to lift below.
                V lone[] = {VUNIT, at(pairs, 0), at(pairs, 1), at(node, 2)};
                node = sequence(4, lone);
                map_set_bits(node, (MapBits){1, 0});
            }
            break;
        }
        MapBits b = map_bits(node);
        uint32_t bit = map_branch(hash, shift);
        if (b.children & bit) {
            int slot = map_child_slot(b, bit);
            path[depth++] = (MapStep){node, slot};
            node = slots[slot];
            continue;
        }
        int slot = map_entry_slot(b, bit);
        if (!(b.entries & bit) || !equal(slots[slot], key))
            return map;
        node = map_splice(node, slot, 3, 0, NULL);
        b.entries &= ~bit;
        map_set_bits(node, b);
        break;
    }
    while (depth-- > 0) {
        V parent = path[depth].node;
        int slot = path[depth].slot;
        if (size(node) != 4 || map_bits(node).children || !map_bits(node).entries) {
            node = map_splice(parent, slot, 1, 1, &node);
            continue;
        }
        // One entry needs no node of its own, so it moves up into the parent.
        MapBits b = map_bits(parent);
        uint32_t bit = map_branch(hash, depth * MAP_BITS);
        parent = map_splice(parent, slot, 1, 0, NULL);
        b.children &= ~bit;
        node = map_splice(parent, map_entry_slot(b, bit), 0, 3, &obj(node)->data[1]);
        b.entries |= bit;
        map_set_bits(node, b);
    }
    return map_top(obj(map)->data[0].i - 1, obj(map)->data[1].i, node);
}
#endif
