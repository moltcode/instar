#define _GNU_SOURCE
#include "ui.h"

#include <cairo.h>
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    double x, y, width, height;
} UiRsvgRect;

typedef struct {
    bool tried;
    void *(*new_from_data)(const uint8_t *, size_t, void **);
    void *(*new_from_file)(const char *, void **);
    int (*render_document)(void *, cairo_t *, const UiRsvgRect *, void **);
    void (*unref)(void *);
} UiRsvgApi;

typedef struct {
    bool tried;
    void *(*new_from_file_at_scale)(const char *, int, int, int, void **);
    int (*get_width)(const void *);
    int (*get_height)(const void *);
    const unsigned char *(*read_pixels)(const void *);
    int (*get_n_channels)(const void *);
    int (*get_rowstride)(const void *);
    void (*unref)(void *);
} UiPixbufApi;

static UiRsvgApi ui_rsvg_api(void) {
    static UiRsvgApi api;
    if (!api.tried) {
        api.tried = true;
        void *lib = dlopen("librsvg-2.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (lib) {
            *(void **)&api.new_from_data = dlsym(lib, "rsvg_handle_new_from_data");
            *(void **)&api.new_from_file = dlsym(lib, "rsvg_handle_new_from_file");
            *(void **)&api.render_document = dlsym(lib, "rsvg_handle_render_document");
            *(void **)&api.unref = dlsym(lib, "g_object_unref");
            if (!api.unref) {
                void *gobj = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
                if (gobj) *(void **)&api.unref = dlsym(gobj, "g_object_unref");
            }
            if (!api.new_from_data || !api.new_from_file || !api.render_document || !api.unref) {
                api.new_from_data = NULL;
                api.new_from_file = NULL;
                api.render_document = NULL;
                api.unref = NULL;
            }
        }
    }
    return api;
}

static UiPixbufApi ui_pixbuf_api(void) {
    static UiPixbufApi api;
    if (!api.tried) {
        api.tried = true;
        void *lib = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (lib) {
            *(void **)&api.new_from_file_at_scale = dlsym(lib, "gdk_pixbuf_new_from_file_at_scale");
            *(void **)&api.get_width = dlsym(lib, "gdk_pixbuf_get_width");
            *(void **)&api.get_height = dlsym(lib, "gdk_pixbuf_get_height");
            *(void **)&api.read_pixels = dlsym(lib, "gdk_pixbuf_read_pixels");
            *(void **)&api.get_n_channels = dlsym(lib, "gdk_pixbuf_get_n_channels");
            *(void **)&api.get_rowstride = dlsym(lib, "gdk_pixbuf_get_rowstride");
            *(void **)&api.unref = dlsym(lib, "g_object_unref");
            if (!api.unref) {
                void *gobj = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
                if (gobj) *(void **)&api.unref = dlsym(gobj, "g_object_unref");
            }
            if (!api.new_from_file_at_scale || !api.get_width || !api.get_height ||
                !api.read_pixels || !api.get_n_channels || !api.get_rowstride || !api.unref) {
                api.new_from_file_at_scale = NULL;
            }
        }
    }
    return api;
}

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

