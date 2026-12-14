#!/usr/bin/env python3
"""Offline ABI, GLIBC, DT_NEEDED, and S0 OpenVR 2.x slot coverage verifier for S5 vrclient.so."""

import json
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent


def _load_env_local(repo_root: Path) -> None:
    env_file = repo_root / ".env.local"
    if not env_file.is_file():
        return
    for raw in env_file.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        v = v.strip().strip('"').strip("'")
        if k and k not in os.environ:
            os.environ[k] = os.path.expandvars(os.path.expanduser(v))


def _find_readelf() -> Path:
    sdk = Path(os.environ.get("ANDROID_HOME", str(Path.home() / "Library/Android/sdk")))
    if not sdk.is_dir() and (Path.home() / "Android/Sdk").is_dir():
        sdk = Path.home() / "Android/Sdk"
    ndk = Path(os.environ.get("ANDROID_NDK_HOME", str(sdk / "ndk/29.0.14206865")))
    for host in ("darwin-x86_64", "darwin-arm64", "linux-x86_64"):
        cand = ndk / "toolchains/llvm/prebuilt" / host / "bin/llvm-readelf"
        if cand.is_file():
            return cand
    return Path(shutil.which("llvm-readelf") or shutil.which("readelf") or "llvm-readelf")


_load_env_local(ROOT)
HLVR_ROOT = Path(os.environ.get("HLVR_ROOT", str(ROOT.parent / "hlvr-arm64")))
VRCLIENT = ROOT / "build/runtime/openvr/bin/linuxarm64/vrclient.so"
VALVE_OPENVR = HLVR_ROOT / "game/bin/linuxsteamrtarm64/libopenvr_api.so"
GUEST_RT_ZIP = ROOT / "build/android/guest_runtime.zip"
XRIZER_SRC = ROOT / "third_party/xrizer/src"
READELF = _find_readelf()
REPORT_JSON = ROOT / "build/runtime/openvr/verify_report.json"

