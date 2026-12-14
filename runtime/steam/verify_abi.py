#!/usr/bin/env python3
"""Offline S1 ABI & Contract Gate for open-source gbe_fork libsteam_api.so.

Verifies:
  1. ELF header: ELF64 LSB shared object, AArch64.
  2. DT_SONAME == libsteam_api.so, and all DT_NEEDED libs are in the Ubuntu 24.04 glibc sysroot.
  3. Max symbol version ceilings:
       - GLIBC <= 2.38 (Ubuntu 24.04 glibc sysroot provides 2.39)
       - GLIBCXX <= 3.4.32 (or none when statically linking libc++)
       - CXXABI <= 1.3.9 (or none)
  4. 100% dynamic symbol export coverage of all 22 Valve-imported Steam* symbols.
  5. Presence of SteamClient023 + all 28 required HL:A Steam interface version strings.
  6. No leaked C++/protobuf internal symbols polluting global dynamic symbol table.
  7. Presence and validity of build/runtime/steam/steam_settings/ offline single-player config.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_SO = REPO_ROOT / "build" / "runtime" / "steam" / "libsteam_api.so"
DEFAULT_SETTINGS = REPO_ROOT / "build" / "runtime" / "steam" / "steam_settings"
DEFAULT_REPORT = REPO_ROOT / "build" / "runtime" / "steam" / "abi_verification.json"

ALLOWED_DT_NEEDED = {
    "libc.so.6",
    "libm.so.6",
    "libdl.so.2",
    "libpthread.so.0",
    "librt.so.1",
    "ld-linux-aarch64.so.1",
    "libgcc_s.so.1",
    "libstdc++.so.6",
}

REQUIRED_VALVE_STEAM_SYMBOLS = [
    "SteamAPI_GetHSteamPipe",
    "SteamAPI_GetHSteamUser",
    "SteamAPI_InitAnonymousUser",
    "SteamAPI_RegisterCallResult",
    "SteamAPI_RegisterCallback",
    "SteamAPI_RunCallbacks",
    "SteamAPI_SetBreakpadAppID",
    "SteamAPI_SetMiniDumpComment",
    "SteamAPI_SetTryCatchCallbacks",
    "SteamAPI_Shutdown",
    "SteamAPI_UnregisterCallResult",
    "SteamAPI_UnregisterCallback",
    "SteamAPI_UseBreakpadCrashHandler",
    "SteamGameServer_GetHSteamUser",
    "SteamGameServer_RunCallbacks",
    "SteamGameServer_Shutdown",
    "SteamInternal_ContextInit",
    "SteamInternal_CreateInterface",
    "SteamInternal_FindOrCreateGameServerInterface",
    "SteamInternal_FindOrCreateUserInterface",
    "SteamInternal_GameServer_Init_V2",
    "SteamInternal_SteamAPI_Init",
]

REQUIRED_COVERED_INTERFACES = [
    "STEAMAPPS_INTERFACE_VERSION009",
    "STEAMHTMLSURFACE_INTERFACE_VERSION_005",
    "STEAMHTTP_INTERFACE_VERSION003",
    "STEAMINVENTORY_INTERFACE_V003",
    "STEAMMUSIC_INTERFACE_VERSION001",
    "STEAMPARENTALSETTINGS_INTERFACE_VERSION001",
    "STEAMREMOTEPLAY_INTERFACE_VERSION004",
    "STEAMREMOTESTORAGE_INTERFACE_VERSION016",
    "STEAMSCREENSHOTS_INTERFACE_VERSION003",
    "STEAMUGC_INTERFACE_VERSION021",
    "STEAMUSERSTATS_INTERFACE_VERSION013",
    "STEAMVIDEO_INTERFACE_V007",
    "SteamClient023",
    "SteamController008",
    "SteamFriends018",
    "SteamGameServer015",
    "SteamGameServerStats001",
    "SteamGameStats001",
    "SteamInput007",
    "SteamMatchMaking009",
    "SteamMatchMakingServers003",
    "SteamNetworking006",
    "SteamNetworkingMessages002",
    "SteamNetworkingSockets013",
    "SteamNetworkingUtils004",
    "SteamParties002",
    "SteamUser023",
    "SteamUtils011",
]

MAX_GLIBC = (2, 38)
MAX_GLIBCXX = (3, 4, 32)
MAX_CXXABI = (1, 3, 9)


def find_readelf() -> str:
    candidates = [
        "/opt/homebrew/opt/llvm@22/bin/llvm-readelf",
        "/opt/homebrew/opt/llvm/bin/llvm-readelf",
        shutil.which("llvm-readelf"),
        shutil.which("aarch64-linux-gnu-readelf"),
        shutil.which("readelf"),
    ]
    for c in candidates:
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    raise RuntimeError("No readelf / llvm-readelf found on PATH or Homebrew llvm")


def parse_ver_tuple(ver_str: str) -> tuple[int, ...]:
    return tuple(int(x) for x in re.findall(r"\d+", ver_str))


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_readelf(readelf: str, args: list[str], so_path: Path) -> str:
    return subprocess.check_output(
        [readelf, *args, str(so_path)],
        stderr=subprocess.STDOUT,
        text=True,
    )


def verify_elf(so_path: Path) -> dict[str, Any]:
    readelf = find_readelf()
    errors: list[str] = []
    warnings: list[str] = []

    hdr = run_readelf(readelf, ["-h"], so_path)
    dyn = run_readelf(readelf, ["-d"], so_path)
    ver = run_readelf(readelf, ["--version-info"], so_path)
    syms_out = run_readelf(readelf, ["--dyn-syms", "--wide"], so_path)

    is_elf64 = "ELF64" in hdr
    is_aarch64 = "AArch64" in hdr
    is_dyn = "DYN (Shared object file)" in hdr or "DYN (Position-Independent" in hdr
    if not (is_elf64 and is_aarch64 and is_dyn):
        errors.append(
            f"ELF header mismatch: ELF64={is_elf64}, AArch64={is_aarch64}, DYN={is_dyn}"
        )

    soname_m = re.search(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", dyn)
    soname = soname_m.group(1) if soname_m else None
    if soname != "libsteam_api.so":
        errors.append(f"Expected DT_SONAME 'libsteam_api.so', got {soname!r}")

    dt_needed = re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", dyn)
    disallowed_needed = sorted(set(dt_needed) - ALLOWED_DT_NEEDED)
    if disallowed_needed:
        errors.append(f"Disallowed DT_NEEDED libraries not in sysroot: {disallowed_needed}")

    verneed_section = ver
    if "Version needs section" in ver:
        verneed_section = ver.split("Version needs section", 1)[1]
    elif "VersionNeeds" in ver:
        verneed_section = ver.split("VersionNeeds", 1)[1]

    glibc_tags = sorted(
        set(re.findall(r"GLIBC_[0-9]+(?:\.[0-9]+)+", verneed_section)),
        key=parse_ver_tuple,
    )
    glibcxx_tags = sorted(
        set(re.findall(r"GLIBCXX_[0-9]+(?:\.[0-9]+)+", verneed_section)),
        key=parse_ver_tuple,
    )
    cxxabi_tags = sorted(
        set(re.findall(r"CXXABI_[0-9]+(?:\.[0-9]+)+", verneed_section)),
        key=parse_ver_tuple,
    )

    max_glibc = glibc_tags[-1] if glibc_tags else None
    max_glibcxx = glibcxx_tags[-1] if glibcxx_tags else None
    max_cxxabi = cxxabi_tags[-1] if cxxabi_tags else None

    if max_glibc and parse_ver_tuple(max_glibc) > MAX_GLIBC:
        errors.append(f"Max GLIBC version {max_glibc} exceeds ceiling GLIBC_2.38")
    if max_glibcxx and parse_ver_tuple(max_glibcxx) > MAX_GLIBCXX:
        errors.append(f"Max GLIBCXX version {max_glibcxx} exceeds ceiling GLIBCXX_3.4.32")
    if max_cxxabi and parse_ver_tuple(max_cxxabi) > MAX_CXXABI:
        errors.append(f"Max CXXABI version {max_cxxabi} exceeds ceiling CXXABI_1.3.9")

    exported_syms: set[str] = set()
    for line in syms_out.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[0].endswith(":"):
            bind = parts[4]
            ndx = parts[6]
            raw_name = parts[7]
            sym_name = raw_name.split("@", 1)[0]
            if ndx != "UND" and bind in ("GLOBAL", "WEAK"):
                exported_syms.add(sym_name)

    missing_syms = sorted(s for s in REQUIRED_VALVE_STEAM_SYMBOLS if s not in exported_syms)
    if missing_syms:
        errors.append(f"Missing {len(missing_syms)} required Steam symbols: {missing_syms}")

    leaked_internal = sorted(
        s for s in exported_syms
        if s.startswith(("_ZN6google8protobuf", "_ZNSt3__1", "_ZNKSt3__1"))
    )
    if leaked_internal:
        errors.append(
            f"Leaked {len(leaked_internal)} internal libc++/protobuf symbols in .dynsym "
            f"(sample: {leaked_internal[:5]})"
        )

    raw_bytes = so_path.read_bytes()
    missing_covered_ifaces = sorted(
        iface for iface in REQUIRED_COVERED_INTERFACES if iface.encode("ascii") not in raw_bytes
    )
    if missing_covered_ifaces:
        errors.append(
            f"Missing {len(missing_covered_ifaces)} covered interface strings in binary: "
            f"{missing_covered_ifaces}"
        )

    return {
        "binary_path": str(so_path),
        "size_bytes": so_path.stat().st_size,
        "sha256": sha256_file(so_path),
        "elf": {
            "elf64": is_elf64,
            "aarch64": is_aarch64,
            "shared_object": is_dyn,
            "soname": soname,
            "dt_needed": dt_needed,
            "disallowed_dt_needed": disallowed_needed,
        },
        "symbol_versions": {
            "glibc_tags": glibc_tags,
            "max_glibc": max_glibc,
            "glibcxx_tags": glibcxx_tags,
            "max_glibcxx": max_glibcxx,
            "cxxabi_tags": cxxabi_tags,
            "max_cxxabi": max_cxxabi,
        },
        "exports": {
            "total_exported_global_weak": len(exported_syms),
            "required_valve_steam_symbols": len(REQUIRED_VALVE_STEAM_SYMBOLS),
            "covered_valve_steam_symbols": len(REQUIRED_VALVE_STEAM_SYMBOLS) - len(missing_syms),
            "missing_valve_steam_symbols": missing_syms,
            "exported_steam_symbols": sorted(s for s in exported_syms if "Steam" in s or "steam" in s),
            "leaked_internal_symbols_count": len(leaked_internal),
        },
        "interfaces": {
            "required_covered_count": len(REQUIRED_COVERED_INTERFACES),
            "found_covered_count": len(REQUIRED_COVERED_INTERFACES) - len(missing_covered_ifaces),
            "missing_covered": missing_covered_ifaces,
            "steamclient023_present": b"SteamClient023" in raw_bytes,
        },
        "errors": errors,
        "warnings": warnings,
    }


def verify_settings(settings_dir: Path) -> dict[str, Any]:
    errors: list[str] = []
    files_checked: dict[str, Any] = {}

    if not settings_dir.is_dir():
        return {
            "settings_dir": str(settings_dir),
            "exists": False,
            "errors": [f"steam_settings directory missing: {settings_dir}"],
        }

    appid_file = settings_dir / "steam_appid.txt"
    if not appid_file.is_file():
        errors.append("Missing steam_appid.txt")
    else:
        appid = appid_file.read_text(encoding="utf-8").strip()
        files_checked["steam_appid.txt"] = appid
        if appid != "546560":
            errors.append(f"steam_appid.txt expected '546560', got {appid!r}")

    for flag_file in ("offline.txt", "disable_networking.txt", "disable_overlay.txt"):
        p = settings_dir / flag_file
        files_checked[flag_file] = p.is_file()
        if not p.is_file():
            errors.append(f"Missing required offline/quiet flag file: {flag_file}")

    user_ini = settings_dir / "configs.user.ini"
    if not user_ini.is_file():
        errors.append("Missing configs.user.ini")
    else:
        txt = user_ini.read_text(encoding="utf-8")
        files_checked["configs.user.ini_bytes"] = len(txt)
        if not re.search(r"(?m)^\s*language\s*=\s*schinese\s*$", txt):
            errors.append("configs.user.ini must set language=schinese")

    main_ini = settings_dir / "configs.main.ini"
    if main_ini.is_file():
        txt = main_ini.read_text(encoding="utf-8")
        files_checked["configs.main.ini_bytes"] = len(txt)
        files_checked["configs.main.ini_offline"] = bool(
            re.search(r"(?m)^\s*offline\s*=\s*1\s*$", txt)
        )
        files_checked["configs.main.ini_disable_networking"] = bool(
            re.search(r"(?m)^\s*disable_networking\s*=\s*1\s*$", txt)
        )

    return {
        "settings_dir": str(settings_dir),
        "exists": True,
        "files_checked": files_checked,
        "errors": errors,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify S1 gbe_fork libsteam_api.so ABI contract")
    ap.add_argument("--so", type=Path, default=DEFAULT_SO, help="Path to built libsteam_api.so")
    ap.add_argument("--settings", type=Path, default=DEFAULT_SETTINGS, help="Path to steam_settings dir")
    ap.add_argument("--report", type=Path, default=DEFAULT_REPORT)
    args = ap.parse_args()

    if not args.so.is_file():
        print(f"FAIL: libsteam_api.so not found at {args.so}", file=sys.stderr)
        return 1

    elf_res = verify_elf(args.so)
    cfg_res = verify_settings(args.settings)

    all_errors = elf_res["errors"] + cfg_res["errors"]
    verdict = "PASS" if not all_errors else "FAIL"

    report = {
        "verdict": verdict,
        "elf_check": elf_res,
        "settings_check": cfg_res,
        "errors": all_errors,
    }

    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(f"S1 Offline ABI Contract Gate: {verdict}")
    print(f"  Binary:     {elf_res['binary_path']} ({elf_res['size_bytes']} bytes, sha256={elf_res['sha256'][:16]}...)")
    print(f"  SONAME:     {elf_res['elf']['soname']}")
    print(f"  DT_NEEDED:  {elf_res['elf']['dt_needed']}")
    print(f"  Max GLIBC:  {elf_res['symbol_versions']['max_glibc']} (limit <= GLIBC_2.38)")
    print(f"  Max GLIBCXX:{elf_res['symbol_versions']['max_glibcxx']} (limit <= GLIBCXX_3.4.32)")
    print(f"  Steam syms: {elf_res['exports']['covered_valve_steam_symbols']}/{elf_res['exports']['required_valve_steam_symbols']} Valve-imported covered (total exports: {elf_res['exports']['total_exported_global_weak']})")
    print(f"  Interfaces: {elf_res['interfaces']['found_covered_count']}/{elf_res['interfaces']['required_covered_count']} covered, SteamClient023={elf_res['interfaces']['steamclient023_present']}")
    print(f"  Settings:   {cfg_res['settings_dir']} (errors={len(cfg_res['errors'])})")
    print(f"  Report:     {args.report}")
    if all_errors:
        print("ERRORS:", file=sys.stderr)
        for e in all_errors:
            print(f"  - {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
