#ifndef INSTAR_UI_COLOR_H
#define INSTAR_UI_COLOR_H

#include <math.h>
#include "ui.h"

static inline float ui_srgb_decode(float value) {
    return value <= 0.04045f ? value / 12.92f : powf((value + 0.055f) / 1.055f, 2.4f);
}

static inline float ui_srgb_encode(float value) {
    return value <= 0.0031308f ? 12.92f * value : 1.055f * powf(value, 1.f / 2.4f) - 0.055f;
}

static inline UiColor ui_color_linear(uint32_t rgba) {
    UiColor c = ui_color(rgba);
    return (UiColor){ui_srgb_decode(c.r), ui_srgb_decode(c.g), ui_srgb_decode(c.b), c.a};
}

static inline uint8_t ui_srgb_byte(float linear) {
    return (uint8_t)lroundf(255.f * ui_srgb_encode(fminf(1.f, fmaxf(0.f, linear))));
}

// Convert encoded premultiplication (Cairo/CoreGraphics) to sRGB-encoded
// linear premultiplication, so GPU texture filtering and blending stay linear.
static inline void ui_linearize_pixel(uint8_t *pixel) {
    unsigned alpha = pixel[3];
    if (alpha && alpha < 255) {
        for (int c = 0; c < 3; c++)
            pixel[c] = ui_srgb_byte(ui_srgb_decode(fminf(1.f, (float)pixel[c] / alpha)) * (alpha / 255.f));
    }
}

static inline void ui_straight_pixel(uint8_t *pixel) {
    unsigned alpha = pixel[3];
    if (alpha && alpha < 255) {
        for (int c = 0; c < 3; c++)
            pixel[c] = ui_srgb_byte(ui_srgb_decode(pixel[c] / 255.f) * (255.f / alpha));
    }
}

#endif
