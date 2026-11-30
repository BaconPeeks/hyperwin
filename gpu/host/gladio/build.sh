#!/bin/bash
# Builds Gladio's phone server and Windows WGL ICD (opengl/README.md). Upstream LGPL-2.1 sources are
# pinned and fetched into gpu/work; generated binaries are not committed.
#   gpu/host/gladio/build.sh      Output: gpu/work/gladio/out/{libgladio.so,hwgladio*.dll,hwopengl*.dll,
#                                  hwgladio*.dll,hwopengl*.dll,smoke_phone,wgl_smoke*.exe,gltri*.exe}
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
SRC=$ROOT/gpu/work/gladio/winlator-app
OUT=$ROOT/gpu/work/gladio/out
REV=f8a211ce7fd776de9a2642b45d166016876eaa86
CLIENT=$ROOT/gpu/work/gladio
CLIENT_REV=3861b0a6ed290adce2658d01d07db3532d4641e2
mkdir -p "$OUT"
if [ "$(git -C "$SRC" rev-parse HEAD 2>/dev/null)" != "$REV" ]; then
  git init -q "$SRC"
  git -C "$SRC" fetch -q --depth 1 --filter=blob:none https://github.com/brunodev85/winlator-app "$REV"
  git -C "$SRC" sparse-checkout set app/src/main/cpp/gladiorenderer app/src/main/cpp/winlator app/src/main/cpp/vortekrenderer/include
  git -C "$SRC" checkout -q FETCH_HEAD
fi
if [ ! -d "$CLIENT/.git" ]; then
  git init -q "$CLIENT"
  git -C "$CLIENT" remote add origin https://github.com/brunodev85/gladio
fi
if [ "$(git -C "$CLIENT" rev-parse HEAD 2>/dev/null)" != "$CLIENT_REV" ]; then
  git -C "$CLIENT" fetch -q --depth 1 --filter=blob:none origin "$CLIENT_REV"
  git -C "$CLIENT" checkout -q --detach FETCH_HEAD
