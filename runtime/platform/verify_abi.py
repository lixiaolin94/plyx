#!/usr/bin/env python3
"""Offline ELF / ABI verification for PLyx platform layer artifacts:
  - build/runtime/platform/libpico_exec.so
  - build/runtime/platform/libpico_platform.so
"""
import json
import os
import re
import shutil
import subprocess
import sys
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


def _find_readelf() -> str:
    sdk = Path(os.environ.get("ANDROID_HOME", str(Path.home() / "Library/Android/sdk")))
    if not sdk.is_dir() and (Path.home() / "Android/Sdk").is_dir():
        sdk = Path.home() / "Android/Sdk"
    ndk = Path(os.environ.get("ANDROID_NDK_HOME", str(sdk / "ndk/29.0.14206865")))
    for host in ("darwin-x86_64", "darwin-arm64", "linux-x86_64"):
        cand = ndk / "toolchains/llvm/prebuilt" / host / "bin/llvm-readelf"
        if cand.is_file():
            return str(cand)
    return shutil.which("llvm-readelf") or shutil.which("readelf") or "llvm-readelf"


_load_env_local(ROOT)
EXEC_SO = ROOT / "build/runtime/platform/libpico_exec.so"
PLAT_SO = ROOT / "build/runtime/platform/libpico_platform.so"
READELF = _find_readelf()

EXPECTED_PLATFORM_EXPORTS = {
    # dlopen / dlsym
    "dlopen",
    "dlsym",
    # SDL2 headless Vulkan
    "SDL_CreateWindow",
    "SDL_Vulkan_GetInstanceExtensions",
    "SDL_Vulkan_CreateSurface",
    # FUSE flock compat
    "flock",
    # File path redirects (/tmp, /proc/self/exe)
    "open",
    "open64",
    "openat",
    "readlink",
    "fopen",
    "fopen64",
    "access",
    "unlink",
    "mkdir",
    "stat",
    "lstat",
    # Userspace SysV semaphores
    "semget",
    "semop",
    "semtimedop",
    "semctl",
    # KGSL compat & libopenvr_api.so ABI shims
    "ioctl",
    "quest_kgsl_observe_begin",
    "quest_kgsl_observe_end",
    "quest_kgsl_gate_arm",
    "quest_kgsl_gate_release",
    # SIGSYS guard permanently pruned in Wave 3 (libpico_exec.so owns SIGSYS)
    # Engine logging overloads
    "LoggingSystem_LogDirect",
    "LoggingSystem_Log",
    "_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_tPKcz",
    "_Z17LoggingSystem_Logi17LoggingSeverity_t5ColorPKcz",
    "_Z17LoggingSystem_Logi17LoggingSeverity_tPK17LoggingMetaData_tPKcz",
    "_Z17LoggingSystem_Logi17LoggingSeverity_tPK17LoggingMetaData_t5ColorPKcz",
    "_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_t5ColorPKcz",
    "_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_tPK17LoggingMetaData_tPKcz",
    "_Z17LoggingSystem_Logi17LoggingSeverity_tRK14LeafCodeInfo_tPK17LoggingMetaData_t5ColorPKcz",
}

FORBIDDEN_PLATFORM_EXPORTS = {
    "isa_emulate",
    "isa_emulate_dump_stats",
    "quest_engine_memory_prepare",
    "quest_engine_memory_flush",
    "quest_gpu_trace_record_frame_submit",
    "quest_gpu_trace_set_frame_info",
    "quest_grey_sky_set_mode",
}


def run_readelf(path: Path, *args: str) -> str:
    res = subprocess.run([READELF, *args, str(path)], capture_output=True, text=True, check=True)
    return res.stdout


