#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../../../.." && pwd)
CC="$ROOT/build/third_party/win/llvm-mingw/bin/aarch64-w64-mingw32-g++"
OUT="$ROOT/gpu/work/video-decode-probe"
ASSET="$ROOT/app/src/debug/assets/machine/guest/gpu/probe"
mkdir -p "$OUT" "$ASSET"
"$CC" -std=c++17 -O2 -Wall -Wextra -static -D_WIN32_WINNT=0x0A00 \
  -o "$OUT/video_decode_probe.exe" "$ROOT/gpu/guest/hwd3d/videoprobe/video_decode_probe.cpp" \
  -ld3d11 -ldxgi -luuid
cp "$OUT/video_decode_probe.exe" "$ASSET/"
"$CC" -std=c++17 -O2 -Wall -Wextra -static -D_WIN32_WINNT=0x0A00 \
  -o "$OUT/video_mf_probe.exe" "$ROOT/gpu/guest/hwd3d/videoprobe/video_mf_probe.cpp" \
  -lmfreadwrite -lmfplat -lmfuuid -ld3d11 -ldxgi -ld3dcompiler_47 -lole32
cp "$OUT/video_mf_probe.exe" "$ASSET/"
"$CC" -std=c++17 -O2 -Wall -Wextra -static -mwindows -D_WIN32_WINNT=0x0A00 \
  -o "$OUT/video_mf_playback.exe" "$ROOT/gpu/guest/hwd3d/videoprobe/video_mf_probe.cpp" \
  -lmfreadwrite -lmfplat -lmfuuid -ld3d11 -ldxgi -ld3dcompiler_47 -lole32
cp "$OUT/video_mf_playback.exe" "$ASSET/"
cp "$ROOT/app/src/debug/assets/hyperwin_video_probe.h264" "$ASSET/sample.h264"
cp "$ROOT/app/src/debug/assets/hyperwin_video_probe.mp4" "$ASSET/hyperwin_video_probe.mp4"
ffmpeg -hide_banner -loglevel error -f h264 -i "$ASSET/sample.h264" -pix_fmt nv12 -f rawvideo -y "$ASSET/reference.nv12"
echo "Built $ASSET/video_decode_probe.exe"
