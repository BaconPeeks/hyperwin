# HyperWin's frame path against Winlator's

2026-12-01. Read from code; no side-by-side frame rates were measured.
Sources: `winlator-app` at `a030f552`, `vortek` at `b1730c5`.

## How Winlator shows a frame

- The swapchain image *is* the X window's `AHardwareBuffer`. The game draws straight into it
  (`vortekrenderer/src/xwindow_swapchain.c`, `createImage`).
- `vkAcquireNextImageKHR` always returns image 0 (`XWindowSwapchain_acquireNextImage`).
- `vkQueuePresentKHR` is sent and not answered (`vortek/src/vulkan_calls.c`). The host only asks the screen to
  redraw (`XWindowSwapchain_presentImage`). Nothing waits for the GPU to finish the frame.
- `vkQueueSubmit` is not answered either, unless the ring says to wait.
- The screen is drawn with `RENDERMODE_WHEN_DIRTY` and swap interval 0, apart from the game.
- Gladio's swap copies on the GPU (`Texture.copyFromReadBuffer`); pixels never reach the Windows side.
- No VM: Wine runs on Android's own kernel and scheduler. `WINEESYNC=1`; the user may choose the game's cores.

Likely cost of not waiting (inferred, not seen): a half-drawn frame can be shown.

## Where HyperWin pays more

1. **Waiting for each frame.** A windowed Direct3D game waits for the GPU before Windows' desktop may use the
   frame: 20 of 58 ms in one game. Skipping it (test switch `debug.hyperwin.latefinish`) gave 20.2 to 22.6 FPS.
   See [docs/CPU-CORES.md](../docs/CPU-CORES.md).
2. **One more copy.** A direct present copies the finished image into a ring of screen buffers
   (`scanout` in `host/hwd3d/hwd3d.cpp`). Winlator has no such copy.
3. **Frames that go back into Windows.** The Direct3D 9 and Gladio fallbacks read pixels back for the desktop.
4. **AIO itself reads back.** An earlier session found AIO renders every backend but Direct3D 11 off screen and
   reads each frame back: 4 to 7 ms a frame here, which crosses the VM. AIO is a harsh test for HyperWin.
5. **The VM.** Windows, its desktop and its background services use the processor; crosvm pins Windows'
   processors to phone cores.

Not the gap: HyperWin runs DXVK natively on Android, and can already use Vortek's Mali compatibility layer.

## Code changed on 2026-12-01, not committed, not tried in Windows

From the Codex session (cut off by its usage limit):

- A refused window overlay is retried after 5 s. Before, that device read back for good.
- Plain Direct3D 9 reads no longer count or pace as frames (`HWD3D9_READ_PRESENT`).
- Gladio's fallback no longer swaps red and blue pixel by pixel on the processor.
- `SGPU_CMD_SYNC`: one barrier instead of one per range, only this channel's maps, packet memory reused.

It compiled the host libraries and Windows drivers into a temporary folder, and `ring_test` passed on the Pixel.
The APK and driver assets in the worktree are older than some of these edits.

Mixed into the same files is other uncommitted speed work (frame skip, longer yields in `hwgpu_backoff`). The 2 ms
yield in `guest/hwd3d/wire.h` was measured to change nothing and still spends processor time: remove it.

## Next, in order

1. Make the desktop wait for the frame instead of the game (a fence between the games and desktop processes).
2. Look at drawing straight into the screen buffer, dropping the copy.
3. Build and try the changes above.
4. Run one game on both, phone cool, to size what is left. Winlator 11.2 is installed on the Pixel.
