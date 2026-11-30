#version 450
// Synthetic stand-in, sized like the draw-weighted Stickman vertex shaders: ~14 multiplies, ~9 adds, a square root,
// most arithmetic NoContraction (`precise`), as Unity's shaders arrive.
layout(set = 0, binding = 0) uniform Draw { vec4 place; vec4 depth_spin; vec4 tint; vec4 extra; } d;
layout(location = 0) out vec4 uv;
layout(location = 1) out vec3 normal;
layout(location = 2) out vec4 colour;
void main() {
    int quad = gl_VertexIndex / 6, corner = gl_VertexIndex % 6;
    const ivec2 off[6] = ivec2[](ivec2(0,0), ivec2(1,0), ivec2(0,1), ivec2(0,1), ivec2(1,0), ivec2(1,1));
    precise vec2 g = (vec2(quad % 12, quad / 12) + vec2(off[corner])) / 12.0;
    precise vec4 p = vec4((g - 0.5) * d.place.xy + d.place.zw, d.depth_spin.x, 1.0);
    precise float s = 0.002 * d.depth_spin.y;
    precise vec2 q = vec2(p.x + s * p.y, p.y - s * p.x);
    precise vec3 n = vec3(g - 0.5, 0.7);
    precise float len = sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    normal = n / len;
    uv = vec4(g * d.depth_spin.zw, g.yx * 2.0);
    colour = d.tint * (0.75 + 0.25 * g.x);
    gl_Position = vec4(q, p.z, 1.0);
}
