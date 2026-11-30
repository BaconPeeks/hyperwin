# DirectX stability plan (2026-11-26)

Goal, in the user's words: fix the memory leaks and make DirectX work for sure, even if that means
rebuilding on VirtualBox's design over our shared-memory transport and leaving the current setup behind.

This plan is written by the orchestrator side chat. The main thread carries it out, one stage at a time,
and reports each stage for validation before the next.

## Order changed by the user (2026-11-26, later the same day)

The user asked why work continued on the current design instead of the Triton route. Decision: **Stage 0
is parked, and the Triton study starts now**, ahead of the gate. Reason: both open defects sit in the
parts Triton's design replaces (who submits commands, who composes windows), so fixing them in place
would be thrown away. The VirtualBox study is deferred. The gate (Stage 1) is still required, but it is
built alongside the port and is what the new path must pass; it is not a reason to keep testing the old
one. New order: Triton study (licenses, signed-driver verdict, fork feasibility, port plan in slices) →
port, slice by slice, with the gate growing with it.

## Triton study result and the port (2026-11-26, supersedes Stage 3's slice table below)

Full study: `gpu/work/triton-study/REPORT.md`. The user decided: rebase on Triton as basis and reference,
keep the swappable Vulkan backends, keep `:gpu` and `:games` separate.

- Signed Triton driver unchanged on a stock phone: **no** (the guest has no virtio GPU card; the driver
  binds only to it and needs a host that speaks its command set).
- Forking their kernel driver onto our ring: **feasible**. The virtio boundary is narrow (about 3.5k of
  22.5k lines). Hard points: no guest-backed memory on our transport, no per-command status replies, no
  device interrupt (timer and polling only), and their build expects Microsoft's compiler.
- Corrections to this plan: Triton's ring is written in user mode, like ours; the kernel owns contexts,
  memory, fences and presents. So slice R1 below is wrong and is dropped. We also have no guest
  interrupt; an earlier claim of mine said we did.
- Licenses: BSD for the kernel driver except `common/viogpu_pci.cpp` (GPL text, not taken); Triton's own
  user-mode code is MIT; generated protocol files are Apache-2.0 (not needed).

Port slices, each built and tested on the phone on its own, old driver kept installable throughout:

| Slice | Result | Test |
|---|---|---|
| S0 | the fork builds with our Mac toolchain, loads on our device | loads, start guard 0 |
| S1 | desktop through our ring | desktop, mode change, three restarts |
| S2 | kernel owns contexts and memory; a killed program is cleaned up | channels and grants return |
| S3 | our Direct3D driver part on the new kernel contract | dxtest, d3dfeat, d3d9test |
| S4 | swap chains in the guest, DWM composes, unseen programs paced | minimized 3 min flat, no black box, Borderlands menu |
| S5 | Direct3D 9 and 12 on the same | probes unchanged |

Decisions: build on the Mac with clang; keep WDDM 2.2 unless the memory model proves impossible before
S2. The phone-side DirectX replay (`gpu/host/hwd3d`) stays.

## Why the last two days felt like no progress

Every defect was found by accident, one at a time, while chasing another:

