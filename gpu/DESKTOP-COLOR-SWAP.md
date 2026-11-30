# Desktop sometimes shows red and blue swapped

Status: done (2026-11-30). The user dragged selection boxes with the fix installed and confirmed the swap is gone.
Nothing is left to do unless a swap shows up again. See [Review](#review).

## What was seen

- Dragging a selection box on the desktop quickly showed orange/red blocks inside the blue box.
- Games never did this.

## Cause

Windows makes shared desktop surfaces as BGRA. The phone keeps them as RGBA, because Mali only draws an
Android buffer in RGBA order (`rgba_of`, `swap_rb` in `guest/hwd3d/umd.cpp`). Windows still believes they are
BGRA.

DWM copies its 1280×720 back buffer (RGBA on the phone) into a BGRA texture. DXVK copies the bytes as they
are, so red and blue traded places. The phone only converted this copy when the target was a staging texture.

Direct3D itself refuses a copy between RGBA and BGRA textures, so such a copy on the phone can only come from
this substitution.

## Fix

`copy_swapped` in `host/hwd3d/hwd3d.cpp` now converts every copy whose source can be sampled, not only copies
into staging textures. It goes through a scratch texture of the target's format, so offsets work. The log says
`copy WxH format A to format B: red and blue converted`, or `could not convert, plain copy`.

After the fix the desktop process logged `copy 1280x720 format 28 to format 87: red and blue converted`, with
no failed conversions.

The swap shows most when dragging a selection box with the app in touch mode. After the fix, a few
screenshots taken mid-drag in touch mode showed a clean blue box. A few frames cannot rule out a flicker.

The extra cost of the conversion (one blit before the copy) has not been measured.

## Paths still not converted

None of these showed up as the cause here, so they are left as they are on purpose.

| Path | Note |
| --- | --- |
| `UpdateSubresource` into a shared BGRA surface | The drag log showed uploads only into ordinary textures. |
| Copy from a BGRA staging texture into a shared surface | A staging texture cannot be sampled. Needs a scratch copy first. |
| Copies on a deferred context, from a multisampled source, or with a subresource other than 0 | Left as plain copies. |
| `ResolveSubresource` from a multisampled BGRA texture into a shared surface | Passed on as is. |

## Checks

- The user confirmed by eye that the swap is gone.
- A screenshot taken inside Windows matched the phone's colours at three wallpaper points (within 5 of 255),
  so the read-back path is still right.
- The desktop always uses the built-in DXVK, so added versions do not reach this path.

## Review

Checked against `host/hwd3d/hwd3d.cpp` on 2026-11-30, after the later changes of that day:

| Claim above | In the code |
| --- | --- |
| Copies are converted for any source that can be sampled | `copy_swapped`: refuses only a staging source |
| Deferred contexts and multisampled sources are left alone | requires the immediate context and one sample on both |
| Subresources other than 0 are left alone | returns early on `dsub`, `ssub` or `z` |
| `UpdateSubresource` is not converted | `hc_ID3D11DeviceContext_UpdateSubresource` passes the bytes on |
| The log names each conversion | `red and blue converted` / `could not convert, plain copy` |
| `ResolveSubresource` has no conversion | no case for it in `hwd3d.cpp` |
| A surface created with data cannot swap | `umd.cpp` shares a surface (the RGBA substitution) only when it has no initial data |

## Capturing a DWM log

DWM runs as its own account and cannot write into a new folder under `C:\HyperWin`. Grant it first
(`icacls <folder> /grant *S-1-1-0:(OI)(CI)F`), set `HWD3D_UMDLOG` and `HWD3D_UMDCALLS` under
`HKLM\SOFTWARE\HyperWin\Gpu`, then `taskkill /f /im dwm.exe`. Windows restarts it. Remove both values
afterwards: the log grows quickly.
