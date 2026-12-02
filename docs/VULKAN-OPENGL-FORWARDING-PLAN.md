# Plan: Vulkan and OpenGL the way Direct3D 9 to 11 work

Written 2026-12-02. Phase 0 measurements and Phase 1 implementation results are recorded below.

Goal: Vulkan and OpenGL programs in Windows reach the speed of the Direct3D path. Windows only describes the work;
the phone does it. For OpenGL, the renderer on the phone (Gladio, Zink, or a later one) is chosen on the phone and can
be switched without touching Windows, the way Vulkan drivers and layers are chosen today.

## Why

Uncapped AIO Graphics Test, fullscreen, Pixel 6 Pro (2026-12-01, `aio-sweep-measuring` notes):

| Path | FPS |
|---|---|
| Direct3D 11 (HwD3D, DXVK on the phone) | 2172 |
| Vulkan (gfxstream) | 287 |
| Direct3D 10 | 203 |
| Direct3D 9 | 146 |
| OpenGL (Zink over gfxstream) | 72 |

Direct3D is fast because its thin Windows driver batches calls into the ring (`include/hw_d3d.h`) and the phone
replays them on DXVK. Windows rarely waits, and no memory is shared that needs cache upkeep.

Vulkan today runs Mesa's gfxstream driver inside Windows. It was built for Android emulators, where guest and host share
memory cheaply. Here it costs:

- **Round trips.** Many calls wait for an answer (results, fences, memory flushes, pipeline creation).
- **Cache upkeep.** Host-visible memory lives in a heap shared with the phone. Mali does not see the CPU caches, so at
  every guest sync the phone cleans and invalidates every mapped range of the channel (`hwgpu_host.cpp`,
  `SGPU_CMD_SYNC`). In FluidMark with pxvk that is about 160 MB per sync, about 380 syncs per 5 s, and 2.5 s of every
  5 s on the serving thread. Splitting the flush over four threads (2026-12-02) brought it to 1.8 s.
- **Fixes in Windows.** Phone-specific workarounds (the Zink line-stipple shader that runs Mali's compiler out of
  memory) have to be built into Windows DLLs and shipped through the driver package.

OpenGL through Zink inherits all of this, on top of its own work in Windows.

Not measured yet: how a Vulkan frame's time splits between round trips, cache upkeep and the GPU. Phase 0 measures it.

## Shape

```
Windows                                      Phone
-------                                      -----
Vulkan program -> vulkan_hwvk.dll  --+                 +-> HwVk replay -> layers (MaliVK, BCn, FSR, ...) -> driver
                                     |-- GPU ring ---->|
OpenGL program -> hwgl ICD        ---+   (batched,     +-> HwGL replay -> backend chosen on the phone:
                                          like HwD3D)          Gladio (GLES) | Zink (Mesa, on Vulkan) | later ones
```

- One wire format family with HwD3D: same ring, same channels, same `HELLO` handshake, same games/desktop process
  split. Dispatch via dedicated magic values (`HWVK_MAGIC`, `HWGL_MAGIC`) or a reserved `api` field in `HELLO` into
  separate lazily-loaded host libraries (`libhwvk.so`, `libhwgl.so`) so `libhwd3d.so` stays decoupled from GL/Zink
  dependencies.
- Windows ships only thin DLLs (ARM64X and x86). No Mesa, gfxstream, Zink or Gladio renderer code in Windows. This also
  keeps the rule that translation layers stay on the phone (anti-cheat).
- The phone's replay goes through the normal Vulkan loader, so per-program driver and layer choices keep working.

## Phase 0: measure one Vulkan frame (completed 2026-12-02)

Measured on Pixel 6 Pro (`1920×1080`, `cpu6` max `2704 MHz`, 4-thread `FlushPool` on, `debug.hwgpu.uncached=0`) with
per-channel `debug.hwgpu.vkprof=1` (`hwgpu_host.cpp`):

