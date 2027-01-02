// Byte-oriented string escapes, joins, and substring searches.
static int hex4(const char *s, int n) {
    if (n < 4)
        return -1;
    int x = 0;
    for (int i = 0; i < 4; i++) {
        int c = s[i], d = c >= '0' && c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
        if (d < 0 || d > 15 || (!(c >= '0' && c <= '9') && d < 10))
            return -1;
        x = x * 16 + d;
    }
    return x;
}
static V try_unquote(V v) {
    const char *s = str(v);
    int n = size(v) - 1;
    if (n < 1 || s[0] != '"' || s[n] != '"')
        return VUNIT;
    V out = literal(NULL, n);
    unsigned char *p = (unsigned char *)str(out);
    int j = 0;
    for (int i = 1; i < n; i++) {
        unsigned char c = s[i];
#ifdef INSTAR_TOOL
        if (c == '\n' || c == '\r' || c == '\t') {
            p[j++] = c;
            continue;
        }
#endif
        if (c < 32)
            return VUNIT;
        if (c != '\\') {
            p[j++] = c;
            continue;
        }
        if (++i >= n)
            return VUNIT;
#ifdef INSTAR_TOOL
        if (s[i] == '0') {
            p[j++] = 0;
            continue;
        }
#endif
        const char *codes = "\"\\/bfnrt", *q = strchr(codes, s[i]);
        if (q) {
            p[j++] = "\"\\/\b\f\n\r\t"[q - codes];
            continue;
        }
        if (s[i] != 'u')
            return VUNIT;
        int u = hex4(s + i + 1, n - i - 1);
        if (u < 0)
            return VUNIT;
        i += 4;
        if (u >= 0xd800 && u <= 0xdfff) {
            if (u >= 0xdc00 || i + 6 >= n || s[i + 1] != '\\' || s[i + 2] != 'u')
                return VUNIT;
            int lo = hex4(s + i + 3, n - i - 3);
            i += 6;
            if (lo < 0xdc00 || lo >= 0xe000)
                return VUNIT;
            u = 65536 + ((u - 0xd800) << 10) + (lo - 0xdc00);
        }
        if (u < 128)
            p[j++] = u;
        else {
            if (u >= 65536) {
                p[j++] = 240 | (u >> 18);
                p[j++] = 128 | ((u >> 12) & 63);
            } else if (u >= 2048)
                p[j++] = 224 | (u >> 12);
            if (u >= 2048)
                p[j++] = 128 | ((u >> 6) & 63);
            else
                p[j++] = 192 | (u >> 6);
            p[j++] = 128 | (u & 63);
        }
    }
    set_str_len(out, j);
    return out;
}
V unquote(V v) {
    V decoded = try_unquote(v);
    if (decoded.kind != V_STRING)
        lm_fail("L002 invalid string escape or surrogate");
    return decoded;
}

static V join(V v, V sep) {
    if (size(v) == 1)
        return at(v, 0);
    size_t n = 0;
    for (int i = 0; i < size(v); i++)
        n += size(at(v, i)) + (i ? size(sep) : 0);
    V r = literal(NULL, n);
    char *p = (char *)str(r);
    for (int i = 0; i < size(v); i++) {
        if (i) {
            memcpy(p, str(sep), size(sep));
            p += size(sep);
        }
        V x = at(v, i);
        memcpy(p, str(x), size(x));
        p += size(x);
    }
    return r;
}

// A long search must leave time for other actors. Both inputs stay in the
// generated caller's root slots across a yield. No scratch heap or VLA.
static inline void search_progress(int *remaining) {
#ifndef INSTAR_TOOL
    if (--*remaining == 0) {
        rt_charge(512);
        *remaining = 32768;
    }
#else
    (void)remaining;
#endif
}

#ifndef INSTAR_TOOL
// Apart, so that a short search does not look up the thread for a charge it never makes.
static __attribute__((noinline)) void charge_scan(int bytes) { rt_charge(bytes / 64); }
#endif

// Maximal suffix in either byte order. The later of the two suffixes gives
// the critical split for the constant-space Two-Way substring algorithm.
static int suffix_split(const unsigned char *s, int len, bool reverse, int *period) {
    int best = -1, next = 0, k = 1, p = 1, budget = 32768;
    while (next + k < len) {
        search_progress(&budget);
        int cmp = s[next + k] - s[best + k];
        if (cmp == 0) {
            if (k == p) {
                next += p;
                k = 1;
            } else {
                k++;
            }
        } else if ((cmp < 0) != reverse) {
            next += k;
            k = 1;
            p = next - best;
        } else {
            best = next++;
            k = p = 1;
        }
    }
    *period = p;
    return best + 1;
}

static int long_search(const unsigned char *s, int n, const unsigned char *q, int m) {
    int period, alt, budget = 32768;
    int cut = suffix_split(q, m, false, &period);
    int other = suffix_split(q, m, true, &alt);
    if (other > cut) {
        cut = other;
        period = alt;
    }
    // A periodic needle can reuse the overlap after a right-half match.
    int overlap = m - period;
    for (int k = 0; k < cut; k++) {
        search_progress(&budget);
        if (k >= overlap || q[k] != q[period + k]) {
            period = cut > m - cut ? cut : m - cut + 1;
            overlap = 0;
            break;
        }
    }
    int known = 0, pos = 0;
    while (pos <= n - m) {
        search_progress(&budget);
        int k = cut > known ? cut : known;
        while (k < m && q[k] == s[pos + k]) {
            search_progress(&budget);
            k++;
        }
        if (k < m) {
            pos += k - cut + 1;
            known = 0;
            continue;
        }
        k = cut;
        while (k > known && q[k - 1] == s[pos + k - 1]) {
            search_progress(&budget);
            k--;
        }
        if (k <= known) return pos;
        pos += period;
        known = overlap;
    }
    return -1;
}

static int find_text_from(V a, V b, int from) {
    int n = size(a) - from, m = size(b);
    if (!m) return 0;
    if (m > n) return -1;
    const unsigned char *s = (const unsigned char *)str(a) + from;
    const unsigned char *q = (const unsigned char *)str(b);
    if (m > 32) return long_search(s, n, q, m);
    // Short needles use the vectorized first-byte scan, preserving NULs.
    int starts = n - m + 1;
    for (int i = 0; i < starts;) {
        int count = starts - i;
        if (count > 32768) count = 32768;
        int end = i + count;
        while (i < end) {
            const unsigned char *p = memchr(s + i, *q, (size_t)(end - i));
            if (!p) break;
            if (p[m - 1] == q[m - 1] && !memcmp(p, q, (size_t)m)) return (int)(p - s);
            i = (int)(p - s) + 1;
        }
#ifndef INSTAR_TOOL
        if (count >= 256) charge_scan(count);
#endif
        i = end;
    }
    return -1;
}
static int find_text(V a, V b) { return find_text_from(a, b, 0); }
