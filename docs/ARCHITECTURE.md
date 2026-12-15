# PLyx Architecture (`org.plyx.runtime`)

**Target Hardware**: **PICO Space Pro** (`SM8850P`, Qualcomm Oryon ARMv9.2-A, Adreno 840 GPU, 16 GB RAM, PICO OS 6).  
**Design Principle**: 100% clean-room, open-source dual-process runtime with **zero binary patching** of Valve's ARM64 Linux *Half-Life: Alyx* binaries (Build `26446291`).

---

## 1. Dual-Process Bionic / glibc Isolation

PICO OS 6's OpenXR runtime and vendor Vulkan driver (`vulkan.adreno.so`) link against **Android Bionic**, whereas Valve's official ARM64 Linux `hlvr` and 70+ Source 2 libraries link against **ARM64 glibc** (`TPIDR_EL0` TLS layout, `pthread_mutex_t`, `sigset_t`, and C++ ABI are incompatible). PLyx isolates them across an `AF_UNIX` + shared-memory IPC boundary:

```text
┌─────────────────── Host Process (Android / Bionic APK) ────────────────────┐
│ org.plyx.runtime/.PicoHostActivity ("PLyx") | #813010 3D Icon              │
│ Khronos OpenXR Loader + PICO Runtime | 2176x2016 sRGB 2-MRT VkCompositor   │
│ Pre-TAA Soft-AA + Rotational-Homography VR-TAA + Foveal CAS | 0.85D Gaze   │
│ Procedural PLyx HUD + ERR:* Preflight Watchdog | Audio -> AAudio           │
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

---

## 2. Module Breakdown

### Offline SteamAPI (`runtime/steam/`)
- Cross-compiles `Detanup01/gbe_fork` (LGPL-3.0) for `aarch64-linux-gnu.2.38` with `01-pico-offline-singleplayer.patch` (single-player offline mode, AppID `546560`, zero libcurl dependency).
- Verified by `runtime/steam/verify_abi.py` for 22 Valve-imported `Steam*` exports, 28 interface version strings (`SteamClient023`, etc.), `GLIBC <= 2.38`, and zero leaked C++/protobuf symbols.

### Adreno 840 Mesa Turnip (`runtime/turnip/`)
- Cross-compiles upstream Mesa Turnip (`freedreno`, `kgsl,msm`, `x11,wayland`) with `-mcpu=oryon_1-aes-sha3-sm4-rand-spe -fno-plt` and two patches:
  - `01-a8xx-fdm-experimental.patch`: Adreno 840 ETFR (`TU_A8XX_FDM_OFFSET_EN`, `TU_FDM_MAX_TILE_DIM`, `TU_FDM_MAX_FRAG_AREA`, `TU_FDM_IGNORE_ZERO_OFFSETS`).
  - `02-ir3-ubo-indirect-robust-oob.patch`: Preserves hardware `ldc` bounds checking on unchecked dynamic UBO loads (fixes `vr_eyeball_vulkan_50_ps` flashing NPC eyes).
- Verified by `runtime/turnip/verify_turnip.py` (20 offline ELF/ISA/extension/drirc checks). See [ADRENO840_NOTES.md](ADRENO840_NOTES.md).

### Platform & Seccomp Execution Layer (`runtime/platform/`)
1. **`libpico_exec.so` (`pico_exec.c`)**: Freestanding AArch64 static PIE (`ET_DYN`, `DF_1_PIE`, zero `DT_NEEDED`/`PT_INTERP`) packaged in `lib/arm64-v8a/` for SELinux `execve()` compliance. Installs a surviving `SA_SIGINFO` `SIGSYS` handler before mapping glibc `libld_linux.so` in-process (`accept` → `accept4`, blocked desktop syscalls → `-ENOSYS`), preserving `AT_HWCAP` for Oryon LSE atomics and LRCPC2.
2. **`libpico_platform.so` (`pico_platform.cpp`)**: Preloaded via `libld_linux.so --preload` (`-fvisibility=hidden`, verified by `runtime/platform/verify_abi.py`); reads runtime flags via raw `SYS_openat`/`SYS_read` from `$PLYX_FILES_DIR`. Handles headless SDL2 Vulkan (`VK_EXT_headless_surface`), userspace SysV semaphores (256 × 64 futex table), `/tmp` & `/proc/self/exe` redirects, Android FUSE `flock` compatibility, `dlopen` negative caching (`libusb-1.0.so.0` / `libudev.so.1`), KGSL `GPUMEM_* → GPUOBJ_*` translation + retired-timestamp cache, 4-worker hot/cold async graphics pipeline compilation, `VK_EXT_custom_resolve` filtering + GPU heap budget clamping + persistent `VkPipelineCache`, and 10 s deduplicated `LoggingSystem_Log*` mirroring.

### Native OpenXR Host, IPC & Audio Bridge (`android/`)

| Component | Path | Role |
|---|---|---|
| **IPC & Pose Math** | `android/ipc/pico_xr_{protocol,ipc}.*`, `pico_pose_math.*`, `pico_hand_skeleton.*` | Shared C11 (`AF_UNIX` `SCM_RIGHTS` + `memfd` futex ring), finite-vergence (`0.85 D`) per-eye asymmetric FOV gaze NDC projection, 3×3 rotational homography (`pico_compute_rot_homography`), 35 ms wrist velocity + 10.2 cm lever-arm throwing math, GPU frame telemetry, 31-bone OpenVR hand skeleton |
| **Bionic OpenXR Host** | `android/host_xr/{host_main,xr_session,vk_compositor,audio_consumer}.cpp` | Khronos OpenXR loader (`XR_KHR_vulkan_enable2`, `XR_EXT_eye_gaze_interaction`, `XR_FB_display_refresh_rate` 72 Hz, `XR_FB_composition_layer_settings`), `2176×2016` sRGB 6-buffer linear `AHardwareBuffer` DMA-BUFs + `sync_file` import, 2-MRT `VkCompositor` (pre-TAA Soft-AA + rotational-homography VR-TAA + foveal CAS, default `sharpen_mode="off"`, `soft_aa_mode=1`, `host_upscale_percent=0`), procedural `PLyx` 25 Hz breathing HUD + `ERR:*` preflight watchdog, AAudio consumer |
| **ALSA → AAudio Bridge** | `android/audio_shim/pico_alsa_bridge.c` | Clean-room glibc `libasound.so.2` streaming 48 kHz float32 stereo PCM over lock-free SHM ring to host `AudioConsumer` |
| **Packager & Launcher** | `android/package_guest_runtime.py`, `android/scripts/run_plyx.sh` | Ubuntu 24.04 arm64 `libc.so.6` seccomp patcher, first-launch cached staging of user `/sdcard/PLyx/game/` ARM64 binaries + SONAME symlinks, structured `ERR:*` preflight asset diagnostics, 4K async texture streaming + `16×` aniso `autoexec.cfg`, atomic SHA-256 save migration, 30-min benchmark save sandbox, shadowed `bindings_touch*.json` |
| **Android Shell** | `android/app/` | `PicoHostActivity extends NativeActivity`, bilingual `ERR:*` AlertDialog recovery, `#813010` + `λ` 2-layer PICO OS 6 3D Spatial icon |

### `xrizer` OpenVR → OpenXR Driver (`runtime/openvr/`)
- Built from upstream `xrizer` with `runtime/openvr/patches/01-pico-s5-ipc.patch` (`--features pico_s4_ipc`), loaded via `VR_OVERRIDE` + `openvrpaths.vrpath`.
- Provides display-VSync-driven `VsyncClock` pose prediction (preventing Source 2 animation/audio clock drift), active-profile-isolated bindings (fixing R3 weapon-wheel collisions), Schmitt-trigger hysteresis, `pico4s_controller` / `pico4_controller` profiles, finite-vergence `IVRSystem_026::GetEyeTrackedFoveationCenterForProjection`, and `[XRIZER_INPUT_EDGE]` telemetry.
- Verified offline by `runtime/openvr/verify_vrclient.py` across all runtime-called OpenVR 2.x vtable slots.
