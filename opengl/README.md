# OpenGL drivers

Windows applications use Windows' system `opengl32.dll`. The HyperWin WDDM
package registers one ICD dispatcher for 64-bit and 32-bit applications; the
dispatcher selects either Zink or Gladio. There are no app-local OpenGL DLLs.
Both renderers are installed as drivers and send GPU work through HyperWin to
the Android host:

| Driver | Windows path | Android renderer |
|---|---|---|
| **Zink** | system `opengl32.dll` → HyperWin ICD dispatcher → Mesa `libgallium_wgl.dll` → HyperWin Vulkan ICD | Vulkan driver selected in HyperWin |
| **Gladio** | system `opengl32.dll` → HyperWin ICD dispatcher → `hwgladio.dll` → Triton channel | Gladio server on the phone's GLES driver |

The installed WDDM package contains both 64-bit and x86 ICD files. HyperWin
Manager writes `HKLM\SOFTWARE\HyperWin\Gpu\OpenGLBackend` to select the
renderer for newly started OpenGL applications. The `zink` Send To action is
only a compatibility no-op; it no longer copies DLLs.

## Current implementations

Both backends use the Windows system OpenGL loader and the HyperWin ICD dispatcher. Their transport,
presentation paths, and validation status are described below. Full application and frame-pacing checks
remain pending on the rebuilt APK.

## Zink

Zink is Mesa's Windows OpenGL ICD. Windows applications keep using the system
`opengl32.dll`; the ICD dispatcher selects Zink, which translates OpenGL calls
to Vulkan and reaches the phone through HyperWin's GPU channel.

The guest transport batches the encoded Vulkan command stream at queue submit.
It posts dirty shared-memory ranges immediately before the submit, then sends
the submit without waiting for a reply. Explicit synchronization and readbacks
still wait when their result is needed. For scanout, the first present checks
that the host accepts the path; later presents are one-way even in FIFO mode.
The host retains the requested VSync pacing, while the scanout ring controls
when the guest may reuse each image. The Vulkan pipeline cache is documented
in [shader-cache/README.md](../shader-cache/README.md).

## Gladio

Gladio translates its supported OpenGL compatibility calls to the phone's GLES
driver. HyperWin replaces its upstream GLX/socket transport with a WGL ICD and
a Triton channel. It is selected through the same Windows system OpenGL
loader; the app does not place a private `opengl32.dll` beside games.

The guest batches request packets per context (64 KiB capacity, 32 KiB flush
threshold). Ordinary state and draw requests do not wait for replies; calls
that need a result, such as queries and readbacks, remain synchronous. The
server accumulates immediate-mode work until a draw boundary or present.

For a visible window, Gladio can render into a three-buffer phone-side
`AHardwareBuffer` ring and submit buffers to SurfaceControl with GPU acquire
fences. Buffer release callbacks control reuse. When direct output is not
available, it uses the compatibility readback path. The direct SurfaceControl
path is built but has not yet been exercised by AIO on the Pixel. The WGL
fallback still performs a synchronous `glReadPixels` at each swap; only the
direct output path is one-way at the frame boundary.

The phone-side triangle test passed on Mali. ARM64 and x86 Windows test clients
also passed over a real Triton channel, but those test clients bypass the
registered WGL ICD dispatcher. AIO has now rendered a cube through the system
OpenGL ICD with `hwgladio.dll` loaded in the guest. That run used the older
installed app; the rebuilt package still needs an end-to-end run. Before Gladio
ships, the server's request parsing and lifetime handling need a bounds-checking
audit for untrusted guest programs. The upstream server is LGPL-2.1; its
license is included with the app.

## Selecting and installing a backend

HyperWin Manager stores the backend for newly started OpenGL programs in
`HKLM\SOFTWARE\HyperWin\Gpu\OpenGLBackend` (`zink` or `gladio`). The
Triton INF registers the dispatcher as `OpenGLDriverName` and
`OpenGLDriverNameWow` for the HyperWin adapter. Windows' standard loader
continues to provide `opengl32.dll` to applications. Changing the selection
affects new contexts; restart running OpenGL applications after a change.

DWM uses its separate renderer. Restarting the GPU renderer destroys current
OpenGL contexts, and most applications will exit unless they handle a graphics
reset through `GL_ARB_robustness`.

## Verification still needed

- Live AIO captures at 19:18 and 19:31 EST showed 70–76 FPS (the later capture
  read 70 in the panel and 72 in the title); guest `tasklist /m hwgladio.dll`
  confirmed Gladio loaded in the AIO processes. Android's active physical mode
  was 120 Hz. The installed app's `lastUpdateTime` was 13:51 EST, while the
  rebuilt APK was produced at 18:49 EST. These are baseline samples from the
  older installed package, not validation of the rebuild. The installed
  `libgladio.so` hash is
  `fa87486c…337de25`; it lacks the current direct-output log string. The
  rebuilt library is `0eee90f8…3c1d25d5` and contains that string. These samples
  used the older library and do not test the new output ring.
  The rebuilt APK also passes `zipalign -c -P 16 4`; all 21 Android shared
  objects have PT_LOAD alignment of at least 16 KiB. After the current Windows
  session ends, install the rebuilt package and confirm direct output activates
  before comparing frame rate. An earlier Zink run showed 60 FPS in the panel
  (66 in the window title) with Android at 120 Hz; these runs are not yet a
  controlled comparison.
- The Zink WSI change that makes FIFO presents one-way compiled for ARM64X and
  x86, but still needs an on-device AIO run. Retest both backends at the same
  window size and refresh mode, and check responsiveness while moving and
  resizing windows.
- Check the cube's face/culling output and frame pacing against the Direct3D
  result. The earlier screen captures do not identify the backend and predate
  the current direct-present APK, so they do not establish a performance result.
- Run the WGL dispatcher smoke path with Zink and Gladio on x86, then repeat
  Gladio on the rebuilt package. The 64-bit AIO run confirms the system ICD
  route on the older installed package; phone renderer and direct channel tests
  alone do not establish that route.
- Keep query, readback, explicit wait, and mapped-transfer paths correct while
  batching draw/state work one-way.

## Historical note

The earlier `hwpipe` proposal moved Mesa's Gallium boundary to the phone and
ran Zink there. The current design keeps the WGL ICD in Windows: Zink sends
Vulkan work through HyperWin, and Gladio translates OpenGL to GLES on the
phone. VirGL and the software-renderer picker are not part of the current
backend dispatcher.
