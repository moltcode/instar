#ifndef INSTAR_UTF8_H
#define INSTAR_UTF8_H

#include <stdbool.h>
#include <stddef.h>

static inline bool instar_valid_utf8(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned c = s[i++];
        if (c < 128) continue;
        int k = (c < 194 || c > 244) ? -1 : (c < 224 ? 1 : (c < 240 ? 2 : 3));
        if (k < 0 || i + (size_t)k > n) return false;
        if ((c == 224 && s[i] < 160) || (c == 237 && s[i] >= 160) ||
            (c == 240 && s[i] < 144) || (c == 244 && s[i] >= 144)) return false;
        while (k--) {
            if ((s[i++] & 192) != 128) return false;
        }
    }
    return true;
}

#endif
