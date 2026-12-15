#!/usr/bin/env python3
"""
tools/lint_repo.py — Mechanical Engineering & Open-Source Hygiene Linter for PLyx.

Enforces 12 mechanical invariants offline (zero ADB, zero .git required):
  1.  no_unknown_sources_guidance
  2.  no_legacy_ids_or_foreign_markers
  3.  no_personal_paths_or_device_ids
  4.  no_git_hard_dependency
  5.  manifest_gradle_buildscript_sync
  6.  icon_artwork_and_res_sync
  7.  adb_safety_guards
  8.  markdown_links_and_paths_valid
  9.  script_syntax_and_py_compile
  10. build_apk_gates_wired
  11. run_plyx_preset_invariants
  12. no_tracked_build_or_json_artifacts

Usage:
  python3 tools/lint_repo.py [--root <repo_root>] [--json]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import py_compile
import re
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path
from typing import Callable

SKIP_DIRS = {
    ".git",
    ".gradle",
    ".cxx",
    "__pycache__",
    "build",
    "third_party",
    "local_notes",
    "backups",
}

BINARY_EXTS = {
    ".png",
    ".jpg",
    ".jpeg",
    ".webp",
    ".gif",
    ".ico",
    ".bmp",
    ".ttf",
    ".otf",
    ".woff",
    ".woff2",
    ".so",
    ".apk",
    ".aab",
    ".dex",
    ".jar",
    ".zip",
    ".gz",
    ".tar",
    ".xz",
    ".zst",
    ".o",
    ".a",
    ".pyc",
    ".pyo",
    ".idsig",
    ".vpk",
    ".bin",
    ".rgba",
    ".pdf",
    ".jks",
    ".keystore",
    ".p12",
}

PNG_SIG = b"\x89PNG\r\n\x1a\n"

# Build pattern literals safely so this linter does not self-match or leak secrets
UNKNOWN_SOURCES_ZH = "\u672a\u77e5" + "\u6765\u6e90"
UNKNOWN_SOURCES_EN = "Unknown " + "Sources"

# SHA-256 digests of forbidden legacy/foreign identifiers (no plaintext markers in source)
LEGACY_FOREIGN_TOKEN_SHA256 = {
    "31b9eb04f681657a4f80d51b4c6372213a8c6296a2809c743e1c1d827ae8c3f2",
    "77af7572d305e84718a8bab55d2852caf55aec3a71d6e05b98cb8b9cb94930b8",
    "a1ff8792291977453d308d74101cf20519c093d1d15e93317369ca9c06d0f717",
    "f2793a0eb72216cf1d13cd79dc2d9f222736100410166643ba607aa2ae734e6a",
    "137484db8dfed416674be5ea7f5ad216460b93249191e090ae7de8e1e90b2f1b",
    "6e8e14613b8e003e4c3e88b0d59c48a6ba59f5e7aaacf3b9eeddf4f38399ad61",
    "bfed1896738ac85e62f02ee29f4e734eab5664ee4c08c70d839b037156890019",
}

# Lowercase SHA-256 of community-inspiration name allowed only in root README acknowledgements
NON_README_FOREIGN_SHA256 = {
    "16206620cc41fb37c5e8a7280b0762c056342f9fcb3a73d403f2d2b0079d003d",
}

# SHA-256 digest of personal development device serial (never stored in plaintext)
FORBIDDEN_DEVICE_SERIAL_SHA256 = {
    "300b964fce2e5b1d33bab607bf2548afc6edf381ab795d652f3a1a50f1e9c479",
}

TOKEN_IDENT_RE = re.compile(r"[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)*")
SERIAL_CANDIDATE_RE = re.compile(r"\b[A-Z0-9]{12,24}\b")


def iter_tracked_files(root: Path) -> list[Path]:
    """Walk first-party tracked files, skipping gitignored/generated directories."""
    out: list[Path] = []
    for dp, dn, fn in os.walk(root):
        dp_path = Path(dp)
        rel_dp = dp_path.relative_to(root).as_posix()
        kept_dirs: list[str] = []
        for d in sorted(dn):
            if d in SKIP_DIRS:
                continue
            if d in {".cxx", ".gradle"}:
                continue
            if rel_dp == "android" and d == "build":
                continue
            if rel_dp == "android/app" and d == "build":
                continue
            kept_dirs.append(d)
        dn[:] = kept_dirs
        for f in sorted(fn):
            if f in {".DS_Store", ".env.local", "local.properties"}:
                continue
            if f.endswith((".pyc", ".pyo", ".local.ini")):
                continue
            out.append(dp_path / f)
    return out


def is_text_candidate(p: Path) -> bool:
    """Detect text files across all extensions (including .patch, .yml, .gradle, extensionless scripts)."""
    if p.suffix.lower() in BINARY_EXTS:
        return False
    try:
        with p.open("rb") as fh:
            sample = fh.read(8192)
    except OSError:
        return False
    return b"\x00" not in sample


def rel_posix(root: Path, p: Path) -> str:
    return p.relative_to(root).as_posix()


def read_text_safe(p: Path) -> str:
    try:
        return p.read_text(encoding="utf-8", errors="ignore")
    except OSError:
        return ""


# ---------------------------------------------------------------------------
# Rule 1: no_unknown_sources_guidance
# ---------------------------------------------------------------------------
def check_no_unknown_sources_guidance(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    pat = re.compile(
        re.escape(UNKNOWN_SOURCES_ZH) + "|" + re.escape(UNKNOWN_SOURCES_EN),
        re.IGNORECASE,
    )
    exempt = {"tools/lint_repo.py", "tools/test_lint_repo.py"}
    for p in files:
        rel = rel_posix(root, p)
        if rel in exempt or not is_text_candidate(p):
            continue
        txt = read_text_safe(p)
        for lineno, line in enumerate(txt.splitlines(), 1):
            m = pat.search(line)
            if m:
                errs.append(f"{rel}:{lineno}: forbidden guidance token {m.group(0)!r}")
    return errs


# ---------------------------------------------------------------------------
# Rule 2: no_legacy_ids_or_foreign_markers
# ---------------------------------------------------------------------------
def check_no_legacy_ids_or_foreign_markers(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    exempt = {
        "tools/lint_repo.py",
        "tools/test_lint_repo.py",
        "tools/qa/elf_audit.py",
        "android/verify_apk_provenance.py",
    }
    for p in files:
        rel = rel_posix(root, p)
        if rel in exempt or not is_text_candidate(p):
            continue
        txt = read_text_safe(p)
        for lineno, line in enumerate(txt.splitlines(), 1):
            matched = False
            for m in TOKEN_IDENT_RE.finditer(line):
                tok = m.group(0)
                candidates = [tok]
                if "." in tok:
                    candidates.extend(tok.split("."))
                for cand in candidates:
                    if hashlib.sha256(cand.encode("utf-8")).hexdigest() in LEGACY_FOREIGN_TOKEN_SHA256:
                        errs.append(f"{rel}:{lineno}: legacy/foreign marker {cand!r}")
                        matched = True
                        break
                    if (
                        rel not in {"README.md", "README-CN.md"}
                        and hashlib.sha256(cand.lower().encode("utf-8")).hexdigest() in NON_README_FOREIGN_SHA256
                    ):
                        errs.append(f"{rel}:{lineno}: foreign project marker {cand!r} outside root README")
                        matched = True
                        break
                if matched:
                    break
    return errs


# ---------------------------------------------------------------------------
# Rule 3: no_personal_paths_or_device_ids
# ---------------------------------------------------------------------------
def check_no_personal_paths_or_device_ids(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    pat = re.compile(
        r"/Users/[A-Za-z0-9_.-]+|"
        r"/home/[A-Za-z0-9_.-]+|"
        r"C:\\Users\\[A-Za-z0-9_.-]+|"
        r"\b192\.168\.\d{1,3}\.\d{1,3}\b"
    )
    exempt = {"tools/lint_repo.py", "tools/test_lint_repo.py"}
    for p in files:
        rel = rel_posix(root, p)
        if rel in exempt or not is_text_candidate(p):
            continue
        txt = read_text_safe(p)
        for lineno, line in enumerate(txt.splitlines(), 1):
            m = pat.search(line)
            if m:
                errs.append(f"{rel}:{lineno}: personal path or LAN IP {m.group(0)!r}")
                continue
            for sm in SERIAL_CANDIDATE_RE.finditer(line):
                tok = sm.group(0)
                if hashlib.sha256(tok.encode("utf-8")).hexdigest() in FORBIDDEN_DEVICE_SERIAL_SHA256:
                    errs.append(f"{rel}:{lineno}: personal device serial detected (sha256 matched)")
                    break
    return errs


# ---------------------------------------------------------------------------
# Rule 4: no_git_hard_dependency
# ---------------------------------------------------------------------------
def check_no_git_hard_dependency(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    exempt = {"tools/lint_repo.py", "tools/test_lint_repo.py"}
    git_cmd_re = re.compile(r"\bgit\b(?:\s+-C\s+\S+)?\s+(rev-parse|describe|status|diff)\b")
    for p in files:
        rel = rel_posix(root, p)
        if rel in exempt or p.suffix not in {".sh", ".py"}:
            continue
        lines = read_text_safe(p).splitlines()
        for idx, line in enumerate(lines):
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue
            m = git_cmd_re.search(stripped)
            if not m:
                continue
            # Allow guarded upstream third_party git invocations (e.g. GBE_ROOT / XRIZER_DIR)
            is_third_party_c = bool(
                re.search(r"git\s+-C\s+[\"']?\$\{?(?:GBE_ROOT|XRIZER_DIR|MESA_DIR)\}?", stripped)
            )
            ctx_window = "\n".join(lines[max(0, idx - 3) : idx + 1])
            has_git_dir_guard = bool(re.search(r"\[\s*-d\s+[^\]]*\.git", ctx_window))
            if is_third_party_c and has_git_dir_guard:
                continue
            errs.append(f"{rel}:{idx + 1}: unguarded git dependency: {stripped}")
    return errs


# ---------------------------------------------------------------------------
# Rule 5: manifest_gradle_buildscript_sync
# ---------------------------------------------------------------------------
def check_manifest_gradle_buildscript_sync(root: Path, _files: list[Path]) -> list[str]:
    errs: list[str] = []
    version_p = root / "VERSION"
    manifest_p = root / "android/app/src/main/AndroidManifest.xml"
    gradle_p = root / "android/app/build.gradle.kts"
    strings_p = root / "android/app/src/main/res/values/strings.xml"
    build_sh_p = root / "android/build_apk.sh"

    for p in (version_p, manifest_p, gradle_p, strings_p, build_sh_p):
        if not p.is_file():
            errs.append(f"missing required file: {rel_posix(root, p)}")
    if errs:
        return errs

    ver_map: dict[str, str] = {}
    for line in read_text_safe(version_p).splitlines():
        s = line.strip()
        if not s or s.startswith("#") or "=" not in s:
            continue
        k, v = s.split("=", 1)
        ver_map[k.strip()] = v.strip().strip('"').strip("'")
    v_vn = ver_map.get("VERSION_NAME")
    v_vc = ver_map.get("VERSION_CODE")
    if not v_vn or not v_vc:
        return [f"VERSION must define VERSION_NAME and VERSION_CODE (got {ver_map})"]

    a_attr = "{http://schemas.android.com/apk/res/android}"

    try:
        m_root = ET.parse(manifest_p).getroot()
    except ET.ParseError as exc:
        return [f"AndroidManifest.xml XML parse error: {exc}"]

    m_pkg = m_root.attrib.get("package")
    m_vc = m_root.attrib.get(f"{a_attr}versionCode")
    m_vn = m_root.attrib.get(f"{a_attr}versionName")
    uses_sdk = m_root.find("uses-sdk")
    m_tsdk = uses_sdk.attrib.get(f"{a_attr}targetSdkVersion") if uses_sdk is not None else None

    if m_pkg != "org.plyx.runtime":
        errs.append(f"AndroidManifest.xml package={m_pkg!r}, expected 'org.plyx.runtime'")
    if m_vc != v_vc:
        errs.append(f"versionCode mismatch: AndroidManifest.xml={m_vc} vs VERSION={v_vc}")
    if m_vn != v_vn:
        errs.append(f"versionName mismatch: AndroidManifest.xml={m_vn!r} vs VERSION={v_vn!r}")

    app_el = m_root.find("application")
    if app_el is None:
        errs.append("AndroidManifest.xml missing <application>")
    else:
        if app_el.attrib.get(f"{a_attr}debuggable") == "true":
            errs.append("AndroidManifest.xml must not hardcode android:debuggable='true' (use build_apk.sh --release/--debug)")
        meta_map = {
            md.attrib.get(f"{a_attr}name"): (
                md.attrib.get(f"{a_attr}value") or md.attrib.get(f"{a_attr}resource")
            )
            for md in app_el.findall("meta-data")
        }
        if meta_map.get("pvr.app.type") != "vr":
            errs.append(f"AndroidManifest.xml pvr.app.type={meta_map.get('pvr.app.type')!r}, expected 'vr'")
        if not meta_map.get("icon.3d.list"):
            errs.append("AndroidManifest.xml missing <meta-data android:name='icon.3d.list'>")
        if not meta_map.get("icon.sdf.list"):
            errs.append("AndroidManifest.xml missing <meta-data android:name='icon.sdf.list'>")

        found_launcher = False
        for act in app_el.findall("activity"):
            if act.attrib.get(f"{a_attr}name") == "org.plyx.runtime.PicoHostActivity":
                for iflt in act.findall("intent-filter"):
                    acts = {a.attrib.get(f"{a_attr}name") for a in iflt.findall("action")}
                    cats = {c.attrib.get(f"{a_attr}name") for c in iflt.findall("category")}
                    if "android.intent.action.MAIN" in acts and "android.intent.category.LAUNCHER" in cats:
                        found_launcher = True
        if not found_launcher:
            errs.append("AndroidManifest.xml missing org.plyx.runtime.PicoHostActivity MAIN/LAUNCHER intent-filter")

    try:
        s_root = ET.parse(strings_p).getroot()
    except ET.ParseError as exc:
        return [f"strings.xml XML parse error: {exc}"]
    app_name = None
    for s_el in s_root.findall("string"):
        if s_el.attrib.get("name") == "app_name":
            app_name = s_el.text
    if app_name != "PLyx":
        errs.append(f"strings.xml app_name={app_name!r}, expected 'PLyx'")

    g_txt = read_text_safe(gradle_p)
    g_ns = re.search(r'namespace\s*=\s*"([^"]+)"', g_txt)
    g_appid = re.search(r'applicationId\s*=\s*"([^"]+)"', g_txt)
    g_tsdk = re.search(r"\btargetSdk\s*=\s*(\d+)", g_txt)
    g_vc = re.search(r"\bversionCode\s*=\s*(\d+)", g_txt)
    g_vn = re.search(r'\bversionName\s*=\s*"([^"]+)"', g_txt)

    if not g_ns or g_ns.group(1) != "org.plyx.runtime":
        errs.append("build.gradle.kts namespace != 'org.plyx.runtime'")
    if not g_appid or g_appid.group(1) != "org.plyx.runtime":
        errs.append("build.gradle.kts applicationId != 'org.plyx.runtime'")
    if not g_tsdk or g_tsdk.group(1) != m_tsdk:
        errs.append(f"targetSdk mismatch: build.gradle.kts={g_tsdk.group(1) if g_tsdk else None} vs AndroidManifest.xml={m_tsdk}")
    if not g_vc or g_vc.group(1) != v_vc:
        errs.append(f"versionCode mismatch: build.gradle.kts={g_vc.group(1) if g_vc else None} vs VERSION={v_vc}")
    if not g_vn or g_vn.group(1) != v_vn:
        errs.append(f"versionName mismatch: build.gradle.kts={g_vn.group(1) if g_vn else None} vs VERSION={v_vn}")

    b_txt = read_text_safe(build_sh_p)
    b_tsdk = re.search(r"--target-sdk-version\s+(\d+)", b_txt)
    b_sources_ver = bool(re.search(r'(?:\.|source)\s+"\$REPO_ROOT/VERSION"', b_txt))
    b_passes_vc = bool(re.search(r'--version-code\s+"\$VER_CODE"', b_txt))
    b_passes_vn = bool(re.search(r'--version-name\s+"\$VER_NAME"', b_txt))
    b_label = re.search(r'--label\s+"([^"]+)"', b_txt)

    if not b_tsdk or b_tsdk.group(1) != m_tsdk:
        errs.append(f"targetSdk mismatch: android/build_apk.sh={b_tsdk.group(1) if b_tsdk else None} vs AndroidManifest.xml={m_tsdk}")
    if not b_sources_ver:
        errs.append("android/build_apk.sh must source $REPO_ROOT/VERSION directly")
    if not b_passes_vc or not b_passes_vn:
        errs.append("android/build_apk.sh must pass --version-code \"$VER_CODE\" and --version-name \"$VER_NAME\" to aapt2")
    if not b_label or b_label.group(1) != app_name:
        errs.append(f"label mismatch: android/build_apk.sh={b_label.group(1) if b_label else None} vs strings.xml={app_name!r}")

    return errs


# ---------------------------------------------------------------------------
# Rule 6: icon_artwork_and_res_sync
# ---------------------------------------------------------------------------
def _decode_png_info(path: Path) -> tuple[int, int, int, int, bytes]:
    """Validate PNG signature, chunk CRCs, zlib IDAT stream, and return (w, h, bit_depth, color_type, raw_scanlines)."""
    data = path.read_bytes()
    if len(data) < 33 or data[:8] != PNG_SIG:
        raise ValueError("invalid PNG signature")
    pos = 8
    width = height = bit_depth = color_type = 0
    idat_chunks: list[bytes] = []
    saw_ihdr = False
    saw_iend = False
    while pos + 12 <= len(data):
        length = struct.unpack(">I", data[pos : pos + 4])[0]
        ctype = data[pos + 4 : pos + 8]
        cdata = data[pos + 8 : pos + 8 + length]
        crc_got = struct.unpack(">I", data[pos + 8 + length : pos + 12 + length])[0]
        crc_exp = zlib.crc32(ctype + cdata) & 0xFFFFFFFF
        if crc_got != crc_exp:
            raise ValueError(f"CRC mismatch in chunk {ctype!r}")
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", cdata)
            if comp != 0 or filt != 0 or interlace != 0:
                raise ValueError(f"unsupported PNG header flags: comp={comp} filt={filt} interlace={interlace}")
            saw_ihdr = True
        elif ctype == b"IDAT":
            idat_chunks.append(cdata)
        elif ctype == b"IEND":
            saw_iend = True
            break
        pos += 12 + length
    if not saw_ihdr or not saw_iend or not idat_chunks:
        raise ValueError("missing IHDR, IDAT, or IEND")
    raw = zlib.decompress(b"".join(idat_chunks))
    return width, height, bit_depth, color_type, raw


def _unfilter_rgba_alphas(w: int, h: int, raw: bytes, bpp: int) -> tuple[int, int]:
    """Reconstruct PNG scanlines and return (min_alpha, max_alpha) for RGBA (color_type=6, bpp=4)."""
    stride = w * bpp
    expected = (stride + 1) * h
    if len(raw) != expected:
        raise ValueError(f"unexpected decompressed size {len(raw)} != {expected}")
    prev = bytearray(stride)
    min_a = 255
    max_a = 0
    off = 0
    for _ in range(h):
        ftype = raw[off]
        off += 1
        cur = bytearray(raw[off : off + stride])
        off += stride
        if ftype == 0:
            pass
        elif ftype == 1:
            for i in range(bpp, stride):
                cur[i] = (cur[i] + cur[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                cur[i] = (cur[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                cur[i] = (cur[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                cur[i] = (cur[i] + pr) & 0xFF
        else:
            raise ValueError(f"unknown PNG filter type {ftype}")
        # Alpha channel is byte 3 of each 4-byte pixel
        alphas = cur[3::4]
        lo = min(alphas)
        hi = max(alphas)
        if lo < min_a:
            min_a = lo
        if hi > max_a:
            max_a = hi
        prev = cur
    return min_a, max_a


def check_icon_artwork_and_res_sync(root: Path, _files: list[Path]) -> list[str]:
    errs: list[str] = []
    art_0 = root / "android/icon_artwork/layer_0_background.png"
    art_1 = root / "android/icon_artwork/layer_1_foreground.png"
    res_0 = root / "android/app/src/main/res/drawable/icon_3d_layer_0.png"
    res_1 = root / "android/app/src/main/res/drawable/icon_3d_layer_1.png"

    for p in (art_0, art_1, res_0, res_1):
        if not p.is_file():
            errs.append(f"missing icon PNG: {rel_posix(root, p)}")
    if errs:
        return errs

    if art_0.read_bytes() != res_0.read_bytes():
        errs.append("icon_artwork/layer_0_background.png differs from res/drawable/icon_3d_layer_0.png")
    if art_1.read_bytes() != res_1.read_bytes():
        errs.append("icon_artwork/layer_1_foreground.png differs from res/drawable/icon_3d_layer_1.png")

    for label, p, expect_opaque in (("layer_0", res_0, True), ("layer_1", res_1, False)):
        try:
            w, h, depth, ctype, raw = _decode_png_info(p)
        except Exception as exc:
            errs.append(f"{rel_posix(root, p)}: PNG decode failed ({exc})")
            continue
        if (w, h) != (1024, 1024):
            errs.append(f"{rel_posix(root, p)}: expected 1024x1024, got {w}x{h}")
            continue
        if depth != 8:
            errs.append(f"{rel_posix(root, p)}: expected 8-bit PNG, got {depth}-bit")
            continue
        if expect_opaque:
            if ctype == 6:
                min_a, _ = _unfilter_rgba_alphas(w, h, raw, 4)
                if min_a != 255:
                    errs.append(f"{rel_posix(root, p)}: {label} must be fully opaque (min_alpha={min_a})")
            elif ctype != 2:
                errs.append(f"{rel_posix(root, p)}: unexpected color_type={ctype} for opaque {label}")
        else:
            if ctype != 6:
                errs.append(f"{rel_posix(root, p)}: {label} must be RGBA (color_type=6), got {ctype}")
            else:
                min_a, max_a = _unfilter_rgba_alphas(w, h, raw, 4)
                if min_a != 0 or max_a < 200:
                    errs.append(
                        f"{rel_posix(root, p)}: {label} must have real transparency (min_alpha={min_a}, max_alpha={max_a})"
                    )
    return errs


# ---------------------------------------------------------------------------
# Rule 7: adb_safety_guards
# ---------------------------------------------------------------------------
def check_adb_safety_guards(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    exempt = {"tools/lint_repo.py", "tools/test_lint_repo.py"}
    adb_install_re = re.compile(r"\badb\b[^\n]*\binstall\b([^\n]*)")
    rm_live_re = re.compile(r"\brm\s+-[^\n]*r[^\n]*(/sdcard/PLyx/game|\$EXT_SAVE_DIR|\$\{EXT_SAVE_DIR\})")

    for p in files:
        rel = rel_posix(root, p)
        if rel in exempt or p.suffix not in {".sh", ".py", ".md"}:
            continue
        txt = read_text_safe(p)
        for lineno, line in enumerate(txt.splitlines(), 1):
            stripped = line.strip()
            if p.suffix in {".sh", ".py"} and stripped.startswith("#"):
                continue
            m = adb_install_re.search(line)
            if m and "--no-incremental" not in line:
                # Ignore prose phrases like "any `adb install` / `am force-stop`" where no args follow install
                rest = m.group(1).strip()
                if rest and not rest.startswith(("`", "'", '"', ")", "/", "或", "前", ",")):
                    errs.append(f"{rel}:{lineno}: adb install missing --no-incremental")
            if rm_live_re.search(line):
                # Ignore documentation warning text explicitly saying NEVER / zero rm -rf
                if not re.search(r"\b(NEVER|zero|绝不|严禁)\b", line, re.IGNORECASE):
                    errs.append(f"{rel}:{lineno}: forbidden rm -rf on live save path")

    for req_script in (
        "tools/qa/run_alyx_full_suite.sh",
        "tools/verify_device_launchpad.sh",
        "tools/install_apk_safe.sh",
    ):
        sp = root / req_script
        if not sp.is_file():
            errs.append(f"missing {req_script}")
            continue
        stxt = read_text_safe(sp)
        if "pidof" not in stxt:
            errs.append(f"{req_script}: missing live-gameplay pidof guard")

    inst_p = root / "tools/install_apk_safe.sh"
    if inst_p.is_file():
        itxt = read_text_safe(inst_p)
        if "--no-incremental" not in itxt:
            errs.append("tools/install_apk_safe.sh: missing --no-incremental install flag")
        if "SHA_DIFF_EXIT" not in itxt or "sha256" not in itxt:
            errs.append("tools/install_apk_safe.sh: missing save SHA-256 diff verification")
        if "verify_device_launchpad.sh" not in itxt:
            errs.append("tools/install_apk_safe.sh: missing post-install verify_device_launchpad.sh check")

    suite_p = root / "tools/qa/run_alyx_full_suite.sh"
    if suite_p.is_file():
        stxt = read_text_safe(suite_p)
        if not re.search(r"trap\s+[^\n]*\bEXIT\b", stxt):
            errs.append("tools/qa/run_alyx_full_suite.sh: missing EXIT trap")
        if "stay_on_while_plugged_in" not in stxt or "screen_off_timeout" not in stxt:
            errs.append("tools/qa/run_alyx_full_suite.sh: missing sleep-setting restoration in cleanup")
        if not re.search(r"(sha256|shasum|SAVE_INTEGRITY)", stxt):
            errs.append("tools/qa/run_alyx_full_suite.sh: missing save SHA-256 verification")

    return errs


# ---------------------------------------------------------------------------
# Rule 8: markdown_links_and_paths_valid
# ---------------------------------------------------------------------------
def check_markdown_links_and_paths_valid(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    link_re = re.compile(r"!?\[[^\]]*\]\(([^)]+)\)")
    html_img_re = re.compile(r'<img\b[^>]*\bsrc=["\']([^"\']+)["\']', re.IGNORECASE)
    dead_ref_re = re.compile(r"\b(reviews|baselines)/")
    dead_ref_exempt = {"tools/lint_repo.py", "tools/test_lint_repo.py"}

    readme_en = root / "README.md"
    readme_cn = root / "README-CN.md"
    if not readme_en.is_file():
        errs.append("missing root README.md")
    if not readme_cn.is_file():
        errs.append("missing root README-CN.md")
    if readme_en.is_file() and "(README-CN.md)" not in read_text_safe(readme_en):
        errs.append("README.md: missing cross-link to (README-CN.md)")
    if readme_cn.is_file() and "(README.md)" not in read_text_safe(readme_cn):
        errs.append("README-CN.md: missing cross-link to (README.md)")

    for svg_rel in ("docs/assets/plyx-banner.svg", "docs/assets/plyx-lockup.svg"):
        svg_p = root / svg_rel
        if not svg_p.is_file():
            errs.append(f"missing brand SVG asset: {svg_rel}")
            continue
        try:
            s_root = ET.parse(svg_p).getroot()
        except ET.ParseError as exc:
            errs.append(f"{svg_rel}: invalid SVG XML ({exc})")
            continue
        has_path = any(el.tag.endswith("path") for el in s_root.iter())
        has_text = any(el.tag.endswith("text") for el in s_root.iter())
        if not has_path:
            errs.append(f"{svg_rel}: missing vector <path> outlines")
        if has_text:
            errs.append(f"{svg_rel}: forbidden <text> element (must use pure <path> outlines)")

    for p in files:
        rel = rel_posix(root, p)
        if p.name == ".gitignore":
            txt = read_text_safe(p)
            for lineno, line in enumerate(txt.splitlines(), 1):
                if dead_ref_re.search(line):
                    errs.append(f"{rel}:{lineno}: dead directory reference in .gitignore: {line.strip()}")
            continue
        if p.suffix.lower() in {".patch", ".sh", ".py"} and rel not in dead_ref_exempt:
            for lineno, line in enumerate(read_text_safe(p).splitlines(), 1):
                if dead_ref_re.search(line):
                    errs.append(f"{rel}:{lineno}: dead reviews/ or baselines/ reference")
            continue
        if p.suffix.lower() != ".md":
            continue
        in_fence = False
        for lineno, line in enumerate(read_text_safe(p).splitlines(), 1):
            if line.strip().startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            if dead_ref_re.search(line):
                errs.append(f"{rel}:{lineno}: dead reviews/ or baselines/ reference")
            for m in link_re.finditer(line):
                raw_target = m.group(1).strip().split()[0]
                if raw_target.startswith(("http://", "https://", "mailto:", "#", "file://")):
                    continue
                target_path = raw_target.split("#", 1)[0]
                if not target_path:
                    continue
                resolved = (p.parent / target_path).resolve()
                if not resolved.exists():
                    errs.append(f"{rel}:{lineno}: broken relative link -> {raw_target}")
            for im in html_img_re.finditer(line):
                raw_src = im.group(1).strip()
                if raw_src.startswith(("http://", "https://", "data:", "file://")):
                    continue
                src_path = raw_src.split("#", 1)[0].split("?", 1)[0]
                if not src_path:
                    continue
                resolved = (p.parent / src_path).resolve()
                if not resolved.exists():
                    errs.append(f"{rel}:{lineno}: broken HTML img src -> {raw_src}")
    return errs


# ---------------------------------------------------------------------------
# Rule 9: script_syntax_and_py_compile
# ---------------------------------------------------------------------------
def check_script_syntax_and_py_compile(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    with tempfile.TemporaryDirectory() as td:
        tmp_cfile = os.path.join(td, "check.pyc")
        for p in files:
            rel = rel_posix(root, p)
            if p.suffix == ".sh":
                first_line = read_text_safe(p).splitlines()[0] if p.stat().st_size > 0 else ""
                shell = "bash" if "bash" in first_line else "sh"
                proc = subprocess.run([shell, "-n", str(p)], capture_output=True, text=True, timeout=30)
                if proc.returncode != 0:
                    errs.append(f"{rel}: {shell} -n failed: {proc.stderr.strip()}")
            elif p.suffix == ".py":
                try:
                    py_compile.compile(str(p), cfile=tmp_cfile, doraise=True)
                except py_compile.PyCompileError as exc:
                    errs.append(f"{rel}: py_compile failed: {exc.msg}")
    return errs


# ---------------------------------------------------------------------------
# Rule 10: build_apk_gates_wired
# ---------------------------------------------------------------------------
def check_build_apk_gates_wired(root: Path, _files: list[Path]) -> list[str]:
    errs: list[str] = []
    build_sh = root / "android/build_apk.sh"
    if not build_sh.is_file():
        return ["missing android/build_apk.sh"]
    txt = read_text_safe(build_sh)
    active_lines = [l for l in txt.splitlines() if l.strip() and not l.strip().startswith("#")]
    active = "\n".join(active_lines)
    required = [
        ("tools/lint_repo.py", r"lint_repo\.py"),
        ("test_ipc_host_sim", r"test_ipc_host_sim"),
        ("test_pose_math", r"test_pose_math"),
        ("test_save_migration.sh", r"test_save_migration\.sh"),
        ("test_valve_bin_sync.sh", r"test_valve_bin_sync\.sh"),
        ("verify_launchpad_contract.py", r"verify_launchpad_contract\.py"),
        ("verify_apk_provenance.py", r"verify_apk_provenance\.py"),
        ("elf_audit.py apkscan", r"elf_audit\.py[\"']?\s+apkscan"),
    ]
    for label, rx in required:
        if not re.search(rx, active):
            errs.append(f"android/build_apk.sh: missing mandatory gate '{label}'")
    return errs


# ---------------------------------------------------------------------------
# Rule 11: run_plyx_preset_invariants
# ---------------------------------------------------------------------------
def _probe_run_plyx_env(run_sh: Path, s5_fdm_val: str | None) -> dict[str, str]:
    with tempfile.TemporaryDirectory() as td:
        base = Path(td)
        files_dir = base / "files"
        native_dir = base / "native"
        ext_game = base / "ext_game"
        rt_dir = files_dir / "guest_runtime"
        (rt_dir / "xrizer/bin/linuxarm64").mkdir(parents=True)
        (rt_dir / "xrizer/bin/linuxarm64/vrclient.so").write_bytes(b"stub")
        (ext_game / "core").mkdir(parents=True)
        (ext_game / "hlvr/save").mkdir(parents=True)
        (ext_game / "core/gameinfo.gi").write_bytes(b"stub_core_gi")
        (ext_game / "hlvr/gameinfo.gi").write_bytes(b"stub_hlvr_gi")
        (ext_game / "hlvr/pak01_dir.vpk").write_bytes(b"stub_vpk_dir")
        (ext_game / "bin/linuxsteamrtarm64").mkdir(parents=True)
        (ext_game / "hlvr/bin/linuxsteamrtarm64").mkdir(parents=True)
        (ext_game / "bin/linuxsteamrtarm64/hlvr").write_text("#!/bin/sh\nexit 0\n")
        (ext_game / "bin/linuxsteamrtarm64/libengine2.so").write_bytes(b"stub_engine2")
        (ext_game / "hlvr/bin/linuxsteamrtarm64/libclient.so").write_bytes(b"stub_client")
        native_dir.mkdir(parents=True)
        ld_f = native_dir / "libld_linux.so"
        ld_f.write_text("#!/bin/sh\nexit 0\n")
        ld_f.chmod(0o755)
        mock_exec = native_dir / "libpico_exec.so"
        mock_exec.write_text(
            "#!/bin/sh\n"
            "for k in TU_A8XX_FDM_OFFSET_EN TU_FDM_MAX_TILE_DIM TU_FDM_MAX_FRAG_AREA TU_FDM_IGNORE_ZERO_OFFSETS; do\n"
            "  eval \"v=\\${$k-<UNSET>}\"\n"
            "  printf '%s=%s\\n' \"$k\" \"$v\"\n"
            "done\n"
            "exit 0\n"
        )
        mock_exec.chmod(0o755)
        if s5_fdm_val is not None:
            (files_dir / "s5_fdm").write_text(f"{s5_fdm_val}\n")

        env = {
            "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
            "HOME": str(base),
            "PICO_FILES_DIR": str(files_dir),
            "PICO_NATIVE_LIB_DIR": str(native_dir),
            "PICO_EXT_GAME_DIR": str(ext_game),
        }
        proc = subprocess.run(["sh", str(run_sh)], env=env, cwd=str(base), capture_output=True, text=True, timeout=30)
        if proc.returncode != 0:
            raise RuntimeError(f"run_plyx.sh exited {proc.returncode}: {proc.stderr.strip()}")
        out: dict[str, str] = {}
        for line in proc.stdout.splitlines():
            if "=" in line:
                k, v = line.split("=", 1)
                if k.startswith("TU_"):
                    out[k] = v
        return out


def check_run_plyx_preset_invariants(root: Path, _files: list[Path]) -> list[str]:
    errs: list[str] = []
    run_sh = root / "android/scripts/run_plyx.sh"
    host_main = root / "android/host_xr/host_main.cpp"
    xr_hdr = root / "android/host_xr/xr_session.h"

    for p in (run_sh, host_main, xr_hdr):
        if not p.is_file():
            errs.append(f"missing {rel_posix(root, p)}")
    if errs:
        return errs

    hm_txt = read_text_safe(host_main)
    if not re.search(r'render_percent"\s*,\s*84\s*\)', hm_txt):
        errs.append("android/host_xr/host_main.cpp: default render_percent is not 84")
    xh_txt = read_text_safe(xr_hdr)
    if not re.search(r"render_percent_\s*=\s*84\b", xh_txt):
        errs.append("android/host_xr/xr_session.h: default render_percent_ is not 84")
    if not re.search(r"eye_width_\s*=\s*2176\b", xh_txt) or not re.search(r"eye_height_\s*=\s*2016\b", xh_txt):
        errs.append("android/host_xr/xr_session.h: default eye dimensions are not 2176x2016")
    if not re.search(r'sharpen_mode_\s*=\s*"off"', xh_txt):
        errs.append('android/host_xr/xr_session.h: default sharpen_mode_ is not "off"')
    if not re.search(r"soft_aa_mode_\s*=\s*1\b", xh_txt):
        errs.append("android/host_xr/xr_session.h: default soft_aa_mode_ is not 1")
    if not re.search(r"host_upscale_percent_\s*=\s*0\b", xh_txt):
        errs.append("android/host_xr/xr_session.h: default host_upscale_percent_ is not 0")

    stale_res_re = re.compile(r"1656[x×]1536")
    doc_candidates = [root / "README.md", root / "README-CN.md"] + sorted((root / "docs").glob("*.md"))
    for dp in doc_candidates:
        if not dp.is_file():
            continue
        rel = rel_posix(root, dp)
        for lineno, line in enumerate(read_text_safe(dp).splitlines(), 1):
            if stale_res_re.search(line):
                errs.append(f"{rel}:{lineno}: stale pre-Wave17 1656x1536 preset reference")

    try:
        env_def = _probe_run_plyx_env(run_sh, None)
        expected_def = {
            "TU_A8XX_FDM_OFFSET_EN": "4",
            "TU_FDM_MAX_TILE_DIM": "288",
            "TU_FDM_MAX_FRAG_AREA": "2",
            "TU_FDM_IGNORE_ZERO_OFFSETS": "1",
        }
        for k, exp in expected_def.items():
            if env_def.get(k) != exp:
                errs.append(f"run_plyx.sh default preset: {k}={env_def.get(k)!r}, expected {exp!r}")

        env_off = _probe_run_plyx_env(run_sh, "0")
        for k in expected_def:
            if env_off.get(k) != "<UNSET>":
                errs.append(f"run_plyx.sh with s5_fdm=0: {k}={env_off.get(k)!r}, expected <UNSET>")
    except Exception as exc:
        errs.append(f"run_plyx.sh probe failed: {exc}")

    return errs


# ---------------------------------------------------------------------------
# Rule 12: no_tracked_build_or_json_artifacts
# ---------------------------------------------------------------------------
def check_no_tracked_build_or_json_artifacts(root: Path, files: list[Path]) -> list[str]:
    errs: list[str] = []
    runtime_json_re = re.compile(r"^(?:runtime|s[1235]_[^/]+)/.*verif.*\.json$", re.IGNORECASE)
    runtime_out_re = re.compile(r"^(?:runtime/[^/]+|s[1235]_[^/]+)/out(?:/|$)")
    for p in files:
        rel = rel_posix(root, p)
        if p.suffix.lower() in {".apk", ".aab", ".dex", ".so", ".idsig", ".jks", ".keystore", ".p12", ".pem"}:
            errs.append(f"{rel}: binary/build/signing artifact must not live in source tree")
        if runtime_out_re.match(rel):
            errs.append(f"{rel}: generated module out/ directory must not exist in source tree")
        if runtime_json_re.match(rel):
            errs.append(f"{rel}: generated verification JSON must live under build/runtime/")
    # Also catch empty runtime/*/out or legacy s{1,2,3,5}_*/out directories
    for mod_dir in list((root / "runtime").glob("*")) + list(root.glob("s[1235]_*")):
        out_dir = mod_dir / "out"
        if out_dir.exists():
            errs.append(f"{rel_posix(root, out_dir)}: duplicate module out/ directory exists")
    return errs


RULES: list[tuple[str, Callable[[Path, list[Path]], list[str]]]] = [
    ("no_unknown_sources_guidance", check_no_unknown_sources_guidance),
    ("no_legacy_ids_or_foreign_markers", check_no_legacy_ids_or_foreign_markers),
    ("no_personal_paths_or_device_ids", check_no_personal_paths_or_device_ids),
    ("no_git_hard_dependency", check_no_git_hard_dependency),
    ("manifest_gradle_buildscript_sync", check_manifest_gradle_buildscript_sync),
    ("icon_artwork_and_res_sync", check_icon_artwork_and_res_sync),
    ("adb_safety_guards", check_adb_safety_guards),
    ("markdown_links_and_paths_valid", check_markdown_links_and_paths_valid),
    ("script_syntax_and_py_compile", check_script_syntax_and_py_compile),
    ("build_apk_gates_wired", check_build_apk_gates_wired),
    ("run_plyx_preset_invariants", check_run_plyx_preset_invariants),
    ("no_tracked_build_or_json_artifacts", check_no_tracked_build_or_json_artifacts),
]


def run_lint(root: Path) -> dict:
    files = iter_tracked_files(root)
    results: dict[str, dict] = {}
    failed_rules: list[str] = []
    for rule_id, fn in RULES:
        errs = fn(root, files)
        passed = len(errs) == 0
        results[rule_id] = {"pass": passed, "errors": errs}
        if not passed:
            failed_rules.append(rule_id)
    return {
        "root": str(root),
        "total_rules": len(RULES),
        "passed_rules": len(RULES) - len(failed_rules),
        "failed_rules": failed_rules,
        "pass": len(failed_rules) == 0,
        "results": results,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="PLyx repository mechanical linter (12 rules)")
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    report = run_lint(args.root.resolve())
    if args.json:
        print(json.dumps(report, indent=2, ensure_ascii=False))
    else:
        status = "PASS" if report["pass"] else "FAIL"
        print(f"=== PLyx Repo Lint ({status}: {report['passed_rules']}/{report['total_rules']}) ===")
        for rule_id, info in report["results"].items():
            tag = "PASS" if info["pass"] else "FAIL"
            print(f"  [{tag}] {rule_id}")
            for err in info["errors"][:10]:
                print(f"         - {err}")
            if len(info["errors"]) > 10:
                print(f"         - (+{len(info['errors']) - 10} more)")
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
