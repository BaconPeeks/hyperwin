# Hardware video decode

## Status

HyperWin's WDDM Direct3D 11 user-mode driver (`gpu/guest/hwd3d/umd.cpp`) exposes an H.264 VLD DDI
path and enables it only when the phone reports hardware AVC decode support. On a Pixel 6 Pro running
Android 17, a Windows D3D11 guest probe decoded 12 distinct 320×240 Baseline frames, read their NV12
textures back through D3D11, and matched the FFmpeg reference exactly (mean absolute difference 0;
no device removal). This verifies the WDDM DDI, HwD3D transport, hardware MediaCodec, NV12 upload and
guest texture readback.

A Windows Media Foundation Source Reader using an `IMFDXGIDeviceManager` also produced 12 NV12 DXGI
samples with monotonic timestamps. Each sample's logical array slice was copied to a staging texture
and compared against the same NV12 reference while the sample remained alive; all bytes matched.
Because Android DXVK rejects NV12 texture arrays, the host keeps one phone texture per logical slice
and remaps `CopySubresourceRegion` for those slices. This verifies Media Foundation decode and D3D11
copy/readback of the returned samples, but not a video sink or on-screen playback.

This does not qualify full playback. A player's video sink, texture sampling and presentation,
seek/flush, resolution changes, other H.264 profiles and sizes, and device power cost still need
validation. Keep the feature limited to H.264 hardware decode with NV12 output on codecs the phone
reports as hardware accelerated.

The Android host has a MediaCodec decoder component (`gpu/host/hwd3d/video_codec.cpp`) and the HWD3D
dispatcher now creates per-channel decoder sessions, accepts bounded Annex-B access units, tracks
presentation timestamps, validates NV12 output textures and copies decoded output into their
subresources. Decoder sessions are destroyed with the channel. The current output path copies decoded
pixels through CPU memory before uploading them to the D3D11 texture.

Implement video decode as part of the existing HyperWin GPU driver, following the D3D11 Video / DXVA
path used by GPU vendors. Windows Media Foundation and D3D applications can then discover a decoder
through the virtual adapter's normal D3D11 video interfaces. We do not need a separate Windows
Media Foundation transform, extra guest service, or another vsock listener.

The first target is H.264/AVC 8-bit 4:2:0 with NV12 output. Add HEVC only after its profile, bitstream
buffers, MediaCodec configuration, output texture and Windows capability reporting all pass the same
end-to-end gate. Do not advertise a codec before the phone confirms a hardware decoder and the full
decode path works.

## Driver path

```text
Windows app / Media Foundation
  -> D3D11 Video API and DXVA
  -> HyperWin WDDM D3D11 UMD (video DDI)
  -> existing HwD3D GPU channel and shared staging area
  -> phone-side HwD3D host in :gpu
  -> Android MediaCodec hardware decoder
  -> decoded video surface returned as a D3D11 video texture
```

The UMD obtains the video function table through `PFND3D10DDI_RETRIEVESUBOBJECT` with
`D3D11_1DDI_VIDEO_FUNCTIONS`. Microsoft defines that table as the driver entry points used by the
D3D11 runtime. The UMD translates supported DXVA H.264 picture parameters, short slice controls and
bitstream buffers into HWD3D Annex-B access units. It reconstructs SPS/PPS data from the picture
parameters and rejects interlaced, encrypted and unsupported cases. Since DXVA picture parameters do
not contain the source `profile_idc`, the UMD derives a compatible Baseline, Main or High SPS from the
supplied entropy, weighted-biprediction, transform and scaling-matrix flags. The phone checks the
actual stream profile against its hardware decoder when the first access unit arrives.

The compressed bitstream and codec parameters cross the existing HWD3D transport. Large data uses
its shared staging area, not the small command ring. The phone host owns each MediaCodec session and
maps reordered output timestamps back to validated D3D11 NV12 texture subresources. The current host
copies output to the texture with `UpdateSubresource`, which is only a bring-up path until its CPU,
bandwidth, latency and thermal cost is measured. The UMD synthesizes constrained SPS/PPS NAL units
from DXVA picture parameters. Keep protected playback and DRM out of scope; this virtual path is for
unprotected media.

