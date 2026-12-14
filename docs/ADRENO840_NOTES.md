# Adreno 840 (SM8850P) & Mesa Turnip Technical Notes

Hardware and driver engineering notes for running Source 2 (*Half-Life: Alyx*) on **PICO Space Pro** (`Snapdragon 8 Elite Gen 5` / `SM8850P`, **Adreno 840** `chip_id = 0xffff44050a31`, `A8XX` gen8, `18 MiB` GMEM / `15.797 MiB` usable after CCU/VPC, 6 CCU, 3 slices, `tile_align_w = 96`, `tile_align_h = 32`).

---

## 1. Adreno 840 Eye-Tracked Foveated Rendering (ETFR) Findings

Reverse-engineering PICO Space Pro's vendor Vulkan driver (`vulkan.adreno.so`) against upstream Mesa Turnip (`src/freedreno/vulkan/`) and Source 2 (`librendersystemvulkan.so`) identified four concrete root causes behind A840 FDM defects and established PLyx's shipping ETFR preset:

### 1.1 Hardware `GRAS_BIN_FOVEAT` (`0x8206`) & `RB_BIN_FOVEAT` (`0x88f5`)
- **Double-scaling in upstream Turnip**: On `A8XX`, `GRAS_BIN_FOVEAT` (`0x8206`) scales post-viewport coordinates in hardware (`1/(1<<XSCALE)`), so Qualcomm's `A8xFdmPatchpointLoop` does **not** software-scale viewports or screen scissors by `1/frag_area`. Upstream Turnip divided viewports/scissors in software *and* enabled `BINSCALEEN`, double-scaling scaled bins (`1/4 × 1/4 = 1/16`) into the top-left corner.
- **Missing A8XX register fields & stale offsets**: `RB_BIN_FOVEAT` (`0x88f5`) carries full `XSCALE_0..5` / `YSCALE_0..5` + `FDM_OFFSET_EN` (bit 7) on A8XX; `GRAS_BIN_FOVEAT_XY_FDM_OFFSET` (`0x8228`) must be `0` when `fdm_offsets == NULL`; and all 24 `*_BIN_FOVEAT_XY_*` registers must be zeroed on disable/reset so peripheral tile offsets cannot leak into `1×1` foveal tiles.
- **`mode=4` vs `mode=5`**:
  - **`TU_A8XX_FDM_OFFSET_EN=4` (Shipping Default)**: Disables A8XX HW `BINSCALEEN` and uses Turnip's proven software viewport-scaling path (`tu_fdm_per_bin_offset`) with all 24 `*_BIN_FOVEAT_XY_*` registers zeroed and the latent store check fixed (`non_subsampled_use_fast_store = !fdm_offsets && !bin_is_scaled`). Delivers 100% clean full-frame 3D with live eye-tracking.
  - **`TU_A8XX_FDM_OFFSET_EN=5` (Experimental Opt-In)**: Skips SW double-scaling and emits A840-matched `GRAS_BIN_FOVEAT` + `RB_BIN_FOVEAT`. Eliminated top-left compression and reduced GPU busy by ~`7 pp` (`79.85%`), but scaled `>1×1` peripheral bins currently render black pending A8XX resolve/store descriptor alignment.

### 1.2 The `18 MiB` GMEM Tile-Size Trap (`TU_FDM_MAX_TILE_DIM=288`)
- Because Adreno 840 has `18 MiB` of on-chip GMEM, Turnip's default tile layout greedily chooses huge tiles (`480×480`–`576×512`, ~3×3 bins across a stereo eye). Since `tu_calc_frag_area()` samples the FDM density map at each bin's center, huge bins miss or straddle HL:A's central `1×1` foveal zone, forcing `2×2`/`4×4` shading across the center of the view.
- `TU_FDM_MAX_TILE_DIM=288` clamps `max_tile_width`/`max_tile_height` on FDM passes (aligned to `96×32`), restoring crisp `1×1` central fovea while staying safely below `TU_SUBSAMPLED_MAX_BINS = 512` and 32 VSC pipes. At `288×288` with 2 stereo layers (`RGBA16F + D32F`), even 4× MSAA uses only `7.59 MiB` (`<52%` of usable GMEM) with zero sysmem fallback.

### 1.3 Source 2 Unmounted Zero-Offset Submission (`TU_FDM_IGNORE_ZERO_OFFSETS=1`)
- When `VK_EXT_fragment_density_map_offset` is enabled, `librendersystemvulkan.so` unconditionally attaches `VkRenderPassFragmentDensityMapOffsetEndInfoEXT` even when every eye offset is `{0, 0}` (e.g., before gaze lock or unmounted).
- `TU_FDM_IGNORE_ZERO_OFFSETS=1` treats all-zero offset arrays as `fdm_offsets == NULL` while preserving the full live-offset path whenever gaze tracking produces non-zero offsets.

