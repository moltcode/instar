#ifndef INSTAR_SVG_RENDER_H
#define INSTAR_SVG_RENDER_H

#include "ui.h"

typedef struct { double a, b, c, d, x, y; } SvgMatrix;
typedef struct { char op; double p[6]; } SvgSegment;
typedef struct {
    uint32_t fill, stroke;
    double width, miter_limit;
    int cap, join;
    bool even_odd;
} SvgStyle;

// The platform rasterizes paths into premultiplied, native-endian ARGB32.
typedef struct {
    void *(*begin)(uint32_t *pixels, int width, int height);
    bool (*draw)(void *canvas, SvgMatrix matrix, const SvgSegment *path, size_t count, SvgStyle style);
    void (*end)(void *canvas);
} SvgBackend;

extern const SvgBackend ui_svg_backend;
bool ui_svg_dimensions(const uint8_t *markup, size_t length, double *width, double *height);
uint8_t *ui_svg_render_premultiplied(const uint8_t *markup, size_t length, int64_t width, int64_t height,
                                    double sx, double sy, double tx, double ty);
uint8_t *ui_svg_rgba(const uint8_t *markup, size_t markup_length, int64_t width, int64_t height);

typedef struct SvgImage SvgImage;
SvgImage *ui_svg_image(UiDraw draw, float scale, const SvgBackend *backend);
uint32_t *ui_svg_pixels(SvgImage *image);
int ui_svg_width(const SvgImage *image);
int ui_svg_height(const SvgImage *image);
void ui_svg_release(SvgImage *image);

#endif
