# HDR investigation

Question: how would HyperWin show real HDR from Windows on the phone's OLED screen?

Written 2026-11-26. Nothing here is built. Each fact is marked:

- **[checked]** read from this repo or from the phone today
- **[recalled]** from memory of the Windows, Android or DXVK interfaces; confirm against their documentation
  before building on it

## Short answer

- HDR is possible, and the phone side is closer than the Windows side.
- The Triton driver has no HDR support at all. That is the largest piece of work.
- Two smaller steps come first and give most of the visible gain: confirm that plain black really is black, and
  let games that ask for 10-bit or HDR output get it without Windows' own HDR switch.
- "True black" does not need HDR. See the next section.

## True black is a separate matter

On an OLED panel, an SDR pixel of (0,0,0) is already off. HDR adds brighter highlights and more colours; it does
not make black darker. If black looks grey in Windows today, one of these is wrong, and each is cheaper to fix
than HDR:

1. **Limited range somewhere.** A stage treats 16-235 video range as full range, so black arrives as 16.
2. **A colour-space mismatch.** Our layers carry no dataspace, so Android assumes sRGB. A wrong transfer curve
   lifts dark tones.
3. **Windows itself.** With "Use HDR" off this cannot happen; with a wrong ICC profile or the night light on it
   can.
4. **Blending.** A layer above the picture (the app's pointer or overlay layer) with non-zero alpha over black.

**First task: measure.** Show a full-screen (0,0,0) picture in Windows, pull the frame the app presents, and read
the bytes. Then check the panel in a dark room. If the bytes are 0 and the panel still glows, the cause is on
the Android side (2 or 4).

## What the phone can do [checked]

Pixel 6 Pro, Android 17, read with `dumpsys display` and `dumpsys SurfaceFlinger`:

- The built-in panel reports HDR types starting with `2` (HDR10), max luminance 800 nits.
- "Device supports wide color: 1".
- Active mode 1080x2340 at 120 Hz.

So the panel and the system compositor take HDR10 content.

## How a frame reaches the screen today [checked]

- Guest pictures become Android hardware buffers (`AHardwareBuffer`) shown on `SurfaceControl` layers
  (`GuestDisplay.kt`, `HwGpu.kt`, `gpu/host/hwgpu_host.cpp`).
- The desktop path allocates `R8G8B8A8_UNORM` buffers (`hwgpu_host.cpp`).
- The D3D replay path already maps three swap chain formats to buffer formats (`ahb_format` in
  `gpu/host/hwd3d/hwd3d.cpp`): `R8G8B8A8`, `R10G10B10A2`, and `R16G16B16A16_FLOAT`.
- No layer sets a dataspace or HDR metadata anywhere in the app. Everything is treated as sRGB.

So the 10-bit and float buffers exist, but Android is never told they hold HDR.

## What Triton does [checked]

`gpu/guest/triton/upstream/viogpu3d`:

- Registers as WDDM 2.2 (`driver.cpp`, `DXGKDDI_INTERFACE_VERSION_WDDM2_2`), claiming only the 2.0 feature set:
  "no MPO/HwQueue/IoMmu" (`viogpu_adapter.cpp`).
- Supports `R10G10B10A2` as a render and mode format, so that games which ask for 10-bit modes find some
  (`viogpu_vidpn.cpp`, `viogpu_allocation.cpp`).
- Has no code for HDR: no colour-space reporting, no monitor HDR capability, no HDR metadata. A search for
  `HighColorSpace`, `MonitorLinkInfo`, `ColorSpace`, `ST2084` and `BT2020` finds nothing.
- Its one comment on the subject says the output type was chosen so the Windows shell does not rule out HDR by
  connector type. That keeps the door open; it does not implement anything.

The identifiers `GPU_CTRL_HDR` and `VIOGPU_COMMAND_HDR` in the driver mean "header", not HDR.

## What Windows needs before it offers "Use HDR" [recalled]

For the HDR switch to appear in Windows display settings, all of these must hold:

1. **The monitor says it is HDR.** Its EDID carries a CTA-861 extension block with the HDR static metadata block
   (EOTF bit for SMPTE ST 2084, max and min luminance) and BT.2020 colorimetry.
2. **The driver says the link can carry it.** A WDDM 2.2+ driver reports wide and high colour space support for
   the target (the monitor link capabilities; the callback is `DxgkDdiUpdateMonitorLinkInfo` and the capability
   flags are `WideColorSpace` / `HighColorSpace`).
3. **The driver takes HDR frames.** DWM composes the desktop in a float format (FP16, scRGB) or 10-bit PQ and
   hands it to the driver with a colour space and HDR metadata. On real hardware this goes through the
   multi-plane-overlay flip path (`SetVidPnSourceAddressWithMultiPlaneOverlay3`) and `DxgkDdiSetTargetGamma` /
   HDR metadata calls.
4. **The primary surface format** can be FP16 or 10-bit.

Triton has none of 1 to 3. Point 3 is the hard one: Triton does not implement multi-plane overlays at all, and
whether Windows accepts HDR from a driver without them is the first thing to find out (see open questions).

Windows 11 ARM build 22621, which the guest runs, includes HDR support in the OS itself.

## What Android needs [recalled]

For a `SurfaceControl` layer to show as HDR:

- Buffer format `R10G10B10A2` with dataspace BT.2020 + PQ (`ADATASPACE_BT2020_PQ`), plus HDR10 metadata
  (`ASurfaceTransaction_setHdrMetadata_smpte2086` and `_cta861_3`), or
- Buffer format `R16G16B16A16_FLOAT` with an extended-range sRGB / scRGB dataspace and
  `ASurfaceTransaction_setExtendedRangeBrightness` (Android 14 and newer).

The second form matches what DWM produces (scRGB FP16), so the desktop could pass through without a conversion.
The first matches what an HDR10 game swap chain produces.

Both are small changes in the place where the app already sets a buffer on a layer.

## What DXVK needs [checked for versions, recalled for HDR]

- The built-in DXVK is DXVK-Sarek 1.14.1 (`gpu/host/build-android.sh`), based on DXVK 1.10 (`d3d/README.md`).
- HDR arrived in DXVK 2.1 (swap chain colour spaces, `IDXGISwapChain3::SetColorSpace1`, `IDXGIOutput6` reporting
  an HDR display). So HDR games need the user-selectable DXVK 2.x path, not Sarek.
- In our design DXVK runs on the phone and renders into a hardware buffer, not into a real Vulkan swap chain.
  So DXVK's own HDR swap chain code does not apply directly. What we need from it is: accept the HDR formats
  and colour space calls, and report an HDR-capable output so the game turns HDR on. Our replay layer then tags
  the buffer for Android.

## Three routes, smallest first

### Route A: black level and colour correctness (no HDR)

Do the measurement in "True black is a separate matter". Set an explicit sRGB dataspace on every layer. Fix
whatever lifts black. Small, safe, and it is what "true black" actually asks for.

### Route B: HDR for games only, without Windows' HDR switch

A game that creates an HDR10 or scRGB swap chain gets it shown as HDR on the phone, while the Windows desktop
stays SDR.

1. Guest D3D driver (`gpu/guest/hwd3d`): report an HDR-capable output and accept the colour space on the swap
   chain. The output description comes from DXGI and the kernel driver, so check how much the user-mode driver
   alone can answer.
2. Wire: carry the swap chain's colour space and HDR metadata to the phone (one new field on the present or
   swap chain message in `gpu/guest/hwd3d/wire.h`).
