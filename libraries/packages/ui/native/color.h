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

// Cairo and Core Graphics supply encoded, premultiplied asset pixels. Filter
// those pixels first, then decode the straight color for linear source-over.
static inline UiColor ui_asset_color(uint32_t argb, float opacity) {
    unsigned alpha = argb >> 24;
    if (!alpha) return (UiColor){0};
    return (UiColor){
        ui_srgb_decode(fminf(1.f, (float)((argb >> 16) & 255) / alpha)),
        ui_srgb_decode(fminf(1.f, (float)((argb >> 8) & 255) / alpha)),
        ui_srgb_decode(fminf(1.f, (float)(argb & 255) / alpha)),
        alpha / 255.f * opacity
    };
}

static inline void ui_straight_pixel(uint8_t *pixel) {
    unsigned alpha = pixel[3];
    if (alpha && alpha < 255) {
        for (int c = 0; c < 3; c++)
            pixel[c] = ui_srgb_byte(ui_srgb_decode(pixel[c] / 255.f) * (255.f / alpha));
    }
}

#endif
