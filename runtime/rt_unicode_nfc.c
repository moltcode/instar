#include "rt_internal.h"
#include <stdlib.h>

typedef struct { uint32_t first, last; uint8_t ccc; } NfcClass;
typedef struct { uint32_t cp, first, second; } NfcDecomposition;
typedef struct { uint64_t pair; uint32_t cp; } NfcComposition;

#include "rt_unicode_nfc_data.inc"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define CP_BITS 21
#define CP_MASK ((1U << CP_BITS) - 1)

enum {
    S_BASE = 0xac00, L_BASE = 0x1100, V_BASE = 0x1161, T_BASE = 0x11a7,
    L_COUNT = 19, V_COUNT = 21, T_COUNT = 28,
    N_COUNT = V_COUNT * T_COUNT, S_COUNT = L_COUNT * N_COUNT
};

typedef struct {
    // Each scalar packs its canonical combining class above its 21 code point bits.
    uint32_t *units;
    uint32_t *scratch;
    size_t len, cap;
} NfcBuffer;

static void nfc_free(void *opaque) {
    NfcBuffer *buf = opaque;
    free(buf->units);
    free(buf->scratch);
    free(buf);
}

static unsigned combining_class(uint32_t cp) {
    if (cp < nfc_classes[0].first) return 0;
    size_t lo = 0, hi = ARRAY_LEN(nfc_classes);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        NfcClass range = nfc_classes[mid];
        if (cp < range.first) hi = mid;
        else if (cp > range.last) lo = mid + 1;
        else return range.ccc;
    }
    return 0;
}

static void nfc_append(NfcBuffer *buf, uint32_t cp) {
    if (buf->len == buf->cap) {
        if (buf->cap > SIZE_MAX / sizeof(*buf->units) / 2) rt_panic("NFC input too large");
        size_t cap = buf->cap ? 2 * buf->cap : 32;
        uint32_t *units = realloc(buf->units, cap * sizeof(*units));
        if (!units) rt_panic("out of memory");
        buf->units = units;
        buf->cap = cap;
    }
    buf->units[buf->len++] = (combining_class(cp) << CP_BITS) | cp;
}

static void decompose(NfcBuffer *buf, uint32_t cp) {
    uint32_t syllable = cp - S_BASE;
    if (syllable < S_COUNT) {
        nfc_append(buf, L_BASE + syllable / N_COUNT);
        nfc_append(buf, V_BASE + (syllable % N_COUNT) / T_COUNT);
        if (syllable % T_COUNT) nfc_append(buf, T_BASE + syllable % T_COUNT);
        return;
    }

    if (cp >= nfc_decompositions[0].cp) {
        size_t lo = 0, hi = ARRAY_LEN(nfc_decompositions);
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            NfcDecomposition entry = nfc_decompositions[mid];
            if (cp < entry.cp) hi = mid;
            else if (cp > entry.cp) lo = mid + 1;
            else {
                decompose(buf, entry.first);
                if (entry.second) decompose(buf, entry.second);
                return;
            }
        }
    }
    nfc_append(buf, cp);
}

// Stable counting sort keeps even long, out-of-order combining sequences linear.
static void order_marks(NfcBuffer *buf, size_t start, size_t end) {
    if (!buf->scratch) {
        buf->scratch = malloc(buf->len * sizeof(*buf->scratch));
        if (!buf->scratch) rt_panic("out of memory");
    }
    size_t slots[256] = {0};
    for (size_t i = start; i < end; i++) slots[buf->units[i] >> CP_BITS]++;
    size_t offset = 0;
    for (size_t i = 0; i < ARRAY_LEN(slots); i++) {
        size_t count = slots[i];
        slots[i] = offset;
        offset += count;
    }
    for (size_t i = start; i < end; i++) {
        uint32_t unit = buf->units[i];
        buf->scratch[slots[unit >> CP_BITS]++] = unit;
    }
    memcpy(buf->units + start, buf->scratch, (end - start) * sizeof(*buf->units));
}