| Workload | FPS | Frame time | Waits / frame | `sync` (cache upkeep) / frame | `pipe_rd` (gfxstream waits + GPU) / frame | `pipe_wr` / frame | `scanout` / frame | Guest + IPC idle / frame |
|---|---|---|---|---|---|---|---|---|
| **AIO Vulkan sweep** (`1920×1080` offscreen readback) | 130.4 | 7.67 ms | 4.5–6.4 | 0.75–0.80 ms (10%, ~15 MB/f) | 2.31 ms (30%, 3.5–5.5 waits/f) | 0.11 ms (1.4%) | 0 ms (offscreen) | 4.45 ms (58%, Windows readback) |
| **AIO `--cube vk`** (windowed scanout overlay) | 607.8 | 1.645 ms | 8.21 | 0.050 ms (3.0%, 1.3 MB/f) | 1.146 ms (69.7%, 5.21 waits/f, 20 B/f) | 0.054 ms (3.3%) | 0.094 ms (5.7%) | 0.301 ms (18.3%) |
| **FluidMark (`pxvk` + Zink)** (windowed overlay, steady-state) | 17.4 | 57.3 ms | 36.3 | 24.84 ms (43.4%, 8.0 calls, 1.40 GB/f) | 22.95 ms (40.1%, 32.3 waits/f, 125 B/f) | 0.34 ms (0.6%) | 0.37 ms (0.6%) | 8.87 ms (15.5%) |

Takeaways for Phase 1:
- On lightweight scanout Vulkan (`AIO --cube vk`), **70% of frame time** is `pipe_rd` (5.21 synchronous waits/frame for
  20 bytes/frame); cache upkeep is only 3%. Batching + client-side handles + shared fence/query pages is the main win.
- On heavy Vulkan + Zink (`FluidMark pxvk`), host serve time is **84% of wall time**, split almost evenly between
  `sync` (**43.4%**, 1.40 GB/frame flushed across 8 syncs) and `pipe_rd` (**40.1%**, 32.3 waits/frame for 125 B/frame).
  Both batching and targeted memory upkeep are required.

## Phase 1: HwVk (Vulkan)

### Results on Pixel 6 Pro

| Test | Build | Display | Result | Evidence and limits |
|---|---|---|---|---|
| AIO Vulkan cube | HwVk v4, reported 2026-12-02 | 500×500 window (reported) | 642–740 FPS, gfxstream baseline 607.8 FPS | Reported in the side thread. Original result log was not retained. HwVk coalesces presents less than 4 ms apart, and shown/skipped counts were not recorded, so this is not yet a matched comparison. |
| AIO Vulkan sweep, 10 s | HwVk v4, reported 2026-12-02 | 1920×1080 readback | 129 FPS average, gfxstream baseline 130.4 FPS | Reported in the side thread. Treat as parity. The 182 FPS peak is not the average. Original result log was not retained. |
| AIO Vulkan sweep, 3 s | HwVk guest DLL + updated host library in APK, 2026-12-02 | 1920×1080 fullscreen | 124 FPS average, 25 minimum, 193 maximum, 26 1% low | Pixel 6 Pro. HwVk initialized and presented; run completed and produced a report. Report: `AIO Results/Benchmark/AIO-Graphics-Test_bench_report_2026-12-02-08-10-02.txt`. No pixel mismatch counter is included in this benchmark. |
| pxvk-opcheck `--cpu-reference` | HwVk x86 guest DLL + updated host library in APK, 2026-12-02 | 32-bit test executable | 88 exact / 23 differing variants; saved gfxstream run: 41 exact / 70 differing | HwVk was confirmed by `C:\Users\Public\hwvk-opcheck.log`. Output: `C:\Users\Public\pxvk-tests\opcheck-hwvk.txt`; gfxstream comparison: `opcheck-hyperwin2.txt`. Both had 111 variants, so HwVk is better on this checker. |
| AIO OpenGL sweep, 3 s | gfxstream Zink, 2026-12-02 | 1920×1080 fullscreen | 44 FPS average on both of two runs; first: 16 min / 52 max / 16 1% low; second: 30 / 54 / 30 | Same Pixel 6 Pro, Zink backend, and `--sweep 3 --apis=gl`; override variables were unset. Reports: `AIO-Graphics-Test_bench_report_2026-12-02-08-02-55.txt` and `...08-03-52.txt`. |
| AIO OpenGL sweep, 3 s | HwVk v7 with diagnostic logging, 2026-12-02 | 1920×1080 fullscreen | 34.0 FPS average, 17.1 minimum, 49.5 maximum, 17.1 1% low | Diagnostic run only; it predates the current build and had detailed tracing enabled. Do not compare it as a performance result. Report: `AIO Results/Benchmark/AIO-Graphics-Test_bench_report_2026-12-02-07-42-19.txt`. |
| AIO OpenGL sweep, 3 s | HwVk, APK without Gfxstream renderer/ICD, 2026-12-02 | 1920×1080 fullscreen | 44 / 49 / 53 FPS average (48.7 mean); min 16 / 33 / 40, max 55 / 59 / 60, 1% low 16 / 33 / 40 | Three runs on Pixel 6 Pro with Zink and `--sweep 3 --apis=gl`; guest `HWVK_LOG` confirmed HwVk on the first run. Compared with the two matched Gfxstream runs (44 / 44 FPS), the no-Gfxstream APK averaged 10.6% higher. The 3 s samples are noisy; treat this as a directional improvement, not a conclusive benchmark. |

