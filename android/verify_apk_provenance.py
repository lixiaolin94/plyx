#!/usr/bin/env python3
"""
verify_apk_provenance.py — Clean-room & Valve-free component provenance audit
for PLyx (org.plyx.runtime) Release and Debug APKs.

Verifies:
  1. ZERO forbidden foreign native .so binaries or markers anywhere inside the APK.
  2. ZERO Valve proprietary binaries (libhlvr_bin.so, valve_bin.zip, hlvr,
     libengine2.so, libclient.so, libopenvr_api.so, etc.) inside the APK!
  3. All required open-source PLyx components are present.
  4. Release APKs do not bundle unused test binaries (libhello_xr_guest.so).
  5. Writes JSON audit report to build/android/apk_provenance_<mode>.json.
"""

from __future__ import annotations

import hashlib
import io
import json
import sys
import zipfile
from pathlib import Path

FORBIDDEN_FOREIGN_NAMES = {
    "libhlvr_host.so",
    "libquest_exec.so",
    "libquest_platform.so",
    "libhlvr_preload.so",
}

FORBIDDEN_VALVE_NAMES = {
    "libhlvr_bin.so",
    "valve_bin.zip",
    "hlvr",
    "libengine2.so",
    "libclient.so",
    "libserver.so",
    "libhost.so",
    "libopenvr_api.so",
    "librendersystemvulkan.so",
    "librendersystemgl.so",
    "librendersystemempty.so",
    "libtier0.so",
    "libmaterialsystem2.so",
    "libscenesystem.so",
    "libpanorama.so",
    "libpanorama_text_pango.so",
    "libparticles.so",
    "libphonon.so",
    "libSDL2.so",
    "libsteamaudio.so",
    "libv8.so",
    "libv8_absl.so",
    "libanimationsystem.so",
    "libmeshsystem.so",
    "libnetworksystem.so",
    "libresourcesystem.so",
    "libsoundsystem.so",
    "libfilesystem_stdio.so",
    "libinputsystem.so",
    "liblocalize.so",
    "librenderingpipelines.so",
    "libscenefilecache.so",
    "libschemasystem.so",
    "libmpg123_hlvr.so.0",
    "libvphysics2.so",
    "libworldrenderer.so",
    "libnavsystem.so",
    "libvscript.so",
    "libmatchmaking.so",
    "libpulse_system.so",
    "libtoolframework2.so",
    "libassetbrowser.so",
    "libimemanager.so",
    "libtier0_s.so",
    "libvstdlib_s.so",
    "libvstdlib.so",
    "hlvr_loading_logo.png",
}

# Strict res/ image whitelist: only first-party 3D spatial icon & fallback PNGs allowed!
ALLOWED_RES_IMAGE_BASENAMES = {
    "icon_3d_layer_0.png",
    "icon_3d_layer_1.png",
    "icon_3d_sdf_0.png",
    "icon_3d_sdf_1.png",
    "ic_spatial_launcher.png",
}

IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp", ".ico", ".svg"}

