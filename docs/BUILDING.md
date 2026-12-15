# Building PLyx from Source

PLyx builds reproducibly on **macOS (Apple Silicon / Intel)** and **Linux (x86_64)** hosts with zero `.git` hard-dependencies and **zero Valve proprietary binaries required** (`HLVR_ROOT` is not needed to build Release or Debug APKs).

---

## 1. Prerequisites

| Tool | Recommended Version | Used By |
|---|---|---|
| **Android SDK & Build-Tools** | Platform `android-34`, Build-Tools `35.0.0` | `android/build_apk.sh` (`aapt2`, `d8`, `zipalign`, `apksigner`) |
| **Android NDK** | `r29` (`29.0.14206865`) | `runtime/platform`, `android` (CMake + Ninja), `llvm-readelf` / `llvm-strip` |
| **JDK** | OpenJDK `21` | `PicoHostActivity.java` (`javac --release 17`) |
| **Zig** | `0.13+` / `0.14+` | Cross-compiling `aarch64-linux-gnu.2.38` glibc binaries & `runtime/openvr` linker |
| **Rust (`cargo`)** | Stable + `aarch64-unknown-linux-gnu` target | `runtime/openvr` (`vrclient.so`) |
| **Python 3** | `3.10+` | Packager, offline contract/provenance verifiers, `tools/lint_repo.py` |
| **CMake, Ninja & Meson** | CMake `3.22+`, Ninja, Meson (`third_party/.venv-mesa`) | `runtime/steam`, `runtime/turnip`, `android` |

---

## 2. Version Policy (`VERSION`)

Root [`VERSION`](../VERSION) is the single source of truth:

```ini
VERSION_NAME=0.0.1-beta.1
VERSION_CODE=1
```

- `VERSION` remains locked across internal development iterations until an explicit release bump (e.g., `0.0.1-beta.2`, `VERSION_CODE=2`).
- `tools/lint_repo.py` mechanically verifies exact equality across `VERSION`, `android/app/src/main/AndroidManifest.xml`, `android/app/build.gradle.kts`, and `android/build_apk.sh`.

---

## 3. Local Environment (`.env.local`)

Copy `.env.example` to `.env.local` (gitignored) to override local SDK/device paths:

```bash
cp .env.example .env.local
```

```bash
ADB_SERIAL=<headset-ip>:5555           # Optional; auto-detected if one adb device is attached
ANDROID_HOME=/path/to/Android/sdk      # Optional; defaults to ~/Library/Android/sdk or ~/Android/Sdk
ANDROID_NDK_HOME=$ANDROID_HOME/ndk/29.0.14206865
# HLVR_ROOT=/path/to/hlvr-arm64        # Optional (not required for APK builds; only for Valve ELF cross-checks)
```

---

## 4. Build Commands (`./build.sh`)

```bash
# 100% Valve-free Release APK (android:debuggable="false") -> build/dist/PLyx-<VERSION>-release.apk (+ .sha256)
./build.sh release

# Debug QA APK (android:debuggable="true", supports adb run-as) -> build/dist/PLyx-<VERSION>-debug.apk (+ .sha256)
./build.sh debug

# Rebuild all 4 runtime modules (steam -> turnip -> platform -> openvr) into build/runtime/<module>/
./build.sh runtime
```

Individual runtime modules can be built directly via `bash runtime/{steam,turnip,platform,openvr}/build.sh` (all outputs and verification JSONs write under gitignored `build/runtime/`). See `android/build_apk.sh` for the 6-stage APK pipeline and mandatory offline gates.

---

## 5. Offline Lint & On-Device Verification

Offline (no headset required):

```bash
python3 tools/lint_repo.py                                           # 12-rule hygiene linter
python3 tools/test_lint_repo.py                                      # Dual-state proof (clean + negative fixtures)
python3 tools/qa/test_visual_shimmer_mtf.py                          # Visual shimmer/MTF analyzer unit tests
python3 tools/qa/elf_audit.py apkscan build/dist/PLyx-0.0.1-beta.1-release.apk
```

On-device (PICO Space Pro over USB or wireless ADB):

```bash
bash tools/install_apk_safe.sh build/dist/PLyx-0.0.1-beta.1-release.apk   # Safe install + save SHA-256 + Library check
bash tools/verify_device_launchpad.sh                                      # Library indexing & 3D icon check
bash tools/qa/run_alyx_full_suite.sh --mode phase1 --pure-defaults         # Sandboxed QA suite (Debug APK)
bash tools/qa/run_alyx_full_suite.sh --mode suite --pure-defaults
```

---

## 6. CI & Publishing Releases (`tools/publish_release.sh`)

- **GitHub Actions CI (`.github/workflows/ci.yml`)**: Runs offline hygiene linting (`tools/test_lint_repo.py`), C11 unit tests (`test_ipc_host_sim`, `test_pose_math`, `test_alsa_bridge`), shell staging/save tests, and Python visual-QA tests in ~25 seconds on every push/PR.
- **Release Builds (Local Sign-Off → GitHub Releases)**: Because Release APKs depend on ~2.5 GB of pinned cross-toolchains (NDK r29, Rust, Zig, Mesa Turnip, Ubuntu arm64 sysroot) and require physical PICO Space Pro sign-off, build locally (~15 s incremental) and publish via `tools/publish_release.sh`.
- **Canonical Changelog**: **GitHub Releases** serves as the single source of truth for per-version release notes (auto-generated from Conventional Commits by `tools/publish_release.sh` and directly consumable by GitHub Pages via the Releases API — no duplicate `CHANGELOG.md` is kept in git).

```bash
# Dry-run all 5 release gates + preview auto-generated changelog notes
bash tools/publish_release.sh --dry-run

# Rebuild + verify + publish v<VERSION_NAME> to GitHub Releases (requires authenticated `gh`)
bash tools/publish_release.sh --build --publish
```