| Found 11-25/26 | Class | State |
|---|---|---|
| Games ran on Windows' software renderer (start guard, Code 37) | no check that our GPU is the one drawing | found, reset by hand |
| Windows rejected our adapter for Direct3D 9 (missing driver-only caps bits) | caps answered in two places | fixed |
| `:games` renderer aborted when a D3D9 program ended (buffers freed after their device) | lifetime order | fixed |
| Black box left on the phone after Borderlands quits | host layer and hole outlive the window | open |
| `:games` ran out of memory with a minimized D3D11 program at 3668 fps | nothing paces an unseen program | open |
| Driver update silently not applied after a forced stop | update path | backlog |
| `Display=0` gives Code 43 | untested mode | backlog |
| `hwgpuw` start guard trips (Code 37) after two clean restarts within 2 min | `DxgkDdiStopDevice` / D3 runs after the SYSTEM registry hive is frozen on shutdown/restart, so `Attempts` is not cleared | backlog |
| Killed windowed client on `hwgpuw` can leave full-screen `hyperwin-game` layer stuck opaque over desktop (`gpu/work/triton-out/pink-stuck-hwgpuw.png`, `pink-stuck-sf.txt`, `pink-stuck-logcat.txt`) | host layer outlives killed windowed client (same family as Borderlands black box; removed for windowed programs by `hwtriton`) | backlog |
| 11-26 10:27, blt-slice build on `hwtriton`: `:games` VK_ERROR_DEVICE_LOST during a kill loop, then the virtio control queue froze, DWM's channel never came back and Windows would not shut down (`gpu/work/triton-out/state-0926/REPORT-blt-slice.md`). Never reproduced (60 kills + a full replay, `REPORT-fix-3ab.md`) | cause unknown | parked. Planned defence if it returns: 3c dedicated device thread (built in pkg-fix2), 3d bounded guest waits (`wire.h` HWD3D_STALL_MS, in source, untested) and the `debug.hwd3d.fault` switch (in source, untested). If it comes back, read the 3a counters first (`HyperWinDbg: live ...`, they read while Windows is wedged) |
| Live driver swap (`install-driver.ps1` then `pnputil /restart-device`) from pkg-fix1 to pkg-fix2 hung with the device "Stopped" and the old driver still marked up; Windows then would not restart (`state-0926/wedge2/`) | device stop path, cause unknown | parked |
| Stick It To The Stickman (Unity 2020.3, x64): DXGI_ERROR_DEVICE_REMOVED then an access violation in UnityPlayer.dll before the menu (`state-0926/step1/Player.log`). Cause: raw/structured buffer views (D3D11DDIRESOURCE_BUFFEREX) became TEXTURE2D views and DXVK refused them | UMD view-dimension switch missing BUFFEREX | fixed in the UMD (b108be77), promoted 11-26 with per-device phone libs (stamp 7dfb16cb9711a1b9). 3 of 3 starts reach the menu (`state-0926/stall/`). The dark screen before the menu is a 50-100 s load: the main thread runs UnityPlayer and mono JIT code under x64 emulation, not waiting on the GPU. Menu runs about 14 fps: FINISH waits about 48 ms per frame |
| 11-26 13:35, Stickman run 3: Android's low-memory killer SIGKILLed `:games` (MemAvailable 1.8 of 11.8 GB). The game went down with it and Windows did not recover the game's device; after the restart the phone refused a 2000x2000 BC3_UNORM_SRGB texture (`state-0926/step1/run3-logcat.txt`) | the phone's memory is shared by guest RAM, MaliVK/DXVK and BC decode copies; nothing tells Windows that `:games` died | open. Costs to weigh: guest RAM size, MaliVK footprint, BC decode buffers |
| A hung game's layer stays over the desktop: with Stickman frozen (MaliVK test), the reset-graphics hotkey beeped but the screen kept the game's first frames | host layer outlives a hung (not killed) client; nothing times it out | open |
| Stickman main menu runs about 14 fps on the fix3 set: about 23 ms between presents plus about 48 ms waited in FINISH before each present (`state-0926/stall/REPORT-stall.md`, umd kp avg60 lines) | the UMD waits for the phone GPU to finish every frame before presenting, so CPU and GPU work never overlap | parked; first item of the speed work (same cost as the parked cost breakdown) |
| 32-bit programs on `hwtriton`: no x86 user-mode driver (the INF's UserModeDriverNameWow is empty), so x86 Direct3D 9/10/11 and DirectDraw get no hardware device. The 32-bit DXDiag (`C:\Windows\SysWOW64\dxdiag.exe /t`) reads "Not Available" for DirectDraw, Direct3D and AGP on "HyperWin GPU (Triton)" (`state-0926/dxdiag/now-32.txt`) | x86 hwtriton UMD not built (0.1.2 list) | open. Acceptance: the 32-bit DXDiag shows all three "Enabled" and "No problems found"; Borderlands: The Pre-Sequel (32-bit) starts and draws to its menu, frame rate reported |
| Borderlands: The Pre-Sequel on `hwtriton` (11-26, D3D9 build UMD 49749122): `BorderlandsPreSequel.exe` is 32-bit (PE machine 0x14C), x86 Direct3D 9 has no hardware device, and the game exits with "Your video card does not support alpha blending with floating point render targets (D3DFMT_A16B16G16R16F), which is required to run this game. Exiting..." (`state-0926/d9b/bl-060s.png`) | no x86 user-mode driver on `hwtriton` (the 32-bit row above), not the D3D9 path: x64 fullscreen D3D9 runs at 116-117 fps vsync on | blocked by the x86 UMD |
| Windows Setup on a new machine with the boot-logo GOP.EFI (11-26: GOP.EFI d0163080 paints the logo and installs BGRT; setup-esp.img grew to 512 KiB) is untested: seen only on a prepared machine | not exercised | open. Check the next time a machine is made from an ISO: the logo shows and Setup starts. Do not make a machine just for this |

There is no test that would have caught any of these before a person did. That, more than the design, is
why work does not add up. So the plan has two tracks that run in this order: a gate first, then the
rebuild, and the rebuild is only accepted through the gate.

## Stage 0: close what is open (now, already running)

1. Out-of-memory with a minimized D3D11 program: measure (heap and thread count over time), find where
   work piles up, fix so an unseen program is paced.
2. Black box after quit: confirm the order of events from the new log lines, then clear the hole when the
   window goes, not when the device goes.

Exit: both fixed and verified on the phone, Borderlands still reaches its menu and quits cleanly.

## Stage 1: the gate ("works for sure" becomes a script)

One command, `tools/gpu-gate.sh`, run from the Mac against the phone, that fails loudly. Nothing after
this stage is called done unless the gate passes. It replaces hand testing.

**Preconditions it checks itself:** HyperWin GPU error code 0, start-guard `Attempts` 0, renderer is not
Microsoft Basic Render Driver, guest driver hashes equal the packaged ones, host library hash equals the
built one, debug registry values off, battery above 30%. A failed precondition is a failed gate.

**Programs** (all already in the tree or on the guest), each as x86, x64 and ARM64 where it exists:
`d9probe`, `fp16`, `d3d9test`, `d3d9multi`, `d3d8test`, `dxtest` (D3D11), `d3dfeat`, the AIO cube
(dx9, dx11), Borderlands to its menu and back out.

**Checks per program:**

| Check | Pass means |
|---|---|
| Correctness | program's own PASS line, or the expected picture at a sampled pixel |
| Repeat | 12 runs in a row all pass |
| Open/close soak | 50 open/close cycles |
| Crash | no new `:gpu` / `:games` entry in dropbox, same renderer pids before and after |
| Host leak | after the soak and 30 s rest: native heap, graphics memory, thread count, open files of `:gpu` and `:games` within a small margin of the start values |
| Guest leak | all 20 channels free again, heap grants back to start, no leftover process |
| Unseen program | minimized for 3 min: host memory and threads flat, frame rate capped |
| Window life | move, resize, minimize, restore, close: a phone screenshot matches Windows' own picture of the desktop in the window's old area |
| Desktop | DWM alive, desktop draws, one D3D11 window still opens afterwards |

**Leak hunt that goes with it:** the first full run will fail. Each failing leak row becomes one small
fix: name the resource, find who owns it, free it in the owner's teardown, rerun. Host side is checked
per class (heap, Vulkan memory, hardware buffers, threads, files); guest side per class (channels,
grants, kernel allocations, user-mode handles).

Exit: the gate passes three times in a row on the current design, or each remaining failure is written
down with its cause and marked "needs the rebuild".

## Stage 2: the VirtualBox design study (D1, parked, resume here)

Already specified to the main thread: `gpu/work/vbox-study/DESIGN-GAP.md`, each of their design elements
with file and line, ours next to it, which of our recorded failures it would have prevented, and the cost.
Rules unchanged: their drivers are the playbook, no improvising, design only, no GPL code, deviations
listed with a reason.

The study must also answer the question this plan turns on: **which gate failures are caused by the
design, and which are plain bugs.** Only the first kind justifies a rebuild.

### A second reference: UTM's Triton (added 2026-11-26)

The user found <https://blog.getutm.app/2026/introducing-triton-directx-11-driver-for-qemu/> (July 2026).
Triton is a DirectX 11 driver for Windows 11 ARM64 guests under QEMU, and its shape is ours, not
VirtualBox's:

| | Triton | HyperWin today | VirtualBox |
|---|---|---|---|
| Guest driver | turns driver calls back into Direct3D 11 API calls and sends those | the same | sends its own command stream with shader bytecode |
| Transport | a ring in shared memory, **managed by the kernel driver** | a ring in shared memory, written by the program's driver part | a PCI card with trapped registers |
| Phone/host side | a DirectX library (DXMT, or DXVK on Linux) replays the calls | DXVK replays the calls | their own Direct3D 11 backend |
| Windows on screen | **DWM composes on shared textures; swap chains live in the guest** | host layers and holes for windowed games | DWM composes everything |
| Renderer process | one per guest context | `:gpu` and `:games` | inside the VM process |
| Scope | Direct3D 11 only | 9, 10, 11, 12 planned | 9, 10, 11 |

What this means for the plan:

- It is independent evidence that forwarding API calls (our design) is sound. UTM looked at VirtualBox's
  approach and turned it down, for the bytecode transport and the GPL license. So "abandon our setup for
  VirtualBox's command stream" (slice R4) loses most of its case.
- Their two lessons match the two slices I ranked first. They write: "host side swapchain handling was a
  mistake" and moved it into the guest (our R2). And their ring is managed by the kernel driver (our R1).
- Their post warns the drivers are "still very unstable", so it is a design reference, not proof of
  stability.
- Their sources are public (guest driver parts in forks of virtio-win-mesa and kvm-guest-drivers-windows,
  host side in virglrenderer). The post names no license for Triton itself. **Stage 2 must read the
  license files.** If they are MIT/BSD like their upstreams, code may be reused, which VirtualBox's GPL
  never allowed. Until that is read, design only.

**The driver sources (added the same day, from two more links the user sent):**

| Repository | What it is | License |
|---|---|---|
| <https://github.com/utmapp/viogpu-wddm> (branch `neptune`) | the Windows kernel drivers: `viogpu3d` (full WDDM, 3D) and `viogpudo` (display only), for the virtio GPU card `PCI\VEN_1AF4&DEV_1050`. Fork of Red Hat's virtio-win driver work. | **BSD-2-Clause** (read from the repo) |
| <https://github.com/utmapp/mesa> | the user-mode parts: `neptune_umd.dll` (Direct3D) and the Venus Vulkan driver; ARM64, ARM64X, x64 and a 32-bit build | Mesa is MIT; **not yet read for this fork** |
| <https://github.com/utmapp/build-viogpu3d> | build, test-sign, and Microsoft attestation-sign scripts | no license file |

Releases exist: `viogpu3d-arm64x-signed.zip` (v0.6, 2026-11-17).

Two consequences:

1. **Code reuse is allowed here.** BSD-2-Clause lets us fork the kernel driver into our tree with
   attribution. That is a mature WDDM kernel driver (display modes, allocations, command submission,
   about 500 KB of source) that already does slices R1 and R2 for a ring transport. Replacing its
   virtio queue with our ring is a far shorter road than growing `hwgpuw` into the same thing by
   trial. This is now the leading candidate for Stage 3, pending Stage 2's reading of the code.
2. **The signed driver, unchanged, is very unlikely on a stock phone.** It binds to the virtio GPU card.
   Even if stock AVF can show Windows that card, the Direct3D part needs the phone's virtual machine
   program to understand the "Neptune" command set, and stock crosvm does not. Stage 2 checks this
   properly instead of taking my word: can stock AVF present a virtio GPU to our guest at all, with
   which command sets, and could any of them carry our stream to our own renderer process.

Stage 2 therefore studies both: VirtualBox for lifetime, caps and teardown order; Triton for the kernel
-managed ring, guest-side swap chains and DWM on shared textures. Where they disagree, Triton wins on
transport and presentation, because its transport is the one we have.

## Stage 3: rebuild on their design, over our transport

Not a big-bang rewrite. Each slice ships alone, behind a setting, with the old path kept until the new
one passes the same gate. The old path is deleted slice by slice, not on day one. That way we are never
without a working GPU, and "abandon the current setup" happens as soon as it is safe, not before.

The slices, ordered by how many of the defect classes above each removes. These are my expectations from
what we have read so far. Stage 2 confirms or reorders them.

| Slice | What changes | Defect classes it removes | Main cost |
|---|---|---|---|
| R1. Windows owns submission | The program's driver part hands command buffers to Windows; our kernel driver puts them on the ring and reports completion. Today most commands go from the program straight to the ring. | Unpaced programs (the out-of-memory crash), leaks from killed programs (Windows always calls our kernel teardown), hangs without recovery | Largest change; one kernel hop per batch |
| R2. Windows composes every window | A windowed game is drawn into a surface DWM composes, as in VirtualBox. Host layers stay only for true fullscreen. | Black boxes, holes, the layering rule's special cases, stale phone picture | Windowed games are capped at the desktop refresh rate; our zero-copy windowed overlay goes away |
| R3. One caps table | The phone publishes one capability table; every D3D9/10/11 answer derives from it plus the driver-only bits. | Caps mismatches like the D3D9 rejection | Small |
| R4. Fixed, versioned commands and guest-owned object tables | Commands get fixed numbers and a version check at open; object tables live in shared memory so the phone side can restart and rebuild. | Silent guest/host version skew, renderer restart losing every program | Largest amount of code; touches every call |

D3D9 keeps its own path and D3D12 its own plan (user's rules), but both go through R1 and R2.

**Honest costs.** R2 gives up speed for windowed games on purpose: correctness first. R4 is weeks, and
after reading Triton I expect it to be dropped: a project with our exact transport chose to keep API
forwarding. Only its small parts survive on their own merit: a version check at open, and a way for
programs to survive a renderer restart.

## Order and rough size

Sizes are my guesses for agent-driven work with phone testing, not promises.

1. Stage 0: about a day.
2. Stage 1 gate and leak hunt: two to four days. This is where "leaks fixed" is proven.
3. Stage 2 study: about a day, can overlap the leak hunt.
4. R3: two days. R1: one to two weeks. R2: about a week. R4: two to three weeks, only if needed.

## What stays true throughout

- DirectX translation stays on the phone. Nothing of Mesa, DXVK or vkd3d inside Windows.
- No binary patching of Windows or of games.
- 3D stays in its window and never covers windows above it.
- Measure before patching. Every phase is reported and validated.
- A change is done when the gate passes, not when one program draws.
