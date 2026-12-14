# PLyx Architecture (`org.plyx.runtime`)

**Target Hardware**: **PICO Space Pro** (`SM8850P`, Qualcomm Oryon ARMv9.2-A, Adreno 840 GPU, 16 GB RAM, PICO OS 6).  
**Design Principle**: 100% clean-room, open-source dual-process runtime with **zero binary patching** of Valve's ARM64 Linux *Half-Life: Alyx* binaries (Build `26446291`).

---

## 1. Dual-Process Bionic / glibc Isolation

PICO OS 6's OpenXR runtime and vendor Vulkan driver (`vulkan.adreno.so`) link against **Android Bionic**, whereas Valve's official ARM64 Linux `hlvr` and 70+ Source 2 libraries link against **ARM64 glibc** (`TPIDR_EL0` TLS layout, `pthread_mutex_t`, `sigset_t`, and C++ ABI are mutually incompatible). PLyx separates them cleanly across an `AF_UNIX` + shared-memory IPC boundary:

```text
┌─────────────────── Host Process (Android / Bionic APK) ────────────────────┐
│ org.plyx.runtime/.PicoHostActivity ("PLyx") | #813010 3D Icon              │
│ Khronos OpenXR Loader + PICO Runtime | VkCompositor (1x DMA-BUF Blit)      │
│ XrSessionHost: Frame Loop, 6DoF Poses/Actions/Eye Gaze -> SHM              │
│ Pure-Black 25 Hz Breathing HUD (zh/en, vector text) | Audio -> AAudio      │
└────────▲────────── AF_UNIX (SCM_RIGHTS fd, sync_file) + SHM ───────────────┘
         │
┌────────┴───────── Guest Process (ARM64 glibc via ld-linux) ────────────────┐
│ User-supplied unmodified Valve hlvr + 70+ Source 2 libs (staged on 1st run)│
│ runtime/steam:    libsteam_api.so    -> gbe_fork (offline AppID 546560)    │
│ runtime/turnip:   libvulkan_freedreno -> Self-built Mesa Turnip (A840 ETFR)│
│ runtime/platform: libpico_exec.so    -> Static PIE seccomp/SIGSYS loader   │
│                   libpico_platform.so -> KGSL / SDL2 / 4-Worker async pipes│
│ android/audio:    libasound.so.2     -> Lock-free ALSA -> AAudio SHM bridge│
│ runtime/openvr:   xrizer vrclient.so -> OpenVR -> Remote OpenXR + bindings │
└────────────────────────────────────────────────────────────────────────────┘
```

---

## 2. Module-by-Module Breakdown

### Offline SteamAPI (`runtime/steam/`)
- Cross-compiles `Detanup01/gbe_fork` (LGPL-3.0) for `aarch64-linux-gnu.2.38` with `01-pico-offline-singleplayer.patch` (single-player offline mode, AppID `546560`, zero libcurl dependency).
- Verified by `runtime/steam/verify_abi.py` for exact 22 Valve-imported `Steam*` exports, 28 interface version strings (`SteamClient023`, etc.), `GLIBC <= 2.38`, and zero leaked C++/protobuf symbols.

### Adreno 840 Mesa Turnip (`runtime/turnip/`)
- Cross-compiles upstream Mesa Turnip (`freedreno`, `kgsl,msm`, `x11,wayland`) with `-mcpu=oryon_1-aes-sha3-sm4-rand-spe -fno-plt` and two surgical patches:
  - `runtime/turnip/patches/01-a8xx-fdm-experimental.patch`: Adreno 840 ETFR (`TU_A8XX_FDM_OFFSET_EN`, `TU_FDM_MAX_TILE_DIM`, `TU_FDM_MAX_FRAG_AREA`, `TU_FDM_IGNORE_ZERO_OFFSETS`).
  - `runtime/turnip/patches/02-ir3-ubo-indirect-robust-oob.patch`: Preserves hardware `ldc` bounds checking on unchecked dynamic UBO loads (eliminates Source 2 `vr_eyeball_vulkan_50_ps` flashing NPC eyes).
- Verified by `runtime/turnip/verify_turnip.py` (20 offline ELF/ISA/extension/drirc checks). See [ADRENO840_NOTES.md](ADRENO840_NOTES.md).

### Platform & Seccomp Execution Layer (`runtime/platform/`)

1. **`libpico_exec.so` (`runtime/platform/pico_exec.c`)**:
   - Freestanding AArch64 static PIE (`ET_DYN`, `DF_1_PIE`, zero `DT_NEEDED`, zero `PT_INTERP`, custom `_start`) packaged in `lib/arm64-v8a/` because Android SELinux permits `execve()` only from `nativeLibraryDir`.
   - Installs a `SA_SIGINFO` `SIGSYS` handler before mapping glibc `libld_linux.so` in-process so the handler survives into the guest: forwards `__NR_accept (202)` to `__NR_accept4 (242)` and returns `-ENOSYS` for blocked desktop syscalls. Preserves `AT_HWCAP` for native Oryon LSE atomics and LRCPC2.

2. **`libpico_platform.so` (`runtime/platform/pico_platform.cpp`)**:
   - Preloaded via `libld_linux.so --preload` (`-fvisibility=hidden`, exact export set verified by `runtime/platform/verify_abi.py`).
   - All runtime flag files are read via raw `SYS_openat`/`SYS_read` from `$PLYX_FILES_DIR` to avoid hook recursion.

