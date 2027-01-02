#define _GNU_SOURCE
#include "linux_render.h"
#include "svg_render.h"
#include "color.h"
#include "edge_math.h"

#include <cairo.h>
#include <dlfcn.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    void *(*new_from_file_at_scale)(const char *, int, int, int, void **);
    int (*get_width)(const void *);
    int (*get_height)(const void *);
    const unsigned char *(*read_pixels)(const void *);
    int (*get_n_channels)(const void *);
    int (*get_rowstride)(const void *);
    void (*unref)(void *);
} UiPixbufApi;

static UiPixbufApi pixbuf;
static pthread_once_t pixbuf_once = PTHREAD_ONCE_INIT;

static void load_pixbuf(void) {
    void *lib = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return;
    *(void **)&pixbuf.new_from_file_at_scale = dlsym(lib, "gdk_pixbuf_new_from_file_at_scale");
    *(void **)&pixbuf.get_width = dlsym(lib, "gdk_pixbuf_get_width");
    *(void **)&pixbuf.get_height = dlsym(lib, "gdk_pixbuf_get_height");
    *(void **)&pixbuf.read_pixels = dlsym(lib, "gdk_pixbuf_read_pixels");
    *(void **)&pixbuf.get_n_channels = dlsym(lib, "gdk_pixbuf_get_n_channels");
    *(void **)&pixbuf.get_rowstride = dlsym(lib, "gdk_pixbuf_get_rowstride");
    *(void **)&pixbuf.unref = dlsym(lib, "g_object_unref");
    if (!pixbuf.unref) {
        void *gobj = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (gobj) *(void **)&pixbuf.unref = dlsym(gobj, "g_object_unref");
    }
    if (!pixbuf.get_width || !pixbuf.get_height || !pixbuf.read_pixels ||
        !pixbuf.get_n_channels || !pixbuf.get_rowstride || !pixbuf.unref)
        pixbuf.new_from_file_at_scale = NULL;
}

typedef struct {
    int width, height, scale;
    uint8_t *rgba;
} Surface;

char *ui_cairo_string(const char *value, size_t length) {
    char *text = malloc(length + 1);
    if (text) {
        for (size_t i = 0; i < length; i++) text[i] = value[i] ? value[i] : ' ';
        text[length] = '\0';
    }
    return text;
}

void ui_cairo_font(cairo_t *ctx, float size, int weight, const char *family, size_t family_len, int slant) {
    char *name = family_len ? ui_cairo_string(family, family_len) : NULL;
    cairo_font_slant_t tilt = slant == 1 ? CAIRO_FONT_SLANT_ITALIC :
                              slant == 2 ? CAIRO_FONT_SLANT_OBLIQUE : CAIRO_FONT_SLANT_NORMAL;
    cairo_select_font_face(ctx, name ? name : "Sans", tilt,
                          weight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    free(name);
    cairo_font_options_t *options = cairo_font_options_create();
    if (options) {
        cairo_font_options_set_hint_metrics(options, CAIRO_HINT_METRICS_OFF);
        cairo_set_font_options(ctx, options);
        cairo_font_options_destroy(options);
    }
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
    char *text = ui_cairo_string(value, length);
    if (!text) return 0;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_A8, 0, 0);
    cairo_t *ctx = cairo_create(surface);
    ui_cairo_font(ctx, size, weight, family, family_len, slant);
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
    if (alpha <= 0) return;
    if (alpha >= 1) {
        dst[0] = ui_srgb_byte(src.r);
        dst[1] = ui_srgb_byte(src.g);
        dst[2] = ui_srgb_byte(src.b);
        dst[3] = 255;
        return;
    }
    float keep = 1 - alpha;
    dst[0] = ui_srgb_byte(src.r * alpha + ui_srgb_decode(dst[0] / 255.f) * keep);
    dst[1] = ui_srgb_byte(src.g * alpha + ui_srgb_decode(dst[1] / 255.f) * keep);
    dst[2] = ui_srgb_byte(src.b * alpha + ui_srgb_decode(dst[2] / 255.f) * keep);
    dst[3] = (uint8_t)lroundf(255 * alpha + dst[3] * keep);
}

static float pixel_area(Surface s, UiDraw d, EdgeShape shape, int x, int y) {
    float l = fmaxf((float)x / s.scale, d.clip.x);
    float t = fmaxf((float)y / s.scale, d.clip.y);
    float r = fminf((float)(x + 1) / s.scale, d.clip.x + d.clip.w);
    float b = fminf((float)(y + 1) / s.scale, d.clip.y + d.clip.h);
    return edge_unit(edge_area(shape, l, t, r, b, (int)d.first_clip, (int)ui_clip_end(d), d.clips)
                     * s.scale * s.scale);
}

