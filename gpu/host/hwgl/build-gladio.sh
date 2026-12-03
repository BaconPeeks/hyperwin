#!/bin/bash
# Builds HwGL's synchronous in-process Gladio backend (libhwgl_gladio.so) for Android arm64.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
WORK=$ROOT/gpu/work
SRC=$WORK/gladio/winlator-app
CLIENT=$WORK/gladio
G=$SRC/app/src/main/cpp
REV=f8a211ce7fd776de9a2642b45d166016876eaa86
CLIENT_REV=3861b0a6ed290adce2658d01d07db3532d4641e2

if [ "$(git -C "$SRC" rev-parse HEAD 2>/dev/null)" != "$REV" ]; then
  git init -q "$SRC"
  git -C "$SRC" fetch -q --depth 1 --filter=blob:none https://github.com/brunodev85/winlator-app "$REV"
  git -C "$SRC" sparse-checkout set app/src/main/cpp/gladiorenderer app/src/main/cpp/winlator app/src/main/cpp/vortekrenderer/include
  git -C "$SRC" checkout -q FETCH_HEAD
fi
if [ "$(git -C "$CLIENT" rev-parse HEAD 2>/dev/null)" != "$CLIENT_REV" ]; then
  git init -q "$CLIENT"
  git -C "$CLIENT" remote add origin https://github.com/brunodev85/gladio 2>/dev/null || true
  git -C "$CLIENT" fetch -q --depth 1 --filter=blob:none origin "$CLIENT_REV"
  git -C "$CLIENT" checkout -q --detach FETCH_HEAD
fi

W=$(cd "$ROOT" && sh gpu/guest/wddm/fetch-wdk.sh)
K=$ROOT/$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
GEN=$WORK/hwgl-gen
if [ ! -f "$GEN/gladio_rename.h" ] || [ "$HERE/gen_gl.py" -nt "$GEN/gladio_rename.h" ]; then
  python3 "$HERE/gen_gl.py" "$WORK/mesa/src/mesa/glapi/glapi/gen" "$K/shared/gldrv.h" \
    "$CLIENT/src/gl_calls.c" "$GEN"
fi

# Stage copies of Gladio's client headers in CLI_INC (without -I$CLIENT/include) so relative
# #include "gladio.h" from sibling headers never picks up upstream's #define GL_SERVER 1, and
# GL_CALL_UNLOCK flushes synchronous requests when lockCount drops to 0.
CLI_INC=$WORK/hwgl-gladio-inc
rm -rf "$CLI_INC"
cp -R "$CLIENT/include" "$CLI_INC"
cat > "$CLI_INC/GL/glx.h" <<'EOF'
#ifndef _HWGL_STUB_GLX_H
#define _HWGL_STUB_GLX_H
typedef void Display;
typedef unsigned long XID;
typedef XID GLXDrawable;
typedef int Bool;
typedef struct __GLXcontextRec *GLXContext;
typedef struct __GLXFBConfigRec *GLXFBConfig;
#endif
EOF
python3 - <<PY
import pathlib
g_h = pathlib.Path("$CLIENT/include/gladio.h").read_text()
g_h = g_h.replace("#ifdef __ANDROID__\n#define GL_SERVER 1\n#endif", "/* GL_SERVER disabled for synchronous client TU */")
g_h = g_h.replace("#ifdef __ANDROID__\r\n#define GL_SERVER 1\r\n#endif", "/* GL_SERVER disabled for synchronous client TU */")
pathlib.Path("$CLI_INC/gladio.h").write_text(g_h)

c_h = pathlib.Path("$CLIENT/include/gl_context.h").read_text()
old_unlock = "#define GL_CALL_UNLOCK() if (--currentGLContext->lockCount == 0) pthread_mutex_unlock(&gl_call_mutex)"
new_unlock = "extern void gladio_sync_drain(void);\n#define GL_CALL_UNLOCK() do { if (--currentGLContext->lockCount == 0) { gladio_sync_drain(); pthread_mutex_unlock(&gl_call_mutex); } } while (0)"
assert old_unlock in c_h, "GL_CALL_UNLOCK pattern not found in gl_context.h"
c_h = c_h.replace(old_unlock, new_unlock)
pathlib.Path("$CLI_INC/gl_context.h").write_text(c_h)

t_h = pathlib.Path("$CLIENT/include/texture_utils.h").read_text()
t_h = t_h.replace("#ifdef __ANDROID__\r\n#include <GLES2/gl2.h>\r\n#endif", '#include "GL/gl.h"\n#include "GL/glext.h"')
t_h = t_h.replace("#ifdef __ANDROID__\n#include <GLES2/gl2.h>\n#endif", '#include "GL/gl.h"\n#include "GL/glext.h"')
pathlib.Path("$CLI_INC/texture_utils.h").write_text(t_h)

