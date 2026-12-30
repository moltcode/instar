#include "ui.h"

#include <cairo.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int width, height, scale;
    uint8_t *rgba;
} Surface;

static char *cairo_string(const char *value, size_t length) {
    char *text = malloc(length + 1);
    if (text) {
        for (size_t i = 0; i < length; i++) text[i] = value[i] ? value[i] : ' ';
        text[length] = '\0';
    }
    return text;
}

static void font(cairo_t *ctx, float size) {
    cairo_select_font_face(ctx, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(ctx, size);
}

int64_t ui_measure_text(const char *value, size_t length, int size) {
    char *text = cairo_string(value, length);
    if (!text) return 0;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, 0, 0);
    cairo_t *ctx = cairo_create(surface);
    font(ctx, size);
    cairo_text_extents_t ink;
    cairo_text_extents(ctx, text, &ink);
    int64_t width = (int64_t)ceil(fmax(ink.x_advance, ink.x_bearing + ink.width));
    cairo_destroy(ctx);
    cairo_surface_destroy(surface);
    free(text);
    return width;
}

static void over(uint8_t *dst, UiColor src, float coverage) {
    float alpha = src.a * coverage;
    float keep = 1 - alpha;
    dst[0] = (uint8_t)lroundf(255 * src.r * alpha + dst[0] * keep);
    dst[1] = (uint8_t)lroundf(255 * src.g * alpha + dst[1] * keep);
    dst[2] = (uint8_t)lroundf(255 * src.b * alpha + dst[2] * keep);
    dst[3] = (uint8_t)lroundf(255 * alpha + dst[3] * keep);
}

static float unit(float x) {
    return fminf(1, fmaxf(0, x));
}

static float distance(UiRect box, float radius, float x, float y) {
    float dx = fabsf(x - box.x - box.w / 2) - box.w / 2 + radius;
    float dy = fabsf(y - box.y - box.h / 2) - box.h / 2 + radius;
    return hypotf(fmaxf(dx, 0), fmaxf(dy, 0)) + fminf(fmaxf(dx, dy), 0) - radius;
}

static void shape(Surface s, UiDraw d) {
    if (d.box.w <= 0 || d.box.h <= 0) return;
    float spread = d.kind == UI_SHADOW ? d.blur : 1.f / s.scale;
    int x0 = (int)fmaxf(0, floorf(fmaxf(d.clip.x, d.box.x - spread) * s.scale));
    int y0 = (int)fmaxf(0, floorf(fmaxf(d.clip.y, d.box.y - spread) * s.scale));
    int x1 = (int)fminf(s.width, ceilf(fminf(d.clip.x + d.clip.w, d.box.x + d.box.w + spread) * s.scale));
    int y1 = (int)fminf(s.height, ceilf(fminf(d.clip.y + d.clip.h, d.box.y + d.box.h + spread) * s.scale));
    float radius = fminf(d.radius, fminf(d.box.w, d.box.h) / 2);
    UiColor fill = ui_color(d.fill), stroke = ui_color(d.stroke);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float edge = distance(d.box, radius, (x + .5f) / s.scale, (y + .5f) / s.scale);
            uint8_t *dst = s.rgba + ((size_t)y * s.width + x) * 4;
            if (d.kind == UI_SHADOW) {
                float a = unit(1 - edge / spread);
                over(dst, fill, a * a * (3 - 2 * a));
                continue;
            }
            float outer = unit(.5f - edge * s.scale);
            float inner = unit(.5f - (edge + d.border) * s.scale);
            // The border and fill occupy disjoint coverage of the same pixel.
            float a = inner * fill.a, b = (outer - inner) * stroke.a;
            float coverage = a + b;
            if (coverage > 0) {
                UiColor color = {(a * fill.r + b * stroke.r) / coverage,
                                 (a * fill.g + b * stroke.g) / coverage,
                                 (a * fill.b + b * stroke.b) / coverage, coverage};
                over(dst, color, 1);
            }
        }
    }
}

static bool label(Surface s, UiDraw d) {
    if (!d.length || d.clip.w <= 0 || d.clip.h <= 0) return true;
    int x0 = (int)fmaxf(d.clip.x * s.scale, 0);
    int y0 = (int)fmaxf(d.clip.y * s.scale, 0);
    int x1 = (int)fminf((d.clip.x + d.clip.w) * s.scale, s.width);
    int y1 = (int)fminf((d.clip.y + d.clip.h) * s.scale, s.height);
    if (x1 <= x0 || y1 <= y0) return true;
    char *text = cairo_string(d.label, d.length);
    if (!text) return false;
    cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A8, x1 - x0, y1 - y0);
    cairo_t *ctx = cairo_create(mask);
    cairo_translate(ctx, -x0, -y0);
    cairo_scale(ctx, s.scale, s.scale);
    font(ctx, d.size);
    cairo_move_to(ctx, d.box.x, d.box.y);
    cairo_show_text(ctx, text);
    bool ok = cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(ctx);
    if (ok) {
        cairo_surface_flush(mask);
        const uint8_t *pixels = cairo_image_surface_get_data(mask);
        int stride = cairo_image_surface_get_stride(mask);
        UiColor color = ui_color(d.fill);
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float coverage = pixels[(y - y0) * stride + x - x0] / 255.f;
                if (coverage) over(s.rgba + ((size_t)y * s.width + x) * 4, color, coverage);
            }
        }
    }
    cairo_surface_destroy(mask);
    free(text);
    return ok;
}

bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count) {
    Surface s = {.width = width * scale, .height = height * scale, .scale = scale};
    const size_t pixels = (size_t)s.width * s.height;
    s.rgba = calloc(pixels, 4);
    if (!s.rgba) return false;
    bool ok = true;
    for (size_t i = 0; ok && i < count; i++) {
        if (draws[i].kind == UI_TEXT) ok = label(s, draws[i]);
        else shape(s, draws[i]);
    }
    for (size_t i = 0; ok && i < pixels; i++) {
        uint8_t *p = s.rgba + 4 * i;
        if (p[3] && p[3] < 255) {
            for (int c = 0; c < 3; c++) p[c] = (uint8_t)((p[c] * 255 + p[3] / 2) / p[3]);
        }
    }
    if (ok) ok = ui_png(path, s.width, s.height, s.rgba, (size_t)s.width * 4);
    free(s.rgba);
    return ok;
}

bool ui_open(const char *title, int width, int height, uint64_t pid) {
    (void)title; (void)width; (void)height; (void)pid;
    return false;
}

bool ui_pump(void) { return false; }
void ui_close(void) {}

bool ui_present(const UiDraw *draws, size_t count) {
    (void)draws; (void)count;
    return false;
}

void ui_clipboard(const char *value, size_t length) {
    (void)value; (void)length;
}
