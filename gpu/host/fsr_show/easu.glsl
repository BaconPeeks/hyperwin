#define A_GPU 1
#define A_GLSL 1
#define FSR_EASU_F 1
uniform highp sampler2D InputTexture;
uniform highp uvec4 Const0, Const1, Const2, Const3;
layout(location = 0) out highp vec4 color;
