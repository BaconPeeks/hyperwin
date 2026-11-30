#!/bin/bash
# Builds libhwgpu.so (arm64) for the app: the ring server plus its JNI entry, linked to the
# libgfxstream_backend.so that build-gfxstream.sh builds (run first when missing).
#   gpu/host/build-android.sh [gfxstream output dir]
# Output: gpu/work/android/arm64-v8a/{libhwgpu.so,libgfxstream_backend.so,libc++_shared.so},
# ready to drop into the app's jniLibs.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GFX=${1:-$HERE/../work/gfx-out}
[ -f "$GFX/lib/arm64-v8a/libgfxstream_backend.so" ] || "$HERE/build-gfxstream.sh"
NDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/27.2.12479018
CXX=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang++
CC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android34-clang
OUT=$HERE/../work/android/arm64-v8a
mkdir -p "$OUT"
SHA_OBJ=$OUT/sha256.o
"$CC" -O2 -fPIC -I"$HERE/../../core" -c "$HERE/../../core/sha256.c" -o "$SHA_OBJ"
# FSR 1.0 on the shown frame (fsr_show/): AMD's headers come with the FSR layer's build.
FFX=$HERE/../work/fsr1/upstream/ffx-fsr
[ -f "$FFX/ffx_fsr1.h" ] || bash "$HERE/icd/fsr1/build.sh"
FSRGEN=$HERE/../work/fsr_show-gen
mkdir -p "$FSRGEN"
python3 "$HERE/fsr_show/make_shaders.py" "$FFX" "$FSRGEN/fsr_shaders.h"
"$CXX" -std=c++17 -O2 -fPIC -w -I"$FFX" -I"$FSRGEN" -c "$HERE/fsr_show/fsr_show.cpp" -o "$FSRGEN/fsr_show.o"
"$CXX" -std=c++17 -O2 -fPIC -shared -Wall -Wextra -Wno-missing-field-initializers \
  -I"$HERE/../work/mesa/include" -I"$HERE/../include" -I"$HERE/../../include" -I"$GFX/include" "$HERE/hwgpu_host.cpp" "$HERE/hwgpu_jni.cpp" "$FSRGEN/fsr_show.o" -lEGL -lGLESv3 \
  -L"$GFX/lib/arm64-v8a" -lgfxstream_backend -llog -ldl -landroid -nostdlib++ -lc++_shared -Wl,-z,max-page-size=16384 \
  -o "$OUT/libhwgpu.so"
# libhwd3d.so (hwd3d/hwd3d.cpp): HwD3D channels, which libhwgpu.so hands over (d3d/README.md), on
# DXVK built for Android (hwd3d/build.sh, run first when missing). The thunks come from the mingw
# headers through hwd3d/gen_thunks.py.
DXVK=$HERE/../work/hwd3d
[ -f "$DXVK/libdxvk_d3d11.so" ] || "$HERE/hwd3d/build.sh"
GEN=$HERE/../work/hwd3d-gen
python3 "$HERE/hwd3d/gen_thunks.py" "$HERE/../../build/third_party/win/llvm-mingw/generic-w64-mingw32/include" "$GEN"
DXN=$HERE/../work/dxvk-native/include
"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wno-unused-function -Wno-extern-c-compat ${HWD3D_CXXFLAGS:-} \
  -I"$DXN/native/windows" -I"$DXN/native/directx" -I"$DXN/native" -I"$GEN" \
  -I"$HERE/../include" -I"$HERE/../../include" "$HERE/hwd3d/hwd3d.cpp" "$HERE/hwd3d/video_codec.cpp" -L"$OUT" \
  -lhwgpu -llog -ldl -landroid -lmediandk -nostdlib++ -lc++_shared -Wl,-z,max-page-size=16384 -o "$OUT/libhwd3d.so"
# Built-in DXVK = our Android DXVK-Sarek build (version-stamped *_builtin.so so a second
# games DXVK build can load alongside it in the same process).
SAREK_STAGE=${SAREK_STAGE:-/Volumes/Storage/.t3/projects/hyperwin-dxvk/work/stage-sarek-1.14.1-builtin}
rm -f "$OUT"/libdxvk_*.so
for l in dxgi d3d11 d3d10core d3d9 d3d8; do
  cp "$SAREK_STAGE/libdxvk_${l}_builtin.so" "$OUT/"
