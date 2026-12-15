#!/usr/bin/env bash
set -euo pipefail

# Usage:
#   android/build_apk.sh [--release|--debug]
#   --release (default): Valve-free distributable APK (android:debuggable="false")
#                        -> build/dist/PLyx-<VERSION_NAME>-release.apk (+ .sha256)
#   --debug            : Local QA APK (android:debuggable="true", supports run-as)
#                        -> build/dist/PLyx-<VERSION_NAME>-debug.apk (+ .sha256)

MODE="release"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --release) MODE="release"; shift ;;
    --debug)   MODE="debug"; shift ;;
    -h|--help)
      sed -n '4,9p' "$0"
      exit 0
      ;;
    *)
      echo "ERROR: Unknown option: $1 (expected --release or --debug)" >&2
      exit 2
      ;;
  esac
done

ANDROID_ROOT="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$ANDROID_ROOT/.." && pwd)"
if [ -f "$REPO_ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$REPO_ROOT/.env.local"
  set +a
fi

# Source fixed version policy directly from root VERSION
if [ ! -f "$REPO_ROOT/VERSION" ]; then
  echo "ERROR: Missing root VERSION file at $REPO_ROOT/VERSION" >&2
  exit 1
fi
# shellcheck disable=SC1091
. "$REPO_ROOT/VERSION"
VER_CODE="$VERSION_CODE"
VER_NAME="$VERSION_NAME"

BUILD_DIR="$REPO_ROOT/build/android"
DIST_DIR="$REPO_ROOT/build/dist"
APK_NAME="PLyx-${VER_NAME}-${MODE}.apk"
APK_OUT="$DIST_DIR/$APK_NAME"
APK_SHA_OUT="$DIST_DIR/${APK_NAME}.sha256"

ANDROID_SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
if [ ! -d "$ANDROID_SDK" ] && [ -d "$HOME/Android/Sdk" ]; then
  ANDROID_SDK="$HOME/Android/Sdk"
fi
NDK_ROOT="${ANDROID_NDK_HOME:-$ANDROID_SDK/ndk/29.0.14206865}"
BUILD_TOOLS="$ANDROID_SDK/build-tools/35.0.0"
PLATFORM_JAR="$ANDROID_SDK/platforms/android-34/android.jar"
if [ -z "${JAVA_HOME:-}" ] && [ -d "/opt/homebrew/opt/openjdk@21" ]; then
  JAVA_HOME="/opt/homebrew/opt/openjdk@21"
fi
if [ -n "${JAVA_HOME:-}" ]; then
  export PATH="$JAVA_HOME/bin:$PATH"
fi

LLVM_STRIP=""
for _host in darwin-x86_64 darwin-arm64 linux-x86_64; do
  if [ -x "$NDK_ROOT/toolchains/llvm/prebuilt/$_host/bin/llvm-strip" ]; then
    LLVM_STRIP="$NDK_ROOT/toolchains/llvm/prebuilt/$_host/bin/llvm-strip"
    break
  fi
done
if [ -z "$LLVM_STRIP" ]; then
  LLVM_STRIP="$(command -v llvm-strip || true)"
fi
if [ -z "$LLVM_STRIP" ]; then
  echo "ERROR: llvm-strip not found under $NDK_ROOT (set ANDROID_NDK_HOME or ANDROID_HOME in .env.local)" >&2
  exit 1
fi

mkdir -p "$BUILD_DIR" "$DIST_DIR"

echo "=== [1/6] Running repo lint + offline IPC, pose math, save-migration & Valve-sync unit tests ==="
python3 "$REPO_ROOT/tools/lint_repo.py"
clang -O2 -Wall -Wextra -I"$ANDROID_ROOT/ipc" \
  "$ANDROID_ROOT/tests/test_ipc_host_sim.c" \
  "$ANDROID_ROOT/ipc/pico_xr_ipc.c" \
  "$ANDROID_ROOT/ipc/pico_pose_math.c" \
  "$ANDROID_ROOT/ipc/pico_hand_skeleton.c" \
  -lm -lpthread -o "$BUILD_DIR/test_ipc_host_sim"
"$BUILD_DIR/test_ipc_host_sim"

clang -O2 -Wall -Wextra -I"$ANDROID_ROOT/ipc" \
  "$ANDROID_ROOT/tests/test_pose_math.c" \
  "$ANDROID_ROOT/ipc/pico_pose_math.c" \
  -lm -o "$BUILD_DIR/test_pose_math"
"$BUILD_DIR/test_pose_math"

sh "$ANDROID_ROOT/tests/test_save_migration.sh"
sh "$ANDROID_ROOT/tests/test_valve_bin_sync.sh"

echo "=== [2/6] Building clean-room libasound.so.2 (ALSA -> AAudio bridge) ==="
bash "$ANDROID_ROOT/audio_shim/build_alsa_bridge.sh" "$BUILD_DIR"

echo "=== [3/6] Building Khronos OpenXR-SDK loader & Bionic libpico_xr_host.so (NDK r29) ==="
PLYX_DEBUG_APK_FLAG=0
if [ "$MODE" = "debug" ]; then
  PLYX_DEBUG_APK_FLAG=1
fi
cmake -G Ninja \
  -S "$ANDROID_ROOT/host_xr" \
  -B "$BUILD_DIR/cmake_host_arm64" \
  -DCMAKE_TOOLCHAIN_FILE="$NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-29 \
  -DCMAKE_BUILD_TYPE=Release \
  -DPLYX_DEBUG_APK="$PLYX_DEBUG_APK_FLAG" \
  -DANDROID_STL=c++_static
cmake --build "$BUILD_DIR/cmake_host_arm64" --target pico_xr_host openxr_loader -j8

echo "=== [4/6] Packaging 100% open-source Ubuntu 24.04 runtime + programmatic libc patcher ==="
sh -n "$ANDROID_ROOT/scripts/run_plyx.sh"
python3 "$ANDROID_ROOT/package_guest_runtime.py" "$BUILD_DIR"
python3 "$ANDROID_ROOT/package_guest_runtime.py" "$BUILD_DIR" --verify

echo "=== [5/6] Compiling PicoHostActivity.java -> classes.dex & resources (mode=$MODE, v$VER_NAME / code=$VER_CODE) ==="
STAGE="$BUILD_DIR/apk_stage_${MODE}"
rm -rf "$STAGE"
mkdir -p "$STAGE/classes" "$STAGE/dex" "$STAGE/res_flat" "$STAGE/gen" \
         "$STAGE/apk_contents/lib/arm64-v8a" "$STAGE/apk_contents/assets"

DEBUGGABLE_VAL="false"
if [ "$MODE" = "debug" ]; then
  DEBUGGABLE_VAL="true"
fi

# Generate staged AndroidManifest.xml with explicit android:debuggable for release vs debug
python3 - "$ANDROID_ROOT/app/src/main/AndroidManifest.xml" "$STAGE/AndroidManifest.xml" "$DEBUGGABLE_VAL" <<'PY'
import re, sys
from pathlib import Path

src, dst, dbg = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
xml = src.read_text(encoding="utf-8")
# Remove any existing android:debuggable attribute then inject exact value into <application
xml = re.sub(r'\s+android:debuggable="(?:true|false)"', "", xml)
xml, n = re.subn(
    r"(<application\b)",
    rf'\1\n        android:debuggable="{dbg}"',
    xml,
    count=1,
)
if n != 1:
    raise RuntimeError("Failed to inject android:debuggable into <application>")
dst.write_text(xml, encoding="utf-8")
PY

"$BUILD_TOOLS/aapt2" compile \
  --dir "$ANDROID_ROOT/app/src/main/res" \
  -o "$STAGE/res_flat/res.zip"

"$BUILD_TOOLS/aapt2" link \
  -I "$PLATFORM_JAR" \
  --manifest "$STAGE/AndroidManifest.xml" \
  --java "$STAGE/gen" \
  --min-sdk-version 29 \
  --target-sdk-version 28 \
  --version-code "$VER_CODE" \
  --version-name "$VER_NAME" \
  --replace-version \
  -o "$STAGE/base_res.apk" \
  "$STAGE/res_flat/res.zip"

javac --release 17 -classpath "$PLATFORM_JAR" -d "$STAGE/classes" \
  "$ANDROID_ROOT/app/src/main/java/org/plyx/runtime/PicoHostActivity.java" \
  "$STAGE/gen/org/plyx/runtime/R.java"

"$BUILD_TOOLS/d8" --min-api 29 --lib "$PLATFORM_JAR" \
  --output "$STAGE/dex" \
  $(find "$STAGE/classes" -name "*.class")

echo "=== [6/6] Assembling, zipaligning, signing & verifying $APK_NAME (100% Valve-free) ==="
cp "$BUILD_DIR/cmake_host_arm64/libpico_xr_host.so" "$STAGE/apk_contents/lib/arm64-v8a/libpico_xr_host.so"
cp "$BUILD_DIR/cmake_host_arm64/openxr_sdk/src/loader/libopenxr_loader.so" "$STAGE/apk_contents/lib/arm64-v8a/libopenxr_loader.so"
"$LLVM_STRIP" --strip-unneeded \
  "$STAGE/apk_contents/lib/arm64-v8a/libpico_xr_host.so" \
  "$STAGE/apk_contents/lib/arm64-v8a/libopenxr_loader.so"

cp "$BUILD_DIR/libld_linux.so" "$STAGE/apk_contents/lib/arm64-v8a/libld_linux.so"

PICO_EXEC_SO="$REPO_ROOT/build/runtime/platform/libpico_exec.so"
if [ ! -f "$PICO_EXEC_SO" ]; then
  echo "ERROR: Missing $PICO_EXEC_SO (run ./build.sh runtime or bash runtime/platform/build.sh first)" >&2
  exit 1
fi
cp "$PICO_EXEC_SO" "$STAGE/apk_contents/lib/arm64-v8a/libpico_exec.so"
echo "[APK] Bundled clean-room libpico_exec.so (ZERO Valve proprietary binaries bundled!)"

cp "$BUILD_DIR/guest_runtime.zip" "$STAGE/apk_contents/assets/guest_runtime.zip"
cp "$STAGE/dex/classes.dex" "$STAGE/apk_contents/classes.dex"

# Bundle open-source licenses & notices inside APK (MIT + GPL-3.0 + LGPL-3.0 + Apache-2.0 compliance)
mkdir -p "$STAGE/apk_contents/assets/licenses"
cp "$REPO_ROOT/LICENSE" "$STAGE/apk_contents/assets/licenses/LICENSE"
cp "$REPO_ROOT/THIRD_PARTY_NOTICES.md" "$STAGE/apk_contents/assets/licenses/THIRD_PARTY_NOTICES.md"
[ -f "$REPO_ROOT/third_party/xrizer/LICENSE" ] && \
  cp "$REPO_ROOT/third_party/xrizer/LICENSE" "$STAGE/apk_contents/assets/licenses/GPL-3.0-xrizer.txt"
[ -f "$REPO_ROOT/third_party/gbe_fork/LICENSE" ] && \
  cp "$REPO_ROOT/third_party/gbe_fork/LICENSE" "$STAGE/apk_contents/assets/licenses/LGPL-3.0-gbe_fork.txt"
[ -f "$REPO_ROOT/third_party/OpenXR-SDK/LICENSE" ] && \
  cp "$REPO_ROOT/third_party/OpenXR-SDK/LICENSE" "$STAGE/apk_contents/assets/licenses/Apache-2.0-OpenXR-SDK.txt"
[ -f "$REPO_ROOT/third_party/mesa/licenses/MIT" ] && \
  cp "$REPO_ROOT/third_party/mesa/licenses/MIT" "$STAGE/apk_contents/assets/licenses/MIT-Mesa.txt"

python3 - "$STAGE/base_res.apk" "$STAGE/apk_contents" "$STAGE/unsigned.apk" <<'PY'
import os, sys, zipfile
base_apk, content_dir, out_apk = sys.argv[1], sys.argv[2], sys.argv[3]
FIXED_DATE = (1980, 1, 1, 0, 0, 0)
with zipfile.ZipFile(out_apk, "w") as zout:
    with zipfile.ZipFile(base_apk, "r") as zin:
        for info in zin.infolist():
            new_info = zipfile.ZipInfo(info.filename, date_time=FIXED_DATE)
            new_info.compress_type = info.compress_type
            new_info.external_attr = info.external_attr
            zout.writestr(new_info, zin.read(info.filename))
    for root, dirs, files in os.walk(content_dir):
        dirs.sort()
        for fn in sorted(files):
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, content_dir).replace(os.sep, "/")
            compress = zipfile.ZIP_STORED if rel.endswith((".so", ".zip")) else zipfile.ZIP_DEFLATED
            zi = zipfile.ZipInfo(rel, date_time=FIXED_DATE)
            zi.compress_type = compress
            zi.external_attr = 0o100644 << 16
            with open(full, "rb") as fh:
                zout.writestr(zi, fh.read())