### 1.4 Smooth `2×2` Periphery (`TU_FDM_MAX_FRAG_AREA=2`) & HL:A `fove_*` ConVars
Reverse-engineering `librenderingpipelines.so` revealed Source 2's 8 `fove_*` ConVars (`flags=0`, usable in `autoexec.cfg` / `+cvar`):

| `fove_level` | `inner` | `outer` | `min_val` (/255) | Turnip Max `frag_area` | Falloff Profile |
|---|---:|---:|---:|---|---|
| `lo` / `low` | `0.30` | `0.60` | `80` (`0.314`) | `2×2` | Smooth `1×1 → 1×2 → 2×2` |
| `med` / `medium` | `0.25` | `0.50` | `56` (`0.220`) | `4×4` (outer rim) | Smooth `1×1 → 1×2 → 2×2 → 4×4` |
| `hi` / `high` | `0.20` | `0.40` | `32` (`0.125`) | `4×4` (`dist > 0.35`) | Smooth `1×1 → 1×2 → 2×2 → 4×4` |
| `ultra` *(HL:A default)* | `0.22` | `0.22` | `32` (`0.125`) | `4×4` | Cliff-edge `1×1 → 4×4` (zero `2×2` ring) |

> **Gotcha**: `fove_level off` is unrecognized by Source 2 and silently falls through to `ultra`; disable FDM strictly via `vr_fdm 0` (`files/s5_fdm=0`).

Clamping peripheral shading rate in Turnip via **`TU_FDM_MAX_FRAG_AREA=2`** (`runtime/turnip/patches/01-a8xx-fdm-experimental.patch`, POT-floored so `2` cleanly divides `tile_align_w=96`, `tile_align_h=32`, and `TU_FDM_OFFSET_GRANULARITY=4`) eliminates all `4×4` peripheral stair-stepping (`+58%` peripheral sharpness) without paying the wider `1×1` ring cost of `fove_level medium`.

### 1.5 Pareto Visual Presets on PICO Space Pro (`72 Hz`, LRZ ON)

| Preset | Resolution / Eye | MSAA | `TU_FDM_MAX_FRAG_AREA` | Notes |
|---|---|---|---|---|
| **Default (Smooth Periphery)** | **`64%` (`1656×1536`)** | **`2×`** | **`2` (`2×2`)** | Shipping default (`mode=4`, `t288`, `ignz=1`); eliminates `4×4` peripheral blockiness |
| **Ultra-Sharp Center (Opt-In)** | `72%` (`1864×1728`) | `4×` | `4` (`4×4`) | Sharpest center fovea & specular AA; `4× MSAA` fits comfortably inside Adreno 840 GMEM |

**Safety Invariant**: Setting `files/s5_fdm=0` leaves all `TU_A8XX_FDM_OFFSET_EN` / `TU_FDM_*` variables strictly unset unless explicitly overridden (verified automatically by `tools/lint_repo.py`).

---

## 2. Mesa `ir3` NPC Eye Out-of-Bounds UBO Fix (`02-ir3-ubo-indirect-robust-oob.patch`)

- **Symptom**: On Mesa Turnip, NPC eyeballs (`vr_eyeball_vulkan_50_ps`) could intermittently flash bright solid colors / garbage specular highlights during character close-ups.
- **Root Cause (`src/freedreno/ir3/ir3_nir_analyze_ubo_ranges.c`)**: `get_ubo_load_range()` promoted dynamic/indirect `nir_intrinsic_load_ubo` loads lacking `ACCESS_IN_BOUNDS` into relative constant-file reads (`c<a0.x+base>`). Because `nir_intrinsic_range()` reflects the statically declared array size rather than the bound Vulkan descriptor range, dynamic indexing past that analyzed range leaked unrelated const-file data instead of returning hardware bounds-checked `ldc` data / zero.
- **Fix (`runtime/turnip/patches/02-ir3-ubo-indirect-robust-oob.patch`)**: In `get_ubo_load_range()`, return `false` for non-constant `nir_intrinsic_load_ubo` when `!(nir_intrinsic_access(instr) & ACCESS_IN_BOUNDS)`, keeping unchecked dynamic UBO accesses on hardware bounds-checked `ldc` instructions.
- **On-Device A/B Performance Verification (`a2_quarantine_entrance`, `64% × 2× MSAA + 2×2` preset, 45 s steady-state @ 72 Hz)**:
  - **Before patch (`w8_5c_64_2x_2x2`)**: `fps_p50 = 71.85 fps` (`fps_min = 65.90 fps`), `p2s_p50 = 13.89 ms`, `gpu_busy_p50 = 89.68%`, `audio_active_underruns = 0`.
  - **After patch (`a2_fixed`)**: `fps_p50 = 71.83 fps` (`-0.03%`, `fps_min = 68.91 fps`), `p2s_p50 = 13.93 ms` (`+0.04 ms`), `guest_p50 = 3.31 ms`, `gpu_busy_p50 = 84.23%` (`mean = 86.41%`), `audio_active_underruns = 0`, NPC eyeball flashing eliminated.
