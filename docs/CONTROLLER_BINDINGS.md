# Half-Life: Alyx × PICO Space Pro Controller Bindings Reference

> **Source Baseline**: Audited against Valve's official `hlvr` action manifest (`/sdcard/PLyx/game/hlvr/cfg/{actions.json,bindings_touch.json}`) and PLyx's `runtime/openvr` (`xrizer` `pico4s_controller` + `run_plyx.sh` shadow menu remapping).  
> **Default Mode**: Right-hand dominant (`bindings_touch.json`). Switching to left-handed or single-controller mode in-game automatically loads the matching shadowed `bindings_touch_left.json` / `bindings_touch_single.json`.

---

## 1. Quick Reference (Right-Hand Dominant)

### Top 4 High-Frequency Operations

| Action | PICO Space Pro Control | Notes |
|---|---|---|
| **Weapon Wheel (`ShowInventory`)** | **Press & hold Right Stick (R3)** | Push R3 straight down and hold, tilt wrist toward weapon/Multitool/empty hand, then release. Active-profile isolation prevents cross-profile misfires. |
| **Teleport (`Teleport`)** | **Push Left Stick any direction (incl. 45°)** | Push `>= 55%` to aim arc, rotate stick to orient landing (`TeleportTurn`), release to teleport. Left hand only. |
| **Pause / Main Menu (`ToggleMenu`)** | **Left `≡` Menu button** | Shadow-remapped from Touch `Left Y` to Left `≡` to prevent accidental pauses. |
| **Recenter View (`Recenter`)** | **Long-press Right PICO Home** | Host detects yaw/XY shift, preserves `Y = 0` floor height, and pushes `StandingZeroPoseReset` + `SeatedZeroPoseReset`. |

### Physical Controller Layout

| Input | Left Controller (Movement / Off-Hand) | Right Controller (Weapon / Dominant Hand) |
|---|---|---|
| **Thumbstick Push** | Teleport (55% deadzone, 30% overlap), TeleportTurn, continuous Walk, UI scroll | Snap Turn L/R (75% deadzone, 0% overlap), Mantle (up), Jump / MoveBack (down), ContinuousTurn, UI scroll |
| **Thumbstick Click (L3 / R3)** | Crouch / Stand height toggle (`AdjustHeight`) | **Hold for Weapon Wheel (`ShowInventory`)** |
| **Trigger** | Grab / `Use`, `GGLock`, Menu select/dismiss, index curl (`TriggerPull`) | **Fire**, Grab / `Use`, `GGLock`, Menu select/dismiss, index curl |
| **Grip** | Grab / `Use`, `GGLock`, palm curl (`HandCurl`) | Grab / `Use`, `GGLock`, palm curl (`HandCurl`) |
| **X / A (Lower)** | `HealthPen`, `ToggleLaserSight`, arm/squeeze grenades | **`EjectClip`**, **`OpenChamber`**, `HealthPen`, `ToggleLaserSight`, arm grenades |
| **Y / B (Upper)** | Free (menu unbound to avoid misfires) | **`Reload` / `ReleaseSlide`**, `AltFire`, **double-tap `ToggleBurstFire`** |
| **`≡` Menu** | **Pause / Game Menu (`ToggleMenu`)** | System screenshot (PICO OS reserved) |
| **PICO Home** | — | Long-press: Recenter (`S4_RECENTER`); Short-press: PICO OS menu |

---

## 2. Threshold & Input Rules (`xrizer`)

- **Hysteresis (`pico_ipc/xr_driver.rs`)**: Direct boolean `trigger/value` uses `>= 0.70` press / `<= 0.55` release; `squeeze/value` uses `>= 0.55` / `<= 0.38`.
- **Button-mode triggers/grips (`Use`, `GGLock`)**: Uses exact `bindings_touch.json` thresholds (`0.75` activate / `0.72` release) via `ThresholdBindingFloat`.
- **D-pad touch stability**: On `mode: "dpad"` + `sub_mode: "touch"`, `hypot(x, y) > 0.15` latches `thumbstick/touch = true` even if capacitive touch flickers, computing sectors strictly by `deadzone_pct` and `overlap_pct`.
- **Manifest total**: `actions.json` defines **6 action sets / 45 actions** (**36 bound** below + **9 unbound** Vive/Index-only actions[^unbound]). Three legacy aliases in `bindings_touch.json` (`*Continuous`) are ignored by `xrizer`.

---

## 3. Bound Actions Audit (36 Active OpenVR Actions)

### 3.1 `/actions/dev` — Menu (3)

| Action | Type | PICO Space Pro Mapping | Hands | Notes |
|---|---|---|---|---|
| `ToggleMenu` | `boolean` | Left `≡` (`button/click`, shadow-remapped) | `[L]` | Opens/closes pause & main menu |
| `MenuInteract` | `boolean` | L/R Trigger (`0.75 / 0.72`) | `[L, R]` | Confirms highlighted menu button |
| `MenuDismiss` | `boolean` | L/R Trigger (`0.75 / 0.72`) | `[L, R]` | Dismisses overlay when pointing outside |

### 3.2 `/actions/scroll` — UI Scroll (1 bound)

| Action | Type | PICO Space Pro Mapping | Hands | Notes |
|---|---|---|---|---|
| `Scroll` | `vector2` | L/R Thumbstick (`joystick/position`) | `[L, R]` | Scrolls settings and save lists |

### 3.3 `/actions/move` — Locomotion (10 bound)

