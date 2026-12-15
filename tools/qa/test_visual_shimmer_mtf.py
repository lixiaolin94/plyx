#!/usr/bin/python3
"""
tools/qa/test_visual_shimmer_mtf.py — Offline self-test for tools/qa/visual_shimmer_mtf.py.

Synthesizes a 12-frame 640x480 RGBA8 burst with:
  - Full dark-toe ramp [1..32]
  - High-frequency grate in foveal core (0-10 deg) and smoother periphery (20-35 deg)
  - Exact pure-rotation micro-jitter (+-0.12 deg yaw, +-0.09 deg pitch)
Verifies homography stabilization, dark-toe preservation, radial gradient drop-off,
and clean 32-px tile seam score without needing a physical headset.
"""

from __future__ import annotations

import json
import math
import sys
import tempfile
from pathlib import Path

import numpy as np

THIS_DIR = Path(__file__).resolve().parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

from visual_shimmer_mtf import (  # noqa: E402
    analyze_burst,
    build_intrinsics,
    compute_display_perceptual_metrics,
    rot_yaw_pitch,
    warp_luma_bilinear,
)


def make_synthetic_scene(w: int, h: int, K: np.ndarray) -> np.ndarray:
    ys, xs = np.mgrid[0:h, 0:w].astype(np.float64)
    fx, fy = K[0, 0], K[1, 1]
    cx, cy = K[0, 2], K[1, 2]
    ray_x = (xs - cx) / fx
    ray_y = (ys - cy) / fy
    ang = np.degrees(np.arccos(np.clip(1.0 / np.sqrt(ray_x * ray_x + ray_y * ray_y + 1.0), -1.0, 1.0)))

    # Smooth ambient base + high-frequency grate in core, gently attenuated in periphery
    grate = 0.5 * (np.sin(2.0 * math.pi * xs / 6.0) + np.sin(2.0 * math.pi * ys / 6.0))
    amp = np.where(ang < 12.0, 55.0, np.where(ang < 22.0, 28.0, 10.0))
    base = 110.0 + amp * grate

    # Inject a clean dark-toe [1..32] ramp in the bottom band so all 32 levels exist
    ramp_band = (ys >= h - 64) & (ys < h - 32)
    ramp_vals = 1.0 + np.floor(((xs / max(1.0, float(w))) * 32.0))
    ramp_vals = np.clip(ramp_vals, 1.0, 32.0)
    scene = np.where(ramp_band, ramp_vals, base)
    return np.clip(scene, 1.0, 250.0).astype(np.float32)


