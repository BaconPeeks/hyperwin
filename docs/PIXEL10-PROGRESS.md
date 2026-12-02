# Pixel 10 Pro XL: progress (paused 2026-11-30)

The phone is the user's brother's. It went back to him, so work stopped. Serial `57160DLCQ000BR`.
Tensor G5, PowerVR D-Series DXT-48-1536, Android 17, kernel 6.6.

## State of the phone

- HyperWin is installed (build of about 17:51). The **screen fix below is not in that build**.
- `tiny11a64 r1.iso` is in `Download`. HyperWin has "All files access". One machine, `machine1`, screen 848x480.
- Windows was **force-stopped while it was shutting down** (on request). Its disk may have blank files. See "Next".
- Live changes made inside that Windows:
  - `HKLM\SYSTEM\CurrentControlSet\Services\hwgpuw\Parameters` `Display`=1 (the screen fix)
  - `HKLM\SOFTWARE\HyperWin\Gpu` `IddRender`=1 (as installed)
  - `hwmanager.exe screen auto` was run twice

## Works there

- Setup from the ISO, first boot, desktop, Windows battery.
- Stickman runs, about 6 FPS in play (one look, not a test).

## Fixed in the source

| Problem | Cause | Fix | On the phone |
| --- | --- | --- | --- |
| "Could not open the ISO: Permission denied" | The ISO is reopened by path, which needs All files access | `MachinePrep.kt` waits for it and asks again each time the app returns (the new box was not seen on a phone) | yes |
| No desktop: renderer crashed about once a second | Kernel 6.6 turns gfxstream's udmabuf on; apps cannot open `/dev/udmabuf` | `gpu/host/hwgpu_host.cpp` turns udmabuf and ExternalBlob off | yes |
| Screen flickers between two desktops | Two Windows screens (Triton and `hwidd`) both draw on the phone. `hwidd.dll` skips its monitor only for the old driver's `Display` key | `gpu-install.cmd` sets that key with hwtriton; `DisplayWatchdog.kt` clears it for its software fallback | **no** |

## Seen on a fresh Pixel 6 Pro install (2026-11-30)

- Same bug, without flicker: the phone showed the second screen (no icons, tray or pointer).
- Cause: `gpu-install.cmd` set the key after installing `hwidd`, which reads it only when it starts. The key is now set
  first. With the key set, a Windows restart gave one monitor, with icons, tray and pointer.

## Not confirmed

- The reordered script on a fresh install.
- On the Pixel 10, after the live registry change Windows listed one monitor, but the phone's picture froze (clock stuck)
  and the following shutdown hung. A normal start with the fix has not been seen there.
- `DisplayWatchdog`'s fallback with the new key.
- Any game besides Stickman on PowerVR.
- The 6 Pro does not show the bug, probably because it kept the old `Display` key. A fresh setup on any phone should
  have had two screens before this fix.

## Next

1. Check the Windows disk for zeroed program files before starting (method: the end of [RECOVERY.md](RECOVERY.md)).
2. Install the current debug build. The guest files changed, so Windows updates them at the next start.
3. Start Windows. Check: one monitor, no flicker, the picture keeps updating, the size matches the app's setting.
4. Set up a new machine from the ISO later, to see the fix work from a clean start.

## Also seen

- The phone's refresh rate switched between 60 and 120 Hz often. Not shown to cause anything.
- `IDD` frames also reach the phone on first boot before the GPU driver is up; the fix removes that monitor only with
  hwtriton.