static EdgeShape clip_shape(UiDraw d) {
    return edge_shape(d.clip.x, d.clip.y, d.clip.w, d.clip.h, 0, 0, 0);
}

static void shape(Surface s, UiDraw d) {
    if (d.box.w <= 0 || d.box.h <= 0) return;
    float spread = d.kind == UI_SHADOW ? d.blur * (4.f / 3.f) : 1.f / s.scale;
    int x0 = (int)fmaxf(0, floorf(fmaxf(d.clip.x, d.box.x - spread) * s.scale));
    int y0 = (int)fmaxf(0, floorf(fmaxf(d.clip.y, d.box.y - spread) * s.scale));
    int x1 = (int)fminf(s.width, ceilf(fminf(d.clip.x + d.clip.w, d.box.x + d.box.w + spread) * s.scale));
    int y1 = (int)fminf(s.height, ceilf(fminf(d.clip.y + d.clip.h, d.box.y + d.box.h + spread) * s.scale));
    EdgeShape caster = edge_packed(d.box.x, d.box.y, d.box.w, d.box.h, d.radius, d.curve);
    bool shadow = d.kind == UI_SHADOW;
    EdgeShape outer_shape = shadow ? clip_shape(d) : caster;
    EdgeShape inner_shape = edge_inset(caster, d.border);
    bool gradient = d.kind == UI_GRADIENT;
    float angle = d.blur * (3.14159265358979323846f / 180000.f);
    float direction_x = gradient ? sinf(angle) : 0;
    float direction_y = gradient ? -cosf(angle) : 0;
    float extent = fabsf(direction_x) * d.box.w + fabsf(direction_y) * d.box.h;
    UiColor fill = ui_color_linear(d.fill), stroke = ui_color_linear(d.stroke);
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float px = (x + .5f) / s.scale, py = (y + .5f) / s.scale;
            float outer = pixel_area(s, d, outer_shape, x, y);
            if (outer <= 0) continue;
            uint8_t *dst = s.rgba + ((size_t)y * s.width + x) * 4;
            if (shadow) {
                over(dst, fill, outer * edge_shadow(caster, px, py, d.blur));
                continue;
            }
            if (gradient) {
                float projection = (px - d.box.x - d.box.w / 2) * direction_x +
                                   (py - d.box.y - d.box.h / 2) * direction_y;
                float position = (projection / extent + .5f) * 1000;
                float t = d.size > d.border ? edge_unit((position - d.border) / (d.size - d.border)) : position >= d.size;
                float first = (1 - t) * fill.a, last = t * stroke.a;
                float alpha = first + last;
                if (alpha > 0) {
                    UiColor color = {(first * fill.r + last * stroke.r) / alpha,
                                     (first * fill.g + last * stroke.g) / alpha,
                                     (first * fill.b + last * stroke.b) / alpha, alpha};
                    if (t > 0 && t < 1) {
                        float noise = edge_noise(x + .5f, y + .5f) / 255.f;
                        color.r = edge_unit(color.r + noise * fmaxf(.0774f, 2.275f * sqrtf(color.r)));
                        color.g = edge_unit(color.g + noise * fmaxf(.0774f, 2.275f * sqrtf(color.g)));
                        color.b = edge_unit(color.b + noise * fmaxf(.0774f, 2.275f * sqrtf(color.b)));
                    }
                    over(dst, color, outer);
                }
                continue;
            }
            float inner = d.border > 0 ? fminf(outer, pixel_area(s, d, inner_shape, x, y)) : outer;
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
    int x0 = (int)fmaxf(floorf(d.clip.x * s.scale), 0);
    int y0 = (int)fmaxf(floorf(d.clip.y * s.scale), 0);
    int x1 = (int)fminf(ceilf((d.clip.x + d.clip.w) * s.scale), s.width);
    int y1 = (int)fminf(ceilf((d.clip.y + d.clip.h) * s.scale), s.height);
    if (x1 <= x0 || y1 <= y0) return true;
    size_t family_len = (size_t)d.blur;
    char *text = ui_cairo_string(d.label + family_len, d.length - family_len);
    if (!text) return false;
    cairo_surface_t *mask = cairo_image_surface_create(CAIRO_FORMAT_A8, x1 - x0, y1 - y0);
    cairo_t *ctx = cairo_create(mask);
    cairo_translate(ctx, -x0, -y0);
    cairo_scale(ctx, s.scale, s.scale);
    ui_cairo_font(ctx, d.size, (int)d.border, d.label, family_len, (int)d.radius);
    cairo_move_to(ctx, d.box.x, d.box.y);
    cairo_show_text(ctx, text);
    bool ok = cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(ctx);
    if (ok) {
        cairo_surface_flush(mask);
        const uint8_t *pixels = cairo_image_surface_get_data(mask);
        int stride = cairo_image_surface_get_stride(mask);
        UiColor color = ui_color_linear(d.fill);
        float luma = .2126f * color.r + .7152f * color.g + .0722f * color.b;
        EdgeShape clip = clip_shape(d);
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                float coverage = pixels[(y - y0) * stride + x - x0] / 255.f;
                if (coverage > 0) {
                    float area = pixel_area(s, d, clip, x, y);
                    over(s.rgba + ((size_t)y * s.width + x) * 4, color,
                         area * edge_glyph(coverage, luma, d.size * s.scale));
                }
            }
        }
    }
    cairo_surface_destroy(mask);
    free(text);
    return ok;
}

