# GPU PhysX in HyperWin: feasibility

Question (2026-11-27): Borderlands may be held back by PhysX. Can HyperWin run PhysX games with GPU
acceleration, starting from ZLUDA (https://github.com/vosen/ZLUDA/discussions/31)? It must not be specific to
Mali GPUs.

Status: research only. Nothing built, nothing measured on the phone. Each claim is marked **[web]** (read on
the linked page), **[code]** (read in this tree), or **[guess]**.

## Update, same day: pxvk

The user found https://github.com/Peter0x44/pxvk (MIT or Apache-2.0, active as of 2026-11-22) **[web]**. It is
the back end this note calls missing: it replaces `nvcuda.dll` in a 32-bit PhysX 2.7/2.8 program, compiles
PhysX's own PTX kernels to SPIR-V at run time and runs them with Vulkan compute. It lists Borderlands 2
(fluids, cloth, its PhysX benchmark), Mirror's Edge, both Batman games, FluidMark and the SDK samples as
working, and measures FluidMark at 283 steps/s against 269 on native CUDA and 39 on CPU PhysX (RTX 3070).

What still does not fit HyperWin, and so what a port must change:

- it needs a 32-bit Vulkan driver inside Windows; `hwtriton` has no guest Vulkan;
- its compiler and Vulkan code would run as translated x86; that work belongs on the phone;
- it loads by starting the game suspended and redirecting DLL loads, or through a proxy `dinput8.dll`. We
  do not hook. PhysX looks for `nvcuda.dll` in the system folder, so placing our file there should do;
- it is 32-bit only. PhysX 3 and later are not supported.

So "the back end is missing" below is outdated. The size drops from "write a compiler" to "split pxvk along
the CUDA driver calls: a thin 32-bit `nvcuda.dll` in Windows that forwards over our ring, and pxvk's compiler
and Vulkan code built for Android on the phone". The risks below still hold, the round trip per physics step
above all. A separate thread started on this on 2026-11-27 with a desk study first.

Also learned the same day: Borderlands: The Pre-Sequel on our machine already has `PhysXLevel=0` (Low).
The extra effects are off, so PhysX's GPU path is not what slows it today, and changing the ini did nothing
because it was already at the lowest setting.

## Short answer (as first written, before pxvk)

- ZLUDA as it ships cannot run in HyperWin. It turns CUDA into AMD's HIP runtime and needs an AMD GPU driver
  in Windows. Our Windows guest has neither, and the GPU is on the phone.
- ZLUDA's *design* for old 32-bit PhysX games is a close match for ours, and its code is Apache-2.0 / MIT, so
  it can be reused. What is missing is the back end: a compiler from CUDA kernels to Vulkan compute, run on
  the phone. Vulkan compute is vendor neutral, so this meets the "not Mali specific" rule. ZLUDA's author
  called exactly that back end "a large effort" and did not build it.
- GPU PhysX would not make Borderlands' base physics faster. In PhysX 2.x the GPU runs only the extra effects
  (particles, cloth, fluid). Rigid bodies, characters and collisions stay on the CPU.
- So the first step is a measurement, not a build: how much of Borderlands' frame is PhysX, and which PhysX
  setting is the game on. That costs an hour. The build costs months.

Recommendation: measure first (section "First step"). Build only if the number is large and the user wants
the extra effects.

## What GPU PhysX is in these games

- Borderlands 2 is built on PhysX SDK 2.8.4 **[web, one secondary source]**. The Pre-Sequel shares its engine;
  the same version is likely **[guess]**.
- The game has a PhysX setting. Low turns the GPU effects off. Medium and High add flying debris, cloth and
  fluid effects **[web]**. With an NVIDIA card those effects run on the GPU through CUDA; on any other
  machine they run on the CPU, which is known to be slow even on fast PCs **[web]**.
- In PhysX 2.x the GPU solvers cover fluids, particles, cloth and soft bodies. GPU rigid bodies came with
  PhysX 3.4 **[web]**. So "GPU PhysX" in a 2.8 game means "the extra effects are affordable", not "physics
  is faster".
- A community tip: `PhysXLevel` in `WillowEngine.ini` (0 turns the effects off) **[web, unverified]**.

What this means for us: under HyperWin the game is 32-bit x86 code translated by Windows. Its base physics
(`PhysXCore.dll` and friends) is translated too, which costs several times a native run. If the game sits on
Medium or High with no NVIDIA card, the effects run on that translated CPU path and could be a real share of
the frame. If it sits on Low, GPU PhysX would change nothing.

## What ZLUDA has today

- Discussion #31 was opened in 2021 as an idea and closed by ZLUDA's author on 2026-06-29 with "it's
  becoming a reality" **[web]**.
- PR #651 "32 bit CUDA support" was merged 2026-07-08. The author's blog calls it "PhysX pre-alpha": fluid
  simulations can glitch, loading into Steam games is rough, and it was tested on one PC **[web]**.
- Design, from the PR **[web]**:
  - `zluda32`: a 32-bit `nvcuda.dll` that the game's PhysX loads. It forwards every CUDA call.
  - a Windows named pipe carries the calls to `zluda64_server`, a 64-bit process that does the GPU work.
  - 64-bit handles and pointers are mapped to 32-bit ones; a compiler pass rewrites the kernels' memory
    access for 32-bit pointers.
  - a small `nvapi.dll` stand-in.
- Games reported working in the PR thread: Mirror's Edge, Alice: Madness Returns (PhysX 2.8.4.4), Mafia II,
  NVIDIA's own samples and FluidMark **[web]**. Alice uses the same SDK generation as Borderlands 2.
- The old games need NVIDIA's "PhysX System Software" installed; that is where the PhysX 2.x runtime lives
  **[web]**.
- Back end: AMD only. The blog speaks of AMD GPUs and the ROCm/HIP runtime that comes with the AMD driver;
  the PR thread speaks of "HIP nightlies". No Vulkan, OpenCL or Intel back end is described **[web]**.
- Known speed limit even on a PC: the named pipe between the two halves **[web]**.
- One warning for newer games: PhysX 3.4's notes say `nvcuda.dll` is checked for an NVIDIA signature and
  the program exits if it fails **[web]**. The 2.8-era games above evidently do not do this.
- License: Apache-2.0 and MIT **[web]**.

## Why it does not drop in

1. No HIP. The 64-bit half needs AMD's runtime and an AMD driver. The guest has `hwtriton`, which forwards
   Direct3D to the phone and has no compute interface for CUDA **[code]**.
2. Wrong CPU. ZLUDA's 64-bit half is an x64 Windows program. In our ARM guest it would itself run
   translated.
3. The GPU is not in Windows. Every GPU job crosses our ring to the phone **[code]**. ZLUDA's halves sit in
   one PC and are already limited by their pipe.

## What a HyperWin version would look like

The same split, with our transport and a new back end:

```
32-bit game -> PhysX 2.8 runtime -> nvcuda.dll (ours, 32-bit, thin)
            -> shared-memory ring  -> phone: CUDA kernel compiler -> Vulkan compute -> any GPU
```

Parts and their state:

| Part | Reuse | New work |
| --- | --- | --- |
| 32-bit `nvcuda.dll` front end (the CUDA driver calls PhysX makes) | ZLUDA's `zluda32` shows the exact call list | port to our ring in place of the named pipe |
| Transport | our shared-memory ring and heap **[code]** | a new channel kind; buffers placed in the shared heap so the phone reads them without a copy |
| Kernel compiler: CUDA's PTX text to something the phone's GPU runs | ZLUDA's PTX parser and its 32-bit pointer pass | the SPIR-V compute back end. This is the piece ZLUDA does not have, and the largest |
| Running the kernels | Vulkan compute, present on every Android GPU | memory model: CUDA kernels use raw pointers; Vulkan needs them as offsets into buffers |
| PhysX runtime in the guest | NVIDIA's PhysX System Software installer (x86) | check that it installs and loads under Windows on ARM |
| NVIDIA detection | ZLUDA's `nvapi` stand-in | see "Rules" below |

Why it is vendor neutral: the phone side is plain Vulkan compute. Nothing in it would be Mali specific.
MaliVK could later make it faster on Mali, but it would not be needed.

## Risks

- **It may not be faster.** Results of each physics step must come back to the game every frame, because
  the game draws the particles and cloth itself. That is a round trip from Windows to the phone and back per
  step, on top of our per-frame wait. ZLUDA is already bound by its pipe on a PC. Our crossing is longer.
- **The GPU is shared.** The same chip is drawing the game. Compute jobs take time from rendering, and a
  phone chip has far less to spare than the desktop cards these effects were written for.
- **Size.** A PTX to SPIR-V compiler with CUDA's memory model is months of work, with long-tail bugs
  (ZLUDA's own fluids still glitch after years on a simpler back end).
- **Base physics is untouched.** If the cost is in rigid bodies and collisions, none of this helps.
- **Newer games may refuse.** PhysX 3.4 and later check the DLL's signature. Getting past that would mean
  patching, which the project does not do.

## Rules check

- "DirectX translation stays on the phone": this is not DirectX, but the same idea applies and the design
  honours it. The guest DLL only forwards.
- "No hooks, no patching of games or Windows": the DLL is loaded by name, as ZLUDA does. No patching.
- **Needs the user's ruling:** PhysX turns its GPU path on only when it believes an NVIDIA card with CUDA is
  present. ZLUDA answers that with a stand-in `nvapi.dll`. For us that means a DLL in Windows that says
  "NVIDIA" to one library. It forces no Windows setting, but it is a claim about hardware that is not there.
- Anti-cheat: one more non-Microsoft DLL in the game's process. Worth knowing before use in online games.

## Other ways to the same goal

1. **Set PhysX to Low.** Free. If the game is on Medium or High today, this may be most of the gain.
2. **Run the kernels on the phone's CPU, natively.** Same front end and transport, but the phone compiles
   the kernels to ARM code and runs them on its big cores. No GPU contention, no Vulkan memory model.
   ZLUDA's author thinks a CPU back end is a bigger job than his GPU bridge **[web]**; for us the comparison
   is different, because our alternative is a new GPU back end either way. Worth a second look only if the
   measurement says PhysX matters.
3. **Wait for ZLUDA to grow a Vulkan back end.** Not announced. Do not plan on it.

## First step (no build)

1. Read the game's PhysX setting on our machine (`PhysXLevel` in `WillowEngine.ini`, and the in-game menu).
2. With the sampler the main thread already has (the per-module stack sampler used for the x86 driver's
   share), report the share of the game's threads spent in the PhysX modules, at the menu and in play, on
   Low and on the game's default.
3. Compare frame rate on Low against the default, same scene.

Decide from that:

- PhysX share small, or Low already in use: stop here. PhysX is not the bottleneck.
- Large share in the *effects* on Medium/High: Low is the fix today. A GPU path is then a feature
  ("effects on"), not a speed fix, and can be weighed as one.
- Large share in *base* physics: GPU PhysX cannot help. The gain is in faster translated code or fewer
  physics steps, a different project.

## Sources

- ZLUDA discussion #31: https://github.com/vosen/ZLUDA/discussions/31
- ZLUDA PR #651, 32-bit CUDA support: https://github.com/vosen/ZLUDA/pull/651
- ZLUDA blog, Q1/Q2 2026, "PhysX pre-alpha": https://vosen.github.io/ZLUDA/blog/zluda-update-q1q2-2026/
- ZLUDA repository: https://github.com/vosen/ZLUDA
- NVIDIA, Borderlands: The Pre-Sequel PhysX effects:
  https://developer.nvidia.com/content/borderlands-pre-sequel-4k-and-advanced-physx-effects
- PC Games Hardware, Borderlands 2 PhysX levels (names SDK 2.8.4):
  https://www.pcgameshardware.de/Borderlands-2-Spiel-19285/Tests/Borderlands-2-Physx-Detailstufen-Vergleich-1027381/
- NVIDIA forum, GPU features of PhysX 2.x: https://forums.developer.nvidia.com/t/gpu-features-of-physx/31998
- NVIDIA docs, GPU rigid bodies (PhysX 3.4): https://docs.nvidia.com/gameworks/content/gameworkslibrary/physx/guide/Manual/GPURigidBodies.html
- NVIDIA forum, PhysX on non-NVIDIA cards: https://forums.developer.nvidia.com/t/useing-physx-sdk-with-non-nvidia-video-cards/27501
- PC Gamer, 32-bit PhysX dropped on RTX 50:
  https://pcgamer.com/hardware/graphics-cards/nvidia-has-quietly-ended-support-for-32-bit-physx-on-its-new-rtx-50-series-so-games-like-batman-arkham-city-might-look-and-run-better-on-older-gpus
