#!/bin/bash
# Builds pxvk's phone side: pxvk at a pinned revision plus android.patch.
# replace.cpp holds our own programs for kernels that cannot be translated as written.
#   physx/build.sh          Android arm64 (NDK) into physx/build/android
#   physx/build.sh host     the same for this Mac (testing over MoltenVK), into physx/build/host
#   physx/build.sh phone <serial>   runs the built Android checks off screen (ask for a GPU gap first):
#                       pushes to /data/local/tmp/hwphysx, logs start and end, removes the folder after.
#                       PTX comes from physx/local/ptx (your own PhysX install; never committed).
# Output: phonecheck, pxvk-warptest, pxvk-opcheck (run with --cpu-reference), pxvk-ptxc (host only).
# pxvk: https://github.com/Peter0x44/pxvk, MIT or Apache-2.0; its licences stay in physx/build/pxvk.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build

if [ "${1:-}" = phone ]; then
  A="adb -s ${2:?device serial}" D=/data/local/tmp/hwphysx
  mkdir -p local/phone results
  cleanup() { # the pushed PTX is NVIDIA's: it must not stay on the phone
    $A shell "rm -rf $D; if [ -e $D ]; then echo 'cleanup: $D STILL THERE'; else echo 'cleanup: $D removed'; fi" |
      tee -a results/phone-runs.log
  }
  trap cleanup EXIT
  trap 'exit 130' INT TERM
  $A shell "rm -rf $D; mkdir -p $D/bl2 $D/v280"
  O=${PHYSX_OUT:-build/android-dev}
  $A push $O/{ringtest-direct,phonecheck,pxvk-opcheck,phonecheck-ring,ringtest,hwphysx-server,libnvcuda.so,libcudart.so} $D/ >/dev/null
  $A push local/ptx/6FE164B5308A/PhysXCore/*.ptx $D/bl2/ >/dev/null
  $A push local/ptx/v2.8.0/PhysXCore/*.ptx $D/v280/ >/dev/null
  run() { # name seconds command
    echo "$1: start $(date '+%F %T')" | tee -a results/phone-runs.log
    rc=0
    $A shell "cd $D && PXVK_CACHE_DIR=off timeout $2 $3 2>&1" > local/phone/$1.txt || rc=$?
    echo "$1: end $(date '+%F %T'), exit $rc" | tee -a results/phone-runs.log
  }
  # Edit this list for the question at hand; keep the device-side limits under 10 minutes in total.
  # The loopback harness: guest front end and phone decoder as two processes over the stand-in ring.
  R="env HWPHYSX_SERVER=$D/hwphysx-server HWPHYSX_DIR=$D LD_LIBRARY_PATH=$D"
  # The binaries in PHYSX_OUT through the harness, the phone side being the app's own libhwphysx.so
  # (host/loadtest.cpp: built into build/loadtest by hand, with a stand-in libhwgpu.so).
  $A push $O/libhwphysx.so build/loadtest/libhwgpu.so build/loadtest/hwphysx-loader $D/ >/dev/null
  L="env HWPHYSX_SERVER=$D/hwphysx-loader HWPHYSX_DIR=$D LD_LIBRARY_PATH=$D"
  run so-hashes 20 "sha256sum libhwphysx.so"
  run so-ringtest 55 "$L ./ringtest"
  run so-smoke 40 "$L ./phonecheck-ring smoke"
  run so-sort 40 "$L ./phonecheck-ring sort bl2/fatbin_0005.ptx"
  run so-opcheck 55 "$L HWPHYSX_GUEST=$D/libnvcuda.so ./pxvk-opcheck --count 4096"
  exit 0
fi

fetch() { # directory url revision
  if [ ! -d "build/$1/.git" ]; then
    git init -q "build/$1"
    git -C "build/$1" fetch -q --depth 1 "$2" "$3"
    git -C "build/$1" checkout -q FETCH_HEAD
  fi
}
fetch pxvk https://github.com/Peter0x44/pxvk c6720550fc51a19391bf1ea7b96c19e3dd3c7e30
fetch SPIRV-Headers https://github.com/KhronosGroup/SPIRV-Headers.git 29981f65241605e08b0ede4cfeb999fe3b723c6a
fetch Vulkan-Headers https://github.com/KhronosGroup/Vulkan-Headers.git e3b1eec08173d6b825cd3ac88c885a63b621504a
fetch volk https://github.com/zeux/volk.git 776893306c5d3b22b6185b5d4a258b81d94572bf
git -C build/pxvk apply --reverse --check ../../android.patch 2>/dev/null || git -C build/pxvk apply ../../android.patch

P=build/pxvk
if [ "${1:-}" = host ]; then
  OUT=build/host
  CXX=clang++ CC=clang
  LINK=""
else
  # build/android/libhwphysx.so has been handed to the app's integration: nothing is built over it. A new
  # one is built elsewhere and replaces it only after its path and hash have been told.
  OUT=${PHYSX_OUT:-build/android-dev}
  case "$OUT" in build/android|build/android-spin200) echo "$OUT is handed over: set PHYSX_OUT elsewhere" >&2; exit 1;; esac
  NDK=${ANDROID_NDK:-$(ls -d "$HOME"/Library/Android/sdk/ndk/29.* | tail -1)}
  BIN=$(ls -d "$NDK"/toolchains/llvm/prebuilt/*/bin)
  CXX=$BIN/aarch64-linux-android31-clang++ CC=$BIN/aarch64-linux-android31-clang
  LINK="-static-libstdc++ -ldl"