done
cp "$GFX/lib/arm64-v8a/libgfxstream_backend.so" "$GFX/lib/arm64-v8a/libc++_shared.so" "$OUT/"
ls -la "$OUT"
# ring_test for the phone's shell: adb push gpu/work/android/arm64-v8a /data/local/tmp/hwgpu, then
# LD_LIBRARY_PATH=/data/local/tmp/hwgpu /data/local/tmp/hwgpu/ring_test
"$CXX" -std=c++17 -O1 -g -fPIE -pie -Wall -Wextra -Wno-missing-field-initializers \
  -I"$HERE/../include" -I"$HERE/../../include" -I"$GFX/include" "$HERE/ring_test.cpp" \
  -L"$OUT" -lhwgpu -lgfxstream_backend -llog -landroid -nostdlib++ -lc++_shared -o "$OUT/ring_test"
# The wrapper driver core with no layers (icd/passthrough.cpp), for checking the core on the phone:
#   ANDROID_EMU_VK_LOADER_PATH=/data/local/tmp/hwgpu/libvulkan_passthrough.so ./ring_test
# Real wrappers add a layer module in place of passthrough.cpp. HWGPU_VK_DRIVER picks the driver underneath.
MESA_INC=$HERE/../work/mesa/include   # Vulkan headers; gpu/guest/mesa/build.sh fetches them
bash "$HERE/icd/fsr1/build.sh"
"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wextra -DVK_NO_PROTOTYPES -I"$MESA_INC" \
  "$HERE/icd/wrap.cpp" "$HERE/icd/passthrough.cpp" "$SHA_OBJ" -llog -ldl -nostdlib++ -lc++_shared \
  -Wl,-z,max-page-size=16384 -o "$OUT/libvulkan_passthrough.so"

# libvulkan_bcn.so (icd/bcn.cpp) and the BC compute layer it loads, bcn_layer
# (github.com/Pipetto-crypto/bcn_layer, MIT), built unchanged. Needs glslc and xxd.
BCN=$HERE/../work/bcn_layer
BCN_REV=923623132fbc83c072ef15747ab6e0a8de96cf8c
if [ ! -d "$BCN/.git" ]; then
  git init -q "$BCN"
  git -C "$BCN" fetch -q --depth 1 https://github.com/Pipetto-crypto/bcn_layer.git "$BCN_REV"
  git -C "$BCN" checkout -q FETCH_HEAD
  # The features it strips at device creation lived in a block that had ended, and only requests
  # through pEnabledFeatures were stripped, not through VkPhysicalDeviceFeatures2 (Zink, DXVK).
  git -C "$BCN" apply "$HERE/icd/bcn_layer.patch"
fi
BCN_GEN=$HERE/../work/bcn-build
mkdir -p "$BCN_GEN"
for s in s3tc s3tc_iv rgtc rgtc_iv bc6 bc6_iv bc7 bc7_iv; do
  glslc "$BCN/src/$s.comp" -o "$BCN_GEN/$s.spv"
  (cd "$BCN_GEN" && xxd -i "$s.spv" > "${s}_spv.h")
done
"$CXX" -std=c++17 -O2 -fPIC -shared -I"$BCN_GEN" -I"$BCN/src" -I"$MESA_INC" \
  "$BCN"/src/{bcn_layer,image,buffer,bcn,command_buffer,queue,fence,logger}.cpp \
  -llog -nostdlib++ -lc++_shared -Wl,-z,max-page-size=16384 -o "$OUT/libbcn_layer.so"
"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wextra -DVK_NO_PROTOTYPES -I"$MESA_INC" \
  "$HERE/icd/wrap.cpp" "$HERE/icd/bcn.cpp" "$SHA_OBJ" -llog -ldl -nostdlib++ -lc++_shared \
  -Wl,-z,max-page-size=16384 -o "$OUT/libvulkan_bcn.so"
# bctest: one BC1 block through a wrapper, read back. ./bctest ./libvulkan_bcn.so
"$CXX" -std=c++17 -O1 -fPIE -pie -Wall -DVK_NO_PROTOTYPES -I"$MESA_INC" "$HERE/icd/bctest.cpp" -ldl \
  -nostdlib++ -lc++_shared -o "$OUT/bctest"

# libvulkan_vkcap.so: triggered raw-Vulkan capture wrapper (captures DXVK -> MaliVK calls for a named game)
# vkreplay: stand-alone off-screen adb shell replay tool (runs with HyperWin closed)
"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wextra -Wno-missing-field-initializers -DVK_NO_PROTOTYPES -I"$MESA_INC" \
  "$HERE/icd/wrap.cpp" "$HERE/icd/vkcap.cpp" "$SHA_OBJ" -llog -ldl -nostdlib++ -lc++_shared \
  -Wl,-z,max-page-size=16384 -o "$OUT/libvulkan_vkcap.so"
