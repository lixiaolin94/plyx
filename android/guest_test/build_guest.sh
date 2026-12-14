#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ANDROID_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$ANDROID_ROOT/.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/build/android}"
mkdir -p "$OUT_DIR"

ZIG="${ZIG:-$(command -v zig || echo /opt/homebrew/bin/zig)}"
ANDROID_SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
if [ ! -d "$ANDROID_SDK" ] && [ -d "$HOME/Android/Sdk" ]; then
  ANDROID_SDK="$HOME/Android/Sdk"
fi
NDK_ROOT="${ANDROID_NDK_HOME:-$ANDROID_SDK/ndk/29.0.14206865}"
READELF=""
GLSLC=""
for _host in darwin-x86_64 darwin-arm64 linux-x86_64; do
  [ -z "$READELF" ] && [ -x "$NDK_ROOT/toolchains/llvm/prebuilt/$_host/bin/llvm-readelf" ] && READELF="$NDK_ROOT/toolchains/llvm/prebuilt/$_host/bin/llvm-readelf"
  [ -z "$GLSLC" ] && [ -x "$NDK_ROOT/shader-tools/$_host/glslc" ] && GLSLC="$NDK_ROOT/shader-tools/$_host/glslc"
done

echo "[S4 Guest] Compiling synthetic FBM Vulkan shaders via NDK glslc..."
"$GLSLC" -O --target-env=vulkan1.1 "$SCRIPT_DIR/synth_fbm.vert" -o "$OUT_DIR/synth_fbm.vert.spv"
"$GLSLC" -O --target-env=vulkan1.1 "$SCRIPT_DIR/synth_fbm.frag" -o "$OUT_DIR/synth_fbm.frag.spv"

python3 - "$OUT_DIR/synth_fbm.vert.spv" "$OUT_DIR/synth_fbm.frag.spv" "$OUT_DIR/synth_shaders_spv.h" <<'PY'
import struct, sys
from pathlib import Path
v_spv = Path(sys.argv[1]).read_bytes()
f_spv = Path(sys.argv[2]).read_bytes()
def fmt(name, data):
    words = struct.unpack(f"<{len(data)//4}I", data)
    lines = [f"static const uint32_t {name}[{len(words)}] = {{"]
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join(f"0x{w:08x}u" for w in words[i:i+8]) + ",")
    lines.append("};")
    return "\n".join(lines)
out = (
    "/* Auto-generated SPIR-V headers for S4(a) synthetic FBM workload */\n"
    "#pragma once\n#include <stdint.h>\n\n"
    + fmt("kSynthVertSpv", v_spv) + "\n\n"
    + fmt("kSynthFragSpv", f_spv) + "\n"
)
Path(sys.argv[3]).write_text(out)
print(f"[S4 Guest] Emitted {sys.argv[3]} (vert={len(v_spv)} B, frag={len(f_spv)} B)")
PY

echo "[Guest] Building hello_xr_guest (glibc aarch64-linux-gnu.2.38 PIE)..."
"$ZIG" cc -target aarch64-linux-gnu.2.38 -O2 -fPIE -pie \
  -Wall -Wextra \
  -I"$ANDROID_ROOT/ipc" \
  -I"$OUT_DIR" \
  "$SCRIPT_DIR/hello_xr_guest.c" \
  "$ANDROID_ROOT/ipc/pico_xr_ipc.c" \
  "$ANDROID_ROOT/ipc/pico_pose_math.c" \
  "$ANDROID_ROOT/ipc/pico_hand_skeleton.c" \
  -lm -ldl -lpthread \
  -o "$OUT_DIR/libhello_xr_guest.so"

echo "[Guest] Verifying ELF & GLIBC floor..."
file "$OUT_DIR/libhello_xr_guest.so"
"$READELF" -d "$OUT_DIR/libhello_xr_guest.so" | grep -E 'NEEDED|FLAGS' || true
"$READELF" -V "$OUT_DIR/libhello_xr_guest.so" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu | tail -5
SO_SIZE="$(wc -c < "$OUT_DIR/libhello_xr_guest.so" | tr -d ' ')"
echo "[Guest] Built: $OUT_DIR/libhello_xr_guest.so (${SO_SIZE} bytes)"
