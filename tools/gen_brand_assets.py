#!/usr/bin/env python3
"""
tools/gen_brand_assets.py — Deterministic pure-vector SVG brand asset generator for PLyx.

Reproduces the exact procedural waiting/loading lockup from PicoHostActivity.java:
  - Eyebrow: "HALF-LIFE: ALYX FOR PICO SPACE PRO" (#C8C3BC @ 0.839 opacity),
    outlined to pure SVG Bezier <path> curves (zero <text> font-fallback drift).
  - Wordmark: Custom geometric "PLyx" (#F2EFEA P/L/x + #D25222 inverted-lambda y).

Outputs:
  - docs/assets/plyx-banner.svg  (1280x440 pure #000000 hero cover for README.md / README-CN.md)
  - docs/assets/plyx-lockup.svg  (680x260 transparent-background lockup for future GitHub Pages)
"""

from __future__ import annotations

import argparse
import math
import re
import sys
from pathlib import Path

EYEBROW_TITLE = "HALF-LIFE: ALYX FOR PICO SPACE PRO"
COLOR_WORDMARK = "#F2EFEA"
COLOR_RUST_Y = "#D25222"
COLOR_EYEBROW = "#C8C3BC"
OPACITY_EYEBROW = 214.0 / 255.0

# Exact 12-vertex silhouette of PLyx app icon's lambda (bbox x:218..789, y:197..795),
# matching PicoHostActivity.java LAMBDA_UPRIGHT verbatim.
LAMBDA_UPRIGHT: tuple[tuple[float, float], ...] = (
    (337.0, 197.0),
    (498.0, 197.0),
    (683.0, 682.0),
    (757.0, 654.0),
    (789.0, 738.0),
    (615.0, 795.0),
    (495.0, 480.0),
    (325.0, 766.0),
    (218.0, 766.0),
    (456.0, 376.0),
    (428.0, 286.0),
    (337.0, 286.0),
)

DEFAULT_FONT_CANDIDATES = (
    "/Applications/Android Studio.app/Contents/plugins/design-tools/resources/layoutlib/data/fonts/RobotoStatic-Regular.ttf",
    "/Applications/Android Studio.app/Contents/plugins/design-tools/resources/layoutlib/data/fonts/Roboto-Regular.ttf",
    "/usr/share/fonts/truetype/roboto/unhinted/RobotoTTF/Roboto-Regular.ttf",
    "/System/Library/Fonts/Supplemental/Arial.ttf",
)

FLOAT_RE = re.compile(r"-?\d+\.\d+")


def _fmt(v: float) -> str:
    s = f"{v:.2f}".rstrip("0").rstrip(".")
    return "0" if s == "-0" else s


def _compact_path_data(d: str) -> str:
    return FLOAT_RE.sub(lambda m: _fmt(float(m.group(0))), d)


def _resolve_font(explicit: Path | None) -> Path:
    if explicit is not None:
        if not explicit.is_file():
            raise FileNotFoundError(f"Font not found: {explicit}")
        return explicit
    for cand in DEFAULT_FONT_CANDIDATES:
        p = Path(cand)
        if p.is_file():
            return p
    raise FileNotFoundError(
        "No sans-serif TrueType font found; pass --font /path/to/Roboto-Regular.ttf"
    )


def build_eyebrow_path(
    font_path: Path, text: str, cx: float, eyebrow_cy: float, cap_h: float
) -> str:
    from fontTools.pens.svgPathPen import SVGPathPen
    from fontTools.pens.transformPen import TransformPen
    from fontTools.ttLib import TTFont

    tt = TTFont(str(font_path))
    upm = float(tt["head"].unitsPerEm)
    ascent = float(tt["hhea"].ascent)
    descent = float(tt["hhea"].descent)
    cmap = tt.getBestCmap()
    gset = tt.getGlyphSet()
    hmtx = tt["hmtx"].metrics

    scale_ratio = cap_h / 122.0
    text_size = 13.5 * scale_ratio
    tracking = 3.8 * scale_ratio
    s = text_size / upm

    # Matches Android Paint.getFontMetrics() centeredBaselineY(eyebrow_cy, paint)
    eyebrow_baseline = eyebrow_cy + ((ascent + descent) * 0.5 / upm) * text_size

    advances: list[float] = []
    glyph_names: list[str] = []
    for ch in text:
        gname = cmap[ord(ch)]
        glyph_names.append(gname)
        advances.append(float(hmtx[gname][0]) * s)

    total_w = sum(advances) + tracking * max(0, len(text) - 1)
    cur_x = cx - total_w * 0.5

    parts: list[str] = []
    for ch, gname, adv in zip(text, glyph_names, advances):
        if ch != " ":
            svg_pen = SVGPathPen(gset)
            tpen = TransformPen(svg_pen, (s, 0.0, 0.0, -s, cur_x, eyebrow_baseline))
            gset[gname].draw(tpen)
            cmds = svg_pen.getCommands()
            if cmds:
                parts.append(_compact_path_data(cmds))
        cur_x += adv + tracking

    return " ".join(parts)