| Subsystem | Hooks / Behavior | Opt-out Flag |
|---|---|---|
| **Headless SDL2 Vulkan** | `SDL_CreateWindow`, `SDL_Vulkan_GetInstanceExtensions`, `SDL_Vulkan_CreateSurface` via `VK_EXT_headless_surface` | `PICO_NO_SDL_HEADLESS` |
| **Userspace SysV Semaphores** | `semget`, `semop`, `semtimedop`, `semctl` backed by futex `pthread_mutex`/`pthread_cond` table (256 × 64) | `PICO_NO_SYSV_SEM` |
| **Path Redirects** | `open*`, `fopen*`, `stat`, `lstat`, `access`, `readlink`, `mkdir`, `unlink` (`/tmp` → `$QUEST_TMP_DIR`, `/proc/self/exe` → `$HLVR_EXE_PATH`) | `PICO_NO_PATH_REDIRECT` |
| **FUSE `flock` Compat** | Neutralizes `ENOSYS`/`EOPNOTSUPP` on Android FUSE (`/sdcard/PLyx/game`) for save/config writes | `PICO_NO_FLOCK` |
| **`dlopen` Negative Cache** | Caches missing `libusb-1.0.so.0` and pins `libudev.so.1` (`RTLD_NODELETE`) to eliminate main-thread `dlopen` churn | `PICO_NO_DLOPEN_NEGCACHE` |
| **KGSL `ioctl` Translation** | Translates legacy `GPUMEM_*` to `GPUOBJ_*`, implements zero-timeout `WAITTIMESTAMP_CTXTID` + retired cache | `PICO_NO_KGSL_IOCTL` |
| **Async Graphics Pipelines** | 4-worker hot/cold priority queue (`PICO_ASYNC_WORKERS=4`) compiling eligible 3D pipelines asynchronously | `PICO_NO_ASYNC_PIPE` |
| **Vulkan Extensions & Cache** | Filters `VK_EXT_custom_resolve` (opt-in via `PICO_ALLOW_CUSTOM_RESOLVE=1`), clamps GPU heap budget, persists merged `VkPipelineCache` | `PICO_NO_MEM_BUDGET` |
| **Engine Logging** | Echoes `LoggingSystem_Log*` to stderr with 10 s FNV-1a deduplication | `PICO_NO_ENGINE_LOG` |

### Native OpenXR Host, IPC & Audio Bridge (`android/`)

| Component | Path | Role |
|---|---|---|
| **IPC & Pose Math** | `android/ipc/pico_xr_{protocol,ipc}.*`, `pico_pose_math.*`, `pico_hand_skeleton.*` | Shared C11 (`AF_UNIX` `SCM_RIGHTS` + `memfd` futex ring), per-eye asymmetric FOV gaze NDC projection, 35 ms rigid-body wrist angular velocity + 10.2 cm lever-arm throwing math, 31-bone OpenVR hand skeleton |
| **Bionic OpenXR Host** | `android/host_xr/{host_main,xr_session,vk_compositor,audio_consumer}.cpp` | Khronos OpenXR loader (`XR_KHR_vulkan_enable2`, `XR_EXT_eye_gaze_interaction`, `XR_FB_display_refresh_rate` 72 Hz, `XR_FB_composition_layer_settings`), 6 linear `AHardwareBuffer` DMA-BUFs (3 slots × 2 eyes), `sync_file` import, 1-blit swapchain submission with echoed guest pose, 25 Hz breathing bilingual loading HUD (zero overhead once gameplay starts), AAudio low-latency consumer |
| **ALSA → AAudio Bridge** | `android/audio_shim/pico_alsa_bridge.c` | Clean-room glibc `libasound.so.2` streaming 48 kHz float32 stereo PCM over lock-free SHM ring to host `AudioConsumer` |
| **Runtime Packager & Launcher** | `android/package_guest_runtime.py`, `android/scripts/run_plyx.sh` | Programmatic Ubuntu 24.04 arm64 `libc.so.6` seccomp patcher, first-launch cached staging of user-supplied `/sdcard/PLyx/game/` ARM64 binaries + SONAME symlinks, atomic SHA-256 save migration, 30-minute benchmark save sandbox, shadowed `bindings_touch*.json` |
| **Android Shell** | `android/app/` | `PicoHostActivity extends NativeActivity`, `#813010` + `λ` 2-layer PICO OS 6 3D Spatial icon |

### `xrizer` OpenVR → OpenXR Driver (`runtime/openvr/`)
- Built from upstream `xrizer` with `runtime/openvr/patches/01-pico-s5-ipc.patch` (`--features pico_s4_ipc`), loaded directly by Valve's unmodified `libopenvr_api.so` via `VR_OVERRIDE` + `openvrpaths.vrpath`.
- Provides active-profile-isolated action bindings (eliminating R3 weapon-wheel cross-profile collisions), Schmitt-trigger hysteresis, `pico4s_controller` / `pico4_controller` profiles, `IVRSystem_026::GetEyeTrackedFoveationCenterForProjection`, and monotonic `[XRIZER_INPUT_EDGE]` telemetry.
- Verified offline by `runtime/openvr/verify_vrclient.py` across all runtime-called OpenVR 2.x vtable slots.