def main() -> int:
    w, h = 640, 480
    fov = {"left": -0.75, "right": 0.75, "up": 0.60, "down": -0.60}
    K, K_inv = build_intrinsics(w, h, fov)
    base_luma = make_synthetic_scene(w, h, K)
    ys_grid, xs_grid = np.mgrid[0:h, 0:w].astype(np.float64)

    with tempfile.TemporaryDirectory(prefix="plyx_vq_selftest_") as td:
        burst_dir = Path(td) / "burst"
        out_dir = Path(td) / "out"
        burst_dir.mkdir(parents=True, exist_ok=True)

        frames_meta = []
        n_frames = 12
        for k in range(n_frames):
            dyaw = math.radians(0.12) * math.sin(2.0 * math.pi * k / 12.0)
            dpitch = math.radians(0.09) * math.cos(2.0 * math.pi * k / 16.0)
            if k == 0:
                img = base_luma.copy()
            else:
                dy_rel = dyaw - 0.0
                dp_rel = dpitch - math.radians(0.09)
                # Forward-generate jittered frame using inverse of stabilization warp
                R_fwd = rot_yaw_pitch(-dy_rel, -dp_rel)
                H_fwd = K @ R_fwd @ K_inv
                img = warp_luma_bilinear(base_luma, H_fwd, xs_grid, ys_grid)

            u8 = np.rint(np.clip(img, 0.0, 255.0)).astype(np.uint8)
            rgba = np.empty((h, w, 4), dtype=np.uint8)
            rgba[:, :, 0] = u8
            rgba[:, :, 1] = u8
            rgba[:, :, 2] = u8
            rgba[:, :, 3] = 255
            fname = f"frame_{k:02d}.raw"
            rgba.tofile(burst_dir / fname)
            frames_meta.append({
                "file": fname,
                "frame_seq": 100 + k,
                "width": w,
                "height": h,
                "delta_yaw_rad": dyaw,
                "delta_pitch_rad": dpitch,
                "gaze_ndc_x": 0.0,
                "gaze_ndc_y": 0.0,
            })

        manifest = {
            "eye_width": w,
            "eye_height": h,
            "refresh_hz": 72.0,
            "gaze_vergence_diopters": 0.85,
            "fov": fov,
            "frames": frames_meta,
        }
        (burst_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

        rep = analyze_burst(burst_dir, out_dir, "selftest")

        unaligned = rep["homography_probe_unaligned_mae"]
        aligned = rep["homography_probe_aligned_mae"]
        dark_u = rep["dark_toe_luma_unique_1_32"]
        core_g = rep["rings"]["core_0_10"]["grad_mean"]
        mid_g = rep["rings"]["mid_20_35"]["grad_mean"]
        seam = rep["tile_32px_seam_ratio"]

        print(
            f"SELF-TEST: unaligned_mae={unaligned:.3f} aligned_mae={aligned:.3f} "
            f"dark_unique={dark_u}/32 core_grad={core_g:.2f} mid_grad={mid_g:.2f} seam={seam:.3f}"
        )

        assert unaligned > 1.0, f"Expected non-trivial jitter MAE, got {unaligned}"
        assert aligned < 0.30 * unaligned, f"Homography did not stabilize: {aligned} vs {unaligned}"
        assert dark_u >= 30, f"Expected >=30 dark-toe levels, got {dark_u}"
        assert core_g > 1.3 * mid_g, f"Expected core_grad > 1.3*mid_grad: {core_g} vs {mid_g}"
        assert seam < 1.20, f"Expected clean tile seam ratio <1.20, got {seam}"
        assert (out_dir / "selftest_frame0.png").is_file()
        assert (out_dir / "selftest_roi_core_4x.png").is_file()

        # Verify display_mosaic_step_index catches 2x2 block quantization (>1.5) vs smooth ramp (<1.15)
        mw, mh = 320, 288
        ys_m, xs_m = np.mgrid[0:mh, 0:mw].astype(np.float32)
        smooth_img = np.clip(128.0 + 45.0 * np.sin(2.0 * math.pi * xs_m / 24.0) + 45.0 * np.cos(2.0 * math.pi * ys_m / 24.0), 10.0, 245.0)
        # Replicate even 2x2 blocks to mimic raw hardware 2x2 FDM nearest blocks
        block_img = np.repeat(np.repeat(smooth_img[0::2, 0::2], 2, axis=0), 2, axis=1)
        m_smooth = compute_display_perceptual_metrics(
            [smooth_img, smooth_img], fov, 0.0, 0.0, mw, mh, disp_w=480, disp_h=432
        )
        m_block = compute_display_perceptual_metrics(
            [block_img, block_img], fov, 0.0, 0.0, mw, mh, disp_w=480, disp_h=432
        )
        print(
            f"MOSAIC-TEST: block_idx={m_block['display_mosaic_step_index']:.3f} "
            f"smooth_idx={m_smooth['display_mosaic_step_index']:.3f}"
        )
        assert m_block["display_mosaic_step_index"] > 1.50, f"Expected mosaic >1.50 on 2x2 blocks, got {m_block}"
        assert m_smooth["display_mosaic_step_index"] < 1.15, f"Expected mosaic <1.15 on smooth ramp, got {m_smooth}"

    print("VISUAL_SHIMMER_MTF SELF-TEST PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
