#!/usr/bin/env python3
"""
tools/qa/connect_wifi_adb.py — Switch a USB-attached PICO headset to Wireless ADB
(TCP port 5555) and automatically discover/reconnect to it on the local LAN whenever
DHCP changes its IP, persisting last-known serial & Wi-Fi endpoint in gitignored .env.local.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import ipaddress
import os
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

ADB_PORT = 5555


def repo_root() -> Path:
    return Path(__file__).resolve().parents[2]


def env_local_path() -> Path:
    return repo_root() / ".env.local"


def load_env_local(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not path.is_file():
        return out
    for line in path.read_text(encoding="utf-8", errors="ignore").splitlines():
        s = line.strip()
        if not s or s.startswith("#") or "=" not in s:
            continue
        k, v = s.split("=", 1)
        out[k.strip()] = v.strip().strip('"').strip("'")
    return out


def upsert_env_local(path: Path, updates: dict[str, str]) -> None:
    lines: list[str] = []
    if path.is_file():
        lines = path.read_text(encoding="utf-8", errors="ignore").splitlines()
    seen: set[str] = set()
    new_lines: list[str] = []
    for line in lines:
        s = line.strip()
        if s and not s.startswith("#") and "=" in s:
            k = s.split("=", 1)[0].strip()
            if k in updates:
                new_lines.append(f"{k}={updates[k]}")
                seen.add(k)
                continue
        new_lines.append(line)
    for k, v in updates.items():
        if k not in seen:
            new_lines.append(f"{k}={v}")
    path.write_text("\n".join(new_lines) + "\n", encoding="utf-8")


def run_adb(*args: str, timeout: float = 12.0) -> subprocess.CompletedProcess:
    return subprocess.run(["adb", *args], capture_output=True, text=True, timeout=timeout)


def list_adb_devices() -> list[tuple[str, str]]:
    proc = run_adb("devices", "-l")
    out: list[tuple[str, str]] = []
    for line in proc.stdout.splitlines()[1:]:
        parts = line.strip().split()
        if len(parts) >= 2 and parts[1] == "device":
            out.append((parts[0], " ".join(parts[2:])))
    return out


def get_serialno(target: str) -> str:
    try:
        proc = run_adb("-s", target, "shell", "getprop", "ro.serialno", timeout=6.0)
        if proc.returncode == 0:
            return proc.stdout.strip()
    except Exception:
        pass
    return ""


def get_wlan0_ip(target: str) -> str:
    try:
        proc = run_adb("-s", target, "shell", "ip", "-4", "addr", "show", "wlan0", timeout=6.0)
        m = re.search(r"\binet\s+(\d+\.\d+\.\d+\.\d+)/", proc.stdout)
        if m:
            return m.group(1)
    except Exception:
        pass
    return ""


def detect_local_ipv4_prefix() -> str | None:
    """Detect the host's primary LAN /24 prefix without hardcoding any IP address."""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        local_ip = s.getsockname()[0]
        s.close()
        ip_obj = ipaddress.IPv4Address(local_ip)
        if ip_obj.is_private and not ip_obj.is_loopback:
            return ".".join(local_ip.split(".")[:3])
    except Exception:
        pass
    return None


def probe_tcp(ip: str, port: int = ADB_PORT, timeout: float = 0.45) -> str | None:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        if s.connect_ex((ip, port)) == 0:
            return f"{ip}:{port}"
    except Exception:
        pass
    finally:
        s.close()
    return None


def try_connect_and_verify(endpoint: str, expected_serial: str) -> tuple[bool, str]:
    proc = run_adb("connect", endpoint, timeout=8.0)
    if proc.returncode != 0:
        return False, ""
    sn = get_serialno(endpoint)
    if not sn:
        return False, ""
    if expected_serial and sn != expected_serial:
        return False, sn
    return True, sn