PY

"$BUILD_TOOLS/zipalign" -f -p 4 "$STAGE/unsigned.apk" "$STAGE/aligned.apk"

# Isolate debug vs release signing keys so a debuggable APK can never overwrite a release APK
if [ "$MODE" = "debug" ]; then
  KEYSTORE="${PLYX_DEBUG_KEYSTORE:-$HOME/.config/plyx/plyx-debug.jks}"
  KEYSTORE_PASS="${PLYX_DEBUG_KEYSTORE_PASS:-plyxdebug}"
  KEY_ALIAS="${PLYX_DEBUG_KEY_ALIAS:-plyxdebug}"
  mkdir -p "$(dirname "$KEYSTORE")"
  if [ ! -f "$KEYSTORE" ]; then
    PLYX_SIGN_PASS="$KEYSTORE_PASS" keytool -genkeypair -v -keystore "$KEYSTORE" \
      -storepass:env PLYX_SIGN_PASS -keypass:env PLYX_SIGN_PASS -alias "$KEY_ALIAS" \
      -keyalg RSA -keysize 2048 -validity 10000 \
      -dname "CN=PLyx Debug, OU=VR, O=PLyx, C=CN"
  fi
else
  KEYSTORE="${PLYX_KEYSTORE:-$HOME/.config/plyx/plyx-release.jks}"
  KEYSTORE_PASS="${PLYX_KEYSTORE_PASS:-plyxrelease}"
  KEY_ALIAS="${PLYX_KEY_ALIAS:-plyx}"
  if [ "${CI:-}" = "true" ] && [ -z "${PLYX_KEYSTORE_PASS:-}" ]; then
    echo "ERROR: Refusing default release keystore password in CI (set PLYX_KEYSTORE_PASS)" >&2
    exit 1
  fi
  mkdir -p "$(dirname "$KEYSTORE")"
  if [ ! -f "$KEYSTORE" ]; then
    if [ "${PLYX_ALLOW_AUTOGEN_KEYSTORE:-0}" = "1" ]; then
      PLYX_SIGN_PASS="$KEYSTORE_PASS" keytool -genkeypair -v -keystore "$KEYSTORE" \
        -storepass:env PLYX_SIGN_PASS -keypass:env PLYX_SIGN_PASS -alias "$KEY_ALIAS" \
        -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=PLyx, OU=VR, O=PLyx, C=CN"
    else
      echo "ERROR: Release keystore not found at $KEYSTORE (refusing silent key rotation; set PLYX_KEYSTORE or PLYX_ALLOW_AUTOGEN_KEYSTORE=1)" >&2
      exit 1
    fi
  fi
