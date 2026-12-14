#!/usr/bin/env bash
# =============================================================================
# tools/install_apk_safe.sh — Mechanical Safe APK Install & Save-Integrity Guard
#
# Enforces PICO Space Pro (PICO OS 6) install and live-gameplay safety rules:
#   1. Sources .env.local (if present) for ADB_SERIAL.
#   2. Checks `adb shell "pidof org.plyx.runtime hlvr || true"`.
#      If non-empty, REFUSES to install or force-stop (exits non-zero), prints
#      a clear warning that the user is actively playing, and runs read-only
#      `bash tools/verify_device_launchpad.sh --read-only` if available.
#   3. Records a pre-install SHA-256 snapshot of `/sdcard/PLyx/game/hlvr/save`.
#   4. Installs via `adb install -r --no-incremental <apk>`.
#   5. Re-hashes `/sdcard/PLyx/game/hlvr/save` post-install and fails if
#      `SHA_DIFF_EXIT != 0`.
#   6. Runs `bash tools/verify_device_launchpad.sh` to verify PICO OS 6 资源库
#      visibility, 2-layer 3D icon, and exact 1-based page/row/col.
#
# Usage:
#   bash tools/install_apk_safe.sh [apk_path] [--serial <serial>] [--dry-run]
#
# Options:
#   apk_path            Optional APK path (default: build/dist/PLyx-<VERSION>-release.apk)
#   --apk <path>        Explicit APK path (equivalent to positional apk_path)
#   --serial <serial>   Target ADB device serial (overrides ADB_SERIAL / .env.local)
#   --pkg <package>     Target Android package (default: org.plyx.runtime)
#   --ext-save-dir <d>  Save directory to hash (default: /sdcard/PLyx/game/hlvr/save)
#   --dry-run           Print planned checks and install command without calling adb
#   -h, --help          Show this help message and exit 0
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if [ -f "$ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$ROOT/.env.local"
  set +a
fi

if [ -f "$ROOT/VERSION" ]; then
  # shellcheck disable=SC1091
  . "$ROOT/VERSION"
fi
SERIAL="${ADB_SERIAL:-}"
PKG="org.plyx.runtime"
EXT_SAVE_DIR="/sdcard/PLyx/game/hlvr/save"
APK_PATH="$ROOT/build/dist/PLyx-${VERSION_NAME:-0.0.1-beta.1}-release.apk"
APK_SET="0"
DRY_RUN="0"

usage() {
  sed -n '1,29p' "$0"
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --serial)
      [[ $# -ge 2 ]] || { echo "ERROR: --serial requires a value" >&2; exit 2; }
      SERIAL="$2"
      shift 2
      ;;
    --apk)
      [[ $# -ge 2 ]] || { echo "ERROR: --apk requires a value" >&2; exit 2; }
      APK_PATH="$2"
      APK_SET="1"
      shift 2
      ;;
    --pkg)
      [[ $# -ge 2 ]] || { echo "ERROR: --pkg requires a value" >&2; exit 2; }
      PKG="$2"
      shift 2
      ;;
    --ext-save-dir)
      [[ $# -ge 2 ]] || { echo "ERROR: --ext-save-dir requires a value" >&2; exit 2; }
      EXT_SAVE_DIR="$2"
      shift 2
      ;;
    --dry-run)
      DRY_RUN="1"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    -*)
      echo "ERROR: Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      if [[ "$APK_SET" == "1" ]]; then
        echo "ERROR: Unexpected extra positional argument: $1" >&2
        exit 2
      fi
      APK_PATH="$1"
      APK_SET="1"
      shift
      ;;
  esac
done

hash_file_sha256() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

LAUNCHPAD_SCRIPT="$ROOT/tools/verify_device_launchpad.sh"

if [[ "$DRY_RUN" == "1" ]]; then
  serial_label="${SERIAL:-<auto-detect>}"
  apk_status="present"
  [[ -f "$APK_PATH" ]] || apk_status="not-found"
  echo "[install_apk_safe] DRY-RUN (no adb commands will be executed)"
  echo "  serial       : $serial_label"
  echo "  package      : $PKG"
  echo "  apk          : $APK_PATH ($apk_status)"
  echo "  save_dir     : $EXT_SAVE_DIR"
  echo "  step 1 guard : adb -s $serial_label shell \"pidof $PKG hlvr || true\" (abort if non-empty; run verify_device_launchpad.sh --read-only)"
  echo "  step 2 hash  : pre-install sha256sum manifest of $EXT_SAVE_DIR"
  echo "  step 3 inst  : adb -s $serial_label install -r --no-incremental \"$APK_PATH\""
  echo "  step 4 check : post-install sha256sum manifest diff (require SHA_DIFF_EXIT=0)"
  echo "  step 5 gate  : bash \"$LAUNCHPAD_SCRIPT\" --serial \"$serial_label\" --pkg \"$PKG\""
  exit 0
fi

if [[ ! -f "$APK_PATH" ]]; then
  echo "ERROR: APK file not found: $APK_PATH" >&2
  exit 1
fi

if [[ -z "$SERIAL" ]]; then
  _adb_devs="$(adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}')"
  _adb_cnt="$(printf '%s\n' "$_adb_devs" | awk 'NF{c++} END{print c+0}')"
  if [[ "$_adb_cnt" -eq 1 ]]; then
    SERIAL="$(printf '%s\n' "$_adb_devs" | awk 'NF{print; exit}')"
  elif [[ "$_adb_cnt" -eq 0 ]]; then
    echo "ERROR: No connected adb device found. Connect PICO Space Pro or set ADB_SERIAL / --serial." >&2
    exit 1
  else
    echo "ERROR: Multiple adb devices connected; pass --serial or set ADB_SERIAL in .env.local:" >&2
    printf '%s\n' "$_adb_devs" >&2
    exit 1
  fi
fi

ADB=(adb -s "$SERIAL")
"${ADB[@]}" get-state >/dev/null

# 1. Live-Gameplay Guard: NEVER install or force-stop while user is playing!
LIVE_PID="$("${ADB[@]}" shell "pidof '$PKG' hlvr || true" 2>/dev/null | tr -d '\r' | xargs || true)"
if [[ -n "$LIVE_PID" ]]; then
  echo "ERROR: Live gameplay detected (pidof $PKG hlvr -> '$LIVE_PID')." >&2
  echo "ERROR: User is actively playing — refusing to install or force-stop!" >&2
  echo "ERROR: APK remains staged at: $APK_PATH" >&2
  if [[ -f "$LAUNCHPAD_SCRIPT" ]]; then
    echo "[install_apk_safe] Running read-only Launchpad inspection..." >&2
    bash "$LAUNCHPAD_SCRIPT" --serial "$SERIAL" --pkg "$PKG" --read-only || true
  fi
  exit 1
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT
PRE_SHA="$TMP_DIR/saves_pre.sha256"
POST_SHA="$TMP_DIR/saves_post.sha256"
DIFF_OUT="$TMP_DIR/saves_diff.txt"

# 2. Pre-install SHA-256 snapshot of live saves
echo "[install_apk_safe] Recording pre-install SHA-256 snapshot of $EXT_SAVE_DIR..."
"${ADB[@]}" shell "mkdir -p '$EXT_SAVE_DIR' && cd '$EXT_SAVE_DIR' && find . -type f | sort | while IFS= read -r f; do sha256sum \"\$f\"; done" \
  | tr -d '\r' > "$PRE_SHA"
PRE_DIGEST="$(hash_file_sha256 "$PRE_SHA")"
PRE_COUNT="$(wc -l < "$PRE_SHA" | tr -d ' ')"
echo "[install_apk_safe] Pre-install saves: files=$PRE_COUNT manifest_sha256=$PRE_DIGEST"

# 3. Install APK cleanly (always --no-incremental)
echo "[install_apk_safe] Installing $APK_PATH via adb install -r --no-incremental..."
"${ADB[@]}" install -r --no-incremental "$APK_PATH"

# 4. Post-install SHA-256 snapshot and diff verification
echo "[install_apk_safe] Verifying post-install SHA-256 snapshot of $EXT_SAVE_DIR..."
"${ADB[@]}" shell "cd '$EXT_SAVE_DIR' && find . -type f | sort | while IFS= read -r f; do sha256sum \"\$f\"; done" \
  | tr -d '\r' > "$POST_SHA"
POST_DIGEST="$(hash_file_sha256 "$POST_SHA")"
POST_COUNT="$(wc -l < "$POST_SHA" | tr -d ' ')"

SHA_DIFF_EXIT=0
diff -u "$PRE_SHA" "$POST_SHA" > "$DIFF_OUT" 2>&1 || SHA_DIFF_EXIT=$?
if [[ "$SHA_DIFF_EXIT" -ne 0 || "$PRE_DIGEST" != "$POST_DIGEST" ]]; then
  echo "ERROR: Save integrity mismatch after install! SHA_DIFF_EXIT=$SHA_DIFF_EXIT pre=$PRE_DIGEST post=$POST_DIGEST" >&2
  cat "$DIFF_OUT" >&2 || true
  exit 1
fi
echo "[install_apk_safe] SAVE_INTEGRITY=PASS (SHA_DIFF_EXIT=0 files=$POST_COUNT manifest_sha256=$POST_DIGEST)"

# 5. Post-install PICO OS 6 资源库 visibility & exact page/row/col verification
if [[ ! -f "$LAUNCHPAD_SCRIPT" ]]; then
  echo "ERROR: Required post-install verifier missing: $LAUNCHPAD_SCRIPT" >&2
  exit 1
fi
echo "[install_apk_safe] Verifying PICO OS 6 资源库 visibility & iconLayers..."
bash "$LAUNCHPAD_SCRIPT" --serial "$SERIAL" --pkg "$PKG"
