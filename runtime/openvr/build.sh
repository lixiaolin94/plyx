#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -f "${ROOT_DIR}/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "${ROOT_DIR}/.env.local"
  set +a
fi
XRIZER_DIR="${ROOT_DIR}/third_party/xrizer"
OUT_DIR="${ROOT_DIR}/build/runtime/openvr"
OPENVR_DIR="${ROOT_DIR}/runtime/openvr"

ANDROID_SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
if [ ! -d "$ANDROID_SDK" ] && [ -d "$HOME/Android/Sdk" ]; then
  ANDROID_SDK="$HOME/Android/Sdk"
fi
NDK_ROOT="${ANDROID_NDK_HOME:-$ANDROID_SDK/ndk/29.0.14206865}"
SHADER_TOOLS_DIR=""
for _host in darwin-x86_64 darwin-arm64 linux-x86_64; do
  if [ -d "$NDK_ROOT/shader-tools/$_host" ]; then
    SHADER_TOOLS_DIR="$NDK_ROOT/shader-tools/$_host"
    break
  fi
done
ZIG_BIN="${ZIG:-$(command -v zig || echo /opt/homebrew/bin/zig)}"
ZIG_LIB="$("$ZIG_BIN" env | python3 -c 'import sys,re; print(re.search(r"lib_dir\s*=\s*\"([^\"]+)\"", sys.stdin.read()).group(1))')"

export PATH="$HOME/.cargo/bin${SHADER_TOOLS_DIR:+:$SHADER_TOOLS_DIR}:$PATH"
export GLSLC="${GLSLC:-${SHADER_TOOLS_DIR:+$SHADER_TOOLS_DIR/glslc}}"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER="${OPENVR_DIR}/zig-aarch64-gnu-linker.sh"
export BINDGEN_EXTRA_CLANG_ARGS_aarch64_unknown_linux_gnu="-D_LIBCPP_HARDENING_MODE_DEFAULT=_LIBCPP_HARDENING_MODE_NONE -D_LIBCPP_ASSERTION_SEMANTIC_DEFAULT=_LIBCPP_ASSERTION_SEMANTIC_HARDENING_DEPENDENT -isystem ${ZIG_LIB}/libcxx/include -isystem ${ZIG_LIB}/libcxxabi/include -isystem ${ZIG_LIB}/libc/include/aarch64-linux-gnu -isystem ${ZIG_LIB}/libc/include/generic-glibc -isystem ${ZIG_LIB}/libc/include/aarch64-linux-any -isystem ${ZIG_LIB}/libc/include/any-linux-any"
export XRIZER_VERSION="0.6.0-pico-s5"

cd "${XRIZER_DIR}"
CARGO_LOCK_FLAG=()
[ -f "${XRIZER_DIR}/Cargo.lock" ] && CARGO_LOCK_FLAG=(--locked)
cargo build --release "${CARGO_LOCK_FLAG[@]}" --target aarch64-unknown-linux-gnu --no-default-features --features pico_s4_ipc

SO_SRC="${XRIZER_DIR}/target/aarch64-unknown-linux-gnu/release/libxrizer.so"
mkdir -p "${OUT_DIR}/bin/linuxarm64" "${OPENVR_DIR}/patches"
cp -f "${SO_SRC}" "${OUT_DIR}/bin/linuxarm64/vrclient.so"
cp -f "${SO_SRC}" "${OUT_DIR}/vrclient.so"

# Export clean git diff patch only when explicitly requested (PLYX_UPDATE_XRIZER_PATCH=1)
if [ "${PLYX_UPDATE_XRIZER_PATCH:-0}" = "1" ] && [ -d "${XRIZER_DIR}/.git" ]; then
  git -C "${XRIZER_DIR}" add -N src/pico_ipc src/input/profiles/pico4.rs 2>/dev/null || true
  git -C "${XRIZER_DIR}" diff HEAD -- . ':(exclude)Cargo.lock' > "${OPENVR_DIR}/patches/01-pico-s5-ipc.patch"
  git -C "${XRIZER_DIR}" reset --quiet -- src/pico_ipc src/input/profiles/pico4.rs 2>/dev/null || true
fi

ls -lh "${OUT_DIR}/bin/linuxarm64/vrclient.so" "${OUT_DIR}/vrclient.so"
