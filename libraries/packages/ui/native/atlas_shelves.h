#ifndef INSTAR_UI_ATLAS_SHELVES_H
#define INSTAR_UI_ATLAS_SHELVES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { UI_ATLAS_SIZE = 2048, UI_ATLAS_MIN_SHELF = 4, UI_ATLAS_SHELF_CACHE = 32 };

typedef struct {
    uint16_t x, y, height;
} UiAtlasShelf;

typedef struct {
    int count, bottom;
    uint16_t open[UI_ATLAS_SHELF_CACHE]; // One-based shelf indices.
    UiAtlasShelf shelves[UI_ATLAS_SIZE / UI_ATLAS_MIN_SHELF];
} UiAtlasShelves;

static inline bool ui_atlas_place(UiAtlasShelves *atlas, int w, int h, int *x, int *y) {
    if (w <= 0 || h <= 0 || w > UI_ATLAS_SIZE || h > UI_ATLAS_SIZE) return false;
    int height = h < UI_ATLAS_MIN_SHELF ? UI_ATLAS_MIN_SHELF : h;
    uint16_t *open = &atlas->open[height & (UI_ATLAS_SHELF_CACHE - 1)];
    UiAtlasShelf *shelf = *open ? &atlas->shelves[*open - 1] : NULL;
    if (shelf && shelf->height == height && shelf->x + w <= UI_ATLAS_SIZE) {
        *x = shelf->x;
        *y = shelf->y;
        shelf->x += (uint16_t)w;
        return true;
    }

    // Reuse narrower gaps on older shelves before opening a new one.
    UiAtlasShelf *best = NULL;
    for (int i = 0; i < atlas->count; i++) {
        shelf = &atlas->shelves[i];
        if (shelf->x + w > UI_ATLAS_SIZE || shelf->height < h) continue;
        if (shelf->height == height) {
            best = shelf;
            break;
        }
        if (!best || shelf->height < best->height) best = shelf;
    }
    if ((!best || best->height > height) && atlas->bottom + height <= UI_ATLAS_SIZE) {
        best = &atlas->shelves[atlas->count++];
        *best = (UiAtlasShelf){0, (uint16_t)atlas->bottom, (uint16_t)height};
        atlas->bottom += height;
    }
    if (!best) return false;
    if (best->height == height) *open = (uint16_t)(best - atlas->shelves + 1);
    *x = best->x;
    *y = best->y;
    best->x += (uint16_t)w;
    return true;
}

static inline void ui_atlas_reset(UiAtlasShelves *atlas) {
    atlas->count = 0;
    atlas->bottom = 0;
    memset(atlas->open, 0, sizeof(atlas->open));
}

#endif
