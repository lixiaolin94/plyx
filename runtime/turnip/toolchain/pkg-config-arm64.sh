#!/bin/sh
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
SYSROOT="${ROOT}/third_party/sysroot-arm64"
export PKG_CONFIG_LIBDIR="${SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:${SYSROOT}/usr/lib/pkgconfig:${SYSROOT}/usr/share/pkgconfig"
export PKG_CONFIG_PATH=""
export PKG_CONFIG_SYSROOT_DIR=""
exec /opt/homebrew/bin/pkg-config "$@"
