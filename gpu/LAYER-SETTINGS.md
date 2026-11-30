# Vulkan layer settings

Status: done (2026-11-30). FSR now runs where the phone shows a full-screen game, with a sharpness setting.
Standard desktop layers can be added. FSR was checked with test programs and with a real game full screen
(Stick It To The Stickman, 1280x720 to 1920x1080).

The app's own FSR changes while games run: the app writes `files/fsr.live` ("off" or the sharpness) and the screen
step reads it. Other layers are fixed when a game starts, so changing them restarts the games service.

## Goal

A layer ships a settings file. The app draws the controls from it and passes the chosen values to the
layer as environment variables.

## Decision: use the desktop layer manifest as is

The file is the standard Vulkan layer manifest, with settings under `layer.features`. People and
coding agents already know it, and there is a public schema to check against. Add no fields of our own
(the schema rejects extra fields on settings).

- Schema: <https://raw.githubusercontent.com/LunarG/VulkanTools/main/vkconfig_core/layers/layers_schema.json>
- Real example: <https://raw.githubusercontent.com/KhronosGroup/Vulkan-ValidationLayers/main/layers/VkLayer_khronos_validation.json.in>
- Loader rules: <https://raw.githubusercontent.com/KhronosGroup/Vulkan-Loader/main/docs/LoaderLayerInterface.md>

## What the app supports

