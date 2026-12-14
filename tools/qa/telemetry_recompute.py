#!/usr/bin/env python3
"""Independent recomputation of PLyx telemetry metrics from RAW run artifacts.

Reads hlvr.log / host.log / telemetry.tsv / proc_meminfo_post_load.txt /
run_meta.json of each run dir and prints one JSON per run.

usage: telemetry_recompute.py <run_dir> [<run_dir> ...]
"""
import json
import re
import statistics
import sys
from pathlib import Path

PERF = re.compile(r"\[xrizer\] PERF (.*)")
KV = re.compile(r"(\w+)=([-0-9.]+)")
HOST = re.compile(r"\[HOST_PERF\] (.*)")
ASYNC = re.compile(r"\[async-pipeline\] create=\d+ path=(\S+) samples=(\d+).*?ms=([0-9.]+)")
ICD = re.compile(r"\[(?:PLyx|S5)\].*(?:Vulkan ICD|Engine Vulkan):.*")


def pct(v, p):
    if not v:
        return None
    s = sorted(v)
    k = (len(s) - 1) * p / 100.0
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return round(s[lo] + (s[hi] - s[lo]) * (k - lo), 3)


def kvs(text):
    return {k: float(v) for k, v in KV.findall(text)}


def meminfo(p):
    out = {}
    if p.exists():
        for line in p.read_text().splitlines():
            m = re.match(r"(\w+):\s+(\d+)", line)
            if m:
                out[m.group(1)] = int(m.group(2)) / 1024.0
    return out


def run(d: Path):
    meta = json.loads((d / "run_meta.json").read_text()) if (d / "run_meta.json").exists() else {}
    hl = (d / "hlvr.log").read_text(errors="replace").splitlines() if (d / "hlvr.log").exists() else []
    ho = (d / "host.log").read_text(errors="replace").splitlines() if (d / "host.log").exists() else []
    a, b = meta.get("window_start_hlvr_line", 0), meta.get("window_end_hlvr_line", len(hl))
    ha, hb = meta.get("window_start_host_line", 0), meta.get("window_end_host_line", len(ho))
    perf = [kvs(m.group(1)) for line in hl[a:b] if (m := PERF.search(line))]
    host = [kvs(m.group(1)) for line in ho[ha:hb] if (m := HOST.search(line))]
    eng = [p["engine_ms"] for p in perf if "engine_ms" in p]
    worst = [p["worst_ms"] for p in perf if "worst_ms" in p]
    deliv = [p["delivered_fps"] for p in perf if "delivered_fps" in p]
    drop = [p["dropped_fps"] for p in perf if "dropped_fps" in p]
    p2s = [h["pose_to_submit"] for h in host if "pose_to_submit" in h]
    ttot = [h["trans_tot"] for h in host if "trans_tot" in h]
    hgpu = [h["host_gpu"] for h in host if "host_gpu" in h]
    full_async = {}
    for line in hl:
        m = ASYNC.search(line)
        if m:
            e = full_async.setdefault(m.group(1), [0, 0.0, 0])
            e[0] += 1
            e[1] += float(m.group(3))
            e[2] += float(m.group(3)) > 50
    full_perf = [kvs(m.group(1)) for line in hl if (m := PERF.search(line))]
    tel = []
    tp = d / "telemetry.tsv"
    if tp.exists():
        rows = tp.read_text().splitlines()
        hdr = rows[0].split("\t")
        for r in rows[1:]:
            f = r.split("\t")
            if len(f) == len(hdr):
                tel.append(dict(zip(hdr, f)))
    ck = [int(float(t["cool_kgsl_state"])) for t in tel if "cool_kgsl_state" in t]
    gt = [float(t["gpu_virt_max_mc"]) / 1000 for t in tel if "gpu_virt_max_mc" in t and float(t["gpu_virt_max_mc"]) > 0]
    pl = meminfo(d / "proc_meminfo_post_load.txt")
    icd = next((m.group(0) for line in hl if (m := ICD.search(line))), None)
    return {
        "run": d.name,
        "preset": meta.get("preset"),
        "icd_line": icd,
        "window_frames": [meta.get("window_start_frame"), meta.get("window_end_frame")],
        "perf_n": len(perf),
        "engine_ms_p50": pct(eng, 50),
        "worst_ms_p99": pct(worst, 99),
        "worst_ms_max": max(worst) if worst else None,
        "gt25": sum(w > 25 for w in worst),
        "gt50": sum(w > 50 for w in worst),
        "delivered_p50": pct(deliv, 50),
        "delivered_min": min(deliv) if deliv else None,
        "dropped_mean": round(statistics.fmean(drop), 4) if drop else None,
        "host_n": len(host),
        "pose_to_submit_p50": pct(p2s, 50),
        "trans_tot_p50": pct(ttot, 50),
        "host_gpu_p50": pct(hgpu, 50),
        "full_run_gt50": sum(p.get("worst_ms", 0) > 50 for p in full_perf),
        "async_full_run": {k: {"n": v[0], "total_ms": round(v[1], 1), "gt50": v[2]} for k, v in full_async.items()},
        "tel_rows": len(tel),
        "cool33_valid": len([c for c in ck if c >= 0]),
        "cool33_max": max([c for c in ck if c >= 0], default=None),
        "gpu_virt_max_c_max": max(gt) if gt else None,
        "MemAvailable_post_load_mb": round(pl.get("MemAvailable", 0), 1) or None,
        "GfxGpuMapOnly_post_load_mb": round(pl.get("GfxGpuMapOnly", 0), 1) or None,
    }


if __name__ == "__main__":
    for arg in sys.argv[1:]:
        print(json.dumps(run(Path(arg))))
