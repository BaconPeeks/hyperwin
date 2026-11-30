#!/bin/sh
# Builds gpu/work/triton-out/pkg: hwtriton.sys (the Triton kernel driver on HyperWin's transport,
# README.md) and its INF. clang and lld-link on this machine, WDK headers and import libraries from
# gpu/work/wdk (gpu/guest/wddm/fetch-wdk.sh). Signed with the test certificate, like hwgpuw.sys.
#   gpu/guest/triton/build.sh
set -eu
cd "$(dirname "$0")/../../.."
HERE=gpu/guest/triton
W=$PWD/$(sh gpu/guest/wddm/fetch-wdk.sh)
K=$W/microsoft.windows.wdk.arm64/c/Include/10.0.26100.0
S=$W/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0
L=$W/microsoft.windows.wdk.arm64/c/Lib/10.0.26100.0/km/ARM64
OUT=gpu/work/triton-out
CERT=${TESTCERT:-build/testcert}   # the test certificate is not in git; a worktree names the main checkout's
mkdir -p "$OUT/obj" "$OUT/pkg"
OBJS=
for f in $HERE/upstream/viogpu3d/*.cpp $HERE/upstream/common/*.cpp $HERE/hw/*.cpp; do
  o=$OUT/obj/$(basename "$f" .cpp).o
  # -fno-aligned-allocation: MSVC's kernel builds free an over-aligned object with the plain delete.
  # -fno-optimize-sibling-calls: a tail call leaves no frame, and the crash record (hw/hwentry.cpp) is a
  # call stack. hwtriton.map names the frames.
  clang++ --target=aarch64-pc-windows-msvc -fms-extensions -fms-compatibility -fms-compatibility-version=19.30 \
    -std=c++20 -nostdinc -ffreestanding -fno-stack-protector -fno-builtin -fno-exceptions -fno-rtti -fno-aligned-allocation -fno-optimize-sibling-calls \
    -O2 -w -D_ARM64_ -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINNT=1 -DNT_INST=0 -DHWTRITON=1 \
    -isystem "$(clang -print-resource-dir)/include" -isystem "$K/km" -isystem "$K/shared" -isystem "$K/km/crt" \
    -isystem "$S/shared" -idirafter "$S/um" -idirafter "$K/um" \
    -Iinclude -Igpu/include -I$HERE/hw -I$HERE/upstream/common -I$HERE/upstream/shared -I$HERE/upstream/viogpu3d -I$HERE/upstream/VirtIO \
    -include $HERE/hw/hwshim.h -c "$f" -o "$o"
  OBJS="$OBJS $o"
done
lld-link /driver /subsystem:native /entry:HwDriverEntry /machine:arm64 /nodefaultlib /release /tsaware:no /integritycheck \
  /map:"$OUT/hwtriton.map" /out:"$OUT/hwtriton.unsigned.sys" $OBJS "$L/ntoskrnl.lib" "$L/hal.lib" "$L/wmilib.lib" "$L/displib.lib" \
  "$L/aux_klib.lib" "$L/BufferOverflowFastFailK.lib" "$L/libcntpr.lib" "$L/ntstrsafe.lib"
osslsigncode sign -certs "$CERT/hyperwin-test.crt" -key "$CERT/hyperwin-test.key" -h sha256 \
  -n "HyperWin GPU (Triton)" -in "$OUT/hwtriton.unsigned.sys" -out "$OUT/pkg/hwtriton.sys.new" >/dev/null
mv "$OUT/pkg/hwtriton.sys.new" "$OUT/pkg/hwtriton.sys"
H=$(shasum -a 256 "$OUT/pkg/hwtriton.sys" | cut -c1-8)
sed "s/^DriverVer *=.*/DriverVer   = 11\/26\/2026,0.1.$((0x$(echo $H | cut -c1-4))).$((0x$(echo $H | cut -c5-8)))/" \
  $HERE/hwtriton.inf | perl -pe 's/\r?\n/\r\n/' > "$OUT/pkg/hwtriton.inf"
ls -l "$OUT/pkg"