3. Phone (`gpu/host/hwd3d/hwd3d.cpp`, `hwgpu_host.cpp`): the 10-bit and float buffers already exist. Set the
   dataspace and metadata on the game's layer.
4. DXVK 2.x for those games.

Risk: Windows may refuse to let a game enter HDR while the desktop is SDR, because DXGI reports the output's
colour space from the kernel driver. If so, Route B needs part of Route C's reporting and is not independent.
This is the second thing to find out.

Works only for the direct, full-screen game path. A windowed game is composed by DWM, which is SDR here.

### Route C: full Windows HDR

The "Use HDR" switch works; desktop, video and games are all HDR.

1. EDID with the HDR metadata block. The seam (`gpu/guest/triton/hw/hwvirtio.cpp`) plays the device and hands
   the driver its EDID, so this part is ours to write. It goes together with the 120 Hz EDID work already on
   the list.
2. Driver: raise the claimed feature level and report wide/high colour space for the target.
3. Driver: accept FP16 or 10-bit primaries with a colour space, and carry them to the phone as scanout.
4. Phone: desktop scanout buffers in the HDR format, tagged for Android (as in Route B step 3).
5. The windowed-3D overlay path and the pointer layer must stay correct when the desktop is HDR and a window is
   SDR, and the other way round. Android blends layers of mixed dataspaces by itself; verify it looks right.

