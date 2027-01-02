#include <metal_stdlib>
using namespace metal;

struct Clip { float4 box, corners; };
#define EDGE_SHADER
#define EDGE_INLINE static inline
#define EDGE_MIN min
#define EDGE_MAX max
#define EDGE_ABS abs
#define EDGE_SQRT sqrt
#define EDGE_EXP exp
#define EDGE_FLOOR floor
#define int_cast(x) int(x)
#define float_cast(x) float(x)
#define EDGE_TABLE , const device Clip *table
#define EDGE_PASS , table
#define EDGE_CLIP(i) edge_shape(table[i].box.x, table[i].box.y, table[i].box.z, table[i].box.w, table[i].corners.x, table[i].corners.y, table[i].corners.z)
#include "edge_math.h"

struct Instance { float4 box, clip, fill, stroke, uv, flags, geometry; };
struct Out { float4 position [[position]]; float2 point; float2 uv; uint id [[flat]]; };

vertex Out ui_vertex(uint corner_id [[vertex_id]], uint id [[instance_id]],
                     const device Instance *items [[buffer(0)]], constant float3 &screen [[buffer(1)]]) {
    const float2 corners[] = {float2(0,0),float2(1,0),float2(0,1),float2(1,1)};
    Instance item = items[id];
    float2 corner = corners[corner_id];
    float half_pixel = 0.5f / screen.z;
    float spread = item.flags.x == 1 ? item.flags.w * (4.0f / 3.0f) : (item.flags.x == 2 ? 0 : half_pixel);
    float2 lo = max(item.box.xy - spread, item.clip.xy - half_pixel);
    float2 hi = min(item.box.xy + item.box.zw + spread, item.clip.xy + item.clip.zw + half_pixel);
    float2 p = mix(lo, max(lo, hi), corner);
    float2 uv = item.uv.xy + (p - item.box.xy) / item.box.zw * item.uv.zw;
    return {float4(p / screen.xy * float2(2,-2) + float2(-1,1),0,1), p, uv, id};
}

fragment float4 ui_fragment(Out in [[stage_in]], const device Instance *items [[buffer(0)]],
                            constant float3 &screen [[buffer(1)]], const device Clip *table [[buffer(2)]],
                            texture2d<float> atlas [[texture(0)]], texture2d<float> asset [[texture(1)]]) {
    Instance item = items[in.id];
    float half_pixel = 0.5f / screen.z;
    float2 lo = max(in.point - half_pixel, item.clip.xy);
    float2 hi = min(in.point + half_pixel, item.clip.xy + item.clip.zw);
    if (any(lo >= hi)) discard_fragment();
    int first = int(item.geometry.x), end = int(item.geometry.y);
    float kind = item.flags.x;
    float radius = kind == 1 || kind == 0 || kind == 8 || (kind >= 3 && kind <= 7) ? item.flags.y : 0;
    EdgeShape shape = edge_packed(item.box.x, item.box.y, item.box.z, item.box.w, radius, item.geometry.z);
    if (kind == 1 || kind == 2)
        shape = edge_shape(item.clip.x, item.clip.y, item.clip.z, item.clip.w, 0, 0, 0);
    float scale2 = screen.z * screen.z;
    float outer = edge_unit(edge_area(shape, lo.x, lo.y, hi.x, hi.y, first, end, table) * scale2);
    if (outer <= 0) discard_fragment();

    float4 fill = float4(item.fill.rgb * item.fill.a, item.fill.a);
    if (kind == 2) {
        constexpr sampler lookup(coord::normalized, address::clamp_to_edge, filter::linear);
        float luma = dot(item.fill.rgb, float3(0.2126f, 0.7152f, 0.0722f));
        return fill * (outer * edge_glyph(atlas.sample(lookup, in.uv).r, luma, item.geometry.w * screen.z));
    }
    if (kind >= 3 && kind <= 7) {
        constexpr sampler lookup(coord::normalized, address::clamp_to_edge, filter::linear);
        constexpr sampler tile(coord::normalized, address::repeat, filter::nearest);
        if (item.flags.w == 2 && (any(in.uv < 0) || any(in.uv > 1))) discard_fragment();
        return (item.flags.w == 1 ? asset.sample(tile, in.uv) : asset.sample(lookup, in.uv)) *
            (outer * item.flags.z);
    }
    if (kind == 1) {
        EdgeShape caster = edge_packed(item.box.x, item.box.y, item.box.z, item.box.w, radius, item.geometry.z);
        return fill * (outer * edge_shadow(caster, in.point.x, in.point.y, item.flags.w));
    }
    float4 stroke = float4(item.stroke.rgb * item.stroke.a, item.stroke.a);
    if (kind == 8) {
        float angle = item.flags.w * (3.14159265f / 180000.0f);
        float2 direction = float2(sin(angle), -cos(angle));
        float projection = dot(in.point - item.box.xy - item.box.zw / 2, direction);
        float position = 1000.0f * (projection / dot(item.box.zw, abs(direction)) + 0.5f);
        float start = item.flags.z, stop = item.uv.x;
        float t = stop > start ? saturate((position - start) / (stop - start)) : float(position >= stop);
        float4 color = mix(fill, stroke, t);
        if (t > 0 && t < 1 && color.a > 0) {
            float noise = edge_noise(in.position.x, in.position.y) / 255.0f;
            float3 slope = max(0.0774f, 2.275f * sqrt(color.rgb / color.a));
            color.rgb = clamp(color.rgb + noise * color.a * slope, 0.0f, color.a);
        }
        return color * outer;
    }
    if (item.flags.z <= 0) return fill * outer;
    float inner = edge_area(edge_inset(shape, item.flags.z), lo.x, lo.y, hi.x, hi.y, first, end, table) * scale2;
    inner = clamp(inner, 0.0f, outer);
    return fill * inner + stroke * (outer - inner);
}