def build_wordmark_paths(cx: float, baseline_y: float, cap_h: float) -> dict[str, str]:
    y_scale = (cap_h * 1.05) / 598.0
    sw = 93.0 * y_scale
    x_h = cap_h * 0.77
    top_y = baseline_y - cap_h
    x_top_y = baseline_y - x_h

    w_p = cap_h * 0.65
    w_l = cap_h * 0.54
    w_y = 571.0 * y_scale
    w_x = x_h * 0.88

    g_pl = cap_h * 0.125
    g_ly = -cap_h * 0.015
    g_yx = cap_h * 0.075

    total_w = w_p + g_pl + w_l + g_ly + w_y + g_yx + w_x
    cur_x = cx - total_w * 0.5

    # --- 'P' (even-odd outer + inner bowl counter) ---
    x0 = cur_x
    bowl_h = cap_h * 0.56
    r_outer = bowl_h * 0.5
    r_inner = max(2.0, r_outer - sw)
    straight_w = max(sw * 0.6, w_p - r_outer)
    p_path = (
        f"M{_fmt(x0)} {_fmt(baseline_y)}"
        f"L{_fmt(x0)} {_fmt(top_y)}"
        f"L{_fmt(x0 + straight_w)} {_fmt(top_y)}"
        f"A{_fmt(r_outer)} {_fmt(r_outer)} 0 0 1 {_fmt(x0 + straight_w)} {_fmt(top_y + bowl_h)}"
        f"L{_fmt(x0 + sw)} {_fmt(top_y + bowl_h)}"
        f"L{_fmt(x0 + sw)} {_fmt(baseline_y)}Z"
        f"M{_fmt(x0 + sw)} {_fmt(top_y + sw)}"
        f"L{_fmt(x0 + straight_w)} {_fmt(top_y + sw)}"
        f"A{_fmt(r_inner)} {_fmt(r_inner)} 0 0 1 {_fmt(x0 + straight_w)} {_fmt(top_y + bowl_h - sw)}"
        f"L{_fmt(x0 + sw)} {_fmt(top_y + bowl_h - sw)}Z"
    )
    cur_x += w_p + g_pl

    # --- 'L' ---
    x0 = cur_x
    l_path = (
        f"M{_fmt(x0)} {_fmt(top_y)}"
        f"L{_fmt(x0 + sw)} {_fmt(top_y)}"
        f"L{_fmt(x0 + sw)} {_fmt(baseline_y - sw)}"
        f"L{_fmt(x0 + w_l)} {_fmt(baseline_y - sw)}"
        f"L{_fmt(x0 + w_l)} {_fmt(baseline_y)}"
        f"L{_fmt(x0)} {_fmt(baseline_y)}Z"
    )
    cur_x += w_l + g_ly

    # --- Inverted-lambda 'y' ---
    y_origin_y = x_top_y - 29.0 * y_scale
    y_cmds: list[str] = []
    for idx, (lx, ly) in enumerate(LAMBDA_UPRIGHT):
        nx = cur_x + (lx - 218.0) * y_scale
        ny = y_origin_y + (795.0 - ly) * y_scale
        prefix = "M" if idx == 0 else "L"
        y_cmds.append(f"{prefix}{_fmt(nx)} {_fmt(ny)}")
    y_path = "".join(y_cmds) + "Z"
    cur_x += w_y + g_yx

    # --- 'x' (two optically matched diagonal strokes) ---
    x0 = cur_x
    sw_x = sw * 0.94
    angle = math.atan2(x_h, w_x - sw_x)
    h_slice = sw_x / math.sin(angle)
    x1_path = (
        f"M{_fmt(x0)} {_fmt(x_top_y)}"
        f"L{_fmt(x0 + h_slice)} {_fmt(x_top_y)}"
        f"L{_fmt(x0 + w_x)} {_fmt(baseline_y)}"
        f"L{_fmt(x0 + w_x - h_slice)} {_fmt(baseline_y)}Z"
    )
    x2_path = (
        f"M{_fmt(x0 + w_x - h_slice)} {_fmt(x_top_y)}"
        f"L{_fmt(x0 + w_x)} {_fmt(x_top_y)}"
        f"L{_fmt(x0 + h_slice)} {_fmt(baseline_y)}"
        f"L{_fmt(x0)} {_fmt(baseline_y)}Z"
    )

    return {
        "p": p_path,
        "l": l_path,
        "y": y_path,
        "x1": x1_path,
        "x2": x2_path,
    }


