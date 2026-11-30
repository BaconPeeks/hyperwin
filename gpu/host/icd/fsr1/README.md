# FidelityFX Super Resolution 1.0 Vulkan layer

This directory builds HyperWin's built-in `FSR 1.0` Vulkan layer. It is a normal layer in the games Vulkan stack: enable it in Graphics, and it runs above the selected Vulkan driver. It is kept in this subproject so the layer and its AMD shader inputs have a clear build and license boundary.

The layer exposes a lower swapchain extent and presents the frame through AMD EASU + RCAS to the surface's native extent. This is spatial FSR 1.0; it has no motion-vector or temporal inputs. Some renderers keep a separate full-size backbuffer and may therefore see no reduction in scene-render work. It only scales fixed-extent surfaces with formats supporting sampled input and transfer output, and a graphics+compute queue family that can present; other surfaces keep the driver's native swapchain path.

The shader implementation comes from AMD's [FidelityFX-FSR](https://github.com/GPUOpen-Effects/FidelityFX-FSR), pinned by `build.sh` and fetched under `gpu/work/fsr1/upstream` (ignored build output). AMD distributes it under the MIT license; see `../../../../app/src/main/assets/licenses/fsr1.txt`.

## Settings

`VkLayer_hyperwin_fsr1.json` is a standard Vulkan layer manifest describing them (`../../../LAYER-SETTINGS.md`). The layer reads them once from the environment.

| Variable | Range | Default |
|---|---|---|
| `VK_HYPERWIN_FSR1_QUALITY` | 1.3 to 2.0, output size over render size | 1.5 |
| `VK_HYPERWIN_FSR1_SHARPNESS` | 0.0 (sharpest) to 2.0 | 1.0 |

An unreadable or out-of-range value uses the default. The app does not set these or ship the manifest yet.

Build:

```sh
bash gpu/host/icd/fsr1/build.sh
```

The output is `gpu/work/android/arm64-v8a/libvulkan_fsr1.so`, which the app packages as a built-in layer. All shared objects are linked for 16 KB pages.