def verify_exec() -> dict:
    assert EXEC_SO.exists(), f"Missing {EXEC_SO}"
    hdr = run_readelf(EXEC_SO, "-h")
    phdrs = run_readelf(EXEC_SO, "-l")
    dyn = run_readelf(EXEC_SO, "-d")
    relocs = run_readelf(EXEC_SO, "-r")

    assert "Class:                             ELF64" in hdr
    assert "Type:                              DYN" in hdr
    assert "Machine:                           AArch64" in hdr
    assert "INTERP" not in phdrs, "libpico_exec.so must NOT have PT_INTERP!"
    assert "NEEDED" not in dyn, "libpico_exec.so must have 0 DT_NEEDED!"
    assert "no relocations" in relocs.lower() or "R_AARCH64_" not in relocs, (
        f"libpico_exec.so must have 0 relocations! Found:\n{relocs}"
    )

    m_align = re.findall(r"LOAD\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+(0x[0-9a-fA-F]+)", phdrs)
    assert m_align and all(int(a, 16) >= 0x4000 for a in m_align), f"Bad PT_LOAD alignment: {m_align}"

    return {
        "path": str(EXEC_SO),
        "size_bytes": EXEC_SO.stat().st_size,
        "arch": "AArch64",
        "type": "ET_DYN (static PIE)",
        "pt_interp": False,
        "dt_needed": [],
        "relocations": 0,
        "load_align": m_align,
        "pass": True,
    }


def verify_platform() -> dict:
    assert PLAT_SO.exists(), f"Missing {PLAT_SO}"
    hdr = run_readelf(PLAT_SO, "-h")
    dyn = run_readelf(PLAT_SO, "-d")
    syms = run_readelf(PLAT_SO, "--dyn-syms")
    ver = run_readelf(PLAT_SO, "-V")

    assert "Class:                             ELF64" in hdr
    assert "Type:                              DYN" in hdr
    assert "Machine:                           AArch64" in hdr

    needed = re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", dyn)
    sonames = re.findall(r"\(SONAME\)\s+Library soname:\s+\[([^\]]+)\]", dyn)
    assert sonames == ["libpico_platform.so"], f"Unexpected SONAME: {sonames}"
    allowed_needed = {"libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "ld-linux-aarch64.so.1"}
    bad_needed = [n for n in needed if n not in allowed_needed]
    assert not bad_needed, f"Forbidden DT_NEEDED: {bad_needed}"

    glibc_vers = sorted(set(re.findall(r"GLIBC_(\d+\.\d+)", ver)), key=lambda s: tuple(map(int, s.split("."))))
    assert glibc_vers, "No GLIBC version tags found"
    max_ver = tuple(map(int, glibc_vers[-1].split(".")))
    assert max_ver <= (2, 38), f"GLIBC version too new: {glibc_vers}"
    assert "GLIBCXX" not in ver and "CXXABI" not in ver, "Must not depend on libstdc++!"

    exports = set()
    for line in syms.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[0].endswith(":"):
            bind = parts[4]
            ndx = parts[6]
            name = parts[7].split("@")[0]
            if ndx != "UND" and bind in ("GLOBAL", "WEAK"):
                exports.add(name)

    missing = sorted(EXPECTED_PLATFORM_EXPORTS - exports)
    extra = sorted(exports - EXPECTED_PLATFORM_EXPORTS)
    forbidden = sorted(exports & FORBIDDEN_PLATFORM_EXPORTS)
    assert not missing, f"Missing expected exports: {missing}"
    assert not forbidden, f"Forbidden legacy symbols present: {forbidden}"
    assert not extra, f"Unexpected extra exports: {extra}"

    return {
        "path": str(PLAT_SO),
        "size_bytes": PLAT_SO.stat().st_size,
        "arch": "AArch64",
        "soname": sonames[0],
        "dt_needed": needed,
        "glibc_versions": [f"GLIBC_{v}" for v in glibc_vers],
        "max_glibc": f"GLIBC_{glibc_vers[-1]}",
        "export_count": len(exports),
        "exports_exact_match": True,
        "forbidden_symbols": [],
        "pass": True,
    }


def main() -> int:
    report = {
        "libpico_exec": verify_exec(),
        "libpico_platform": verify_platform(),
        "all_pass": True,
    }
    out_path = ROOT / "build/runtime/platform/abi_verification.json"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    print(f"[verify_abi] ALL CHECKS PASSED -> {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
