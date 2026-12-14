#!/usr/bin/env python3
"""
verify_alsa_bridge.py — Offline ABI, SONAME, and GLIBC floor check for
build/android/libasound.so.2 (clean-room ALSA -> AAudio bridge).

Works 100% offline with zero HLVR_ROOT required using the 38 standard ALSA PCM
API symbols imported by SDL2. When HLVR_ROOT is locally present, also cross-checks
against libSDL2.so.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent

REQUIRED_ALSA_SYMBOLS = [
    "snd_device_name_free_hint",
    "snd_device_name_get_hint",
    "snd_device_name_hint",
    "snd_pcm_avail",
    "snd_pcm_chmap_print",
    "snd_pcm_close",
    "snd_pcm_drain",
    "snd_pcm_get_chmap",
    "snd_pcm_hw_params",
    "snd_pcm_hw_params_any",
    "snd_pcm_hw_params_copy",
    "snd_pcm_hw_params_get_buffer_size",
    "snd_pcm_hw_params_get_channels",
    "snd_pcm_hw_params_get_period_size",
    "snd_pcm_hw_params_get_periods",
    "snd_pcm_hw_params_set_access",
    "snd_pcm_hw_params_set_buffer_size_near",
    "snd_pcm_hw_params_set_channels",
    "snd_pcm_hw_params_set_format",
    "snd_pcm_hw_params_set_period_size_near",
    "snd_pcm_hw_params_set_periods_first",
    "snd_pcm_hw_params_set_periods_min",
    "snd_pcm_hw_params_set_rate_near",
    "snd_pcm_hw_params_sizeof",
    "snd_pcm_nonblock",
    "snd_pcm_open",
    "snd_pcm_prepare",
    "snd_pcm_readi",
    "snd_pcm_recover",
    "snd_pcm_reset",
    "snd_pcm_sw_params",
    "snd_pcm_sw_params_current",
    "snd_pcm_sw_params_set_avail_min",
    "snd_pcm_sw_params_set_start_threshold",
    "snd_pcm_sw_params_sizeof",
    "snd_pcm_wait",
    "snd_pcm_writei",
    "snd_strerror",
]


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


_load_env_local(REPO_ROOT)
HLVR_ROOT = Path(os.environ.get("HLVR_ROOT", str(REPO_ROOT.parent / "hlvr-arm64")))
READELF = _find_readelf()
VALVE_SDL2 = HLVR_ROOT / "game/bin/linuxsteamrtarm64/libSDL2.so"


def main() -> int:
    so_path = Path(sys.argv[1]) if len(sys.argv) > 1 else (REPO_ROOT / "build/android/libasound.so.2")
    if not so_path.exists():
        print(f"ERROR: {so_path} not found", file=sys.stderr)
        return 1

    # 1. Start with standard 38 ALSA symbols (zero HLVR_ROOT dependency); augment with libSDL2.so if present
    exact_req = list(REQUIRED_ALSA_SYMBOLS)
    if VALVE_SDL2.is_file():
        sdl_raw = VALVE_SDL2.read_bytes()
        req_syms = sorted(set(m.decode() for m in re.findall(rb"\bsnd_[a-z0-9_]+\b", sdl_raw)))
        for s in req_syms:
            if (b"\x00" + s.encode() + b"\x00") in sdl_raw and s not in exact_req:
                exact_req.append(s)
        exact_req.sort()

    # 2. Inspect exported symbols in libasound.so.2
    out = subprocess.check_output([READELF, "-Ws", "--dyn-syms", str(so_path)], text=True)
    exported = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[6] != "UND":
            sym = parts[7].split("@")[0]
            exported.add(sym)

    missing = [s for s in exact_req if s not in exported]
    print(f"[verify_alsa_bridge] Required snd_* symbols: {len(exact_req)}, exported: {len(exported & set(exact_req))}, missing: {len(missing)}")
    if missing:
        print(f"ERROR: Missing symbols: {missing}", file=sys.stderr)
        return 1

    # 3. Verify SONAME & GLIBC <= 2.38
    dyn = subprocess.check_output([READELF, "-d", str(so_path)], text=True)
    assert "Library soname: [libasound.so.2]" in dyn, f"Missing SONAME libasound.so.2:\n{dyn}"

    ver = subprocess.check_output([READELF, "-V", str(so_path)], text=True)
    glibc_vers = sorted(set(re.findall(r"GLIBC_(\d+)\.(\d+)", ver)), key=lambda t: (int(t[0]), int(t[1])))
    max_glibc = f"GLIBC_{glibc_vers[-1][0]}.{glibc_vers[-1][1]}" if glibc_vers else "none"
    if glibc_vers and (int(glibc_vers[-1][0]), int(glibc_vers[-1][1])) > (2, 38):
        print(f"ERROR: GLIBC floor exceeded: {max_glibc} > GLIBC_2.38", file=sys.stderr)
        return 1
    print(f"[verify_alsa_bridge] SONAME=libasound.so.2, max GLIBC={max_glibc} <= GLIBC_2.38 PASS")

    print("[verify_alsa_bridge] ALL CHECKS PASSED!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