"$CXX" -std=c++17 -O2 -fPIE -pie -Wall -Wextra -Wno-missing-field-initializers -DVK_NO_PROTOTYPES -I"$MESA_INC" \
  "$HERE/icd/vkreplay.cpp" -ldl -nostdlib++ -lc++_shared -o "$OUT/vkreplay"

# Optional MaliVK wrapper (from ../malivk/out/libvulkan_malivk.so)
MALIVK=${MALIVK:-/Volumes/Storage/.t3/projects/malivk/out/libvulkan_malivk.so}
if [ -f "$MALIVK" ]; then
  cp "$MALIVK" "$OUT/libvulkan_malivk.so"
else
  # Do not leave a stale wrapper in the APK after its source artifact is removed.
  rm -f "$OUT/libvulkan_malivk.so"
fi

# GPU PhysX's phone side (physx/, its own thread's build, frozen in gpu/work/physx): libhwgpu.so hands it the
# channels that open with the PhysX magic, as it hands HwD3D channels to libhwd3d.so.
HWPHYSX=${HWPHYSX:-$HERE/../work/physx/libhwphysx.so}
rm -f "$OUT/libhwphysx.so"
[ -f "$HWPHYSX" ] && cp "$HWPHYSX" "$OUT/libhwphysx.so" && chmod u+w "$OUT/libhwphysx.so"

# libvulkan_vortek.so (icd/vortek.cpp): Vortek's Mali workarounds. Vortek's SPIR-V passes,
# shader_inspector.c, are built unchanged from winlator-app (LGPL-2.1) against icd/vortek_shim.
VSRC=$HERE/../work/vortek-src
VREV=ecd5ab2980de79eb955621cef26a3b4672013875
VURL=https://raw.githubusercontent.com/brunodev85/winlator-app/$VREV/app/src/main/cpp
mkdir -p "$VSRC"
for f in vortekrenderer/src/shader_inspector.c vortekrenderer/include/shader_inspector.h \
         vortekrenderer/include/spirv.h winlator/include/arrays.h winlator/src/arrays.c \
         winlator/include/string_utils.h winlator/include/winlator.h; do
  [ -f "$VSRC/$(basename $f)" ] || curl -sfL -o "$VSRC/$(basename $f)" "$VURL/$f"
done
CC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android31-clang
for f in shader_inspector arrays; do
  "$CC" -O2 -fPIC -fvisibility=hidden -w -DVK_NO_PROTOTYPES -I"$HERE/icd/vortek_shim" -I"$VSRC" -I"$MESA_INC" \
    -c "$VSRC/$f.c" -o "$VSRC/$f.o"
done
"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wextra -DVK_NO_PROTOTYPES -I"$MESA_INC" \
  "$HERE/icd/wrap.cpp" "$HERE/icd/vortek.cpp" "$VSRC/shader_inspector.o" "$VSRC/arrays.o" "$SHA_OBJ" \
  -llog -ldl -nostdlib++ -lc++_shared -Wl,-z,max-page-size=16384 -o "$OUT/libvulkan_vortek.so"
# scaledtest: a triangle from SSCALED vertices through a wrapper. ./scaledtest ./libvulkan_vortek.so
SHD=$HERE/../work/shaders
mkdir -p "$SHD"
glslc -mfmt=num "$HERE/icd/scaled.vert" -o "$SHD/scaled.vert.inc"
glslc -mfmt=num "$HERE/icd/scaled.frag" -o "$SHD/scaled.frag.inc"
"$CXX" -std=c++17 -O1 -fPIE -pie -Wall -Wno-missing-field-initializers -DVK_NO_PROTOTYPES -I"$MESA_INC" -I"$SHD" \
  "$HERE/icd/scaledtest.cpp" -ldl -nostdlib++ -lc++_shared -o "$OUT/scaledtest"
# spvtest: builds one pipeline from two SPIR-V files on the phone's own driver (adb shell), to find what a
# driver's shader compiler crashes on. ./spvtest libvulkan.so vertex.spv fragment.spv
"$CXX" -std=c++17 -O1 -fPIE -pie -Wall -Wno-missing-field-initializers -DVK_NO_PROTOTYPES -I"$MESA_INC" \
  "$HERE/icd/spvtest.cpp" -ldl -static-libstdc++ -o "$OUT/spvtest"
# A stand-in libhardware.so (icd/libhardware_stub.c), so drivers built as HAL modules load from the app.
"$CC" -O2 -fPIC -shared -Wall -Wl,-soname,libhardware.so -Wl,-z,max-page-size=16384 \
  "$HERE/icd/libhardware_stub.c" -o "$OUT/libhardware.so"
