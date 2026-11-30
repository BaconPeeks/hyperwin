# HyperWin GPU: the Triton kernel driver

`hwtriton.sys` is the WDDM kernel driver of UTM's Triton (`viogpu3d`, see `NOTICE`), running on HyperWin's
shared-RAM transport instead of a virtio GPU. It is the planned replacement for `gpu/guest/wddm/hwgpuw.sys`
(`d3d/STABILITY-PLAN.md`). Both bind `ACPI\HWGP0001`: install one or the other. `hwgpuw` stays the
shipped driver until this one passes the same tests.

```
upstream/   viogpu3d, common, shared, VirtIO headers: upstream code, four `#ifdef HWTRITON` blocks (table below)
hw/         HyperWin's part: the transport (hwvirtio.cpp), the start guard (hwentry.cpp), the stand-in
            for the PCI resource classes (viogpu_pci.h), a build shim (hwshim.h)
build.sh    clang + lld-link on the Mac, WDK headers and import libraries from gpu/work/wdk
```

## How it meets our transport

Upstream reaches its device only through the VirtIO library: two virtqueues, a config block, feature
bits, an interrupt. `hw/hwvirtio.cpp` implements those library calls and plays the device: each
virtio-gpu control command the driver queues is answered there. So the driver above it is unchanged,
and the virtio-gpu control commands are the line between upstream code and ours.

## Where it differs from upstream, and why

| # | Upstream | Here | Forced by |
|---|---|---|---|
| 1 | `CheckHardware` reads the PCI identity (1AF4:1050) | returns true (`viogpu_adapter.cpp:550`, `#ifdef HWTRITON`; `#include "hwguard.h"` at `:30`) | the adapter is an ACPI node, not a PCI function |
| 2 | virtio PCI transport (VirtIO library, `viogpu_pci.cpp`) | `hw/hwvirtio.cpp`, `hw/viogpu_pci.h` | polled shared RAM; and that file's license (GPL) |
| 3 | device interrupt, MSI or INTx | a DPC queued when the driver kicks a queue, which runs the driver's interrupt routine the way `hwgpuw` does (`DxgkCbSynchronizeExecution`, else its own lock); 20 ms later, answers nobody collected are handed to the driver's DPC routine directly | no device interrupt exists |
| 4 | `DriverEntry` is the entry point | `HwDriverEntry` (hw/hwentry.cpp) runs the start guard first, then upstream's `DriverEntry` | a crash loop must fall back, not stop Windows booting |
| 5 | MSVC, C++20, the WDK | clang `--target=aarch64-pc-windows-msvc`, `-fno-aligned-allocation`, `hwshim.h` for `KeQueryInterruptTime` | the project builds on the Mac |
| 6 | the device offers the capability sets of its renderer | two: HyperWin's own in the slot upstream keeps for its Direct3D driver (7, `hw/hwescape.h`), whose bytes only the user-mode driver reads, and virgl, of which only RESOURCE_COPY_REGION runs. Remove virgl when DWM presents through the 3D path | our phone protocol is not Neptune; upstream's blt present and shadow context want a virgl set |
| 7 | the host keeps a texture per resource | none: the primary scanned out is the frame in the shared window, and each copy reads the shadow surface's guest pages in place. Remove when DWM presents through the 3D path | the phone cannot read guest pages; no phone-side change in this slice |
| 8 | the INF registers `neptune_umd.dll` | registers `hwtriton_umd.dll`, which does not exist. Remove when the file exists | Windows fails the adapter after start (code 43) with no name registered |
| 9 | the guest kernel places host memory: it picks an offset in its shmem window and has the host map there (`VIOGPU_RES_INFO`) | the phone places it. A process asks for its channel and for a heap grant with HyperWin's own escapes (`hw/hwescape.h`, `hw/hwchannel.cpp`), reached through one `#ifdef HWTRITON` line in upstream's escape dispatch (`viogpu_adapter.cpp:1785`, `VioGpuAdapter::Escape`, the default case). No shmem window is offered. Remove when: never, unless the phone side moves to guest-placed memory | one shared heap, which the phone also fills with Vulkan memory: two allocators cannot own it; channel slots are fixed in the window |
| 10 | a process's host memory is its allocations', freed with them | a channel and its grants belong to upstream's per-process context (`VioGpuDevice::m_Context`): the device model releases them on that context's CTX_DESTROY, a clean exit and a kill alike. The pages leave the process first, by queued work or by the process's own exit callback | the same |
| 11 | Neptune's `tritonKmRequestResidency` (`tritonKm.c:167-175`) polls the paging fence with `Sleep(0)` for up to 5 s and ignores timeout | `hwt_resident` (`gpu/guest/hwd3d/triton/umd_triton.inc`) yields with `Sleep(0)` for 8 iterations then sleeps with `Sleep(1)` up to 5 s, and fails allocation creation cleanly on failure or timeout | phone power/thermal budget (no hot `Sleep(0)` spin) and clean error handling |
| 12 | kernel present gates (`VIOGPU_SUBMIT_PRESENT_FENCE` / `VIOGPU_ARM_GATE` / `VIOGPU_PRESENT_GATE_HINT`) defer a virtio-gpu fence until real host GPU completion | present gate held in the UMD on the ring fence (`HWD3D_OP_FINISH` before `pfnPresentCb` in `gpu/guest/hwd3d/umd.cpp`, `#ifdef HWTRITON_UMD`), not by kernel token | the virtio-gpu device model (`hw/hwvirtio.cpp`) cannot defer fences because the D3D command stream travels over the shared-RAM ring directly to the phone |
| 13 | the mode list is the EDID's sizes (established and standard timings, CTA VICs, always 640x480 and 1024x768) plus one custom slot, all at the EDID's one refresh rate | the app writes a mode block into the window header (`include/hw_abi.h`, `mode_magic` "HWMD": the shape's sizes, up to 16, and the phone's rate). The device model offers `VIRTIO_GPU_F_EDID` and answers GET_EDID with an EDID 1.4 block whose first detailed timing gives that rate (upstream reads it, then normalizes it away, so Windows' copy never changes). One `#ifdef HWTRITON` block in `VioGpuVidPN::GetModeList` (`viogpu_vidpn.cpp`, right after `ProcessEdid()`) replaces the EDID's sizes with `HwModeList()`'s. The block is checked when read (magic, 1-16 sizes, each a frame the window holds, 24-240 Hz); on anything else nothing changes. The list and rate are read when the driver starts, so a new shape's sizes and a new rate reach Windows at its next start; the custom slot still follows the app at once. Remove when: upstream reads detailed or DisplayID timings as modes | standard timings cannot carry the phone's own shape (13:6) or widths over 2288; the phone's panel runs at 120 Hz |

## What Windows is told about the GPU

Upstream writes placeholders into the adapter's driver key when it starts (`VioGpuAdapter::SetRegisterInfo`:
"QEMU VIRTIO GPU"). The games renderer on the phone writes the GPU it really draws with into the window header
(`include/hw_abi.h`, `gpu_magic` "HWGI"), asked of the same Vulkan it loads, so it follows the driver picked in the
app. About a second after the device starts, and again whenever the renderer rewrites it, the device model
(`hw/hwvirtio.cpp`, `gpu_info_write`) writes over the placeholders: `HardwareInformation.ChipType` (Vulkan
deviceName, e.g. "Mali-G78"), `.AdapterString` ("Mali-G78 (HyperWin)"), `.DACType` ("Integrated"), `.BiosString`
(driverName and driverInfo), `.MemorySize` / `.qwMemorySize`. DXDiag's Chip type and DAC type, WMI's VideoProcessor
and AdapterRAM, and the adapter's properties read these. No upstream line changes.

