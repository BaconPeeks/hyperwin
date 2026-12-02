#!/bin/bash
# Builds hwtriton_umd.dll: HyperWin's Direct3D driver (gpu/guest/hwd3d/umd.cpp) for the hwtriton kernel
# driver. The same source as hwd3d_umd.dll (gpu/guest/hwd3d/build-umd.sh, run first: it generates the
# headers), with HWTRITON_UMD defined and gpu/guest/hwd3d/triton first on the include path. ARM64X, and i686.
#   gpu/guest/triton/umd/build.sh      Output: gpu/work/triton-out/pkg/hwtriton_umd.dll, hwtriton_umd_x86.dll
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/../../../..
D=$ROOT/gpu/guest/hwd3d
W=$(cd "$ROOT" && sh gpu/guest/wddm/fetch-wdk.sh)
K=$ROOT/$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
S=$ROOT/$W/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0
OUT=$ROOT/gpu/work/triton-out/pkg
mkdir -p "$OUT"
"$ROOT/gpu/guest/arm64x/clang++" -std=c++17 -O2 -Wall -Wno-unused-function -Wno-microsoft-anon-tag -Wno-missing-field-initializers \
  -Wno-ignored-attributes -Wno-pragma-pack -D_WIN32_WINNT=0x0A00 -DUNICODE -DHWTRITON_UMD=1 \
  -I"$D/triton" -I"$HERE/../upstream/shared" -I"$HERE/../hw" \
  -I"$ROOT/gpu/work/umd-gen" -I"$ROOT/gpu/work/hwd3d-gen" -I"$ROOT/include" -I"$ROOT/gpu/include" -I"$D" \
  -idirafter "$K/um" -idirafter "$K/shared" -idirafter "$S/um" -idirafter "$S/shared" \
  -shared -static -o "$OUT/hwtriton_umd.dll" "$D/umd.cpp" "$HERE/umd.def" -Wl,--entry,DllMain -lgdi32 -luser32
"$ROOT/build/third_party/win/llvm-mingw/bin/llvm-strip" "$OUT/hwtriton_umd.dll"
# The 32-bit driver, for x86 programs under Windows' emulator (UserModeDriverNameWow): the same source, plain i686,
# stdcall names undecorated. Windows loads no ARM code into a 32-bit process.
"$ROOT/build/third_party/win/llvm-mingw/bin/i686-w64-mingw32-clang++" -std=c++17 -O2 -Wall -Wno-unused-function -Wno-microsoft-anon-tag \
  -Wno-missing-field-initializers -Wno-missing-braces -Wno-ignored-attributes -Wno-pragma-pack -D_WIN32_WINNT=0x0A00 -DUNICODE -DHWTRITON_UMD=1 \
  -I"$D/triton" -I"$HERE/../upstream/shared" -I"$HERE/../hw" \
  -I"$ROOT/gpu/work/umd-gen" -I"$ROOT/gpu/work/hwd3d-gen" -I"$ROOT/include" -I"$ROOT/gpu/include" -I"$D" \
  -idirafter "$K/um" -idirafter "$K/shared" -idirafter "$S/um" -idirafter "$S/shared" \
  -shared -static -o "$OUT/hwtriton_umd_x86.dll" "$D/umd.cpp" "$HERE/umd.def" -Wl,--entry,DllMain@12 -Wl,--kill-at -lgdi32 -luser32
"$ROOT/build/third_party/win/llvm-mingw/bin/llvm-strip" "$OUT/hwtriton_umd_x86.dll"
# hwtriton.inf registers the direct-channel HwVk ICD and the thin HwGL OpenGL ICD on this
# adapter. Include both architectures in the signed package; applications continue to load vulkan-1.dll / opengl32.dll.
VKOUT=$ROOT/gpu/work/out/hwvk
[ -f "$VKOUT/vulkan_hwvk.dll" ] && [ -f "$VKOUT/vulkan_hwvk_x86.dll" ] || bash "$ROOT/gpu/guest/hwvk/build.sh"
GLOUT=$ROOT/gpu/work/out/hwgl
bash "$ROOT/gpu/guest/hwgl/build.sh" >/dev/null
rm -f "$OUT/hwgl.dll" "$OUT/hwgl_x86.dll" "$OUT/hwgladio.dll" "$OUT/hwgladio_x86.dll" "$OUT/libgallium_wgl.dll" "$OUT/libgallium_wgl_x86.dll"
cp "$VKOUT/vulkan_hwvk.dll" "$VKOUT/vulkan_hwvk.json" \
   "$VKOUT/vulkan_hwvk_x86.dll" "$VKOUT/vulkan_hwvk_x86.json" "$OUT/"
cp "$GLOUT/hwopengl.dll" "$GLOUT/hwopengl_x86.dll" "$OUT/"
if [ -f "$OUT/hwtriton.sys" ]; then
  HASH_FILES=("$OUT/hwtriton.sys" "$OUT/hwtriton_umd.dll" "$OUT/hwtriton_umd_x86.dll")
  for extra in vulkan_hwvk.dll vulkan_hwvk.json vulkan_hwvk_x86.dll vulkan_hwvk_x86.json \
      hwopengl.dll hwopengl_x86.dll; do
    [ -f "$OUT/$extra" ] && HASH_FILES+=("$OUT/$extra")
  done
  H=$(cat "${HASH_FILES[@]}" | shasum -a 256 | cut -c1-8)
  sed "s/^DriverVer *=.*/DriverVer   = 11\/26\/2026,0.1.$((0x$(echo $H | cut -c1-4))).$((0x$(echo $H | cut -c5-8)))/" \
    "$HERE/../hwtriton.inf" | perl -pe 's/\r?\n/\r\n/' > "$OUT/hwtriton.inf"
fi
ls -l "$OUT/hwtriton_umd.dll" "$OUT/hwtriton_umd_x86.dll" "$OUT/hwtriton.inf"
