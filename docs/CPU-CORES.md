# Processor cores: what runs where, and what costs time

Measured on a Pixel 6 Pro (4 small cores 0-3 at 1.8 GHz, 2 middle 4-5 at 2.25 GHz, 2 fast 6-7 at 2.8 GHz) on
2026-11-30.

## Keep crosvm's core pins

`crosvm` pins virtual processor n to phone core n. Android drops the pins if the app leaves the screen once. A
one-thread benchmark ran 25 to 80% faster without them, so the app once released them after start. A real game said
the opposite, so that was removed (Stick It To The Stickman, in a window, FPS, one run each unless said):

| | Pins kept | Pins released |
| --- | --- | --- |
| First pair | 17.9 | 13.4 |
| Second pair | 18.8, 19.5 | 17.0 |

Switching away from the app and back (an alarm is enough) still drops them until Windows restarts.

**On a warm phone it turns around** (same day, big cores capped near 1.1 GHz): freeing the pins gave about 12% in one
session (14.4 to 15.9 FPS). So the app now frees them once the phone reaches thermal status "light"
(`CorePinReleaseActivity`, checked every 30 s). Telling Windows to prefer its fast processors (`powercfg`
`SCHEDPOLICY 2`) gave nothing (13.7 against 14.4); Windows already knows which processor is slow.

## Tried on 2026-11-30

- **Not waiting for the frame** (`setprop debug.hyperwin.latefinish 1`, test only, off by default): flipped live in
  one session, 20.2 FPS off and 22.6 on (three turns each), the wait down from 18 ms to 5 ms. Nothing makes the
  desktop wait for the frame, so a half-drawn one can show.
- **DXVK-Sarek with ThinLTO and without asserts**: 17.7 FPS against 18.8 and 19.5; the games process used as much
  processor as before. Not kept.
- **The guest's `wait_fif_seq` spin**: not changed. By reading the code, a window whose every present waits for
  the frame never has more than one unanswered, so it should not spin. Not measured.

## Who uses the processor in that game

Percent of one core. In Windows: the game about 140; HyperWin's own programs did not show in the top 14; Windows
Update and its helpers took up to 160 more when they ran, and the frame rate fell with them. On the phone:
`crosvm` about 200, the games process 53, the app 21 (main thread 9, audio 6), the GPU process 12.

## Not the answer

- AVF's `setShouldBoostUclamp` and `setShouldUseHugepages`: no effect here (no boost on the threads; the kernel has
  huge pages for shared memory switched off).
- The app may not set `crosvm`'s core affinity itself: another SELinux domain.
- `PerformanceHintManager` only takes the app's own threads, not Windows' processors.

## Where a frame goes (Stick It To The Stickman, in a window, 17 FPS)

From the driver's own profile (`HWD3D_PROFILE=1`), about 58 ms a frame:

| Part | Time |
| --- | --- |
| The game, Windows and the driver working | 35 ms |
| Waiting for the phone's graphics chip to finish the frame (1 call) | 20 ms |
| Other waits (5 calls) | 3 ms |
| Sending 1,421 calls (90 KB) | 0.3 ms |

No thread was full: Windows' processors ran 29 to 67% of a core each, the phone's graphics threads 14 to 18% each,
the graphics chip about half. The frame is a chain, not a lack of cores.

## The desktop waits for the frame, not the program (2026-12-01)

A windowed program whose frames Windows' desktop draws (DWM composes them) no longer waits for its GPU work at each
present. The phone answers its FINISH at once and waits for the GPU after the answer; the frame is counted in the
channel's `game_frame_sent`, and `game_frame_done` when its work ends (`gpu/include/hwgpu_ring.h`). Before the
desktop process draws Windows' desktop it waits until every handed-over frame is done (`hwgpu_host_wait_game_frames`,
at most 100 ms, logged when it gives up), so a half-drawn frame is never shown. `setprop debug.hyperwin.handoff 0`
(read once per process) turns it off. Checked with a flip-model test window behind another window: the log line
"windowed frames go to the desktop unfinished" and a clean picture. Not measured on Stickman.

Windows drawn over a windowed program no longer send its frames back to Windows: the driver lists them (up to 16,
`cover[]` in the channel's control block) and the phone keeps the desktop's picture there and shows the frame around
them. Checked covered with D3D9, D3D11, Vulkan and OpenGL (Zink) cubes: 0 copied presents, 0 MB read back.

The 32-bit driver is plain x86 and is translated; the 64-bit one is ARM64X and runs natively.
