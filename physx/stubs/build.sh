#!/bin/bash
# The load-order test stubs (32-bit): cudart32_65.dll, nvcuda.dll, nvapi.dll and probe.exe, into
# physx/build/stubs. Needs llvm-mingw (set LLVM_MINGW) and physx/build/pxvk (physx/build.sh fetches it).
# PhysX imports the CUDA names undecorated, hence --kill-at.
set -euo pipefail
cd "$(dirname "$0")"
T=${LLVM_MINGW:-/Volumes/Storage/.t3/projects/hyperwin/build/third_party/win/llvm-mingw}/bin
CC=$T/i686-w64-mingw32-clang CXX=$T/i686-w64-mingw32-clang++ RES=$T/i686-w64-mingw32-windres
O=../build/stubs
mkdir -p $O
rc() { $RES -DNAME="\\\"$1\\\"" -DDESCRIPTION="\\\"HyperWin load-order test stub, logs calls only\\\"" version.rc "$O/$1.res.o"; }
rc nvcuda.dll; rc nvapi.dll; rc cudart32_65.dll
DLL="-shared -static -O2 -Wl,--kill-at"
$CC $DLL nvcuda.c "$O/nvcuda.dll.res.o" -o $O/nvcuda.dll -Wl,--out-implib,$O/libnvcuda.a -luser32
$CXX -O2 -c ../build/pxvk/src/runtime/nvapi.cpp -Dnvapi_QueryInterface=pxvk_QueryInterface -o $O/nvapi_pxvk.o
$CXX $DLL nvapi_log.cpp $O/nvapi_pxvk.o "$O/nvapi.dll.res.o" -o $O/nvapi.dll -Wl,--out-implib,$O/libnvapi.a -luser32
$CC $DLL -Wno-return-type cudart.c "$O/cudart32_65.dll.res.o" -o $O/cudart32_65.dll $O/libnvcuda.a $O/libnvapi.a -luser32
$CC -O2 -static probe.c -o $O/probe.exe
"$T/llvm-strip" $O/nvcuda.dll $O/nvapi.dll $O/cudart32_65.dll $O/probe.exe
ls -l $O/*.dll $O/probe.exe
