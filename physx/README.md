# GPU PhysX for 32-bit PhysX 2.x games, over Vulkan compute

Only PhysX's extra effects (particles, cloth, fluids) move to the GPU. Rigid bodies, characters and
collisions stay on the CPU. A game with effects off gains nothing.

## How to use it

For 32-bit games that use PhysX 2.x, in HyperWin's Windows. It has not been tried with a game yet.

1. Install NVIDIA's PhysX System Software in Windows. Get it from NVIDIA yourself. HyperWin does not include it.
2. Close the game. Right-click its `.exe` (the file itself, not a shortcut), choose **Send to**, then
   **GPU - PhysX effects (pxvk)**. A window says the effects are on.
3. Start the game. In its settings, set PhysX above **Low**.

To turn it off: close the game, right-click the same `.exe`, **Send to**, **GPU - PhysX effects off**.

Only extra effects such as debris, cloth and fluids move to the GPU. It does not promise a higher frame rate.
The first start of a level can pause while the phone prepares; later starts are shorter.

**If something goes wrong,** the log is `hwphysx.log` in the temporary folder of whoever started the game:
- a game you start yourself: `%TEMP%\hwphysx.log` (type that into Explorer's address bar);
- a program started by HyperWin's agent: `C:\Windows\TEMP\hwphysx.log`.

History: `CHECKPOINT0.md` (desk study), `CHECKPOINT1-STOP.md` (phone limits, how PhysX loads files).
Marks below: **[M]** measured, **[R]** read, **[G]** guessed.

## Layout

| Path | What |
|---|---|
| `build.sh`, `android.patch`, `shim/` | pxvk's compiler, Vulkan back end and runtime for Android arm64 (and the Mac) |
| `replace.cpp`, `replace.h` | our own programs for kernels that cannot be translated as written |
| `phonecheck.cpp` | off-screen checks |
| `stubs/` | load-order test stand-ins for the three guest DLLs, and `probe.exe` |
| `results/` | the phone's limits, compile counts, kernels over 512 threads, phone run log |
| `local/`, `build/` | git-ignored: NVIDIA's installer and PTX, third-party sources, binaries |

## Checkpoint 1

Phone: Pixel 6 Pro, two off-screen runs (`results/phone-checks.txt`, `results/phone-runs.log`), all [M].

- Every kernel of the BL2 runtime (105) and of 2.8.0 (70) makes its pipeline on the phone; no driver error.
- Compile on the Mac, 17 32-bit cores: 1724 of 1724 with `replace.cpp` (1714 translated as written,
  10 replaced), all passing `spirv-val`.
- Smoke: copy, barrier, storage-backed shared memory, warp scan under emulation (0 of 327680 wrong), a
  768-thread launch refused with kernel, block, grid and limits in the log.
- Pipeline creation, BL2 runtime: 6.8 s in all, median 19 ms, worst 654 ms. With the cache: 31 ms.
- APEX and PhysX 3 modules compile only partly under emulation; 64-bit modules are refused (Mac).

### radixSortSingleWarp (replace.cpp)

- Reached from PhysX's general radix sort, which calls it when it has **32 elements or fewer**, as a block
  of n threads [R, disassembly of the 2.8.4.10 core]. Larger sorts use other kernels. Fluids sort every
  step [R, pxvk docs]; which exact callers pass 32 or fewer is not resolved.
- The 2.8.3/2.8.4 kernel is an insertion sort that needs a warp to move in step. Its result is a stable
  sort (a lockstep model of the original agrees in 1280 of 1280 trials).
- Our compiler recognises that exact body and substitutes our own program: count the keys before yours,
  write there. One barrier, no warp, any subgroup size. On the phone: 0 of 512 trials wrong.
- It is a substitution for one kernel, not a general answer. It does **not** cover F1. A general pass (a
  lockstep scheduler with virtual threads) would cover both: 300 to 500 lines [G], a barrier-heavy
  scheduler loop in every kernel it touches, and new ways to be wrong. Not built.
- The 2.7.x to 2.8.1 versions differ (no `volatile`), compile as written, and in the same lockstep model do
  not sort (1192 of 1280 wrong). Left as is: we reproduce PhysX's behaviour, we do not correct it.
- `test_sort_model.py <module.ptx>...` is the lockstep model; `phonecheck sort` checks our program on a GPU.
- Applied only on an exact match of the body; the log says `REPLACED` when it is. Any other version
  compiles as written, or fails loudly.

### Flush-to-zero

- The phone's driver declares `DenormFlushToZero` and does flush **results**, but lets subnormal
  **inputs** through. A start-up behaviour test (`shim/loader.cpp`) has three outcomes: the driver's mode
  is complete; results only (the mode, plus a flush of inputs that can be subnormal); or full emulation.
  The Pixel is the second. `opcheck` keeps cases for both sides.
- Cost on a loop of PhysX's float mix: driver alone 0.63 ms, **inputs emulated 0.66 ms (1.04x)**, full
  emulation 8.65 ms (13.7x). Real kernels: only the driver's static estimates
  (`results/ftz-driver-stats.txt`: arithmetic median 1.00x, worst 1.51x; they under-predicted full
  emulation badly) and code size (`results/ftz-code-growth.txt`: 1.00x to 1.33x).
- Every kernel of the 2.8.0 and two 2.8.4 cores checked is all-`.ftz`, so the cheap path covers them.

### Pipeline cache

- pxvk's `VkPipelineCache` file, named by the driver's cache UUID, in the folder the app gives it.
- Launch shapes are recorded per module content hash beside it. When a module loads, a worker thread makes
  those pipelines (first ever run: only kernels that declare their block size), one lock hold each.
- On the phone, second run: 32 pipelines ready at load.
- PhysX registers all its fatbins when its core loads, so with our cudart the modules can all be loaded at
  the first context. pxvk reports 17 module loads at start, again on each scene change [R].

## What a GPU must offer (checked at start-up, by limit and feature only)

`robustBufferAccess`; 512 invocations and a 512-wide workgroup; a 256 MiB CUDA heap (one storage
buffer, or the split heap with non-uniform storage indexing). Optional, with fallbacks: 32-lane
subgroups, float controls, maximal reconvergence, float atomics, 42-48 KiB shared memory. The Pixel 6
Pro's numbers are the reference: `results/vkjson-pixel6pro.json`.

PhysX is told 512 threads per block (F0). A larger launch fails with
`launch <kernel> grid=... block=... failed: block ... exceeds this GPU's limits (...)`.

## What F1 would buy [M, `results/over-512.md`]

F1 is the compiler pass for blocks over 512; held.

- 2.7.1 to 2.7.6 and 2.8.0: 2 kernels declare over 512, all with a 512 version. F1 buys nothing.
- 2.8.1 to 2.8.4: `PxgCudaDeformableSelfCollisionBruteBatched` (cap 1024) has no smaller version. This
  is cloth self-collision. Borderlands 2's runtime (2.8.4.10) is one of them.
- The other kernels over 512 are cloth solvers with 512 versions. That PhysX picks those when told 512
  is not proven [G].

## Guest files (design, not built)

Our own `cudart32_65.dll`, `nvcuda.dll`, `nvapi.dll` beside the game, found by Windows' normal search.

- They contain no NVIDIA bytes, headers or strings; the version block says HyperWin.
- Our cudart implements only the 32 functions the PhysX 2.x cores import and refuses the rest loudly.
- PhysX itself comes from the game or the user's own install. We never download or install it. When it is
  missing the Send To script says one line: "GPU PhysX needs NVIDIA's PhysX System Software. Install it
  yourself, then run this again."
- Send To never overwrites. If any of the three names already exists and is not ours, it places nothing
  and says which file is in the way. A partial set would not work, so it never places only some.
- Removal deletes only files that are ours (version block says HyperWin).
- Kernels arrive at run time from the user's own PhysX files and are compiled on the phone. Nothing made
  from them ships. SPIR-V stays in memory; the Vulkan pipeline cache lives in the app's private cache
  folder on that phone (`physx/pipelines-<driver id>.bin`), is never uploaded, and goes with "clear cache".

### The Pre-Sequel (from `stubs/inspect-game.ps1`; this game copy is a repack with a flagged file)

Its own `PhysXCore.dll` 2.8.4.6 imports `cudart32_41_22.dll` and holds **no PTX**, so nothing can
translate it. The exe asks for the runtime id that System Software maps to the 2.8.4.10 core, which has
PTX and imports `cudart32_65.dll`, a name the game does not ship. So the user must install NVIDIA's System
Software, our one runtime name is `cudart32_65.dll`, and nothing clashes. The exe also loads `nvapi.dll`
by bare name, so the game itself sees our NVAPI too. All of this rests on files that may be altered;
`ApexFramework_x86.dll` could not be read (Windows Defender: Floxif).

## Load-order test (needs the guest)

`stubs/build.sh` makes the stand-ins. **Step 1 passed in the guest** [M]: with our three DLLs beside the
program, `PhysXDevice`-style System32-only loads return our loaded modules; a full System32 path does not.

1. **`probe.exe`** with the three DLLs in one folder. No PhysX needed, seconds. It repeats
   `PhysXDevice`'s System32-only loads and prints which file each one gets. Pass: the two "after" System32
   lines show our folder; the full-path line fails.
2. **A real PhysX program** (FluidMark, with PhysX System Software installed by the user): the same DLLs
   beside the exe; `hwphysx-stub.log` shows which module calls what. Pass: `PhysXDevice.dll` appears as a
   caller of our `nvcuda` or `nvapi`.

The stubs compute nothing and fail every allocation, so PhysX stays on the CPU.

## Checkpoint 2, desk part

| Path | What |
|---|---|
| `wire/hwphysx_wire.h` | the messages; sizes and offsets asserted, compiled for i686, Android and the Mac |
| `guest/nvcuda.cpp`, `guest/cudart.cpp`, `guest/channel.cpp` | the 32-bit front end; `channel.h` is the whole transport interface |
| `guest/build.sh` | the i686 DLLs (runtime names from `CUDART_NAMES`) and `ringtest.exe` |
| `host/server.cpp` | the phone's decoder on pxvk's runtime: `libhwphysx.so`, or `hwphysx-server` in the harness |
| `guest/ringtest.cpp` | the CUDA runtime calls end to end, and a step model |
| `integration/` | the hunk for `hwgpu_host.cpp` and the Send To lines |
| `assets/gpu/physx/use.cmd` | the Send To script: on, off |

### Loopback harness [M, Mac; `results/loopback-mac.txt`]

The stand-in is a shared file with the real ring layout and `hwgpu_ring.h`'s own read and write, between
two processes. `./build.sh host`, then set `HWPHYSX_SERVER` (and `HWPHYSX_GUEST` for opcheck).

- `ringtest`: fatbin registration, texture, kernel variable, configure and launch, pinned and ordinary
  read-back, memset, 20 MiB through the 8 MiB staging ring, events, refusals, a late error. PASS.
- `phonecheck-ring smoke` and `sort`: PASS. pxvk's `opcheck`, its native side going through the ring:
  223 variants exact, 0 differ, 23 refused (32-lane operations).
- Android binaries build; they have not run on the phone.

**Crossings per step:** one message per launch and per copy, one for the wait, **one answer**. A launch is
80 bytes plus nothing back; the answer is 32 bytes. With 8 launches: 11 messages, 784 bytes out. With 47:
50 messages, 3.9 KB. Copy payloads go through the shared area: once on the way up; on the way down
into pinned memory the guest copies nothing (the phone copies into the shared area at the wait). Real per-step copy sizes still need PhysX running.

### On the phone [M, `results/phone-checks.txt`, `results/ring-tuning.txt`]

Same checks pass through the ring (guest and decoder as two processes in the shell; not the app, not
Windows).

**Where the time went (untuned, one timed run, median of 100 steps).** Handling the calls on the phone is
small (0.05 ms for 8 launches, 0.18 for 47), as are the first wake (0.1 ms) and seeing the answer
(0.1 ms). The largest part is submit-to-done on the GPU, and it **changed with how the CPU waited**: 1.26 ms
untuned, 0.70 ms tuned, same kernels. Clocks and core placement move this more than the ring does [G for
the mechanism].

| ms per step, median of 5 (range) | 8 launches | 47 launches |
|---|---|---|
| no ring (pxvk in one process) | 0.54 (0.53-0.76) | 3.02 (1.84-6.44) |
| ring, untuned | 1.75 (0.80-3.00) | 3.93 (3.60-8.15) |
| + phone waits like HwD3D (tight timer slack, yields) | 1.61 (0.69-2.01) | 4.56 (2.59-8.10) |
| + guest yields for the answer | 1.58 (1.50-2.01) | 4.31 (3.37-5.78) |
| + a step's calls written once | 1.90 (0.72-3.22) | 5.04 (2.32-7.62) |
| **all three (4 ms spin)** | **0.77 (0.70-1.55)** | **3.77 (3.56-4.11)** |
| all three, pinned to cores 4-7 (diagnosis only) | 0.54 (0.41-1.45) | 2.47 (1.83-3.14) |

- No single change shows a clear effect above the run-to-run spread. Together they take about 1 ms off an
  8-launch step; at 47 the median barely moves, the spread narrows.
- Left over against no ring: about **0.2 ms (8) and 0.75 ms (47)**, medians. The earlier 1.6 and 3.8 ms
  were partly a bad clock state.
- **Harness only:** the guest's sleeping wait. In Windows `hwgpu_pause` already yields below 1 ms, and then
  uses millisecond timers; our 4 ms yield before that is meant to avoid those. Untested in Windows.
- **Real in the app:** the phone's wait, the batching, the cost of waking across processes, core placement.
  Pinning the cores is not shipped, and the no-ring run was not pinned, so the last row is not a saving.
- **Core placement is the real lever** (the pinned row). Note for later. The app does not pin threads
  without asking: the main work owns thread placement there.

### The spin bound [M, `results/spin-bound.txt`]

Both halves only yield while they wait, up to a bound, then sleep. One setting: `HWPHYSX_SPIN_US` in the
guest, sent with HELLO. **Default 200 us**, as HwD3D uses on the phone (maximum 4000).

| ms per step, median of 5; CPU per step guest / phone | 200 us | 4000 us |
|---|---|---|
| steps back to back, 8 launches | 2.22 | 0.67 |
| steps back to back, 47 launches | 5.15 | 3.43 |
| 14 ms apart, 8 launches | 3.62; 0.56 / 1.99 | 3.68; 2.47 / 4.60 |
| 14 ms apart, 47 launches | 8.90; 1.01 / 4.71 | 7.83; 2.88 / 6.20 |

A long spin only pays when steps follow each other at once. Spaced as frames are, it buys nothing at 8
launches and about 1 ms, inside the spread, at 47, for two to four times the CPU. In Windows,
`hwgpu_backoff` itself yields for waits under 1 ms, so the guest spins somewhat whatever the bound.

### The phone's clocks follow how busy it looks [M]

The same kernels, submit to GPU done: 1.26 ms with sleeping waits, 0.70 ms with yielding ones. Steps with a 14 ms idle
gap before each (as frames would space them) take two to five times as long as the same steps back to back (8 launches 0.67 to 3.62 ms; 47: 3.43 to
8.90, depending on the bound). The likely cause is clock scaling and core placement [G]. So timings from a
tight loop flatter what a game will see. The no-ring baseline was not measured with gaps.

### What a copy costs [M, Windows, first ring test, 2026-11-27]

A copy waits for nothing by itself. The ring test's "copy" times are a copy **and its own wait**: about 2.4 ms
at 64 KiB in all three directions. That is the price of one wait.
- [R] An upload, and a read-back into pinned memory, are one-way messages; they travel and run with the next
  wait. [M] A step with both and 8 launches took 2.86 ms with one answer.
- The copy itself, from the growth with size: about 0.5 ms per MiB up, 0.3 down into pinned, 1.2 down into
  ordinary memory. So 64 KiB should cost 0.02 to 0.08 ms on top of the step's wait.
- A read-back into **ordinary** memory blocks, async or not: one wait per 2 MiB piece.
- `cuStreamQuery`, `cuEventQuery` and `cuEventSynchronize` are full waits.
- A kernel variable's address was asked for at every `cudaMemcpyToSymbol` (one extra answer each). Now once.
- Where one wait goes: [M, phone shell, no ring] 0.75 to 1.0 ms is GPU submit-to-done alone. The rest is the
  ring, wake-ups and clocks; the split in Windows is not measured. Both sides sleep after 200 us, and a
  longer spin made back-to-back steps much faster but not steps a frame apart (spin bound, above). [R] With
  the shipped ring header, Windows' wait goes to millisecond timers after about 250 yields. [G] It can see an
  answer up to 1 ms late.
- [R] The phone starts a step's GPU work only when the wait arrives, so a game's CPU work cannot overlap it.
  [G] Submitting earlier (at the step's last read-back) is the next thing worth trying; it is not built.

### Copy sizes and zero-copy

Not zero-copy yet: uploads from pinned memory are staged too, because PhysX reuses that memory at once;
the phone copies pinned read-backs into the shared area at the wait. Extra time per MiB against direct,
roughly: 0.1 ms up, 0.2 ms down into pinned, 0.6 ms down into ordinary memory. So zero-copy is worth 1 ms a
step only from about **10 MiB up, 5 MiB down into pinned, or 2 MiB down into ordinary memory**, per step.
Below that the cost of a wait dominates. PhysX's real sizes are still unknown.

### Export tables

Every 32-bit 2.x core names one private CUDA export table, the context one [M, bytes]. The 2.8.4.10 core
calls only its create function, and falls back to `cuCtxCreate_v2` if the table is refused [R,
disassembly]. `PhysXDevice` asks for none. We serve that table. Any other id gets an error, no table, and a
line with the full id in `%TEMP%\hwphysx.log`. NVIDIA's own CUDA runtime asks for five more, which does
not matter when ours replaces it. One APEX runtime (`73BE2921551D`) carries its own copy of NVIDIA's
runtime in `ImplicitLibs`; GPU APEX there would meet those refusals.

### What a game sees of our NVAPI

pxvk's `nvapi.cpp` with one change (`android.patch`). It tells callers apart only by what they ask.

**Answered (eight):** `NvAPI_Initialize` (success), `NvAPI_Unload`, `NvAPI_GetDisplayDriverVersion` (99999,
adapter "pxvk Vulkan device"), `NvAPI_SYS_GetDriverAndBranchVersion` (99999, "r999_99"),
`NvAPI_GetPhysicalGPUFromGPUID`, `NvAPI_GetGPUIDfromPhysicalGPU`, `NvAPI_GPU_CudaEnumComputeCapableGpus` and its
private second form (one GPU, CUDA and PhysX capable).

**Everything else** returns `NVAPI_NOT_SUPPORTED` (-104): among them physical and logical GPU enumeration, GPU
name and PCI ids, display handles, driver settings (profiles), stereo, and every Direct3D extension call.

Still visible to a game: `Initialize` succeeds, and the two driver-version queries answer. PhysX calls both
[R, pxvk's native trace], so they stay. A game that decides "NVIDIA" from those alone still could. That is the risk that stays.
The numbers returned, driver 99999 and branch "r999_99", are pxvk's own (its NVAPI follows ZLUDA's). They
are not a real driver version; presumably chosen high so that no "driver too old" check refuses [G]. A game
that compares versions would read them as newer than anything.
Each id a program asks for is logged once to `%TEMP%\hwphysx.log` with the program's path: the first real run
tells us what The Pre-Sequel asks.

### Integration

- `integration/hwgpu_host.diff`: 26 added lines against the main work's `hwgpu_host.cpp` (sha256
  `ddf75700479e95fd...` when written). A channel whose first message carries our magic is handed to
  `libhwphysx.so`'s `hwphysx_serve`, on its own thread, as HwD3D's is. `HWGPU_VERSION` unchanged.
- **Handed over, never rebuilt over** (`results/handed-over-spin200.sha256`): `build/android-spin200/libhwphysx.so`
  (`a3e020bd...`) and, in `build/guest-spin200/`, `nvcuda.dll`, `cudart32_65.dll`, `nvapi.dll`, `ringtest.exe`;
  `assets/gpu/physx/use.cmd`. The build scripts refuse those folders. A replacement is built elsewhere, and
  its path and hash are told first. The earlier set (`build/android`, `build/guest`) is superseded.
- That library has served the harness on the phone, loaded by name (`host/loadtest.cpp`, built into
  `build/loadtest`): all checks pass. (Before the Windows run below.)
- The library: SONAME `libhwphysx.so`; NEEDED `libhwgpu.so` (ours, in the APK; it has no SONAME, as for
  `libhwd3d.so`), `libdl.so`, `liblog.so`, `libm.so`, `libc.so` (NDK public); it opens `libvulkan.so` itself.
  C++ runtime linked in; 16 KiB pages; API 31 (the app's minimum is 34). Exports only `hwphysx_serve`. It goes
  where `libhwd3d.so` goes and keeps its cache and log in the app's `cache/physx`.
- `integration/gpu-install.lines`: two Send To entries.

### First Windows run: failed before the phone, and the replacement

- [M, by the integrator] `ringtest.exe` (`9873f294...`) ended with 0xc0000005 at offset 0x1a56, no output, no
  PhysX channel on the phone.
- [Read, disassembly] That offset is the result compare loop reading pinned memory through a null pointer: every
  earlier call had failed, the test went on, and the buffered output was lost.
- [Read, not yet confirmed in Windows] Cause: `guest/channel.cpp` used `include/hww_user.h`, the older driver's
  transport. The shipping driver (hwtriton) needs `gpu/guest/hwd3d/triton/hww_user.h`, now used.
- Also: a full fence after waits on the phone (x86 translation); every failure is logged with call, status and
  GetLastError to `%TEMP%\hwphysx.log`, stderr and the debugger; `ringtest` writes unbuffered steps, stops at
  the first failure (exit 3 no device, 10+step a check, 90 a wait, 99 a crash with its address).
- Build: `HYPERWIN=<tree with the triton transport> HYPERWIN_WDK=<its gpu/work/wdk> PHYSX_GUEST_OUT=<new folder>
  guest/build.sh`. Replacement set: `build/guest-triton/` (`results/new-guest-triton.sha256`).
  `libhwphysx.so` is unchanged.

**Passed** [M]: with `build/guest-triton/`, all 20 steps, in the app (checkpoint 2 done). Since then, built and
not yet run in Windows: `build/guest-globals/` and `assets-next/gpu/physx/use.cmd`
(`results/new-guest-globals.sha256`): kernel variable addresses asked once, two more ring test lines (an empty
wait; both copies on one wait), the guest's CPU per step, and "off" names the log.

### Test plan for the first Windows run

1. App with the hunk and `libhwphysx.so`; nothing else changed. Existing graphics checks still pass.
2. In a new folder in the guest: `ringtest.exe`, `nvcuda.dll`, `nvapi.dll`, `cudart32_65.dll` from
   `build/guest-triton`. Run it. Pass: `ringtest: PASS` (needs the channel, the heap mapping and the decoder;
   no PhysX). Keep its output and the app's `cache/physx/physx.log`. On failure, delete the folder; no
   system file was touched.
3. Run it again: the log should show pipelines prepared from the cache.
4. Only then, with the System Software installed by the user: a PhysX program (FluidMark), Send To "GPU -
   PhysX effects (pxvk)". Pass: the log shows PhysX modules loading and launches without errors, and the
   effects look right. Then Send To "off" and check the folder is as before.
5. Then a game.

## Provenance

| File | Written from | Third-party code inside |
|---|---|---|
| `cudart32_65.dll` (stub) | public CUDA Runtime API names and signatures; the import names PhysX cores list. Argument byte counts were cross-checked against the installed runtime's `ret` sizes (read only) | none beyond llvm-mingw's start-up code |
| `nvcuda.dll` (stub) | public CUDA driver API | same |
| `nvapi.dll` (stub) | our logging wrapper | pxvk `src/runtime/nvapi.cpp` (MIT or Apache-2.0), whose interface ids follow ZLUDA's (MIT or Apache-2.0) |
| `replace.cpp` | our own PTX program, written from the sort's observed behaviour; it holds a hash of the one kernel body it replaces, no NVIDIA code | none |
| our `nvcuda.dll`, `cudart32_65.dll`, `wire/`, `host/server.cpp` | ours, from the public CUDA driver and runtime APIs; device property layout from the public API, its read fields checked against the PhysX core's own use; the one private table id from pxvk | pxvk `cuda_abi.h` (MIT or Apache-2.0); `hwgpu_ring.h` is HyperWin's |
| `nvapi.dll` (shipping) | pxvk `src/runtime/nvapi.cpp` with our not-supported answer and id log | pxvk (MIT or Apache-2.0), ids as ZLUDA |
| `libhwphysx.so` | `host/server.cpp` plus `libpxvk.a` | as below |
| `libpxvk.a`, `phonecheck`, `pxvk-opcheck`, `pxvk-warptest` | pxvk at `c672055` plus `android.patch`, `shim/` | pxvk (MIT or Apache-2.0), SPIRV-Headers (MIT), Vulkan-Headers (Apache-2.0 or MIT), volk (MIT) |

pxvk's licence files are in `build/pxvk/`. They must ship with anything built from it.
