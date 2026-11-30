# Per-game Vulkan pipeline cache

The bottom Vulkan wrapper saves pipeline data between renderer runs. Games with
a reported Windows executable path get separate caches; programs without an
identity use the legacy **Shared** cache. This reduces repeat compilation after
an app restart, renderer restart, or device swap. First-use compilation can
still stutter.

## What was missing

When a game needs a new shader combination, the phone's driver compiles a
Vulkan pipeline. That can take tens to hundreds of milliseconds on Mali, and
the frame waits. The initial implementation had no persistent pipeline cache:

- gfxstream passes `vkCreatePipelineCache` and `vkCreate*Pipelines` straight
  to the driver (`vk_decoder_global_state.cpp` ~5642) and saves nothing.
- DXVK 2.x has no state cache of its own anymore. It counts on the driver's
  cache, which on Android only exists if the app passes one and saves it.
- The renderer is a fresh process (`:gpu`) every boot and every driver swap. So
  whatever the driver kept in memory is gone.
- Vortek hides `VK_EXT_graphics_pipeline_library` on Mali
  (`gpu/host/icd/vortek.cpp`). So DXVK can't compile parts of a pipeline ahead
  of time, and everything happens at draw time.

## Scope: the wrapper only

The cache stays in `gpu/host/icd/wrap.cpp`, at the phone's Vulkan driver
boundary. That covers Vulkan clients such as DXVK, vkd3d-proton, and Zink
without adding caching to each renderer. Don't:

- add caching inside gfxstream's decoder,
- add a state cache or other tuning to DXVK or Sarek in Windows,
- change how DXVK in Windows builds its pipelines.

## Implementation: an implicit cache in the driver wrapper

Every Vulkan call passes through the wrapper in `gpu/host/icd/wrap.cpp` before
the real driver. That makes it the one place that covers DXVK, vkd3d-proton,
Zink and plain Vulkan alike.

### How it works

1. **At `vkCreateDevice`** (`wrap.cpp`): read
   `VkPhysicalDeviceProperties.pipelineCacheUUID` and `driverVersion`. Select
   `$HWGPU_VK_CACHE_DIR/games/<game-id>/<uuid>-<driverVersion>.bin` when the
   host reports a Windows executable path, or the root-level Shared cache
   otherwise. Create one `VkPipelineCache` for the device. If the driver
   refuses the file, delete it and start with an empty cache.
2. **At `vkCreateGraphicsPipelines` and `vkCreateComputePipelines`:** pass our
   cache to the driver in place of whatever the program gave. Pipeline caches
   only change compile speed, never results. They're thread-safe by default
   (unless created with `EXTERNALLY_SYNCHRONIZED`), so one cache per device
   serves every thread. Mark the cache as changed.
3. **Saving:** a background thread checks every 30 s. If the cache changed, it
   calls `vkGetPipelineCacheData`, writes a temp file, `fsync`s it, and renames
   it over the old one. It saves once more at `vkDestroyDevice`.
   The periodic save matters, because a driver swap kills the renderer without
   warning.
4. **Size cap:** cache files larger than 256 MiB are ignored on load. If a
   merged cache grows beyond the cap, the wrapper tries the current device's
   cache instead; this can discard entries from other devices using the same
   identity. If that cache is also over the cap, the save is skipped and the
   previous disk file is kept.
5. **Several devices, one game file.** A `VkPipelineCache` belongs to one
   device. Each device loads the same game-and-driver file, then merges its
   data with the file's current contents before saving. A process-wide lock
   serializes saves. Different executable identities never share that file.

### Where it runs

- Only in the **bottom** wrapper, the one that opens the real driver
  (`next.empty()`), so a stack of fixes doesn't cache twice.
  The driver's cache key includes the final SPIR-V, so Vortek's shader changes
  above it cache correctly.
- When the selected stack has no layers, `HwGpu.env()` loads
  `libvulkan_passthrough.so` above the phone's own driver so the cache remains
  active. In a wrapper stack, only the bottom wrapper opens the real driver and
  caches, so layers do not save the same pipeline data more than once.
