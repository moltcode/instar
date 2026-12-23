#ifndef INSTAR_DIAGNOSTIC_H
#define INSTAR_DIAGNOSTIC_H
#include <stdio.h>

static inline void lm_quote_json(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\')
            fputc('\\', f);
        if (c < 32)
            fprintf(f, "\\u%04x", c);
        else
            fputc(c, f);
    }
    fputc('"', f);
}

static inline void lm_diagnostic(const char *file, int as_json, const char *code, const char *msg,
                                 int line, int col, int start, int end) {
    if (as_json) {
        fprintf(stderr, "{\"file\":");
        lm_quote_json(stderr, file);
        fprintf(stderr, ",\"line\":%d,\"column\":%d,\"start\":%d,\"end\":%d,\"code\":", line, col,
                start, end);
        lm_quote_json(stderr, code);
        fputs(",\"message\":", stderr);
        lm_quote_json(stderr, msg);
        fputs("}\n", stderr);
    } else
        fprintf(stderr, "%s:%d:%d: %s %s\n", file, line, col, code, msg);
}
#endif
