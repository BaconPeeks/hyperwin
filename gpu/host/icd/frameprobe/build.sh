#!/bin/bash
# build.sh <out dir>: compiles the shaders (glslc) into shaders.h and builds frameprobe for the phone.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mkdir -p "$1" && cd "$1" && pwd)
NDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/27.2.12479018
: > "$OUT/shaders.h"
for s in bl.vert bl.frag bl_medium.frag bl_fp16.frag st.vert st.frag st_medium.frag st_fp16.frag; do
  glslc --target-env=vulkan1.1 -mfmt=c "$HERE/$s" -o "$OUT/$s.inc"
  n=${s//./_}
  { echo "static const uint32_t $n[] ="; cat "$OUT/$s.inc"; echo ";"; } >> "$OUT/shaders.h"
  rm "$OUT/$s.inc"
done
"$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang++" -std=c++17 -O2 -Wall -Wextra \
  -Wno-missing-field-initializers -I"$HERE/../../../work/mesa/include" -I"$OUT" "$HERE/frameprobe.cpp" \
  -ldl -nostdlib++ -lc++_shared -o "$OUT/frameprobe"
echo "$OUT/frameprobe"
