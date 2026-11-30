# Plan: install GPU PhysX with the graphics driver

Written 2026-11-30. A plan only: nothing here is built or tried.

Goal: GPU PhysX effects without putting any file in a game's folder.

## 32-bit and 64-bit

**32-bit only.**

- pxvk covers 32-bit PhysX 2.x games. Its compiler refuses anything else (`only .address_size 32 is
  supported`, `src/ptx/compiler.cpp`).
- Most 64-bit GPU PhysX games use PhysX 3.x, whose GPU code uses 64-bit pointers. pxvk lists them as a later
  stage (`docs/compatibility.md`, `docs/charter.md` stage 4).
- A later 64-bit stage needs that compiler work first, then a 64-bit `nvcuda.dll` (ARM64X, so both x64 and
  ARM64 programs load it) and `nvapi64.dll`.

A 64-bit Windows runs this fine: the 32-bit files serve the 32-bit game.

## What changes from today

| | Today (`physx/`) | Plan |
| --- | --- | --- |
| Where | beside each game (`use.cmd`) | `C:\Windows\SysWOW64` |
| `nvcuda.dll`, `nvapi.dll` | ours | ours |
| `cudart32_65.dll` | our stand-in | NVIDIA's, from the user's PhysX System Software |
| On or off | copy or delete files | a list of programs |

`SysWOW64` works because every loader looks there: NVIDIA's `cudart32_65.dll` asks for `nvcuda.dll` by full
system path, and `PhysXDevice.dll` searches only the system folder (`physx/CHECKPOINT1-STOP.md`, section 4,
read from disassembly).

This lifts the earlier rule that these files never go into `System32` or `SysWOW64`.

NVIDIA's PhysX System Software stays the user's own install. HyperWin does not ship or download it.

## Steps

1. **Make `nvcuda.dll` enough for NVIDIA's runtime.** This is the main work.
   - Today `physx/guest/nvcuda.cpp` was written for our own `cudart32_65.dll` and serves one private table.
   - NVIDIA's runtime asks for five more. pxvk has them (`src/runtime/runtime.cpp`).
   - Export the full set of names it looks up (see pxvk's `stubs.cpp` and `unsupported-exports.txt`).
   - Report device properties the way pxvk does; NVIDIA's runtime checks them.
   - Ship pxvk's licence files (MIT or Apache-2.0).
2. **Off unless chosen.** A list of program paths under `HKLM\SOFTWARE\HyperWin\Gpu\PhysX`. For any other
   program `cuInit` and `NvAPI_Initialize` fail, as on a PC with no NVIDIA card. Fail from those calls, not
   from `DllMain`.
3. **Install with the driver.** `gpu-install.cmd` copies the two files to `%SystemRoot%\SysWOW64`.
   - Never overwrite a file that is not ours (our version block says HyperWin).
   - A file in use is replaced at the next restart.
   - Add both to `hwmanager.exe files`, so the start-up check keeps them current.
   - Turning the feature off or removing the driver deletes only our files.
4. **Switch.** The two "GPU - PhysX effects" Send To entries add or remove the program from the list. They
   also remove files the old way left beside that game. An app screen can come later, with the
   [per-program settings](../gpu/PER-GAME-PROCESS.md).

The phone side (`libhwphysx.so`) should not need to change. Not checked against NVIDIA's runtime, which may
make calls our own runtime never made.

## Test, in order

1. Fresh, clean Windows. The user installs NVIDIA's PhysX System Software.
2. `ringtest.exe` still passes.
3. A PhysX test program, not on the list: no GPU PhysX, nothing breaks.
4. The same program on the list: the log shows modules loading and launches without errors, effects look right.
5. A real game (Borderlands 2 or similar).
6. With the files installed but off: a normal game, a launcher and a browser behave as before. Watch for
   Defender warnings.

## Risks

- No real PhysX program has run on this path yet, even beside the game. Doing that first, with today's files,
  separates "GPU PhysX works" from "the system folder works".
- Files with NVIDIA's names in a system folder can mislead other programs or anti-cheat. Not tested.
- Games that load their own bundled PhysX files may still need changes in their folder.
- Kernels over 512 threads are refused on the Pixel (`physx/README.md`, "What a GPU must offer").