static void font(cairo_t *ctx, float size, int weight, const char *family, size_t family_len, int slant) {
    char *name = family_len ? cairo_string(family, family_len) : NULL;
    cairo_font_slant_t tilt = slant == 1 ? CAIRO_FONT_SLANT_ITALIC :
                              slant == 2 ? CAIRO_FONT_SLANT_OBLIQUE : CAIRO_FONT_SLANT_NORMAL;
    cairo_select_font_face(ctx, name ? name : "Sans", tilt,
                          weight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    free(name);
    cairo_set_font_size(ctx, size);
}

bool ui_add_font(const uint8_t *data, size_t length) {
    // Cairo's FreeType backend opens this file by name when it first uses the face.
    static void *fontconfig;
    if (!fontconfig) fontconfig = dlopen("libfontconfig.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!fontconfig) return false;
    int (*add_file)(void *, const unsigned char *) = NULL;
    *(void **)&add_file = dlsym(fontconfig, "FcConfigAppFontAddFile");
    if (!add_file) return false;
    int fd = memfd_create("instar-font", MFD_CLOEXEC);
    if (fd < 0) return false;
    while (length > 0) {
        ssize_t wrote = write(fd, data, length);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) { close(fd); return false; }
        data += wrote;
        length -= (size_t)wrote;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (add_file(NULL, (const unsigned char *)path)) return true;
    close(fd);
    return false;
}

bool ui_dark_appearance(void) {
    const char *theme = getenv("GTK_THEME");
    return theme && strcasestr(theme, "dark") != NULL;
}

int64_t ui_measure_text(const char *value, size_t length, int size, int weight,
                        const char *family, size_t family_len, int slant) {
    char *text = cairo_string(value, length);
    if (!text) return 0;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, 0, 0);
    cairo_t *ctx = cairo_create(surface);
    font(ctx, size, weight, family, family_len, slant);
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
    float radius_top = radius, radius_bottom = radius;
    if (d.radius < 0) {
        int packed = (int)(-1 - d.radius);
        radius_top = packed % 1000;
        radius_bottom = packed / 1000;
    }
    bool gradient = d.kind == UI_GRADIENT;
    float angle = d.blur * (3.14159265358979323846f / 180000.f);
    float direction_x = gradient ? sinf(angle) : 0;
    float direction_y = gradient ? -cosf(angle) : 0;
    float extent = fabsf(direction_x) * d.box.w + fabsf(direction_y) * d.box.h;
    UiColor fill = ui_color(d.fill), stroke = ui_color(d.stroke);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float px = (x + .5f) / s.scale, py = (y + .5f) / s.scale;
            float edge = distance(d.box, py < d.box.y + d.box.h / 2 ? radius_top : radius_bottom, px, py);
            uint8_t *dst = s.rgba + ((size_t)y * s.width + x) * 4;
            if (d.kind == UI_SHADOW) {
                float a = unit(1 - edge / spread);
                over(dst, fill, a * a * (3 - 2 * a));
                continue;
            }
            float outer = unit(.5f - edge * s.scale);
            if (gradient) {
                float projection = (px - d.box.x - d.box.w / 2) * direction_x +
                                   (py - d.box.y - d.box.h / 2) * direction_y;
                float position = (projection / extent + .5f) * 1000;
                float t = d.size > d.border ? unit((position - d.border) / (d.size - d.border)) : position >= d.size;
                float first = (1 - t) * fill.a, last = t * stroke.a;
                float alpha = first + last;
                if (alpha > 0) {
                    UiColor color = {(first * fill.r + last * stroke.r) / alpha,
                                     (first * fill.g + last * stroke.g) / alpha,
                                     (first * fill.b + last * stroke.b) / alpha, alpha};
                    over(dst, color, outer);
                }
                continue;
            }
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
    size_t family_len = (size_t)d.blur;
    char *text = cairo_string(d.label + family_len, d.length - family_len);
    if (!text) return false;
    cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A8, x1 - x0, y1 - y0);
    cairo_t *ctx = cairo_create(mask);
    cairo_translate(ctx, -x0, -y0);
    cairo_scale(ctx, s.scale, s.scale);
    font(ctx, d.size, (int)d.border, d.label, family_len, (int)d.radius);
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

static cairo_surface_t *decode_image(const char *path, int max_width, int max_height) {
    UiPixbufApi pb = ui_pixbuf_api();
    if (!pb.new_from_file_at_scale) {
        cairo_surface_t *png = cairo_image_surface_create_from_png(path);
        if (cairo_surface_status(png) == CAIRO_STATUS_SUCCESS) return png;
        cairo_surface_destroy(png);
        return NULL;
    }
    void *image = pb.new_from_file_at_scale(path, max_width, max_height, 1, NULL);
    if (!image) return NULL;
    int width = pb.get_width(image), height = pb.get_height(image);
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS) {
        const unsigned char *input = pb.read_pixels(image);
        unsigned char *output = cairo_image_surface_get_data(surface);
        int channels = pb.get_n_channels(image);
        int row_bytes = pb.get_rowstride(image);
        int stride = cairo_image_surface_get_stride(surface);
        for (int y = 0; y < height; y++) {
            const unsigned char *source = input + y * row_bytes;
            uint32_t *target = (uint32_t *)(output + y * stride);
            for (int x = 0; x < width; x++, source += channels) {
                unsigned a = channels == 4 ? source[3] : 255;
                unsigned r = (source[0] * a + 127) / 255;
                unsigned g = (source[1] * a + 127) / 255;
                unsigned b = (source[2] * a + 127) / 255;
                target[x] = a << 24 | r << 16 | g << 8 | b;
            }
        }
        cairo_surface_mark_dirty(surface);
    }
    pb.unref(image);
    return surface;
}

