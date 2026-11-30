#version 450
// Synthetic stand-in, sized like the draw-weighted Borderlands vertex shaders: ~8 dot products, ~6 multiplies, no
// NoContraction, no precision qualifiers.
layout(set = 0, binding = 0) uniform Draw { vec4 place; vec4 depth_spin; vec4 tint; vec4 extra; } d;
layout(location = 0) out vec4 uv;
layout(location = 1) out vec3 normal;
layout(location = 2) out vec4 colour;
void main() {
    int quad = gl_VertexIndex / 6, corner = gl_VertexIndex % 6;
    const ivec2 off[6] = ivec2[](ivec2(0,0), ivec2(1,0), ivec2(0,1), ivec2(0,1), ivec2(1,0), ivec2(1,1));
    vec2 g = (vec2(quad % 16, quad / 16) + vec2(off[corner])) / 16.0;
    vec4 p = vec4((g - 0.5) * d.place.xy + d.place.zw, d.depth_spin.x, 1.0);
    mat4 m = mat4(1.0, 0.002 * d.depth_spin.y, 0, 0, -0.002 * d.depth_spin.y, 1.0, 0, 0, 0, 0, 1.0, 0, 0, 0, 0, 1.0);
    vec4 q = vec4(dot(m[0], p), dot(m[1], p), dot(m[2], p), dot(m[3], p));
    vec3 n = vec3(g - 0.5, 0.7);
    normal = vec3(dot(n, m[0].xyz), dot(n, m[1].xyz), dot(n, m[2].xyz)) * inversesqrt(dot(n, n));
    uv = vec4(g * d.depth_spin.zw, g.yx * 2.0);
    colour = d.tint * (0.75 + 0.25 * g.x);
    gl_Position = q;
}
