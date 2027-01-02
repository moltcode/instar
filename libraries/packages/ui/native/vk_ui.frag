#version 450
layout(set = 0, binding = 0) uniform sampler2D atlas;
layout(set = 0, binding = 1) uniform sampler2D asset;
layout(push_constant) uniform Screen { vec2 size; float scale; } screen;
layout(location = 0) in vec2 point;
layout(location = 1) in vec2 uv;
layout(location = 2) flat in vec4 box;
layout(location = 3) flat in vec4 clip;
layout(location = 4) flat in vec4 ink;
layout(location = 5) flat in vec4 border;
layout(location = 6) flat in vec4 flags;
layout(location = 7) flat in float gradient_end;
layout(location = 0) out vec4 pixel;

float edge_distance(float radius) {
    vec2 q = abs(point - box.xy - box.zw / 2) - box.zw / 2 + radius;
    return length(max(q, 0)) + min(max(q.x, q.y), 0) - radius;
}

void main() {
    if (any(lessThan(point, clip.xy)) || any(greaterThanEqual(point, clip.xy + clip.zw))) discard;
    vec4 fill = vec4(ink.rgb * ink.a, ink.a);
    float radius = min(flags.y, min(box.z, box.w) / 2);
    if (flags.x == 2) {
        pixel = fill * texture(atlas, uv).r;
        return;
    }
    if (flags.x >= 3 && flags.x <= 7) {
        if (flags.w == 2 && (any(lessThan(uv, vec2(0))) || any(greaterThan(uv, vec2(1))))) discard;
        float coverage = radius > 0 ? clamp(0.5 - edge_distance(radius) * screen.scale, 0, 1) : 1;
        pixel = texture(asset, uv) * (flags.z * coverage);
        return;
    }
    if (flags.y < 0) {
        int packed = int(-1 - flags.y);
        radius = point.y < box.y + box.w / 2 ? packed % 1000 : packed / 1000;
    }
    float edge = edge_distance(radius);
    if (flags.x == 1) {
        pixel = fill * (flags.w > 0 ? 1 - smoothstep(0, flags.w, edge) : float(edge <= 0));
        return;
    }
    float outer = clamp(0.5 - edge * screen.scale, 0, 1);
    vec4 stroke = vec4(border.rgb * border.a, border.a);
    if (flags.x == 8) {
        float angle = flags.w * (3.14159265 / 180000);
        vec2 direction = vec2(sin(angle), -cos(angle));
        float position = 1000 * (dot(point - box.xy - box.zw / 2, direction) /
                                 dot(box.zw, abs(direction)) + 0.5);
        float t = gradient_end > flags.z ? clamp((position - flags.z) / (gradient_end - flags.z), 0, 1)
                                         : float(position >= gradient_end);
        pixel = mix(fill, stroke, t) * outer;
        return;
    }
    float inner = clamp(0.5 - (edge + flags.z) * screen.scale, 0, 1);
    pixel = fill * inner + stroke * (outer - inner);
}
