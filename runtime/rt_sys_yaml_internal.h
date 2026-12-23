#ifndef INSTAR_RT_SYS_YAML_INTERNAL_H
#define INSTAR_RT_SYS_YAML_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

// Block and flow nesting share one limit, so mixed input cannot exceed it either.
enum { RT_SYS_MAX_YAML_DEPTH = 48 };
#define YAML_TOO_DEEP "YAML nesting depth > 48"

typedef struct YamlBuf {
    char *data;
    size_t len;
    size_t cap;
    bool overflow;
} YamlBuf;

void ybuf_putc(YamlBuf *b, char c);
void ybuf_puts(YamlBuf *b, const char *s);
void ybuf_json_str(YamlBuf *b, const char *s, size_t len);
size_t yaml_strip_comment_and_trim(const char *s, size_t len);
ssize_t yaml_find_colon(const char *s, size_t len, bool flow);
void yaml_emit_key(YamlBuf *out, const char *s, size_t len, bool flow, const char **err);
void yaml_emit_scalar(YamlBuf *out, const char *s, size_t len, bool flow, int depth, const char **err);

#endif
