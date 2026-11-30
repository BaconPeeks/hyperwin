#!/usr/bin/env python3
"""Generate Gladio's GL 1.1 ICD dispatch table from the matching WDK gldrv.h."""
import pathlib
import re
import sys

header, output = map(pathlib.Path, sys.argv[1:3])
text = header.read_text(encoding="utf-8")
try:
    table = text.split("typedef struct _GLDISPATCHTABLE", 1)[1].split("} GLDISPATCHTABLE", 1)[0]
except IndexError as exc:
    raise SystemExit("gldrv.h does not contain GLDISPATCHTABLE") from exc
names = re.findall(r"\(APIENTRY\s*\*\s*(gl\w+)\s*\)", table)
if len(names) != 336 or len(set(names)) != len(names):
    raise SystemExit(f"unexpected GL 1.1 dispatch table: {len(names)} distinct entries")
fields = []
for name in names:
    target = "gladio_glFlush" if name == "glFlush" else name
    fields.append(f"        .{name} = {target},")
output.write_text(
    "/* Generated from the WDK GLDISPATCHTABLE; do not edit. */\n"
    "#include <windows.h>\n#include <GL/gl.h>\n#define __in_range(a,b)\n#include <gldrv.h>\n"
    "extern void APIENTRY gladio_glFlush(void);\n"
    "const GLCLTPROCTABLE gladio_proc_table = {\n"
    "    .cEntries = OPENGL_VERSION_110_ENTRIES,\n"
    "    .glDispatchTable = {\n" + "\n".join(fields) + "\n    },\n};\n",
    encoding="utf-8",
)