This is new driver work in code we forked, in an area the upstream project has not touched. It is weeks, not
days, and it should not start before the Triton driver is stable and shipped.

## Open questions, in the order to answer them

1. Does plain black reach the panel as 0 today? (Route A measurement.)
2. With a hand-made HDR EDID alone, what does Windows show in display settings on Triton? This costs one EDID
   edit and one restart and tells us how far the OS gets by itself.
3. Will Windows offer HDR on a driver that has no multi-plane overlay support? If not, Route C grows by the
   size of an overlay implementation, and that changes whether it is worth doing.
4. Can a game enter HDR while the desktop is SDR, with only our user-mode driver saying the output is HDR?
   (Decides whether Route B stands alone.)
5. Does the Mali driver on the phone render to and sample from `R16G16B16A16_FLOAT` hardware buffers at full
   speed? The format mapping exists; nobody has measured it.
6. Does the phone dim the rest of the screen or raise brightness correctly when one of our layers turns HDR?
7. Battery and heat: HDR raises panel brightness. This runs against the idle-heat goal and should be an option
   that is off by default.

## Suggested order

1. Route A now-ish; it is small and independent of the driver work.
2. Questions 2 and 3 as a half-day experiment once Triton is stable. They decide everything after.
3. Route B if question 4 says it stands alone.
4. Route C only after 0.1.3, and only if question 3 comes out well.

## Rules that still apply

- DirectX translation stays on the phone. No DXVK or vkd3d DLLs inside Windows.
- No binary patching of Windows or games.
- Upstream Triton files change only inside `#ifdef HWTRITON` blocks, with their copyright headers kept.
- No ring version bump: a machine on the old driver must keep working.

## Online resources: registry switches and tweaks (searched 2026-11-26)

Question: can Windows be told it has HDR through the registry or some other tweak, without driver work?

**No registry switch does it.** What exists:

