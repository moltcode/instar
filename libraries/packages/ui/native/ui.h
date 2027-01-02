#ifndef INSTAR_UI_H
#define INSTAR_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct { float x, y, w, h; } UiRect;
typedef struct { float r, g, b, a; } UiColor;

// Layout shared by the Metal and Vulkan clip tables.
typedef struct {
    UiRect box;
    float top, bottom, curve, padding;
} UiRoundedClip;

enum { UI_RECT, UI_SHADOW, UI_TEXT, UI_SVG, UI_SVG_PATH, UI_IMAGE, UI_RGBA_IMAGE, UI_PATH, UI_GRADIENT };
enum { UI_IMAGE_CONTAIN, UI_IMAGE_COVER, UI_IMAGE_FILL, UI_IMAGE_SCALE_DOWN, UI_IMAGE_REPEAT };
enum { UI_RESIZE, UI_POINTER, UI_PRESS, UI_WHEEL, UI_INSERT, UI_KEY, UI_LEAVE, UI_RELEASE, UI_CLIPBOARD, UI_WHEEL_X, UI_MODIFIERS, UI_PRECISE_SCROLL };

typedef struct {
    int kind;
    UiRect box, clip;
    uint32_t fill, stroke;
    float border, radius, blur, size;
    const char *label;
    size_t length;
    uint64_t image_handle;
    const uint8_t *image_pixels;
    const UiRoundedClip *clips; // Shared frame table. Each draw selects a contiguous range.
    size_t first_clip, clip_count;
    float curve;
} UiDraw;

static inline size_t ui_clip_end(UiDraw draw) {
    return draw.first_clip + draw.clip_count;
}

static inline UiColor ui_color(uint32_t rgba) {
    return (UiColor){(rgba >> 24) / 255.f, ((rgba >> 16) & 255) / 255.f,
                     ((rgba >> 8) & 255) / 255.f, (rgba & 255) / 255.f};
}

static inline float ui_asset_opacity(UiDraw draw) {
    if (draw.kind == UI_SVG || draw.kind == UI_SVG_PATH) return 1.f - draw.border / 255.f;
    if (draw.kind == UI_IMAGE || draw.kind == UI_RGBA_IMAGE) return 1.f - (draw.fill & 255) / 255.f;
    return 1.f;
}

bool ui_png(const char *path, int width, int height, const uint8_t *rgba, size_t stride);
typedef struct { uint64_t pid; int64_t window_id; } UiEventTarget;
bool ui_post(UiEventTarget target, int kind, int a, int b, int c, const char *value, size_t length);

bool ui_open(const char *title, int width, int height, UiEventTarget target, int64_t id, bool unified_titlebar);
bool ui_select_window(int64_t id);
void ui_activate(bool force);
void ui_configure(bool resizable, int min_width, int min_height);
bool ui_pump(void);
#if defined(__APPLE__) || defined(__linux__)
void ui_wait_frame(bool active, void (*yield_runtime)(void));
void ui_wake_frame(void);
#endif

typedef struct {
    bool enabled;
    uint64_t upload_ns, submit_ns, atlas_uploads, texture_allocations, instance_allocations;
} UiRenderMetrics;

extern _Thread_local UiRenderMetrics ui_render_metrics;
uint64_t ui_frame_clock(void);
void ui_close(void);
bool ui_present(const UiDraw *draws, size_t count);
bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count);
typedef void (*UiPathOp)(void *ctx, char command, const double *points);
bool ui_trace_path(UiDraw draw, UiPathOp add, void *ctx);
uint8_t *ui_decode_rgba(UiDraw draw, int *width, int *height);
UiRect ui_fit_image(UiRect box, float width, float height, int fit);
char *ui_copy_path(UiDraw draw);
void ui_cursor(int cursor);
char *ui_pasteboard(size_t *length);
void ui_clipboard(const char *value, size_t length);
bool ui_add_font(const uint8_t *data, size_t length);
bool ui_dark_appearance(void);
int64_t ui_measure_text(const char *value, size_t length, int size, int weight, const char *family, size_t family_len, int slant);

#endif
