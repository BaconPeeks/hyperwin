#!/bin/bash
# Builds HwVk's Windows Vulkan ICD (vulkan_hwvk.dll) as ARM64X (loads in both ARM64 and x64 processes).
#   gpu/guest/hwvk/build.sh
# Output: gpu/work/out/hwvk/vulkan_hwvk.dll and vulkan_hwvk.json
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$HERE/../../..
OUT=$ROOT/gpu/work/out/hwvk
CC=$ROOT/gpu/guest/arm64x/clang++
STRIP=$ROOT/build/third_party/win/llvm-mingw/bin/llvm-strip
mkdir -p "$OUT"

"$CC" -std=c++17 -O2 -shared -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter \
  -DVK_NO_PROTOTYPES -DVK_USE_PLATFORM_WIN32_KHR \
  -I"$ROOT/gpu/work/mesa/include" -I"$ROOT/gpu/include" -I"$ROOT/include" \
  "$HERE/vulkan_hwvk.cpp" "$HERE/vulkan_hwvk.def" \
  -static-libgcc -static-libstdc++ -lgdi32 -luser32 -lkernel32 \
  -o "$OUT/vulkan_hwvk.dll"

"$STRIP" --strip-unneeded "$OUT/vulkan_hwvk.dll"

cat > "$OUT/vulkan_hwvk.json" << 'EOF'
{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": ".\\vulkan_hwvk.dll",
        "library_arch": "64",
        "api_version": "1.1.0"
    }
}
EOF

CC32=$ROOT/build/third_party/win/llvm-mingw/bin/i686-w64-mingw32-clang++
"$CC32" -std=c++17 -O2 -shared -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter \
  -DVK_NO_PROTOTYPES -DVK_USE_PLATFORM_WIN32_KHR \
  -I"$ROOT/gpu/work/mesa/include" -I"$ROOT/gpu/include" -I"$ROOT/include" \
  "$HERE/vulkan_hwvk.cpp" "$HERE/vulkan_hwvk.def" \
  -Wl,--kill-at -static-libgcc -static-libstdc++ -lgdi32 -luser32 -lkernel32 \
  -o "$OUT/vulkan_hwvk_x86.dll"

"$STRIP" --strip-unneeded "$OUT/vulkan_hwvk_x86.dll"

cat > "$OUT/vulkan_hwvk_x86.json" << 'EOF'
{
    "file_format_version": "1.0.1",
    "ICD": {
        "library_path": ".\\vulkan_hwvk_x86.dll",
        "library_arch": "32",
        "api_version": "1.1.0"
    }
}
EOF
ls -lh "$OUT/vulkan_hwvk.dll" "$OUT/vulkan_hwvk.json" "$OUT/vulkan_hwvk_x86.dll" "$OUT/vulkan_hwvk_x86.json"