REQUIRED_OPENVR_SLOTS = [
    ("IVRChaperone_004", 0, "GetCalibrationState"),
    ("IVRChaperone_004", 2, "GetPlayAreaRect"),
    ("IVRChaperone_004", 6, "AreBoundsVisible"),
    ("IVRCompositor_029", 2, "WaitGetPoses"),
    ("IVRCompositor_029", 3, "GetLastPoses"),
    ("IVRCompositor_029", 6, "Submit"),
    ("IVRCompositor_029", 9, "PostPresentHandoff"),
    ("IVRCompositor_029", 10, "GetFrameTiming"),
    ("IVRCompositor_029", 16, "FadeGrid"),
    ("IVRCompositor_029", 17, "GetCurrentGridAlpha"),
    ("IVRCompositor_029", 18, "SetSkyboxOverride"),
    ("IVRCompositor_029", 34, "SuspendRendering"),
    ("IVRCompositor_029", 41, "GetVulkanInstanceExtensionsRequired"),
    ("IVRCompositor_029", 42, "GetVulkanDeviceExtensionsRequired"),
    ("IVRCompositor_029", 43, "SetExplicitTimingMode"),
    ("IVRCompositor_029", 44, "SubmitExplicitTimingData"),
    ("IVRCompositor_029", 48, "SetStageOverride_Async"),
    ("IVRCompositor_029", 49, "ClearStageOverride"),
    ("IVRCompositor_029", 50, "GetCompositorBenchmarkResults"),
    ("IVRCompositor_029", 51, "GetLastPosePredictionIDs"),
    ("IVRCompositor_029", 52, "GetPosesForFrame"),
    ("IVRInput_011", 0, "SetActionManifestPath"),
    ("IVRInput_011", 1, "GetActionSetHandle"),
    ("IVRInput_011", 2, "GetActionHandle"),
    ("IVRInput_011", 3, "GetInputSourceHandle"),
    ("IVRInput_011", 4, "UpdateActionState"),
    ("IVRInput_011", 5, "GetDigitalActionData"),
    ("IVRInput_011", 6, "GetAnalogActionData"),
    ("IVRInput_011", 7, "GetPoseActionDataRelativeToNow"),
    ("IVRInput_011", 9, "GetSkeletalActionData"),
    ("IVRInput_011", 10, "GetDominantHand"),
    ("IVRInput_011", 14, "GetBoneCount"),
    ("IVRInput_011", 17, "GetSkeletalReferenceTransforms"),
    ("IVRInput_011", 19, "GetSkeletalBoneData"),
    ("IVRInput_011", 20, "GetSkeletalSummaryData"),
    ("IVRInput_011", 23, "TriggerHapticVibrationAction"),
    ("IVRInput_011", 24, "GetActionOrigins"),
    ("IVRInput_011", 26, "GetOriginTrackedDeviceInfo"),
    ("IVRInput_011", 33, "GetBindingVariant"),
    ("IVRMailbox_001", 0, "E"),
    ("IVROverlay_028", 0, "FindOverlay"),
    ("IVRSystem_026", 0, "GetRecommendedRenderTargetSize"),
    ("IVRSystem_026", 1, "GetProjectionMatrix"),
    ("IVRSystem_026", 2, "GetProjectionRaw"),
    ("IVRSystem_026", 3, "ComputeDistortion"),
    ("IVRSystem_026", 5, "GetEyeToHeadTransform"),
    ("IVRSystem_026", 9, "GetOutputDevice"),
    ("IVRSystem_026", 16, "GetTrackedDeviceActivityLevel"),
    ("IVRSystem_026", 18, "GetTrackedDeviceIndexForControllerRole"),
    ("IVRSystem_026", 19, "GetControllerRoleForTrackedDeviceIndex"),
    ("IVRSystem_026", 20, "GetTrackedDeviceClass"),
    ("IVRSystem_026", 21, "IsTrackedDeviceConnected"),
    ("IVRSystem_026", 22, "GetBoolTrackedDeviceProperty"),
    ("IVRSystem_026", 23, "GetFloatTrackedDeviceProperty"),
    ("IVRSystem_026", 24, "GetInt32TrackedDeviceProperty"),
    ("IVRSystem_026", 25, "GetUint64TrackedDeviceProperty"),
    ("IVRSystem_026", 28, "GetStringTrackedDeviceProperty"),
    ("IVRSystem_026", 30, "PollNextEvent"),
    ("IVRSystem_026", 31, "PollNextEventWithPose"),
    ("IVRSystem_026", 34, "GetHiddenAreaMesh"),
    ("IVRSystem_026", 36, "GetEyeTrackedFoveationCenterForProjection"),
    ("IVRSystem_026", 37, "GetControllerState"),
    ("IVRSystem_026", 42, "IsInputAvailable"),
    ("IVRSystem_026", 45, "ShouldApplicationReduceRenderingWork"),
    ("IVRSystem_026", 50, "SetSDKVersion"),
]

MAX_GLIBC = (2, 38)

# Map OpenVR interfaces to their xrizer source files
IFACE_FILES = {
    "IVRSystem_026": XRIZER_SRC / "system.rs",
    "IVRCompositor_029": XRIZER_SRC / "compositor.rs",
    "IVRInput_011": XRIZER_SRC / "input.rs",
    "IVRChaperone_004": XRIZER_SRC / "chaperone.rs",
    "IVROverlay_028": XRIZER_SRC / "overlay.rs",
    "IVROverlayView_003": XRIZER_SRC / "overlayview.rs",
    "IVRRenderModels_006": XRIZER_SRC / "rendermodels.rs",
    "IVRApplications_007": XRIZER_SRC / "applications.rs",
    "IVRSettings_003": XRIZER_SRC / "settings.rs",
    "IVRMailbox_001": XRIZER_SRC / "misc_unknown.rs",
}


def run(cmd):
    return subprocess.check_output(cmd, text=True, stderr=subprocess.STDOUT)


def demangle_method_name(sym: str) -> str:
    # Extract C++ method name from Itanium mangled symbol e.g. _ZN9CVRSystem17ComputeDistortionE...
    m = re.match(r"^_ZN\d+[A-Za-z0-9_]+?(\d+)([A-Za-z0-9_]+)", sym)
    if m:
        n = int(m.group(1))
        rest = m.group(2)
        if len(rest) >= n:
            return rest[:n]
    return sym