The HwVk cube and Vulkan sweep numbers above are historical reports without retained result files. Re-run them with matched test settings and save the AIO report before using them to select a default. The current Zink-on-HwVk runs used an APK without the Gfxstream renderer/ICD and averaged above the matched Gfxstream baseline; the short samples still need longer confirmation.

Windows side, `vulkan_hwvk.dll`, registered as the Vulkan ICD in the hwtriton package:

1. **Handles made in Windows.** The DLL hands out its own ids for every object, so creating an object never waits. The
   phone maps ids to real handles as it replays (the same idea HwD3D uses).
2. **Capabilities sent once.** Physical device properties, features, formats, memory types and limits come in one
   block at `HELLO`. Queries are answered from it in Windows with no round trip.
3. **Batching & non-blocking queries.** Commands go into the ring without an answer (`NO_REPLY`). Only calls whose
   result the program reads wait: fence and semaphore waits, query results, mapping, and cache-miss
   `vkGetImageMemoryRequirements`. Buffer memory requirements are computed locally from `VkPhysicalDeviceLimits` sent
   at `HELLO`, and optimal-tiling image requirements are cached by `(format, dims, mips, layers, samples, tiling, usage)`.
4. **Fences and queries through shared pages.** The phone writes fence values and query results into a page Windows
   reads, so waiting and polling cost no message (the Direct3D 9 query page already does this).
5. **Pipelines.** SPIR-V goes as is. The phone compiles in the background and keeps its own shader cache. Windows does
   not wait for pipeline creation.
6. **Presenting.** Swapchains scan out or go to the window overlay the way Direct3D 11 does today (overlay, covers,
   desktop-waits handoff). No frame copies back to Windows (`frames-never-go-back` rule).

Memory is the hard part, because a mapped, coherent Vulkan buffer has no "done writing" call:

