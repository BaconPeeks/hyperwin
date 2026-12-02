#!/bin/sh
# Builds build/manager/hwmanager.exe (Windows ARM64, user mode): HyperWin Manager, the notification-area
# program. Its icon is the app's monochrome launcher mark (app/src/main/res/drawable/
# ic_launcher_monochrome.xml), drawn white for a dark taskbar and black for a light one.
# Needs llvm-mingw (tools/third_party), rsvg-convert and python3; signs when TESTCERT names the folder
# with the test certificate (build/testcert).
set -eu
cd "$(dirname "$0")/../.."
BIN=build/third_party/win/llvm-mingw/bin
OUT=build/manager
mkdir -p "$OUT"

# The three shapes of the launcher mark, cropped to them (the Android file leaves a wide margin).
for c in white black; do
  cat > "$OUT/$c.svg" <<EOF
<svg xmlns="http://www.w3.org/2000/svg" viewBox="24 24 60 60" fill="$c">
<path d="M30,33L42,28L42,75L30,80Z" fill-opacity="0.62"/>
<path d="M66,33L78,28L78,75L66,80Z" fill-opacity="0.62"/>
<path d="M36,53.5L72,44.5L72,54.5L36,63.5Z"/>
</svg>
EOF
  # The same mark with an amber "!" in its corner: Windows' drivers are behind the app's.
  sed 's|</svg>|<circle cx="66" cy="66" r="18" fill="#FFB300" fill-opacity="1"/><path d="M63,54h6v15h-6z" fill="#1a1a1a"/><circle cx="66" cy="76" r="3.4" fill="#1a1a1a"/></svg>|' "$OUT/$c.svg" > "$OUT/$c-warn.svg"
  for v in $c $c-warn; do
  for s in 16 20 24 32 48; do rsvg-convert -w $s -h $s "$OUT/$v.svg" -o "$OUT/$v-$s.png"; done
  # An .ico is a small directory followed by the pictures; Windows takes PNG pictures as they are.
  python3 - "$OUT/$v.ico" "$OUT"/$v-16.png "$OUT"/$v-20.png "$OUT"/$v-24.png "$OUT"/$v-32.png "$OUT"/$v-48.png <<'EOF'
import struct, sys
pngs = [open(p, 'rb').read() for p in sys.argv[2:]]
sizes = [struct.unpack('>I', p[16:20])[0] for p in pngs]
out, at = struct.pack('<HHH', 0, 1, len(pngs)), 6 + 16 * len(pngs)
for s, p in zip(sizes, pngs):
    out += struct.pack('<BBBBHHII', s, s, 0, 0, 1, 32, len(p), at)
    at += len(p)
open(sys.argv[1], 'wb').write(out + b''.join(pngs))
EOF
  done
done

# The description is the name Windows shows on this program's notifications.
cat > "$OUT/manager.rc" <<'EOF'
1 ICON "white.ico"
2 ICON "black.ico"
3 ICON "white-warn.ico"
4 ICON "black-warn.ico"
1 VERSIONINFO
FILEVERSION 0,1,2,0
PRODUCTVERSION 0,1,2,0
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "FileDescription", "HyperWin Manager"
      VALUE "ProductName", "HyperWin"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x409, 1200
  END
END
EOF
(cd "$OUT" && ../../$BIN/aarch64-w64-mingw32-windres manager.rc -O coff -o manager.res)
"$BIN/aarch64-w64-mingw32-clang" -O2 -Wall -Wextra -municode -mwindows -o "$OUT/hwmanager.exe" \
  guest/manager/hwmanager.c guest/manager/screen.c guest/manager/setup.c "$OUT/manager.res" -lshell32 -ladvapi32 -lbcrypt -luser32 -lgdi32
if [ -n "${TESTCERT:-}" ]; then
  osslsigncode sign -certs "$TESTCERT/hyperwin-pkg-chain.crt" -key "$TESTCERT/hyperwin-pkg.key" -h sha256 \
    -n "HyperWin Manager" -in "$OUT/hwmanager.exe" -out "$OUT/hwmanager.signed.exe" >/dev/null
  mv "$OUT/hwmanager.signed.exe" "$OUT/hwmanager.exe"
fi
echo "$OUT/hwmanager.exe"
