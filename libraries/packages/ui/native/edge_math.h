// Shared scalar kernel. The shader frontends supply their math and clip-table adapters.
#ifndef EDGE_INLINE
#include <math.h>
#include "ui.h"
#define EDGE_INLINE static inline
#define EDGE_MIN fminf
#define EDGE_MAX fmaxf
#define EDGE_ABS fabsf
#define EDGE_SQRT sqrtf
#define EDGE_EXP expf
#define EDGE_FLOOR floorf
#define int_cast(x) ((int)(x))
#define float_cast(x) ((float)(x))
#define EDGE_TABLE , const UiRoundedClip *table
#define EDGE_PASS , table
#define EDGE_CLIP(i) edge_shape(table[i].box.x, table[i].box.y, table[i].box.w, table[i].box.h, \
                                table[i].top, table[i].bottom, table[i].curve)
#endif

struct EdgeShape {
    float left, top, right, bottom;
    float upper, lower, curve;
};
struct EdgeSpan { float lo, hi; };
#ifndef EDGE_SHADER
typedef struct EdgeShape EdgeShape;
typedef struct EdgeSpan EdgeSpan;
#endif

EDGE_INLINE float edge_unit(float x) {
    return EDGE_MIN(1.0f, EDGE_MAX(0.0f, x));
}

EDGE_INLINE EdgeShape edge_shape(float x, float y, float w, float h,
                                 float upper, float lower, float curve) {
    float limit = EDGE_MAX(0.0f, 0.5f * EDGE_MIN(w, h));
    EdgeShape shape;
    shape.left = x;
    shape.top = y;
    shape.right = x + w;
    shape.bottom = y + h;
    shape.upper = EDGE_MIN(upper, limit);
    shape.lower = EDGE_MIN(lower, limit);
    shape.curve = curve;
    return shape;
}

EDGE_INLINE EdgeShape edge_packed(float x, float y, float w, float h, float radius, float curve) {
    int packed = int_cast(-1.0f - radius);
    float top = radius < 0.0f ? float_cast(packed % 1000) : radius;
    float bottom = radius < 0.0f ? float_cast(packed / 1000) : radius;
    return edge_shape(x, y, w, h, top, bottom, curve);
}

EDGE_INLINE EdgeShape edge_inset(EdgeShape shape, float width) {
    return edge_shape(shape.left + width, shape.top + width,
                      shape.right - shape.left - 2.0f * width,
                      shape.bottom - shape.top - 2.0f * width,
                      EDGE_MAX(0.0f, shape.upper - width), EDGE_MAX(0.0f, shape.lower - width), shape.curve);
}

EDGE_INLINE EdgeSpan edge_span(float lo, float hi) {
    EdgeSpan span;
    span.lo = lo;
    span.hi = hi;
    return span;
}

EDGE_INLINE float edge_length(EdgeSpan span) {
    return EDGE_MAX(0.0f, span.hi - span.lo);
}

EDGE_INLINE EdgeSpan edge_intersect(EdgeSpan a, EdgeSpan b) {
    return edge_span(EDGE_MAX(a.lo, b.lo), EDGE_MIN(a.hi, b.hi));
}

// Intersect the lifted plane (1-k)(u²+v²) + k(u⁴+v⁴) = 1
// with a fixed u. Solve for v² with the rationalized quadratic root.
EDGE_INLINE float edge_ordinate(float u, float k) {
    float s = u * u;
    float remaining = (1.0f - s) * (1.0f + k * s);
    if (k == 0.0f) return EDGE_SQRT(remaining);
    if (k == 1.0f) return EDGE_SQRT(EDGE_SQRT(remaining));
    float linear = 1.0f - k;
    return EDGE_SQRT(2.0f * remaining / (linear + EDGE_SQRT(linear * linear + 4.0f * k * remaining)));
}

EDGE_INLINE float edge_indent(float distance, float radius, float curve) {
    if (distance >= radius) return 0.0f;
    float u = edge_unit(1.0f - distance / radius);
    return radius * (1.0f - edge_ordinate(u, curve));
}

EDGE_INLINE EdgeSpan edge_column(EdgeShape s, float x) {
    float distance = EDGE_MIN(x - s.left, s.right - x);
    return edge_span(s.top + edge_indent(distance, s.upper, s.curve),
                     s.bottom - edge_indent(distance, s.lower, s.curve));
}