The memory figure is a quarter of the phone's RAM, never more than the device-local heap, in whole 256 MiB (2816 MiB
on a 12 GB phone). The phone has no memory of the GPU's own: Mali's device-local heap is all of RAM, shared with
Android, the Windows machine and every app, so the heap alone would be dishonest. The figure is about what the games
renderer can hold before Android's low-memory killer acts (it killed `:games` on 2026-11-26 at MemAvailable 1.8 GB
with a 4 GB guest beside it). Larger invites that kill; smaller makes games choose lower textures. DXDiag's memory
lines come from the segments instead ("Dedicated 0", Windows' shared share), which is true for a unified-memory GPU;
the segments stay as upstream has them, since a bigger segment would change what VidMm does, not only a label.

Card name and Manufacturer are the devnode's DeviceDesc and Mfg, set from the INF's strings at install: "HyperWin GPU
(Triton)" / "HyperWin", the adapter Windows actually talks to. Trap, for anyone tempted to make them per phone by
filling the INF's strings on the guest at install time: the installed INF would then differ from the assets' INF, and
the boot sync's installed-file check would treat it as a foreign build and reinstall the driver on every start.

## State

- **S0 (2026-11-26):** builds, signs, starts.
- **S1 (2026-11-26):** the kernel driver runs on our transport: display size from the window header,
  resources and their pages tracked, the desktop's changed rectangles copied into the shared window's
  frame, the phone told per changed frame. Counters in `Parameters\Stats`. **No desktop shows:** a full
  WDDM adapter needs a working user-mode driver, or `dwm.exe` exits (0x8898008d) in a loop. That is the
  next slice. Use `hwgpuw` for anything you want to look at.

- **S2 (b) (2026-11-26):** the kernel side for a user-mode driver: capability set 7, contexts, the channel
  and grant escapes with cleanup when the context goes. Proven with `umdprobe/` (a probe, not a driver).

Known, for later slices: the preferred mode is upstream's 1024x768 and the phone's size is only the
custom mode; Windows draws the pointer into the frame (no hardware pointer upstream); copies run under
the control queue's lock and must move to a device thread before 3D depends on them.

Since then (all 2026-11-26): `hwtriton` is the shipping driver. Windowed presents go through the kernel (S3b), blt-model
windows through the blt staging (difference 13 and `d3d/README.md`), D3D9 on its own adapter path (fullscreen through
shared surfaces DWM composes, windowed by read-back), the mode list and refresh rate from the app (difference 13), the
phone's GPU in the adapter's HardwareInformation values.

## Open items

One page for the next decision. Details are where the last column points.

| Item | State | Acceptance test | Where |
|---|---|---|---|
| 10:27 wedge: `:games` DEVICE_LOST in a kill loop, control queue froze, Windows would not shut down | parked, never reproduced (60 kills, a full replay); the per-device fix removed 51 wrong-device waits but explains nothing | if it recurs: the 3a counters (`HyperWinDbg: live`) read while wedged, then 3c/3d below | `d3d/STABILITY-PLAN.md`, `state-0926/REPORT-blt-slice.md` |
| Live driver swap hang (`install-driver.ps1` + `pnputil /restart-device`: device "Stopped", Windows would not restart) | parked | three live swaps in a row, device OK each time, Windows restarts | `d3d/STABILITY-PLAN.md`, `state-0926/wedge2/` |
| `:games` killed by Android's low-memory killer takes the game down; Windows does not recover the game's device | open | with `:games` killed during a running game: the game gets a lost device, the desktop survives, the next D3D program draws | `d3d/STABILITY-PLAN.md` (Stickman run 3) |
| A hung (not killed) game's layer stays over the desktop | open | a game stopped mid-frame: the reset-graphics hotkey or ending the process takes its layer off the screen | `d3d/STABILITY-PLAN.md` |
| Share lifetime: DWM left holding a dead creator's surface resets | parked plan, not built | a kill loop of programs whose surfaces DWM holds: DWM's channel never resets | `d3d/STABILITY-PLAN.md`, `state-0926/PLAN-blt-and-share.md` |
| 3c/3d forced-fault tests (`debug.hwd3d.fault`, `HWD3D_STALL_MS`), the stale-copy and cost breakdowns | parked | each fault (lost, close, stall) recovers without a Windows restart | `state-0926/REPORT-fix-3ab.md` |
| Windowed vsync (B) as a real surface: with caps bit 28 win32k does give the window a surface (`0x00263005`), but asks only CPU-visible bitmaps (type 6); a CPU-visible memory segment over the shared heap stops Windows at adapter start (0x7E, `dxgmms2!VIDMM_GLOBAL::InitPagingProcessVaSpace+0x600`), also as a `_CRS` memory resource. A mirror was ruled out (no way to know what changed) | parked on build 22621; no B code in any shipped build | reopen with a newer Windows build (upstream targets 26100) or a WDDM version that allows `PopulatedByReservedDDRByFirmware` (2.9; we register 2.2): segment 2 starts, then E1/E2 as in the d3d/README entries | `d3d/README.md`, "Proposal B" sections; diffs in `state-0926/gdiE1`, `gdiP`, `gdiR2` |
| Blt present speed (i): the UMD waits for the phone's FINISH with SwitchToThread spins, then 1 ms timer sleeps (`hwgpu_backoff`) | speed backlog, not built | windowed blt present time (d11time "our part") before and after, CPU use while waiting reported | `d3d/README.md`, "Why blt-model Present(1) runs at half the refresh" |
| Blt present speed (ii): the phone's read-back as a GPU copy into linear host-visible memory instead of the CPU row copy (1.1-2.9 ms) | speed backlog, not built | the same d11time measure; d11fps blt sync 0 against 180-188 | same |
| Blt present speed (iii): DWM's compose-to-signal time through our UMD and the phone (p50 5.5 ms after the vblank) | speed backlog, to measure first | a breakdown of DWM's frame; 120 Hz windowed sync 1 needs this plus (i)/(ii) under 8.3 ms | same |
| Vulkan ICD on `hwtriton` (ARM64/ARM64EC and x86) | implemented and packaged: Mesa gfxstream's ICD probes `D3DKMTQueryAdapterInfo`, opens a Triton device/context, then uses Triton's channel/map escapes; it retains the legacy `hwgpuw` escape fallback. `hwtriton.inf` registers both Vulkan widths. Guest validation still pending. | ARM64, x64, and 32-bit Vulkan programs enumerate the HyperWin hardware device and render; DWM desktop still composes normally | `gpu/guest/mesa/hww_user_dual.h`, `gpu/guest/triton/umd/build.sh`, `gpu/guest/triton/hwtriton.inf` |
| Standard OpenGL ICDs | Triton's INF registers `hwopengl.dll` and `hwopengl_x86.dll` as the WDDM OpenGL ICD dispatcher. It selects installed Zink (`libgallium_wgl`) or Gladio (`hwgladio`) ICDs through `HKLM\SOFTWARE\HyperWin\Gpu\OpenGLBackend`; both remain available through Windows' system `opengl32.dll`, with no app-local OpenGL DLL. Package builds for ARM64 and x86. The dispatcher-to-Gladio Windows runtime path still needs its end-to-end smoke test; Gladio request parsing needs bounds checks before release. | ARM64 and x86 test programs import system `opengl32.dll` and render with each backend; verify GL vendor/renderer and visible window output, with no local `opengl32.dll` | `opengl/README.md`, `gpu/guest/triton/hwtriton.inf` |
| x86 user-mode driver (32-bit programs get no hardware device) | done 2026-11-27: `hwtriton_umd_x86.dll` (i686, same source) registered as UserModeDriverNameWow; 32-bit DXDiag three lines Enabled 3/3, d3d8test PASS, Borderlands: The Pre-Sequel to its menu 3/3 (about 5 fps, see the windowed D3D9 row), 32-bit kill frees the channel | keep in the gate: 32-bit DXDiag, d3d8test, Borderlands menu | `d3d/README.md`, "x86 user-mode driver on hwtriton" |
| d3d8test on `hwtriton` | done 2026-11-27: `d3d8test-x86.exe` ships in the assets (`guest/gpu/probe`, C:\HyperWin\gpu\probe), PASS 4/4 on the x86 driver | stays in the gate | `d3d/README.md`, "x86 user-mode driver on hwtriton" |
| Windows Setup on a new machine with the boot-logo GOP.EFI | untested | the next machine made from an ISO shows the logo and Setup starts (do not make one just for this) | `d3d/STABILITY-PLAN.md`, `docs/BOOT-LOGO-PLAN.md` |
| Stickman menu at about 14 fps: about 48 ms waited in FINISH before each present | parked, first in the speed work | menu fps reported against today's 14 with the FINISH wait measured | `d3d/STABILITY-PLAN.md` |
| Windowed D3D9 by GDI read-back (its back buffer is not a shared surface) | open; Borderlands' menu (windowed, 32-bit) waits 120-190 ms a frame in this read-back (HWD3D9_READ), about 5 fps | windowed d9fps vsync off/on against today's 243 / 26 | `d3d/README.md`, 2b report |
| Borderlands' system-memory vertex buffers cost a render pass per draw | fixed 2026-11-27 (UMD lockable = HWD3D9_LOCKABLE_SHADOW; hwd3d9.inc renames on an overlapping write, seeded with the whole buffer) | before: 2,600 draws, 2,600 render passes and 2,600 GPU round trips a second (DXVK copied each draw's vertices into a GPU-only buffer, which ends the pass); after: 15,000-17,000 draws and about 500 passes a second, main menu 19-28 fps against 3-4, READ wait 280 -> 14 ms. The little cores and the low GPU clock were symptoms | `d3d/README.md` (Borderlands: a render pass per draw), `state-0926/shadow1/`, `shadow2/` |
| Driver and phone one version apart (the boot sync can leave them so for one start) with the D3D9 stand-in marker | by code, not tested | an older phone reads lockable 2 as plain lockable (used only for render targets); a newer phone with an older driver sees lockable 1 and keeps the copy path. Test: install the older APK's driver against the newer phone side and run d9range | `hwd3d9.inc` HWD3D9_CREATE_RES |
| Upstream hazards 1 and 2 below | backlog, upstream edits to be ruled on | a probe with a zero cookie / a legacy-context present is refused, Windows stays up | below |
| Phase alignment of the vsync timer with the phone's real vsync | not now | display latency measured before and after | `state-0926/PLAN-aspect-vsync.md` |
| Sarek's dyasync fallback ignores spec constants | pre-existing upstream behaviour, not fixed (only the clip case is, fix 1) | while a pipeline compiles, a draw borrows another pipeline built for the same render pass, so alpha test, fog or point mode can be wrong for a few frames | `dxvk_graphics.cpp` `getPipelineHandle` in hyperwin-dxvk |