def main() -> int:
    ap = argparse.ArgumentParser(description="Enable/discover PICO Wireless ADB on local LAN.")
    ap.add_argument("--serial", default="", help="Expected ro.serialno (defaults to .env.local PLYX_DEVICE_SERIAL)")
    ap.add_argument("--port", type=int, default=ADB_PORT, help="TCP port for adb tcpip (default 5555)")
    args = ap.parse_args()

    env_path = env_local_path()
    env_cfg = load_env_local(env_path)
    want_serial = args.serial or os.environ.get("PLYX_DEVICE_SERIAL", "") or env_cfg.get("PLYX_DEVICE_SERIAL", "")
    cached_wifi = os.environ.get("PLYX_WIFI_ADB", "") or env_cfg.get("PLYX_WIFI_ADB", "")

    devices = list_adb_devices()
    usb_targets = [(t, info) for t, info in devices if ":" not in t]
    wifi_targets = [(t, info) for t, info in devices if ":" in t]

    # 1. If a matching USB headset is connected, activate `adb tcpip <port>` and connect over Wi-Fi
    chosen_usb = ""
    for t, _info in usb_targets:
        sn = get_serialno(t)
        if want_serial:
            if sn == want_serial or t == want_serial:
                chosen_usb = t
                want_serial = sn or t
                break
        elif sn:
            chosen_usb = t
            want_serial = sn
            break

    if chosen_usb:
        wlan_ip = get_wlan0_ip(chosen_usb)
        if not wlan_ip:
            print(f"ERR_NO_WLAN0_IP: USB device {chosen_usb} is not connected to Wi-Fi", file=sys.stderr)
            return 2
        endpoint = f"{wlan_ip}:{args.port}"
        tcp_proc = run_adb("-s", chosen_usb, "tcpip", str(args.port), timeout=10.0)
        if tcp_proc.returncode != 0:
            print(f"ERR_TCPIP_FAILED: {tcp_proc.stdout.strip()} {tcp_proc.stderr.strip()}", file=sys.stderr)
            return 3
        time.sleep(2.0)
        ok, sn = try_connect_and_verify(endpoint, want_serial)
        if not ok:
            time.sleep(1.5)
            ok, sn = try_connect_and_verify(endpoint, want_serial)
        if not ok:
            print(f"ERR_WIFI_CONNECT_FAILED: could not connect to {endpoint}", file=sys.stderr)
            return 4
        upsert_env_local(env_path, {"PLYX_DEVICE_SERIAL": sn, "PLYX_WIFI_ADB": endpoint})
        print(f"WIFI_ADB_READY={endpoint}")
        print(f"DEVICE_SERIAL={sn}")
        print(f"ENV_LOCAL_UPDATED={env_path.name}")
        return 0

    # 2. Already attached over Wi-Fi?
    for t, _info in wifi_targets:
        sn = get_serialno(t)
        if sn and (not want_serial or sn == want_serial):
            upsert_env_local(env_path, {"PLYX_DEVICE_SERIAL": sn, "PLYX_WIFI_ADB": t})
            print(f"WIFI_ADB_READY={t}")
            print(f"DEVICE_SERIAL={sn}")
            return 0

    # 3. Try cached Wi-Fi endpoint from .env.local
    if cached_wifi:
        ok, sn = try_connect_and_verify(cached_wifi, want_serial)
        if ok:
            upsert_env_local(env_path, {"PLYX_DEVICE_SERIAL": sn, "PLYX_WIFI_ADB": cached_wifi})
            print(f"WIFI_ADB_READY={cached_wifi}")
            print(f"DEVICE_SERIAL={sn}")
            return 0

    # 4. Scan active local /24 subnet on TCP port 5555 (handles DHCP IP changes)
    prefix = detect_local_ipv4_prefix()
    if prefix:
        ips = [f"{prefix}.{i}" for i in range(2, 255)]
        with concurrent.futures.ThreadPoolExecutor(max_workers=64) as ex:
            candidates = [r for r in ex.map(lambda ip: probe_tcp(ip, args.port), ips) if r]
        for ep in candidates:
            ok, sn = try_connect_and_verify(ep, want_serial)
            if ok:
                upsert_env_local(env_path, {"PLYX_DEVICE_SERIAL": sn, "PLYX_WIFI_ADB": ep})
                print(f"WIFI_ADB_READY={ep}")
                print(f"DEVICE_SERIAL={sn}")
                return 0

    print("ERR_NEED_USB_3S_AFTER_REBOOT: no headset found on USB or LAN port 5555", file=sys.stderr)
    return 75


if __name__ == "__main__":
    raise SystemExit(main())
