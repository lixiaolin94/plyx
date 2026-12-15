# PLyx × PICO Space Pro Feature Evaluation & P0–P5 Roadmap

> **Related Docs**: [README.md](../README.md) · [Architecture](ARCHITECTURE.md) · [Controller Bindings](CONTROLLER_BINDINGS.md) · [Adreno 840 Notes](ADRENO840_NOTES.md)

---

## 1. Verified PICO Space Pro OpenXR Capabilities (`87` Extensions)

| Category | Verified On-Device Capabilities | Absent / Pitfalls |
|---|---|---|
| **Display & Color** | Dual `3840×3552` Micro-OLED, `XR_FB_composition_layer_settings` (active), **`XR_KHR_composition_layer_color_scale_bias`** (`0.00 ms` HW brightness/dark-floor tuning), **`XR_FB_color_space`** (Rec.709 / P3) | `XR_META_local_dimming` (unneeded on Micro-OLED); `XR_META_recommended_layer_resolution` |
| **Refresh & Reprojection** | **`XR_FB_display_refresh_rate`**: verified `72.0 Hz` & `90.0 Hz` | No `120 Hz`; `XR_FB_space_warp` exists but OpenVR exports no per-pixel motion vectors (ghosts reticles/holographic UI) |
| **Wideband Haptics** | **`XR_EXT_haptic_parametric` v1** (`1–1000 Hz` frequency curves + transient pulses) | No `XR_FB_haptic_pcm` / `XR_FB_haptic_amplitude_envelope` |
| **Eye & Presence** | `XR_EXT_eye_gaze_interaction` (active), `XR_EXT_user_presence`, `XR_EXT_interaction_profile_battery_state_display` | No `XR_FB_eye_tracking_social` |
| **Perf & Thermal** | `XR_EXT_performance_settings` (incl. loading `BOOST` + throttle warnings) + Android `BatteryManager` / `PowerManager` | No `XR_EXT_thermal_query` (use JNI) |
| **Passthrough & Hands** | `XR_FB_passthrough` (`<12 ms` VST), `XR_EXT_hand_tracking` v4 + `XR_EXT_hand_interaction` v2 + `XR_EXT_palm_pose` v3 | No `XR_FB_hand_tracking_aim` (use `XR_EXT_hand_interaction`) |

---

## 2. Key Architectural Constraints

1. **Eye-Assisted Gravity Gloves (Off-Hand `grip_pose` Only)**: *Half-Life: Alyx* reads OpenXR `grip_pose` (not `aim_pose`), and `/actions/weapon` stays active even empty-handed. Assist is strictly restricted to `!dominant_hand` with a `<= 8°` bounded cone, One-Euro smoothing, and wrist-pocket guard so dominant-hand aiming is never perturbed.
2. **Host Compositor Budget Discipline**: The shipping `2176×2016` sRGB 2-MRT `VkCompositor` fuses pre-TAA Soft-AA + rotational-homography VR-TAA + foveal CAS within `~1.0–1.5 ms` on Adreno 840. Future color/gamut work should prefer `0.00 ms` hardware extensions (`XR_KHR_composition_layer_color_scale_bias`, `XR_FB_color_space(REC709)`) over adding extra full-screen passes.
3. **Paired Restart Presets for `72 Hz ↔ 90 Hz` (No Hot-Swap)**: `vr_target_fps`, `guest_wait_timeout_ns_`, and `wake_lead_ms` must scale together with the refresh period (`13.89 ms` vs `11.11 ms`), paired with matching resolution targets.
4. **Haptic Ring Queue & No Synthetic Pause**: P4 upgrades single-slot `shm->haptics[h]` to a 4-slot ring per hand for `XR_EXT_haptic_parametric`. Never inject fake `ToggleMenu` presses for passthrough auto-pause (`sv_pausable 0`; PICO OS 6 natively toggles passthrough on headset double-tap).

---

## 3. Pre-Launch Settings Principle (P2)

- **Zero in-game button/gesture hijacking**: Recenter uses native long-press Home, passthrough uses native double-tap, and crouch uses native L3.
- **Zero-friction default boot**: Launch straight into the procedural `PLyx` 25 Hz breathing HUD and game; expose only a subtle corner `⚙ Settings` trigger during startup to select paired presets (`72 Hz Quality`, `90 Hz Smooth`, etc.) applied on next launch.

---

## 4. P0 → P5 Execution Roadmap

1. **P0 (Shipped in `v0.0.1-beta.1` + Ongoing Driver Polish)**: Shipping `84% (2176×2016)` sRGB dynamic super-resolution (`0.688–1.000` DRS), `2× MSAA` + `2×2` smooth ETFR, 2-MRT Host Soft-AA / VR-TAA / Foveal CAS, 4K `16×` aniso texture streaming, `VsyncClock` pose sync, `ir3` NPC eyeball fix, procedural `PLyx` HUD + `ERR:*` preflight diagnostics. Ongoing: Adreno 840 `mode=5` HW FDM (`window_scissor` + `RB_BIN_FOVEAT_XY_OFFSET`) and `0.00 ms` `REC709` color space probe.
2. **P1 (`90 Hz` Paired Preset)**: Parameterize `vr_target_fps`, host frame wait timeout, and `wake_lead_ms`, then validate a rock-solid `90 Hz` paired preset on device.
3. **P2 (Pre-Launch Minimal Settings + Battery/Load Guard)**: Subtle startup `⚙ Settings` entry, 15% low-battery throttle warning, and `XR_EXT_performance_settings` `BOOST` during level loads.
4. **P3 (Eye-Assisted Gravity Gloves)**: Off-hand `grip_pose` bounded `<= 8°` gaze-assisted magnetic grab.
5. **P4 (Wideband Linear Haptics)**: 4-slot per-hand haptic ring queue + `XR_EXT_haptic_parametric` transient/frequency envelopes.
6. **P5 (Experimental Bare-Hand Sandbox)**: Opt-in pre-launch switch backed by `XR_EXT_hand_tracking` + `XR_EXT_hand_interaction`, auto-returning to controllers on pickup.
