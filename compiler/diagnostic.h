#ifndef INSTAR_DIAGNOSTIC_H
#define INSTAR_DIAGNOSTIC_H
#include <stdio.h>
#include <stdbool.h>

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

struct LmDiagnosticDetails {
    const char *expected, *found, *candidates;
    int end_line, end_col;
    bool safe, warning;
};

static inline void lm_json_optional(FILE *out, const char *key, const char *value) {
    fprintf(out, ",\"%s\":", key);
    if (value && *value) lm_quote_json(out, value);
    else fputs("null", out);
}

static inline void lm_json_edit(FILE *out, const char *file, const struct LmFix *fix, bool safe) {
    fputs("{\"file\":", out);
    lm_quote_json(out, file);
    fprintf(out, ",\"start_byte\":%d,\"end_byte\":%d,\"replacement\":", fix->start, fix->end);
    lm_quote_json(out, fix->replacement);
    fputs(",\"title\":", out);
    lm_quote_json(out, fix->description);
    fprintf(out, ",\"safe\":%s}", safe ? "true" : "false");
}

static inline void lm_diagnostic_with_fix(const char *file, int as_json, const char *code,
                                          const char *msg, int line, int col, int start, int end,
                                          const char *hint, const struct LmFix *fix,
                                          struct LmDiagnosticDetails details) {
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
        fprintf(stderr, ",\"severity\":\"%s\",\"col\":%d,\"end_line\":%d,\"end_col\":%d",
                details.warning ? "warning" : "error", col,
                details.end_line ? details.end_line : line, details.end_col ? details.end_col : col);
        lm_json_optional(stderr, "expected_type", details.expected);
        lm_json_optional(stderr, "found_type", details.found);
        fputs(",\"candidates\":[", stderr);
        const char *candidate = details.candidates;
        for (bool first = true; candidate && *candidate; first = false) {
            if (!first) fputc(',', stderr);
            fputc('"', stderr);
            while (*candidate && *candidate != '\n') fputc(*candidate++, stderr);
            fputc('"', stderr);
            if (*candidate) candidate++;
        }
        fputs("],\"fix_its\":[", stderr);
        if (fix) lm_json_edit(stderr, file, fix, details.safe);
        fputs("]}\n", stderr);
    } else
        fprintf(stderr, "%s:%d:%d: %s %s\n", file, line, col, code, msg);
}

static inline void lm_diagnostic(const char *file, int as_json, const char *code, const char *msg,
                                 int line, int col, int start, int end) {
    lm_diagnostic_with_fix(file, as_json, code, msg, line, col, start, end, "", NULL, (struct LmDiagnosticDetails){0});
}
#endif
