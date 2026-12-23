#include "rt_sys_yaml_internal.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RT_SYS_MAX_YAML_OUT_BYTES = 4 * 1024 * 1024 };

void ybuf_putc(YamlBuf *b, char c) {
    if (b->overflow) return;
    if (b->len + 1 >= RT_SYS_MAX_YAML_OUT_BYTES) {
        b->overflow = true;
        return;
    }
    if (b->len + 2 > b->cap) {
        b->cap = b->cap ? b->cap * 2 : 1024;
        if (b->cap > RT_SYS_MAX_YAML_OUT_BYTES + 16) b->cap = RT_SYS_MAX_YAML_OUT_BYTES + 16;
        b->data = (char *)realloc(b->data, b->cap);
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void ybuf_puts(YamlBuf *b, const char *s) {
    while (*s) ybuf_putc(b, *s++);
}

void ybuf_json_str(YamlBuf *b, const char *s, size_t len) {
    ybuf_putc(b, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') ybuf_puts(b, "\\\"");
        else if (c == '\\') ybuf_puts(b, "\\\\");
        else if (c == '\n') ybuf_puts(b, "\\n");
        else if (c == '\r') ybuf_puts(b, "\\r");
        else if (c == '\t') ybuf_puts(b, "\\t");
        else if (c < 0x20) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            ybuf_puts(b, esc);
        } else {
            ybuf_putc(b, (char)c);
        }
    }
    ybuf_putc(b, '"');
}

typedef struct YamlScan {
    bool flow;  // the scan starts inside [] or {}
    char quote; // the open quote, or 0
    int depth;  // open brackets, so that commas count as separators only inside them
    bool key;   // after a closed quote, where ':' needs no space in a flow collection: {"a":1}
    bool value; // after that ':', where a value starts
} YamlScan;

// A quote or bracket opens something only where a value or key can start. Elsewhere, as in
// "it's", it is text.
static bool yaml_value_starts(const char *s, size_t i, bool flow) {
    size_t j = i;
    while (j > 0 && (s[j - 1] == ' ' || s[j - 1] == '\t')) j--;
    if (j == 0) return true;
    if (strchr("[{,", s[j - 1])) return flow;
    if (j == i) return false;
    if (s[j - 1] == ':') return true;
    // Only a dash that stands alone starts an item, so `-- "a"` is plain text.
    while (j > 0 && s[j - 1] == '-' && (j == 1 || s[j - 2] == ' ' || s[j - 2] == '\t')) {
        j--;
        while (j > 0 && (s[j - 1] == ' ' || s[j - 1] == '\t')) j--;
    }
    return j == 0;
}

// True while s[*i] belongs to a quoted string. Moves *i to the last byte of an escape.
static bool yaml_in_quote(const char *s, size_t len, size_t *i, YamlScan *q) {
    char c = s[*i];
    bool flow = q->flow || q->depth > 0;
    if (q->quote) {
        bool pair = *i + 1 < len && (q->quote == '"' ? c == '\\' : c == '\'' && s[*i + 1] == '\'');
        if (pair) ++*i;
        else if (c == q->quote) {
            q->quote = 0;
            q->key = flow;
        }
        return true;
    }
    if ((c == '"' || c == '\'') && (q->value || yaml_value_starts(s, *i, flow))) {
        q->quote = c;
        q->value = false;
        return true;
    }
    if (c != ' ' && c != '\t') {
        q->value = q->key && c == ':';
        q->key = false;
    }
    return false;
}

static void yaml_track_flow(const char *s, size_t i, YamlScan *q) {
    if ((s[i] == '[' || s[i] == '{') && (q->flow || q->depth > 0 || yaml_value_starts(s, i, false))) q->depth++;
    else if ((s[i] == ']' || s[i] == '}') && q->depth > 0) q->depth--;
}

size_t yaml_strip_comment_and_trim(const char *s, size_t len) {
    YamlScan q = {0};
    size_t cut = len;
    for (size_t i = 0; i < len; i++) {
        if (yaml_in_quote(s, len, &i, &q)) continue;
        yaml_track_flow(s, i, &q);
        if (s[i] == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            cut = i;
            break;
        }
    }
    while (cut > 0 && (s[cut - 1] == ' ' || s[cut - 1] == '\t')) cut--;
    return cut;
}

static bool yaml_is_number(const char *s, size_t len) {
    if (len == 0) return false;
    size_t i = (s[0] == '-' || s[0] == '+') ? 1 : 0;
    if (s[0] == '+') return false; // JSON forbids leading '+'
    if (i >= len || s[i] < '0' || s[i] > '9') return false;
    if (s[i] == '0' && i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '9') return false;
    bool dot = false, exp = false;
    for (; i < len; i++) {
        char c = s[i];
        if (c >= '0' && c <= '9') continue;
        if (c == '.' && !dot && !exp && i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '9') { dot = true; continue; }
        if ((c == 'e' || c == 'E') && !exp && i + 1 < len) {
            exp = true;
            if (s[i + 1] == '+' || s[i + 1] == '-') i++;
            if (i + 1 >= len || s[i + 1] < '0' || s[i + 1] > '9') return false;
            continue;
        }
        return false;
    }
    return true;
}

static bool yaml_emit_flow(YamlBuf *out, const char *s, size_t len, int depth, const char **err);

static void yaml_trim(const char **s, size_t *len) {
    while (*len > 0 && (**s == ' ' || **s == '\t')) { (*s)++; (*len)--; }
    while (*len > 0 && ((*s)[*len - 1] == ' ' || (*s)[*len - 1] == '\t')) (*len)--;
}

static void yaml_put_utf8(YamlBuf *b, uint32_t c) {
    if (c < 0x80) { ybuf_putc(b, (char)c); return; }
    int more = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    static const unsigned char lead[] = {0, 0xC0, 0xE0, 0xF0};
    ybuf_putc(b, (char)(lead[more] | (c >> (6 * more))));
    while (more-- > 0) ybuf_putc(b, (char)(0x80 | ((c >> (6 * more)) & 0x3F)));
}

static bool yaml_hex(const char *s, size_t len, size_t at, int digits, uint32_t *out) {
    if (at + (size_t)digits > len) return false;
    *out = 0;
    for (int k = 0; k < digits; k++) {
        const char *hex = "0123456789abcdef";
        char c = s[at + (size_t)k];
        const char *p = c ? strchr(hex, c >= 'A' && c <= 'F' ? c + 32 : c) : NULL;
        if (!p) return false;
        *out = *out * 16 + (uint32_t)(p - hex);
    }
    return true;
}

// Decode the escape whose letter is at s[*i], and move *i to its last byte.
static bool yaml_unescape(YamlBuf *out, const char *s, size_t len, size_t *i) {
    static const char from[] = "0abtnvfre \"/\\N_LP";
    static const uint32_t to[] = {0, 7, 8, 9, 10, 11, 12, 13, 27, ' ', '"', '/', '\\', 0x85, 0xA0, 0x2028, 0x2029};
    char c = s[*i];
    int digits = c == 'x' ? 2 : c == 'u' ? 4 : c == 'U' ? 8 : 0;
    if (!digits) {
        const char *p = c == '\t' ? strchr(from, 't') : c ? strchr(from, c) : NULL;
        if (!p) return false;
        yaml_put_utf8(out, to[p - from]);
        return true;
    }
    uint32_t code, low;
    if (!yaml_hex(s, len, *i + 1, digits, &code)) return false;
    *i += (size_t)digits;
    if (code >= 0xD800 && code < 0xDC00 && *i + 2 < len && s[*i + 1] == '\\' && s[*i + 2] == 'u' &&
        yaml_hex(s, len, *i + 3, 4, &low) && low >= 0xDC00 && low < 0xE000) {
        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
        *i += 6;
    }
    if (code > 0x10FFFF || (code >= 0xD800 && code < 0xE000)) return false;
    yaml_put_utf8(out, code);
    return true;
}

// Unescape a quoted scalar and write it as a JSON string. False when it isn't quoted.
static bool yaml_emit_quoted(YamlBuf *out, const char *s, size_t len, const char **err) {
    if (len == 0 || (s[0] != '\'' && s[0] != '"')) return false;
    YamlBuf unq = {0};
    YamlScan q = {0};
    size_t i = 0;
    do {
        size_t at = i;
        yaml_in_quote(s, len, &i, &q);
        if (at == 0 || !q.quote) continue;
        if (at == i) ybuf_putc(&unq, s[i]);
        else if (q.quote == '\'') ybuf_putc(&unq, '\'');
        else if (!yaml_unescape(&unq, s, len, &i)) { *err = "invalid YAML escape"; break; }
    } while (++i < len && q.quote);
    if (!*err && (q.quote || i < len)) *err = "unclosed YAML string or text after it";
    ybuf_json_str(out, unq.data ? unq.data : "", unq.len);
    free(unq.data);
    return true;
}

// Check text without quotes. Reading what YAML gives a meaning as text would hide a mistake
// or an unsupported feature.
static bool yaml_plain_ok(const char *s, size_t len, bool flow, const char **err) {
    bool mark = strchr("-?:", s[0]) && (len == 1 || s[1] == ' ' || s[1] == '\t');
    if (strchr("&*!", s[0])) *err = "YAML anchors, aliases and tags are not supported";
    else if (mark || strchr("|>%@`,]}", s[0])) *err = "invalid start of a YAML value";
    else if (yaml_find_colon(s, len, flow) >= 0) *err = "YAML text that holds ': ' needs quotes";
    for (size_t i = 0; flow && i < len; i++) {
        if (strchr("[]{}", s[i])) *err = "YAML text that holds a bracket needs quotes inside [] or {}";
    }
    return !*err;
}

void yaml_emit_key(YamlBuf *out, const char *s, size_t len, bool flow, const char **err) {
    yaml_trim(&s, &len);
    if (yaml_emit_quoted(out, s, len, err)) return;
    if (len > 0 && (s[0] == '[' || s[0] == '{')) *err = "a YAML key must be text";
    else if (len == 0 || yaml_plain_ok(s, len, flow, err)) ybuf_json_str(out, s, len);
}

void yaml_emit_scalar(YamlBuf *out, const char *s, size_t len, bool flow, int depth, const char **err) {
    yaml_trim(&s, &len);
    if (len == 0 || (len == 4 && memcmp(s, "null", 4) == 0) || (len == 1 && s[0] == '~')) {
        ybuf_puts(out, "null");
        return;
    }
    if (len == 4 && memcmp(s, "true", 4) == 0) { ybuf_puts(out, "true"); return; }
    if (len == 5 && memcmp(s, "false", 5) == 0) { ybuf_puts(out, "false"); return; }
    if (s[0] == '[' || s[0] == '{') {
        yaml_emit_flow(out, s, len, depth + 1, err);
        return;
    }
    if (yaml_emit_quoted(out, s, len, err)) return;
    if (!yaml_plain_ok(s, len, flow, err)) return;
    if (yaml_is_number(s, len)) {
        for (size_t i = 0; i < len; i++) ybuf_putc(out, s[i]);
        return;
    }
    ybuf_json_str(out, s, len);
}

// The colon that ends a key. `flow` is true for an item inside [] or {}.
ssize_t yaml_find_colon(const char *s, size_t len, bool flow) {
    YamlScan q = {.flow = flow};
    for (size_t i = 0; i < len; i++) {
        if (yaml_in_quote(s, len, &i, &q)) continue;
        yaml_track_flow(s, i, &q);
        if (q.depth == 0 && s[i] == ':' && (q.value || i + 1 == len || strchr(flow ? " \t,[]{}" : " \t", s[i + 1])))
            return (ssize_t)i;
    }
    return -1;
}

static bool yaml_emit_flow(YamlBuf *out, const char *s, size_t len, int depth, const char **err) {
    if (depth > RT_SYS_MAX_YAML_DEPTH) { *err = YAML_TOO_DEEP; return false; }
    char open_c = s[0], close_c = (open_c == '[') ? ']' : '}';
    if (len < 2 || s[len - 1] != close_c) { *err = "unclosed YAML flow collection"; return false; }
    ybuf_putc(out, open_c);
    size_t p = 1, end = len - 1;
    bool first = true;
    while (p < end) {
        while (p < end && (s[p] == ' ' || s[p] == '\t')) p++;
        if (p >= end) break;
        YamlScan q = {.flow = true}; // its depth counts the brackets open inside this item
        const char *item_start = s + p;
        for (; p < end; p++) {
            if (yaml_in_quote(s, end, &p, &q)) continue;
            if (s[p] == '[' || s[p] == '{') q.depth++;
            else if ((s[p] == ']' || s[p] == '}') && --q.depth < 0) {
                *err = "unbalanced YAML flow collection";
                return false;
            }
            else if (q.depth == 0 && s[p] == ',') break;
        }
        size_t ilen = (size_t)(s + p - item_start);
        if (p < end) p++;
        while (ilen > 0 && (item_start[ilen - 1] == ' ' || item_start[ilen - 1] == '\t')) ilen--;
        // A comma may follow the last item, but not stand alone.
        if (ilen == 0) { *err = "empty item in YAML flow collection"; return false; }
        if (!first) ybuf_putc(out, ',');
        first = false;
        ssize_t col = yaml_find_colon(item_start, ilen, true);
        if (open_c == '{' && col <= 0) { *err = "expected key: value in flow mapping"; return false; }
        if (col > 0) {
            // [a: b] is a list that holds the mapping {a: b}.
            if (open_c == '[') ybuf_putc(out, '{');
            yaml_emit_key(out, item_start, (size_t)col, true, err);
            ybuf_putc(out, ':');
            yaml_emit_scalar(out, item_start + col + 1, ilen - (size_t)col - 1, true, depth, err);
            if (open_c == '[') ybuf_putc(out, '}');
        } else {
            yaml_emit_scalar(out, item_start, ilen, true, depth, err);
        }
        if (*err) return false;
    }
    ybuf_putc(out, close_c);
    return !(*err);
}
