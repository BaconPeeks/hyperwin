#!/bin/bash
# Builds the Direct3D and OpenGL layers that run on top of vulkan_hwgpu.dll, as ARM64X DLLs: one
# file holds native ARM64 code for ARM64 apps and ARM64EC code for x64 apps under emulation, so the
# same DLL works in both (llvm-mingw's -marm64x). 32-bit x86 apps are not covered.
#   gpu/guest/dx/build.sh [workdir] [dxvk|vkd3d|zink ...]
# Output in gpu/work/out/dx/:
#   vkd3d/  d3d12 d3d12core                 (vkd3d-proton: Direct3D 12)
#           dxgi                            (the part "dxvk": only DXVK's dxgi, which vkd3d-proton needs. Direct3D 8
#                                            to 11 are translated on the phone, so DXVK's own layer is not shipped)
#   zink/   opengl32 libgallium_wgl         (Mesa Zink: OpenGL)
# Needs meson, ninja, glslangValidator, bison 3, mako, pyyaml, and llvm-mingw in build/third_party/win.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
WORK=${1:-$ROOT/gpu/work}
shift || true
PARTS=${*:-dxvk vkd3d zink}
T=$ROOT/build/third_party/win/llvm-mingw/bin
DXVK_TAG=v3.1.1
VKD3D_TAG=v3.1
OUT=$WORK/out/dx
mkdir -p "$OUT"

"$ROOT/gpu/guest/arm64x/cross.sh" "$WORK/arm64x.ini"

fetch() {  # url tag dir
  [ -d "$3/.git" ] || git clone -q --depth 1 --branch "$2" --recurse-submodules --shallow-submodules "$1" "$3"
}

for part in $PARTS; do case $part in
dxvk)
  fetch https://github.com/doitsujin/dxvk.git $DXVK_TAG "$WORK/dxvk"
  [ -d "$WORK/dxvk-build" ] || meson setup "$WORK/dxvk-build" "$WORK/dxvk" --cross-file "$WORK/arm64x.ini" \
    --buildtype release -Dbuild_id=false
  ninja -C "$WORK/dxvk-build"
  rm -rf "$OUT/dxvk" "$OUT/sarek"
  mkdir -p "$OUT/vkd3d"
  "$T/llvm-strip" -o "$OUT/vkd3d/dxgi.dll" "$(find "$WORK/dxvk-build/src" -name dxgi.dll | head -1)" ;;
vkd3d)
  fetch https://github.com/HansKristian-Work/vkd3d-proton.git $VKD3D_TAG "$WORK/vkd3d-proton"
  [ -d "$WORK/vkd3d-build" ] || meson setup "$WORK/vkd3d-build" "$WORK/vkd3d-proton" --cross-file "$WORK/arm64x.ini" \
    --buildtype release -Denable_tests=false -Denable_extras=false
  ninja -C "$WORK/vkd3d-build"
  mkdir -p "$OUT/vkd3d"
  for d in d3d12 d3d12core; do
    "$T/llvm-strip" -o "$OUT/vkd3d/$d.dll" "$(find "$WORK/vkd3d-build" -name "$d.dll" | head -1)"
  done ;;
zink)
  # Same Mesa tree as the Vulkan driver (gpu/guest/mesa/build.sh fetches it). Zink is OpenGL on
  # Vulkan; the WGL front end gives opengl32.dll, which loads libgallium_wgl.dll beside it.
  [ -d "$WORK/mesa/.git" ] || "$ROOT/gpu/guest/mesa/build.sh" "$WORK"
  # The GLSL compiler's grammar needs bison 3; macOS ships 2.3.
  [ -d /opt/homebrew/opt/bison/bin ] && export PATH=/opt/homebrew/opt/bison/bin:$PATH
  [ -d "$WORK/zink-build" ] || meson setup "$WORK/zink-build" "$WORK/mesa" --cross-file "$WORK/arm64x.ini" \
    -Dvulkan-drivers= -Dgallium-drivers=zink -Dplatforms=windows -Dglx=disabled -Degl=disabled \
    -Dgles1=disabled -Dgles2=disabled -Dopengl=true -Dllvm=disabled -Dvalgrind=disabled \
    -Dlibunwind=disabled -Dzstd=disabled -Dmicrosoft-clc=disabled -Dspirv-to-dxil=false \
    -Dbuildtype=release -Db_ndebug=true -Dzlib:default_library=static
  ninja -C "$WORK/zink-build"
  mkdir -p "$OUT/zink"
  for d in opengl32 libgallium_wgl; do
    "$T/llvm-strip" -o "$OUT/zink/$d.dll" "$(find "$WORK/zink-build/src" -name "$d.dll" | head -1)"
  done
  # The same for 32-bit programs: a plain i686 build (gpu/work/x86.ini is written by mesa/build.sh),
  # with the undecorated export names Windows' own DLLs have.
  [ -d "$WORK/zink-build-x86" ] || meson setup "$WORK/zink-build-x86" "$WORK/mesa" --cross-file "$WORK/x86.ini" \
    -Dvulkan-drivers= -Dgallium-drivers=zink -Dplatforms=windows -Dglx=disabled -Degl=disabled \
    -Dgles1=disabled -Dgles2=disabled -Dopengl=true -Dllvm=disabled -Dvalgrind=disabled \
    -Dlibunwind=disabled -Dzstd=disabled -Dmicrosoft-clc=disabled -Dspirv-to-dxil=false \
    -Dbuildtype=release -Db_ndebug=true -Dzlib:default_library=static \
    "-Dc_link_args=['-static','-Wl,--kill-at']" "-Dcpp_link_args=['-static','-Wl,--kill-at']"
  ninja -C "$WORK/zink-build-x86"
  mkdir -p "$OUT/zink-x86"
  for d in opengl32 libgallium_wgl; do
    "$T/llvm-strip" -o "$OUT/zink-x86/$d.dll" "$(find "$WORK/zink-build-x86/src" -name "$d.dll" | head -1)"
  done ;;
esac; done
ls -laR "$OUT"
