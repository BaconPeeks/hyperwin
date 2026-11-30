# One graphics process per game

Status: idea, not started (discussed 2026-11-29). For a later release.

**Order:** [one shader cache per game](../shader-cache/README.md#plan-one-cache-per-game) is likely
done first. It needs no extra process, and it builds the game identity, icons and game list that this
plan reuses.

Related: [Vulkan layer settings](LAYER-SETTINGS.md).

## Goal

Each game gets its own layers, layer settings, DXVK version and so on, the way a program on Windows
or under Wine loads its own graphics libraries. The app lists games and edits each one's setup.

## Today

- One `:games` process (`GameGpuService`) serves every game, with one Vulkan stack, one DXVK and one
  environment (`env()` in `HwGpu.kt`). A change restarts all game graphics.
- For Direct3D, the phone already gets the program's path and `dxvk.conf` before anything is set up,
  and hands the channel over with both (`hwgpu_host_handoff` in `gpu/host/hwgpu_host.cpp`, `handoff()`
  in `HwGpu.kt`). That is where the process gets picked.

## Shape

- Today's settings are the default. A game saves only what it changes.
- At handoff, look up the path, then use or start a process with that setup.
- Android needs the services declared in the manifest, so there is a fixed pool. Start with four.
- Core count and memory stay shared: they belong to Windows.

## Work

| Part | What it needs |
|---|---|
| Processes | A pool of services; pick, start and stop them |
| Screen | One games layer is handled today. Each process needs its own, stacked correctly, with 3D staying in its window. Likely the hardest part |
| Shared memory | The heap is split in half between desktop and games (`hwgpu_host.cpp`). It must be split further |
| Shader cache | Per-game folders (the first plan) keep processes from writing the same files. Two processes for one game would still clash |
| Vulkan and OpenGL games | They need to report their name the way Direct3D does. Path not examined |
| App | Game list with icons, and per-game settings, stored in `filesDir`, not the cache |

## A game's settings screen

Besides its setup, it shows that game's shader cache size and a button to delete it. It deletes only
that game's cache folder, with the same code and the same rule as the
[cache list](../shader-cache/README.md#the-list): only while Windows is off. The game and its settings
stay.

## Open

- What happens when the pool is full. Suggested: use the default process and say so.
- Phone memory cost of each extra process. Not measured.
- When an idle process exits.

## First test

Two games side by side with different DXVK versions.