## Known upstream hazards

1. **The kernel trusts its user-mode driver's allocation keys.**
   `DxgkDdiOpenAllocation` finds the driver's object for an allocation by the lookup cookie in its private
   data, or for a shared texture by `(create_ctx_id, blob_id)`; with neither it falls back to the allocation's
   KMT handle value, which is per process and repeats across processes (`upstream/viogpu3d/viogpu_device.cpp`,
   `VioGpuDevice::OpenAllocation`, "Handle resolution is only a FALLBACK"; the keys are recorded in
   `viogpu_allocation.cpp`, `DxgkCreateAllocation`). A client that sends a zero cookie, or the same shared
   key as another live texture, gets paired with someone else's allocation, and the first to free takes
   Windows down (found 2026-11-26 with a probe that did exactly that). On HyperWin, the phone's share ids
   restart at 1 whenever its renderer process restarts while Windows may still hold allocations from before,
   so a unique nonzero `LookupCookie` (`pid << 32 | counter`) on every allocation is mandatory (not merely
   defensive) so the derived shared key is never consulted. Backlog, an upstream edit to be ruled on: refuse
   a zero cookie and a duplicate live shared key instead of falling back.

2. **`VioGpuDevice::Present` assumes a virtual-addressing context.**
   `VioGpuDevice::Present` (`upstream/viogpu3d/viogpu_device.cpp:363, 464-465, 507`) unconditionally reads
   `pPresent->pAllocationInfo` as 32-byte `DXGK_PRESENTALLOCATIONINFO` entries without checking whether the
   calling context was created with `pfnCreateContextVirtualCb` (`Flags.VirtualAddressing = 1`). For a legacy
   context (`pfnCreateContextCb`), `dxgkrnl` passes 24-byte `DXGK_ALLOCATIONLIST` entries in the same union,
   so reading index 1 at offset 32 reads 8 bytes off and bugchecks Windows (`0x1E`, measured 2026-11-26 in
   `gpu/work/triton-out/crash14-present-args.txt`). HyperWin's UMD (`hwtriton_umd.dll`) requires
   `pfnCreateContextVirtualCb` with no legacy fallback (failing device creation if unavailable). Any other
   client presenting on a legacy context can still bring Windows down. Backlog, an upstream edit to be ruled
   on: track `Flags.VirtualAddressing` per context and either read `pAllocationList` or refuse legacy contexts
   in `CreateContext` / `Present`.