- `HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\MonitorDataStore\<monitor>` holds per-monitor values such
  as `AdvancedColorEnabled` and `HdrFlavor`. Microsoft describes `AdvancedColorSupported` and
  `AdvancedColorEnabled` as status that Windows reports ("your installed display driver and display support
  HDR10", "HDR is currently turned on"). They record a choice Windows already allowed. Setting them by hand on a
  display Windows calls "HDR not supported" is not documented to work, and nothing found says it does.
- `EnableAcmSupportDeveloperPreview` under `GraphicsDrivers` turns on Auto Color Management for SDR monitors.
  That is wide colour for SDR, a developer preview, and not HDR.
- The Auto HDR registry lists (and tools such as ForceAutoHDR) add games to Auto HDR. They need HDR to be on
  already.
- `Win + Alt + B` toggles HDR. It also needs a display Windows already accepts.

**EDID overrides are the one tweak that matters.** Users of Custom Resolution Utility (CRU) change what Windows
shows for HDR (peak brightness, Dolby Vision label) by adding an HDR data block to the EDID. This works on real
monitors because their graphics driver already supports HDR; the EDID was the only missing part. For us it
covers requirement 1 in "What Windows needs", not 2 or 3. It is still the cheap first experiment (open
question 2): we write our own EDID in the seam, so no CRU is needed.

**The real find: Windows already has a documented HDR path for virtual screens.** Indirect display drivers
(IddCx) gained HDR10 and wide colour in IddCx 1.10:

- The driver sets `IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16`, uses the newer calls (`IddCxMonitorUpdateModes2`,
  `EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION2`, `IddCxSwapChainReleaseAndAcquireBuffer2`), and gets HDR metadata
  through `EVT_IDD_CX_MONITOR_SET_DEFAULT_HDR_METADATA`.
- Microsoft lists the minimum as Windows 11 22H2 with the September 2023 update; other sources say 23H2.
- The open-source Virtual Display Driver project uses exactly this to offer HDR virtual monitors.

Why this matters to us: we already ship an indirect display driver, `hwidd` ("HyperWin screen",
`gpu/guest/idd`). With IddCx, Windows does the HDR desktop composition and hands the driver finished FP16
frames. No multi-plane overlay code and no HDR work inside the Triton kernel driver. Triton would only have to
render FP16 surfaces, which it and the phone path already can.

This becomes **Route D: HDR through the HyperWin screen driver**, and it likely replaces Route C:

1. Raise `hwidd` to IddCx 1.10 and set the FP16 flag.
2. Give it an EDID with the HDR block.
3. Carry its FP16 frames and HDR metadata to the phone and tag the layer (same phone work as Route B step 3).
4. Make `hwidd` the display again when HDR is on. On hwtriton the desktop currently scans out through Triton
   itself, and `hwidd` sits unused, so this means running the two side by side again.

Costs and unknowns for Route D:

- The guest image is Windows 11 build 22621 from the original release (the desktop watermark says
  `22621.ni_release.220506-1250`). IddCx 1.10 needs a later update of 22H2 or 23H2. So HDR would need a newer
  Windows image or Windows Update inside the guest. Check the installed IddCx version first.
- Frames from an indirect display are copied out of the render adapter. That costs speed compared with Triton's
  direct scanout, and the windowed-3D overlay path was built around Triton's scanout. Measure before choosing.
- Whether DWM composes in FP16 on Triton as the render adapter without trouble is untested.

New open questions:

8. Which IddCx version does the guest have, and which Windows build do we need for 1.10?
9. Does `hwidd` beside hwtriton still work as the display, and what does the frame copy cost?

Updated order: Route A first. Then the EDID experiment (question 2) and questions 8 and 9. If 8 and 9 come out
well, Route D is the way to full Windows HDR and Route C can be dropped.

### Sources

- [Updates for IddCx versions 1.10 and later (Microsoft)](https://learn.microsoft.com/el-gr/windows-hardware/drivers/display/iddcx1.10-updates)
- [IddCx versions (Microsoft)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions)
- [EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION2 (Microsoft)](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nc-iddcx-evt_idd_cx_parse_monitor_description2)
- [IddCxSwapChainReleaseAndAcquireBuffer2 (Microsoft)](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxswapchainreleaseandacquirebuffer2)
- [Indirect display driver overview (Microsoft)](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview)
- [Virtual Display Driver, IddCx framework notes (third party)](https://www.mintlify.com/VirtualDrivers/Virtual-Display-Driver/concepts/iddcx-framework)
- [HDR settings in Windows (Microsoft Support)](https://support.microsoft.com/en-us/windows/2d767185-38ec-7fdc-6f97-bbc6c5ef24e6)
- [Display requirements for HDR video in Windows (Microsoft Support)](https://support.microsoft.com/help/4040547)
- [Auto Color Management (DirectX Developer Blog)](https://devblogs.microsoft.com/directx/auto-color-management)
- [Custom Resolution Utility forum thread (MonitorTests)](https://www.monitortests.com/forum/Thread-Custom-Resolution-Utility-CRU?pid=17005)
- [ForceAutoHDR (GitHub)](https://github.com/7gxycn08/ForceAutoHDR)
- [HDR issue, can't enable despite support (Microsoft Q&A)](https://learn.microsoft.com/en-us/answers/questions/3854374/hdr-issue-cant-enable-despite-support)
