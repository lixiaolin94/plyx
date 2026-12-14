#!/usr/bin/env bash
# =============================================================================
# build.sh — Top-level PLyx build entrypoint
#
# Usage:
#   ./build.sh                 Build Valve-free Release APK -> build/dist/PLyx-<ver>-release.apk (+ .sha256)
#   ./build.sh release         Same as above (android:debuggable="false")
#   ./build.sh debug           Build Debug APK -> build/dist/PLyx-<ver>-debug.apk (android:debuggable="true")
#   ./build.sh runtime         Rebuild all 4 runtime components (steam, turnip, platform, openvr) in order
#   ./build.sh --help          Show this help message
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"

# shellcheck disable=SC1091
. "$ROOT_DIR/VERSION"

usage() {
  cat <<EOF
PLyx build script (version ${VERSION_NAME}, versionCode ${VERSION_CODE})

Usage:
  ./build.sh [command]

Commands:
  release    Build Valve-free Release APK -> build/dist/PLyx-${VERSION_NAME}-release.apk (+ .sha256) [default]
  debug      Build Debug APK (android:debuggable="true") -> build/dist/PLyx-${VERSION_NAME}-debug.apk
  runtime    Rebuild all 4 runtime modules in order: steam -> turnip -> platform -> openvr
  -h, --help Show this help message
EOF
}

CMD="${1:-release}"
shift || true

case "$CMD" in
  release)
    exec bash "$ROOT_DIR/android/build_apk.sh" --release "$@"
    ;;
  debug)
    exec bash "$ROOT_DIR/android/build_apk.sh" --debug "$@"
    ;;
  runtime)
    echo "=== [1/4] Building runtime/steam (gbe_fork libsteam_api.so) ==="
    bash "$ROOT_DIR/runtime/steam/build.sh"
    echo "=== [2/4] Building runtime/turnip (Mesa Turnip Adreno 840) ==="
    bash "$ROOT_DIR/runtime/turnip/build.sh"
    python3 "$ROOT_DIR/runtime/turnip/verify_turnip.py"
    echo "=== [3/4] Building runtime/platform (libpico_exec.so + libpico_platform.so) ==="
    bash "$ROOT_DIR/runtime/platform/build.sh"
    echo "=== [4/4] Building runtime/openvr (xrizer vrclient.so) ==="
    bash "$ROOT_DIR/runtime/openvr/build.sh"
    python3 "$ROOT_DIR/runtime/openvr/verify_vrclient.py"
    echo "=== ALL 4 RUNTIME MODULES BUILT & VERIFIED ==="
    ;;
  -h|--help|help)
    usage
    exit 0
    ;;
  *)
    echo "ERROR: Unknown command: $CMD" >&2
    usage >&2
    exit 2
    ;;
esac
