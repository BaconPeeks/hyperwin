#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// Synthetic stand-in, sized like the draw-weighted Borderlands fragment shaders: 7 texture samples, ~8 multiplies,
// ~7 adds, ~3 divides, a pow, a square root, a few branches and a discard. No NoContraction.
layout(set = 0, binding = 0) uniform Draw { vec4 place; vec4 depth_spin; vec4 tint; vec4 extra; } d;
layout(set = 0, binding = 1) uniform sampler2D tex[8];
layout(location = 0) in vec4 uv;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec4 colour;
layout(location = 0) out vec4 result;
void main() {
    vec4 base = texture(tex[0], uv.xy);
    vec4 detail = texture(tex[1], uv.zw);
    vec3 bump = texture(tex[2], uv.xy * 2.0).xyz * 2.0 - 1.0;
    vec4 spec = texture(tex[3], uv.xy);
    vec4 light = texture(tex[4], uv.zw * 0.5);
    vec4 glow = texture(tex[5], uv.xy * 0.5);
    vec4 fog = texture(tex[6], uv.yx);
    if (base.a * d.tint.a < 0.12) discard;
    vec3 n = normal + bump * 0.35;
    n *= inversesqrt(dot(n, n));
    float lit = max(dot(n, vec3(0.36, 0.48, 0.8)), 0.0);
    float shine = pow(lit, 8.0 + spec.a * 24.0);
    f16vec3 c = f16vec3(base.rgb) * (f16vec3(detail.rgb) * float16_t(2.0)) * f16vec3(colour.rgb);
    c = c * (f16vec3(light.rgb) * float16_t(lit) + float16_t(0.25)) + f16vec3(spec.rgb) * float16_t(shine);
    if (glow.r > 0.5) c += f16vec3(glow.rgb) * float16_t(0.2);
    if (d.extra.x > 1.5) c = c / (float16_t(1.0) + c);
    float depth_fade = gl_FragCoord.z / (gl_FragCoord.z + fog.r + 0.5);
    c = mix(c, f16vec3(fog.rgb) * float16_t(0.5), float16_t(depth_fade * 0.4));
    c /= float16_t(0.6 + d.extra.y * 0.5);
    result = vec4(vec3(c), base.a * 0.8);
}
