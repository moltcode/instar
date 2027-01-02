#ifndef INSTAR_UI_CLIP_CACHE_H
#define INSTAR_UI_CLIP_CACHE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const void *key;
    uint32_t first, count;
} UiClipRange;

enum { UI_CLIP_CACHE_SLOTS = 32 };

static inline size_t ui_clip_cache_slot(const void *key) {
    uintptr_t bits = (uintptr_t)key;
    return ((bits >> 4) ^ (bits >> 9)) & (UI_CLIP_CACHE_SLOTS - 1);
}

#endif