EDGE_INLINE float edge_row_inset(EdgeShape s, float y) {
    return edge_indent(y - s.top, s.upper, s.curve) + edge_indent(s.bottom - y, s.lower, s.curve);
}

EDGE_INLINE bool edge_corner_contains(float side, float vertical, float r, float k) {
    if (vertical >= r || side >= r) return true;
    float u = (r - side) / r, v = (r - vertical) / r;
    float x = u * u, y = v * v;
    return (1.0f - k) * (x + y) + k * (x * x + y * y) <= 1.0f;
}

EDGE_INLINE bool edge_covers(EdgeShape s, EdgeSpan x, EdgeSpan y) {
    float side = EDGE_MIN(x.lo - s.left, s.right - x.hi);
    float above = y.lo - s.top, below = s.bottom - y.hi;
    return side >= 0.0f && above >= 0.0f && below >= 0.0f &&
        edge_corner_contains(side, above, s.upper, s.curve) &&
        edge_corner_contains(side, below, s.lower, s.curve);
}

EDGE_INLINE float edge_height(EdgeShape shape, EdgeSpan y, float x, int first, int end EDGE_TABLE) {
    EdgeSpan column = edge_intersect(y, edge_column(shape, x));
    for (int i = first; i < end; ++i)
        column = edge_intersect(column, edge_column(EDGE_CLIP(i), x));
    return edge_length(column);
}

// Four-point Gauss-Legendre in t, using x = a + (b-a)t⁴. The quartic
// substitution regularizes both the square-root and fourth-root endpoints.
EDGE_INLINE float edge_tail(EdgeShape shape, EdgeSpan y, float start, float width,
                            int first, int end EDGE_TABLE) {
    if (width == 0.0f) return 0.0f;
    float sum = 0.0f;
    sum += 0.000232865f * edge_height(shape, y, start + width * 0.000023240f, first, end EDGE_PASS);
    sum += 0.046876320f * edge_height(shape, y, start + width * 0.011860573f, first, end EDGE_PASS);
    sum += 0.392265618f * edge_height(shape, y, start + width * 0.201499807f, first, end EDGE_PASS);
    sum += 0.560625197f * edge_height(shape, y, start + width * 0.749881686f, first, end EDGE_PASS);
    return EDGE_ABS(width) * sum;
}

EDGE_INLINE float edge_area(EdgeShape shape, float l, float t, float r, float b,
                            int first, int end EDGE_TABLE) {
    EdgeSpan x = edge_span(EDGE_MAX(l, shape.left), EDGE_MIN(r, shape.right));
    EdgeSpan y = edge_span(EDGE_MAX(t, shape.top), EDGE_MIN(b, shape.bottom));
    for (int i = first; i < end; ++i) {
        EdgeShape clip = EDGE_CLIP(i);
        x = edge_intersect(x, edge_span(clip.left, clip.right));
        y = edge_intersect(y, edge_span(clip.top, clip.bottom));
    }
    if (x.lo >= x.hi || y.lo >= y.hi) return 0.0f;
    if (first == end && edge_covers(shape, x, y)) return edge_length(x) * edge_length(y);

    // The closest row bounds all covered columns. The two extreme rows
    // bound the columns that cover the entire interval.
    EdgeSpan support = x, full = x;
    for (int i = first - 1; i < end; ++i) {
        EdgeShape s = i < first ? shape : EDGE_CLIP(i);
        if (edge_covers(s, x, y)) continue;
        float middle = (s.top + s.bottom) * 0.5f;
        float near = edge_row_inset(s, EDGE_MIN(y.hi, EDGE_MAX(y.lo, middle)));
        float far = EDGE_MAX(edge_row_inset(s, y.lo), edge_row_inset(s, y.hi));
        support = edge_intersect(support, edge_span(s.left + near, s.right - near));
        full = edge_intersect(full, edge_span(s.left + far, s.right - far));
    }
    if (support.lo >= support.hi) return 0.0f;
    if (full.lo > full.hi) {
        float middle = EDGE_MIN(support.hi, EDGE_MAX(support.lo, (full.lo + full.hi) * 0.5f));
        full = edge_span(middle, middle);
    }
    return edge_length(full) * edge_length(y)
        + edge_tail(shape, y, support.lo, full.lo - support.lo, first, end EDGE_PASS)
        + edge_tail(shape, y, support.hi, full.hi - support.hi, first, end EDGE_PASS);
}