| Memory type in Windows | Plan |
|---|---|
| Host-visible, not cached (uploads) | Windows memory mapped write-combined, through a mapping of its own (not the kernel driver's cached view of the whole heap, which is why the 2026-12-01 attempt read stale data). Needs no cache upkeep. |
| Host-visible, cached, not coherent | Program calls `vkFlushMappedMemoryRanges`/`vkInvalidateMappedMemoryRanges`; only those ranges are sent (via ring staging) or cleaned. |
| Host-visible, cached, coherent (readback, persistent maps) | Shared heap as today, with cache upkeep only for these allocations (or only ranges actually mapped/referenced by a submit), split over threads. Non-persistent `vkMapMemory`/`vkUnmapMemory` uploads can also stage through the ring with zero cache upkeep. |

First check, before writing the DLL (done 2026-12-02 on Pixel 6 Pro): **write-combined mappings do NOT stay uncached in
this AVF VM.** Even after removing the global cached `g_heap` kernel alias from `hwtriton.sys` so every grant is mapped
on its own via `MmMapIoSpace(pa, size, MmWriteCombined)` + `MmMapLockedPagesSpecifyCache(..., MmWriteCombined)` (with
`can_map_uncached()` true and `HWGPU_GRANT_IS_UNCACHED` set), a 16 MB read benchmark on `memType[0]` (`HOST_VISIBLE |
HOST_COHERENT`, `!HOST_CACHED`) still read at **7,167 MB/s** (cached L1/L2 speed, vs `memType[1]` `MmCached` 9,307 MB/s;
true ARM64 Normal-NC reads are ~100–500 MB/s), and a 5×4 MB `WC -> GPU -> CACHED` copy with `debug.hwgpu.uncached=1`
(skipping host `dc civac`) failed with **618,832 stale-word mismatches** (~600 KB of dirty cache lines per 4 MB never
reaching RAM).

Therefore, HwVk must **not** rely on uncached guest mappings to skip cache maintenance:
- Non-persistent `vkMapMemory`/`vkUnmapMemory` and explicit `vkFlushMappedMemoryRanges`/`vkInvalidateMappedMemoryRanges`
  stage uploads/readbacks through the ring (zero `dc civac`, like D3D11 `Map`/`Unmap`).
- Persistent `HOST_COHERENT` mappings either stage dirty pages/ranges or flush only the mapped/referenced ranges on
  submit (never gfxstream's full-channel 160 MB sync walk). `debug.hwgpu.uncached` stays `0`, and `hwtriton.sys` keeps
  its existing heap mapping.

Done when AIO Vulkan, vkcube, pxvk's checks and FluidMark (pxvk) run on HwVk, and AIO Vulkan is within reach of the
Direct3D 11 number.

## Phase 2: HwGL (OpenGL)

Windows side: one OpenGL ICD behind Windows' `opengl32.dll`, like today's dispatcher. It packs GL calls into the ring.
Gladio's client already serializes GL calls this way (`gpu/guest/gladio/win`), so it is the starting point; its
read-back-on-swap present is replaced by the same scanout and overlay path as Vulkan.

Phone side: the backend is a phone setting, per program if wanted:

- **Gladio**: replays onto the phone's GLES driver (works today).
- **Zink**: Mesa built for Android with full desktop OpenGL (`opengl=true`, not GLES-only, so compatibility-profile
  apps and geometry shaders like FluidMark work), replaying GL onto the phone's Vulkan via surfaceless/headless EGL
  whose swapchain colorbuffers export as `AHardwareBuffer` (`VK_ANDROID_external_memory_android_hardware_buffer`) into
  the existing scanout/overlay path with zero readback. MaliVK and the other layers apply, and fixes such as the
  line-stipple one live here and ship in the APK, not in Windows.

Switching backends needs no Windows driver change. Windows keeps a small cache of GL state so `glGet*` does not wait.
Calls that must wait: `glReadPixels`, `glFinish`, query results, `glGetError` only when the program checks.

Done when AIO OpenGL and FluidMark run on both backends, with OpenGL frame rates near Vulkan's.

## Phase 3: retire the bundled Gfxstream runtime

The APK no longer packages `libgfxstream_backend.so` or the `vulkan_hwgpu` guest ICD. HwVk is the registered Vulkan
path, and the updated guest installer removes stale Gfxstream ICD files and global registrations left by older
installations. The source tree still contains the old Mesa/Gfxstream build materials for historical reference, but
they are not part of the active APK build. Android AVF still names its platform virtual-GPU backend `gfxstream`; this
is supplied by Android and is separate from the removed APK renderer and guest ICD.

## Risks

- Vulkan and GL are large. HwVk must cover the extensions DXVK-in-programs, vkd3d-proton, Zink-free GL games and
  pxvk use; HwGL must cover compatibility-profile GL that GLES does not have (Gladio already covers part of this).
- Calls that return data are where speed is lost. Each one needs a no-wait design or a clear reason to wait.
- 32-bit programs need the x86 DLLs as well.
- Video, sparse memory, and external memory sharing between APIs come after the main paths.

## Follow-up after this change

FluidMark's OpenGL window draws above the Windows lock screen when Windows locks. Check it once HwGL presents through
the scanout/overlay path, since that may change it.