- Each driver gets a separate file because `pipelineCacheUUID` and
  `driverVersion` are part of its name. Swapping between Mali and a custom
  driver keeps both caches.
- DXVK, vkd3d-proton, and Zink use this wrapper when their Vulkan driver chain
  includes it. Gladio uses GLES and does not use this Vulkan cache.

### The folder

The app passes `HWGPU_VK_CACHE_DIR` = `cacheDir/shaders` in the renderer's
environment, next to `HWGPU_VK_DRIVER`. `cacheDir` is right for this. Android
may clear it when storage runs low, and that's fine for a cache.

### Logs and settings

- Chain `VkPipelineCreationFeedbackCreateInfo` (Vulkan 1.3 core) onto each
  pipeline create, unless the program already did. Count
  `APPLICATION_PIPELINE_CACHE_HIT` against misses, and the time spent
  compiling.
- Log pipeline creations, cache hits, and compile time while pipelines are
  being created. The current app does not display these counters.
- Settings, Graphics has a **Shader cache** row with a **Manage** dialog. It
  lists per-game and Shared cache sizes, and lets the user delete one cache or
  all caches while Windows is off.

## First-run stutter

This cache helps on later runs; it does not remove first-use shader translation
or pipeline compilation. The wrapper is generic and can persist Vulkan pipeline
data created by DXVK, vkd3d-proton, Zink, and other clients. It does not add a
DXVK or Sarek cache in Windows, and it does not configure vkd3d-proton's
separate `VKD3D_SHADER_CACHE_PATH` cache.

## Earlier device measurement (2026-11-18)

- All in `gpu/host/icd/wrap.cpp`, in the bottom wrapper only (`g_bottom`). The
  pipeline hooks go in front of a fix module's own (Vortek's), and call it.
- `VK_EXT_pipeline_creation_feedback` is turned on at `vkCreateDevice` when the
  driver has it, to count hits.
- Saves merge into what the file holds now, under `g_save_lock`, which also
  keeps a device from being destroyed mid-save. The 256 MiB cap writes the
  device's own cache in place of the merged one.
- `stats.txt` in the cache directory records the wrapper's process-wide
  pipeline and hit counters at save time. Counters are not currently displayed
  in the app.
- The no-layer path uses `libvulkan_passthrough.so`; the wrapper stack keeps the
  cache at its bottom entry.
- Test tool: `guest/tools/pipetest.c` makes distinct compute pipelines
  (`pipetest.comp`, one specialisation value each) and times them.

Measured on the Pixel 6 Pro (Mali, phone driver, no fixes):

| Run | 300 pipelines |
|---|---|
| First, empty cache | 3327 ms, 11.1 ms each, worst 60 ms |
| Renderer restarted | 26 ms, 0.09 ms each |
| Windows restarted, app reinstalled | 211 ms, all 329 from the cache |

Mali returns real cache data, about 1.2 KiB a pipeline. gfxstream's own 28
pipelines also hit the cache. Not measured: a real game, and the cache under
Vortek.

## Per-game caches

Per-game storage and the manager dialog are implemented (2026-11-29) and checked
on the phone with test programs (2026-11-30, see below). This does not need one graphics process per program. The later
[per-game process plan](../gpu/PER-GAME-PROCESS.md) may reuse the identity and
settings, but the cache is independently useful.

### Storage

- `cacheDir/shaders/games/<SHA-256 of the ASCII-lower-cased full Windows path>/`, holding the usual
  `<uuid>-<driverVersion>.bin`.
- `filesDir/games/<same hash>/`, holding `name` (the executable file name) and `path` (the full
  Windows path). It is separate from cache data; Android may clear the cache without deleting this
  metadata. `icon.png` is a future addition.
- Identity is the full path, so two `game.exe` stay apart. The list shows only the file name. Never
  use the guest's path or name as a file name.
- The existing root-level files stay as **Shared**. Programs without a known Windows path use them.
  Zink reports its path; Gladio uses GLES and does not create Vulkan pipeline caches.
- A pipeline cache can't be split by game. A game already played gets an empty cache of its own, so it
  **stutters once more** as it recompiles. Don't copy Shared into every game: that duplicates it.

