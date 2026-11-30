#!/bin/bash
# Builds the probe (probe.cpp), installed by hand as hwtriton_umd.dll, into gpu/work/triton-out/pkg, the way gpu/guest/hwd3d/build-umd.sh
# builds the real driver. ARM64 only.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/../../../..
W=$(sh "$ROOT/gpu/guest/wddm/fetch-wdk.sh")
K=$ROOT/$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
S=$ROOT/$W/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0
OUT=$ROOT/gpu/work/triton-out/pkg
mkdir -p "$OUT"
"$ROOT/gpu/guest/arm64x/clang++" -std=c++17 -O2 -Wall -Wno-unused-function -Wno-microsoft-anon-tag -Wno-missing-field-initializers \
  -Wno-ignored-attributes -Wno-pragma-pack -D_WIN32_WINNT=0x0A00 -I"$ROOT/gpu/work/umd-gen" -I"$HERE/../upstream/shared" -I"$HERE/../hw" -I"$ROOT/include" -I"$ROOT/gpu/include" \
  -idirafter "$K/um" -idirafter "$K/shared" -idirafter "$S/um" -idirafter "$S/shared" \
  -shared -static -o "$OUT/hwtriton_umdprobe.dll" "$HERE/probe.cpp" "$HERE/probe.def" -Wl,--entry,DllMain -ladvapi32
ls -l "$OUT/hwtriton_umdprobe.dll"