fi

# Pass keystore credentials via env var (never visible in process argv); v2+v3 only for minSdk 29
PLYX_SIGN_PASS="$KEYSTORE_PASS" "$BUILD_TOOLS/apksigner" sign \
  --v1-signing-enabled false --v2-signing-enabled true --v3-signing-enabled true \
  --ks "$KEYSTORE" --ks-pass env:PLYX_SIGN_PASS --key-pass env:PLYX_SIGN_PASS --ks-key-alias "$KEY_ALIAS" \
  --out "$APK_OUT" "$STAGE/aligned.apk"

VERIFY_OUT="$("$BUILD_TOOLS/apksigner" verify --verbose --print-certs "$APK_OUT")"
echo "$VERIFY_OUT"
if [ "$MODE" = "release" ] && [ -n "${PLYX_EXPECTED_CERT_SHA256:-}" ]; then
  if ! printf '%s\n' "$VERIFY_OUT" | grep -qi "SHA-256 digest: ${PLYX_EXPECTED_CERT_SHA256}"; then
    echo "ERROR: Release APK signing cert SHA-256 mismatch (expected $PLYX_EXPECTED_CERT_SHA256)" >&2
    exit 1
  fi
  echo "[APK] Release signer SHA-256 fingerprint verified: $PLYX_EXPECTED_CERT_SHA256"
