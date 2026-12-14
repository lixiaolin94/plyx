#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ANDROID_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$ANDROID_ROOT/.." && pwd)"
if [ -f "$REPO_ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$REPO_ROOT/.env.local"
  set +a
fi
OUT_DIR="${1:-$REPO_ROOT/build/android}"
mkdir -p "$OUT_DIR"

ZIG="${ZIG:-$(command -v zig || echo /opt/homebrew/bin/zig)}"
ANDROID_SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
if [ ! -d "$ANDROID_SDK" ] && [ -d "$HOME/Android/Sdk" ]; then
  ANDROID_SDK="$HOME/Android/Sdk"
fi
NDK_ROOT="${ANDROID_NDK_HOME:-$ANDROID_SDK/ndk/29.0.14206865}"
READELF=""
for _host in darwin-x86_64 darwin-arm64 linux-x86_64; do
  if [ -x "$NDK_ROOT/toolchains/llvm/prebuilt/$_host/bin/llvm-readelf" ]; then
    READELF="$NDK_ROOT/toolchains/llvm/prebuilt/$_host/bin/llvm-readelf"
    break
  fi
done
if [ -z "$READELF" ]; then
  READELF="$(command -v llvm-readelf || command -v readelf || echo llvm-readelf)"
fi

echo "[ALSA] Cross-compiling clean-room libasound.so.2 (aarch64-linux-gnu.2.38)..."
"$ZIG" cc -target aarch64-linux-gnu.2.38 \
  -shared -fPIC -O2 \
  -fvisibility=hidden \
  -Wall -Wextra \
  -Wl,-soname,libasound.so.2 \
  -I"$ANDROID_ROOT/ipc" \
  "$SCRIPT_DIR/pico_alsa_bridge.c" \
  "$ANDROID_ROOT/ipc/pico_xr_ipc.c" \
  -o "$OUT_DIR/libasound.so.2"

echo "[ALSA] Verifying ELF, SONAME, GLIBC floor & 38 SDL2 ALSA symbols..."
file "$OUT_DIR/libasound.so.2"
"$READELF" -d "$OUT_DIR/libasound.so.2" | grep -E 'SONAME|NEEDED' || true
"$READELF" -V "$OUT_DIR/libasound.so.2" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -Vu | tail -5

echo "[ALSA] Running host unit test..."
clang -O2 -Wall -Wextra -I"$ANDROID_ROOT/ipc" \
  "$SCRIPT_DIR/test_alsa_bridge.c" \
  "$SCRIPT_DIR/pico_alsa_bridge.c" \
  "$ANDROID_ROOT/ipc/pico_xr_ipc.c" \
  -lm -lpthread -o "$OUT_DIR/test_alsa_bridge"
"$OUT_DIR/test_alsa_bridge"

python3 "$SCRIPT_DIR/verify_alsa_bridge.py" "$OUT_DIR/libasound.so.2"
SO_SIZE="$(wc -c < "$OUT_DIR/libasound.so.2" | tr -d ' ')"
echo "[ALSA] Built & verified: $OUT_DIR/libasound.so.2 (${SO_SIZE} bytes)"
