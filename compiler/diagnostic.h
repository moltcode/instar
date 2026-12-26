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

struct LmFix {
    int start, end;
    const char *replacement, *description;
};

static inline void lm_diagnostic_with_fix(const char *file, int as_json, const char *code,
                                          const char *msg, int line, int col, int start, int end,
                                          const char *hint, const struct LmFix *fix) {
    if (as_json) {
        fprintf(stderr, "{\"file\":");
        lm_quote_json(stderr, file);
        fprintf(stderr, ",\"line\":%d,\"column\":%d,\"start\":%d,\"end\":%d,\"code\":", line, col,
                start, end);
        lm_quote_json(stderr, code);
        fputs(",\"message\":", stderr);
        lm_quote_json(stderr, msg);
        if (*hint) {
            fputs(",\"hint\":", stderr);
            lm_quote_json(stderr, hint);
        }
        if (fix) {
            fprintf(stderr, ",\"fix\":{\"start\":%d,\"end\":%d,\"replacement\":", fix->start, fix->end);
            lm_quote_json(stderr, fix->replacement);
            fputs(",\"description\":", stderr);
            lm_quote_json(stderr, fix->description);
            fputc('}', stderr);
        }
        fputs("}\n", stderr);
    } else
        fprintf(stderr, "%s:%d:%d: %s %s\n", file, line, col, code, msg);
}

static inline void lm_diagnostic(const char *file, int as_json, const char *code, const char *msg,
                                 int line, int col, int start, int end) {
    lm_diagnostic_with_fix(file, as_json, code, msg, line, col, start, end, "", NULL);
}
#endif
