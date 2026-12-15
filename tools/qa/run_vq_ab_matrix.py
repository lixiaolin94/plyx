#!/usr/bin/env python3
"""
tools/qa/run_vq_ab_matrix.py — Checkpointed, hot-unplug-resilient on-device Visual Quality A/B runner.

Features:
  - Per-step checkpoints (<out_dir>/<step_id>/DONE.json) so any interrupted run resumes cleanly.
  - Probes `adb -s <serial> get-state` before every step and during frame capture; on USB unplug
    or low battery (<15% discharging), saves state.json and exits with code 75 (TEMP_NO_DEVICE).
  - Live-session safety: checks `pidof org.plyx.runtime hlvr` on initial entry; if a user session
    is active, exits 76 (LIVE_SESSION_ACTIVE) without killing anything.
  - Live-save protection: snapshots `/sdcard/PLyx/game/hlvr/save` SHA-256 + backup once before
    touching the headset, and runs all A/B passes with `files/bench_sandbox_saves`.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
from pathlib import Path

RC_TEMP_NO_DEVICE = 75
RC_LIVE_SESSION_ACTIVE = 76
RC_SAVE_MISMATCH = 77
RC_VK_COPY_ERROR = 78

PKG = "org.plyx.runtime"
ACTIVITY = "org.plyx.runtime/.PicoHostActivity"
PERMS = [
    "android.permission.READ_EXTERNAL_STORAGE",
    "android.permission.WRITE_EXTERNAL_STORAGE",
    "android.permission.RECORD_AUDIO",
    "com.picovr.permission.EYE_TRACKING",
]

DISCONNECT_PATTERNS = (
    "device '",
    "not found",
    "device offline",
    "closed",
    "protocol fault",
    "cannot connect to daemon",
    "no devices/emulators found",
)


class DeviceDisconnectedError(RuntimeError):
    pass


def _is_disconnect_text(txt: str) -> bool:
    low = txt.lower()
    return any(p in low for p in DISCONNECT_PATTERNS)


def run_cmd(cmd: list[str], timeout: float = 30.0, check_disconnect: bool = True) -> subprocess.CompletedProcess:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired as exc:
        if check_disconnect:
            raise DeviceDisconnectedError(f"Command timed out ({timeout}s): {' '.join(cmd)}") from exc
        raise
    if check_disconnect and proc.returncode != 0:
        combined = (proc.stdout or "") + "\n" + (proc.stderr or "")
        if _is_disconnect_text(combined):
            raise DeviceDisconnectedError(combined.strip())
    return proc


def adb_cmd(serial: str, *args: str) -> list[str]:
    return ["adb", "-s", serial, *args]


def device_online(serial: str) -> bool:
    try:
        proc = subprocess.run(
            adb_cmd(serial, "get-state"),
            capture_output=True,
            text=True,
            timeout=4.0,
        )
        return proc.returncode == 0 and proc.stdout.strip() == "device"
    except Exception:
        return False


def ensure_online(serial: str, step_id: str) -> None:
    if not device_online(serial):
        raise DeviceDisconnectedError(f"Headset offline before {step_id}")


def check_battery_safe(serial: str) -> tuple[bool, str]:
    proc = run_cmd(adb_cmd(serial, "shell", "dumpsys battery"), timeout=8.0)
    level = 100
    powered = False
    for line in proc.stdout.splitlines():
        s = line.strip()
        if s.startswith("level:"):
            try:
                level = int(s.split(":", 1)[1].strip())
            except ValueError:
                pass
        elif s.startswith(("AC powered:", "USB powered:", "Wireless powered:")):
            if s.split(":", 1)[1].strip().lower() == "true":
                powered = True
    if not powered and level < 15:
        return False, f"battery={level}% discharging"
    return True, f"battery={level}% powered={powered}"


def grant_all_perms(serial: str) -> None:
    for p in PERMS:
        run_cmd(adb_cmd(serial, "shell", "pm", "grant", PKG, p), timeout=10.0)
    run_cmd(adb_cmd(serial, "shell", "appops", "set", PKG, "MANAGE_EXTERNAL_STORAGE", "allow"), timeout=10.0)


def compute_device_save_sha256(serial: str) -> str:
    cmd = (
        "if [ -d /sdcard/PLyx/game/hlvr/save ]; then "
        "cd /sdcard/PLyx/game/hlvr/save && "
        "find . -type f | sort | while IFS= read -r f; do sha256sum \"$f\"; done; "
        "fi"
    )
    proc = run_cmd(adb_cmd(serial, "shell", cmd), timeout=20.0)
    if proc.returncode != 0:
        raise RuntimeError(f"Failed to hash device saves: {proc.stderr.strip()}")
    return proc.stdout


def verify_saves_unchanged(serial: str, pre_sha_path: Path) -> None:
    if not pre_sha_path.is_file():
        return
    expected = pre_sha_path.read_text(encoding="utf-8")
    current = compute_device_save_sha256(serial)
    if current != expected:
        raise SystemExit(RC_SAVE_MISMATCH)


def write_state(out_dir: Path, status: str, next_step: str, completed: list[str], extra: dict | None = None) -> None:
    payload = {
        "status": status,
        "next_step": next_step,
        "completed": completed,
        "updated_epoch": int(time.time()),
    }
    if extra:
        payload.update(extra)
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "state.json").write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")


def capture_spatial_screenshot(serial: str, dst_png: Path) -> bool:
    pico_cli = shutil.which("pico-cli")
    if not pico_cli and Path("/opt/homebrew/bin/pico-cli").is_file():
        pico_cli = "/opt/homebrew/bin/pico-cli"
    if not pico_cli:
        return False
    try:
        proc = subprocess.run(
            [pico_cli, "--device", serial, "capture", "screenshot", "--spatial",
             "--size", "2560x1440", "--out", str(dst_png)],
            capture_output=True,
            text=True,
            timeout=15.0,
        )
        return proc.returncode == 0 and dst_png.is_file()
    except Exception:
        return False


def read_gpu_busy(serial: str) -> str:
    proc = run_cmd(
        adb_cmd(serial, "shell", "cat /sys/class/kgsl/kgsl-3d0/gpubusy 2>/dev/null || true"),
        timeout=6.0,
    )
    return proc.stdout.strip()


def run_as_write_knobs(serial: str, knobs: dict[str, str]) -> None:
    clean_cmd = (
        "run-as org.plyx.runtime sh -c '"
        "rm -f files/s5_* files/refresh_hz files/render_percent files/sharpen_mode "
        "files/gaze_* files/qa_visual_harness files/s4_host_metrics.json files/s4_guest_timeout_ms; "
        "rm -rf files/qa_burst'"
    )
    run_cmd(adb_cmd(serial, "shell", clean_cmd), timeout=12.0)

    lines = ["mkdir -p files"]
    for k, v in knobs.items():
        safe_v = str(v).replace("'", "")
        lines.append(f"printf '%s\\n' '{safe_v}' > 'files/{k}'")
    script = "; ".join(lines)
    run_cmd(adb_cmd(serial, "shell", f"run-as org.plyx.runtime sh -c \"{script}\""), timeout=12.0)


def pull_qa_burst(serial: str, dst_dir: Path) -> bool:
    dst_dir.mkdir(parents=True, exist_ok=True)
    tar_path = dst_dir / "qa_burst.tar.gz"
    try:
        with open(tar_path, "wb") as f:
            proc = subprocess.run(
                adb_cmd(serial, "exec-out", "run-as", PKG, "tar", "-czf", "-", "files/qa_burst"),
                stdout=f,
                stderr=subprocess.PIPE,
                timeout=90.0,
            )
    except subprocess.TimeoutExpired as exc:
        tar_path.unlink(missing_ok=True)
        if not device_online(serial):
            raise DeviceDisconnectedError(f"Disconnected during pull_qa_burst: {exc}") from exc
        return False
    if proc.returncode != 0 or tar_path.stat().st_size < 256:
        stderr_txt = proc.stderr.decode("utf-8", errors="replace")
        tar_path.unlink(missing_ok=True)
        if _is_disconnect_text(stderr_txt) or not device_online(serial):
            raise DeviceDisconnectedError(stderr_txt)
        return False
    with tarfile.open(tar_path, "r:gz") as tf:
        tf.extractall(dst_dir)
    tar_path.unlink(missing_ok=True)
    return (dst_dir / "files" / "qa_burst" / "manifest.json").is_file()


def parse_steady_s4_perf(logcat_text: str) -> dict:
    """Parse steady-state S4_PERF lines (where guest_ms_p50 > 0) from logcat."""
    pat = re.compile(
        r"S4_PERF mode=\S+ fps=([0-9.]+) \(sess=([0-9.]+) [0-9.]+s\) "
        r"host_added_ms\[p50=([0-9.]+) p99=([0-9.]+) sess_p99=([0-9.]+) wake_p99=([0-9.]+)\] "
        r"p2s_ms\[p50=([0-9.]+) p99=([0-9.]+)\] guest_ms_p50=([0-9.]+) "
        r"frames=(\d+)/(\d+) timeouts=(\d+) repeated=(\d+) late=(\d+)"
    )
    rows = []
    for line in logcat_text.splitlines():
        m = pat.search(line)
        if not m:
            continue
        g_ms = float(m.group(9))
        if g_ms <= 0.0:
            continue
        rows.append({
            "window_fps": float(m.group(1)),
            "sess_fps": float(m.group(2)),
            "host_added_p50": float(m.group(3)),
            "host_added_p99": float(m.group(4)),
            "p2s_p50": float(m.group(7)),
            "p2s_p99": float(m.group(8)),
            "guest_ms_p50": g_ms,
            "guest_frames": int(m.group(10)),
            "total_frames": int(m.group(11)),
            "timeouts": int(m.group(12)),
            "repeated": int(m.group(13)),
            "late": int(m.group(14)),
        })
    if not rows:
        return {}
    # Drop first 2 warm-up lines if enough samples exist
    steady = rows[2:] if len(rows) > 4 else rows
    n = len(steady)
    return {
        "steady_samples": n,
        "steady_fps_mean": round(sum(r["window_fps"] for r in steady) / n, 2),
        "steady_fps_min": round(min(r["window_fps"] for r in steady), 2),
        "steady_host_added_p50": round(sum(r["host_added_p50"] for r in steady) / n, 2),
        "steady_host_added_p99": round(max(r["host_added_p99"] for r in steady), 2),
        "steady_p2s_p50": round(sum(r["p2s_p50"] for r in steady) / n, 2),
        "steady_guest_ms_p50": round(sum(r["guest_ms_p50"] for r in steady) / n, 2),
        "steady_timeouts_delta": steady[-1]["timeouts"] - steady[0]["timeouts"],
        "steady_repeated_delta": steady[-1]["repeated"] - steady[0]["repeated"],
    }


def run_ab_case(
    repo_root: Path,
    serial: str,
    out_dir: Path,
    run_id: str,
    bench_map: str,
    knobs: dict[str, str],
    settle_after_first_s: float = 22.0,
    max_wall_s: float = 70.0,
) -> dict:
    run_dir = out_dir / run_id
    done_path = run_dir / "DONE.json"
    if done_path.is_file():
        return json.loads(done_path.read_text(encoding="utf-8"))

    ensure_online(serial, run_id)
    ok_batt, batt_msg = check_battery_safe(serial)
    if not ok_batt:
        raise DeviceDisconnectedError(f"Low battery pause: {batt_msg}")

    run_dir.mkdir(parents=True, exist_ok=True)
    print(f"\n=== [{run_id}] Starting ({batt_msg}) knobs={knobs} ===", flush=True)

    run_cmd(adb_cmd(serial, "shell", "am", "force-stop", PKG), timeout=10.0)
    time.sleep(1.0)

    full_knobs = dict(knobs)
    full_knobs["bench_sandbox_saves"] = f"1 {int(time.time())}"
    full_knobs["s5_map"] = bench_map
    full_knobs["qa_visual_harness"] = "180 20 0.12 0.09 0.0 0.0"
    run_as_write_knobs(serial, full_knobs)

    run_cmd(adb_cmd(serial, "logcat", "-c"), timeout=10.0)
    run_cmd(adb_cmd(serial, "shell", "am", "start", "-n", ACTIVITY), timeout=12.0)

    t0 = time.monotonic()
    first_frame_t: float | None = None
    qa_done = False
    gpu_samples: list[str] = []
    screenshot_taken = False

    while time.monotonic() - t0 < max_wall_s:
        ensure_online(serial, run_id)
        time.sleep(2.5)
        if first_frame_t is None:
            lc = run_cmd(adb_cmd(serial, "logcat", "-d", "-s", "PicoXRHost:I", "PLyx:I"), timeout=10.0)
            if "S4_FIRST_GUEST_FRAME" in lc.stdout:
                first_frame_t = time.monotonic()
                print(f"[{run_id}] S4_FIRST_GUEST_FRAME at +{first_frame_t - t0:.1f}s", flush=True)
        else:
            elapsed_since_first = time.monotonic() - first_frame_t
            gpu_samples.append(read_gpu_busy(serial))
            if not qa_done:
                chk = run_cmd(
                    adb_cmd(serial, "shell", "run-as org.plyx.runtime sh -c 'cat files/qa_burst/DONE 2>/dev/null || true'"),
                    timeout=8.0,
                )
                if chk.stdout.strip().isdigit():
                    qa_done = True
                    print(f"[{run_id}] QA burst flushed ({chk.stdout.strip()} frames) at +{elapsed_since_first:.1f}s", flush=True)
            if not screenshot_taken and elapsed_since_first >= 10.0:
                screenshot_taken = capture_spatial_screenshot(serial, run_dir / f"{run_id}_spatial.png")
            if elapsed_since_first >= settle_after_first_s and (qa_done or elapsed_since_first >= settle_after_first_s + 10.0):
                break

    # Pull metrics and logcat before force-stop so we get the final flush
    metrics_proc = run_cmd(
        adb_cmd(serial, "shell", "run-as org.plyx.runtime sh -c 'cat files/s4_host_metrics.json 2>/dev/null || true'"),
        timeout=10.0,
    )
    metrics_txt = metrics_proc.stdout.strip()
    metrics = {}
    if metrics_txt:
        (run_dir / "s4_host_metrics.json").write_text(metrics_txt + "\n", encoding="utf-8")
        try:
            metrics = json.loads(metrics_txt)
        except json.JSONDecodeError:
            metrics = {}

    logcat_proc = run_cmd(
        adb_cmd(serial, "logcat", "-d", "-s", "PicoXRHost:I", "PLyx:I", "AndroidRuntime:E"),
        timeout=25.0,
    )
    (run_dir / "logcat.txt").write_text(logcat_proc.stdout, encoding="utf-8")
    steady_perf = parse_steady_s4_perf(logcat_proc.stdout)

    # Stop app cleanly before pulling burst tar
    run_cmd(adb_cmd(serial, "shell", "am", "force-stop", PKG), timeout=10.0)
    time.sleep(1.0)

    # Check for Vulkan copy errors on XR-2a
    vk_errors = [
        line for line in logcat_proc.stdout.splitlines()
        if ("vkCmdCopyImage" in line or "blit_slot_to_swapchain" in line or "VUID-" in line)
        and ("failed" in line.lower() or "error" in line.lower())
    ]

    vq_report = {}
    burst_ok = pull_qa_burst(serial, run_dir / "raw_burst")
    if burst_ok:
        analyzer = repo_root / "tools" / "qa" / "visual_shimmer_mtf.py"
        py_bin = "/usr/bin/python3" if Path("/usr/bin/python3").is_file() else sys.executable
        an = subprocess.run(
            [py_bin, str(analyzer), str(run_dir / "raw_burst" / "files" / "qa_burst"),
             "--out", str(run_dir / "vq_analysis"), "--label", run_id],
            capture_output=True,
            text=True,
            timeout=120.0,
        )
        if an.returncode == 0 and an.stdout.strip():
            try:
                vq_report = json.loads(an.stdout)
            except json.JSONDecodeError:
                pass
        else:
            print(f"[{run_id}] WARN analyzer rc={an.returncode}: {an.stderr.strip()}", flush=True)
        # Clean bulky raw frames after analysis to keep disk tidy (PNGs + JSON preserved)
        shutil.rmtree(run_dir / "raw_burst", ignore_errors=True)

    summary = {
        "run_id": run_id,
        "bench_map": bench_map,
        "knobs": knobs,
        "metrics": metrics,
        "steady_perf": steady_perf,
        "vq_report": vq_report,
        "gpu_busy_samples": [s for s in gpu_samples if s],
        "spatial_screenshot": screenshot_taken,
        "vk_errors": vk_errors[:10],
        "completed_epoch": int(time.time()),
    }
    done_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    fps_show = steady_perf.get("steady_fps_mean", metrics.get("window_fps"))
    g_show = steady_perf.get("steady_guest_ms_p50", metrics.get("guest_render_ms_p50"))
    ha_show = steady_perf.get("steady_host_added_p50")
    print(
        f"[{run_id}] DONE fps={fps_show} guest_p50={g_show} host_added_p50={ha_show} "
        f"edge_shimmer={vq_report.get('overall_edge_shimmer_mean')} "
        f"dark_toe={vq_report.get('dark_toe_luma_unique_1_32')} seam={vq_report.get('tile_32px_seam_ratio')}",
        flush=True,
    )
    if vk_errors and run_id == "run0_ctrl_old_equiv":
        raise SystemExit(RC_VK_COPY_ERROR)
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="Checkpointed, hot-unplug-resilient PLyx Wave 12 A/B runner")
    ap.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL", ""), help="ADB device serial")
    ap.add_argument("--out-dir", type=Path, default=Path("build/bench/wave12_vq"), help="Checkpoint & output directory")
    ap.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent.parent)
    args = ap.parse_args()

    if not args.serial:
        print("ERROR: --serial or ANDROID_SERIAL is required", file=sys.stderr)
        return 2

    repo_root = args.repo_root.resolve()
    out_dir = (repo_root / args.out_dir) if not args.out_dir.is_absolute() else args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    completed: list[str] = []
    current_step = "init"

    rel_apk = repo_root / "build/dist/PLyx-0.0.1-beta.1-release.apk"
    dbg_apk = repo_root / "build/dist/PLyx-0.0.1-beta.1-debug.apk"
    pre_sha_path = out_dir / "saves_pre.sha256"

    try:
        # Step 00: Backup saves + verify Draft 2 Release HUD
        current_step = "00_backup_and_hud"
        done_00 = out_dir / current_step / "DONE.json"
        if not done_00.is_file():
            ensure_online(args.serial, current_step)
            pid_chk = run_cmd(adb_cmd(args.serial, "shell", "pidof org.plyx.runtime hlvr || true"), timeout=8.0)
            if pid_chk.stdout.strip():
                print(f"[LIVE_SESSION_ACTIVE] Refusing to interrupt active pids: {pid_chk.stdout.strip()}", flush=True)
                return RC_LIVE_SESSION_ACTIVE

            if not pre_sha_path.is_file():
                sha_txt = compute_device_save_sha256(args.serial)
                pre_sha_path.write_text(sha_txt, encoding="utf-8")
                backup_dir = out_dir / "save_backup"
                backup_dir.mkdir(parents=True, exist_ok=True)
                run_cmd(adb_cmd(args.serial, "pull", "/sdcard/PLyx/game/hlvr/save", str(backup_dir)), timeout=60.0)

            run_cmd(adb_cmd(args.serial, "install", "-r", "--no-incremental", str(rel_apk)), timeout=90.0)
            grant_all_perms(args.serial)
            run_cmd(adb_cmd(args.serial, "logcat", "-c"), timeout=10.0)
            run_cmd(adb_cmd(args.serial, "shell", "am", "start", "-n", ACTIVITY), timeout=12.0)
            time.sleep(5.0)
            (out_dir / current_step).mkdir(parents=True, exist_ok=True)
            hud_shot = capture_spatial_screenshot(args.serial, out_dir / current_step / "boot_hud_spatial.png")
            lc = run_cmd(adb_cmd(args.serial, "logcat", "-d", "-s", "PicoXRHost:I", "PLyx:I", "AndroidRuntime:E"), timeout=10.0)
            (out_dir / current_step / "hud_logcat.txt").write_text(lc.stdout, encoding="utf-8")
            run_cmd(adb_cmd(args.serial, "shell", "am", "force-stop", PKG), timeout=10.0)
            done_00.write_text(json.dumps({
                "boot_hud_seen": "S4_BOOT_HUD" in lc.stdout,
                "java_exception": "FATAL EXCEPTION" in lc.stdout,
                "hud_screenshot": hud_shot,
            }, indent=2) + "\n", encoding="utf-8")
        completed.append(current_step)

        # Step 01: Install Debug APK & detect benchmark map
        current_step = "01_prepare_debug"
        done_01 = out_dir / current_step / "DONE.json"
        if not done_01.is_file():
            ensure_online(args.serial, current_step)
            verify_saves_unchanged(args.serial, pre_sha_path)
            run_cmd(adb_cmd(args.serial, "uninstall", PKG), timeout=30.0)
            run_cmd(adb_cmd(args.serial, "install", "--no-incremental", str(dbg_apk)), timeout=90.0)
            grant_all_perms(args.serial)
            map_chk = run_cmd(
                adb_cmd(args.serial, "shell",
                        "if [ -f /sdcard/PLyx/game/hlvr/maps/a2_quarantine_entrance.vpk ]; then "
                        "echo a2_quarantine_entrance; "
                        "elif [ -f /sdcard/PLyx/game/hlvr/maps/a1_intro_world_2.vpk ]; then "
                        "echo a1_intro_world_2; else echo startup; fi"),
                timeout=8.0,
            )
            bench_map = map_chk.stdout.strip() or "a2_quarantine_entrance"
            (out_dir / current_step).mkdir(parents=True, exist_ok=True)
            done_01.write_text(json.dumps({"bench_map": bench_map}, indent=2) + "\n", encoding="utf-8")
        else:
            bench_map = json.loads(done_01.read_text(encoding="utf-8")).get("bench_map", "a2_quarantine_entrance")
        completed.append(current_step)

        # Orthogonal A/B Runs
        r0 = run_ab_case(repo_root, args.serial, out_dir, "run0_ctrl_old_equiv", bench_map, {
            "refresh_hz": "72", "render_percent": "64", "sharpen_mode": "normal",
            "s5_msaa": "2", "s5_aniso": "1", "s5_indirect_spec": "0",
            "s5_custom_resolve": "0", "s5_depth_prepass": "1", "s5_fove_square": "1",
            "gaze_vergence_diopters": "0.0", "gaze_deadband_deg": "0.0",
            "s5_aoproxy": "0", "s5_sun_cascade0": "0", "s5_fdm_max_frag_area": "2",
        })
        completed.append("run0_ctrl_old_equiv")

        r1 = run_ab_case(repo_root, args.serial, out_dir, "run1_foundation_ss_only", bench_map, {
            "refresh_hz": "72", "render_percent": "64", "sharpen_mode": "supersample_only",
            "s5_msaa": "2", "s5_aniso": "3", "s5_indirect_spec": "-1",
            "s5_custom_resolve": "0", "s5_depth_prepass": "1", "s5_fove_square": "0",
            "gaze_vergence_diopters": "0.85", "gaze_deadband_deg": "0.8",
            "s5_aoproxy": "1", "s5_sun_cascade0": "2.5", "s5_fdm_max_frag_area": "2",
        })
        completed.append("run1_foundation_ss_only")

        r2 = run_ab_case(repo_root, args.serial, out_dir, "run2_karis_resolve", bench_map, {
            "refresh_hz": "72", "render_percent": "64", "sharpen_mode": "supersample_only",
            "s5_msaa": "2", "s5_aniso": "3", "s5_indirect_spec": "-1",
            "s5_custom_resolve": "1", "s5_depth_prepass": "1", "s5_fove_square": "0",
            "gaze_vergence_diopters": "0.85", "gaze_deadband_deg": "0.8",
            "s5_aoproxy": "1", "s5_sun_cascade0": "2.5", "s5_fdm_max_frag_area": "2",
        })
        completed.append("run2_karis_resolve")

        # Pick best custom_resolve empirically
        r1_fps = float(r1.get("steady_perf", {}).get("steady_fps_mean") or r1.get("metrics", {}).get("window_fps") or 0.0)
        r2_fps = float(r2.get("steady_perf", {}).get("steady_fps_mean") or r2.get("metrics", {}).get("window_fps") or 0.0)
        r1_ms = float(r1.get("steady_perf", {}).get("steady_guest_ms_p50") or r1.get("metrics", {}).get("guest_render_ms_p50") or 99.0)
        r2_ms = float(r2.get("steady_perf", {}).get("steady_guest_ms_p50") or r2.get("metrics", {}).get("guest_render_ms_p50") or 99.0)
        r1_sh = float(r1.get("vq_report", {}).get("overall_edge_shimmer_mean") or 99.0)
        r2_sh = float(r2.get("vq_report", {}).get("overall_edge_shimmer_mean") or 99.0)
        r2_seam = float(r2.get("vq_report", {}).get("tile_32px_seam_ratio") or 9.0)
        best_resolve = "1" if (r2_fps >= 71.0 and r2_ms <= r1_ms + 2.5 and r2_seam < 1.25 and r2_sh <= r1_sh * 1.02) else "0"

        r3 = run_ab_case(repo_root, args.serial, out_dir, "run3_msaa4_2x2", bench_map, {
            "refresh_hz": "72", "render_percent": "64", "sharpen_mode": "supersample_only",
            "s5_msaa": "4", "s5_aniso": "3", "s5_indirect_spec": "-1",
            "s5_custom_resolve": best_resolve, "s5_depth_prepass": "1", "s5_fove_square": "0",
            "gaze_vergence_diopters": "0.85", "gaze_deadband_deg": "0.8",
            "s5_aoproxy": "1", "s5_sun_cascade0": "2.5", "s5_fdm_max_frag_area": "2",
        })
        completed.append("run3_msaa4_2x2")

        r4 = run_ab_case(repo_root, args.serial, out_dir, "run4_smooth_fovea_msaa4", bench_map, {
            "refresh_hz": "72", "render_percent": "68", "sharpen_mode": "supersample_only",
            "s5_msaa": "4", "s5_aniso": "3", "s5_indirect_spec": "-1",
            "s5_custom_resolve": best_resolve, "s5_depth_prepass": "1", "s5_fove_square": "0",
            "s5_fove_inner": "0.26", "s5_fove_outer": "0.52", "s5_fove_min": "48",
            "gaze_vergence_diopters": "0.85", "gaze_deadband_deg": "0.8",
            "s5_aoproxy": "1", "s5_sun_cascade0": "2.5", "s5_fdm_max_frag_area": "4",
        })
        completed.append("run4_smooth_fovea_msaa4")

        # Choose better 72Hz candidate between r3 and r4 for prepass probe
        r4_fps = float(r4.get("steady_perf", {}).get("steady_fps_mean") or r4.get("metrics", {}).get("window_fps") or 0.0)
        r4_ha = float(r4.get("steady_perf", {}).get("steady_host_added_p50") or 99.0)
        base_r5 = r4["knobs"] if (r4_fps >= 71.0 and r4_ha <= 13.0) else r3["knobs"]
        r5_knobs = dict(base_r5)
        r5_knobs["s5_depth_prepass"] = "0"
        run_ab_case(repo_root, args.serial, out_dir, "run5_depth_prepass0_probe", bench_map, r5_knobs)
        completed.append("run5_depth_prepass0_probe")

        run_ab_case(repo_root, args.serial, out_dir, "run6_90hz_probe", bench_map, {
            "refresh_hz": "90", "render_percent": "56", "sharpen_mode": "supersample_only",
            "s5_msaa": "2", "s5_aniso": "3", "s5_indirect_spec": "-1",
            "s5_custom_resolve": best_resolve, "s5_depth_prepass": "1", "s5_fove_square": "0",
            "gaze_vergence_diopters": "0.85", "gaze_deadband_deg": "0.8",
            "s5_aoproxy": "1", "s5_sun_cascade0": "2.5", "s5_fdm_max_frag_area": "4",
        })
        completed.append("run6_90hz_probe")

        verify_saves_unchanged(args.serial, pre_sha_path)
        write_state(out_dir, "completed_matrix", "done", completed, {"best_resolve": best_resolve})
        print("\n=== ALL WAVE 12 ON-DEVICE A/B RUNS COMPLETE ===", flush=True)
        return 0

    except DeviceDisconnectedError as exc:
        print(f"\n[NO_DEVICE] Headset unplugged/unavailable at step={current_step}: {exc}", flush=True)
        write_state(out_dir, "paused_no_device", current_step, completed, {"reason": str(exc)})
        return RC_TEMP_NO_DEVICE


if __name__ == "__main__":
    raise SystemExit(main())
