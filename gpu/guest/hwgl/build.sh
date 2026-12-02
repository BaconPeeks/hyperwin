#!/bin/bash
# Builds HwGL's thin Windows OpenGL ICD (hwopengl.dll ARM64X + hwopengl_x86.dll i686)
# and wgl_smoke test executables.
#   gpu/guest/hwgl/build.sh
# Output: gpu/work/out/hwgl/{hwopengl.dll,hwopengl_x86.dll,wgl_smoke-aarch64.exe,wgl_smoke-i686.exe}
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
W=$(cd "$ROOT" && sh gpu/guest/wddm/fetch-wdk.sh)
K=$ROOT/$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
S=$ROOT/$W/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0
GEN=$ROOT/gpu/work/hwgl-gen
OUT=$ROOT/gpu/work/out/hwgl
OBJ=$ROOT/gpu/work/hwgl-guest-obj
mkdir -p "$OUT" "$OBJ"

if [ ! -f "$GEN/hwgl_guest.inc" ] || [ "$ROOT/gpu/host/hwgl/gen_gl.py" -nt "$GEN/hwgl_guest.inc" ]; then
  GLC=$ROOT/gpu/work/gladio/src/gl_calls.c
  [ -f "$GLC" ] || GLC=none
  python3 "$ROOT/gpu/host/hwgl/gen_gl.py" "$ROOT/gpu/work/mesa/src/mesa/glapi/glapi/gen" \
    "$K/shared/gldrv.h" "$GLC" "$GEN"
fi

INCS=(
  -I"$HERE"
  -I"$GEN"
  -I"$ROOT/gpu/work/mesa/include"
  -I"$ROOT/gpu/guest/hwd3d/triton"
  -I"$ROOT/gpu/guest/triton/upstream/shared"
  -I"$ROOT/gpu/guest/triton/hw"
  -I"$ROOT/include"
  -I"$ROOT/gpu/include"
  -idirafter "$K/um"
  -idirafter "$K/shared"
  -idirafter "$S/um"
  -idirafter "$S/shared"
)

CXXFLAGS=(
  -std=c++17 -O2 -Wall -Wextra -Wno-unused-function -Wno-missing-field-initializers
  -Wno-microsoft-anon-tag -Wno-ignored-attributes -Wno-pragma-pack -Wno-cast-function-type-mismatch
  -D_WIN32_WINNT=0x0A00 -DHWTRITON_UMD=1 -DHWGPU_WIN32_FULLSCREEN_HELPER=1
)

SRCS=(hwgl_wgl.cpp hwgl_state.cpp hwgl_custom.cpp hwgl_icd.cpp)
STRIP="$ROOT/build/third_party/win/llvm-mingw/bin/llvm-strip"

build_one() {
  local cxx=$1 out=$2
  shift 2
  local bobj="$OBJ/$(basename "$out" .dll)"
  rm -rf "$bobj"
  mkdir -p "$bobj"
  local objs=()
  for src in "${SRCS[@]}"; do
    "$cxx" "${CXXFLAGS[@]}" "${INCS[@]}" -c "$HERE/$src" -o "$bobj/${src%.cpp}.o"
    objs+=("$bobj/${src%.cpp}.o")
  done
  "$cxx" -shared -static -Wl,--no-insert-timestamp "$@" \
    "${objs[@]}" "$HERE/hwgl.def" -lgdi32 -luser32 -o "$out"
  "$STRIP" --strip-unneeded "$out"
}

build_one "$ROOT/gpu/guest/arm64x/clang++" "$OUT/hwopengl.dll"
build_one "$ROOT/build/third_party/win/llvm-mingw/bin/i686-w64-mingw32-clang++" \
  "$OUT/hwopengl_x86.dll" -Wl,--kill-at

for arch in aarch64 i686; do
  "$ROOT/build/third_party/win/llvm-mingw/bin/$arch-w64-mingw32-clang" \
    -O2 -D_WIN32_WINNT=0x0A00 -o "$OUT/wgl_smoke-$arch.exe" \
    "$ROOT/gpu/guest/gladio/win/wgl_smoke.c" -lopengl32 -lgdi32 -luser32
done

ls -lh "$OUT"
