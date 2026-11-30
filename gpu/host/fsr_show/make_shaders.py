#!/usr/bin/env python3
# Joins AMD's FSR headers and our entry points into the GLSL strings fsr_show.cpp compiles on the phone.
#   make_shaders.py <FidelityFX-FSR/ffx-fsr> <output header>
import sys, pathlib
here = pathlib.Path(__file__).parent
ffx = pathlib.Path(sys.argv[1])
head = "#version 310 es\nprecision highp float;\nprecision highp int;\n"
def shader(name, main):
    return head + "".join(p.read_text() for p in
        (here / (name + ".glsl"), ffx / "ffx_a.h", here / (name + "_body.glsl"), ffx / "ffx_fsr1.h")) + main
mains = {
    "easu": "void main() { AF3 c; FsrEasuF(c, AU2(gl_FragCoord.xy), Const0, Const1, Const2, Const3); color = vec4(c, 1.0); }\n",
    "rcas": "void main() { AF3 c; FsrRcasF(c.r, c.g, c.b, AU2(gl_FragCoord.xy), Const0); color = vec4(c, 1.0); }\n",
}
out = []
for name, main in mains.items():
    # AMD's setup functions put plain ints in uints, which OpenGL ES refuses (Mali has no implicit conversions).
    text = shader(name, main)
    for field in ("con3[2]=con3[3]=", "con[2]=", "con[3]="):
        text = text.replace(field + "0;", field + "0u;")
    # Raw string literals are limited in length: split into pieces the compiler joins.
    pieces = "\n".join('R"GLSL(' + text[i:i + 8000] + ')GLSL"' for i in range(0, len(text), 8000))
    out.append("static const char %s_frag[] =\n%s;\n" % (name, pieces))
pathlib.Path(sys.argv[2]).write_text("".join(out))