- Types: `BOOL`, `INT`, `FLOAT`, `ENUM`, plus `presets`.
- Other types and unknown fields: ignore them. Never reject a manifest for them.
- Variable name: the setting's `env`. Without it, `VK_<VENDOR>_<LAYER>_<KEY>`
  ([naming](https://github.com/KhronosGroup/Vulkan-Utility-Libraries/blob/main/docs/layer_configuration.md)).
- Our own rule: only set names that start with `VK_`, so a manifest cannot override `HWGPU_*`,
  `LD_*` and the like.

The current schema uses optional `min` and `max` values in `range`; FLOAT may also provide `precision`.
The app accepts partial bounds for numeric fields. It uses a slider only when both bounds convert to a
finite float range and the computed step divides that range exactly; otherwise it uses a number field.

## Example: FSR 1.0

The app's file is `app/src/main/assets/vulkan-layers/fsr1.json`. A shortened form:

```json
{
  "file_format_version": "1.2.0",
  "layer": {
    "name": "VK_LAYER_HYPERWIN_fsr1",
    "type": "GLOBAL",
    "library_path": "./libvulkan_fsr1.so",
    "api_version": "1.3.0",
    "implementation_version": "1",
    "description": "FSR 1.0 upscaling",
    "features": {
      "settings": [
        {
          "key": "sharpness",
          "env": "VK_HYPERWIN_FSR1_SHARPNESS",
          "label": "Sharpness",
          "description": "How crisp the picture looks",
          "type": "ENUM",
          "default": "1.0",
          "flags": [
            { "key": "0.2", "label": "Sharp", "description": "Crisper edges" },
            { "key": "1.0", "label": "Normal", "description": "Today's look" },
            { "key": "2.0", "label": "Soft", "description": "Smoother edges" }
          ]
        }
      ]
    }
  }
}
```

## UI

Implemented in `LayerSettingsDialog.kt` and the Graphics rows. Checked on the phone (2026-11-30).

- A layer or driver row shows its drag handle, name, description, a 48 dp action slot, and an on/off
  switch at the far right. A layer with settings uses the build icon to open Configure. A removable
  layer without settings uses that slot for Remove; built-in entries without settings leave it empty.
- When a configurable imported layer is open, Remove layer is inside its settings dialog. Drivers
  do not currently have manifest-based settings.
- Configure opens a Material dialog. It edits a draft; Cancel discards it, while Apply saves it.
- The Graphics section also contains the OpenGL renderer selector, the Vulkan driver/layer list,
  Direct3D renderer controls, and shader-cache management.

The dialog pads its content horizontally by 24 dp. Settings after the first have 16 dp of top spacing;
setting descriptions sit 2 dp above and 6 dp below their text. Each control adds a small gap as needed.

### Controls

| Manifest type | Control |
|---|---|
| `BOOL` | a switch |
| `ENUM`, 2 or 3 choices | `Ui.segmented` |
| `ENUM`, more choices | list of radio buttons |
| `INT`, `FLOAT` with a safe, complete range | `Ui.slider`, with the value shown |
| `INT`, `FLOAT` without a safe, complete range | `Ui.field`, number keyboard |
| `presets` | a row of buttons at the top that fill in the controls |

`label` is the setting title and `description` appears below it. `view: HIDDEN` is omitted. `ADVANCED`
and `DEBUG` are inside a collapsed "Show more settings" group.

### Behaviour

- Nothing changes until Apply, so a slider drag does not restart games over and over.
- Apply saves, then calls `restartGames()` once, only if something changed and the layer is on.
  Toggling `apply()` will not do it: it only compares which layers are on.
- While Windows runs, the dialog says that applying interrupts running games' graphics.
- Reset puts the controls back to the manifest defaults. It still needs Apply.
- Save in the `hyperwin` preferences, one key per layer and setting. Drop saved values the manifest no
  longer allows.

### Safety

The manifest can come from a file someone downloaded. Check it before building controls: `Ui.slider`
requires a finite range and an exactly divisible step. Cap settings at 64, options at 32, nested group
depth at 16, and text length. Deeper groups and bad settings are skipped; unsafe slider ranges fall
back to a number field, and the rest of the dialog still works.

### Code

- `LayerSettings.kt` parses and validates manifests, stores per-layer values, prunes stale values, and
  produces environment variables.
- `LayerSettingsDialog.kt` builds the controls. `HomeScreen.kt` adds the Configure action and applies
  changed values to enabled layers.

### Check

FSR first: button shows, choices survive an app restart, Cancel changes nothing, Apply changes the
picture. Then a hand-made manifest with each control type, a group deeper than 16 levels, and some
broken entries. Look at it on the phone in landscape, with large font size too.

## Step 1: FSR settings

1. Done: `VK_HYPERWIN_FSR1_SHARPNESS` is read where the frame is scaled (`gpu/host/fsr_show`). The quality
   setting was removed: the program picks its own picture size in Windows.
2. Done: the manifest is packaged at `app/src/main/assets/vulkan-layers/fsr1.json`.
3. Done: `LayerSettings.kt` parses supported setting types, stores values by layer and setting,
   prunes stale values, and adds only validated `VK_` variables to the games Bundle.
4. Done: the Graphics row has a Configure action and a dialog for enum, boolean, numeric, reset, and preset
   controls. Imported wrapper ZIPs preserve one standard layer manifest for the same UI.
5. Done: Apply restarts the games renderer once when a changed setting belongs to an enabled layer;
   the dialog explains that this interrupts games while Windows is running.

Checked on the Pixel 6 Pro (2026-11-30): Cancel saved nothing, Apply saved the choice, it was still selected
after an app restart, and Reset then Apply removed it.

### Where FSR runs

Checked on the phone: choosing Sharp and Apply reached the scaler (`sharpness 0.20` in the log) and changed
the picture of a test pattern against Normal.

The FSR Vulkan layer never ran: Windows' programs are drawn into buffers HyperWin shows itself, so no phone
code makes a swapchain. FSR (AMD's EASU, then RCAS) now runs on those buffers, in
`hwgpu_host_show_game_buffer`, with OpenGL ES 3.1 (`gpu/host/fsr_show`). It is on when the FSR layer is on.

- Only frames on the games layer: a full-screen game smaller than the screen, by no more than twice each way.
  Windows drawn by the desktop get plain stretching.
- Direct3D 11 test: yes. Direct3D 9 test: yes, but only with the
  [direct flip switch](DIRECT-FLIP.md#the-switch) on.
- Cost on the Pixel 6 Pro, 1280x720 to 1920x1080: about 7 ms of graphics chip time a frame (the scaler alone,
  240 frames). At 120 Hz a frame has 8.3 ms, so a game can get slower.
- The game's own thread does not wait for it: the picture goes to the compositor with a sync fence, one frame
  in flight. A full-screen test program held 120 FPS with FSR on.
- A lower resolution in the game is what makes it faster.
- Mali refuses implicit int to uint conversions. `make_shaders.py` patches three lines of AMD's headers.

### Hand-made manifest check (2026-11-30)

A test layer with one setting of each kind was imported on the Pixel. Switch, whole number slider, decimal
slider, number box, two choices, five choices, a setting in a group, a preset and Remove layer all showed. A
hidden setting, one 18 groups deep and every broken entry were left out. Landscape with the system font at 1.24
looked right.

It found a bug, now fixed: a whole number slider had only its two ends, because the range was used as the step.

## Step 2: add standard desktop layers

Done (2026-11-30).

- The zip holds the layer's `.so` and its manifest. It need not be one of HyperWin's wrappers.
- `.so` files must export the manifest's `vkGetInstanceProcAddr` and `vkGetDeviceProcAddr` names.
  `vkNegotiateLoaderLayerInterfaceVersion` alone is not supported.
- The app passes the stored manifests in `HWGPU_VK_APP_LAYERS`. Only the bottom wrapper loads them, below
  every wrapper, next to the driver. Their order among themselves follows the list.
- Checked on the Pixel with a pass-through test layer: it loaded, received its settings as variables, and
  saw `vkCreateInstance` and `vkCreateDevice` for a Direct3D 9 test.
- The next call for `vkCreateDevice` needs the real instance. A layer that asks with a null instance gets
  nothing back and crashes the games process.
- A matching manifest does not make a desktop build run. The layer must be built for the phone.

**Layers only see Direct3D.** Windows' own Vulkan and OpenGL programs are served by the desktop's graphics
process, which loads no added layers. A Vulkan test program ran without touching the test layer.

## Not part of this work

- Settings for Vortek and BC textures, once there is something worth changing. Each needs code.
- Per-game settings. Variables are per process, so one choice applies to every game until there is
  [one graphics process per game](PER-GAME-PROCESS.md). The
  [per-game shader cache](../shader-cache/README.md#per-game-caches) is already implemented
  independently of that plan.
