#!/bin/sh
# Stages what on-phone machine prep needs into app/src/main/assets/machine:
# drivers.json + driver binaries, our EFI loader, the reference BCD and the answer file template.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=$ROOT/app/src/main/assets/machine
rm -rf "$OUT"
mkdir -p "$OUT/drivers" "$OUT/efi"
[ "$ROOT/build/hwusbraw/hwusbraw.sys" -nt "$ROOT/guest/drivers/hwusbraw/hwusbraw.c" ] || sh "$ROOT/guest/drivers/hwusbraw/build.sh" >/dev/null
for f in "$ROOT/guest/drivers/hwvsinput/hwvsinput.c" "$ROOT/guest/drivers/hwvsinput/usbpad.c" "$ROOT/guest/drivers/hwvsinput/usbpad.h" "$ROOT/include/hw_abi.h"; do
  [ "$ROOT/build/hwvsinput/hwvsinput.sys" -nt "$f" ] || { sh "$ROOT/guest/drivers/hwvsinput/build.sh" >/dev/null; break; }
done
cp "$ROOT/guest/drivers/drivers.json" "$OUT/"
python3 -I - "$ROOT/guest/drivers/drivers.json" <<'PY' | while read -r f; do cp "$ROOT/$f" "$OUT/drivers/"; done
import json, sys
for d in json.load(open(sys.argv[1]))['drivers']:
    print(d['file'])
PY
cp "$ROOT/build/avf-esp/BOOTAA64.EFI" "$ROOT/build/avf-esp/GOP.EFI" "$ROOT/build/avf-esp/COMPAT.EFI" "$OUT/efi/"
cp "$ROOT/build/originals/BCD-testsigning" "$OUT/BCD"
cp "$ROOT/tools/offline/unattend.xml" "$OUT/unattend.xml"
# Guest agent, Wintun, and the certificates Windows trusts our packages by.
WIN=$ROOT/build/third_party/win
mkdir -p "$OUT/guest"
cp "$ROOT/build/agent/hwagent.exe" "$WIN/wintun/wintun/bin/arm64/wintun.dll" "$ROOT/build/testcert/hyperwin-ca.cer" "$ROOT/build/testcert/hyperwin-pkg.cer" "$OUT/guest/"
# GPU (gpu/README.md): the ring driver and direct-channel Vulkan driver Windows apps load.
[ -f "$ROOT/gpu/work/direct/hwgpu.sys" ] || sh "$ROOT/gpu/guest/direct/build.sh"
[ -f "$ROOT/gpu/work/out/hwvk/vulkan_hwvk.dll" ] && [ -f "$ROOT/gpu/work/out/hwvk/vulkan_hwvk_x86.dll" ] || bash "$ROOT/gpu/guest/hwvk/build.sh"
[ -f "$ROOT/gpu/work/out/hwgl/hwopengl.dll" ] && [ -f "$ROOT/gpu/work/out/hwgl/hwopengl_x86.dll" ] || bash "$ROOT/gpu/guest/hwgl/build.sh"
[ -f "$ROOT/gpu/work/out/vulkan-1.dll" ] && [ -f "$ROOT/gpu/work/out/vulkan-1_x86.dll" ] || bash "$ROOT/gpu/guest/loader/build.sh"
[ -f "$ROOT/gpu/work/out/dx/vkd3d/d3d12.dll" ] || bash "$ROOT/gpu/guest/dx/build.sh"
mkdir -p "$OUT/guest/gpu"
cp "$ROOT/gpu/work/direct/hwgpu.sys" "$ROOT/gpu/work/out/hwvk/vulkan_hwvk.dll" "$ROOT/gpu/work/out/hwvk/vulkan_hwvk.json" \
   "$ROOT/gpu/work/out/vulkan-1.dll" "$ROOT/gpu/work/out/vulkan-1_x86.dll" "$OUT/guest/gpu/"