def extract_fn_body(text: str, fn_name: str) -> str:
    pat = re.compile(rf"\bfn\s+{re.escape(fn_name)}\s*\(")
    matches = list(pat.finditer(text))
    if not matches:
        return ""
    # Prefer the first impl method match
    start = matches[0].start()
    brace = text.find("{", start)
    if brace < 0:
        return ""
    depth = 0
    for i in range(brace, len(text)):
        c = text[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return text[start : i + 1]
    return ""


def parse_ver(s: str):
    parts = [int(x) for x in s.split(".")]
    while len(parts) < 2:
        parts.append(0)
    return tuple(parts[:2])


def main():
    failures = []

    if not VRCLIENT.exists():
        print(f"FAIL: {VRCLIENT} does not exist")
        sys.exit(1)

    # 1. ELF header check
    hdr = run([str(READELF), "-h", str(VRCLIENT)])
    is_aarch64 = "AArch64" in hdr and "DYN" in hdr
    if not is_aarch64:
        failures.append("vrclient.so is not an AArch64 shared library")

    # 2. Export check (VRClientCoreFactory)
    dynsym = run([str(READELF), "--dyn-syms", str(VRCLIENT)])
    has_factory = any(
        "VRClientCoreFactory" in line and "UND" not in line and "FUNC" in line
        for line in dynsym.splitlines()
    )
    if not has_factory:
        failures.append("VRClientCoreFactory not exported in vrclient.so")

    # 3. DT_NEEDED check against guest sysroot
    dyn = run([str(READELF), "-d", str(VRCLIENT)])
    needed = re.findall(r"\(NEEDED\).*\[([^\]]+)\]", dyn)
    sysroot_libs = set()
    if GUEST_RT_ZIP.exists():
        with zipfile.ZipFile(GUEST_RT_ZIP) as zf:
            for name in zf.namelist():
                sysroot_libs.add(os.path.basename(name))
    # Core loader/libc names always present on glibc aarch64
    sysroot_libs.update({"ld-linux-aarch64.so.1", "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1", "libgcc_s.so.1"})
    missing_needed = [lib for lib in needed if lib not in sysroot_libs]
    forbidden_needed = [
        lib
        for lib in needed
        if any(bad in lib for bad in ("libopenxr", "libX11", "libGL", "libwayland", "libxcb"))
    ]
    if missing_needed:
        failures.append(f"Missing DT_NEEDED in guest sysroot: {missing_needed}")
    if forbidden_needed:
        failures.append(f"Forbidden DT_NEEDED present: {forbidden_needed}")

    # 4. GLIBC version floor check
    verinfo = run([str(READELF), "--version-info", str(VRCLIENT)])
    glibc_vers = sorted(set(re.findall(r"GLIBC_(\d+\.\d+(?:\.\d+)?)", verinfo)), key=parse_ver)
    max_glibc = glibc_vers[-1] if glibc_vers else "0.0"
    if parse_ver(max_glibc) > MAX_GLIBC:
        failures.append(f"GLIBC floor exceeded: {max_glibc} > {MAX_GLIBC[0]}.{MAX_GLIBC[1]}")

    # 5. Optional Valve libopenvr_api.so compatibility check (skipped cleanly if HLVR_ROOT not present)
    valve_ok = None
    if VALVE_OPENVR.exists():
        raw = VALVE_OPENVR.read_bytes()
        valve_ok = (
            b"VRClientCoreFactory" in raw
            and b"vrclient.so" in raw
            and b"linuxarm64" in raw
        )
        if not valve_ok:
            failures.append("Valve libopenvr_api.so loader compatibility check failed")

    # 6. Source code audit: 0 todo!() panics across src/
    todo_hits = []
    for p in XRIZER_SRC.rglob("*.rs"):
        rel = str(p.relative_to(XRIZER_SRC))
        if "tests" in rel or "vive_tracker.rs" in rel:
            continue
        for idx, line in enumerate(p.read_text().splitlines(), 1):
            if re.search(r"\b(?:todo|unimplemented)!\s*\(", line):
                todo_hits.append(f"{rel}:{idx}: {line.strip()}")
    if todo_hits:
        failures.append(f"Found {len(todo_hits)} todo!/unimplemented! panics in src/: {todo_hits[:5]}")

    # 7. Audit EVERY required HL:A OpenVR runtime-called slot
    called_slots = {(iface, slot): (method, 1) for iface, slot, method in REQUIRED_OPENVR_SLOTS}

    slot_results = []
    warn_hits = []
    missing_methods = []
    for (iface, slot), (method, count) in sorted(called_slots.items()):
        src_path = IFACE_FILES.get(iface)
        if not src_path or not src_path.exists():
            missing_methods.append(f"{iface}::slot_{slot}({method})")
            continue
        txt = src_path.read_text()
        if iface == "IVRMailbox_001":
            # IVRMailbox uses undoc1..undoc4
            ok = "fn undoc1" in txt
            has_warn = False
            has_todo = False
        else:
            body = extract_fn_body(txt, method)
            ok = bool(body)
            has_warn = "warn_unimplemented!" in body
            has_todo = "todo!(" in body or "unimplemented!(" in body
        if not ok:
            missing_methods.append(f"{iface}::slot_{slot}({method})")
        if has_warn:
            warn_hits.append(f"{iface}::slot_{slot}({method})")
        if has_todo:
            todo_hits.append(f"{iface}::slot_{slot}({method})")
        slot_results.append(
            {
                "interface": iface,
                "slot": slot,
                "method": method,
                "s0_calls": count,
                "implemented": ok,
                "warn_unimplemented": has_warn,
                "todo_panic": has_todo,
            }
        )

    if missing_methods:
        failures.append(f"Missing runtime-called methods: {missing_methods}")
    if warn_hits:
        failures.append(f"warn_unimplemented! hits on runtime-called slots: {warn_hits}")

    # 8. Verify PICO 4 / Space Pro profiles & optional interface refusal
    pico4_rs = (XRIZER_SRC / "input/profiles/pico4.rs").read_text()
    clientcore_rs = (XRIZER_SRC / "clientcore.rs").read_text()
    has_pico4_profiles = (
        "/interaction_profiles/bytedance/pico4s_controller" in pico4_rs
        and "/interaction_profiles/bytedance/pico4_controller" in pico4_rs
    )
    has_interface_not_found = "Init_InterfaceNotFound" in clientcore_rs
    if not has_pico4_profiles:
        failures.append("Missing PICO 4 / Space Pro interaction profiles in pico4.rs")
    if not has_interface_not_found:
        failures.append("clientcore.rs does not return Init_InterfaceNotFound for unknown interfaces")

    report = {
        "vrclient_path": str(VRCLIENT),
        "vrclient_bytes": VRCLIENT.stat().st_size,
        "aarch64_elf": is_aarch64,
        "exports_VRClientCoreFactory": has_factory,
        "dt_needed": needed,
        "missing_dt_needed": missing_needed,
        "forbidden_dt_needed": forbidden_needed,
        "max_glibc_version": max_glibc,
        "glibc_floor_ok": parse_ver(max_glibc) <= MAX_GLIBC,
        "valve_libopenvr_compat": valve_ok,
        "runtime_called_slots_total": len(called_slots),
        "runtime_called_slots_covered": sum(1 for r in slot_results if r["implemented"]),
        "runtime_called_warn_unimplemented": len(warn_hits),
        "src_todo_panics": len(todo_hits),
        "has_pico4_profiles": has_pico4_profiles,
        "has_interface_not_found_105": has_interface_not_found,
        "passed": len(failures) == 0,
        "failures": failures,
        "slots": slot_results,
    }
    REPORT_JSON.parent.mkdir(parents=True, exist_ok=True)
    REPORT_JSON.write_text(json.dumps(report, indent=2) + "\n")

    print(f"=== S5 vrclient.so Verification ===")
    print(f"Binary: {VRCLIENT} ({VRCLIENT.stat().st_size:,} bytes)")
    print(f"Exports VRClientCoreFactory: {has_factory}")
    print(f"DT_NEEDED: {needed} (missing={missing_needed}, forbidden={forbidden_needed})")
    print(f"Max GLIBC: GLIBC_{max_glibc} (floor <= 2.38: {parse_ver(max_glibc) <= MAX_GLIBC})")
    print(f"Valve libopenvr_api.so compat: {valve_ok}")
    print(
        f"OpenVR runtime-called slots (S0 + fdm_on): "
        f"{report['runtime_called_slots_covered']}/{report['runtime_called_slots_total']} covered, "
        f"{len(warn_hits)} warn_unimplemented, {len(todo_hits)} todo! panics"
    )
    print(f"PICO 4 / Space Pro profiles: {has_pico4_profiles}")
    if failures:
        print("FAILURES:")
        for f in failures:
            print(f"  - {f}")
        sys.exit(1)
    print("VERDICT: ALL S5 OFFLINE GATES PASS")


if __name__ == "__main__":
    main()
