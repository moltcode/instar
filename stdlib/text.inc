// Text operations that work in Unicode scalar values. Lengths and allocations still use bytes.
#include "upper.inc"

enum { TEXT_REPEAT_CAP = 32 * 1024 * 1024 };

static int scalar_width(const char *s, int remaining) {
    unsigned lead = (unsigned char)*s;
    if (lead < 128)
        return 1;
    int n = lead < 224 ? 2 : lead < 240 ? 3 : 4;
    if (n > remaining || !instar_valid_utf8((const unsigned char *)s, (size_t)n))
        lm_fail("invalid UTF-8 text");
    return n;
}

// Advance by up to 'limit' scalars and report how many were available.
static int advance_text(V text, int *offset, int64_t limit) {
    const char *s = str(text);
    int n = size(text), count = 0, progress = 32768;
    while (*offset < n && count < limit) {
        *offset += scalar_width(s + *offset, n - *offset);
        count++;
        search_progress(&progress);
    }
    return count;
}

V instar_text_slice(int argc, V *args) {
    (void)argc;
    V text = args[0];
    int64_t start = args[1].i, len = args[2].i;
    int from = 0;
    if (start < 0 || len < 0 || advance_text(text, &from, start) != start)
        lm_fail("text slice out of bounds");
    int end = from;
    if (advance_text(text, &end, len) != len)
        lm_fail("text slice out of bounds");
    return literal(str(text) + from, (size_t)(end - from));
}

V instar_text_reverse(int argc, V *args) {
    (void)argc;
    V text = args[0];
    const char *s = str(text);
    int n = size(text), progress = 32768;
    V out = literal(NULL, (size_t)n);
    // The output stays rooted across scans that yield.
    V roots[] = {text, out};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    char *dst = raw_str(out) + n;
    for (int i = 0, width; i < n; i += width) {
        width = scalar_width(s + i, n - i);
        dst -= width;
        memcpy(dst, s + i, (size_t)width);
        search_progress(&progress);
    }
    return lm_return(&f, out);
}

V instar_text_chars(int argc, V *args) {
    (void)argc;
    V text = args[0];
    int offset = 0, count = advance_text(text, &offset, INT_MAX);
    if (count > 1 << 22)
        lm_fail("text gives more than 4194304 characters");
    V roots[] = {text, sequence(count, NULL)};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    const char *s = str(text);
    int n = size(text), progress = 32768;
    offset = 0;
    for (int i = 0; i < count; i++) {
        int width = scalar_width(s + offset, n - offset);
        lm_init_slot(obj(roots[1]), i, literal(s + offset, (size_t)width));
        offset += width;
        search_progress(&progress);
    }
    return lm_return(&f, roots[1]);
}

// Write repetitions of a byte pattern, including the requested prefix of the last one.
static void repeat_into(char *dst, const char *pattern, int width, int n) {
    int filled = width < n ? width : n;
    memcpy(dst, pattern, (size_t)filled);
    while (filled < n) {
        int step = n - filled < filled ? n - filled : filled;
        if (step > 32768)
            step = 32768;
        // When the pattern is wider than a step, continue at the same place in the pattern.
        int offset = filled % width;
        if (offset + step > filled)
            step = filled - offset;
        memcpy(dst + filled, dst + offset, (size_t)step);
        filled += step;
        if (step >= 256)
            charge_scan(step);
    }
}

V instar_text_repeat(int argc, V *args) {
    (void)argc;
    V text = args[0];
    int64_t repetitions = args[1].i;
    int width = size(text);
    if (repetitions < 0)
        lm_fail("text repetition out of bounds");
    if (!width || repetitions == 1)
        return text;
    if (repetitions > TEXT_REPEAT_CAP / width)
        lm_fail("repeated text too large");
    int n = (int)(repetitions * width);
    V roots[] = {text, literal(NULL, (size_t)n)};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    repeat_into(raw_str(roots[1]), str(text), width, n);
    return lm_return(&f, roots[1]);
}

