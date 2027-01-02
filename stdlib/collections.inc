// C operations that need one allocation or access to UTF-8 bytes.
// Higher-order transformations live in list.ins and text.ins.
static V build_list(int64_t n, V fn) {
    if (n < 0 || n > 1 << 22)
        lm_fail("list length out of bounds");
    V roots[] = {VUNIT, fn};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    roots[0] = sequence((int)n, NULL);
    obj(roots[0])->n = 0;
    for (int i = 0; i < n; i++) {
        V index = vi(i);
        V elem = invoke(roots[1], 1, &index);
        Obj *lo = obj(roots[0]);
        lo->n = i + 1;
        lm_init_slot(lo, i, elem);
    }
    return lm_return(&f, roots[0]);
}

V instar_list_flatten(int argc, V *args) {
    (void)argc;
    V xs = args[0];
    int64_t total = 0;
    int progress = 32768;
    const V *lists = obj(xs)->data;
    for (int i = 0; i < size(xs); i++) {
        total += size(lists[i]);
        search_progress(&progress);
    }
    V roots[] = {xs, lm_list_sized(total)};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    int out = 0;
    for (int i = 0; i < size(xs); i++) {
        int n = size(lists[i]);
        const V *items = obj(lists[i])->data;
        for (int j = 0; j < n; j++) {
            lm_init_slot(obj(roots[1]), out++, items[j]);
            search_progress(&progress);
        }
        search_progress(&progress);
    }
    return lm_return(&f, roots[1]);
}
// The next place of `part` after `from`, or -1. A search that finds its text soon charges nothing by
// itself, so what was read adds up in `owed`, and enough of it is taken off the turn. Preparing the
// search for a long part reads that part a few times. The caller roots both texts.
static int next_part(V text, V part, int from, int64_t *owed) {
    int found = find_text_from(text, part, from), m = size(part);
    int64_t read = 16 + (int64_t)(found < 0 ? 0 : found) + m;
    *owed += m > 32 ? read * 4 : read;
    if (*owed >= 4096) {
        rt_charge((int32_t)(*owed / 64));
        *owed = 0;
    }
    return found;
}
// How often `part` occurs in `text`, without overlaps.
static int count_text(V text, V part) {
    enum { STEP = 32768 };
    int n = size(text), m = size(part), count = 0;
    if (m > 1) {
        int64_t owed = 0;
        for (int from = 0, found; (found = next_part(text, part, from, &owed)) >= 0; count++)
            from += found + m;
        return count;
    }
    const char *s = str(text), c = *str(part);
    for (int from = 0, end; from < n; from = end) {
        end = n - from > STEP ? from + STEP : n;
        for (int i = from; i < end; i++)
            count += s[i] == c;
        if (end - from >= 256)
            charge_scan(end - from);
    }
    return count;
}

// Split text repeats itself: words, names and numbers come back. Equal short parts share one
// String. The table probes a few nearby slots so two parts with the same bucket can both stay
// cached. The table uses at most 64 KiB, and a part it has forgotten is simply made again.
typedef struct {
    uint32_t hash;
    int place; // in the list, from 1
} SeenPart;
enum { SHARE_FROM = 32, SHARE_SLOTS = 8192, SHARE_PROBES = 4 };
static int share_slots(int parts) {
    int slots = SHARE_FROM / 2;
    while (slots < parts / 2 && slots < SHARE_SLOTS)
        slots *= 2;
    return slots;
}
// Reads both ends of the part, which is all of it up to 16 bytes.
static uint32_t part_hash(const char *s, int n) {
    uint64_t head = 0, tail = 0;
    if (n >= 8) {
        memcpy(&head, s, 8);
        memcpy(&tail, s + n - 8, 8);
    } else if (n >= 4) {
        memcpy(&head, s, 4);
        memcpy(&tail, s + n - 4, 4);
    } else if (n > 0) {
        head = (uint64_t)(uint8_t)s[0] << 16 | (uint64_t)(uint8_t)s[n / 2] << 8 | (uint8_t)s[n - 1];
    }
    uint64_t h = (head ^ (uint64_t)n) * 0x9E3779B97F4A7C15ULL;
    h = (h ^ (h >> 32) ^ tail) * 0x9E3779B97F4A7C15ULL;
    return (uint32_t)(h >> 32);
}
static V shared_part(V list, int place, SeenPart *seen, int slots, const char *s, int n) {
    if (n >= LM_BLOB_THRESHOLD)
        return literal(s, (size_t)n);
    uint32_t hash = part_hash(s, n);
    unsigned mask = (unsigned)slots - 1U, home = hash & mask, at = home;
    const V *parts = obj(list)->data;
    for (unsigned i = 0; i < SHARE_PROBES; i++, at = (at + 1U) & mask) {
        SeenPart slot = seen[at];
        if (!slot.place) {
            home = at;
            break;
        }
        if (slot.hash == hash) {
            V old = parts[slot.place - 1];
            // Only short, heap-backed strings enter the table.
            const Obj *part = old.ptr;
            if (part->n == n && !memcmp(part->data, s, (size_t)n))
                return old;
        }
    }
    seen[home] = (SeenPart){hash, place + 1};
    return literal(s, (size_t)n);
}

