# Building PLyx from Source

PLyx builds reproducibly on **macOS (Apple Silicon / Intel)** and **Linux (x86_64)** hosts with zero `.git` hard-dependencies in the PLyx tree and **zero Valve proprietary binaries required** (`HLVR_ROOT` is NOT needed to build the distributable Release APK).

---

## 1. Prerequisites

| Tool | Recommended Version | Used By |
|---|---|---|
| **Android SDK & Build-Tools** | Platform `android-34`, Build-Tools `35.0.0` | `android/build_apk.sh` (`aapt2`, `d8`, `zipalign`, `apksigner`) |
| **Android NDK** | `r29` (`29.0.14206865`) | `runtime/platform`, `android` (CMake + Ninja), `llvm-readelf` / `llvm-strip` |
| **JDK** | OpenJDK `21` | `PicoHostActivity.java` (`javac --release 17`) |
| **Zig** | `0.13+` / `0.14+` | Cross-compiling `aarch64-linux-gnu.2.38` glibc binaries (`runtime/{steam,turnip,platform}`, ALSA bridge, `runtime/openvr` linker) |
| **Rust (`cargo`)** | Stable + `aarch64-unknown-linux-gnu` target | `runtime/openvr` (`vrclient.so`) |
| **Python 3** | `3.10+` | Packager, offline contract/provenance verifiers, `tools/lint_repo.py` |
| **CMake & Ninja & Meson** | CMake `3.22+`, Ninja, Meson (venv in `third_party/.venv-mesa`) | `runtime/steam`, `runtime/turnip`, `android` |

---

## 2. Version Policy (`VERSION`)

PLyx pins its version in the root [`VERSION`](../VERSION) file:

```ini
VERSION_NAME=0.0.1-beta.1
VERSION_CODE=1
```

- **Fixed across dev iterations**: `VERSION` stays fixed at `0.0.1-beta.1` (`versionCode=1`) across internal development and bug-fix iterations until an explicit release bump (e.g., `0.0.1-beta.2`, `versionCode=2`).
- **Mechanically synced**: `tools/lint_repo.py` enforces exact equality across `VERSION`, `android/app/src/main/AndroidManifest.xml`, `android/app/build.gradle.kts`, and `android/build_apk.sh` (which sources `VERSION` directly).

---

## 3. Local Environment Configuration (`.env.local`)

Optionally copy `.env.example` to `.env.local` (gitignored) so build, verify, and QA scripts resolve custom local paths automatically:

```bash
cp .env.example .env.local
```

Supported variables in `.env.local` (or exported in your shell):

```bash
ADB_SERIAL=<headset-ip>:5555           # Optional; auto-detected when exactly one adb device is connected
ANDROID_HOME=/path/to/Android/sdk      # Optional; defaults to ~/Library/Android/sdk or ~/Android/Sdk
ANDROID_NDK_HOME=$ANDROID_HOME/ndk/29.0.14206865
# HLVR_ROOT=/path/to/hlvr-arm64        # Optional (NOT required to build Release/Debug APKs; only used for optional Valve ELF cross-checks)
```

---

## 4. Top-Level Build Entrypoint (`./build.sh`)

```bash
# 100% Valve-free Release APK (android:debuggable="false")
# Output: build/dist/PLyx-0.0.1-beta.1-release.apk (+ .sha256)
./build.sh
./build.sh release

# Debug QA APK (android:debuggable="true", supports adb run-as)
# Output: build/dist/PLyx-0.0.1-beta.1-debug.apk (+ .sha256)
./build.sh debug

# Rebuild all 4 runtime components in order (steam -> turnip -> platform -> openvr)
./build.sh runtime

# Print usage
./build.sh --help
```

`android/build_apk.sh` runs **6 stages** with blocking offline gates:
1. `python3 tools/lint_repo.py` (12 mechanical hygiene rules) + `test_ipc_host_sim` + `test_pose_math` + `android/tests/test_save_migration.sh` + `android/tests/test_valve_bin_sync.sh`.
2. Clean-room ALSA→AAudio bridge (`build/android/libasound.so.2`) + `verify_alsa_bridge.py`.
3. Khronos OpenXR Loader + Bionic `libpico_xr_host.so` (NDK r29).
4. Clean-room Ubuntu 24.04 arm64 runtime + programmatic seccomp `libc.so.6` patcher + `valve_symlinks.json` (metadata only, zero Valve binaries) + `--verify`.
5. Staged `AndroidManifest.xml` (`android:debuggable="false"` for release, `"true"` for debug) + `aapt2`, `javac`, `d8`.
6. `zipalign`, `apksigner sign` & `verify`, `aapt2` version & `debuggable` gate, `verify_launchpad_contract.py`, `verify_apk_provenance.py` (asserting 0 Valve binaries), `tools/qa/elf_audit.py apkscan`, and `.sha256` sidecar generation.

---

## 5. Rebuilding Individual Runtime Modules

Each runtime module writes artifacts and verification JSONs exclusively under gitignored `build/runtime/<module>/`:

```bash
# Offline SteamAPI (gbe_fork) -> build/runtime/steam/
bash runtime/steam/build.sh

# Mesa Turnip (Adreno 840 ETFR + LRZ + ir3 UBO fix) -> build/runtime/turnip/turnip-s2/
# Renders gitignored runtime/turnip/*.local.ini from *.ini.in templates automatically.
bash runtime/turnip/build.sh
python3 runtime/turnip/verify_turnip.py

# Platform & seccomp exec layer (libpico_exec.so + libpico_platform.so) -> build/runtime/platform/
bash runtime/platform/build.sh

# OpenVR -> OpenXR driver (xrizer vrclient.so) -> build/runtime/openvr/
bash runtime/openvr/build.sh
python3 runtime/openvr/verify_vrclient.py
```

---

## 6. Offline Lint & Verification Suite

Run anytime without a headset attached:

```bash
# 12-rule mechanical repository linter
python3 tools/lint_repo.py

# Dual-state proof (clean repo 12/12 PASS + 12 isolated negative fixtures 12/12 CAUGHT)
python3 tools/test_lint_repo.py

# Independent ELF provenance scan on a built APK
python3 tools/qa/elf_audit.py apkscan build/dist/PLyx-0.0.1-beta.1-release.apk
```

On-device verification (requires PICO Space Pro over USB or wireless ADB):

```bash
# Safe install with live-gameplay guard, save SHA-256 verification & 资源库 check
bash tools/install_apk_safe.sh build/dist/PLyx-0.0.1-beta.1-release.apk

# Verify PICO OS 6 资源库 indexing & 2-layer 3D spatial icon (never interrupts live gameplay)
bash tools/verify_device_launchpad.sh

# Automated QA suite (sandboxed saves + SHA-256 zero-loss integrity check; requires Debug APK for run-as)
bash tools/qa/run_alyx_full_suite.sh --mode phase1 --pure-defaults
bash tools/qa/run_alyx_full_suite.sh --mode suite --pure-defaults
```
