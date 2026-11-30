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

## Next: do not wait for the frame

The 20 ms wait is there so Windows' desktop never takes a half-drawn frame. Overlapping it with the game's work
would take the frame from about 58 ms towards 35 ms. It needs the phone's desktop renderer to wait instead of the
program: a fence between the games process and the desktop process. Not built. A full-screen program with
[direct flip](../gpu/DIRECT-FLIP.md) already skips this wait.

The 32-bit driver is plain x86 and is translated; the 64-bit one is ARM64X and runs natively.
