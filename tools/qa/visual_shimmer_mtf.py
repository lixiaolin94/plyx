#!/usr/bin/python3
"""
tools/qa/visual_shimmer_mtf.py — Deterministic On-Device Visual QA Analyzer for PLyx.

Reads a RAM-ring burst captured by XrSessionHost (`files/qa_burst/manifest.json` +
`frame_XX.raw` RGBA8 frames) and computes:
  1. Pure-rotation homography-stabilized temporal shimmer (sigma_shimmer) overall,
     on high-frequency edges (grates/vents), and per radial angular ring from gaze
     (0-10 deg, 10-20 deg, 20-35 deg, 35+ deg).
  2. Radial spatial gradient (MTF proxy) and core-to-periphery transition ratios.
  3. 32-px tile-boundary discontinuity ratio (detects FDM / custom-resolve bin seams).
  4. Dark-toe [1..32] unique quantization levels (verifies XR-2a lossless sRGB copy).
  5. Full-frame PNG, temporal shimmer heatmap PNG, and 4x zoomed ROI crop PNGs.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
from pathlib import Path

import numpy as np
from PIL import Image


def build_intrinsics(w: int, h: int, fov: dict) -> tuple[np.ndarray, np.ndarray]:
    tan_l = math.tan(float(fov["left"]))
    tan_r = math.tan(float(fov["right"]))
    tan_u = math.tan(float(fov["up"]))
    tan_d = math.tan(float(fov["down"]))
    # OpenXR convention: left < 0, right > 0, up > 0, down < 0
    # Image coords: x right (0..w), y down (0..h)
    span_x = max(1e-5, tan_r - tan_l)
    span_y = max(1e-5, tan_u - tan_d)
    fx = w / span_x
    fy = h / span_y
    cx = (-tan_l / span_x) * w
    cy = (tan_u / span_y) * h
    K = np.array([[fx, 0.0, cx], [0.0, fy, cy], [0.0, 0.0, 1.0]], dtype=np.float64)
    K_inv = np.linalg.inv(K)
    return K, K_inv


def rot_yaw_pitch(dyaw: float, dpitch: float) -> np.ndarray:
    # Camera right=+X, down=+Y, forward=+Z (image coordinates)
    # OpenXR right=+X, up=+Y, forward=-Z -> yaw around +Y_xr = around -Y_img;
    # pitch around +X_xr = around +X_img.
    cy, sy = math.cos(dyaw), math.sin(dyaw)
    cp, sp = math.cos(dpitch), math.sin(dpitch)
    Ry = np.array([[cy, 0.0, -sy], [0.0, 1.0, 0.0], [sy, 0.0, cy]], dtype=np.float64)
    Rx = np.array([[1.0, 0.0, 0.0], [0.0, cp, -sp], [0.0, sp, cp]], dtype=np.float64)
    return Ry @ Rx


def warp_luma_bilinear(img: np.ndarray, H_inv: np.ndarray,
                       xs_grid: np.ndarray, ys_grid: np.ndarray) -> np.ndarray:
    h, w = img.shape
    denom = H_inv[2, 0] * xs_grid + H_inv[2, 1] * ys_grid + H_inv[2, 2]
    src_x = (H_inv[0, 0] * xs_grid + H_inv[0, 1] * ys_grid + H_inv[0, 2]) / denom
    src_y = (H_inv[1, 0] * xs_grid + H_inv[1, 1] * ys_grid + H_inv[1, 2]) / denom

    x0 = np.floor(src_x).astype(np.int32)
    y0 = np.floor(src_y).astype(np.int32)
    wx = (src_x - x0).astype(np.float32)
    wy = (src_y - y0).astype(np.float32)

    x0c = np.clip(x0, 0, w - 1)
    x1c = np.clip(x0 + 1, 0, w - 1)
    y0c = np.clip(y0, 0, h - 1)
    y1c = np.clip(y0 + 1, 0, h - 1)

    v00 = img[y0c, x0c]
    v10 = img[y0c, x1c]
    v01 = img[y1c, x0c]
    v11 = img[y1c, x1c]

    return ((1.0 - wx) * (1.0 - wy) * v00 +
            wx * (1.0 - wy) * v10 +
            (1.0 - wx) * wy * v01 +
            wx * wy * v11)


def sobel_grad(luma: np.ndarray) -> np.ndarray:
    gx = (
        -luma[:-2, :-2] + luma[:-2, 2:]
        - 2.0 * luma[1:-1, :-2] + 2.0 * luma[1:-1, 2:]
        - luma[2:, :-2] + luma[2:, 2:]
    ) * 0.25
    gy = (
        -luma[:-2, :-2] - 2.0 * luma[:-2, 1:-1] - luma[:-2, 2:]
        + luma[2:, :-2] + 2.0 * luma[2:, 1:-1] + luma[2:, 2:]
    ) * 0.25
    mag = np.zeros_like(luma, dtype=np.float32)
    mag[1:-1, 1:-1] = np.sqrt(gx * gx + gy * gy)
    return mag


def save_zoom_crop(rgb: np.ndarray, cx: int, cy: int, box: int, scale: int, out_path: Path) -> None:
    h, w, _ = rgb.shape
    half = box // 2
    x0 = max(0, min(w - box, cx - half))
    y0 = max(0, min(h - box, cy - half))
    crop = rgb[y0:y0 + box, x0:x0 + box]
    im = Image.fromarray(crop, mode="RGB")
    im = im.resize((crop.shape[1] * scale, crop.shape[0] * scale), Image.NEAREST)
    im.save(out_path)


def resize_luma_bilinear(img: np.ndarray, dst_w: int, dst_h: int) -> np.ndarray:
    h, w = img.shape
    if w == dst_w and h == dst_h:
        return img.astype(np.float32, copy=False)
    xs = (np.arange(dst_w, dtype=np.float64) + 0.5) * (w / float(dst_w)) - 0.5
    ys = (np.arange(dst_h, dtype=np.float64) + 0.5) * (h / float(dst_h)) - 0.5
    x0 = np.floor(xs).astype(np.int32)
    y0 = np.floor(ys).astype(np.int32)
    wx = (xs - x0).astype(np.float32)[None, :]
    wy = (ys - y0).astype(np.float32)[:, None]
    x0c = np.clip(x0, 0, w - 1)
    x1c = np.clip(x0 + 1, 0, w - 1)
    y0c = np.clip(y0, 0, h - 1)
    y1c = np.clip(y0 + 1, 0, h - 1)
    top = (1.0 - wx) * img[y0c[:, None], x0c[None, :]] + wx * img[y0c[:, None], x1c[None, :]]
    bot = (1.0 - wx) * img[y1c[:, None], x0c[None, :]] + wx * img[y1c[:, None], x1c[None, :]]
    return ((1.0 - wy) * top + wy * bot).astype(np.float32)


def compute_display_perceptual_metrics(
    aligned_luma: list[np.ndarray],
    fov: dict,
    gaze_ndc_x: float,
    gaze_ndc_y: float,
    guest_w: int,
    guest_h: int,
    disp_w: int = 2176,
    disp_h: int = 2016,
) -> dict:
    """Evaluate mosaic block-stepping and marching-ants shimmer on a common display-equivalent grid."""
    disp_stack = np.stack([resize_luma_bilinear(f, disp_w, disp_h) for f in aligned_luma], axis=0)
    disp_mean = np.mean(disp_stack, axis=0)
    disp_std = np.std(disp_stack, axis=0)
    disp_grad = sobel_grad(disp_mean)

    K_d, _ = build_intrinsics(disp_w, disp_h, fov)
    fx, fy = K_d[0, 0], K_d[1, 1]
    cx, cy = K_d[0, 2], K_d[1, 2]
    px_per_deg = 0.5 * (fx + fy) * (math.pi / 180.0)

    ys_d, xs_d = np.mgrid[0:disp_h, 0:disp_w].astype(np.float64)
    gaze_px = (0.5 * (gaze_ndc_x + 1.0)) * disp_w
    gaze_py = (0.5 * (1.0 - gaze_ndc_y)) * disp_h
    ray_x = (xs_d - cx) / fx
    ray_y = (ys_d - cy) / fy
    g_rx = (gaze_px - cx) / fx
    g_ry = (gaze_py - cy) / fy
    dot = (ray_x * g_rx + ray_y * g_ry + 1.0) / (
        np.sqrt(ray_x * ray_x + ray_y * ray_y + 1.0) * math.sqrt(g_rx * g_rx + g_ry * g_ry + 1.0)
    )
    ang_d = np.degrees(np.arccos(np.clip(dot, -1.0, 1.0)))

    margin_x = max(32, int(round(32 * disp_w / max(1, guest_w))))
    margin_y = max(32, int(round(32 * disp_h / max(1, guest_h))))
    valid = np.zeros((disp_h, disp_w), dtype=bool)
    valid[margin_y:disp_h - margin_y, margin_x:disp_w - margin_x] = True
    valid &= (disp_mean > 0.5)

    # Angular-normalized foveal sharpness guardrail (luma / degree)
    core_m = valid & (ang_d < 10.0)
    foveal_grad_per_deg = float(np.mean(disp_grad[core_m]) * px_per_deg) if np.any(core_m) else 0.0

    # High-contrast thin-edge marching-ants P95 on display grid
    hc_edge = valid & ((disp_grad * px_per_deg) > 220.0)
    hc_core = hc_edge & (ang_d < 18.0)
    hc_periph = hc_edge & (ang_d >= 18.0)
    ants_core_p95 = float(np.percentile(disp_std[hc_core], 95)) if np.any(hc_core) else 0.0
    ants_periph_p95 = float(np.percentile(disp_std[hc_periph], 95)) if np.any(hc_periph) else 0.0

    # 2x2 FDM mosaic step index on mapped guest block boundaries vs interiors in periphery (ang >= 20 deg)
    # Local activity gate (grad > 2.0) excludes flat sky/walls from diluting block-step ratio.
    periph_tex = valid & (ang_d >= 20.0) & (disp_grad > 2.0)
    dx = np.abs(disp_mean[:, 1:] - disp_mean[:, :-1])
    dy = np.abs(disp_mean[1:, :] - disp_mean[:-1, :])

    # Guest texel coordinate at the midpoint between display pixels x and x+1:
    # pixel x center is (x + 0.5) * (guest_w / disp_w), so midpoint between x and x+1 is (x + 1.0) * (guest_w / disp_w).
    mid_sx = (np.arange(disp_w - 1, dtype=np.float64) + 1.0) * (float(guest_w) / float(disp_w))
    mid_sy = (np.arange(disp_h - 1, dtype=np.float64) + 1.0) * (float(guest_h) / float(disp_h))
    # 2x2 FDM block boundaries sit at even guest integer coords (0, 2, 4, ...); interiors sit at odd coords (1, 3, 5, ...).
    phase_x = np.mod(mid_sx, 2.0)
    phase_y = np.mod(mid_sy, 2.0)
    bx_1d = (phase_x < 0.35) | (phase_x > 1.65)
    ix_1d = np.abs(phase_x - 1.0) < 0.35
    by_1d = (phase_y < 0.35) | (phase_y > 1.65)
    iy_1d = np.abs(phase_y - 1.0) < 0.35

    pt_x = periph_tex[:, :-1] & periph_tex[:, 1:]
    pt_y = periph_tex[:-1, :] & periph_tex[1:, :]
    bx_mask = pt_x & bx_1d[None, :]
    ix_mask = pt_x & ix_1d[None, :]
    by_mask = pt_y & by_1d[:, None]
    iy_mask = pt_y & iy_1d[:, None]

    rx = (float(np.mean(dx[bx_mask])) / max(1e-3, float(np.mean(dx[ix_mask])))) if (np.any(bx_mask) and np.any(ix_mask)) else 1.0
    ry = (float(np.mean(dy[by_mask])) / max(1e-3, float(np.mean(dy[iy_mask])))) if (np.any(by_mask) and np.any(iy_mask)) else 1.0
    mosaic_idx = 0.5 * (rx + ry)

    return {
        "display_grid": f"{disp_w}x{disp_h}",
        "guest_grid": f"{guest_w}x{guest_h}",
        "display_mosaic_step_index": round(mosaic_idx, 4),
        "display_marching_ants_core_p95": round(ants_core_p95, 4),
        "display_marching_ants_periph_p95": round(ants_periph_p95, 4),
        "display_foveal_grad_per_deg": round(foveal_grad_per_deg, 2),
    }


def analyze_burst(burst_dir: Path, out_dir: Path, label: str, guest_res: tuple[int, int] | None = None) -> dict:
    manifest_path = burst_dir / "manifest.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"Missing manifest: {manifest_path}")

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    frames_meta = manifest.get("frames", [])
    if len(frames_meta) < 2:
        raise RuntimeError(f"Need >= 2 frames in {manifest_path}, found {len(frames_meta)}")

    w = int(frames_meta[0]["width"])
    h = int(frames_meta[0]["height"])
    fov = manifest.get("fov") or {"left": -0.9, "right": 0.9, "up": 0.85, "down": -0.85}
    K, K_inv = build_intrinsics(w, h, fov)

    # Load frames
    luma_frames: list[np.ndarray] = []
    rgb0: np.ndarray | None = None
    for idx, fm in enumerate(frames_meta):
        fw, fh = int(fm["width"]), int(fm["height"])
        if fw != w or fh != h:
            continue
        raw_path = burst_dir / fm["file"]
        raw = np.fromfile(raw_path, dtype=np.uint8)
        expected = fw * fh * 4
        if raw.size != expected:
            continue
        rgba = raw.reshape((fh, fw, 4))
        if rgb0 is None:
            rgb0 = rgba[:, :, :3].copy()
        y = (0.2126 * rgba[:, :, 0].astype(np.float32) +
             0.7152 * rgba[:, :, 1].astype(np.float32) +
             0.0722 * rgba[:, :, 2].astype(np.float32))
        luma_frames.append(y)

    if len(luma_frames) < 2 or rgb0 is None:
        raise RuntimeError("Fewer than 2 valid frames could be loaded")

    # Stabilize frames 1..N-1 onto frame 0 using exact pure-rotation homography.
    # Auto-pick sign convention between (+R, +R^T) that minimizes median residual vs frame 0
    # so any OpenXR/Source2 handedness nuance is guaranteed zero-error aligned!
    ys_grid, xs_grid = np.mgrid[0:h, 0:w].astype(np.float64)
    dy0 = float(frames_meta[0].get("delta_yaw_rad", 0.0))
    dp0 = float(frames_meta[0].get("delta_pitch_rad", 0.0))
    R0 = rot_yaw_pitch(dy0, dp0)

    # Probe sign on frame with largest angular delta
    probe_idx = max(
        range(1, len(luma_frames)),
        key=lambda i: abs(float(frames_meta[i].get("delta_yaw_rad", 0.0)) - dy0)
        + abs(float(frames_meta[i].get("delta_pitch_rad", 0.0)) - dp0),
    )
    best_sign = (1.0, 1.0)
    best_err = float("inf")
    m = 32
    ref_crop = luma_frames[0][m:h - m, m:w - m]
    dy_p = float(frames_meta[probe_idx].get("delta_yaw_rad", 0.0)) - dy0
    dp_p = float(frames_meta[probe_idx].get("delta_pitch_rad", 0.0)) - dp0
    if abs(dy_p) > 1e-6 or abs(dp_p) > 1e-6:
        for sy in (1.0, -1.0):
            for sp in (1.0, -1.0):
                R_rel = rot_yaw_pitch(sy * dy_p, sp * dp_p)
                H_inv = K @ R_rel @ K_inv
                w_probe = warp_luma_bilinear(luma_frames[probe_idx], H_inv, xs_grid, ys_grid)
                err = float(np.mean(np.abs(w_probe[m:h - m, m:w - m] - ref_crop)))
                if err < best_err:
                    best_err = err
                    best_sign = (sy, sp)

    unaligned_err = float(np.mean(np.abs(luma_frames[probe_idx][m:h - m, m:w - m] - ref_crop)))

    aligned = [luma_frames[0]]
    for i in range(1, len(luma_frames)):
        dy = best_sign[0] * (float(frames_meta[i].get("delta_yaw_rad", 0.0)) - dy0)
        dp = best_sign[1] * (float(frames_meta[i].get("delta_pitch_rad", 0.0)) - dp0)
        R_rel = rot_yaw_pitch(dy, dp)
        H_inv = K @ R_rel @ K_inv
        aligned.append(warp_luma_bilinear(luma_frames[i], H_inv, xs_grid, ys_grid))

    stack = np.stack(aligned, axis=0)
    mean_luma = np.mean(stack, axis=0)
    std_luma = np.std(stack, axis=0)
    grad_mean = sobel_grad(mean_luma)

    # Angular distance (degrees) from synthetic gaze center in frame 0
    gaze_ndc_x = float(frames_meta[0].get("gaze_ndc_x", 0.0))
    gaze_ndc_y = float(frames_meta[0].get("gaze_ndc_y", 0.0))
    gaze_px = (0.5 * (gaze_ndc_x + 1.0)) * w
    gaze_py = (0.5 * (1.0 - gaze_ndc_y)) * h
    fx, fy = K[0, 0], K[1, 1]
    cx_k, cy_k = K[0, 2], K[1, 2]

    ray_x = (xs_grid - cx_k) / fx
    ray_y = (ys_grid - cy_k) / fy
    g_rx = (gaze_px - cx_k) / fx
    g_ry = (gaze_py - cy_k) / fy
    dot = (ray_x * g_rx + ray_y * g_ry + 1.0) / (
        np.sqrt(ray_x * ray_x + ray_y * ray_y + 1.0) * math.sqrt(g_rx * g_rx + g_ry * g_ry + 1.0)
    )
    ang_deg = np.degrees(np.arccos(np.clip(dot, -1.0, 1.0)))

    valid_mask = np.zeros((h, w), dtype=bool)
    valid_mask[m:h - m, m:w - m] = True
    # Exclude pure-black hidden-area-mesh pixels
    valid_mask &= (mean_luma > 0.5)
    edge_mask = valid_mask & (grad_mean > 12.0)

    rings = [
        ("core_0_10", 0.0, 10.0),
        ("trans_10_20", 10.0, 20.0),
        ("mid_20_35", 20.0, 35.0),
        ("far_35_plus", 35.0, 90.0),
    ]
    ring_metrics = {}
    for rname, lo, hi in rings:
        rm = valid_mask & (ang_deg >= lo) & (ang_deg < hi)
        em = edge_mask & (ang_deg >= lo) & (ang_deg < hi)
        ring_metrics[rname] = {
            "pixels": int(np.sum(rm)),
            "shimmer_sigma_mean": round(float(np.mean(std_luma[rm])), 4) if np.any(rm) else 0.0,
            "shimmer_sigma_p95": round(float(np.percentile(std_luma[rm], 95)), 4) if np.any(rm) else 0.0,
            "edge_shimmer_mean": round(float(np.mean(std_luma[em])), 4) if np.any(em) else 0.0,
            "grad_mean": round(float(np.mean(grad_mean[rm])), 4) if np.any(rm) else 0.0,
            "grad_p90": round(float(np.percentile(grad_mean[rm], 90)), 4) if np.any(rm) else 0.0,
        }

    core_grad = max(1e-4, ring_metrics["core_0_10"]["grad_mean"])
    trans_ratio = ring_metrics["trans_10_20"]["grad_mean"] / core_grad
    mid_ratio = ring_metrics["mid_20_35"]["grad_mean"] / core_grad

    # 32-px tile-boundary discontinuity check
    diff_x = np.abs(luma_frames[0][m:h - m, 1:] - luma_frames[0][m:h - m, :-1])
    b_cols = [c for c in range(32, w - 32, 32)]
    i_cols = [c + 16 for c in b_cols if c + 16 < w - 1]
    seam_b = float(np.mean(diff_x[:, [c - 1 for c in b_cols]])) if b_cols else 0.0
    seam_i = float(np.mean(diff_x[:, [c - 1 for c in i_cols]])) if i_cols else 1e-4
    tile_seam_ratio = seam_b / max(1e-4, seam_i)

    # Dark-toe [1..32] unique quantization levels (XR-2a lossless sRGB proof)
    luma_u8 = np.rint(luma_frames[0]).astype(np.uint8)
    dark_vals = luma_u8[(luma_u8 >= 1) & (luma_u8 <= 32)]
    dark_unique = int(np.unique(dark_vals).size) if dark_vals.size > 0 else 0
    # Also check raw R, G, B channel unique levels in [1..32]
    dark_rgb_unique = {}
    for ch_idx, ch_name in enumerate(("r", "g", "b")):
        ch = rgb0[:, :, ch_idx]
        dv = ch[(ch >= 1) & (ch <= 32)]
        dark_rgb_unique[ch_name] = int(np.unique(dv).size) if dv.size > 0 else 0

    # Save visual artifacts
    out_dir.mkdir(parents=True, exist_ok=True)
    Image.fromarray(rgb0, mode="RGB").save(out_dir / f"{label}_frame0.png")

    # Shimmer heatmap (scaled: sigma=12 -> 255)
    heat = np.clip(std_luma * (255.0 / 12.0), 0, 255).astype(np.uint8)
    heat_rgb = np.stack([heat, np.clip(heat * 0.5, 0, 255).astype(np.uint8), (255 - heat) // 4], axis=-1)
    Image.fromarray(heat_rgb, mode="RGB").save(out_dir / f"{label}_shimmer_heat.png")

    # 4x zoomed 160x160 crops: center (0 deg), transition (~15 deg right), periphery (~27 deg right)
    save_zoom_crop(rgb0, int(gaze_px), int(gaze_py), 160, 4, out_dir / f"{label}_roi_core_4x.png")
    save_zoom_crop(rgb0, int(gaze_px + fx * math.tan(math.radians(15.0))), int(gaze_py),
                   160, 4, out_dir / f"{label}_roi_trans15_4x.png")
    save_zoom_crop(rgb0, int(gaze_px + fx * math.tan(math.radians(27.0))), int(gaze_py),
                   160, 4, out_dir / f"{label}_roi_periph27_4x.png")

    guest_w = int(frames_meta[0].get("guest_width", w))
    guest_h = int(frames_meta[0].get("guest_height", h))
    if guest_res is not None:
        guest_w, guest_h = guest_res
    disp_metrics = compute_display_perceptual_metrics(
        aligned, fov, gaze_ndc_x, gaze_ndc_y, guest_w, guest_h,
        disp_w=max(w, 2176) if w >= 1024 else w,
        disp_h=max(h, 2016) if h >= 1024 else h,
    )

    report = {
        "label": label,
        "frames_analyzed": len(luma_frames),
        "width": w,
        "height": h,
        "guest_width": guest_w,
        "guest_height": guest_h,
        "refresh_hz": manifest.get("refresh_hz", 72.0),
        "gaze_vergence_diopters": manifest.get("gaze_vergence_diopters", 0.0),
        "homography_sign": list(best_sign),
        "homography_probe_unaligned_mae": round(unaligned_err, 4),
        "homography_probe_aligned_mae": round(best_err if math.isfinite(best_err) else unaligned_err, 4),
        "overall_shimmer_sigma_mean": round(float(np.mean(std_luma[valid_mask])), 4),
        "overall_edge_shimmer_mean": round(float(np.mean(std_luma[edge_mask])), 4) if np.any(edge_mask) else 0.0,
        "rings": ring_metrics,
        "transition_grad_ratio_10_20_vs_core": round(trans_ratio, 4),
        "periphery_grad_ratio_20_35_vs_core": round(mid_ratio, 4),
        "tile_32px_seam_ratio": round(tile_seam_ratio, 4),
        "dark_toe_luma_unique_1_32": dark_unique,
        "dark_toe_rgb_unique_1_32": dark_rgb_unique,
        **disp_metrics,
    }
    (out_dir / f"{label}_vq_report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze PLyx QA visual burst for shimmer, MTF, and dark-toe quantization.")
    ap.add_argument("burst_dir", type=Path, help="Directory containing manifest.json and frame_XX.raw")
    ap.add_argument("--out", type=Path, required=True, help="Output directory for JSON report and ROI PNGs")
    ap.add_argument("--label", type=str, default="run", help="Label prefix for outputs")
    ap.add_argument("--guest-res", type=str, default="", help="Optional guest render WxH for mapped FDM block metrics")
    args = ap.parse_args()

    guest_res = None
    if args.guest_res and "x" in args.guest_res.lower():
        parts = args.guest_res.lower().split("x", 1)
        guest_res = (int(parts[0]), int(parts[1]))

    rep = analyze_burst(args.burst_dir, args.out, args.label, guest_res=guest_res)
    print(json.dumps(rep, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
