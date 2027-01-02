#version 450
#extension GL_GOOGLE_include_directive : require
layout(set = 0, binding = 0) uniform sampler2D atlas;
layout(set = 0, binding = 1) uniform sampler2D asset;
layout(set = 1, binding = 0, std430) readonly buffer ClipTable { vec4 words[]; } table;
layout(push_constant) uniform Screen { vec2 size; float scale; int clip_base; } screen;
layout(location = 0) in vec2 point;
layout(location = 1) in vec2 uv;
layout(location = 2) flat in vec4 box;
layout(location = 3) flat in vec4 clip;
layout(location = 4) flat in vec4 ink;
layout(location = 5) flat in vec4 border;
layout(location = 6) flat in vec4 flags;
layout(location = 7) flat in float gradient_end;
layout(location = 8) flat in vec4 geometry;
layout(location = 0) out vec4 pixel;

#define EDGE_SHADER
#define EDGE_INLINE
#define EDGE_MIN min
#define EDGE_MAX max
#define EDGE_ABS abs
#define EDGE_SQRT sqrt
#define EDGE_EXP exp
#define EDGE_FLOOR floor
#define int_cast(x) int(x)
#define float_cast(x) float(x)
#define EDGE_TABLE
#define EDGE_PASS
#define EDGE_BOX(i) table.words[screen.clip_base + 2 * (i)]
#define EDGE_CURVE(i) table.words[screen.clip_base + 2 * (i) + 1]
#define EDGE_CLIP(i) edge_shape(EDGE_BOX(i).x, EDGE_BOX(i).y, EDGE_BOX(i).z, EDGE_BOX(i).w, EDGE_CURVE(i).x, EDGE_CURVE(i).y, EDGE_CURVE(i).z)
#include "edge_math.h"

void main() {
    float half_pixel = 0.5 / screen.scale;
    vec2 lo = max(point - half_pixel, clip.xy);
    vec2 hi = min(point + half_pixel, clip.xy + clip.zw);
    if (any(greaterThanEqual(lo, hi))) discard;
    int first = int(geometry.x), end = int(geometry.y);
    float kind = flags.x;
    float radius = kind == 2 ? 0 : flags.y;
    EdgeShape shape = edge_packed(box.x, box.y, box.z, box.w, radius, geometry.z);
    if (kind == 1 || kind == 2)
        shape = edge_shape(clip.x, clip.y, clip.z, clip.w, 0, 0, 0);
    float scale2 = screen.scale * screen.scale;
    float outer = edge_unit(edge_area(shape, lo.x, lo.y, hi.x, hi.y, first, end) * scale2);
    if (outer <= 0) discard;

    vec4 fill = vec4(ink.rgb * ink.a, ink.a);
    if (kind == 2) {
        float luma = dot(ink.rgb, vec3(0.2126, 0.7152, 0.0722));
        pixel = fill * (outer * edge_glyph(texture(atlas, uv).r, luma, geometry.w * screen.scale));
        return;
    }
    if (kind >= 3 && kind <= 7) {
        if (flags.w == 2 && (any(lessThan(uv, vec2(0))) || any(greaterThan(uv, vec2(1))))) discard;
        vec4 image = texture(asset, uv);
        if (image.a <= 0) discard;
        vec3 encoded = clamp(image.rgb / image.a, 0, 1);
        vec3 linear = mix(encoded / 12.92, pow((encoded + 0.055) / 1.055, vec3(2.4)),
                          greaterThan(encoded, vec3(0.04045)));
        pixel = vec4(linear * image.a, image.a) * (flags.z * outer);
        return;
    }
    if (kind == 1) {
        EdgeShape caster = edge_packed(box.x, box.y, box.z, box.w, radius, geometry.z);
        pixel = fill * (outer * edge_shadow(caster, point.x, point.y, flags.w));
        return;
    }
    vec4 stroke = vec4(border.rgb * border.a, border.a);
    if (kind == 8) {
        float angle = flags.w * (3.14159265 / 180000);
        vec2 direction = vec2(sin(angle), -cos(angle));
        float projection = dot(point - box.xy - box.zw / 2, direction);
        float position = 1000 * (projection / dot(box.zw, abs(direction)) + 0.5);
        float t = gradient_end > flags.z ? edge_unit((position - flags.z) / (gradient_end - flags.z))
                                         : float(position >= gradient_end);
        vec4 color = mix(fill, stroke, t);
        if (t > 0 && t < 1 && color.a > 0) {
            float noise = edge_noise(gl_FragCoord.x, gl_FragCoord.y) / 255;
            vec3 slope = max(vec3(0.0774), 2.275 * sqrt(color.rgb / color.a));
            color.rgb = clamp(color.rgb + noise * color.a * slope, vec3(0), vec3(color.a));
        }
        pixel = color * outer;
        return;
    }
    if (flags.z <= 0) {
        pixel = fill * outer;
        return;
    }
    float inner = edge_area(edge_inset(shape, flags.z), lo.x, lo.y, hi.x, hi.y, first, end) * scale2;
    inner = clamp(inner, 0, outer);
    pixel = fill * inner + stroke * (outer - inner);
}