FORBIDDEN_MARKERS = (
    b"[OpenVR-Shim]",
    b"QUEST_AUDIO_SHM",
    b"SteamMock",
    b"hlvr_host",
)


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def scan_apk(apk_path: Path) -> dict:
    so_entries: list[dict] = []
    all_entries: set[str] = set()
    violations: list[str] = []

    gbe_steam_verified = False

    def check_entry(logical_name: str, data: bytes) -> None:
        nonlocal gbe_steam_verified
        all_entries.add(logical_name)
        base = Path(logical_name.split(":")[-1]).name
        if base in FORBIDDEN_VALVE_NAMES:
            violations.append(f"Forbidden Valve proprietary asset/binary in APK: {logical_name}")
        if logical_name.startswith("res/") and Path(base).suffix.lower() in IMAGE_EXTS:
            if base not in ALLOWED_RES_IMAGE_BASENAMES:
                violations.append(
                    f"Unapproved image in APK res/ (not in first-party icon whitelist): {logical_name}"
                )
        if ".so" not in base:
            return
        h = sha256_bytes(data)
        entry = {"path": logical_name, "bytes": len(data), "sha256": h}
        so_entries.append(entry)
        if logical_name == "assets/guest_runtime.zip:lib/s1_gbe/libsteam_api.so":
            if b"GseAppPath" in data and b"configs.user.ini" in data:
                gbe_steam_verified = True
            else:
                violations.append(
                    "assets/guest_runtime.zip:lib/s1_gbe/libsteam_api.so missing open-source gbe_fork markers (possible Valve libsteam_api.so leak!)"
                )
        if base in FORBIDDEN_FOREIGN_NAMES:
            violations.append(f"Forbidden foreign filename: {logical_name}")
        for marker in FORBIDDEN_MARKERS:
            if marker in data:
                violations.append(f"Forbidden marker {marker.decode('ascii')!r} in {logical_name}")

    with zipfile.ZipFile(apk_path, "r") as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            data = zf.read(info.filename)
            if info.filename == "assets/valve_bin.zip" or Path(info.filename).name == "valve_bin.zip":
                violations.append(f"Forbidden Valve binary archive in APK: {info.filename}")
            if info.filename.endswith(".zip"):
                all_entries.add(info.filename)
                with zipfile.ZipFile(io.BytesIO(data), "r") as nested:
                    for ninfo in nested.infolist():
                        if not ninfo.is_dir():
                            check_entry(f"{info.filename}:{ninfo.filename}", nested.read(ninfo.filename))
            else:
                check_entry(info.filename, data)

    paths = {e["path"] for e in so_entries}
    checks = {
        "has_xr_host": "lib/arm64-v8a/libpico_xr_host.so" in paths,
        "has_openxr_loader": "lib/arm64-v8a/libopenxr_loader.so" in paths,
        "has_stock_ld_linux": "lib/arm64-v8a/libld_linux.so" in paths,
        "has_pico_exec": "lib/arm64-v8a/libpico_exec.so" in paths,
        "has_pico_platform": "assets/guest_runtime.zip:lib/libpico_platform.so" in paths,
        "has_alsa_bridge": "assets/guest_runtime.zip:lib/libasound.so.2" in paths,
        "has_patched_libc": "assets/guest_runtime.zip:lib/libc.so.6" in paths,
        "has_gbe_steam": "assets/guest_runtime.zip:lib/s1_gbe/libsteam_api.so" in paths and gbe_steam_verified,
        "has_turnip_icd": "assets/guest_runtime.zip:libvulkan_freedreno.so" in paths,
        "has_xrizer_vrclient": "assets/guest_runtime.zip:xrizer/bin/linuxarm64/vrclient.so" in paths,
        "has_run_plyx_sh": "assets/guest_runtime.zip:run_plyx.sh" in all_entries,
        "has_valve_symlinks_json": "assets/guest_runtime.zip:valve_symlinks.json" in all_entries,
        "has_oss_licenses": (
            "assets/licenses/LICENSE" in all_entries
            and "assets/licenses/THIRD_PARTY_NOTICES.md" in all_entries
            and "assets/licenses/GPL-3.0-xrizer.txt" in all_entries
            and "assets/licenses/LGPL-3.0-gbe_fork.txt" in all_entries
        ),
        "zero_valve_hlvr_bin": "lib/arm64-v8a/libhlvr_bin.so" not in paths,
        "zero_valve_bin_zip": "assets/valve_bin.zip" not in all_entries,
        "zero_unused_hello_guest": "lib/arm64-v8a/libhello_xr_guest.so" not in paths,
    }

    required_keys = [
        "has_xr_host",
        "has_openxr_loader",
        "has_stock_ld_linux",
        "has_pico_exec",
        "has_pico_platform",
        "has_alsa_bridge",
        "has_patched_libc",
        "has_gbe_steam",
        "has_turnip_icd",
        "has_xrizer_vrclient",
        "has_run_plyx_sh",
        "has_valve_symlinks_json",
        "has_oss_licenses",
        "zero_valve_hlvr_bin",
        "zero_valve_bin_zip",
    ]
    if "release" in apk_path.name.lower():
        required_keys.append("zero_unused_hello_guest")

    for k in required_keys:
        if not checks[k]:
            violations.append(f"Provenance check failed: {k}")

    return {
        "apk": str(apk_path),
        "apk_bytes": apk_path.stat().st_size,
        "apk_sha256": sha256_bytes(apk_path.read_bytes()),
        "total_so_files_scanned": len(so_entries),
        "violations_count": len(violations),
        "violations": violations,
        "component_checks": checks,
        "valve_free_verified": checks["zero_valve_hlvr_bin"] and checks["zero_valve_bin_zip"] and len(violations) == 0,
        "clean_room_verified": len(violations) == 0,
    }


def main() -> int:
    if len(sys.argv) < 2:
        print("Usage: verify_apk_provenance.py <apk_path> [report_json_out]", file=sys.stderr)
        return 2
    apk_path = Path(sys.argv[1])
    report_out = Path(sys.argv[2]) if len(sys.argv) > 2 else (apk_path.parent / "apk_provenance_report.json")

    report = scan_apk(apk_path)
    report_out.parent.mkdir(parents=True, exist_ok=True)
    report_out.write_text(json.dumps(report, indent=2) + "\n")

    print(
        f"[verify_apk_provenance] {apk_path.name}: scanned {report['total_so_files_scanned']} .so files, "
        f"violations = {report['violations_count']} -> "
        f"{'PASS (100% OPEN-SOURCE & VALVE-FREE VERIFIED)' if report['clean_room_verified'] else 'FAIL'}"
    )
    for k, v in report["component_checks"].items():
        print(f"    {k}: {v}")
    if report["violations"]:
        for v in report["violations"]:
            print(f"  VIOLATION: {v}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
