#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [ -f "$ROOT_DIR/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$ROOT_DIR/.env.local"
  set +a
fi
PLAT_DIR="$ROOT_DIR/runtime/platform"
OUT_DIR="$ROOT_DIR/build/runtime/platform"
mkdir -p "$OUT_DIR"

ANDROID_SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
if [ ! -d "$ANDROID_SDK" ] && [ -d "$HOME/Android/Sdk" ]; then
  ANDROID_SDK="$HOME/Android/Sdk"
fi
NDK_ROOT="${ANDROID_NDK_HOME:-$ANDROID_SDK/ndk/29.0.14206865}"
NDK_PREBUILT=""
for _host in darwin-x86_64 darwin-arm64 linux-x86_64; do
  if [ -d "$NDK_ROOT/toolchains/llvm/prebuilt/$_host" ]; then
    NDK_PREBUILT="$NDK_ROOT/toolchains/llvm/prebuilt/$_host"
    break
  fi
done
if [ -z "$NDK_PREBUILT" ]; then
  echo "ERROR: Android NDK LLVM toolchain not found under $NDK_ROOT (set ANDROID_NDK_HOME or ANDROID_HOME in .env.local)" >&2
  exit 1
fi
NDK_BIN="$NDK_PREBUILT/bin"
NDK_SYSROOT="$NDK_PREBUILT/sysroot"
ZIG="${ZIG:-$(command -v zig || echo /opt/homebrew/bin/zig)}"

# 1. Build freestanding Bionic-free static PIE exec wrapper (libpico_exec.so)
echo "[platform] Building build/runtime/platform/libpico_exec.so ..."
"$NDK_BIN/aarch64-linux-android29-clang" \
    -O2 -fPIE -nostdlib -fno-builtin -fno-stack-protector -mno-outline-atomics \
    -Wall -Wextra -Werror \
    -Wl,-pie,--no-dynamic-linker,-e,_start,-z,max-page-size=16384,-z,now,--build-id=none,-s \
    -o "$OUT_DIR/libpico_exec.so" \
    "$PLAT_DIR/pico_exec.c"

# 2. Prepare isolated Vulkan header directory (excludes Android Bionic headers)
VK_INC="$(mktemp -d /tmp/plyx_vk_inc.XXXXXX)"
trap 'rm -rf "$VK_INC"' EXIT
mkdir -p "$VK_INC/vulkan"
cp "$NDK_SYSROOT/usr/include/vulkan/vulkan_core.h" "$VK_INC/vulkan/"
cp "$NDK_SYSROOT/usr/include/vulkan/vk_platform.h" "$VK_INC/vulkan/"
cp -R "$NDK_SYSROOT/usr/include/vk_video" "$VK_INC/"

# 3. Build glibc preload platform shim (libpico_platform.so)
echo "[platform] Building build/runtime/platform/libpico_platform.so ..."
"$ZIG" c++ \
    -shared -fPIC -O2 -std=c++20 -fno-exceptions -fno-rtti -fvisibility=hidden \
    -Wall -Wextra -Werror -Wno-unused-parameter -Wno-missing-field-initializers \
    -target aarch64-linux-gnu.2.38 \
    -I"$VK_INC" \
    -Wl,-soname,libpico_platform.so,-z,now,-s \
    -o "$OUT_DIR/libpico_platform.so" \
    "$PLAT_DIR/pico_platform.cpp" \
    -lpthread -ldl

ls -lh "$OUT_DIR/libpico_exec.so" "$OUT_DIR/libpico_platform.so"
echo "[platform] Running offline ABI verification ..."
python3 "$PLAT_DIR/verify_abi.py"
