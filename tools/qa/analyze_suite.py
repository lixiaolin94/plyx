#!/usr/bin/env python3
"""Analyze PLyx (org.plyx.runtime S5) benchmark & QA runs.

Reads raw per-run artifacts (run_meta.json, hlvr.log, host.log, s5_logcat.txt,
s4_host_metrics.json, telemetry.tsv, proc_meminfo_*.txt, phase1_checks.json,
save_integrity.json, optional screenshots / visual_check metadata) and emits
structured JSON (suite_summary.json) + Markdown report (WAVE6_SUITE_REPORT.md /
custom --out-md).

Hardening (Wave 6 / Opus N-M3, H3, N-H4, L7):
- Enforces explicit strict 72 Hz gates (`wave6-strict-72hz-v1`, honestly named
  separately from historical legacy M5 diagnostics):
    * steady-state post-warmup fps_p50 >= 71.0
    * steady-state post-warmup fps_p1 >= 60.0
    * pose-to-submit p2s_p50_ms <= 22.0
    * hlvr_rss_peak_kb > 0 and <= 10_800_000 (proves hlvr PID telemetry works)
    * repeat_ratio <= 0.05 (repeated_frames / total_frames)
    * cool33 == 0, MemAvailable >= 1200 MiB, audio_active_underruns == 0,
      crash_or_panic == 0
    * no unrecovered submit stall AND transient submit_stall_300ms count == 0
      outside map load (with total stall duration == 0 ms)
    * when screenshot PNGs or screenshot JSON metadata exist, non-black pixel
      percentage >= 5.0% and black-tile ratio <= 95.0%
- Reports synthetic frame_time_ms = 1000.0 / delivered_fps explicitly documented
  as a 1 Hz window-derived synthetic inverse-FPS metric (Opus L7), separate from
  engine-reported frame_ms / worst_ms.
- Requires guest-side `[XRIZER_INPUT_EDGE]` evidence with monotonic `ts_us`
  timestamps AND per-stimulus action matching (`teleport`, `showinventory`,
  `togglemenu`) for Phase 3 controller E2E verification (Opus H3).

Compatible with tools/qa/telemetry_recompute.py raw artifact layout.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import statistics
import struct
import sys
import zlib
from pathlib import Path
from typing import Any

PERF_RE = re.compile(r"\[(?:xrizer|OpenVR-Shim)\] PERF (.*)")
KV_RE = re.compile(r"(\w+)=([-0-9.]+)")
HOST_PERF_RE = re.compile(r"\[HOST_PERF\] (.*)")
S4_PERF_RE = re.compile(
    r"S4_PERF\s+mode=\S+\s+fps=([0-9.]+).*?"
    r"host_added_ms\[p50=([0-9.]+)\s+p99=([0-9.]+).*?\]\s+"
    r"p2s_ms\[p50=([0-9.]+)\s+p99=([0-9.]+)\]\s+guest_ms_p50=([0-9.]+)"
)
ICD_RE = re.compile(r"\[(?:PLyx|S5)\].*(?:Vulkan ICD|Engine Vulkan):.*")
TEST_INJECT_RE = re.compile(
    r"S4_TEST_INJECT\s+idx=(\d+)\s+hand=(\d+)\s+btn=(0x[0-9a-fA-F]+|\d+)\s+"
    r"trig=([-0-9.]+)\s+grip=([-0-9.]+)\s+stick=\(([-0-9.]+),([-0-9.]+)\)"
)
CTRL_VEL_RE = re.compile(r"S4_CTRL_VEL\s+.*")
CTRL_DELTA_RE = re.compile(r"S4_CTRL_GRIP_AIM_DELTA\s+.*")
XRIZER_INPUT_EDGE_RE = re.compile(
    r"\[XRIZER_INPUT_EDGE\]\s+action=(\S+)\s+hand=(L|R|ANY)\s+"
    r"active=([01])\s+state=([01])\s+origin=(L|R|0)"
    r"(?:\s+ts_us=(\d+))?"
)
XRIZER_RECENTER_RE = re.compile(r"\[XRIZER_RECENTER\]\s+.*")
LOADING_TRANSITION_RE = re.compile(
    r"S4_LOADING_TRANSITION\s+state=(enter|exit)\s+reason=(\S+)\s+duration_ms=(\d+)"
)

GATE_SPEC_VERSION = "wave6-strict-72hz-v1"
SYNTHETIC_FRAME_TIME_NOTE = (
    "Synthetic frame_time_ms = 1000.0 / delivered_fps computed per 1 Hz steady-state "
    "window (inverse window FPS, NOT per-frame GPU timestamp; see engine_ms/frame_ms/"
    "worst_ms for engine-measured frame durations; Opus L7)."
)


def pct(vals: list[float], p: float) -> float | None:
    if not vals:
        return None
    s = sorted(vals)
    k = (len(s) - 1) * p / 100.0
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return round(s[lo] + (s[hi] - s[lo]) * (k - lo), 3)


def parse_kvs(text: str) -> dict[str, float]:
    out: dict[str, float] = {}
    for k, v in KV_RE.findall(text):
        try:
            out[k] = float(v)
        except ValueError:
            pass
    return out


def parse_meminfo(path: Path) -> dict[str, float]:
    out: dict[str, float] = {}
    if not path.is_file():
        return out
    for line in path.read_text(errors="replace").splitlines():
        m = re.match(r"^(\w+):\s+(\d+)", line)
        if m:
            out[m.group(1)] = round(int(m.group(2)) / 1024.0, 2)
    return out


def parse_telemetry(path: Path) -> list[dict[str, float]]:
    if not path.is_file():
        return []
    lines = [ln for ln in path.read_text(errors="replace").splitlines() if ln.strip()]
    if len(lines) < 2:
        return []
    hdr = lines[0].split("\t")
    rows: list[dict[str, float]] = []
    for ln in lines[1:]:
        parts = ln.split("\t")
        if len(parts) != len(hdr):
            continue
        row: dict[str, float] = {}
        for k, v in zip(hdr, parts):
            try:
                row[k] = float(v)
            except ValueError:
                pass
        rows.append(row)
    return rows


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def inspect_png_black_metrics(png_path: Path, threshold: int = 4) -> dict[str, Any] | None:
    """Compute non_black_pct and 8x8-grid black_tile_pct for a PNG screenshot."""
    try:
        from PIL import Image  # type: ignore

        with Image.open(png_path) as im:
            rgb = im.convert("RGB")
            w, h = rgb.size
            if w <= 0 or h <= 0:
                return None
            # Downsample very large frames via stride for speed while staying representative
            step = max(1, min(w, h) // 256)
            px = rgb.load()
            non_black = 0
            total = 0
            grid = 8
            tile_non_black = [[0] * grid for _ in range(grid)]
            tile_total = [[0] * grid for _ in range(grid)]
            for y in range(0, h, step):
                ty = min(grid - 1, (y * grid) // h)
                for x in range(0, w, step):
                    tx = min(grid - 1, (x * grid) // w)
                    r, g, b = px[x, y]
                    total += 1
                    tile_total[ty][tx] += 1
                    if max(r, g, b) > threshold:
                        non_black += 1
                        tile_non_black[ty][tx] += 1
            black_tiles = sum(
                1
                for ty in range(grid)
                for tx in range(grid)
                if tile_total[ty][tx] > 0 and tile_non_black[ty][tx] == 0
            )
            active_tiles = sum(
                1 for ty in range(grid) for tx in range(grid) if tile_total[ty][tx] > 0
            )
            return {
                "path": str(png_path.name),
                "width": w,
                "height": h,
                "non_black_pct": round(100.0 * non_black / total, 3) if total else 0.0,
                "black_tile_pct": round(100.0 * black_tiles / active_tiles, 3) if active_tiles else 100.0,
            }
    except ImportError:
        pass
    except Exception:
        return None

    # Pure-Python fallback for 8-bit RGB/RGBA/Grayscale PNGs
    try:
        data = png_path.read_bytes()
        if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
            return None
        pos = 8
        w = h = bit_depth = color_type = 0
        idat = bytearray()
        while pos + 12 <= len(data):
            length, ctype = struct.unpack(">I4s", data[pos : pos + 8])
            pos += 8
            cdata = data[pos : pos + length]
            pos += length + 4
            if ctype == b"IHDR":
                w, h, bit_depth, color_type, _, _, interlace = struct.unpack(">IIBBBBB", cdata)
                if bit_depth != 8 or interlace != 0 or color_type not in (0, 2, 6):
                    return None
            elif ctype == b"IDAT":
                idat.extend(cdata)
            elif ctype == b"IEND":
                break
        if w <= 0 or h <= 0 or not idat:
            return None
        bpp = {0: 1, 2: 3, 6: 4}[color_type]
        raw = zlib.decompress(bytes(idat))
        stride = w * bpp
        prev = bytearray(stride)
        non_black = 0
        total = 0
        grid = 8
        tile_non_black = [[0] * grid for _ in range(grid)]
        tile_total = [[0] * grid for _ in range(grid)]
        step_x = max(1, w // 256)
        idx = 0
        for y in range(h):
            ftype = raw[idx]
            idx += 1
            row = bytearray(raw[idx : idx + stride])
            idx += stride
            if ftype == 1:
                for i in range(bpp, stride):
                    row[i] = (row[i] + row[i - bpp]) & 0xFF
            elif ftype == 2:
                for i in range(stride):
                    row[i] = (row[i] + prev[i]) & 0xFF
            elif ftype == 3:
                for i in range(stride):
                    a = row[i - bpp] if i >= bpp else 0
                    row[i] = (row[i] + ((a + prev[i]) >> 1)) & 0xFF
            elif ftype == 4:
                for i in range(stride):
                    a = row[i - bpp] if i >= bpp else 0
                    b = prev[i]
                    c = prev[i - bpp] if i >= bpp else 0
                    row[i] = (row[i] + _paeth(a, b, c)) & 0xFF
            prev = row
            ty = min(grid - 1, (y * grid) // h)
            for x in range(0, w, step_x):
                off = x * bpp
                val = row[off] if bpp == 1 else max(row[off], row[off + 1], row[off + 2])
                tx = min(grid - 1, (x * grid) // w)
                total += 1
                tile_total[ty][tx] += 1
                if val > threshold:
                    non_black += 1
                    tile_non_black[ty][tx] += 1
        black_tiles = sum(
            1
            for ty in range(grid)
            for tx in range(grid)
            if tile_total[ty][tx] > 0 and tile_non_black[ty][tx] == 0
        )
        active_tiles = sum(
            1 for ty in range(grid) for tx in range(grid) if tile_total[ty][tx] > 0
        )
        return {
            "path": str(png_path.name),
            "width": w,
            "height": h,
            "non_black_pct": round(100.0 * non_black / total, 3) if total else 0.0,
            "black_tile_pct": round(100.0 * black_tiles / active_tiles, 3) if active_tiles else 100.0,
        }
    except Exception:
        return None


def analyze_screenshots(run_dir: Path, meta: dict[str, Any], hm: dict[str, Any]) -> dict[str, Any] | None:
    """Inspect screenshot JSON metadata or captured PNGs for black-screen / black-tile defects (Opus N-M3)."""
    entries: list[dict[str, Any]] = []

    def ingest_meta_obj(obj: Any, label: str) -> None:
        if isinstance(obj, dict):
            nb = obj.get("non_black_pct")
            bp = obj.get("black_pct")
            bt = obj.get("black_tile_pct")
            if nb is None and isinstance(bp, (int, float)):
                nb = round(100.0 - float(bp), 3)
            if nb is not None or bt is not None:
                entries.append(
                    {
                        "source": label,
                        "non_black_pct": float(nb) if nb is not None else None,
                        "black_tile_pct": float(bt) if bt is not None else None,
                    }
                )
            elif isinstance(obj.get("frames"), list):
                for i, item in enumerate(obj["frames"]):
                    ingest_meta_obj(item, f"{label}[{i}]")
        elif isinstance(obj, list):
            for i, item in enumerate(obj):
                ingest_meta_obj(item, f"{label}[{i}]")

    for jname in ("screenshot_stats.json", "frame_stats.json", "visual_check.json", "screenshots.json"):
        jp = run_dir / jname
        if jp.is_file() and jp.stat().st_size > 0:
            try:
                ingest_meta_obj(json.loads(jp.read_text(errors="replace")), jname)
            except Exception:
                pass

    if "screenshots" in meta:
        ingest_meta_obj(meta["screenshots"], "run_meta.screenshots")
    if "screenshots" in hm:
        ingest_meta_obj(hm["screenshots"], "s4_host_metrics.screenshots")

    png_candidates: list[Path] = []
    for folder in (run_dir, run_dir / "frames", run_dir / "screenshots"):
        if folder.is_dir():
            for p in sorted(folder.glob("*.png")):
                if not p.name.startswith("hud_"):
                    png_candidates.append(p)

    for png in png_candidates:
        m = inspect_png_black_metrics(png)
        if m is not None:
            entries.append({"source": f"png:{m['path']}", **m})

    if not entries:
        return None

    nb_vals = [e["non_black_pct"] for e in entries if e.get("non_black_pct") is not None]
    bt_vals = [e["black_tile_pct"] for e in entries if e.get("black_tile_pct") is not None]
    min_nb = round(min(nb_vals), 3) if nb_vals else None
    max_bt = round(max(bt_vals), 3) if bt_vals else None

    nb_ok = (min_nb is None) or (min_nb >= 5.0)
    bt_ok = (max_bt is None) or (max_bt <= 95.0)
    passed = nb_ok and bt_ok and (min_nb is not None or max_bt is not None)
    return {
        "samples_checked": len(entries),
        "min_non_black_pct": min_nb,
        "max_black_tile_pct": max_bt,
        "pass": passed,
        "entries": entries[:16],
    }


def analyze_controller_e2e(
    hl_lines: list[str],
    logcat_lines: list[str],
    meta: dict[str, Any],
) -> dict[str, Any]:
    injects: list[dict[str, Any]] = []
    for line in logcat_lines:
        m = TEST_INJECT_RE.search(line)
        if m:
            idx, hand, btn, trig, grip, sx, sy = m.groups()
            injects.append(
                {
                    "idx": int(idx),
                    "hand": int(hand),
                    "btn": int(btn, 0),
                    "btn_hex": hex(int(btn, 0)),
                    "trig": float(trig),
                    "grip": float(grip),
                    "stick_x": float(sx),
                    "stick_y": float(sy),
                    "raw": line.strip(),
                }
            )

    ctrl_vel_lines = [ln.strip() for ln in logcat_lines if CTRL_VEL_RE.search(ln)]
    grip_aim_delta = [ln.strip() for ln in logcat_lines if CTRL_DELTA_RE.search(ln)]

    # Scan hlvr.log (and logcat fallback) for guest-side [XRIZER_INPUT_EDGE] telemetry (Opus H3)
    xrizer_edges: list[dict[str, Any]] = []
    for idx_ln, ln in enumerate(hl_lines):
        m = XRIZER_INPUT_EDGE_RE.search(ln)
        if m:
            act, hand, active, state, origin, ts_us = m.groups()
            xrizer_edges.append(
                {
                    "source": "hlvr.log",
                    "line": idx_ln,
                    "action": act,
                    "hand": hand,
                    "active": int(active),
                    "state": int(state),
                    "origin": origin,
                    "ts_us": int(ts_us) if ts_us is not None else None,
                    "raw": ln.strip(),
                }
            )
    if not xrizer_edges:
        for idx_ln, ln in enumerate(logcat_lines):
            m = XRIZER_INPUT_EDGE_RE.search(ln)
            if m:
                act, hand, active, state, origin, ts_us = m.groups()
                xrizer_edges.append(
                    {
                        "source": "s5_logcat.txt",
                        "line": idx_ln,
                        "action": act,
                        "hand": hand,
                        "active": int(active),
                        "state": int(state),
                        "origin": origin,
                        "ts_us": int(ts_us) if ts_us is not None else None,
                        "raw": ln.strip(),
                    }
                )

    xrizer_rising = [e for e in xrizer_edges if e["active"] == 1 and e["state"] == 1]
    xrizer_falling = [e for e in xrizer_edges if e["state"] == 0]
    xrizer_valid_origin = [e for e in xrizer_rising if e["origin"] in ("L", "R")]
    xrizer_actions_seen = sorted({e["action"] for e in xrizer_rising})
    xrizer_togglemenu_rising = [
        e for e in xrizer_rising if "togglemenu" in e["action"].lower()
    ]

    ts_values = [e["ts_us"] for e in xrizer_edges if e["ts_us"] is not None]
    all_edges_have_ts_us = len(xrizer_edges) > 0 and len(ts_values) == len(xrizer_edges)
    ts_us_monotonic = all_edges_have_ts_us and all(
        ts_values[i] <= ts_values[i + 1] for i in range(len(ts_values) - 1)
    )

    r3_inject_count = sum(1 for e in injects if e["hand"] == 1 and (e["btn"] & 0x10) != 0)

    def match_action_edges(substr: str, expected_origin: str, min_edges: int = 1) -> dict[str, Any]:
        rising = [
            e
            for e in xrizer_rising
            if substr in e["action"].lower() and e["origin"] == expected_origin
        ]
        falling = [
            e
            for e in xrizer_falling
            if substr in e["action"].lower()
            and (e["origin"] == expected_origin or e["hand"] in (expected_origin, "ANY"))
        ]
        r_ts = [e["ts_us"] for e in rising if e["ts_us"] is not None]
        f_ts = [e["ts_us"] for e in falling if e["ts_us"] is not None]
        has_ordered_ts = bool(r_ts and f_ts and max(f_ts) >= min(r_ts))
        req = max(1, min_edges)
        return {
            "expected_origin": expected_origin,
            "required_count": req,
            "rising_count": len(rising),
            "falling_count": len(falling),
            "first_rising_ts_us": min(r_ts) if r_ts else None,
            "last_falling_ts_us": max(f_ts) if f_ts else None,
            "matched": bool(len(rising) >= req and len(falling) >= req and has_ordered_ts),
        }

    per_stimulus_matches = {
        "teleport": match_action_edges("teleport", "L"),
        "showinventory": match_action_edges(
            "showinventory", "R", min_edges=r3_inject_count if r3_inject_count > 0 else 1
        ),
        "togglemenu": match_action_edges("togglemenu", "L"),
    }

    forbidden_cross_profile_edges = [
        e
        for e in xrizer_edges
        if any(
            tok in e["action"].lower()
            for tok in ("movestandtoggle", "movecrouchtoggle", "usegrip", "scrolltouchpad")
        )
    ]

    # Scan hlvr.log for pause / menu / xrizer binding & velocity evidence with line numbers
    pause_event_rows: list[tuple[int, str]] = [
        (idx_ln, ln.strip())
        for idx_ln, ln in enumerate(hl_lines)
        if re.search(
            r"(togglemenu|GameUI|pause_menu|OnPause|Paused|Unpaused|MainMenu|ToggleMenu)",
            ln,
            re.IGNORECASE,
        )
    ]
    pause_events = [txt for _, txt in pause_event_rows]

    # Collect per-second delivered_fps timeline across the full run (after warm-up)
    fps_timeline: list[dict[str, float]] = []
    for idx_ln, ln in enumerate(hl_lines):
        m = PERF_RE.search(ln)
        if m:
            kv = parse_kvs(m.group(1))
            kv["line"] = float(idx_ln)
            fps_timeline.append(kv)

    # Windowed timeline segmented into pre-stimulus / during-stimulus / post-unpause (Opus H1/H3)
    ws = int(meta.get("window_start_hlvr_line", 0) or 0)
    we = int(meta.get("window_end_hlvr_line", len(hl_lines)) or len(hl_lines))
    win_fps = [p for p in fps_timeline if ws <= p["line"] <= we]

    hl_edge_lines = [e["line"] for e in xrizer_edges if e["source"] == "hlvr.log"]
    first_stim_line = min(hl_edge_lines) if hl_edge_lines else None
    unpause_anchor_line: int | None = None
    hl_toggle_lines = [
        e["line"] for e in xrizer_togglemenu_rising if e["source"] == "hlvr.log"
    ]
    if len(hl_toggle_lines) >= 2:
        unpause_anchor_line = hl_toggle_lines[-1]
    elif pause_event_rows:
        unpause_anchor_line = pause_event_rows[-1][0]

    pre_fps = (
        [p.get("delivered_fps", 0.0) for p in win_fps if p["line"] < first_stim_line]
        if first_stim_line is not None
        else []
    )
    if unpause_anchor_line is not None:
        post_win = [p for p in win_fps if p["line"] > unpause_anchor_line]
        during_win = [
            p
            for p in win_fps
            if (first_stim_line is None or p["line"] >= first_stim_line)
            and p["line"] <= unpause_anchor_line
        ]
        tail_fps = [p.get("delivered_fps", 0.0) for p in post_win]
    else:
        during_win = win_fps
        tail_fps = [p.get("delivered_fps", 0.0) for p in win_fps[-10:]] if win_fps else []

    during_fps = [p.get("delivered_fps", 0.0) for p in during_win]
    tail_fps_p50 = pct(tail_fps, 50)
    tail_fps_min = round(min(tail_fps), 2) if tail_fps else None

    # Identify expected E2E host-injected stimulus categories (stimulus proof ONLY, not guest proof)
    has_left_stick_no_touch = any(
        e["hand"] == 0 and (e["btn"] & 0x40000) == 0 and math.hypot(e["stick_x"], e["stick_y"]) > 0.5
        for e in injects
    )
    has_right_snap_turn = any(
        e["hand"] == 1 and abs(e["stick_x"]) > 0.5 for e in injects
    )
    has_trig_hyst = any(e["trig"] >= 0.70 for e in injects) and any(
        0.56 <= e["trig"] <= 0.65 for e in injects
    )
    has_grip_hyst = any(e["grip"] >= 0.55 for e in injects) and any(
        0.40 <= e["grip"] <= 0.50 for e in injects
    )
    has_left_y_press = any(e["hand"] == 0 and (e["btn"] & 0x8) != 0 for e in injects)
    has_right_r3_showinventory = any(e["hand"] == 1 and (e["btn"] & 0x10) != 0 for e in injects)
    menu_presses = [e for e in injects if e["hand"] == 0 and (e["btn"] & 0x2) != 0]

    # Check if angular velocity >= 10 rad/s appeared in S4_CTRL_VEL
    has_wrist_flick_vel = any(
        re.search(r"ang=\([^)]*(?:1[0-9]|[89]\.|-[1-9][0-9])", ln) for ln in ctrl_vel_lines
    )

    # Opus H3 (Wave 6 strict) + Wave 6.1 cross-profile leak gate: Guest-side verification
    # REQUIRES monotonic ts_us timestamps on [XRIZER_INPUT_EDGE], per-stimulus action matching
    # for teleport (L), showinventory (R x r3_inject_count), and togglemenu (L), AND zero
    # forbidden cross-profile Valve Index Knuckles action edges.
    per_stimulus_all_matched = all(v["matched"] for v in per_stimulus_matches.values())
    guest_input_edges_verified = (
        len(xrizer_edges) > 0
        and all_edges_have_ts_us
        and ts_us_monotonic
        and len(xrizer_rising) > 0
        and len(xrizer_falling) > 0
        and len(xrizer_valid_origin) > 0
        and per_stimulus_all_matched
        and len(forbidden_cross_profile_edges) == 0
    )

    return {
        "inject_event_count": len(injects),
        "inject_events": injects,
        "xrizer_input_edge_count": len(xrizer_edges),
        "xrizer_rising_edge_count": len(xrizer_rising),
        "xrizer_falling_edge_count": len(xrizer_falling),
        "xrizer_valid_origin_rising_count": len(xrizer_valid_origin),
        "xrizer_all_edges_have_ts_us": all_edges_have_ts_us,
        "xrizer_ts_us_monotonic": ts_us_monotonic,
        "xrizer_actions_seen": xrizer_actions_seen,
        "xrizer_togglemenu_rising_count": len(xrizer_togglemenu_rising),
        "per_stimulus_matches": per_stimulus_matches,
        "per_stimulus_all_matched": per_stimulus_all_matched,
        "forbidden_cross_profile_edge_count": len(forbidden_cross_profile_edges),
        "forbidden_cross_profile_edges": forbidden_cross_profile_edges[:10],
        "xrizer_edge_samples": xrizer_edges[:30],
        "guest_input_edges_verified": guest_input_edges_verified,
        "has_left_stick_no_touch": has_left_stick_no_touch,
        "has_right_snap_turn": has_right_snap_turn,
        "has_trigger_hysteresis_seq": has_trig_hyst,
        "has_grip_hysteresis_seq": has_grip_hyst,
        "has_left_y_press": has_left_y_press,
        "has_right_r3_showinventory": has_right_r3_showinventory,
        "left_menu_press_count": len(menu_presses),
        "has_wrist_flick_vel_logged": has_wrist_flick_vel,
        "ctrl_vel_sample_count": len(ctrl_vel_lines),
        "ctrl_vel_samples": ctrl_vel_lines[:10],
        "ctrl_grip_aim_delta": grip_aim_delta[:4],
        "pause_log_matches": pause_events[:25],
        "segments": {
            "first_stimulus_hlvr_line": first_stim_line,
            "unpause_anchor_hlvr_line": unpause_anchor_line,
            "pre_stimulus_n": len(pre_fps),
            "pre_stimulus_fps_p50": pct(pre_fps, 50),
            "during_stimulus_n": len(during_fps),
            "during_stimulus_fps_p50": pct(during_fps, 50),
            "during_stimulus_fps_min": round(min(during_fps), 2) if during_fps else None,
            "post_unpause_n": len(tail_fps),
            "post_unpause_fps_p50": tail_fps_p50,
            "post_unpause_fps_min": tail_fps_min,
        },
        "post_e2e_tail_fps_p50": tail_fps_p50,
        "post_e2e_tail_fps_min": tail_fps_min,
        "post_unpause_recovery_ok": (tail_fps_p50 is not None and tail_fps_p50 >= 71.0),
    }


def analyze_run(run_dir: Path) -> dict[str, Any]:
    meta_path = run_dir / "run_meta.json"
    meta = json.loads(meta_path.read_text()) if meta_path.is_file() else {}
    preset = meta.get("preset", {})

    hl_path = run_dir / "hlvr.log"
    ho_path = run_dir / "host.log"
    lc_path = run_dir / "s5_logcat.txt"
    hm_path = run_dir / "s4_host_metrics.json"
    tel_path = run_dir / "telemetry.tsv"

    hl_lines = hl_path.read_text(errors="replace").splitlines() if hl_path.is_file() else []
    ho_lines = ho_path.read_text(errors="replace").splitlines() if ho_path.is_file() else []
    lc_lines = lc_path.read_text(errors="replace").splitlines() if lc_path.is_file() else []
    hm = json.loads(hm_path.read_text(errors="replace")) if hm_path.is_file() and hm_path.stat().st_size > 0 else {}

    a = int(meta.get("window_start_hlvr_line", 0) or 0)
    b = int(meta.get("window_end_hlvr_line", len(hl_lines)) or len(hl_lines))
    ha = int(meta.get("window_start_host_line", 0) or 0)
    hb = int(meta.get("window_end_host_line", len(ho_lines)) or len(ho_lines))

    win_perf = [parse_kvs(m.group(1)) for ln in hl_lines[a:b] if (m := PERF_RE.search(ln))]
    full_perf = [parse_kvs(m.group(1)) for ln in hl_lines if (m := PERF_RE.search(ln))]
    win_host = [parse_kvs(m.group(1)) for ln in ho_lines[ha:hb] if (m := HOST_PERF_RE.search(ln))]

    deliv = [p["delivered_fps"] for p in win_perf if "delivered_fps" in p]
    drop = [p["dropped_fps"] for p in win_perf if "dropped_fps" in p]
    eng = [p["engine_ms"] for p in win_perf if "engine_ms" in p]
    hwait = [p["host_wait_ms"] for p in win_perf if "host_wait_ms" in p]
    fms = [p["frame_ms"] for p in win_perf if "frame_ms" in p]
    worst = [p["worst_ms"] for p in win_perf if "worst_ms" in p]
    p2s_win = [h["pose_to_submit"] for h in win_host if "pose_to_submit" in h]
    ha_win = [h["trans_tot"] for h in win_host if "trans_tot" in h]

    # Telemetry
    tel = parse_telemetry(tel_path)
    cool33 = [int(r["cool_kgsl_state"]) for r in tel if "cool_kgsl_state" in r and r["cool_kgsl_state"] >= 0]
    cool34 = [int(r["cool_gpu_state"]) for r in tel if "cool_gpu_state" in r and r["cool_gpu_state"] >= 0]
    gpu_c = [r["gpu_virt_max_mc"] / 1000.0 for r in tel if r.get("gpu_virt_max_mc", -1) > 0]
    gpu_busy_pct = [
        round(100.0 * r["gpu_busy"] / r["gpu_total"], 2)
        for r in tel
        if r.get("gpu_total", 0) > 0 and r.get("gpu_busy", -1) >= 0
    ]
    gpuclk_mhz = [
        round(r["gpuclk_hz"] / 1_000_000.0, 1)
        for r in tel
        if r.get("gpuclk_hz", -1) > 0
    ]
    mem_avail_mb = [r["mem_avail_kb"] / 1024.0 for r in tel if r.get("mem_avail_kb", 0) > 0]
    gfx_map_mb = [r["gfx_gpu_map_only_kb"] / 1024.0 for r in tel if r.get("gfx_gpu_map_only_kb", -1) >= 0]
    hlvr_rss_kb = [int(r["hlvr_rss_kb"]) for r in tel if r.get("hlvr_rss_kb", -1) > 0]
    hlvr_rss_mb = [kb / 1024.0 for kb in hlvr_rss_kb]
    hlvr_rss_peak_kb = max(hlvr_rss_kb) if hlvr_rss_kb else 0
    host_rss_mb = [r["host_rss_kb"] / 1024.0 for r in tel if r.get("host_rss_kb", -1) > 0]

    pl_mem = parse_meminfo(run_dir / "proc_meminfo_post_load.txt")
    pw_mem = parse_meminfo(run_dir / "proc_meminfo_post_window.txt")

    mem_post_load_mb = pl_mem.get("MemAvailable")
    mem_post_win_mb = pw_mem.get("MemAvailable")
    mem_min_mb = round(min(mem_avail_mb), 1) if mem_avail_mb else mem_post_load_mb
    gfx_post_load_mb = pl_mem.get("GfxGpuMapOnly")
    gfx_post_win_mb = pw_mem.get("GfxGpuMapOnly")
    gfx_max_mb = round(max(gfx_map_mb), 1) if gfx_map_mb else max(
        [v for v in (gfx_post_load_mb, gfx_post_win_mb) if v is not None], default=None
    )

    pswpin_delta = int(tel[-1]["pswpin"] - tel[0]["pswpin"]) if len(tel) >= 2 and "pswpin" in tel[0] else None
    pswpout_delta = int(tel[-1]["pswpout"] - tel[0]["pswpout"]) if len(tel) >= 2 and "pswpout" in tel[0] else None
    pgmaj_delta = int(tel[-1]["pgmajfault"] - tel[0]["pgmajfault"]) if len(tel) >= 2 and "pgmajfault" in tel[0] else None

    # Log health & clarity / HUD verification
    all_logs = hl_lines + lc_lines
    fontconfig_errors = sum(1 for ln in all_logs if "Fontconfig error" in ln)
    warn_unimpl = sum(1 for ln in hl_lines if "warn_unimplemented" in ln)
    crash_or_panic = sum(
        1
        for ln in all_logs
        if re.search(r"(Fatal signal|SIGSEGV|SIGABRT|panicked at|FATAL EXCEPTION)", ln)
    )
    ext_layer_settings = any(
        "XR_FB_composition_layer_settings" in ln for ln in lc_lines
    ) or bool(hm.get("layer_settings_enabled"))
    hud_first_frame = any("S4_FIRST_GUEST_FRAME" in ln for ln in lc_lines)
    hud_jni_errors = sum(
        1
        for ln in lc_lines
        if re.search(r"(JNI DETECTED ERROR|renderBootHudRgba.*(?:fail|error)|hud_swapchain.*fail)", ln, re.IGNORECASE)
    )
    icd_line = next((ln.strip() for ln in hl_lines if ICD_RE.search(ln)), None)

    # Audio underrun extraction (prefer Wave 4 audio_active_underruns, fallback to audio_underruns)
    audio_active_underruns = hm.get("audio_active_underruns")
    audio_ring_empty_cb = hm.get("audio_ring_empty_callbacks")
    audio_underruns_legacy = hm.get("audio_underruns")
    audio_effective = (
        audio_active_underruns
        if audio_active_underruns is not None
        else (audio_underruns_legacy if audio_underruns_legacy is not None else -1)
    )

    # Steady-state post-warmup FPS & synthetic frame_time_ms = 1000.0 / fps (Opus L7)
    deliv_p50 = pct(deliv, 50)
    deliv_p1 = pct(deliv, 1)
    synth_ft_ms = [round(1000.0 / f, 3) for f in deliv if f > 0.0]
    synth_ft_p50_ms = pct(synth_ft_ms, 50)
    synth_ft_p99_ms = pct(synth_ft_ms, 99)

    p2s_win_p50 = pct(p2s_win, 50)
    p2s_metrics_p50 = (hm.get("pose_to_submit_ms") or {}).get("p50")
    p2s_effective_p50 = p2s_win_p50 if p2s_win_p50 is not None else p2s_metrics_p50

    ha_win_p50 = pct(ha_win, 50)
    ha_metrics_p50 = (hm.get("host_added_latency_ms") or {}).get("p50")

    total_frames = hm.get("total_frames")
    repeated_frames = hm.get("repeated_frames")
    repeat_ratio: float | None = None
    if isinstance(total_frames, (int, float)) and total_frames > 0 and isinstance(repeated_frames, (int, float)):
        repeat_ratio = round(float(repeated_frames) / float(total_frames), 5)

    gt25 = sum(1 for w in worst if w > 25.0)
    gt50 = sum(1 for w in worst if w > 50.0)
    cool33_max = max(cool33) if cool33 else None

    is_controller_e2e = bool(meta.get("controller_e2e")) or any(
        "S4_TEST_INJECT" in ln for ln in lc_lines
    )
    e2e_result = analyze_controller_e2e(hl_lines, lc_lines, meta) if is_controller_e2e else None
    recenter_events = [ln.strip() for ln in hl_lines if XRIZER_RECENTER_RE.search(ln)]

    # Engine submit-stall detection (Wave 5 + Wave 6 Opus N-M3):
    # 1. Catches unrecovered hangs where loading enter never exits, duration > 20s,
    #    trailing eng_render=0.00ms, or >10% post-boot guest timeouts.
    # 2. Catches transient submit_stall_300ms stalls outside map load (0.3s..20s)
    #    by counting every `reason=submit_stall_300ms` enter/exit after S4_FIRST_GUEST_FRAME.
    submit_stall_reasons: list[str] = []
    open_loading_enter = False
    open_submit_stall_300ms = False
    max_loading_dur_ms = 0
    seen_first_guest_frame = False
    transient_submit_stall_300ms_count = 0
    transient_submit_stall_300ms_total_ms = 0
    for ln in lc_lines:
        if "S4_FIRST_GUEST_FRAME" in ln:
            seen_first_guest_frame = True
        lm = LOADING_TRANSITION_RE.search(ln)
        if not lm:
            continue
        st, rsn, dur_s = lm.groups()
        dur_ms = int(dur_s)
        if st == "enter":
            open_loading_enter = True
            if rsn == "submit_stall_300ms" and seen_first_guest_frame:
                transient_submit_stall_300ms_count += 1
                open_submit_stall_300ms = True
        elif st == "exit":
            open_loading_enter = False
            if dur_ms > max_loading_dur_ms:
                max_loading_dur_ms = dur_ms
            if rsn == "submit_stall_300ms" and (seen_first_guest_frame or open_submit_stall_300ms):
                transient_submit_stall_300ms_total_ms += dur_ms
                open_submit_stall_300ms = False
    if open_loading_enter:
        submit_stall_reasons.append("loading_transition_enter_without_exit")
    if max_loading_dur_ms > 20000:
        submit_stall_reasons.append(f"loading_transition_duration_ms={max_loading_dur_ms}>20000")

    all_host = [parse_kvs(m.group(1)) for ln in ho_lines if (m := HOST_PERF_RE.search(ln))]
    seen_nonzero_eng = False
    trailing_zero_eng = 0
    for hrow in all_host:
        er = hrow.get("eng_render")
        if er is None:
            continue
        if er > 0.0:
            seen_nonzero_eng = True
            trailing_zero_eng = 0
        elif seen_nonzero_eng:
            trailing_zero_eng += 1
    if seen_nonzero_eng and trailing_zero_eng >= 10:
        submit_stall_reasons.append(f"trailing_zero_eng_render_lines={trailing_zero_eng}>=10")

    gf_val = hm.get("guest_frames")
    gt_val = hm.get("guest_timeouts")
    post_boot_timeout_ratio: float | None = None
    if isinstance(gf_val, (int, float)) and isinstance(gt_val, (int, float)) and (gf_val + gt_val) > 0:
        post_boot_timeout_ratio = round(float(gt_val) / float(gf_val + gt_val), 5)
        if gf_val > 0 and gt_val >= 360 and post_boot_timeout_ratio > 0.10:
            submit_stall_reasons.append(
                f"post_boot_guest_timeouts={int(gt_val)}_ratio={post_boot_timeout_ratio}"
            )

    unrecovered_submit_stall = len(submit_stall_reasons) > 0
    screenshot_check = analyze_screenshots(run_dir, meta, hm)

    # Strict Wave 6 72 Hz gates (`wave6-strict-72hz-v1`, Opus N-M3/H3): NO silent loosening!
    checks: dict[str, bool] = {
        "fps_p50>=71.0": (deliv_p50 is not None and deliv_p50 >= 71.0),
        "fps_p1>=60.0": (deliv_p1 is not None and deliv_p1 >= 60.0),
        "p2s_p50_ms<=22.0": (p2s_effective_p50 is not None and p2s_effective_p50 <= 22.0),
        "hlvr_rss_peak_kb>0_and<=10800000": (0 < hlvr_rss_peak_kb <= 10_800_000),
        "repeat_ratio<=0.05": (repeat_ratio is not None and repeat_ratio <= 0.05),
        "cool33==0": (len(cool33) > 0 and cool33_max == 0),
        "MemAvailable>=1200MiB": (mem_min_mb is not None and mem_min_mb >= 1200.0),
        "audio_active_underruns==0": (audio_effective == 0),
        "crash_or_panic==0": (crash_or_panic == 0),
        "no_unrecovered_submit_stall": (not unrecovered_submit_stall),
        "transient_submit_stall_300ms==0": (
            transient_submit_stall_300ms_count == 0
            and transient_submit_stall_300ms_total_ms == 0
            and not open_submit_stall_300ms
        ),
    }
    if screenshot_check is not None:
        checks["screenshots_not_black"] = bool(screenshot_check["pass"])
    if e2e_result is not None:
        checks["xrizer_input_edge_verified"] = bool(e2e_result["guest_input_edges_verified"])
        checks["post_unpause_recovery_ok"] = bool(e2e_result["post_unpause_recovery_ok"])

    # Transparent legacy M5 diagnostic breakdown (never silently overrides checks)
    legacy_m5_diagnostic = {
        "delivered_fps_p50==72.0": (deliv_p50 == 72.0),
        "gt25==0": (gt25 == 0),
        "gt50==0": (gt50 == 0),
        "worst_ms_p99<=21.4": (pct(worst, 99) is not None and pct(worst, 99) <= 21.4),
        "s4_host_latency_gate_pass": hm.get("s4_host_latency_gate_pass"),
    }

    result: dict[str, Any] = {
        "gate_spec_version": GATE_SPEC_VERSION,
        "run_name": meta.get("run_name", run_dir.name),
        "run_dir": str(run_dir),
        "phase": meta.get("phase", "unknown"),
        "map": preset.get("map"),
        "render_percent": hm.get("render_percent", preset.get("render_percent")),
        "eye_width": hm.get("eye_width"),
        "eye_height": hm.get("eye_height"),
        "msaa": preset.get("quest3_msaa", 2),
        "refresh_hz": preset.get("display_refresh_rate", 72),
        "sharpen_mode": hm.get("sharpen_mode", preset.get("sharpen_mode")),
        "tu_tune_small": preset.get("tu_tune_small", False),
        "layer_settings_enabled": hm.get("layer_settings_enabled", ext_layer_settings),
        "duration_requested_s": meta.get("timing", {}).get("duration_requested_s"),
        "ready_gate_reached": meta.get("ready_gate_reached"),
        "window_frames": [meta.get("window_start_frame"), meta.get("window_end_frame")],
        "perf_n": len(win_perf),
        "steady_state_post_warmup": {
            "window_samples": len(deliv),
            "fps_p50": deliv_p50,
            "fps_p1": deliv_p1,
            "fps_min": round(min(deliv), 2) if deliv else None,
            "synthetic_frame_time_p50_ms": synth_ft_p50_ms,
            "synthetic_frame_time_p99_ms": synth_ft_p99_ms,
            "synthetic_frame_time_note": SYNTHETIC_FRAME_TIME_NOTE,
        },
        "delivered_fps_p50": deliv_p50,
        "delivered_fps_p1": deliv_p1,
        "delivered_fps_min": round(min(deliv), 2) if deliv else None,
        "synthetic_frame_time_p50_ms": synth_ft_p50_ms,
        "synthetic_frame_time_p99_ms": synth_ft_p99_ms,
        "dropped_fps_mean": round(statistics.fmean(drop), 4) if drop else None,
        "engine_ms_p50": pct(eng, 50),
        "engine_ms_p95": pct(eng, 95),
        "engine_ms_max": round(max(eng), 2) if eng else None,
        "host_wait_ms_p50": pct(hwait, 50),
        "frame_ms_p50": pct(fms, 50),
        "worst_ms_p99": pct(worst, 99),
        "worst_ms_max": round(max(worst), 2) if worst else None,
        "gt25": gt25,
        "gt50": gt50,
        "full_run_gt50": sum(1 for p in full_perf if p.get("worst_ms", 0) > 50.0),
        "pose_to_submit_window_p50_ms": p2s_win_p50,
        "pose_to_submit_metrics_p50_ms": p2s_metrics_p50,
        "pose_to_submit_effective_p50_ms": p2s_effective_p50,
        "pose_to_submit_metrics_p99_ms": (hm.get("pose_to_submit_ms") or {}).get("p99"),
        "host_added_window_p50_ms": ha_win_p50,
        "host_added_metrics_p50_ms": ha_metrics_p50,
        "host_wake_to_endframe_p50_ms": (hm.get("host_wake_to_endframe_ms") or {}).get("p50"),
        "s4_host_latency_gate_pass": hm.get("s4_host_latency_gate_pass"),
        "guest_frames": hm.get("guest_frames"),
        "total_frames": total_frames,
        "guest_timeouts": hm.get("guest_timeouts"),
        "post_boot_timeout_ratio": post_boot_timeout_ratio,
        "unrecovered_submit_stall": unrecovered_submit_stall,
        "submit_stall_reasons": submit_stall_reasons,
        "transient_submit_stall_300ms_count": transient_submit_stall_300ms_count,
        "transient_submit_stall_300ms_total_ms": transient_submit_stall_300ms_total_ms,
        "screenshot_check": screenshot_check,
        "repeated_frames": repeated_frames,
        "repeat_ratio": repeat_ratio,
        "late_frames": hm.get("late_frames"),
        "audio_active_underruns": audio_active_underruns,
        "audio_ring_empty_callbacks": audio_ring_empty_cb,
        "audio_underruns_legacy": audio_underruns_legacy,
        "audio_aaudio_xruns_delta": hm.get("audio_aaudio_xruns_delta"),
        "tel_rows": len(tel),
        "cool33_valid": len(cool33),
        "cool33_max": cool33_max,
        "cool34_max": max(cool34) if cool34 else None,
        "gpu_temp_start_c": round(gpu_c[0], 1) if gpu_c else None,
        "gpu_temp_p50_c": pct(gpu_c, 50),
        "gpu_temp_max_c": round(max(gpu_c), 1) if gpu_c else None,
        "gpu_busy_pct_p50": pct(gpu_busy_pct, 50),
        "gpu_busy_pct_p95": pct(gpu_busy_pct, 95),
        "gpu_busy_pct_max": round(max(gpu_busy_pct), 1) if gpu_busy_pct else None,
        "gpuclk_mhz_p50": pct(gpuclk_mhz, 50),
        "gpuclk_mhz_min": round(min(gpuclk_mhz), 1) if gpuclk_mhz else None,
        "gpuclk_mhz_max": round(max(gpuclk_mhz), 1) if gpuclk_mhz else None,
        "MemAvailable_min_mb": mem_min_mb,
        "MemAvailable_post_load_mb": mem_post_load_mb,
        "MemAvailable_post_window_mb": mem_post_win_mb,
        "GfxGpuMapOnly_post_load_mb": gfx_post_load_mb,
        "GfxGpuMapOnly_post_window_mb": gfx_post_win_mb,
        "GfxGpuMapOnly_max_mb": gfx_max_mb,
        "hlvr_rss_peak_kb": hlvr_rss_peak_kb,
        "hlvr_rss_p50_mb": pct(hlvr_rss_mb, 50),
        "hlvr_rss_max_mb": round(max(hlvr_rss_mb), 1) if hlvr_rss_mb else None,
        "host_rss_p50_mb": pct(host_rss_mb, 50),
        "pswpin_delta": pswpin_delta,
        "pswpout_delta": pswpout_delta,
        "pgmajfault_delta": pgmaj_delta,
        "fontconfig_errors": fontconfig_errors,
        "warn_unimplemented": warn_unimpl,
        "crash_or_panic": crash_or_panic,
        "xr_fb_layer_settings_logged": ext_layer_settings,
        "hud_first_frame_logged": hud_first_frame,
        "hud_jni_errors": hud_jni_errors,
        "recenter_event_count": len(recenter_events),
        "icd_line": icd_line,
        "controller_e2e_present": is_controller_e2e,
        "strict_72hz_pass": all(checks.values()),
        "m5_gate_pass": all(checks.values()),
        "checks": checks,
        "legacy_m5_diagnostic": legacy_m5_diagnostic,
        "manual_override": None,
    }

    if e2e_result is not None:
        result["controller_e2e"] = e2e_result

    return result


def fmt(val: Any, suffix: str = "") -> str:
    if val is None:
        return "—"
    if isinstance(val, float):
        return f"{val:.2f}{suffix}"
    return f"{val}{suffix}"


def render_markdown(
    runs: list[dict[str, Any]],
    phase1: dict[str, Any] | None,
    winning_preset: dict[str, Any] | None,
    save_integrity: dict[str, Any] | None = None,
) -> str:
    lines: list[str] = []
    lines.append("# PLyx (`org.plyx.runtime`) Hardware Benchmark & QA Report")
    lines.append("")
    lines.append(
        f"- **Gate spec**: `{GATE_SPEC_VERSION}` (`fps_p50 >= 71.0`, `fps_p1 >= 60.0`, "
        "`p2s_p50_ms <= 22.0`, `0 < hlvr_rss_peak_kb <= 10_800_000`, `repeat_ratio <= 0.05`, "
        "`cool33 == 0`, `MemAvailable >= 1200 MiB`, `audio_active_underruns == 0`, "
        "`crash_or_panic == 0`, `no_unrecovered_submit_stall`, "
        "`transient_submit_stall_300ms == 0` outside map load, `screenshots_not_black` when captured; "
        "Phase 3 E2E additionally requires guest-side `[XRIZER_INPUT_EDGE]` monotonic `ts_us` & "
        "per-stimulus action matching for `teleport`, `showinventory`, `togglemenu`)."
    )
    lines.append(f"- **Metric note (`Opus L7`)**: {SYNTHETIC_FRAME_TIME_NOTE}")
    if save_integrity:
        lines.append(
            f"- **Live Save Integrity (`Opus C1`)**: `{save_integrity.get('save_integrity')}` "
            f"(files=`{save_integrity.get('file_count')}`, pre=`{save_integrity.get('pre_manifest_sha256', '')[:16]}`, "
            f"post=`{save_integrity.get('post_manifest_sha256', '')[:16]}`)"
        )
    lines.append("")

    if phase1:
        lines.append("## Phase 1 — App Library, Boot HUD & Bindings Verification")
        lines.append("")
        for k, v in phase1.items():
            lines.append(f"- **{k}**: `{v}`")
        lines.append("")

    ladder_runs = [r for r in runs if r.get("phase") == "phase2_ladder"]
    suite_runs = [r for r in runs if r.get("phase") == "phase3_suite"]
    other_runs = [r for r in runs if r.get("phase") not in ("phase2_ladder", "phase3_suite")]

    def append_table(title: str, group: list[dict[str, Any]]) -> None:
        if not group:
            return
        lines.append(f"## {title}")
        lines.append("")
        lines.append(
            "| Run | Map | Res (%) | Dur | FPS p50 / p1 (min) | Synth FT p50/p99 (1000/fps) | Eng p50 | Worst p99/max | p2s p50 | HostAdd p50 | Repeat% | hlvr RSS peak | GPU Busy p50 | Temp max | cool33 | MemAvail min | GfxMap max | Audio Err | Gate |"
        )
        lines.append(
            "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|"
        )
        for r in group:
            res_str = (
                f"{r['render_percent']}% ({r['eye_width']}x{r['eye_height']})"
                if r.get("eye_width")
                else f"{r.get('render_percent')}%"
            )
            if r.get("tu_tune_small"):
                res_str += " +ts"
            fps_str = f"{fmt(r['delivered_fps_p50'])} / {fmt(r.get('delivered_fps_p1'))} ({fmt(r['delivered_fps_min'])})"
            sft_str = f"{fmt(r.get('synthetic_frame_time_p50_ms'))} / {fmt(r.get('synthetic_frame_time_p99_ms'))}ms"
            worst_str = f"{fmt(r['worst_ms_p99'])} / {fmt(r['worst_ms_max'])}"
            p2s_v = r.get("pose_to_submit_effective_p50_ms")
            ha_v = r.get("host_added_window_p50_ms") or r.get("host_added_metrics_p50_ms")
            rep_v = round(r["repeat_ratio"] * 100.0, 2) if r.get("repeat_ratio") is not None else None
            rss_kb = r.get("hlvr_rss_peak_kb", 0)
            rss_str = f"{rss_kb / 1024.0:.1f} MiB" if rss_kb and rss_kb > 0 else "0 (MISSING)"
            aud = (
                r["audio_active_underruns"]
                if r["audio_active_underruns"] is not None
                else r["audio_underruns_legacy"]
            )
            failed_checks = [k for k, v in (r.get("checks") or {}).items() if not v]
            gate = "PASS" if r["strict_72hz_pass"] else f"FAIL ({', '.join(failed_checks)})"
            lines.append(
                f"| `{r['run_name']}` | `{r['map']}` | {res_str} | "
                f"{r['duration_requested_s']}s | {fps_str} | {sft_str} | {fmt(r['engine_ms_p50'], 'ms')} | "
                f"{worst_str} | {fmt(p2s_v, 'ms')} | {fmt(ha_v, 'ms')} | {fmt(rep_v, '%')} | {rss_str} | "
                f"{fmt(r['gpu_busy_pct_p50'], '%')} | {fmt(r['gpu_temp_max_c'], '°C')} | {r['cool33_max']} | "
                f"{fmt(r['MemAvailable_min_mb'], ' MiB')} | {fmt(r['GfxGpuMapOnly_max_mb'], ' MiB')} | "
                f"{aud} | **{gate}** |"
            )
        lines.append("")

    append_table("Phase 2 — Clarity & Resolution Ladder (2x MSAA @ 72 Hz)", ladder_runs)

    if winning_preset:
        lines.append("### Selected Winning Preset")
        lines.append("")
        lines.append("```json")
        lines.append(json.dumps(winning_preset, indent=2))
        lines.append("```")
        lines.append("")

    append_table("Phase 3 — 4-Scene Automated Benchmark & 120s Soak", suite_runs)
    append_table("Additional Runs", other_runs)

    e2e_runs = [r for r in runs if r.get("controller_e2e_present")]
    if e2e_runs:
        lines.append("## Scripted Controller E2E Verification (`Opus H3`: Guest-Side `[XRIZER_INPUT_EDGE]` Required)")
        lines.append("")
        for r in e2e_runs:
            e = r["controller_e2e"]
            seg = e.get("segments", {})
            lines.append(f"### `{r['run_name']}` (`{r['map']}`)")
            lines.append(
                f"- **Guest-side `[XRIZER_INPUT_EDGE]` verified**: `{e['guest_input_edges_verified']}` "
                f"(total=`{e['xrizer_input_edge_count']}`, rising=`{e['xrizer_rising_edge_count']}`, "
                f"falling=`{e['xrizer_falling_edge_count']}`, valid_origin_rising=`{e['xrizer_valid_origin_rising_count']}`, "
                f"ts_us_present=`{e.get('xrizer_all_edges_have_ts_us')}`, ts_us_monotonic=`{e.get('xrizer_ts_us_monotonic')}`)"
            )
            lines.append(f"- Per-stimulus action matches (`teleport`/`showinventory`/`togglemenu`): `{e.get('per_stimulus_matches')}`")
            lines.append(f"- Guest-side actions observed: `{e['xrizer_actions_seen']}` (togglemenu rising=`{e['xrizer_togglemenu_rising_count']}`)")
            lines.append(f"- Host stimulus events injected (`S4_TEST_INJECT`, stimulus-only): `{e['inject_event_count']}`")
            lines.append(f"- Segmented FPS — pre-stimulus: `{seg.get('pre_stimulus_fps_p50')}` (n={seg.get('pre_stimulus_n')}), during-stimulus: `{seg.get('during_stimulus_fps_p50')}` min `{seg.get('during_stimulus_fps_min')}` (n={seg.get('during_stimulus_n')}), post-unpause: `{seg.get('post_unpause_fps_p50')}` min `{seg.get('post_unpause_fps_min')}` (n={seg.get('post_unpause_n')}, `recovery_ok={e['post_unpause_recovery_ok']}`)")
            lines.append(f"- Left stick walk/teleport with `PICO_TOUCH_THUMBSTICK=0` (injected): `{e['has_left_stick_no_touch']}`")
            lines.append(f"- Right stick snap-turn (injected): `{e['has_right_snap_turn']}`")
            lines.append(f"- Trigger hysteresis sequence (`0.72 -> 0.60 -> 0.50`, injected): `{e['has_trigger_hysteresis_seq']}`")
            lines.append(f"- Grip hysteresis sequence (`0.58 -> 0.45 -> 0.30`, injected): `{e['has_grip_hysteresis_seq']}`")
            lines.append(f"- Left `Y` press injected: `{e['has_left_y_press']}` | Right `R3` (`ShowInventory`) injected: `{e.get('has_right_r3_showinventory')}` | Left `≡` Menu press count: `{e['left_menu_press_count']}`")
            lines.append(f"- Wrist-flick angular velocity (`S4_CTRL_VEL` samples: `{e['ctrl_vel_sample_count']}`): `{e['has_wrist_flick_vel_logged']}`")
            if e["ctrl_grip_aim_delta"]:
                lines.append(f"- `S4_CTRL_GRIP_AIM_DELTA`: `{e['ctrl_grip_aim_delta'][0]}`")
            lines.append("")

    return "\n".join(lines) + "\n"


def select_winning_preset(runs: list[dict[str, Any]]) -> dict[str, Any] | None:
    ladder = [r for r in runs if r.get("phase") == "phase2_ladder" and not r.get("tu_tune_small")]
    by_pct: dict[int, dict[str, dict[str, Any]]] = {}
    for r in ladder:
        rp = r.get("render_percent")
        mp = r.get("map")
        if rp is not None and mp:
            by_pct.setdefault(int(rp), {})[str(mp)] = r

    candidates = []
    for rp in sorted(by_pct.keys(), reverse=True):
        maps = by_pct[rp]
        a1 = maps.get("a1_intro_world")
        a2 = maps.get("a2_quarantine_entrance")
        if a1 and a2 and a1["strict_72hz_pass"] and a2["strict_72hz_pass"]:
            candidates.append(
                {
                    "winning_render_percent": rp,
                    "eye_width": a1.get("eye_width"),
                    "eye_height": a1.get("eye_height"),
                    "sharpen_mode": a1.get("sharpen_mode", "normal"),
                    "a1_delivered_fps_p50": a1.get("delivered_fps_p50"),
                    "a2_delivered_fps_p50": a2.get("delivered_fps_p50"),
                    "a1_gpu_busy_p50": a1.get("gpu_busy_pct_p50"),
                    "a2_gpu_busy_p50": a2.get("gpu_busy_pct_p50"),
                }
            )
            break

    return candidates[0] if candidates else None


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze Wave 6 PLyx benchmark runs")
    ap.add_argument("--run-dir", type=Path, help="Analyze a single run directory and print JSON")
    ap.add_argument("--suite-dir", type=Path, help="Analyze all runs under suite directory")
    ap.add_argument("--out-json", type=Path, help="Write JSON summary path")
    ap.add_argument("--out-md", type=Path, help="Write Markdown report path")
    args = ap.parse_args()

    if args.run_dir:
        res = analyze_run(args.run_dir)
        out = json.dumps(res, indent=2) + "\n"
        if args.out_json:
            args.out_json.write_text(out)
        print(out)
        return 0 if res["strict_72hz_pass"] else 1

    if not args.suite_dir:
        ap.error("Specify --run-dir or --suite-dir")

    suite_dir = args.suite_dir
    run_dirs = sorted(
        {p.parent for p in suite_dir.rglob("run_meta.json")},
        key=lambda p: (
            json.loads((p / "run_meta.json").read_text()).get("timing", {}).get("launch_epoch", 0),
            p.name,
        ),
    )
    runs = [analyze_run(d) for d in run_dirs]

    p1_path = suite_dir / "phase1_checks.json"
    phase1 = json.loads(p1_path.read_text()) if p1_path.is_file() else None
    si_path = suite_dir / "save_integrity.json"
    save_integrity = json.loads(si_path.read_text()) if si_path.is_file() else None
    winning = select_winning_preset(runs)

    summary = {
        "gate_spec_version": GATE_SPEC_VERSION,
        "synthetic_frame_time_note": SYNTHETIC_FRAME_TIME_NOTE,
        "suite_dir": str(suite_dir),
        "run_count": len(runs),
        "save_integrity": save_integrity,
        "phase1": phase1,
        "winning_preset": winning,
        "runs": runs,
    }

    out_json = args.out_json or (suite_dir / "suite_summary.json")
    out_md = args.out_md or (suite_dir / "WAVE6_SUITE_REPORT.md")
    out_json.write_text(json.dumps(summary, indent=2) + "\n")
    out_md.write_text(render_markdown(runs, phase1, winning, save_integrity))

    print(f"[analyze_suite] Wrote {out_json} and {out_md} ({len(runs)} runs)")
    if winning:
        print(f"[analyze_suite] Winning preset: {json.dumps(winning)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
