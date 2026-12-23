#include "rt_net_buffer.h"
#include "rt_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Growable Bounded Byte Buffer
// ---------------------------------------------------------------------------

void nb_init(NetBuf *b, size_t limit) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->limit = limit;
    b->oom = false;
}

void nb_free(NetBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
    b->oom = false;
}

static void nb_cleanup(void *b) { nb_free((NetBuf *)b); }
void nb_init_held(NetBuf *b, size_t limit) {
    nb_init(b, limit);
    rt_hold(nb_cleanup, b);
}

bool nb_reserve(NetBuf *b, size_t extra) {
    if (b->oom) return false;
    if (extra > b->limit || b->len > b->limit - extra) {
        b->oom = true;
        return false;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return true;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < need) {
        if (ncap > (SIZE_MAX / 2)) { ncap = need; break; }
        ncap *= 2;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, ncap);
    if (!p) { b->oom = true; return false; }
    b->data = p;
    b->cap = ncap;
    return true;
}

bool nb_append(NetBuf *b, const void *src, size_t n) {
    if (!nb_reserve(b, n)) return false;
    if (n > 0) memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

bool nb_putc(NetBuf *b, uint8_t c) { return nb_append(b, &c, 1); }
bool nb_puts(NetBuf *b, const char *s) { return nb_append(b, s, strlen(s)); }

bool nb_append_json_str(NetBuf *b, const char *s, size_t len) {
    if (!nb_putc(b, '"')) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  if (!nb_puts(b, "\\\"")) return false; break;
        case '\\': if (!nb_puts(b, "\\\\")) return false; break;
        case '\b': if (!nb_puts(b, "\\b"))  return false; break;
        case '\f': if (!nb_puts(b, "\\f"))  return false; break;
        case '\n': if (!nb_puts(b, "\\n"))  return false; break;
        case '\r': if (!nb_puts(b, "\\r"))  return false; break;
        case '\t': if (!nb_puts(b, "\\t"))  return false; break;
        default:
            if (c < 0x20) {
                char esc[8];
                snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                if (!nb_puts(b, esc)) return false;
            } else {
                if (!nb_putc(b, c)) return false;
            }
            break;
        }
    }
    return nb_putc(b, '"');
}
