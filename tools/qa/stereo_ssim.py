#!/usr/bin/env python3
"""Independent SSIM / PSNR recomputation of stereo eye dumps.

Run with: uv run --with numpy --with pillow --with scikit-image tools/qa/stereo_ssim.py A.png B.png [...pairs]
Pairs are consumed two at a time. Uses skimage structural_similarity on 8-bit luma
(Rec.601), win 7, plus full-RGB channel_axis SSIM, plus crop to engine eye bounds
(0.963 x 0.960) to exclude the margins.
"""
import hashlib
import sys
import numpy as np
from PIL import Image
from skimage.metrics import structural_similarity as ssim, peak_signal_noise_ratio as psnr


def load(p):
    im = np.asarray(Image.open(p).convert("RGB"), dtype=np.uint8)
    h, w, _ = im.shape
    return im[: int(h * 0.960), : int(w * 0.963)]


def luma(im):
    return (0.299 * im[..., 0] + 0.587 * im[..., 1] + 0.114 * im[..., 2]).astype(np.float64)


args = sys.argv[1:]
for a, b in zip(args[0::2], args[1::2]):
    A, B = load(a), load(b)
    same = hashlib.sha256(open(a, "rb").read()).hexdigest() == hashlib.sha256(open(b, "rb").read()).hexdigest()
    s_l = ssim(luma(A), luma(B), data_range=255.0)
    s_rgb = ssim(A, B, channel_axis=2, data_range=255)
    p = psnr(A, B, data_range=255)
    d = np.abs(A.astype(int) - B.astype(int)).max(axis=2)
    th, tw = d.shape[0] // 8, d.shape[1] // 8
    tiles = [d[i * th:(i + 1) * th, j * tw:(j + 1) * tw].mean() for i in range(8) for j in range(8)]
    darkA = (luma(A) < 4).mean()
    darkB = (luma(B) < 4).mean()
    print(f"{a.split('/')[-1]} vs {b.split('/')[-1]}: identical_file={same} ssim_luma={s_l:.6f} ssim_rgb={s_rgb:.6f} "
          f"psnr={p:.2f}dB px>16={(d > 16).mean() * 100:.3f}% worst_tile_mad={max(tiles):.2f} near_black A={darkA * 100:.2f}% B={darkB * 100:.2f}%")
