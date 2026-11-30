#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
// Synthetic stand-in, sized like the draw-weighted Stickman fragment shaders: 3 texture samples, ~14 multiplies,
// ~9 adds, a divide, a square root now and then; most arithmetic NoContraction (`precise`).
layout(set = 0, binding = 0) uniform Draw { vec4 place; vec4 depth_spin; vec4 tint; vec4 extra; } d;
layout(set = 0, binding = 1) uniform sampler2D tex[8];
layout(location = 0) in vec4 uv;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec4 colour;
layout(location = 0) out vec4 result;
void main() {
    vec4 base = texture(tex[0], uv.xy);
    vec4 ramp = texture(tex[1], uv.zw);
    vec4 mask = texture(tex[2], uv.xy * 0.5);
    precise float ndl = normal.x * 0.36 + normal.y * 0.48 + normal.z * 0.8;
    precise float wrap = ndl * 0.5 + 0.5;
    precise f16vec3 diffuse = f16vec3(base.rgb) * f16vec3(colour.rgb) * (f16vec3(ramp.rgb) * float16_t(wrap) + f16vec3(d.extra.rgb) * float16_t(0.25));
    precise f16vec3 rim = f16vec3(mask.rgb) * float16_t((1.0 - normal.z) * (1.0 - normal.z));
    precise float fade = gl_FragCoord.z / (gl_FragCoord.z + 1.0);
    precise f16vec3 c = diffuse + rim * float16_t(0.5);
    c = c * float16_t(1.0 - fade * 0.3) + f16vec3(0.05, 0.07, 0.12) * float16_t(fade);
    if (mask.a > 0.7) c *= sqrt(c + float16_t(0.5));
    result = vec4(vec3(c), base.a * d.tint.a);
}