V B_split_on(V text, V sep) {
    int n = size(text), m = size(sep);
    if (!m)
        lm_fail("split requires a nonempty separator");
    // A short field pair needs no count pass or intermediate roots. Allocation cannot
    // poll here, and both copies still go through the current allocator and its limits.
    if (m == 1 && n < 64) {
        const char *s = str(text), c = *str(sep);
        const char *first = memchr(s, c, (size_t)n);
        if (!first)
            return sequence(1, &text);
        size_t rest = (size_t)(s + n - first - 1);
        if (!memchr(first + 1, c, rest)) {
            V parts[] = {literal(s, (size_t)(first - s)), literal(first + 1, rest)};
            return sequence(2, parts);
        }
    }
    V roots[4] = {text, sep};
    LmFrame f = {lm_top, roots, 4};
    lm_top = &f;
    int count = count_text(text, sep);
    if (!count)
        return lm_return(&f, sequence(1, &text));
    if (count >= 1 << 22)
        lm_fail("split gives more than 4194304 parts");
    int slots = count >= SHARE_FROM ? share_slots(count) : 0;
    V list = roots[2] = sequence(count + 1, NULL);
    const char *s = str(text);
    SeenPart *seen = NULL;
    int start = 0;
    if (slots) {
        roots[3] = v_bytes(NULL, (size_t)slots * sizeof *seen);
        seen = (SeenPart *)raw_str(roots[3]);
    }
    int64_t owed = 0;
    for (int i = 0; i <= count; i++) {
        int len = i < count ? next_part(text, sep, start, &owed) : n - start;
        lm_init_slot(obj(list), i, seen ? shared_part(list, i, seen, slots, s + start, len)
                                        : literal(s + start, (size_t)len));
        start += len + m;
        owed += 16; // for the part itself
    }
    return lm_return(&f, list);
}