def render_svg(
    font_path: Path,
    width: int,
    height: int,
    cap_h: float,
    with_black_card: bool,
    title: str,
) -> str:
    cx = width * 0.5
    baseline_y = height * 0.5 + 0.61 * cap_h
    eyebrow_cy = baseline_y - (160.0 / 122.0) * cap_h

    eyebrow_d = build_eyebrow_path(font_path, EYEBROW_TITLE, cx, eyebrow_cy, cap_h)
    wm = build_wordmark_paths(cx, baseline_y, cap_h)

    lines: list[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}" role="img" aria-label="{title}">',
        f"  <title>{title}</title>",
    ]
    if with_black_card:
        lines.append(f'  <rect width="{width}" height="{height}" rx="16" fill="#000000"/>')
        lines.append(
            f'  <rect x="0.5" y="0.5" width="{width - 1}" height="{height - 1}" rx="15.5" fill="none" stroke="#FFFFFF" stroke-opacity="0.08"/>'
        )
    lines.extend(
        [
            f'  <path fill="{COLOR_EYEBROW}" fill-opacity="{OPACITY_EYEBROW:.3f}" d="{eyebrow_d}"/>',
            f'  <g fill="{COLOR_WORDMARK}">',
            f'    <path fill-rule="evenodd" d="{wm["p"]}"/>',
            f'    <path d="{wm["l"]}"/>',
            f'    <path d="{wm["x1"]}"/>',
            f'    <path d="{wm["x2"]}"/>',
            "  </g>",
            f'  <path fill="{COLOR_RUST_Y}" d="{wm["y"]}"/>',
            "</svg>",
            "",
        ]
    )
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate pure-vector PLyx SVG brand assets")
    ap.add_argument("--font", type=Path, default=None, help="Path to Roboto-Regular.ttf (or compatible sans-serif TTF)")
    ap.add_argument(
        "--out-dir",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "docs" / "assets",
        help="Output directory (default: docs/assets)",
    )
    args = ap.parse_args()

    font_path = _resolve_font(args.font)
    args.out_dir.mkdir(parents=True, exist_ok=True)

    banner_svg = render_svg(
        font_path=font_path,
        width=1280,
        height=440,
        cap_h=148.0,
        with_black_card=True,
        title="PLyx — Half-Life: Alyx for PICO Space Pro",
    )
    lockup_svg = render_svg(
        font_path=font_path,
        width=680,
        height=260,
        cap_h=122.0,
        with_black_card=False,
        title="PLyx — Half-Life: Alyx for PICO Space Pro",
    )

    banner_p = args.out_dir / "plyx-banner.svg"
    lockup_p = args.out_dir / "plyx-lockup.svg"
    banner_p.write_text(banner_svg, encoding="utf-8")
    lockup_p.write_text(lockup_svg, encoding="utf-8")

    print(f"[brand] font={font_path}")
    print(f"[brand] wrote {banner_p} ({banner_p.stat().st_size} bytes)")
    print(f"[brand] wrote {lockup_p} ({lockup_p.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