static cairo_surface_t *raw_image(UiDraw draw) {
    int width, height;
    uint8_t *pixels = ui_decode_rgba(draw, &width, &height);
    if (!pixels) return NULL;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS) {
        unsigned char *output = cairo_image_surface_get_data(surface);
        int stride = cairo_image_surface_get_stride(surface);
        for (int y = 0; y < height; y++) {
            uint32_t *target = (uint32_t *)(output + y * stride);
            for (int x = 0; x < width; x++) {
                const uint8_t *pixel = pixels + ((size_t)y * width + x) * 4;
                target[x] = (uint32_t)pixel[3] << 24 | (uint32_t)pixel[0] << 16 |
                            (uint32_t)pixel[1] << 8 | pixel[2];
            }
        }
        cairo_surface_mark_dirty(surface);
    }
    free(pixels);
    return surface;
}

static void path_op(void *context, char command, const double *p) {
    cairo_t *ctx = context;
    switch (command) {
    case 'M': cairo_move_to(ctx, p[0], p[1]); break;
    case 'L': cairo_line_to(ctx, p[0], p[1]); break;
    case 'C': cairo_curve_to(ctx, p[0], p[1], p[2], p[3], p[4], p[5]); break;
    case 'Q': {
        double x, y;
        cairo_get_current_point(ctx, &x, &y);
        cairo_curve_to(ctx, (x + 2 * p[0]) / 3, (y + 2 * p[1]) / 3,
                       (p[2] + 2 * p[0]) / 3, (p[3] + 2 * p[1]) / 3, p[2], p[3]);
        break;
    }
    case 'Z': cairo_close_path(ctx); break;
    }
}

static bool paint_path(cairo_t *ctx, UiDraw draw) {
    if (!ui_trace_path(draw, path_op, ctx)) return false;
    UiColor color = ui_color(draw.fill);
    cairo_set_source_rgba(ctx, color.r, color.g, color.b, color.a);
    if (draw.border > 0) {
        cairo_set_line_width(ctx, draw.border / 1000);
        cairo_stroke(ctx);
    } else {
        cairo_fill(ctx);
    }
    return true;
}