fi

# Hard-verify versionName, versionCode, and android:debuggable via aapt2
python3 - "$BUILD_TOOLS/aapt2" "$APK_OUT" "$VER_NAME" "$VER_CODE" "$DEBUGGABLE_VAL" <<'PY'
import re, subprocess, sys

aapt2, apk, exp_vn, exp_vc, exp_dbg = sys.argv[1:]
badging = subprocess.check_output([aapt2, "dump", "badging", apk], text=True)
xmltree = subprocess.check_output([aapt2, "dump", "xmltree", apk, "--file", "AndroidManifest.xml"], text=True)

m_vc = re.search(r"versionCode='([^']+)'", badging)
m_vn = re.search(r"versionName='([^']+)'", badging)
got_vc = m_vc.group(1) if m_vc else None
got_vn = m_vn.group(1) if m_vn else None
if got_vc != exp_vc or got_vn != exp_vn:
    raise SystemExit(f"FAIL: version mismatch: got versionCode={got_vc} versionName={got_vn}, expected {exp_vc} / {exp_vn}")

has_badging_dbg = "application-debuggable" in badging
m_xml_dbg = re.search(
    r"(?:http://schemas\.android\.com/apk/res/android:|android:)debuggable(?:\(0x[0-9a-fA-F]+\))?=([^\s]+)",
    xmltree,
)
xml_dbg_val = m_xml_dbg.group(1) if m_xml_dbg else None

