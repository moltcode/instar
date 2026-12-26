#ifndef INSTAR_RT_NET_WS_INTERNAL_H
#define INSTAR_RT_NET_WS_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool ws_key_ok(const char *key, size_t len); // base64 of 16 bytes, as RFC 6455 wants

#endif