static void canonical_order(NfcBuffer *buf) {
    size_t start = 0;
    unsigned previous = 0;
    bool disorder = false;
    for (size_t i = 0; i <= buf->len; i++) {
        unsigned ccc = i < buf->len ? buf->units[i] >> CP_BITS : 0;
        if (ccc == 0) {
            if (disorder) order_marks(buf, start, i);
            start = i + 1;
            disorder = false;
        } else if (ccc < previous) {
            disorder = true;
        }
        previous = ccc;
    }
}

static uint32_t composite(uint32_t first, uint32_t second) {
    uint32_t l = first - L_BASE, v = second - V_BASE;
    if (l < L_COUNT && v < V_COUNT) return S_BASE + (l * V_COUNT + v) * T_COUNT;
    uint32_t s = first - S_BASE, t = second - T_BASE;
    if (s < S_COUNT && s % T_COUNT == 0 && t > 0 && t < T_COUNT) return first + t;

    uint64_t pair = ((uint64_t)first << CP_BITS) | second;
    size_t lo = 0, hi = ARRAY_LEN(nfc_compositions);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        NfcComposition entry = nfc_compositions[mid];
        if (pair < entry.pair) hi = mid;
        else if (pair > entry.pair) lo = mid + 1;
        else return entry.cp;
    }
    return 0;
}

static void recompose(NfcBuffer *buf) {
    size_t out = 0, starter = 0;
    unsigned previous = 0;
    for (size_t i = 0; i < buf->len; i++) {
        uint32_t unit = buf->units[i], cp = unit & CP_MASK;
        unsigned ccc = unit >> CP_BITS;
        // An intervening retained mark of equal or greater class blocks composition.
        if (out > 0 && (buf->units[starter] >> CP_BITS) == 0 && (previous == 0 || previous < ccc)) {
            uint32_t joined = composite(buf->units[starter], cp);
            if (joined) {
                buf->units[starter] = joined;
                continue;
            }
        }
        if (ccc == 0) starter = out;
        buf->units[out++] = unit;
        previous = ccc;
    }
    buf->len = out;
}

// String values already hold UTF-8. Lengths are explicit to preserve embedded NULs.
static uint32_t read_scalar(const unsigned char *s, size_t *pos) {
    unsigned lead = s[(*pos)++];
    if (lead < 0x80) return lead;
    unsigned tail = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    uint32_t cp = lead & (0x7fU >> (tail + 1));
    while (tail--) cp = (cp << 6) | (s[(*pos)++] & 0x3f);
    return cp;
}

static size_t scalar_bytes(uint32_t cp) {
    if (cp < 0x80) return 1;
    if (cp < 0x800) return 2;
    return cp < 0x10000 ? 3 : 4;
}

static V encode(const NfcBuffer *buf) {
    size_t len = 0;
    for (size_t i = 0; i < buf->len; i++) len += scalar_bytes(buf->units[i] & CP_MASK);
    char *text;
    V value = lm_text_sized(len, &text);
    unsigned char *out = (unsigned char *)text;
    static const unsigned prefix[] = {0, 0, 0xc0, 0xe0, 0xf0};
    for (size_t i = 0; i < buf->len; i++) {
        uint32_t cp = buf->units[i] & CP_MASK;
        size_t width = scalar_bytes(cp);
        for (size_t j = width - 1; j > 0; j--) {
            out[j] = 0x80 | (cp & 0x3f);
            cp >>= 6;
        }
        out[0] = prefix[width] | cp;
        out += width;
    }
    return value;
}

V instar_text_nfc(int n, V *args) {
    if (n < 1) rt_panic("nfc requires text");
    const unsigned char *s = (const unsigned char *)str(args[0]);
    size_t len = (size_t)size(args[0]);
    size_t ascii = 0;
    while (ascii < len && s[ascii] < 0x80) ascii++;
    if (ascii == len) return args[0];

    NfcBuffer *buf = calloc(1, sizeof(*buf));
    if (!buf) rt_panic("out of memory");
    rt_hold(nfc_free, buf);
    for (size_t i = 0; i < len;) decompose(buf, read_scalar(s, &i));
    canonical_order(buf);
    recompose(buf);
    V result = encode(buf);
    rt_release();
    return result;
}