if exp_dbg == "false":
    if has_badging_dbg or (xml_dbg_val not in (None, "false", "0x0", "(type 0x12)0x0")):
        raise SystemExit(f"FAIL: Release APK must have android:debuggable=false/absent (badging_dbg={has_badging_dbg}, xml={xml_dbg_val})")
else:
    if not has_badging_dbg or (xml_dbg_val not in ("true", "0xffffffff", "(type 0x12)0xffffffff")):
        raise SystemExit(f"FAIL: Debug APK must have android:debuggable=true (badging_dbg={has_badging_dbg}, xml={xml_dbg_val})")

print(f"[APK] aapt2 manifest gate PASS: versionName='{got_vn}' versionCode='{got_vc}' debuggable={exp_dbg} (xml={xml_dbg_val}, badging_dbg={has_badging_dbg})")
PY

python3 "$ANDROID_ROOT/verify_launchpad_contract.py" "$APK_OUT" \
  --pkg org.plyx.runtime \
  --activity org.plyx.runtime.PicoHostActivity \
  --label "PLyx" \
  --json-out "$BUILD_DIR/launchpad_contract_${MODE}.json"

python3 "$ANDROID_ROOT/verify_apk_provenance.py" "$APK_OUT" "$BUILD_DIR/apk_provenance_${MODE}.json"

python3 "$REPO_ROOT/tools/qa/elf_audit.py" apkscan "$APK_OUT" > "$BUILD_DIR/elf_audit_${MODE}.json"
echo "[APK] elf_audit.py apkscan PASS -> $BUILD_DIR/elf_audit_${MODE}.json"

# Emit SHA-256 checksum sidecar
if command -v shasum >/dev/null 2>&1; then
  APK_HASH="$(shasum -a 256 "$APK_OUT" | awk '{print $1}')"
else
  APK_HASH="$(sha256sum "$APK_OUT" | awk '{print $1}')"
fi
printf '%s  %s\n' "$APK_HASH" "$APK_NAME" > "$APK_SHA_OUT"

echo "=== $APK_NAME BUILT & VERIFIED ==="
ls -lh "$APK_OUT" "$APK_SHA_OUT"
cat "$APK_SHA_OUT"