V instar_text_pad_left(int argc, V *args) {
    (void)argc;
    V text = args[0], fill = args[2];
    int64_t width = args[1].i;
    if (width <= 0)
        return text;
    int offset = 0;
    int64_t needed = width - advance_text(text, &offset, width);
    if (!needed)
        return text;
    int fill_bytes = size(fill), n = size(text);
    if (!fill_bytes)
        lm_fail("padding requires nonempty fill");
    if (needed > TEXT_REPEAT_CAP - n)
        lm_fail("padded text too large");
    offset = 0;
    int fill_width = advance_text(fill, &offset, needed);
    int64_t padding = offset;
    if (fill_width < needed) {
        offset = 0;
        advance_text(fill, &offset, needed % fill_width);
        padding = (needed / fill_width) * fill_bytes + offset;
    }
    if (padding > TEXT_REPEAT_CAP - n)
        lm_fail("padded text too large");
    V roots[] = {text, fill, literal(NULL, (size_t)(padding + n))};
    LmFrame f = {lm_top, roots, 3};
    lm_top = &f;
    char *dst = raw_str(roots[2]);
    repeat_into(dst, str(fill), fill_bytes, (int)padding);
    memcpy(dst + padding, str(text), (size_t)n);
    return lm_return(&f, roots[2]);
}

static const char *decimal_digits(const char *p, const char *end, int *progress) {
    while (p < end && *p >= '0' && *p <= '9') {
        p++;
        search_progress(progress);
    }
    return p;
}

V instar_text_parse_float(int argc, V *args) {
    (void)argc;
    const char *s = str(args[0]), *end = s + size(args[0]), *p = s;
    if (p < end && (*p == '+' || *p == '-'))
        p++;
    const char *start = p;
    int progress = 32768;
    p = decimal_digits(p, end, &progress);
    bool digits = p != start;
    if (p < end && *p == '.') {
        const char *after_dot = ++p;
        p = decimal_digits(p, end, &progress);
        digits = digits || p != after_dot;
    }
    if (!digits)
        return optional(false, VUNIT);
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-'))
            p++;
        const char *exponent = p;
        p = decimal_digits(p, end, &progress);
        if (p == exponent)
            return optional(false, VUNIT);
    }
    if (p != end)
        return optional(false, VUNIT);
    char *parsed;
    double n = strtod(s, &parsed);
    return optional(parsed == end && isfinite(n), vf(n));
}

static uint32_t decode_scalar(const char *s, int width) {
    const unsigned char *bytes = (const unsigned char *)s;
    if (width == 1)
        return bytes[0];
    uint32_t code = bytes[0] & (0x7f >> width);
    for (int i = 1; i < width; i++)
        code = (code << 6) | (bytes[i] & 63);
    return code;
}

// When dst is NULL, count the bytes for the allocation pass.
static int write_scalar(char *dst, uint32_t code) {
    int n = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
    if (dst) {
        for (int i = n - 1; i > 0; i--) {
            dst[i] = (char)(0x80 | (code & 63));
            code >>= 6;
        }
        static const unsigned char lead[] = {0, 0, 0xc0, 0xe0, 0xf0};
        dst[0] = (char)(lead[n] | code);
    }
    return n;
}

static int uppercase_scalar(char *dst, uint32_t code) {
    if (code < 128)
        return write_scalar(dst, code >= 'a' && code <= 'z' ? code - ('a' - 'A') : code);
    size_t lo = 0, hi = sizeof upper_ranges / sizeof *upper_ranges;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const UpperRange *r = &upper_ranges[mid];
        if (code < r->first)
            hi = mid;
        else if (code > r->last)
            lo = mid + 1;
        else {
            if ((code - r->first) % r->step == 0)
                return write_scalar(dst, (uint32_t)((int32_t)code + r->delta));
            break;
        }
    }
    lo = 0;
    hi = sizeof upper_expansions / sizeof *upper_expansions;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const UpperExpansion *e = &upper_expansions[mid];
        if (code < e->code)
            hi = mid;
        else if (code > e->code)
            lo = mid + 1;
        else {
            int n = 0;
            for (int i = 0; i < 3 && e->upper[i]; i++)
                n += write_scalar(dst ? dst + n : NULL, e->upper[i]);
            return n;
        }
    }
    return write_scalar(dst, code);
}

static size_t uppercase_text(V text, char *dst) {
    const char *s = str(text);
    int n = size(text), progress = 32768;
    size_t out = 0;
    for (int i = 0, width; i < n; i += width) {
        width = scalar_width(s + i, n - i);
        out += uppercase_scalar(dst ? dst + out : NULL, decode_scalar(s + i, width));
        search_progress(&progress);
    }
    return out;
}

V instar_text_upper(int argc, V *args) {
    (void)argc;
    V text = args[0];
    V roots[] = {text, literal(NULL, uppercase_text(text, NULL))};
    LmFrame f = {lm_top, roots, 2};
    lm_top = &f;
    uppercase_text(text, raw_str(roots[1]));
    return lm_return(&f, roots[1]);
}
