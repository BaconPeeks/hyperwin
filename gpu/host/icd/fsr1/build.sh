#!/bin/bash
# Build HyperWin's FSR 1.0 wrapper layer and its AMD EASU/RCAS compute shaders.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
UPSTREAM=$ROOT/gpu/work/fsr1/upstream
GEN=$ROOT/gpu/work/fsr1/generated
OUT=$ROOT/gpu/work/android/arm64-v8a
REV=a21ffb8f6c13233ba336352bdff293894c706575
NDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/27.2.12479018
CXX=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang++
CC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang
MESA_INC=$ROOT/gpu/work/mesa/include
SHA_OBJ=$OUT/sha256.o

if [ ! -d "$UPSTREAM/.git" ]; then
  mkdir -p "$(dirname "$UPSTREAM")"
  git clone --filter=blob:none --no-checkout https://github.com/GPUOpen-Effects/FidelityFX-FSR.git "$UPSTREAM"
fi
if [ "$(git -C "$UPSTREAM" rev-parse HEAD 2>/dev/null || true)" != "$REV" ]; then
  git -C "$UPSTREAM" fetch -q --depth 1 origin "$REV"
  git -C "$UPSTREAM" checkout -q --detach "$REV"
fi

mkdir -p "$GEN" "$OUT"
if [ ! -f "$SHA_OBJ" ]; then
  "$CC" -O2 -fPIC -I"$ROOT/core" -c "$ROOT/core/sha256.c" -o "$SHA_OBJ"
fi
: > "$GEN/shaders.h"
for stage in EASU RCAS; do
  if [ "$stage" = EASU ]; then define=1; name=fsr1_easu; else define=0; name=fsr1_rcas; fi
  glslc --target-env=vulkan1.1 -mfmt=num -I"$UPSTREAM/ffx-fsr" \
    -DFSR_STAGE_EASU="$define" -o "$GEN/$name.inc" "$HERE/fsr1.comp"
  { printf 'static const uint32_t %s[] = {\n' "$name"; cat "$GEN/$name.inc"; printf '\n};\n'; } >> "$GEN/shaders.h"
done

"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wextra \
  -Wno-missing-field-initializers -DVK_NO_PROTOTYPES \
  -I"$MESA_INC" -I"$GEN" -I"$HERE/.." -I"$HERE" -isystem "$UPSTREAM/ffx-fsr" \
  "$ROOT/gpu/host/icd/wrap.cpp" "$HERE/fsr1.cpp" "$SHA_OBJ" -llog -ldl -nostdlib++ -lc++_shared \
  -Wl,-z,max-page-size=16384 -Wl,--no-undefined -o "$OUT/libvulkan_fsr1.so"
ls -l "$OUT/libvulkan_fsr1.so"