EDGE_INLINE float edge_cdf(float x) {
    // Normal CDF via a rational erf approximation with max erf error 1.5e-7.
    float u = EDGE_ABS(x) * 0.70710678119f;
    float p = 1.0f / (1.0f + 0.3275911f * u);
    float tail = (((((1.061405429f * p - 1.453152027f) * p) + 1.421413741f) * p
                 - 0.284496736f) * p + 0.254829592f) * p * EDGE_EXP(-u * u) * 0.5f;
    return x < 0.0f ? tail : 1.0f - tail;
}

EDGE_INLINE float edge_gaussian_column(EdgeShape shape, float x, float center_x, float y, float sigma) {
    EdgeSpan column = edge_column(shape, x);
    float u = (x - center_x) / sigma;
    return (edge_cdf((column.hi - y) / sigma) - edge_cdf((column.lo - y) / sigma))
        * 0.3989422804f * EDGE_EXP(-0.5f * u * u) / sigma;
}

EDGE_INLINE float edge_gaussian_strip(EdgeShape shape, float lo, float hi, float x, float y, float sigma) {
    float half_width = (hi - lo) * 0.5f;
    if (half_width <= 0.0f) return 0.0f;
    float mid = (hi + lo) * 0.5f;
    float a = 0.3399810436f * half_width, b = 0.8611363116f * half_width;
    return half_width * (0.6521451549f * (edge_gaussian_column(shape, mid - a, x, y, sigma) +
        edge_gaussian_column(shape, mid + a, x, y, sigma)) +
        0.3478548451f * (edge_gaussian_column(shape, mid - b, x, y, sigma) +
        edge_gaussian_column(shape, mid + b, x, y, sigma)));
}

EDGE_INLINE float edge_gaussian_corner(EdgeShape s, float lo, float hi, float x, float y, float sigma) {
    float radius = EDGE_MAX(s.upper, s.lower);
    if (radius <= 6.0f * sigma || hi - lo <= 3.0f * sigma)
        return edge_gaussian_strip(s, lo, hi, x, y, sigma);
    float mid = (lo + hi) * 0.5f;
    return edge_gaussian_strip(s, lo, mid, x, y, sigma) + edge_gaussian_strip(s, mid, hi, x, y, sigma);
}

EDGE_INLINE float edge_shadow(EdgeShape s, float x, float y, float blur) {
    if (blur <= 0.0f) return edge_covers(s, edge_span(x, x), edge_span(y, y)) ? 1.0f : 0.0f;
    float sigma = blur / 3.0f;
    float spread = 4.0f * sigma;
    float lo = EDGE_MAX(s.left, x - spread), hi = EDGE_MIN(s.right, x + spread);
    if (lo >= hi) return 0.0f;
    float radius = EDGE_MAX(s.upper, s.lower);
    float vertical = edge_cdf((s.bottom - y) / sigma) - edge_cdf((s.top - y) / sigma);
    if (radius == 0.0f || (lo >= s.left + radius && hi <= s.right - radius) ||
        (y >= s.top + s.upper + spread && y <= s.bottom - s.lower - spread))
        return vertical * (edge_cdf((s.right - x) / sigma) - edge_cdf((s.left - x) / sigma));
    float middle_l = EDGE_MAX(lo, s.left + radius), middle_r = EDGE_MIN(hi, s.right - radius);
    float middle = middle_r > middle_l
        ? vertical * (edge_cdf((middle_r - x) / sigma) - edge_cdf((middle_l - x) / sigma)) : 0.0f;
    return edge_unit(middle
        + edge_gaussian_corner(s, lo, EDGE_MIN(hi, s.left + radius), x, y, sigma)
        + edge_gaussian_corner(s, EDGE_MAX(lo, s.right - radius), hi, x, y, sigma));
}

EDGE_INLINE float edge_fract(float x) { return x - EDGE_FLOOR(x); }

EDGE_INLINE float edge_noise(float x, float y) {
    return edge_fract(52.9829189f * edge_fract(0.06711056f * x + 0.00583715f * y)) - 0.5f;
}

EDGE_INLINE float edge_glyph(float coverage, float luminance, float size) {
    float dark = (1.0f - luminance) * edge_unit((18.0f - size) / 9.0f);
    return coverage + 0.45f * dark * coverage * (1.0f - coverage);
}