# The input driver too, so machines made before a change get it (gpu-install.cmd swaps it in;
# it loads at the next start). New machines already have it from drivers.json.
cp "$ROOT/build/hwvsinput/hwvsinput.sys" "$OUT/guest/gpu/"
# Speakers and microphone (audio/README.md), and the touch screen and touchpad (mouse/README.md).
# Windows only installs these from a package with a signed catalog, which nothing here can make, so
# install-driver.ps1 makes one in Windows and signs it with the package key. hwdev.exe adds the root
# devices (Microsoft's devcon.exe may not be passed on). Each driver is built only when its sources changed: the signature carries a
# time, and a new file means every Windows reinstalls it.
PFX=$ROOT/build/testcert/hyperwin-pkg.pfx
[ -f "$PFX" ] || openssl pkcs12 -export -inkey "$ROOT/build/testcert/hyperwin-pkg.key" -in "$ROOT/build/testcert/hyperwin-pkg.crt" \
  -certfile "$ROOT/build/testcert/hyperwin-ca.crt" -passout pass:hyperwin -out "$PFX"
mkdir -p "$OUT/guest/gpu"
cp "$ROOT/guest/drivers/install-driver.ps1" "$PFX" "$OUT/guest/gpu/"
[ "$ROOT/build/hwdev/hwdev.exe" -nt "$ROOT/guest/drivers/hwdev/hwdev.c" ] || sh "$ROOT/guest/drivers/hwdev/build.sh" >/dev/null
cp "$ROOT/build/hwdev/hwdev.exe" "$OUT/guest/gpu/"
for d in hwaudio hwhid; do
  for f in "$ROOT/guest/drivers/$d/$d.c" "$ROOT/guest/drivers/$d/$d.inf" "$ROOT/include/hw_audio.h" "$ROOT/include/hw_abi.h"; do
    [ "$ROOT/build/$d/$d.sys" -nt "$f" ] || { sh "$ROOT/guest/drivers/$d/build.sh" >/dev/null; break; }
  done
  mkdir -p "$OUT/guest/gpu/$d"
  cp "$ROOT/build/$d/$d.sys" "$ROOT/build/$d/$d.inf" "$OUT/guest/gpu/$d/"
done
# Optional CPU bridge: bundled but never started by the guest installer. The app setting controls it.
for f in "$ROOT/guest/drivers/hwcpufreq/hwcpufreq.c" "$ROOT/guest/drivers/hwcpufreq/build.sh" "$ROOT/include/hw_abi.h"; do
  [ "$ROOT/build/hwcpufreq/hwcpufreq.sys" -nt "$f" ] || { sh "$ROOT/guest/drivers/hwcpufreq/build.sh" >/dev/null; break; }
done
mkdir -p "$OUT/guest/gpu/cpu-performance"
cp "$ROOT/build/hwcpufreq/hwcpufreq.sys" "$ROOT/guest/drivers/hwcpufreq/toggle.ps1" "$OUT/guest/gpu/cpu-performance/"
# The render-only GPU adapter's package (wddm/README.md): driver, INF, and the Vulkan driver the INF
# registers. Built here when its sources changed (the WDK headers are fetched into gpu/work, never kept).
for f in "$ROOT"/gpu/guest/wddm/hwgpuw.c "$ROOT"/gpu/guest/wddm/hwgpuw.inf "$ROOT"/gpu/guest/wddm/hwdisplay.inc "$ROOT"/include/hw_wddm.h "$ROOT"/gpu/include/hwgpu_ring.h "$ROOT"/gpu/guest/hwd3d/umd.cpp "$ROOT"/gpu/guest/hwd3d/umd9.inc "$ROOT"/gpu/guest/hwd3d/umd12.inc "$ROOT"/gpu/guest/hwd3d/wire.h \
  "$ROOT"/gpu/work/out/hwvk/vulkan_hwvk.dll "$ROOT"/gpu/work/out/hwvk/vulkan_hwvk_x86.dll; do
  [ "$ROOT/build/hwgpuw/pkg/hwgpuw.sys" -nt "$f" ] || { sh "$ROOT/gpu/guest/wddm/build.sh" >/dev/null; break; }