static inline bool word_space(unsigned char c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

// Lines of text: empty text has none, a single trailing \n or \r\n ends the last line without
// adding an empty one, and CRLF line endings drop the \r without copying the whole text.
V B_List_take(V list, V length) {
    int64_t count = length.i;
    if (count <= 0) return sequence(0, NULL);
    if (count >= size(list)) return list;

    V roots[] = {list, VUNIT};
    LmFrame frame = {lm_top, roots, 2};
    lm_top = &frame;
    roots[1] = lm_list_sized(count);
    for (int64_t i = 0; i < count; i++) {
        lm_list_put(roots[1], i, lm_list_at(roots[0], i));
        if ((i & 63) == 63) lm_poll();
    }
    return lm_return(&frame, roots[1]);
}

V lm_map_entries(V map, const LmRecordLayout *layout) {
    V roots[] = {lm_map_pairs(map), VUNIT, VUNIT, VUNIT};
    LmFrame frame = {lm_top, roots, 4};
    lm_top = &frame;
    int count = lm_map_len(map);
    roots[1] = lm_list_sized(count);
    for (int i = 0; i < count; i++) {
        roots[2] = at(roots[0], 2 * i);
        roots[3] = at(roots[0], 2 * i + 1);
        lm_list_put(roots[1], i, lm_record_new(layout, roots + 2));
        if ((i & 63) == 63) lm_poll();
    }
    return lm_return(&frame, roots[1]);
}

V B_split_lines(V text) {
    int n = size(text);
    if (!n)
        return sequence(0, NULL);
    V roots[3] = {text, VUNIT, VUNIT};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    const char *s = str(text);
    int end = n;
    if (s[end - 1] == '\n') {
        end--;
        if (end > 0 && s[end - 1] == '\r')
            end--;
    }
    enum { STEP = 32768 };
    int count = 0;
    for (int from = 0, lim; from < end; from = lim) {
        lim = end - from > STEP ? from + STEP : end;
        for (int i = from; i < lim; i++)
            count += s[i] == '\n';
        if (lim - from >= 256)
            charge_scan(lim - from);
    }
    int parts = count + 1;
    if (parts > 1 << 22)
        lm_fail("lines gives more than 4194304 parts");
    int slots = parts >= SHARE_FROM ? share_slots(parts) : 0;
    V list = roots[1] = sequence(parts, NULL);
    SeenPart *seen = NULL;
    if (slots) {
        roots[2] = v_bytes(NULL, (size_t)slots * sizeof *seen);
        seen = (SeenPart *)raw_str(roots[2]);
    }
    int64_t owed = 0;
    int start = 0;
    for (int i = 0; i < parts; i++) {
        int line_end;
        int next_start;
        if (i < count) {
            const char *nl = (const char *)memchr(s + start, '\n', (size_t)(end - start));
            int pos = (int)(nl - s);
            line_end = (pos > start && s[pos - 1] == '\r') ? pos - 1 : pos;
            next_start = pos + 1;
        } else {
            line_end = end;
            next_start = end;
        }
        int len = line_end - start;
        lm_init_slot(obj(list), i, seen ? shared_part(list, i, seen, slots, s + start, len)
                                        : literal(s + start, (size_t)len));
        owed += 16 + (next_start - start);
        if (owed >= 4096) {
            rt_charge((int32_t)(owed / 64));
            owed = 0;
        }
        start = next_start;
    }
    return lm_return(&f, list);
}

// Non-empty words separated by runs of ASCII whitespace.
V B_split_words(V text) {
    int n = size(text);
    if (!n)
        return sequence(0, NULL);
    V roots[3] = {text, VUNIT, VUNIT};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    const unsigned char *s = (const unsigned char *)str(text);
    enum { STEP = 32768 };
    int count = 0;
    bool in_word = false;
    for (int from = 0, lim; from < n; from = lim) {
        lim = n - from > STEP ? from + STEP : n;
        for (int i = from; i < lim; i++) {
            bool ws = word_space(s[i]);
            if (!ws && !in_word)
                count++;
            in_word = !ws;
        }
        if (lim - from >= 256)
            charge_scan(lim - from);
    }
    if (!count)
        return lm_return(&f, sequence(0, NULL));
    if (count > 1 << 22)
        lm_fail("words gives more than 4194304 parts");
    int slots = count >= SHARE_FROM ? share_slots(count) : 0;
    V list = roots[1] = sequence(count, NULL);
    SeenPart *seen = NULL;
    if (slots) {
        roots[2] = v_bytes(NULL, (size_t)slots * sizeof *seen);
        seen = (SeenPart *)raw_str(roots[2]);
    }
    int64_t owed = 0;
    int pos = 0;
    for (int i = 0; i < count; i++) {
        int ws_start = pos;
        while (pos < n && word_space(s[pos]))
            pos++;
        int start = pos;
        while (pos < n && !word_space(s[pos]))
            pos++;
        int len = pos - start;
        lm_init_slot(obj(list), i, seen ? shared_part(list, i, seen, slots, (const char *)s + start, len)
                                        : literal((const char *)s + start, (size_t)len));
        owed += 16 + (pos - ws_start);
        if (owed >= 4096) {
            rt_charge((int32_t)(owed / 64));
            owed = 0;
        }
    }
    return lm_return(&f, list);
}
V B_replace_all(V text, V old, V new) {
    int n = size(text), m = size(old), k = size(new);
    if (!m)
        lm_fail("replace requires a nonempty text to look for");
    V roots[4] = {text, old, new};
    LmFrame f = {lm_top, roots, 4};
    lm_top = &f;
    int count = count_text(text, old);
    if (!count)
        return lm_return(&f, text);
    char *to;
    V out = roots[3] = lm_text_sized((size_t)((int64_t)n + (int64_t)count * (k - m)), &to);
    const char *s = str(text), *with = str(new);
    int64_t owed = 0;
    for (int i = 0, start = 0; i <= count; i++) {
        int len = i < count ? next_part(text, old, start, &owed) : n - start;
        memcpy(to, s + start, (size_t)len);
        to += len;
        start += len + m;
        if (i < count) {
            memcpy(to, with, (size_t)k);
            to += k;
        }
        owed += k;
    }
    return lm_return(&f, out);
}
V B_parse_decimal(V text) {
    int n = size(text);
    const char *s = str(text);
    bool minus = n && s[0] == '-', ok = true;
    int i = minus || (n && s[0] == '+');
    if (i == n)
        return optional(false, VUNIT);
    int64_t x = 0;
    for (; ok && i < n; i++) {
        int digit = s[i] - '0';
        ok = digit >= 0 && digit <= 9 && !__builtin_mul_overflow(x, 10, &x) &&
             !__builtin_add_overflow(x, minus ? -digit : digit, &x);
    }
    return optional(ok, vi(x));
}
static bool space_byte(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
V B_trim_space(V text) {
    int from = 0, to = size(text);
    const char *s = str(text);
    while (from < to && space_byte(s[from]))
        from++;
    while (to > from && space_byte(s[to - 1]))
        to--;
    return literal(s + from, to - from);
}
V B_ascii_lower(V text) {
    int n = size(text);
    V out = literal(str(text), n);
    char *p = (char *)str(out);
    for (int i = 0; i < n; i++)
        if (p[i] >= 'A' && p[i] <= 'Z')
            p[i] += 'a' - 'A';
    return out;
}