fi
G=$SRC/app/src/main/cpp
CC=${ANDROID_NDK:-$HOME/Library/Android/sdk/ndk/27.2.12479018}/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang
# -w: Gladio's sources are not ours to tidy. main.c is its JNI entry, which we replace with bridge.c.
"$CC" -O2 -w -fPIC -shared -include string.h -fvisibility=hidden \
  -I"$G/gladiorenderer/include" -I"$G/winlator/include" -I"$G/vortekrenderer/include" -I"$ROOT/gpu/include" -I"$HERE" \
  -Wl,--no-undefined -Wl,-z,max-page-size=16384 -o "$OUT/libgladio.so" "$HERE/bridge.c" \
  $(ls "$G"/gladiorenderer/src/*.c | grep -v '/main\.c$') \
  "$G/winlator/src/ring_buffer.c" "$G/winlator/src/arrays.c" "$G/winlator/src/sysvshared_memory.c" \
  -L"$ROOT/gpu/work/android/arm64-v8a" -lhwgpu -lEGL -lGLESv3 -llog -landroid -lm
"$CC" -O2 -Wall -I"$ROOT/gpu/include" -I"$HERE" -I"$G/gladiorenderer/include" -o "$OUT/smoke_phone" "$HERE/smoke_phone.c"

# The Windows test program, with the channel headers of the hwtriton Direct3D driver (gpu/guest/triton/umd/build.sh).
W=$(cd "$ROOT" && sh gpu/guest/wddm/fetch-wdk.sh)
K=$ROOT/$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
S=$ROOT/$W/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0
T=$ROOT/gpu/guest/triton
for arch in aarch64 i686; do
  "$ROOT/build/third_party/win/llvm-mingw/bin/$arch-w64-mingw32-clang" -O2 -Wall -Wno-unused-function \
    -Wno-microsoft-anon-tag -Wno-ignored-attributes -Wno-pragma-pack -D_WIN32_WINNT=0x0A00 -DHWTRITON_UMD=1 \
    -I"$ROOT/gpu/guest/hwd3d/triton" -I"$T/upstream/shared" -I"$T/hw" -I"$ROOT/include" -I"$ROOT/gpu/include" \
    -I"$HERE" -I"$G/gladiorenderer/include" -idirafter "$K/um" -idirafter "$K/shared" -idirafter "$S/um" -idirafter "$S/shared" \
    -static -o "$OUT/gltri-$arch.exe" "$ROOT/gpu/guest/gladio/gltri.c" -lgdi32 -luser32
done

# Gladio's client wrappers are GLX/POSIX at upstream. Reuse their full GL call encoder, and replace
# context creation, channel transport and window presentation with our WGL/Triton ICD adapter.
WGL=$ROOT/gpu/guest/gladio/win
WGLSRC=$OUT/wgl-src
W=$(cd "$ROOT" && sh gpu/guest/wddm/fetch-wdk.sh)
K=$ROOT/$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
S=$ROOT/$W/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0
mkdir -p "$WGLSRC"
for f in gl_calls.c gl_buffer.c gl_vao.c arrays.c; do cp "$CLIENT/src/$f" "$WGLSRC/$f"; done
cp "$CLIENT/include/arrays.h" "$WGLSRC/arrays.h"
# Linux long is 64-bit; Windows long is 32-bit. Keep Gladio's wire fields 64-bit on both guests.
sed -i '' -e 's/ArrayBuffer_putLong(ArrayBuffer\* arrayBuffer, long value)/ArrayBuffer_putLong(ArrayBuffer* arrayBuffer, int64_t value)/' \
  -e 's/long ArrayBuffer_getLong(ArrayBuffer\* arrayBuffer)/int64_t ArrayBuffer_getLong(ArrayBuffer* arrayBuffer)/' \
  "$WGLSRC/arrays.h" "$WGLSRC/arrays.c"
sed -i '' 's/(long)sync/(int64_t)(uintptr_t)sync/g' "$WGLSRC/gl_calls.c"

INCLUDES=(-I"$WGL" -I"$WGLSRC" -I"$ROOT/gpu/guest/hwd3d/triton" \
  -I"$ROOT/gpu/guest/triton/upstream/shared" -I"$ROOT/gpu/guest/triton/hw" -I"$ROOT/gpu/host/gladio" \
  -I"$ROOT/include" -I"$ROOT/gpu/include" -idirafter "$K/um" -idirafter "$K/shared" \
  -idirafter "$S/um" -idirafter "$S/shared" -idirafter "$CLIENT/include" -include "$WGL/compat.h")
FLAGS=(-std=gnu23 -O2 -Wno-everything -Wno-macro-redefined -D_WIN32_WINNT=0x0A00 -DHWTRITON_UMD=1 -DHWGPU_WIN32_FULLSCREEN_HELPER=1)
python3 "$WGL/gen_icd_dispatch.py" "$K/shared/gldrv.h" "$WGLSRC/icd_dispatch.c"
build_wgl() { # compiler, output path, x86 linker flag (optional)
  local cc=$1 out=$2
  shift 2
  local obj="$OUT/wgl-obj-$(basename "$out" .dll)"
  mkdir -p "$obj" "$(dirname "$out")"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -DglFlush=gladio_glFlush_impl -c "$WGLSRC/gl_calls.c" -o "$obj/gl_calls.o"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -c "$WGLSRC/gl_buffer.c" -o "$obj/gl_buffer.o"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -c "$WGLSRC/gl_vao.c" -o "$obj/gl_vao.o"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -c "$WGLSRC/arrays.c" -o "$obj/arrays.o"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -c "$WGL/wgl_client.c" -o "$obj/wgl_client.o"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -c "$WGL/icd_entry.c" -o "$obj/icd_entry.o"
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -c "$WGLSRC/icd_dispatch.c" -o "$obj/icd_dispatch.o"
  "$cc" -shared -static -pthread "${obj}"/*.o -Wl,--export-all-symbols -Wl,--no-insert-timestamp "$@" -ladvapi32 -lgdi32 -luser32 -o "$out"
}
build_wgl "$ROOT/gpu/guest/arm64x/clang" "$OUT/hwgladio.dll"
build_wgl "$ROOT/build/third_party/win/llvm-mingw/bin/i686-w64-mingw32-clang" \
  "$OUT/hwgladio_x86.dll" -Wl,--kill-at

# Registered WDDM ICD dispatcher. The user's Android setting selects a sibling ICD; apps continue
# to import the Windows system opengl32.dll, and no renderer DLL is copied beside a game.
build_dispatcher() {
  local cc=$1 out=$2
  shift 2
  "$cc" "${FLAGS[@]}" "${INCLUDES[@]}" -shared -static -Wl,--export-all-symbols -Wl,--no-insert-timestamp "$@" \
    "$WGL/opengl_dispatch.c" -ladvapi32 -o "$out"
}
build_dispatcher "$ROOT/gpu/guest/arm64x/clang" "$OUT/hwopengl.dll"
build_dispatcher "$ROOT/build/third_party/win/llvm-mingw/bin/i686-w64-mingw32-clang" \
  "$OUT/hwopengl_x86.dll" -Wl,--kill-at

for arch in aarch64 i686; do
  cc=$ROOT/build/third_party/win/llvm-mingw/bin/$arch-w64-mingw32-clang
  "$cc" -O2 -D_WIN32_WINNT=0x0A00 -o "$OUT/wgl_smoke-$arch.exe" "$WGL/wgl_smoke.c" -lopengl32 -lgdi32 -luser32
done
ls -l "$OUT"