done
mkdir -p "$OUT/guest/gpu/hwgpuw"
cp "$ROOT"/build/hwgpuw/pkg/* "$OUT/guest/gpu/hwgpuw/"
# The phone-screen driver (an indirect display, gpu/guest/idd): without it Windows has no monitor the phone can show.
for f in "$ROOT"/gpu/guest/idd/hwidd.cpp "$ROOT"/gpu/guest/idd/hwidd.inf "$ROOT"/gpu/guest/idd/hwidd.h; do
  [ "$ROOT/build/hwidd/pkg/hwidd.dll" -nt "$f" ] || { bash "$ROOT/gpu/guest/idd/build.sh" >/dev/null; break; }
done
mkdir -p "$OUT/guest/gpu/hwidd"
cp "$ROOT"/build/hwidd/pkg/* "$OUT/guest/gpu/hwidd/"
# USB tests (usb/README.md): the raw ring driver, its install and remove scripts, and the guest test program. They are
# sent with the GPU files but nothing installs or starts them; the GPU and display drivers have no USB code in them.
[ "$ROOT/build/hwusbraw/hwusbraw.sys" -nt "$ROOT/guest/drivers/hwusbraw/hwusbraw.c" ] || sh "$ROOT/guest/drivers/hwusbraw/build.sh" >/dev/null
mkdir -p "$OUT/guest/gpu/usb"
cp "$ROOT/build/hwusbraw/hwusbraw.sys" "$OUT/guest/gpu/usb/"
# usbip-win2 (BSD-2-Clause), the virtual USB host controller for Windows, which the app tells to attach phone devices.
[ -f "$ROOT/build/dl/USBip-0.9.8.1-arm64.exe" ] || curl -sL -o "$ROOT/build/dl/USBip-0.9.8.1-arm64.exe" https://github.com/vadimgrn/usbip-win2/releases/download/v.0.9.8.1/USBip-0.9.8.1-arm64.exe
cp "$ROOT/build/dl/USBip-0.9.8.1-arm64.exe" "$OUT/guest/gpu/usb/usbip-setup.exe"
for f in install-usb.cmd remove-usb.cmd; do perl -pe 's/\r?\n/\r\n/' "$ROOT/guest/drivers/hwusbraw/$f" > "$OUT/guest/gpu/usb/$f"; done
# HyperWin Manager, the notification-area program that starts it at sign-in (guest/manager).
TESTCERT="$ROOT/build/testcert" sh "$ROOT/guest/manager/build.sh" >/dev/null
cp "$ROOT/build/manager/hwmanager.exe" "$OUT/guest/gpu/"
# The Triton display driver (gpu/guest/triton): prefer a complete candidate package from build.sh +
# umd/build.sh; otherwise keep using the last known-good package. TRITON_PKG can select either explicitly.
TRITON=${TRITON_PKG:-}
if [ -z "$TRITON" ]; then
  CANDIDATE=$ROOT/gpu/work/triton-out/pkg
  if [ ! -f "$CANDIDATE/hwopengl.dll" ] || [ ! -f "$CANDIDATE/hwopengl_x86.dll" ] || \
     [ "$ROOT/gpu/work/out/hwgl/hwopengl.dll" -nt "$CANDIDATE/hwopengl.dll" ] || \
     [ "$ROOT/gpu/work/out/hwgl/hwopengl_x86.dll" -nt "$CANDIDATE/hwopengl_x86.dll" ] || \
     [ "$ROOT/gpu/guest/triton/hwtriton.inf" -nt "$CANDIDATE/hwtriton.inf" ] || \
     [ ! -f "$CANDIDATE/vulkan_hwvk.dll" ] || [ ! -f "$CANDIDATE/vulkan_hwvk_x86.dll" ] || \
     [ ! -f "$CANDIDATE/hwtriton.inf" ]; then
    bash "$ROOT/gpu/guest/triton/umd/build.sh" >/dev/null
  fi
  TRITON=$CANDIDATE
fi
if [ -f "$TRITON/hwtriton.inf" ]; then
  mkdir -p "$OUT/guest/gpu/hwtriton"
  cp "$TRITON/hwtriton.inf" "$TRITON/hwtriton.sys" "$TRITON/hwtriton_umd.dll" "$TRITON/hwtriton_umd_x86.dll" "$OUT/guest/gpu/hwtriton/"
  for f in vulkan_hwvk.dll vulkan_hwvk.json vulkan_hwvk_x86.dll vulkan_hwvk_x86.json \
      hwopengl.dll hwopengl_x86.dll; do
    if [ -f "$TRITON/$f" ]; then
      cp "$TRITON/$f" "$OUT/guest/gpu/hwtriton/"
    elif [ -f "$OUT/guest/gpu/hwgpuw/$f" ]; then
      cp "$OUT/guest/gpu/hwgpuw/$f" "$OUT/guest/gpu/hwtriton/"
    fi
  done
fi
# Phone storage as drives: the kernel mapper, the WinFsp service, and the WinFsp installer.
for f in "$ROOT/guest/files/hwfiles.c" "$ROOT/guest/files/hwfiles_drv.c" "$ROOT/include/hw_files.h" "$ROOT/include/hw_abi.h"; do
  [ "$ROOT/build/files/hwfiles.exe" -nt "$f" ] && [ "$ROOT/build/files/hwfiles.sys" -nt "$f" ] || { sh "$ROOT/guest/files/build.sh" >/dev/null; break; }
done
cp "$ROOT/build/files/hwfiles.exe" "$ROOT/build/files/hwfiles.sys" "$ROOT/build/files/winfsp.msi" "$OUT/guest/gpu/"
# HwD3D's DLLs (d3d/README.md), rebuilt when their sources or the thunk generator changed.
for f in "$ROOT"/gpu/guest/hwd3d/* "$ROOT/gpu/host/hwd3d/gen_thunks.py" "$ROOT/include/hw_d3d.h"; do
  [ "$ROOT/gpu/work/out/dx/hwd3d/d3d11.dll" -nt "$f" ] || { bash "$ROOT/gpu/guest/hwd3d/build.sh" >/dev/null; break; }
done
# vkd3d-proton (with DXVK's dxgi) and HwD3D are packaged for use.cmd. OpenGL uses the WDDM-registered Zink or Gladio ICD.
cp -R "$ROOT/gpu/work/out/dx" "$OUT/guest/gpu/"
rm -rf "$OUT/guest/gpu/dx/test" "$OUT/guest/gpu/dx/dxvk" "$OUT/guest/gpu/dx/sarek" "$OUT/guest/gpu/dx/zink" "$OUT/guest/gpu/dx/zink-x86"   # test programs stay out, and no DXVK/guest-Zink layer
perl -pe 's/\r?\n/\r\n/' "$ROOT/gpu/guest/dx/use.cmd" > "$OUT/guest/gpu/dx/use.cmd"
cp "$ROOT/gpu/guest/dx/hasmanifest.ps1" "$OUT/guest/gpu/dx/hasmanifest.ps1"
# GPU PhysX's Windows side (physx/, built by its own thread, frozen with their sha256 in gpu/work/physx): use.cmd and
# the stand-in DLLs it puts beside a 32-bit game. They arrive in C:\HyperWin\gpu\physx and nowhere else.
PHYSX="${PHYSX_DIR:-$ROOT/gpu/work/physx}"
if [ -f "$PHYSX/guest/use.cmd" ]; then
  mkdir -p "$OUT/guest/gpu/physx"
  cp "$PHYSX/guest/nvcuda.dll" "$PHYSX/guest/cudart32_65.dll" "$PHYSX/guest/nvapi.dll" "$OUT/guest/gpu/physx/"
  perl -pe 's/\r?\n/\r\n/' "$PHYSX/guest/use.cmd" > "$OUT/guest/gpu/physx/use.cmd"
fi
# guest/ lands in C:\HyperWin. Batch files need CRLF line ends.
for f in "$ROOT"/tools/offline/guest/*.cmd; do
  perl -pe 's/\r?\n/\r\n/' "$f" > "$OUT/guest/$(basename "$f")"
done
# The app compares this with Windows' own copy at every start and sends what differs (GuestAgent.syncDrivers).
STAMP=$(cd "$OUT" && { find ./drivers ./guest -type f ! -name stamp.txt; } | LC_ALL=C sort | xargs shasum | shasum | cut -c1-16)
printf '%s\r\n' "$STAMP" > "$OUT/guest/gpu/stamp.txt"
find "$OUT" -type f | sort
