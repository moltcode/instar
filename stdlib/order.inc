// Sorting, counting and searching: the list operations that compare items with each other. Their
// scratch memory is in the actor's own heap, so a kill or a failure cannot leak it, and a long list
// or long items give other actors their turn.
enum { ORDER_BUDGET = 4096, ORDER_STEP = 16 };

// Charges for work already done: a step for every item, and one for every 16 bytes that were read
// to compare or hash it. 16 steps cost one reduction.
typedef struct {
    int64_t budget;
    Walk walk;
} Progress;
#define PROGRESS_START {ORDER_BUDGET, {0, true}}
static inline void order_progress(Progress *p) {
    p->budget -= 1 + (int64_t)(p->walk.bytes / 16);
    p->walk.bytes = 0;
    if (p->budget <= 0) {
        int64_t cost = (ORDER_BUDGET - p->budget) / ORDER_STEP;
        p->budget = ORDER_BUDGET;
        rt_charge(cost < WALK_DEBT ? (int32_t)cost : WALK_DEBT);
    }
}

// Merges two neighbouring runs of places from `from` into `to`.
static void merge_runs(const V *keys, const int *from, int *to, int start, int middle, int end,
                       Progress *progress) {
    int left = start, right = middle, out = start;
    bool ok = true;
    // Runs that already follow each other are only copied.
    if (middle < end && cmp_walk(keys[from[middle - 1]], keys[from[middle]], &ok, &progress->walk) > 0)
        while (ok && left < middle && right < end) {
            bool later = cmp_walk(keys[from[left]], keys[from[right]], &ok, &progress->walk) > 0;
            order_progress(progress);
            to[out++] = later ? from[right++] : from[left++];
        }
    if (!ok)
        lm_fail("sort key has no order (it holds a map, a function or a handle)");
    memcpy(to + out, from + left, (size_t)(middle - left) * sizeof *to);
    out += middle - left;
    memcpy(to + out, from + right, (size_t)(end - right) * sizeof *to);
    order_progress(progress);
}

// The items of `xs` by the key at the same place in `keys`, smallest first. Equal keys keep the
// order they came in.
V lm_list_sort(V xs, V keys) {
    int n = size(xs);
    Progress progress = PROGRESS_START;
    if (xs.kind != V_LIST || keys.kind != V_LIST || size(keys) != n)
        lm_fail("index out of bounds");
    if (n < 2)
        return xs;
    V roots[] = {xs, keys, VUNIT};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    roots[2] = v_bytes(NULL, (size_t)n * 2 * sizeof(int));
    int *from = (int *)raw_str(roots[2]), *to = from + n;
    for (int i = 0; i < n; i++)
        from[i] = i;
    for (int64_t width = 1; width < n; width *= 2) {
        for (int64_t start = 0; start < n; start += 2 * width) {
            int64_t middle = start + width < n ? start + width : n;
            int64_t end = middle + width < n ? middle + width : n;
            merge_runs(obj(keys)->data, from, to, (int)start, (int)middle, (int)end, &progress);
        }
        int *swap = from;
        from = to;
        to = swap;
    }
    V sorted = sequence(n, NULL);
    for (int i = 0; i < n; i++)
        lm_init_slot(obj(sorted), i, obj(xs)->data[from[i]]);
    return lm_return(&f, sorted);
}

V B_List_extreme(V xs, V maximum) {
    int n = size(xs);
    if (!n)
        lm_fail("empty list has no minimum or maximum");
    Progress progress = PROGRESS_START;
    const V *items = obj(xs)->data;
    V best = items[0];
    for (int i = 1; i < n; i++) {
        bool ok;
        int cmp = cmp_walk(items[i], best, &ok, &progress.walk);
        if (!ok)
            lm_fail("list item has no order");
        if (maximum.i ? cmp > 0 : cmp < 0)
            best = items[i];
        order_progress(&progress);
    }
    return best;
}

typedef struct {
    uint64_t hash;
    V pair[2];
} Tally;

// The 1-based place of `x` among the items seen so far, or the free slot where it belongs.
static int *tally_slot(int *table, int slots, const Tally *seen, V x, uint64_t hash, Walk *walk) {
    unsigned at = (unsigned)hash & (unsigned)(slots - 1);
    while (table[at] && (seen[table[at] - 1].hash != hash ||
                         !equal_walk(seen[table[at] - 1].pair[0], x, walk)))
        at = (at + 1) & (unsigned)(slots - 1);
    return &table[at];
}

// Scan once for distinct items in first-seen order, optionally returning their counts.
static V list_distinct(V xs, bool tally) {
    int n = size(xs), count = 0, cap = 16;
    Progress progress = PROGRESS_START;
    // The list roots every key in `seen`, and the counts there are numbers.
    V roots[] = {xs, VUNIT, VUNIT};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    roots[1] = v_bytes(NULL, (size_t)cap * sizeof(Tally));
    roots[2] = v_bytes(NULL, (size_t)cap * 2 * sizeof(int));
    Tally *seen = (Tally *)raw_str(roots[1]);
    int *table = (int *)raw_str(roots[2]);
    for (int i = 0; i < n; i++) {
        V x = obj(xs)->data[i];
        uint64_t hash = map_hash_walk(x, &progress.walk);
        int *slot = tally_slot(table, cap * 2, seen, x, hash, &progress.walk);
        order_progress(&progress);
        if (*slot) {
            if (tally)
                seen[*slot - 1].pair[1].i++;
            continue;
        }
        if (count == cap) {
            V more = v_bytes(NULL, (size_t)cap * 2 * sizeof(Tally));
            memcpy(raw_str(more), raw_str(roots[1]), (size_t)cap * sizeof(Tally));
            roots[1] = more;
            seen = (Tally *)raw_str(more);
            cap *= 2;
            roots[2] = v_bytes(NULL, (size_t)cap * 2 * sizeof(int));
            table = (int *)raw_str(roots[2]);
            for (int k = 0; k < count; k++) {
                *tally_slot(table, cap * 2, seen, seen[k].pair[0], seen[k].hash, &progress.walk) = k + 1;
                order_progress(&progress);
            }
            slot = tally_slot(table, cap * 2, seen, x, hash, &progress.walk);
        }
        seen[count] = (Tally){hash, {x, vi(1)}};
        *slot = ++count;
    }
    if (!tally) {
        V unique = roots[2] = sequence(count, NULL);
        for (int i = 0; i < count; i++) {
            lm_init_slot(obj(unique), i, seen[i].pair[0]);
            order_progress(&progress);
        }
        return lm_return(&f, unique);
    }
    MapItem *items = map_scratch((size_t)count * 2, sizeof *items);
    for (int i = 0; i < count; i++)
        items[i] = (MapItem){seen[i].hash, seen[i].pair, i};
    return lm_return(&f, map_from_items(items, count));
}

V B_List_unique(V xs) { return list_distinct(xs, false); }

V B_List_tally(V xs) { return list_distinct(xs, true); }

V instar_list_tally(int argc, V *args) {
    (void)argc;
    return B_List_tally(args[0]);
}