## When Windows stops

No dump is written on this machine and the stop screen does not reach the phone. The driver records a
stop itself: code, parameters, module load addresses, a call stack and its last counters, in the shared
window's diagnostics page (layout at the top of the record code in `hw/hwentry.cpp`). The app's debug tap
prints that page to logcat:

```
adb shell setprop log.tag.HyperWinDbg DEBUG      # before the machine starts
adb logcat -v time -s HyperWinDbg > tap.log      # keep it running: the window is anonymous shared
                                                 # memory and is gone when the app's process ends
```

The `diag` line's words 96..126 are the record, 72..95 the stack. An address less its module's load
address is looked up in that module's public symbols from Microsoft's symbol server (the method in
`gpu/guest/wddm/README.md`). Set `Services\hwtriton\Parameters\Attempts` to 0 before a deliberate crash run.

## Install on a development guest, and getting back

```
gpu/guest/triton/build.sh                         # TESTCERT=<dir> when build/testcert is elsewhere
push gpu/work/triton-out/pkg/* to C:\HyperWin\gpu\hwtriton\
powershell -File C:\HyperWin\gpu\install-driver.ps1 hwtriton ACPI\HWGP0001     then restart Windows
```

Back to `hwgpuw`: `powershell -File C:\HyperWin\gpu\install-driver.ps1 hwgpuw ACPI\HWGP0001`, restart.
If Windows no longer starts with it: two failed starts make the third skip the driver
(`Services\hwtriton\Parameters\Attempts`), and the guest agent still answers, so the line above works.
