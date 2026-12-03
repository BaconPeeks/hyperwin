# Checkpoint 0: desk study of GPU PhysX through Vulkan

2026-11-27. Nothing ran on the phone. Marks: **[R]** read in source or docs, **[M]** measured, **[G]** guessed.
pxvk read at commit `c672055` (MIT or Apache-2.0). Nothing from pxvk or ZLUDA is copied into this tree yet.

**Scope.** In PhysX 2.x the GPU runs only the extra effects (particles, cloth, fluids). Rigid bodies,
characters and collisions stay on the CPU. A game with effects off gains nothing. Borderlands: The
Pre-Sequel on our machine has `PhysXLevel=0` today [R, feasibility note].

**Accepted.** Rulings: PhysX may be told an NVIDIA CUDA GPU exists; files go beside the game through a
Send To entry, never system-wide; design A. Sections 3, 5 and 7 are overtaken by `CHECKPOINT1-STOP.md`
(measured phone limits, and how PhysX really loads these files).

**Design B, not chosen (background).** pxvk inside Windows on `vulkan_hwgpu_x86.dll`. It depended on
`hwtriton` gaining 32-bit Vulkan, which is not started. The compiler and all of pxvk would run translated.
The gfxstream driver forwards each call over the ring [R]: recording and submit are one-way, but each
pxvk wait costs four round trips (wait, memory sync, fence reset, pool reset), and the phone flushes the
CPU cache of every shared range the process maps on each sync [R]. The user chose A as faster.

## Verdict

The split holds. The control traffic is tiny. The open risks are Mali speed under warp emulation, GPU
time shared with rendering, and unknown per-step copy sizes.

## 1. pxvk and the split line

`src/ptx` (PTX to SPIR-V, no OS or Vulkan use), `src/vk` (heap, batching, pipelines), `src/runtime`
(CUDA driver API plus six private export tables that CUDART uses) [R].

Split at the public `cu*` level:

- **Guest** (x86 `nvcuda.dll`): exports and stubs, the private tables, context stack, context-local
  storage and its destructors, 32-bit handles, fixed device queries, fatbin sizing.
- **Phone**: pxvk's `cu*` functions built natively, called by a message decoder. So `runtime.cpp` is
  reused rather than rewritten [G until built].

pxvk implements these families [R]: init and device queries; context; module (load, function, global,
texref, surfref); memory (alloc, pinned, HtoD, DtoH, DtoD, memset, each partly Async); texref setters;
`cuLaunchKernel`; stream; event; export table. Which subset PhysX really calls is not listed in the docs
[not known]. `tools/nvcuda-trace` would list it, but needs an NVIDIA PC.

State that crosses: PTX/fatbin bytes (load, per scene change), kernel name and parameter layout,
handles, device addresses (already 32-bit offsets), texture bindings, launch shape and parameters.

Calls needing a reply: init, alloc, module load, get function, function attribute, synchronize, event
and stream query, synchronous DtoH. The rest can be one-way with a sticky error.

## 2. Data path per step

- 17 modules load, one 32 MiB pinned pool, `cuMemAlloc` pools of 128 to 256 MB [R].
- Unreal Tournament 3: 6 to 9 launches per step, about 62 steps/s (117 with cloth), 7 to 8% of time
  waiting on the GPU, on an RTX 5070 [R].
- Mirror's Edge: one `cuCtxSynchronize` per fluid step; pxvk says about one submission per step [R].
- Borderlands 2 benchmark: 250,000 launches of 64 kernels in 85.8 s [R], so about 47 per step [G].
- Launch message under 512 bytes, so under 50 KB of control per step [G].
- **Bytes uploaded and read back per step: not published, not known.** Guess 1 to 5 MB each way for a
  busy fluid scene [G].

Ring cost: round trip 1 to 7 us (`d3d/README.md`, d3dping) [M by the main work, not by me]. The poll
backoff sleeps about 0.3 ms after a one-frame idle gap (`hwgpu_backoff`) [R]. One wait per step is
therefore well under 1 ms of transport [G]. ZLUDA's named pipe problem should not repeat [G].

Copies: `cuMemHostAlloc` can hand out shared-heap memory, so pinned transfers are phone GPU copies with
no guest copy. Other transfers copy once through staging. Imported heap memory is not GPU coherent on
this phone and needs cache cleaning [R, earlier bug]. The CUDA heap itself stays on the phone.

To get real numbers: run stock pxvk with `PXVK_LOG` and `PXVK_API_LOG=1` on any x86 Windows PC with a
Vulkan GPU. It logs `up=`/`down=` and every copy [R]. Needs the user. Otherwise checkpoint 2 measures it.

## 3. Vulkan needs against the phone

Required: Vulkan 1.1, compute queue, `robustBufferAccess`, 768-invocation workgroups [R].

| Item | Mali-G78 expectation | Fallback |
|---|---|---|
| 32-lane subgroups | Valhall default is 16 [R, pxvk `gpus.md`; PanVK also reported 16] | warp emulation (workgroup barriers) |
| 768 invocations | **unverified, hard requirement** | none today |
| `maxStorageBufferRange` >= 512 MiB | likely not [G] | split heap; needs non-uniform storage indexing [R] |
| 42 KiB shared memory (cloth) | likely 32 KiB [G] | storage-backed shared memory |
| fp32 flush/preserve, NaN preserve | unknown | `.ftz` emulation; without NaN preserve results may be wrong |
| maximal reconvergence | needs Arm r49+ [R] | not used by emulated warps [G] |
| float atomic add | unknown | compare-and-swap loop |
| `shaderInt64`, 8/16-bit storage | not needed by PhysX 2.x [R] | |