## D3D11 Video DDI scope

The initial DDI implementation covers only H.264 8-bit 4:2:0 decode with NV12 output:

- `GetVideoDecoderProfileCount` / `GetVideoDecoderProfile`
- `CheckVideoDecoderFormat`
- `GetVideoDecoderConfigCount` / `GetVideoDecoderConfig`
- `GetVideoDecoderBufferTypeCount` / `GetVideoDecoderBufferInfo`
- `CalcPrivateVideoDecoderSize`, `CreateVideoDecoder`, `DestroyVideoDecoder`
- `CalcPrivateVideoDecoderOutputViewSize`, `CreateVideoDecoderOutputView`, `DestroyVideoDecoderOutputView`
- `VideoDecoderBeginFrame`, `VideoDecoderSubmitBuffers`, `VideoDecoderEndFrame`

Advertise only the H.264 VLD profile and NV12 output, within dimensions/profile limits reported by
the Android device's hardware AVC decoders. Reject
unsupported profiles, protected content, bad buffer types, invalid sizes and malformed codec data.
Report no video processing, encoding or other codec support until those paths are implemented.

The decoder input includes picture parameters, optional inverse quantization matrices, short slice
controls and compressed bitstream buffers. The UMD validates their ranges and builds each access unit.
The host owns the MediaCodec session, maps output timestamps to D3D11 NV12 subresources and destroys
sessions with their channel. Reordering, flush, seek, resolution changes and repeated open/close still
need guest playback checks. The host's `UpdateSubresource` call only moves decoded output pixels;
decode goes through the decoder-specific DDI and output views.

## Phone-side decode and output

The `:gpu` process hosts the HWD3D server and owns its per-channel D3D device. It selects an Android
hardware `MediaCodec`, checks codec/profile/size before creating it, feeds compressed access units and
returns decoded NV12 into the D3D11 texture backing the output view. Preserve the normal presentation
and synchronization path; decoded video must not bypass DWM, app composition or scanout rules.

The current implementation uses the CPU-copy option as an interim path. Measure its CPU use, memory
bandwidth, latency and thermal cost at 720p and 1080p. Evaluate whether an AHardwareBuffer output can
avoid the CPU round trip without changing DWM or scanout behavior.

The longer-term output transport should be chosen by measuring and inspecting what the existing host can import:

1. Prefer a hardware-backed `AHardwareBuffer`/external-memory surface that the phone renderer can
   sample without a CPU round trip.
2. If that cannot be used reliably on the supported Android devices, keep copying NV12 from
   MediaCodec to the host texture only if CPU use, memory bandwidth, latency and thermal impact are
   acceptable at 720p and 1080p.

The existing Android `GuestVideo.kt` socket prototype was removed when the design changed. The
native UMD path does not need a second guest listener. The D3D11 video DDI is part of the existing
Triton display-driver package, not a separate Windows kernel driver. `hwtriton_umd.dll` and its x86
build are packaged in `app/src/main/assets/machine/guest/gpu/hwtriton/`; HyperWin Manager's recursive
GPU asset sync detects and installs them with the rest of that driver. The Android host library is
included by the app's existing native-library build. Do not create a separate `.sys` entry in
`guest/drivers/drivers.json`.

## Build and acceptance gates

1. **Passed on device:** query the H.264 VLD profile and NV12 support, decode the packaged 12-frame
   Baseline clip through a Windows D3D11 app, and compare every returned pixel with the software
   reference. The Android host selects only hardware codecs.
2. Verify Media Foundation selection and player playback, seek/flush, resolution change, repeated
   open/close, malformed inputs and clean fallback when the phone decoder is unavailable.
3. Verify decoded textures can be sampled and presented without breaking DWM, windowed overlays,
   fullscreen scanout or normal 3D workloads.
4. Measure CPU, power, thermal state, latency and bandwidth on device at 720p and 1080p. Keep 4K,
   10-bit, VP9, AV1, encoding and protected playback out of the advertised capability set until
   separately implemented and verified.
