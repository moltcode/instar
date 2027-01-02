#version 450
layout(location = 0) in vec4 box;
layout(location = 1) in vec4 clip;
layout(location = 2) in vec4 fill;
layout(location = 3) in vec4 stroke;
layout(location = 4) in vec4 uv;
layout(location = 5) in vec4 flags;
layout(location = 6) in vec4 geometry;
layout(push_constant) uniform Screen { vec2 size; float scale; int clip_base; } screen;
layout(location = 0) out vec2 point;
layout(location = 1) out vec2 sample_uv;
layout(location = 2) flat out vec4 item_box;
layout(location = 3) flat out vec4 item_clip;
layout(location = 4) flat out vec4 item_fill;
layout(location = 5) flat out vec4 item_stroke;
layout(location = 6) flat out vec4 item_flags;
layout(location = 7) flat out float gradient_end;
layout(location = 8) flat out vec4 item_geometry;

void main() {
    vec2 corner = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    float half_pixel = 0.5 / screen.scale;
    float spread = flags.x == 1 ? flags.w * (4.0 / 3.0) : (flags.x == 2 ? 0 : half_pixel);
    vec2 lo = max(box.xy - spread, clip.xy - half_pixel);
    vec2 hi = min(box.xy + box.zw + spread, clip.xy + clip.zw + half_pixel);
    point = mix(lo, max(lo, hi), corner);
    gl_Position = vec4(point * 2 / screen.size - 1, 0, 1);
    sample_uv = uv.xy + (point - box.xy) / box.zw * uv.zw;
    item_box = box;
    item_clip = clip;
    item_fill = fill;
    item_stroke = stroke;
    item_flags = flags;
    gradient_end = uv.x;
    item_geometry = geometry;
}
