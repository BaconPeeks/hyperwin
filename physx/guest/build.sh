#!/bin/bash
# The 32-bit Windows front end into physx/build/guest: nvcuda.dll, nvapi.dll and our CUDA runtime under
# each name in CUDART_NAMES (which names a game needs depends on the PhysX core it loads).
#   CUDART_NAMES="cudart32_65.dll" physx/guest/build.sh      needs llvm-mingw (LLVM_MINGW) and physx/build/pxvk
set -euo pipefail
cd "$(dirname "$0")/.."
T=${LLVM_MINGW:-/Volumes/Storage/.t3/projects/hyperwin/build/third_party/win/llvm-mingw}/bin
CXX=$T/i686-w64-mingw32-clang++ RES=$T/i686-w64-mingw32-windres
NAMES=${CUDART_NAMES:-cudart32_65.dll}
P=build/pxvk
# build/guest has been handed to the integration: later builds go elsewhere.
O=${PHYSX_GUEST_OUT:-build/guest-dev}
case "$O" in build/guest|build/guest-spin200|build/guest-triton|build/guest-globals) echo "$O is handed over: set PHYSX_GUEST_OUT elsewhere" >&2; exit 1;; esac
mkdir -p $O
rc() { $RES -DNAME="\\\"$1\\\"" -DDESCRIPTION="\\\"HyperWin GPU PhysX: $2\\\"" stubs/version.rc "$O/$1.res.o"; }
# The channel is the shipping driver's (hwtriton), taken from HyperWin's tree as it is (HYPERWIN: the tree
# that has it). Its folder comes before include/, where the older driver's hww_user.h has the same name.
H=${HYPERWIN:-..}
G=$H/gpu/guest
[ -f $G/hwd3d/triton/hww_user.h ] || { echo "no hwtriton transport under $H: set HYPERWIN" >&2; exit 1; }
# d3dkmthk.h is the Windows SDK's and WDK's, as the Direct3D driver's build has it (gpu/guest/wddm/fetch-wdk.sh).
W=${HYPERWIN_WDK:-$H/gpu/work/wdk}
KITS=""
for d in "$W"/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0/{um,shared} "$W"/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0/{um,shared}; do
  [ -d "$d" ] || { echo "no $d: set HYPERWIN_WDK" >&2; exit 1; }
  KITS="$KITS -idirafter $d"
done
FLAGS="-std=c++17 -O2 -D_WIN32_WINNT=0x0A00 -Iwire -Iguest -I$G/hwd3d/triton -I$G/triton/upstream/shared -I$G/triton/hw -I$H/include -I$H/gpu/include -I$G/hwd3d -I$P/src/runtime -Wno-microsoft-anon-tag -Wno-pragma-pack -Wno-ignored-attributes -Wno-missing-braces$KITS"
DLL="-shared -static -Wl,--kill-at,--enable-stdcall-fixup"
rc nvcuda.dll "CUDA calls forwarded to the phone"
$CXX $FLAGS $DLL guest/nvcuda.cpp guest/channel.cpp $O/nvcuda.dll.res.o -o $O/nvcuda.dll -Wl,--out-implib,$O/libnvcuda.a -lgdi32 -luser32
rc nvapi.dll "reports one GPU to PhysX"
$CXX $FLAGS $DLL $P/src/runtime/nvapi.cpp $O/nvapi.dll.res.o -o $O/nvapi.dll -Wl,--out-implib,$O/libnvapi.a -luser32
# The runtime imports nvapi as well as nvcuda, so both are loaded before PhysXDevice asks for them.
printf 'extern "C" void *__cdecl nvapi_QueryInterface(unsigned);\nextern "C" void *const hwx_keep_nvapi = (void *)&nvapi_QueryInterface;\n' > $O/keep.cpp
for name in $NAMES; do
  rc $name "stand-in for the CUDA runtime"
  $CXX $FLAGS $DLL guest/cudart.cpp $O/keep.cpp $O/$name.res.o -o $O/$name $O/libnvcuda.a $O/libnvapi.a
done
# ringtest.exe: the first check in Windows, over the real channel, with no PhysX.
$CXX $FLAGS -Wl,--enable-stdcall-fixup guest/ringtest.cpp $O/cudart32_65.dll $O/libnvcuda.a -static -o $O/ringtest.exe
"$T/llvm-strip" $O/*.dll $O/ringtest.exe
ls -l $O/*.dll $O/ringtest.exe
