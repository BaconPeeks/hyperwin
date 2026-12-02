#!/bin/bash
# Builds HwGL's Mesa Zink desktop OpenGL host backend (libhwgl_zink.so) for Android arm64.
set -euo pipefail
[ -d /opt/homebrew/opt/bison/bin ] && export PATH="/opt/homebrew/opt/bison/bin:$PATH"
[ -d /usr/local/opt/bison/bin ] && export PATH="/usr/local/opt/bison/bin:$PATH"
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
WORK=$ROOT/gpu/work
REV=e0856f57b87dd9731a4b738ea739d0b163a31510
NDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}/ndk/27.2.12479018
TC=$NDK/toolchains/llvm/prebuilt/darwin-x86_64
M=$WORK/mesa-android
B=$WORK/mesa-android-build
PATCH=$ROOT/gpu/host/hwpipe/zink-android.patch
OUT=$WORK/android/arm64-v8a

if [ ! -d "$M" ]; then
  git -C "$WORK/mesa" worktree add --detach "$M" "$REV"
  git -C "$M" apply "$PATCH"
else
  # Re-sync patch cleanly if upstream head matches REV and diff differs
  CUR_DIFF=$(git -C "$M" diff || true)
  WANT_DIFF=$(cat "$PATCH")
  if [ "$CUR_DIFF" != "$WANT_DIFF" ]; then
    git -C "$M" checkout -- .
    git -C "$M" apply "$PATCH"
  fi
fi

cat > "$WORK/mesa-android.ini.tmp" <<INI
[binaries]
c = '$TC/bin/aarch64-linux-android31-clang'
cpp = '$TC/bin/aarch64-linux-android31-clang++'
ar = '$TC/bin/llvm-ar'
strip = '$TC/bin/llvm-strip'
pkg-config = 'false'
[built-in options]
c_args = ['-ftls-model=global-dynamic']
cpp_args = ['-ftls-model=global-dynamic']
c_link_args = ['-Wl,-z,max-page-size=16384']
cpp_link_args = ['-Wl,-z,max-page-size=16384']
[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
INI
if ! cmp -s "$WORK/mesa-android.ini.tmp" "$WORK/mesa-android.ini" 2>/dev/null; then
  mv "$WORK/mesa-android.ini.tmp" "$WORK/mesa-android.ini"
else
  rm -f "$WORK/mesa-android.ini.tmp"
fi

if [ ! -d "$B" ]; then
  meson setup "$B" "$M" --cross-file "$WORK/mesa-android.ini" \
    -Dgallium-drivers=zink -Dvulkan-drivers= -Dplatforms= \
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dllvm=disabled \
    -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled \
    -Dopengl=true -Dgles1=disabled -Dgles2=enabled -Dshared-glapi=enabled \
    -Dbuild-tests=false -Dtools= -Dbuildtype=release -Dexpat:default_library=static
else
  meson configure "$B" -Dexpat:default_library=static >/dev/null 2>&1 || true
fi

LIBS=(
  src/mesa/libmesa.a
  src/mesa/glapi/shared-glapi/libglapi.a
  src/gallium/drivers/zink/libzink.a
  src/gallium/auxiliary/libgallium.a
  src/gallium/auxiliary/libgalliumvl_stub.a
  src/compiler/glsl/libglsl.a
  src/compiler/glsl/glcpp/libglcpp.a
  src/compiler/glsl/libglsl_util.a
  src/compiler/nir/libnir.a
  src/compiler/spirv/libvtn.a
  src/compiler/libcompiler.a
  src/vulkan/util/libvulkan_util.a
  src/util/libmesa_util.a
  src/util/libmesa_util_simd.a
  src/util/blake3/libblake3.a
  src/util/libxmlconfig.a
  src/util/libparson.a
  src/c11/impl/libmesa_util_c11.a
)

ninja -C "$B" "${LIBS[@]}"

# Handle expat whether meson built static .a or shared .so
EXPAT_ARG=()
if ninja -C "$B" subprojects/expat-2.5.0/libexpat.a 2>/dev/null; then
  EXPAT_ARG=("$B/subprojects/expat-2.5.0/libexpat.a")
else
  ninja -C "$B" subprojects/expat-2.5.0/libexpat.so
  cp "$B/subprojects/expat-2.5.0/libexpat.so" "$OUT/"
  EXPAT_ARG=("$OUT/libexpat.so")
fi

mkdir -p "$OUT" "$WORK/hwgl-obj"
L=()
for f in "${LIBS[@]}"; do L+=("$B/$f"); done

"$TC/bin/aarch64-linux-android31-clang" -O2 -fPIC -std=gnu11 -Wall -Wno-unused-function \
  -ftls-model=global-dynamic -fvisibility=hidden \
  -DHAVE_PTHREAD -DUSE_GCC_ATOMIC_BUILTINS -DHAVE_ENDIAN_H -DHAVE_STRUCT_TIMESPEC \
  -DHAVE___BUILTIN_UNREACHABLE -DHAVE_FUNC_ATTRIBUTE_VISIBILITY -DHAVE_FUNC_ATTRIBUTE_FLATTEN \
  -DHAVE_FUNC_ATTRIBUTE_UNUSED \
  -I"$ROOT/include" -I"$ROOT/gpu/include" -I"$ROOT/gpu/host" \
  -I"$M/src/gallium/include" -I"$M/include" -I"$M/src" -I"$M/src/mesa" -I"$M/src/mesa/glapi" -I"$M/src/gallium/auxiliary" \
  -I"$B/src" -I"$B/src/mesa" \
  -c "$HERE/driver_zink.c" -o "$WORK/hwgl-obj/driver_zink.o"

# Note --undefined=_mesa_glapi_get_proc_address / zink_create_screen / st_api_create_context not needed
# because driver_zink.o references them directly; --start-group resolves cyclic static libs cleanly.
"$TC/bin/aarch64-linux-android31-clang++" -shared -fPIC -static-libstdc++ \
  -Wl,--no-undefined -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1 \
  -Wl,--version-script="$HERE/hwgl_driver.map" \
  -o "$OUT/libhwgl_zink.so" "$WORK/hwgl-obj/driver_zink.o" \
  -Wl,--start-group "${L[@]}" -Wl,--end-group "${EXPAT_ARG[@]}" \
  -L"$OUT" -lhwgpu -lm -ldl -llog -lz -landroid

ls -l "$OUT/libhwgl_zink.so"
