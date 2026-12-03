# Checkpoint 1: stopped on the 768 rule

2026-11-27. Marks: **[M]** measured, **[R]** read in code, files or docs, **[G]** guessed. No porting done.

Phone runs: one, `adb shell cmd gpu vkjson`, 02:23:58 to 02:24:03 EST (`results/phone-runs.log`).
NVIDIA PhysX System Software 9.23.1019 came from us.download.nvidia.com, with no account or form. The
confirmation page on www.nvidia.com refused my page fetcher (403); the file address printed on the
download page worked directly. SHA-256 `9b42b84e881769d681e09f62a1b51532616b2e6a2d5d99d0ccae6eb5fbbc208c`.
Installer, files and PTX are in `physx/local/`, which git ignores.

## 1. Phone limits [M] (`results/vkjson-pixel6pro.json`, Mali-G78, driver r54p3, Vulkan 1.4)

| Limit | Value | Meaning |
|---|---|---|
| maxComputeWorkGroupInvocations | **512** | **below pxvk's stated 768** |
| maxComputeWorkGroupSize | 512, 512, 512 | |
| maxComputeSharedMemorySize | 32768 | cloth 42 KiB, self-collision 48 KiB go storage-backed |
| subgroupSize, min, max | 16, 16, 16 | warp emulation confirmed |
| requiredSubgroupSizeStages, supportedStages | 48, 48 | compute included, but 32 cannot be asked for |
| supportedOperations | 1791 | basic, vote, arithmetic, ballot, shuffle all present |
| maxComputeWorkgroupSubgroups | 32 | |
| maxStorageBufferRange | 2 GiB | **my guess was wrong: no split heap needed** |
| maxMemoryAllocationSize | 8 GiB | |
| maxPerStageDescriptorStorageBuffers | 8388608 | |
| robustBufferAccess, shaderInt64, non-uniform storage indexing | yes | |
| fp32 flush, preserve, NaN preserve | yes, yes, yes | **my guess was wrong: no `.ftz` emulation** |
| maximal reconvergence | yes | |
| `VK_EXT_shader_atomic_float` | absent | compare-and-swap loop |
| `VK_KHR_shader_clock` | absent | only 2.7.5 random seeds |
| `VK_EXT_external_memory_host` | yes, align 4096 | |
| memory | heap 11.3 GiB; types: local+visible+coherent, local+visible+cached, lazy | no cached+coherent type; pxvk handles it |

## 2. What really needs more than 512 [M, text scan of the extracted PTX]

- Every 2.x runtime has kernels declaring `.maxntid` 768 or 1024. They are caps, not launch sizes.
- v2.7.1 to 2.7.6 and 2.8.0: 2 such kernels. 2.8.1 to 2.8.4: 3 to 37.
- All but one are cloth solver templates that also exist in a 512 (or smaller) version.
- The one exception: `PxgCudaDeformableSelfCollisionBruteBatched` (2.8.1 and later). Cap 1024, 48 KiB
  shared arrays, one `bar.sync`.
- None of them uses warp-style shared memory or `shfl`.
- Kernels with no cap are not covered by this scan: their launch size is chosen at run time.

## 3. Fallback design, plain Vulkan only

**F0, no new code.** Report 512 as the most threads per block. pxvk already does (`min(1024, device)`)
[R]. PhysX reads it through `cuDeviceGetAttribute` / `cudaGetDeviceProperties` [R, names present], and
should then pick the 512 solvers [G]. NVIDIA's first CUDA cards stopped at 512, so PhysX 2.x likely
handles it [G].

**F1, only if a launch over 512 shows up.** A compiler pass: one invocation runs two CUDA threads.
- Registers and local memory doubled; `%tid`, `%ntid` keep CUDA's values.
- Code between barriers is emitted twice, one thread after the other.
- A branch or loop holding `bar.sync` is emitted once, steered by the first thread. CUDA already
  requires such branches to be uniform.
- Shared memory stays one array; over 32 KiB it uses pxvk's storage-backed path.
- Legal because these kernels use no warp-synchronous code. A kernel that does is refused.
- Covers up to 1024. Size 300 to 600 lines [G].

Rejected: spreading one block over two workgroups. Vulkan has no barrier across workgroups.

Until F1 exists, an oversize launch fails with pxvk's logged error, so it cannot pass silently [R].
Whether F0 is enough cannot be known without PhysX running: checkpoint 2, or pxvk on an x86 PC with the
limit forced to 512.

## 4. Does a copy beside the game win? Not for nvcuda.dll as pxvk shapes it

[R, disassembly of the installed files, nothing run]

| Who loads | What | How | Beside the game found? |
|---|---|---|---|
| `cudart32_65.dll` | nvcuda | `GetSystemDirectoryW` + full path, `LoadLibraryExW` | **No** |
| `PhysXCore.dll` | nvcuda, nvapi | `LoadLibraryA`, bare name | Yes |
| `PhysXUpdateLoader.dll` | nvapi | `LoadLibraryA`, bare name | Yes |
| `PhysXDevice.dll` | nvapi | already-loaded check, else System32 search only | Only if already loaded |
| `PhysXDevice.dll` | nvcuda | System32 search only | Only if already loaded [G] |

Every System Software `PhysXCore` (2.7.1 to 2.8.4) imports `cudart32_65.dll`, 27 to 31 functions [R].
So all of them reach nvcuda by the full System32 path. No registry value or search setting changes it.

`cudart32_65.dll` itself is found by normal search: it sits in `PhysX\Common`, which the installer only
adds to PATH [R]. The game's folder is searched before PATH.

Correction to the shared picture: pxvk does leave `PhysXCore`, `PhysXDevice` and cudart as NVIDIA's.
It only works because it redirects. Without redirecting, that picture does not survive.

### Options

1. **Recommended: our own `cudart32_65.dll`, `nvcuda.dll`, `nvapi.dll` beside the game.** Normal search
   order only. Our cudart imports the other two, so they are loaded before `PhysXDevice` asks.
   - Costs about 600 more lines [G] for up to 31 cudart functions. pxvk's phone side stays.
   - It stands in for an NVIDIA DLL for that game. The user should know that.
   - Unproven: that `PhysXDevice`'s System32-only load returns an already loaded module. Microsoft's
     search-order page lists the loaded-module step but not how that flag treats it. Test first.
   - A game that ships its own `cudart32_65.dll` must be refused (never overwrite).
2. **`Game.exe.local` file plus our `nvcuda.dll` and `nvapi.dll`.** Microsoft documents that it makes the
   loader check the exe's folder first, even for full paths. No cudart rewrite. But it is ignored for exes
   with a manifest (implied by the page; the override is a registry switch, which we forbid), and I expect
   most games have one [G]. It is also a redirection, if a Windows-provided one.
3. Stop here.

`nvcuda.dll` alone beside the game does not work. Nothing falls back to the system folder.

Side effect of any beside-game choice: the signature-check risk for other, newer games goes away.