static cairo_surface_t *decode_image(const char *path, int max_width, int max_height) {
    pthread_once(&pixbuf_once, load_pixbuf);
    UiPixbufApi pb = pixbuf;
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

bool ui_cairo_path(cairo_t *ctx, UiDraw draw) {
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

static void *svg_begin(uint32_t *pixels, int w, int h) {
    cairo_surface_t *image = cairo_image_surface_create_for_data((unsigned char *)pixels, CAIRO_FORMAT_ARGB32,
                                                                 w, h, w * 4);
    cairo_t *ctx = cairo_create(image);
    cairo_surface_destroy(image);
    if (cairo_status(ctx) == CAIRO_STATUS_SUCCESS) return ctx;
    cairo_destroy(ctx);
    return NULL;
}

static bool svg_draw(void *canvas, SvgMatrix transform, const SvgSegment *path, size_t count, SvgStyle style) {
    cairo_t *ctx = canvas;
    cairo_matrix_t matrix = {transform.a, transform.b, transform.c, transform.d, transform.x, transform.y};
    cairo_save(ctx);
    cairo_set_matrix(ctx, &matrix);
    for (size_t i = 0; i < count; i++) path_op(ctx, path[i].op, path[i].p);
    UiColor fill = ui_color(style.fill), stroke = ui_color(style.stroke);
    if (fill.a > 0) {
        cairo_set_fill_rule(ctx, style.even_odd ? CAIRO_FILL_RULE_EVEN_ODD : CAIRO_FILL_RULE_WINDING);
        cairo_set_source_rgba(ctx, fill.r, fill.g, fill.b, fill.a);
        cairo_fill_preserve(ctx);
    }
    if (stroke.a > 0 && style.width > 0) {
        cairo_set_source_rgba(ctx, stroke.r, stroke.g, stroke.b, stroke.a);
        cairo_set_line_width(ctx, style.width);
        cairo_set_line_cap(ctx, (cairo_line_cap_t)style.cap);
        cairo_set_line_join(ctx, (cairo_line_join_t)style.join);
        cairo_set_miter_limit(ctx, style.miter_limit);
        cairo_stroke(ctx);
    } else {
        cairo_new_path(ctx);
    }
    cairo_restore(ctx);
    return cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
}

static void svg_end(void *canvas) {
    cairo_t *ctx = canvas;
    cairo_surface_flush(cairo_get_target(ctx));
    cairo_destroy(ctx);
}

const SvgBackend ui_svg_backend = {svg_begin, svg_draw, svg_end};

static cairo_user_data_key_t svg_image_key;

static void release_svg(void *image) {
    ui_svg_release(image);
}

cairo_surface_t *ui_cairo_asset(UiDraw d, int scale) {
    if (d.kind == UI_RGBA_IMAGE) return raw_image(d);
    if (d.kind == UI_IMAGE) {
        char *path = ui_copy_path(d);
        if (!path) return NULL;
        int w = (int)fminf(4096, ceilf(d.box.w * scale));
        int h = (int)fminf(4096, ceilf(d.box.h * scale));
        if (d.size == UI_IMAGE_SCALE_DOWN) w = h = -1;
        cairo_surface_t *image = decode_image(path, w, h);
        free(path);
        return image;
    }
    SvgImage *svg = ui_svg_image(d, scale, &ui_svg_backend);
    if (!svg) return NULL;
    int w = ui_svg_width(svg), h = ui_svg_height(svg);
    cairo_surface_t *image = cairo_image_surface_create_for_data((unsigned char *)ui_svg_pixels(svg),
                                                                 CAIRO_FORMAT_ARGB32, w, h, w * 4);
    if (cairo_surface_set_user_data(image, &svg_image_key, svg, release_svg) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(image);
        ui_svg_release(svg);
        return NULL;
    }
    return image;
}

static void asset(Surface s, UiDraw d) {
    if (d.box.w <= 0 || d.box.h <= 0 || d.clip.w <= 0 || d.clip.h <= 0) return;
    bool repeat = d.kind == UI_RGBA_IMAGE && d.size == UI_IMAGE_REPEAT;
    bool svg = d.kind == UI_SVG || d.kind == UI_SVG_PATH;
    cairo_surface_t *image = d.kind == UI_PATH ? NULL : ui_cairo_asset(d, s.scale);
    if (d.kind != UI_PATH && (!image || cairo_surface_status(image) != CAIRO_STATUS_SUCCESS)) {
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
        bool drawn = true;
        if (d.kind == UI_PATH) {
            drawn = ui_cairo_path(ctx, d);
        } else {
            double w = cairo_image_surface_get_width(image), h = cairo_image_surface_get_height(image);
            UiRect fit = repeat ? (UiRect){d.box.x, d.box.y, w, h} :
                         svg ? d.box : ui_fit_image(d.box, w, h, (int)d.size);
            cairo_translate(ctx, fit.x, fit.y);
            cairo_scale(ctx, fit.w / w, fit.h / h);
            cairo_set_source_surface(ctx, image, 0, 0);
            cairo_pattern_t *pattern = cairo_get_source(ctx);
            if (repeat) {
                cairo_pattern_set_extend(pattern, CAIRO_EXTEND_REPEAT);
                cairo_pattern_set_filter(pattern, CAIRO_FILTER_NEAREST);
                cairo_paint(ctx);
            } else {
                cairo_pattern_set_extend(pattern, CAIRO_EXTEND_PAD);
                cairo_rectangle(ctx, 0, 0, w, h);
                cairo_fill(ctx);
            }
        }
        drawn = drawn && cairo_status(ctx) == CAIRO_STATUS_SUCCESS;
        cairo_destroy(ctx);
        if (drawn) {
            cairo_surface_flush(layer);
            unsigned char *pixels = cairo_image_surface_get_data(layer);
            int stride = cairo_image_surface_get_stride(layer);
            float opacity = ui_asset_opacity(d);
            float radius = d.kind == UI_PATH ? 0 : d.blur;
            EdgeShape bounds = edge_packed(d.box.x, d.box.y, d.box.w, d.box.h, radius, d.curve);
            for (int y = y0; y < y1; y++) {
                const uint32_t *row = (const uint32_t *)(pixels + (y - y0) * stride);
                for (int x = x0; x < x1; x++) {
                    uint32_t p = row[x - x0];
                    unsigned alpha = p >> 24;
                    if (alpha) {
                        UiColor c = {ui_srgb_decode((float)((p >> 16) & 255) / alpha),
                                     ui_srgb_decode((float)((p >> 8) & 255) / alpha),
                                     ui_srgb_decode((float)(p & 255) / alpha), alpha / 255.f * opacity};
                        over(s.rgba + ((size_t)y * s.width + x) * 4, c, pixel_area(s, d, bounds, x, y));
                    }
                }
            }
        }
        cairo_surface_destroy(layer);
    }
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

bool ui_software_capture(const char *path, int width, int height, int scale, const UiDraw *draws, size_t count) {
    Surface s = {.width = width * scale, .height = height * scale, .scale = scale};
    const size_t pixels = (size_t)s.width * s.height;
    s.rgba = calloc(pixels, 4);
    if (!s.rgba) return false;
    bool ok = ui_rasterize(s.rgba, s.width, s.height, scale, draws, count);
    for (size_t i = 0; ok && i < pixels; i++) ui_straight_pixel(s.rgba + 4 * i);
    if (ok) ok = ui_png(path, s.width, s.height, s.rgba, (size_t)s.width * 4);
    free(s.rgba);
    return ok;
}