vulkan.gpuinfo.org tables did not load by fetch, so no Arm driver value is confirmed. One
`adb shell cmd gpu vkjson` answers the table (read only). Nothing in the fallbacks depends on Mali.

Warp emulation at 16 lanes ran PhysX 2.x correctly on Intel; 15 APEX kernels fail there, so Arkham
Origins style APEX would not fully work [R]. Its speed on Mali is unknown and could erase the gain [G].

## 4. Build for Android arm64

- `src/ptx/{cfg,compiler,fatbin,parser}.cpp` compile with NDK 29, `aarch64-linux-android31`, `-Wall`,
  0 warnings **[M]**. Compiled on the Mac only; not linked or run.
- `src/vk/device.cpp`: needs `windows.h` replacements (timers, `_stricmp`, file rename) [R].
- `src/runtime/runtime.cpp`: `static_assert(sizeof(void *) == 4)`, Win32 calls, `__stdcall`, handles
  that are host pointers [R]. Needs a u32 handle table in the decoder.
- No ZLUDA-style pointer pass: modules must be `.address_size 32` and device pointers are offsets into
  one buffer, whatever the host width [R].

## 5. How PhysX finds the files

- CUDART 6.5 asks for the absolute System32 `nvcuda.dll`; CUDA 4.x asks by plain name [R,
  `loader.cpp`]. For a 32-bit process Windows redirects to SysWOW64 [G, standard behaviour].
- `PhysXDevice.dll` loads `nvapi.dll` with `LOAD_LIBRARY_SEARCH_SYSTEM32` [R], so SysWOW64 too.
- So two files in SysWOW64 (`nvcuda.dll`, `nvapi.dll`) should be enough, with no redirection [G until
  tried]. pxvk redirects only to avoid touching the system folder.
- pxvk's `DllMain` installs import patches. We must leave `loader.cpp`, `launcher.cpp` and the proxy out.
- Difference from pxvk: a system `nvapi.dll` and `nvcuda.dll` are seen by **every** 32-bit program, not
  only PhysX.
- PhysX System Software must be installed by the user. Whether it installs on Windows on ARM: unverified.

## 6. ARM64X front end

**No known game could use it. Do not build.**

- PhysX 2.x games with GPU effects are 32-bit [R, pxvk list].
- PhysX 3.3.2 notes: `nvcuda.dll` is checked for NVIDIA's signature and the application exits if it
  fails [R, via a fetch summary, not checked verbatim].
- A 64-bit 2.8.3 GPU runtime (`PhysXCore64`) exists [R]. No game confirmed to use it. It would need
  64-bit PTX pointers, which pxvk does not do [R].
- No PhysX 2.x ARM64 programs [G].

**The same check is a risk for the 32-bit file:** a 32-bit game on PhysX 3.3.2 or later that tries the
GPU could exit because our files exist [G from the note above]. Needs a test or a per-machine off switch.

## 7. Plan

| Step | Content | Size [G] |
|---|---|---|
| 1a | `cmd gpu vkjson`; stop if 768 invocations or non-uniform indexing is missing | one command |
| 1b | `physx/`: pxvk pinned, `ptx` + `vk` ported to Android; compile every extracted PhysX module, `spirv-val` | ~100 lines changed |
| 1c | on phone, off screen: pipeline creation for all kernels, `warptest`, `opcheck --cpu-reference`, timings | ~200 lines changed |
| 2 | guest `nvcuda.dll` + `nvapi.dll`; phone `libhwcuda.so` = runtime + decoder | ~1500 new lines, 2 to 3 weeks of sessions |
| 3 | Borderlands 2 benchmark map, effects on, with and without | |

Channel: own message magic on an existing GPU channel, as HwD3D does. `HWGPU_VERSION` unchanged. It needs
a small dispatch hunk in `hwgpu_host.cpp`, a file of the main work: **needs your ok**. PhysX takes one of
the 20 channels.

**First thing to build:** 1b, the arm64 off-screen compiler and pipeline test.

Limits of checkpoint 1: pxvk's replay checks need captures made on an NVIDIA card. Without them phase 1
shows "compiles, creates pipelines, passes self-checks", not "same results as NVIDIA".

Risks, largest first: Mali speed with warp emulation; GPU time taken from rendering; a compiler or driver
failure on Mali; PhysX 3.3.2+ signature exit; System Software on ARM; unknown copy sizes; a compute crash
taking down the renderer process.

## Needed before checkpoint 1

1. PTX: the user (or you) supplies NVIDIA's PhysX System Software installer; extraction stays untracked.
2. Phone go for `cmd gpu vkjson`.
3. `gpu/panvk-lab` found it could not execute from `/data/local/tmp` or open `/dev/mali0` there [R]. If the
   system Vulkan loader also fails from the shell, the only other route is the app's cache by `run-as`,
   which your rules forbid. Your call if it happens.
4. The user's ruling on NVAPI.
