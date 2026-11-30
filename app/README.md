# Debug app ADB controls

The debug APK has an exported broadcast receiver for changing game graphics settings without
navigating the settings UI. It is compiled only from `src/debug`; the release APK does not include
the receiver. These controls change the saved game selection and restart the `:games` renderer when
it is running. They do not change the desktop renderer, which stays on the phone's stock Vulkan
driver.

Use the device serial with every command when more than one Android device is connected:

```sh
DEVICE=1C231FDEE004NA
```

## Commands

Read the current selection and available DXVK id:

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS --es command status
adb -s "$DEVICE" logcat -d -s HyperWinDebugControl
```

The reported `gamesStack` contains only fixes actually bundled in this APK. A missing optional
library such as `libvulkan_malivk.so` is omitted, and a request to enable it reports an error instead
of silently running on the stock driver. See [the GPU build notes](../gpu/README.md#phone-side-vulkan-drivers-mali-fixes)
for how to bundle MaliVK.

Enable or disable one built-in game fix (`vortek`, `bcn`, or `malivk`):

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS \
  --es command set-fix --es id malivk --ez enabled true
```

Select the phone's stock driver or an installed driver `.so` by its exact file name:

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS \
  --es command set-driver --es id phone
```

Select a DXVK id shown by `status`:

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS \
  --es command set-dxvk --es id shipped
```

Ask each running renderer to print its current Vulkan library mappings. Run this after a game has
made its first DirectX device so it includes DXVK's lazily loaded Vulkan wrapper:

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS --es command dump-maps
adb -s "$DEVICE" logcat -d -s HwGpu
```

Show or clear a translucent red marker on the host game's windowed underlay (default) or fullscreen layer:

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS \
  --es command game-tint --ez enabled true --es target under
# For a fullscreen game use --es target over; --es target both marks both branches.
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS \
  --es command game-tint --ez enabled false
```

This is a routing marker for the `:games` SurfaceControl layers. `under` limits the marker to the
windowed-game branch beneath the desktop, so it should appear only through the active game hole.
`over` marks the fullscreen branch and can tint the whole display. A visible tint shows the host
game layer was composited; pair it with Vulkan mappings or GPU work counters to establish that the
renderer used the hardware GPU.

Restart only the game renderer after a test process has been closed:

```sh
adb -s "$DEVICE" shell am broadcast \
  -n dev.hyperwin.app/.DebugSettingsReceiver \
  -a dev.hyperwin.app.DEBUG_SETTINGS --es command restart-games
```

Each broadcast logs an `OK` or `ERROR` result under `HyperWinDebugControl`; read it with
`adb logcat -d -s HyperWinDebugControl`. Changing a driver, fix, or DXVK while a game is active can make that game
lose its graphics device. Close the game first when possible. The new selection applies to games
started after the renderer restart.