### Naming the game

- Direct3D: the phone has the program's path before it creates the device
  (`HWD3D_OP_PROGRAM`, `apply_program` in `gpu/host/hwd3d/hwd3d.cpp`).
- Zink sends its full path once with `SGPU_CMD_PROGRAM` before creating the gfxstream context. The
  host stores it by channel and by context (`hwgpu_host.cpp`).
- gfxstream runs a context's Vulkan calls on a thread of its own, so `gfxstream.patch` has that thread
  call `hwgpu_host_adopt_context` with its context number before it creates a device.
- HwD3D calls the same host setter from `apply_program` immediately before DXVK device creation.
- The bottom wrapper reads the current path in `open_cache` (`gpu/host/icd/wrap.cpp`). It is the
  last entry of `HWGPU_VK_CHAIN` and hashes the path before using it in a cache directory.
- HwD3D's path works on the phone (2026-11-30). It first failed: `wrap.cpp` looked the getter up with
  `RTLD_DEFAULT`, which does not see a library Java loaded, so every program used Shared. It now asks
  `libhwgpu.so` itself.
- OpenGL through Zink used the program's own folder on the phone (2026-11-30). It was not tried
  without the context hand-off, so it is not known that Zink needed it.
- `stats.txt` is saved in each Shared or per-game cache directory, but its current counters are
  process-wide and are not displayed by the app.

### The list

Settings, Graphics, on the Shader cache row: a dialog.

```
   +- Shader cache --------------------------+
   |                                         |
   |   [icon]  game.exe       312 MB   [bin] |
   |   [icon]  other.exe       48 MB   [bin] |
   |   [ -- ]  Shared          90 MB   [bin] |
   |                                         |
   |                  Delete all      Close  |
   +-----------------------------------------+
```

- Exe name, size and a delete button. Largest first. The app shows a generic game icon for now; guest
  executable icon extraction is not implemented.
- Delete only while Windows is off, like Clear today: a running renderer would write the file back.
- Per-game deletion is implemented with a hash-only identifier; the UI confirms before deleting.
- **Delete all** confirms before removing both Shared and per-game caches. The row summarizes the
  total cache size, game count, and whether Shared data exists.

### Icons (not part of this work)

- A new `icon <path>` command in HyperWin Manager (`guest/manager/hwmanager.c`, beside `files`) prints
  the exe's icon as base64 PNG. The app runs it through the guest agent when it first sees a game, and
  keeps the result, so the list works with Windows off.
- The command runs as SYSTEM and the path comes from the guest: pass it base64-encoded, never pasted
  into a command line as is. Treat the reply as untrusted: limit its length and the decoded size.
- No icon: show a plain one and try again at a later start.
- Untested: whether SYSTEM can read games on the phone drives.

### Verification

Done on the Pixel 6 Pro (2026-11-30), with a Direct3D 11 test program and a renamed copy of it:

- Each got its own folder, with `name` and `path` metadata.
- A second run of one loaded its 59 KiB cache and took all 10 of its pipelines from it.
- Deleting one entry in the app removed its cache folder and updated the summary. Its metadata folder
  under `files/games` stays.
- **Delete all** removed every pipeline cache and its stats, left DXVK's caches and logs, and the list
  said there were none. A later run built a new cache. The old caches were then put back from a
  backup, byte for byte.

- A Direct3D 9 run of the same test program used its own folder too.

A real game, Stick It To The Stickman (2026-11-30): it got its own folder under its full path. On a later run it
took 22 of its first 22 pipelines from the cache (3 ms compiling), and the file grew to 283 KiB as it reached its
main menu.

### Decisions

- Total size limit: none, decided. Each file keeps the 256 MiB cap. The app shows the sizes, and Android or the
  user can clear them.
- DXVK sets `XDG_CACHE_HOME` to `HWGPU_VK_CACHE_DIR` when no value is already set. The manager counts
  only pipeline-cache files (`<32 hex>-<8 hex>.bin`) and deletes those files plus their stats/temp
  files. **Delete all** preserves unrelated files such as DXVK caches and logs in that directory.