static void asset(Surface s, UiDraw d) {
    if (d.box.w <= 0 || d.box.h <= 0 || d.clip.w <= 0 || d.clip.h <= 0) return;
    UiRsvgApi rsvg = ui_rsvg_api();
    char *path = (d.kind == UI_SVG || d.kind == UI_RGBA_IMAGE || d.kind == UI_PATH) ? NULL : ui_copy_path(d);
    cairo_surface_t *image = NULL;
    void *svg = NULL;
    if (d.kind == UI_RGBA_IMAGE) {
        image = raw_image(d);
    } else if (d.kind == UI_IMAGE && path) {
        int w = (int)fminf(4096, ceilf(d.box.w * s.scale));
        int h = (int)fminf(4096, ceilf(d.box.h * s.scale));
        if (d.size == 3) w = h = -1;
        image = decode_image(path, w, h);
    } else if (d.kind == UI_SVG && rsvg.new_from_data) {
        svg = rsvg.new_from_data((const uint8_t *)d.label, d.length, NULL);
    } else if (path && rsvg.new_from_file) {
        svg = rsvg.new_from_file(path, NULL);
    }
    free(path);
    if (d.kind != UI_PATH && !svg && (!image || cairo_surface_status(image) != CAIRO_STATUS_SUCCESS)) {
        if (image) cairo_surface_destroy(image);
        return;
    }

    int x0 = (int)fmaxf(0, floorf(fmaxf(d.clip.x, d.box.x) * s.scale));
    int y0 = (int)fmaxf(0, floorf(fmaxf(d.clip.y, d.box.y) * s.scale));
    int x1 = (int)fminf(s.width, ceilf(fminf(d.clip.x + d.clip.w, d.box.x + d.box.w) * s.scale));
    int y1 = (int)fminf(s.height, ceilf(fminf(d.clip.y + d.clip.h, d.box.y + d.box.h) * s.scale));
    if (x1 > x0 && y1 > y0) {
        cairo_surface_t *layer = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, x1 - x0, y1 - y0);
        cairo_t *ctx = cairo_create(layer);
        cairo_translate(ctx, -x0, -y0);
        cairo_scale(ctx, s.scale, s.scale);
        double radius = d.kind == UI_PATH ? 0 : fmin(d.blur, fmin(d.box.w, d.box.h) / 2);
        if (radius > 0) {
            const double quarter = 1.5707963267948966;
            double left = d.box.x + radius, right = d.box.x + d.box.w - radius;
            double top = d.box.y + radius, bottom = d.box.y + d.box.h - radius;
            cairo_arc(ctx, right, top, radius, -quarter, 0);
            cairo_arc(ctx, right, bottom, radius, 0, quarter);
            cairo_arc(ctx, left, bottom, radius, quarter, 2 * quarter);
            cairo_arc(ctx, left, top, radius, 2 * quarter, 3 * quarter);
            cairo_close_path(ctx);
        } else {
            cairo_rectangle(ctx, d.box.x, d.box.y, d.box.w, d.box.h);
        }
        cairo_clip(ctx);
        bool drawn = true;
        if (d.kind == UI_PATH) {
            drawn = paint_path(ctx, d);
        } else if (svg) {
            const UiRsvgRect viewport = {d.box.x, d.box.y, d.box.w, d.box.h};
            drawn = rsvg.render_document(svg, ctx, &viewport, NULL) != 0;
        } else {
            double w = cairo_image_surface_get_width(image), h = cairo_image_surface_get_height(image);
            UiRect fit = ui_fit_image(d.box, w, h, (int)d.size);
            cairo_translate(ctx, fit.x, fit.y);
            cairo_scale(ctx, fit.w / w, fit.h / h);
            cairo_set_source_surface(ctx, image, 0, 0);
            cairo_pattern_set_extend(cairo_get_source(ctx), CAIRO_EXTEND_PAD);
            cairo_rectangle(ctx, 0, 0, w, h);
            cairo_fill(ctx);
        }
        drawn = drawn && cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
        cairo_destroy(ctx);
        if (drawn) {
            cairo_surface_flush(layer);
            unsigned char *pixels = cairo_image_surface_get_data(layer);
            int stride = cairo_image_surface_get_stride(layer);
            float opacity = ui_asset_opacity(d);
            for (int y = y0; y < y1; y++) {
                const uint32_t *row = (const uint32_t *)(pixels + (y - y0) * stride);
                for (int x = x0; x < x1; x++) {
                    uint32_t p = row[x - x0];
                    unsigned alpha = p >> 24;
                    if (alpha) {
                        UiColor c = {(float)((p >> 16) & 255) / alpha, (float)((p >> 8) & 255) / alpha,
                                     (float)(p & 255) / alpha, alpha / 255.f * opacity};
                        over(s.rgba + ((size_t)y * s.width + x) * 4, c, 1);
                    }
                }
            }
        }
        cairo_surface_destroy(layer);
    }
    if (svg) rsvg.unref(svg);
    if (image) cairo_surface_destroy(image);
}

bool ui_rasterize(uint8_t *rgba, int width, int height, int scale, const UiDraw *draws, size_t count) {
    Surface s = {.width = width, .height = height, .scale = scale, .rgba = rgba};
    for (size_t i = 0; i < count; i++) {
        UiDraw draw = draws[i];
        if (draw.kind == UI_TEXT) {
            if (!label(s, draw)) return false;
        } else if (draw.kind >= UI_SVG && draw.kind <= UI_PATH) {
            asset(s, draw);
        } else {
            shape(s, draw);
        }
    }
    return true;
}

bool ui_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count) {
    Surface s = {.width = width * scale, .height = height * scale, .scale = scale};
    const size_t pixels = (size_t)s.width * s.height;
    s.rgba = calloc(pixels, 4);
    if (!s.rgba) return false;
    bool ok = ui_rasterize(s.rgba, s.width, s.height, scale, draws, count);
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
