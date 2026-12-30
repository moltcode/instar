#ifndef INSTAR_UI_H
#define INSTAR_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { float x, y, w, h; } UiRect;
typedef struct { float r, g, b, a; } UiColor;

enum { UI_RECT, UI_SHADOW, UI_TEXT, UI_SVG, UI_SVG_PATH, UI_IMAGE };
enum { UI_RESIZE, UI_POINTER, UI_PRESS, UI_WHEEL, UI_INSERT, UI_KEY, UI_LEAVE, UI_RELEASE };

typedef struct {
    int kind;
    UiRect box, clip;
    uint32_t fill, stroke;
    float border, radius, blur, size;
    const char *label;
    size_t length;
} UiDraw;

static inline UiColor ui_color(uint32_t rgba) {
    return (UiColor){(rgba >> 24) / 255.f, ((rgba >> 16) & 255) / 255.f,
                     ((rgba >> 8) & 255) / 255.f, (rgba & 255) / 255.f};
}

bool ui_png(const char *path, int width, int height, const uint8_t *rgba, size_t stride);
bool ui_post(uint64_t pid, int kind, int a, int b, int c, const char *value, size_t length);

bool ui_open(const char *title, int width, int height, uint64_t pid);
void ui_configure(bool resizable, int min_width, int min_height);
bool ui_pump(void);
void ui_close(void);
bool ui_present(const UiDraw *draws, size_t count);
bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count);
char *ui_copy_path(UiDraw draw);
void ui_cursor(int cursor);
char *ui_pasteboard(size_t *length);
void ui_clipboard(const char *value, size_t length);
int64_t ui_measure_text(const char *value, size_t length, int size, int weight);

#endif
