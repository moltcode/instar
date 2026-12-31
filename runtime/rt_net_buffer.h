#ifndef INSTAR_RT_NET_BUFFER_H
#define INSTAR_RT_NET_BUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { RT_NET_MAX_FRAME_BYTES = 4 << 20, RT_WIRE_MAX_FRAME_BYTES = 16 << 20 };

typedef struct NetBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
    size_t limit;
    bool oom;
} NetBuf;

void nb_init(NetBuf *b, size_t limit);
void nb_free(NetBuf *b);
void nb_init_held(NetBuf *b, size_t limit); // rt_release() frees it
bool nb_reserve(NetBuf *b, size_t extra);
bool nb_append(NetBuf *b, const void *src, size_t n);
bool nb_putc(NetBuf *b, uint8_t c);
bool nb_puts(NetBuf *b, const char *s);
bool nb_append_json_str(NetBuf *b, const char *s, size_t len);

#endif