fi
mkdir -p $OUT
INC="-I. -Ishim -I$P/src/ptx -I$P/src/vk -I$P/src/runtime -Ibuild/SPIRV-Headers/include -Ibuild/Vulkan-Headers/include -Ibuild/volk"
FLAGS="-O2 -fPIC -DVK_NO_PROTOTYPES -Wno-ignored-attributes $INC"

$CC $FLAGS -c build/volk/volk.c -o $OUT/volk.o
objs=""
for f in replace.cpp $P/src/ptx/{cfg,compiler,fatbin,parser}.cpp $P/src/vk/device.cpp $P/src/runtime/runtime.cpp shim/loader.cpp; do
  o=$OUT/$(basename "$f" .cpp).o
  $CXX -std=c++17 $FLAGS -c "$f" -o "$o"
  objs="$objs $o"
done
rm -f $OUT/libpxvk.a
ar_tool=ar
[ "$OUT" != build/host ] && ar_tool=$BIN/llvm-ar
$ar_tool rcs $OUT/libpxvk.a $objs $OUT/volk.o

# The loopback harness: the guest front end (our nvcuda and cudart over a stand-in ring) and the phone's
# server, as two processes. physx/build.sh [host] then runs with HWPHYSX_SERVER and HWPHYSX_GUEST.
RING="-Iwire -Iguest -I../gpu/include"
SO=so
[ "$OUT" = build/host ] && SO=dylib
# Android records a library by its soname; without one it records the build path.
soname() { if [ $SO = so ]; then echo "-Wl,-soname,$1.so"; fi; }
$CXX -std=c++17 $FLAGS $RING -DHWX_STANDIN -shared -fPIC guest/nvcuda.cpp guest/channel.cpp $LINK -o $OUT/libnvcuda.$SO $(soname libnvcuda)
$CXX -std=c++17 $FLAGS $RING -shared -fPIC guest/cudart.cpp $OUT/libnvcuda.$SO $LINK -o $OUT/libcudart.$SO $(soname libcudart)
$CXX -std=c++17 $FLAGS $RING -DHWX_STANDIN host/server.cpp $OUT/libpxvk.a $LINK -pthread -o $OUT/hwphysx-server
$CXX -std=c++17 $FLAGS $RING guest/ringtest.cpp $OUT/libcudart.$SO $OUT/libnvcuda.$SO $LINK -o $OUT/ringtest
$CXX -std=c++17 $FLAGS $RING -DHWX_DIRECT guest/ringtest.cpp guest/cudart.cpp $OUT/libpxvk.a $LINK -pthread -o $OUT/ringtest-direct
$CXX -std=c++17 $FLAGS phonecheck.cpp $OUT/libnvcuda.$SO $OUT/libpxvk.a $LINK -o $OUT/phonecheck-ring
# The app's library: the decoder and pxvk, handed a channel by libhwgpu.so (integration/hwgpu_host.diff).
# It names libhwgpu.so as needed (for the heap grants), through an empty stand-in at link time only.
if [ "$OUT" != build/host ]; then
  printf 'extern "C" void *hwgpu_host_heap_grant(unsigned, unsigned long, unsigned long *) { return 0; }\nextern "C" void hwgpu_host_heap_free(void *) {}\n' > $OUT/hwgpu_link.cpp
  mkdir -p $OUT/link
  $CXX -shared -fPIC $OUT/hwgpu_link.cpp -Wl,-soname,libhwgpu.so -nostdlib++ -o $OUT/link/libhwgpu.so
  $CXX -std=c++17 $FLAGS $RING -shared -fvisibility=hidden -Wl,-soname,libhwphysx.so host/server.cpp $OUT/libpxvk.a -L$OUT/link -lhwgpu \
    $LINK -llog -Wl,--exclude-libs,ALL -Wl,-z,max-page-size=16384 -o $OUT/libhwphysx.so
fi

link() { $CXX -std=c++17 $FLAGS "$1" $OUT/libpxvk.a $LINK -o "$OUT/$2"; }
link phonecheck.cpp phonecheck
link $P/tools/warptest/main.cpp pxvk-warptest
link $P/tools/opcheck/main.cpp pxvk-opcheck
[ "$OUT" = build/host ] && link $P/tools/ptxc/main.cpp pxvk-ptxc
ls -l $OUT/phonecheck $OUT/pxvk-warptest $OUT/pxvk-opcheck