# A buffer's memory comes back as a file handle on a socket. Nothing has run the request yet in this
# synchronous build, so run it before waiting for the handle.
s_h = pathlib.Path("$CLIENT/include/socket_utils.h").read_text()
old_recv = "static inline int recv_fds("
assert old_recv in s_h, "recv_fds not found in socket_utils.h"
s_h = s_h.replace(old_recv, "static inline int recv_fds_raw(")
tail = s_h.rindex("#endif")
s_h = s_h[:tail] + """extern void gladio_sync_drain(void);
static inline int recv_fds(int sockFd, int* outFds, int* outNumFds, void* outData, int size) {
    gladio_sync_drain();
    return recv_fds_raw(sockFd, outFds, outNumFds, outData, size);
}

""" + s_h[tail:]
pathlib.Path("$CLI_INC/socket_utils.h").write_text(s_h)
PY

NDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/27.2.12479018
TC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64
CC=$TC/bin/aarch64-linux-android34-clang
CXX=$TC/bin/aarch64-linux-android34-clang++
OBJ=$WORK/hwgl-gladio-obj
OUT=$WORK/android/arm64-v8a
rm -rf "$OBJ"
mkdir -p "$OBJ" "$OUT"

# 1. Server TUs (gladiorenderer + winlator arrays/sysvshared_memory, -DGL_SERVER=1)
SRV_INC=(-I"$G/gladiorenderer/include" -I"$G/winlator/include" -I"$G/vortekrenderer/include" -I"$HERE")
for src in "$G"/gladiorenderer/src/*.c "$G/winlator/src/arrays.c" "$G/winlator/src/sysvshared_memory.c"; do
  [ "$(basename "$src")" = "main.c" ] && continue
  base=$(basename "$src" .c)
  tag="srv_${base}"
  [ "$src" = "$G/winlator/src/arrays.c" ] && tag="srv_winlator_arrays"
  "$CC" -O2 -w -fPIC -fvisibility=hidden -ftrivial-auto-var-init=zero -include string.h -DGL_SERVER=1 \
    "${SRV_INC[@]}" -c "$src" -o "$OBJ/${tag}.o"
done

# 2. Synchronous RingBuffer + client support shim
"$CC" -O2 -Wall -fPIC -fvisibility=hidden -I"$HERE" -c "$HERE/gladio_sync_ring.c" -o "$OBJ/gladio_sync_ring.o"

# 3. Client TUs (symbol-renamed via gladio_rename.h so zero collisions with GLESv3 or gladiorenderer)
CLI_FLAGS=(-std=gnu23 -O2 -w -fPIC -fvisibility=hidden -ftrivial-auto-var-init=zero -ftls-model=global-dynamic -DGL_GLEXT_PROTOTYPES=1
  -include "$GEN/gladio_rename.h" -I"$CLI_INC" -I"$HERE")
"$CC" "${CLI_FLAGS[@]}" -c "$CLIENT/src/gl_calls.c" -o "$OBJ/cli_gl_calls.o"
"$CC" "${CLI_FLAGS[@]}" -c "$CLIENT/src/gl_buffer.c" -o "$OBJ/cli_gl_buffer.o"
"$CC" "${CLI_FLAGS[@]}" -c "$CLIENT/src/gl_vao.c" -o "$OBJ/cli_gl_vao.o"
"$CC" "${CLI_FLAGS[@]}" -c "$HERE/gladio_client_support.c" -o "$OBJ/cli_support.o"

# 4. HwGL Gladio driver wrapper (C to match Winlator's C headers natively)
"$CC" -O2 -w -fPIC -fvisibility=hidden -include string.h -DGL_SERVER=1 \
  -I"$ROOT/include" -I"$ROOT/gpu/include" -I"$ROOT/gpu/host" -I"$HERE" -I"$GEN" \
  "${SRV_INC[@]}" -c "$HERE/driver_gladio.c" -o "$OBJ/driver_gladio.o"

"$CC" -shared -fPIC \
  -Wl,--no-undefined -Wl,-z,max-page-size=16384 -Wl,--version-script="$HERE/hwgl_driver.map" \
  -o "$OUT/libhwgl_gladio.so" "$OBJ"/*.o \
  -L"$OUT" -lhwgpu -lEGL -lGLESv3 -llog -landroid -lm

ls -l "$OUT/libhwgl_gladio.so"