| Action | Type | PICO Space Pro Mapping | Hands | Notes |
|---|---|---|---|---|
| `Teleport` | `boolean` | Left stick all-way D-pad (`deadzone=55%`, `overlap=30%`, `sticky=true`) | `[L]` | Hold to aim arc, release to teleport; Right returns `bActive=false` |
| `TurnLeft` / `TurnRight` | `boolean` | Right stick West / East (`deadzone=75%`, `overlap=0%`) | `[R]` | Snap turn left / right |
| `MoveBack` | `boolean` | Right stick South (`deadzone=75%`, `overlap=0%`) | `[R]` | Step backward in blink/shift mode |
| `TeleportTurn` | `vector2` | Left stick position (`deadzone=5%`, `maxzone=90%`) | `[L]` | Landing facing direction; also continuous walk direction |
| `ContinuousTurn` | `vector2` | Right stick position (`deadzone=75%`, `sticky_click=true`) | `[R]` | Smooth turn angular velocity |
| `Walk` | `boolean` | Left stick push (`force_input=position`) | `[L]` | Activates continuous locomotion |
| `ShiftDashJump` | `boolean` | Right stick South (`deadzone=75%`, `overlap=0%`) | `[R]` | Jump across low gaps/obstacles |
| `WalkMantle` | `boolean` | Right stick North (`deadzone=75%`, `overlap=0%`) | `[R]` | Mantle ledges/windows |
| `AdjustHeight` | `boolean` | Left Stick Click (`L3`) | `[L]` | Stand/crouch height toggle (when enabled in accessibility) |

### 3.4 `/actions/interact` — World Interaction (7 bound)

| Action | Type | PICO Space Pro Mapping | Hands | Notes |
|---|---|---|---|---|
| `Use` | `boolean` | L/R Trigger & Grip (`0.75 / 0.72`) | `[L, R]` | Grab objects, doors, switches, ammo/wrist pockets |
| `GGLock` | `boolean` | L/R Trigger & Grip (`0.75 / 0.72`) | `[L, R]` | Lock onto highlighted distant object, flick wrist to pull |
| `SqueezeXenGrenade` | `vector1` | Left `X` / Right `A` (`button/click` → `0/1`) | `[L, R]` | Squeeze held Xen grenade |
| `ToggleLaserSight` | `boolean` | Left `X` / Right `A` | `[L, R]` | Toggle weapon laser sight upgrade |
| `HealthPen` | `boolean` | Left `X` / Right `A` | `[L, R]` | Deploy syringe needle on held health pen |
| `ArmGrenade` / `ArmXenGrenade` | `boolean` | Left `X` / Right `A` | `[L, R]` | Arm grenade / Xen grenade fuse |

### 3.5 `/actions/weapon` — Weapons (8 bound)

| Action | Type | PICO Space Pro Mapping | Hands | Notes |
|---|---|---|---|---|
| `ShowInventory` | `boolean` | Right Stick Click (`R3`) | `[R]` | Hold to open weapon/multitool wheel, release to equip |
| `Fire` | `boolean` | Right Trigger (`0.75 / 0.72`) | `[R]` | Primary fire / activate multitool |
| `AltFire` | `boolean` | Right `B` | `[R]` | Secondary fire (e.g., burst / grenade launcher) |
| `Reload` / `ReleaseSlide` | `boolean` | Right `B` | `[R]` | Close chamber / release slide after magazine insertion |
| `EjectClip` / `OpenChamber` | `boolean` | Right `A` | `[R]` | Eject pistol/SMG mag or break open shotgun chamber |
| `ToggleBurstFire` | `boolean` | Right `B` double-tap (300 ms window) | `[R]` | Toggle single / 3-round burst fire upgrade |

### 3.6 `/actions/default` — Hands, Skeleton & Haptics (7 bound)

| Action | Type | PICO Space Pro Mapping | Hands | Notes |
|---|---|---|---|---|
| `HandCurl` | `vector1` | L/R Grip analog (`squeeze/value` `[0,1]`) | `[L, R]` | Middle/ring/pinky grip curl |
| `TriggerPull` | `vector1` | L/R Trigger analog (`trigger/value` `[0,1]`) | `[L, R]` | Index finger curl |
| `HandPoseLeft` / `HandPoseRight` | `pose` | L/R OpenXR Grip Pose → `/pose/raw` | `[L]` / `[R]` | 6DoF pose + 35 ms filtered velocity + 10.2 cm wrist lever-arm |
| `HandSkeletonLeft` / `HandSkeletonRight` | `skeleton` | L/R 31-bone OpenVR hand skeleton | `[L]` / `[R]` | `OPENHAND <-> FIST` interpolated from capacitive touch + trigger/grip |
| `HapticVibration` | `vibration` | `/user/hand/{left,right}/output/haptic` | `[L, R]` | Recoil, Gravity Glove lock, collision & UI haptics |

[^unbound]: **9 intentionally unbound Touch/PICO actions**: `ScrollTouchPad` (Vive/Index touchpad, covered by `Scroll`), `MoveCrouchToggle` & `MoveStandToggle` (unified into `AdjustHeight` L3), `UseGrip` (Index force sensor, merged into `Use`), and `FingerCurl{Thumb,Index,Middle,Ring,Pinky}` (synthesized by the 31-bone `HandSkeleton*` + `TriggerPull`/`HandCurl`).

---

## 4. Optional Weapon Pitch Offset

`xrizer` applies the standard `20.6°` Touch offset from OpenXR `grip/pose` to `/pose/raw`. To fine-tune aim pitch, write degrees to `files/s5_grip_pitch_deg` (or `PICO_GRIP_PITCH_DEG`, default `0.0°`; positive pitches muzzle up, rotating around the palm origin while keeping the `10.2 cm` wrist lever-arm unchanged).
