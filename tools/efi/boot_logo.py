#!/usr/bin/env python3
"""The boot logo for GOP.EFI (docs/BOOT-LOGO-PLAN.md): the app's full-colour launcher icon, background and
foreground layers (app/src/main/res/drawable/ic_launcher_{background,foreground}.xml), as an adaptive icon shows
it: the middle 72 of its 108 units, in a rounded square. Drawn over black (the boot screen) at SIZE x SIZE and
written as a C header of RGB bytes, rows top first.
  boot_logo.py <res dir> <out.h>"""
import os, struct, subprocess, sys, tempfile, zlib
import xml.etree.ElementTree as ET

SIZE = 224
A = "{http://schemas.android.com/apk/res/android}"

def color(c):   # #AARRGGBB -> (rgb, opacity)
    c = c.lstrip("#")
    if len(c) == 6: c = "FF" + c
    return "#" + c[2:], int(c[:2], 16) / 255

def layer(path, gid):
    out, defs = [], []
    for i, p in enumerate(ET.parse(path).getroot().iter("path")):
        d = p.get(A + "pathData")
        g = p.find(".//gradient")
        if g is None:
            rgb, op = color(p.get(A + "fillColor", "#FF000000"))
            out.append(f'<path d="{d}" fill="{rgb}" fill-opacity="{op}"/>')
            continue
        stops = "".join('<stop offset="{}" stop-color="{}" stop-opacity="{}"/>'.format(s.get(A + "offset"), *color(s.get(A + "color")))
                        for s in g.findall("item"))
        n = f"{gid}{i}"
        if g.get(A + "type") == "radial":
            defs.append(f'<radialGradient id="{n}" gradientUnits="userSpaceOnUse" cx="{g.get(A + "centerX")}" cy="{g.get(A + "centerY")}" '
                        f'r="{g.get(A + "gradientRadius")}">{stops}</radialGradient>')
        else:
            defs.append(f'<linearGradient id="{n}" gradientUnits="userSpaceOnUse" x1="{g.get(A + "startX")}" y1="{g.get(A + "startY")}" '
                        f'x2="{g.get(A + "endX")}" y2="{g.get(A + "endY")}">{stops}</linearGradient>')
        out.append(f'<path d="{d}" fill="url(#{n})"/>')
    return "".join(defs), "".join(out)

def png_rgb(data):
    """8-bit RGBA PNG (what rsvg-convert writes) -> RGB over black."""
    pos, w, h, idat = 8, 0, 0, b""
    while pos < len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            w, h, depth, ctype = struct.unpack(">IIBB", body[:10])
            assert depth == 8 and ctype == 6, "rsvg-convert writes RGBA8"
        elif kind == b"IDAT":
            idat += body
        pos += 12 + n
    raw, bpp, stride = zlib.decompress(idat), 4, w * 4
    rows, prev, i = [], bytearray(stride), 0
    for _ in range(h):
        f, line = raw[i], bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if f == 1: line[x] = (line[x] + a) & 255
            elif f == 2: line[x] = (line[x] + b) & 255
            elif f == 3: line[x] = (line[x] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(line)
        prev = line
    out = bytearray()
    for line in rows:
        for x in range(w):
            r, g, b, al = line[4 * x:4 * x + 4]
            out += bytes((r * al // 255, g * al // 255, b * al // 255))
    return w, h, bytes(out)

res, out_h = sys.argv[1], sys.argv[2]
bd, bp = layer(os.path.join(res, "drawable/ic_launcher_background.xml"), "b")
fd, fp = layer(os.path.join(res, "drawable/ic_launcher_foreground.xml"), "f")
svg = (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="18 18 72 72"><defs>{bd}{fd}'
       '<clipPath id="icon"><rect x="18" y="18" width="72" height="72" rx="16"/></clipPath></defs>'
       f'<g clip-path="url(#icon)">{bp}{fp}</g></svg>')
with tempfile.TemporaryDirectory() as t:
    s, p = os.path.join(t, "logo.svg"), os.path.join(t, "logo.png")
    open(s, "w").write(svg)
    subprocess.run(["rsvg-convert", "-w", str(SIZE), "-h", str(SIZE), s, "-o", p], check=True)
    w, h, rgb = png_rgb(open(p, "rb").read())
assert (w, h) == (SIZE, SIZE)
with open(out_h, "w") as f:
    f.write(f"/* tools/efi/boot_logo.py: the launcher icon, {SIZE}x{SIZE} RGB, rows top first */\n")
    f.write(f"#define HYPERWIN_LOGO_SIZE {SIZE}u\nstatic const unsigned char HyperwinLogo[{len(rgb)}] = {{\n")
    for i in range(0, len(rgb), 24):
        f.write(",".join(str(x) for x in rgb[i:i + 24]) + ",\n")
    f.write("};\n")
