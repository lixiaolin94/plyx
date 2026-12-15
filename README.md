<p align="center">
  <img src="docs/assets/plyx-banner.svg" alt="PLyx — Half-Life: Alyx for PICO Space Pro" width="100%">
</p>

# PLyx (`org.plyx.runtime`)

**Language / 语言**: **English** | [简体中文](README-CN.md)

![Version](https://img.shields.io/badge/version-v0.0.1--beta.1-orange)
![Hardware](https://img.shields.io/badge/hardware-PICO%20Space%20Pro%20ONLY-red)
![Host OS](https://img.shields.io/badge/host%20OS-macOS%20%7C%20Windows%20%7C%20Linux-blue)
![License](https://img.shields.io/badge/license-MIT%20%2B%20Upstream%20OSS-brightgreen)

**A clean-room, native ARM64 standalone runtime (`v0.0.1-beta.1`) for running a legal Steam copy of *Half-Life: Alyx* directly on PICO Space Pro** (Snapdragon 8 Elite Gen 5 / Adreno 840 / PICO OS 6) — no PC VR streaming required. PLyx pairs a custom dual-process Bionic/glibc host-platform bridge with pinned upstream open-source graphics and XR components (Mesa Turnip, `xrizer`, `gbe_fork`, Khronos OpenXR-SDK).

> [!IMPORTANT]
> **Strict Hardware Scope: PICO Space Pro (PICO OS 6) ONLY**  
> PLyx is engineered exclusively for **PICO Space Pro** (`SM8850P`, Adreno 840 with 18 MiB GMEM, dual Micro-OLED eye tracking, PICO OS 6 OpenXR). **No other VR headsets are supported** (including PICO 4 / 4 Ultra / Neo series, Meta Quest series, etc.).

> [!NOTE]
> **Legal, Copyright & Non-Affiliation Notice**  
> PLyx is an independent community open-source project and is **not affiliated with, endorsed by, or sponsored by Valve Corporation or PICO / ByteDance**. *Half-Life: Alyx*, *Source 2*, and *Steam* are registered trademarks of Valve Corporation.  
> PLyx provides the open-source runtime only (see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). **Neither this repository nor any release APK contains Valve game assets, textures, models, audio, maps, binaries, or copyrighted logos.** You must own *Half-Life: Alyx* (`AppID 546560`) on your personal Steam account and download your own ARM64 depots with official tools.  
> *About `gbe_fork` (LGPL-3.0)*: Because no native ARM64 Steam client exists on Android / PICO OS 6, PLyx bundles the open-source offline SteamAPI bridge `gbe_fork` solely to expose local single-player APIs and save storage to user-supplied legal assets. Pirated or unauthorized copies are not supported.

## Table of Contents

- [Highlights](#highlights)
- [Quick Start (macOS / Windows / Linux)](#quick-start-macos--windows--linux)
  - [Prerequisites: Enable Developer Mode & ADB on PICO Space Pro](#prerequisites-enable-developer-mode--adb-on-pico-space-pro)
  - [Step 1: Set Up `adb` and `DepotDownloader`](#step-1-set-up-adb-and-depotdownloader)
  - [Step 2: Download Your Legal Steam ARM64 Game Depots](#step-2-download-your-legal-steam-arm64-game-depots)
  - [Step 3: Push Game Assets to `/sdcard/PLyx/game/`](#step-3-push-game-assets-to-sdcardplyxgame)
  - [Step 4: Install PLyx Release APK & Grant Permissions](#step-4-install-plyx-release-apk--grant-permissions)
  - [Step 5: Controls, Debug Tuning & Troubleshooting FAQ](#step-5-controls-debug-tuning--troubleshooting-faq)
- [Architecture & Repository Layout](#architecture--repository-layout)
- [Building from Source](#building-from-source)
- [Roadmap](#roadmap)
- [Contributing, License & Acknowledgements](#contributing-license--acknowledgements)

---

## Highlights

- **Adreno 840 Eye-Tracked Foveated Rendering (ETFR) & Dynamic Super-Resolution**: Live `XR_EXT_eye_gaze_interaction` (`0.85 D` binocular vergence parallax + One-Euro deadband) driving custom Mesa Turnip `288×288` GMEM tiles (`TU_A8XX_FDM_OFFSET_EN=4`, `TU_FDM_MAX_FRAG_AREA=2` smooth `2×2` periphery) inside an **`84%` (`2176×2016`/eye)** `R8G8B8A8_SRGB` OpenXR swapchain (`0.688–1.000` / `1440×1344`–`2176×2016` dynamic scale × `2× MSAA` @ `72 Hz`) with hardware polyphase super-sampling (`QUALITY_SUPER_SAMPLING_BIT_FB`).
- **Host 2-MRT Pre-TAA Soft-AA, VR-TAA & Edge-Gated Foveal CAS**: Custom SPIR-V post-processing pass (`soft_aa.frag`) combining isolated firefly clamping, zero-extra-tap `[1 2 1]/16` peripheral de-blocking, 10-step dual-direction FXAA, 5-tap Catmull-Rom 3×3 rotational-homography YCoCg VR-TAA, and edge-gated Foveal CAS (`dark_toe 32/32` lossless sRGB).
- **4K `16×` Anisotropic Streaming & Mesa `ir3` NPC Eye Fix**: `2048 MB` 4K async texture pool with `16×` anisotropic filtering and `mip_bias=0.10`; custom Mesa patch [`02-ir3-ubo-indirect-robust-oob.patch`](runtime/turnip/patches/02-ir3-ubo-indirect-robust-oob.patch) preserves hardware `ldc` bounds checks on dynamic UBO loads to eliminate flashing NPC eyes.
- **Display-VSync Pose Clock & Low-Latency Dual-Process IPC**: `xrizer` `VsyncClock` tracks true OpenXR `predicted_display_time_ns` periods so NPC animations and lip-sync never slow down under GPU load; zero-copy `AHardwareBuffer` / DMA-BUF swapchain handoff, lock-free 48 kHz ALSA→AAudio audio ring, and `35 ms` rigid-body wrist angular velocity math for accurate Gravity Gloves throwing.
- **PICO Space Pro Controller & Launch Polish**: Active-profile-isolated `R3` weapon wheel (zero cross-profile collisions), shadowed Left `≡` Menu pause binding (unbinding Left `Y`), floor-preserving long-press PICO Home recenter, procedural pure-black `PLyx` 25 Hz breathing HUD with bilingual in-VR preflight error cards (`ERR:*`), and a 2-layer `#813010` 3D spatial `λ` icon.
- **Zero-Loss External Save Protection**: All saves live outside the APK in `/sdcard/PLyx/game/hlvr/save/` with atomic SHA-256 migration so uninstalling or upgrading PLyx never wipes progress.

---

## Quick Start (macOS / Windows / Linux)

Estimated setup time: **1–3 hours** to download ~68 GB of Steam depots (depends on internet speed) and **15–30 minutes** to push via USB 3.0. Works on **macOS (Apple Silicon / Intel)**, **Windows (PowerShell x64 / ARM64)**, and **Linux (x64 / ARM64)**.

> **Storage Requirements**: At least **80 GB** free on your computer and **75 GB** free on PICO Space Pro internal storage (check via `adb shell df -h /sdcard`).

### Prerequisites: Enable Developer Mode & ADB on PICO Space Pro

1. Put on **PICO Space Pro**, open **Settings → General → About**, and tap **Software Version** 7 times to unlock **Developer Options**.
2. Go back to **Settings → Developer Options** and enable **USB Debugging**.
3. Connect the headset to your computer with a **USB 3.0 cable**, put on the headset, check **Always allow**, and tap **Allow USB debugging**.

> **Wireless ADB Tip (for fast APK updates after pushing the 68 GB assets over USB)**:  
> While connected via USB, run `adb tcpip 5555`, find the headset IP via `adb shell ip -f inet addr show wlan0`, unplug USB, and run `adb connect <HEADSET_IP>:5555` (switch back with `adb usb`; never enable wireless ADB on public Wi-Fi). *Always use USB 3.0 for the initial 68 GB asset transfer.*

---

### Step 1: Set Up `adb` and `DepotDownloader`

Expand the instructions for your host OS (pinned to official `DepotDownloader_3.4.0`, auto-detecting CPU architecture):

<details open>
<summary><strong>macOS (Apple Silicon / Intel)</strong></summary>

```bash
# 1) Install official Android Platform Tools (adb)
brew install --cask android-platform-tools

# 2) Install official DepotDownloader (auto-detects arm64 / x64)
mkdir -p ~/.local/bin
DD_ARCH=$([ "$(uname -m)" = "arm64" ] && echo "arm64" || echo "x64")
DD_TMP="$(mktemp -d)"
curl -fL "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-macos-${DD_ARCH}.zip" -o "$DD_TMP/dd.zip"
unzip -o "$DD_TMP/dd.zip" -d "$DD_TMP"
install -m 755 "$DD_TMP/DepotDownloader" ~/.local/bin/DepotDownloader
rm -rf "$DD_TMP"
export PATH="$HOME/.local/bin:$PATH"

# Verify
adb version
DepotDownloader --version
```

</details>

<details>
<summary><strong>Windows (PowerShell)</strong></summary>

Open **Windows Terminal / PowerShell** (no Administrator privileges required):

```powershell
# 1) Install official adb (Android Platform Tools) via winget
winget install --id Google.PlatformTools -e

# 2) Download official DepotDownloader (auto-detects x64 / ARM64)
$ddDir = "$env:USERPROFILE\Tools\DepotDownloader"
$ddArch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "x64" }
New-Item -ItemType Directory -Force -Path $ddDir | Out-Null
Invoke-WebRequest -UseBasicParsing `
  -Uri "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-windows-$ddArch.zip" `
  -OutFile "$ddDir\DepotDownloader.zip"
Expand-Archive -Path "$ddDir\DepotDownloader.zip" -DestinationPath $ddDir -Force

# Add tools to current PowerShell session PATH (reopen PowerShell if adb is still not found)
$env:PATH = "$ddDir;$env:LOCALAPPDATA\Microsoft\WinGet\Links;$env:PATH"

# Verify
adb version
DepotDownloader.exe --version
```

</details>

<details>
<summary><strong>Linux (x64 / ARM64)</strong></summary>

> **Note**: Some distro `adb` packages ship older 29.x builds lacking `--no-incremental`. Install Google's latest official `platform-tools` (`>= 34.x`) directly:

```bash
# 1) Ensure curl & unzip are installed, then fetch official platform-tools (adb >= 34.x)
mkdir -p ~/.local/bin ~/.local/share
PT_TMP="$(mktemp -d)"
curl -fL "https://dl.google.com/android/repository/platform-tools-latest-linux.zip" -o "$PT_TMP/pt.zip"
unzip -o "$PT_TMP/pt.zip" -d "$HOME/.local/share/"
rm -rf "$PT_TMP"

# 2) Download official DepotDownloader (auto-detects x64 / arm64)
DD_ARCH=$([ "$(uname -m)" = "aarch64" ] && echo "arm64" || echo "x64")
DD_TMP="$(mktemp -d)"
curl -fL "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-linux-${DD_ARCH}.zip" -o "$DD_TMP/dd.zip"
unzip -o "$DD_TMP/dd.zip" -d "$DD_TMP"
install -m 755 "$DD_TMP/DepotDownloader" ~/.local/bin/DepotDownloader
rm -rf "$DD_TMP"

export PATH="$HOME/.local/share/platform-tools:$HOME/.local/bin:$PATH"

# Verify (adb >= 34.x)
adb version
DepotDownloader --version
```

> **Linux USB permissions (`no permissions` in `adb devices`)**: Check the 4-hex-digit vendor ID with `lsusb` (typically `2d40` for PICO), add a udev rule, and replug:  
> `echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="2d40", MODE="0666", GROUP="plugdev"' | sudo tee /etc/udev/rules.d/51-android.rules && sudo udevadm control --reload-rules && sudo udevadm trigger`

</details>

---

### Step 2: Download Your Legal Steam ARM64 Game Depots

Valve ships official native Linux ARM64 depots for *Half-Life: Alyx* (`AppID 546560`). To ensure full compatibility with `v0.0.1-beta.1`, the commands below pin the verified **Manifest IDs** (run these **outside** the PLyx git repo on a drive with `>= 80 GB` free):

- **Depot `546561`** (Manifest `8549600223822564366`): Shared game assets (maps, VPKs, audio, English / Simplified Chinese / Traditional Chinese UI & subtitles, ~68 GB)
- **Depot `546564`** (Manifest `6315778923541000898`): Native Linux ARM64 `hlvr` executable & Source 2 libraries (`game/bin/linuxsteamrtarm64/`, `game/hlvr/bin/linuxsteamrtarm64/`)

You will be prompted for your Steam password and Steam Guard code (add `-qr` for mobile QR login; omit `-remember-password` on shared machines). Files download into `./hlvr-arm64/game/`.

**macOS / Linux:**

```bash
# Replace YOUR_STEAM_USER with your Steam username (outside the PLyx repository)
DepotDownloader -app 546560 -depot 546561 -manifest 8549600223822564366 \
  -username YOUR_STEAM_USER -remember-password -dir ./hlvr-arm64

DepotDownloader -app 546560 -depot 546564 -manifest 6315778923541000898 \
  -username YOUR_STEAM_USER -remember-password -dir ./hlvr-arm64
```

**Windows (PowerShell):**

```powershell
# Replace YOUR_STEAM_USER with your Steam username (change .\hlvr-arm64 to a drive with >= 80 GB free)
DepotDownloader.exe -app 546560 -depot 546561 -manifest 8549600223822564366 `
  -username YOUR_STEAM_USER -remember-password -dir .\hlvr-arm64

DepotDownloader.exe -app 546560 -depot 546564 -manifest 6315778923541000898 `
  -username YOUR_STEAM_USER -remember-password -dir .\hlvr-arm64
```

> **Language Auto-Detection**: English, Simplified Chinese, and Traditional Chinese text and closed captions are bundled in Depot `546561`. PLyx automatically matches your PICO Space Pro system language (`english` / `schinese` / `tchinese`) on launch.

---

### Step 3: Push Game Assets to `/sdcard/PLyx/game/`

Push `./hlvr-arm64/game` to the parent folder `/sdcard/PLyx/` over **USB 3.0** (identical layout on initial and overwrite pushes — no nested `game/game/` folder):

**macOS / Linux:**

```bash
adb devices
adb shell df -h /sdcard

adb shell mkdir -p /sdcard/PLyx
adb push ./hlvr-arm64/game /sdcard/PLyx/

# Verify key files exist
adb shell ls -la /sdcard/PLyx/game /sdcard/PLyx/game/hlvr/gameinfo.gi /sdcard/PLyx/game/bin/linuxsteamrtarm64/hlvr
```

**Windows (PowerShell):**

```powershell
adb devices
adb shell df -h /sdcard

adb shell mkdir -p /sdcard/PLyx
adb push .\hlvr-arm64\game /sdcard/PLyx/

# Verify key files exist
adb shell ls -la /sdcard/PLyx/game /sdcard/PLyx/game/hlvr/gameinfo.gi /sdcard/PLyx/game/bin/linuxsteamrtarm64/hlvr
```

Expected on-device layout:

```text
/sdcard/PLyx/game/
├── bin/
│   └── linuxsteamrtarm64/       # Valve ARM64 hlvr executable & Source 2 core libs
├── core/                        # Source 2 core assets & shaders
├── hlvr/
│   ├── bin/linuxsteamrtarm64/   # hlvr game libraries
│   ├── gameinfo.gi              # Required game manifest
│   ├── pak01_*.vpk              # Game VPK archives
│   └── save/                    # External save directory (preserved across APK upgrades)
└── hlvr.sh
```

> **Save Backup**: All saves stay in `/sdcard/PLyx/game/hlvr/save/`. Pull a local backup anytime with `adb pull /sdcard/PLyx/game/hlvr/save ./my-alyx-saves`.

---

### Step 4: Install PLyx Release APK & Grant Permissions

Download **`PLyx-0.0.1-beta.1-release.apk`** from **GitHub Releases** (which also hosts the per-version release changelog; 100% open-source, zero Valve binaries, `android:debuggable="false"`, staging your ARM64 libraries from `/sdcard/PLyx/game/` on first launch) or build it locally into `build/dist/PLyx-0.0.1-beta.1-release.apk`, then run (works on macOS, Windows PowerShell, and Linux):

```bash
# 0) Confirm PLyx / hlvr is not currently running (empty output = safe to install)
adb shell "pidof org.plyx.runtime hlvr || true"

# 1) Install APK (--no-incremental avoids stale .idsig incremental install failures)
adb install -r --no-incremental PLyx-0.0.1-beta.1-release.apk

# 2) Grant eye tracking, hand tracking, audio, and external storage permissions
adb shell pm grant org.plyx.runtime com.picovr.permission.EYE_TRACKING
adb shell pm grant org.plyx.runtime com.picovr.permission.HAND_TRACKING
adb shell pm grant org.plyx.runtime android.permission.RECORD_AUDIO
adb shell pm grant org.plyx.runtime android.permission.READ_EXTERNAL_STORAGE
adb shell pm grant org.plyx.runtime android.permission.WRITE_EXTERNAL_STORAGE
adb shell appops set org.plyx.runtime MANAGE_EXTERNAL_STORAGE allow
```

**Launch**: Put on PICO Space Pro, open the system **Library**, find **`PLyx`** (with its `#813010` rust-red 3D spatial `λ` icon), and launch directly.

---

### Step 5: Controls, Debug Tuning & Troubleshooting FAQ

#### Controller Quick Reference (Default Right-Hand Dominant)

See [docs/CONTROLLER_BINDINGS.md](docs/CONTROLLER_BINDINGS.md) for the full 45-action audit and hysteresis thresholds:

| Action | PICO Space Pro Input | Notes |
|---|---|---|
| **Pause / Main Menu** | **Left `≡` Menu button** | Shadow-remapped from Left `Y` to eliminate accidental pauses |
| **Move / Teleport** | **Left Thumbstick** | Full 360° including 45° diagonals; hold to aim arc, rotate to orient, release to teleport |
| **Crouch / Stand Height** | **Left Thumbstick Click (`L3`)** | Quick standing/crouch toggle (with in-game accessibility option enabled) |
| **Off-Hand Item Action** | **Left `X` button** | Inject Health Pen, arm Grenade / Xen Grenade, toggle laser sight |
| **Weapon Wheel** | **Hold Right Thumbstick Click (`R3`)** | Press and hold `R3` to open radial wheel, aim wrist, release to equip |
| **Fire / Grab / Gravity Gloves** | **Triggers & Grips** | Right trigger fires; either trigger/grip grabs objects and locks Gravity Gloves for wrist-flick pull |
| **Eject Clip / Open Chamber** | **Right `A` button** | Eject pistol/SMG mag, break open shotgun chamber, or arm main-hand grenade/pen |
| **Reload / Slide / Alt-Fire** | **Right `B` button** | Release slide, alt-fire; **double-tap `B`** toggles burst fire |
| **Recenter View** | **Long-press Right PICO Home** | Native floor-preserving horizontal recenter (`Y = 0` unchanged) |

#### Optional Debug Tuning (Local Debug APK)

The shipping preset targets **`84%` (`2176×2016`) `R8G8B8A8_SRGB` with `0.688–1.000` (`1440×1344`–`2176×2016`) dynamic super-resolution × `2× MSAA` + `2×2` ETFR + Host Pre-TAA Soft-AA/VR-TAA/Foveal CAS @ `72 Hz`**. Release APKs build with `android:debuggable="false"`; to experiment with runtime overrides via `run-as org.plyx.runtime`, build a local debug APK (`./build.sh debug`):

```bash
# Example: tune Foveal CAS strength (0.0..1.0, default 0.25) or disable host soft-AA (0/1/2)
adb shell "run-as org.plyx.runtime sh -c 'printf 0.30 > files/cas_strength'"

# Restore shipping defaults
adb shell "run-as org.plyx.runtime rm -f files/cas_strength files/soft_aa_mode files/render_percent"
```

#### Troubleshooting & Preflight Error Cards

PLyx validates permissions and depots before starting Source 2 and renders bilingual in-VR error cards when setup is incomplete:

- **`ERR:NO_STORAGE_PERMISSION`**: Re-run the `pm grant` and `appops set org.plyx.runtime MANAGE_EXTERNAL_STORAGE allow` commands from Step 4.
- **`ERR:MISSING_GAME_DIR` / `ERR:INCOMPLETE_GAME_ASSETS`**: Run `adb shell ls /sdcard/PLyx/game/hlvr/gameinfo.gi /sdcard/PLyx/game/hlvr/pak01_dir.vpk` and verify there is no accidental `/sdcard/PLyx/game/game/` nesting.
- **`ERR:MISSING_ARM64_BINARIES`**: Depot `546564` was not downloaded or pushed; re-run Step 2 (Depot `546564`) and Step 3.
- **Eye-tracked foveation stays centered**: Calibrate eye tracking in PICO system settings and verify `com.picovr.permission.EYE_TRACKING` is granted.
- **Slow initial map load**: First run compiles and caches Vulkan shaders/pipelines into app-private storage; subsequent loads are much faster.
- **App missing from PICO Library**: Ensure you installed with `adb install -r --no-incremental` without errors and verify `adb shell pm path org.plyx.runtime`.

---

## Architecture & Repository Layout

PLyx cleanly isolates the Android Bionic OpenXR host from the ARM64 glibc Source 2 guest across an `AF_UNIX` + shared-memory IPC boundary (full technical details in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)):

```text
┌─────────────────── Host Process (Android / Bionic APK) ────────────────────┐
│ org.plyx.runtime/.PicoHostActivity ("PLyx") | #813010 3D Spatial Icon      │
│ Khronos OpenXR Loader + PICO Runtime | VkCompositor (2-MRT Soft-AA/TAA/CAS)│
│ XrSessionHost: 2176x2016 sRGB, 6DoF/Actions/0.85D Eye Gaze -> SHM          │
│ Procedural 25 Hz Breathing HUD & ERR:* Cards (en/zh) | Audio -> AAudio     │
└────────▲────────── AF_UNIX (SCM_RIGHTS fd, sync_file) + SHM ───────────────┘
         │
┌────────┴───────── Guest Process (ARM64 glibc via ld-linux) ────────────────┐
│ User-supplied unmodified Valve hlvr + 70+ Source 2 libs (staged on 1st run)│
│ runtime/steam:    libsteam_api.so    -> gbe_fork (offline AppID 546560)    │
│ runtime/turnip:   libvulkan_freedreno -> Self-built Mesa Turnip (A840 ETFR)│
│ runtime/platform: libpico_exec.so    -> Static PIE seccomp/SIGSYS loader   │
│                   libpico_platform.so -> KGSL / SDL2 / 4-Worker async pipes│
│ android/audio:    libasound.so.2     -> Lock-free ALSA -> AAudio SHM bridge│
│ runtime/openvr:   xrizer vrclient.so -> OpenVR -> Remote OpenXR + VsyncClk │
└────────────────────────────────────────────────────────────────────────────┘
```

| Path | Responsibility |
|---|---|
| `VERSION` | Single version source of truth (`0.0.1-beta.1` / `versionCode=1`), synced by linter |
| `build.sh` | Top-level build entrypoint (`./build.sh release` / `debug` / `runtime`) |
| `android/` | Bionic OpenXR host (`org.plyx.runtime`), SPIR-V soft-AA/VR-TAA/CAS shaders, IPC/pose math, ALSA→AAudio bridge, `run_plyx.sh` launcher, 3D icon, unit tests & packaging gates |
| `runtime/steam/` | Offline single-player `gbe_fork` (`libsteam_api.so`, AppID `546560`) recipe & ABI verifier |
| `runtime/turnip/` | Upstream Mesa Turnip (Adreno 840 ETFR + `ir3` OOB UBO fix) patches, build & verifier |
| `runtime/platform/` | Clean-room `libpico_exec.so` (static PIE `SIGSYS` loader) & `libpico_platform.so` |
| `runtime/openvr/` | `xrizer` OpenVR→OpenXR driver (`vrclient.so`) IPC backend patch & vtable verifier |
| `tools/` | 12-rule repo linter (`lint_repo.py` + `test_lint_repo.py`), safe installer (`install_apk_safe.sh`), launchpad check, GitHub Release publisher, and `tools/qa/` visual shimmer/MTF suite |
| `docs/` | [Architecture](docs/ARCHITECTURE.md) · [Building](docs/BUILDING.md) · [Controller Bindings](docs/CONTROLLER_BINDINGS.md) · [Adreno 840 Notes](docs/ADRENO840_NOTES.md) · [Roadmap](docs/ROADMAP.md) |

---

## Building from Source

Source builds support **macOS** and **Linux** (use **WSL2** on Windows) and require **zero Valve game binaries (`HLVR_ROOT` is not needed)**. See [docs/BUILDING.md](docs/BUILDING.md) for toolchain versions, `.env.local`, and release publishing:

```bash
# 1) Optional: copy local environment template (gitignored)
cp .env.example .env.local

# 2) Run 12-rule dual-state repository linter (offline, no headset required)
python3 tools/test_lint_repo.py

# 3) Build 100% Valve-free Release APK -> build/dist/PLyx-0.0.1-beta.1-release.apk
./build.sh release

# Optional: build local Debug APK (android:debuggable="true")
./build.sh debug
```

> **Safe Device Install**: Prefer [tools/install_apk_safe.sh](tools/install_apk_safe.sh) when updating a live headset — it refuses to overwrite a running game, verifies `/sdcard/PLyx/game/hlvr/save/` SHA-256 integrity before/after, and checks PICO Library indexing.

---

## Roadmap

Full hardware capability matrix and engineering constraints are tracked in [docs/ROADMAP.md](docs/ROADMAP.md):

- **P0 (Current Beta)**: `84%` (`2176×2016`) dynamic super-resolution + `2×2` ETFR + Host Pre-TAA Soft-AA/VR-TAA/Foveal CAS + 4K `16×` aniso + VSync display clock + preflight error HUD; next hardware step is fixing Adreno 840 `mode=5` hardware bin scaling (`tu_cmd_buffer.cc`) to restore full-screen LRZ.
- **P1 (90 Hz High-Refresh Preset)**: Paired restart-only `90 Hz` preset (`vr_target_fps`, `wake_lead_ms`, and resolution ladder).
- **P2 (Minimal Pre-Launch Settings & Power Guard)**: Zero in-game button hijacking; subtle launch-screen `⚙ Settings` corner entry + low-battery guard.
- **P3 (Eye-Assisted Gravity Gloves)**: Off-hand-only (`!dominant_hand`) `<= 8°` bounded `grip_pose` gaze assist.
- **P4 (Wideband Linear Haptics)**: 4-slot haptic ring queue wired to PICO's `XR_EXT_haptic_parametric`.
- **P5 (Experimental Hand-Tracking Sandbox)**: Opt-in `XR_EXT_hand_tracking` + `XR_EXT_hand_interaction` mode with automatic controller takeover.

---

## Contributing, License & Acknowledgements

PRs targeting PICO Space Pro performance, Adreno 840 Turnip driver fixes, OpenXR extensions, and documentation are welcome. Ensure `python3 tools/test_lint_repo.py` and `./build.sh release` pass before opening a PR.

PLyx's original host, platform, and tooling code is licensed under the **[MIT License](LICENSE)**. Bundled upstream open-source projects retain their respective licenses and corresponding-source obligations; see **[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)**. Special thanks to upstream projects and early community pioneers:

- **[xrizer](https://github.com/Supreeeme/xrizer)** — Open-source Rust OpenVR → OpenXR compatibility layer
- **[Mesa Turnip](https://gitlab.freedesktop.org/mesa/mesa)** — Open-source Vulkan driver for Qualcomm Adreno GPUs
- **[gbe_fork](https://github.com/Detanup01/gbe_fork)** — Open-source offline single-player SteamAPI implementation
- **[Khronos OpenXR-SDK](https://github.com/KhronosGroup/OpenXR-SDK)** — Open-source OpenXR Loader and specification headers
- **Community Pioneers** — Acknowledgement to early explorers including **Qualyx**, who first demonstrated the feasibility of running Valve's native ARM64 *Half-Life: Alyx* directly on standalone Snapdragon XR headsets.
