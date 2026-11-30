# Skipping the desktop for full-screen games (direct flip)

Status: done (2026-11-30). Full-screen Direct3D 11 skips the desktop behind the switch, checked with test programs
and a real game. Direct3D 9 frames reach the games layer, so they get [FSR](LAYER-SETTINGS.md#where-fsr-runs), but
Windows still composes them (see [Direct3D 9](#direct3d-9)). The default stays off.

Related: [one graphics process per game](PER-GAME-PROCESS.md).

## The two parts of the driver

| Part | What it does | Built from |
|---|---|---|
| `hwtriton_umd.dll` (and `_x86`) | Runs inside each program | `gpu/guest/hwd3d` (`triton/umd/build.sh`) |
| `hwtriton.sys` | Kernel part | `gpu/guest/triton/upstream/viogpu3d` + `triton/hw`, with `-DHWTRITON=1` (`triton/build.sh`) |

The app ships both, and `gpu-install.cmd` picks `hwtriton` first. `gpu/guest/wddm` is the older kernel
driver, now the fallback.

## Does the desktop still work under a full-screen game?

The desktop process (`:gpu`) keeps running in every case.

| Full-screen game | Windows composes each frame? | Where |
|---|---|---|
| D3D10/11, blt model | No: the frame goes straight to the phone | `hwd3d/umd.cpp`, `hwgpu_window_fills_screen` branch |
| D3D10/11, exclusive primary flip | No: the phone shows that surface as it is | `hwd3d/umd.cpp`, "A flip to a screen this adapter shows" |
| D3D10/11, flip model | Yes | `hwd3d/umd.cpp`, comment at the flip-model present |
| D3D9, usual Windows 11 path | Yes | `hwd3d/umd9.inc`, "A shared surface (DWM composes it)" |
| Vulkan | Yes, by `gpu/README.md` ("Frames to the screen") | Not checked in code |

While a full-screen game owns the phone's layer, a desktop frame that arrives is kept but not shown
(`hwgpu_host.cpp`, "a fullscreen game owns the layer"), so the work to draw it is already spent.

## Do not just skip Windows' present

The flip-model comment in `umd.cpp` says skipping `pfnPresentCb` deadlocks DXGI's flip tokens. Keep
presenting to Windows and let Windows decide not to compose.

## Direct flip

Windows can put a game's buffer straight on the screen when the driver allows it.

Before 2026-11-29 the kernel claimed `SupportDirectFlip` while both user-mode callbacks were stubs that never
wrote their answer. The claim now follows the switch, and both callbacks always write an answer.

### Device baseline and safety gate (2026-11-29)

Before the guard was added, the Pixel ran AIO's `--cube dx11 --bench 10` with per-call UMD logging
enabled. D3D11 device creation succeeded, but the AIO process log contained no
`pfnCheckDirectFlipSupport` entry. That run was windowed, so it does not establish whether DWM asks
for the callback on a full-screen swapchain. The temporary log directory and registry logging values
were removed after the capture.

`CheckDirectFlipSupport` is a compatibility check between the application's and DWM's managed
primary allocations. Microsoft calls out stereo resources, MSAA, swizzle behavior, a matching
`VidPnSourceId`, and linked-adapter configuration. A matching width and format alone is not enough.
The callback is checked before DWM attempts a DirectFlip swapchain and after mode changes or DWM
swapchain recreation. The older D3D9 path needs its own implementation; DWM may not call the D3D9
callback when a higher DDI is available.

### Steps

1. Done (2026-11-30): with the capability off, Windows does not ask. DWM was restarted with logging on
   (its log folder needs a write grant, see [the colour note](DESKTOP-COLOR-SWAP.md#capturing-a-dwm-log)),
   then `guest/tools/dxpresent.cpp` ran a full-screen flip-model swapchain for 10 s. DWM opened the
   program's shared surfaces and composed them. No log had a `CheckDirectFlipSupport` entry. The run
   logged every call, so its 17 FPS says nothing about speed. Whether Windows asks once the capability
   is advertised is still unknown.
2. Done: `CheckDirectFlipSupport` in `umd.cpp` answers yes only with the switch on and a full-screen window in the
   focus, for two shared surfaces of one size, one sample, one slice and the same colour layout, with no flags.
   The Direct3D 9 callback still answers no.
3. Done for this test: no new phone path was needed. Once Windows may use direct flip, the game's flip buffers are
   made as screen surfaces, and the game's own present puts them on the screen. A second path, for DWM presenting a
   game's surface itself (`direct_shares` in `hwd3d.cpp`), was written but never ran.
4. Done for the test programs. See below.

### The switch

`HKLM\SYSTEM\CurrentControlSet\Services\hwtriton`, `DirectFlip` = 1 (DWORD), then restart Windows. The kernel
reads it when the adapter starts. To turn it off from the phone, even with a bad screen:

```sh
adb shell 'am broadcast -a dev.hyperwin.app.EXEC --es cmd "cmd /c reg delete HKLM\SYSTEM\CurrentControlSet\Services\hwtriton /v DirectFlip /f & shutdown /r /t 0"'
```

### Results with the switch on (Pixel 6 Pro, 2026-11-30)

| Check | Result |
| --- | --- |
| Direct3D 11 full screen, flip model | The game shows. The desktop makes 0 presents. |
| Notepad opened over an always-on-top full-screen window | The game stays on top and live, as Windows orders it. |
| Notepad opened over a normal full-screen window | Notepad and the desktop show. |
| Notepad closed again | The game takes the screen back. The desktop makes 0 presents. |
| Half-screen Direct3D 11 window | Stays in its window. |
| Minimized, or the game ends | The desktop comes back. |
| Direct3D 9 full screen | The game shows on the games layer, with FSR. |

**A real game: memory decides, not the switch.** Stick It To The Stickman (Unity, Direct3D 11):

| Switch | Windows memory | Vulkan layers | What happened |
| --- | --- | --- | --- |
| On | 6 GB | MaliVK, FSR | Closed twice while loading (`UnityPlayer.dll` crash, device removed). |
| Off | 6 GB | MaliVK, FSR | Stopped responding during its intro video. |
| Off | 6 GB | BC textures, FSR | Same crash. The phone then had 128 MB free and almost no swap. |
| Off | 4 GB | MaliVK, FSR | Reached its main menu. |

With 6 GB given to Windows, the 12 GB phone runs out of memory.

With the switch **on** and 4 GB, the same game reached its menu in a window, took all 86 of its pipelines from
its cache, and then ran full screen: the game layer showed it, FSR scaled 1280x720 to 1920x1080, and the desktop
made 0 presents. Switching back to a window brought the desktop back.

Also checked: Alt+Tab to another window and back, and a full-screen program killed while it owned the screen
(the desktop came back).

Frames of a windowed program are finished before Windows takes them, even when its buffers are screen surfaces
(`kernel_present`, `direct_primary`). The frame counter (DXVK HUD) did not show in a window: one read-back at a
program's start marked its channel as reading back for good. `hwd3d.cpp` now clears that after answering it, and
the counter shows in a window and full screen.

Stick It To The Stickman in a window ran at 20 FPS with the switch on and 16 with it off, with the graphics chip
35 to 45% busy. The phone was throttled and almost out of memory, so these say little about the switch.

Where a windowed frame's time went there (switch off, per-60-frame averages from the driver's log):

| Part | Time |
| --- | --- |
| The game's own side, between two presents | 28 to 44 ms |
| Waiting for the phone's graphics chip to finish the frame | 15 to 17 ms |
| Windows' present call | 0.3 ms |

The wait could be overlapped with the game's work, which is worth about a third more frames. It would not reach
80 FPS (12.5 ms a frame): the game's own side takes more than twice that on this processor.

Borderlands: The Pre-Sequel (32-bit Direct3D 9) did not show a frame in 11 minutes of loading on the same day,
with the phone's swap almost full. No speed number for it.

Left outside this work: speed numbers and more real games. Whether to turn the switch on for
everyone is a release decision. One game on one phone is not enough for it.

### Fixed on 2026-11-30: a still picture when something took the focus

With the switch on, opening another window could freeze the screen. Two causes:

- The phone did not take the game layer down when the driver gave the screen back.
  `hwgpu_host_hide_game_buffer` (`hwgpu_host.cpp`) now does.
- The driver gave the screen back on loss of focus. While the game's window is still on top, Windows draws
  nothing, so the desktop picture was old. The driver now lets go only when something covers the window or it
  no longer covers the screen (`hwgpu_window_covers_screen`, watch mode 3).

A window that Windows puts above and then moves below the game is therefore not seen, which is what a
full-screen game should do.

### Direct3D 9

`d9_direct_frame` (`umd9.inc`) hands the picture to the games layer. At first it never ran: Windows puts its own
`D3DProxyWindow` over a full-screen Direct3D 9 program, and the window check took it for a pop-up.

Windows still composes: it gives the program a blit present (`D3DDDI_PRESENTFLAGS` 0x1, `Blt`) into a shared
surface that the desktop draws. Direct flip is for flip presents, so there is nothing for the driver to claim.
Not tried: "Disable fullscreen optimizations" in a game's compatibility settings, a Windows setting that may
give such a game real flips.

### Why this way

Windows goes back to composing when something covers the game, so pop-ups still appear and the rule
that 3D never covers windows above it should hold.

### Risks

- A wrong yes can mean a black or frozen screen. Have a way to turn the switch off from outside
  Windows.
- Claiming support in the kernel driver has not been shown to work.
- D3D9 uses a different path and needs its own work. Games like Borderlands are in this group.
- Vulkan is not covered.

## DDI references

- Microsoft Learn: [Direct flip of video memory](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/direct-flip-of-video-memory)
- Microsoft Learn: [CheckDirectFlipSupport callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_checkdirectflipsupport)
- Microsoft Learn: [D3DKMT_DIRECTFLIP_SUPPORT](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/ns-d3dkmthk-_d3dkmt_directflip_support)

## Flip-model windows on their own layer (2026-11-30)

DWM reads a flip-model window's shared buffers and the kernel never copies them, so such windows (Unity games) missed
the window layer and paid a finish per frame. The front window's frames now go on the layer too (`umd.cpp`, `shown`);
Windows' present still happens. Stickman, windowed, hot phone, one run each: 8.6 FPS off, 16.4 on.
`HWD3D_FLIP_OVERLAY` as the text "0" under `HKLM\SOFTWARE\HyperWin\Gpu` turns it off. Not done: Vulkan windows, and
more than one window at a time.
