#!/bin/sh
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
if [ -f "$REPO_ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$REPO_ROOT/.env.local"
  set +a
fi

ANDROID_SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
if [ ! -d "$ANDROID_SDK" ] && [ -d "$HOME/Android/Sdk" ]; then
  ANDROID_SDK="$HOME/Android/Sdk"
fi
NDK_ROOT="${ANDROID_NDK_HOME:-$ANDROID_SDK/ndk/29.0.14206865}"

for host_tag in darwin-x86_64 darwin-arm64 linux-x86_64; do
  cand="$NDK_ROOT/toolchains/llvm/prebuilt/$host_tag/bin/llvm-strip"
  if [ -x "$cand" ]; then
    exec "$cand" "$@"
  fi
done

if command -v llvm-strip >/dev/null 2>&1; then
  exec llvm-strip "$@"
fi

echo "ERROR: llvm-strip not found (set ANDROID_NDK_HOME or ANDROID_HOME in .env.local)" >&2
exit 1
