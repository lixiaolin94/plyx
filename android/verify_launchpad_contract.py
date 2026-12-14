#!/usr/bin/env python3
"""
verify_launchpad_contract.py — Hard-gated offline APK Launchpad & PICO OS 6 3D Spatial
Icon contract verifier for PLyx (org.plyx.runtime) APKs.

Checks via aapt2 + zipfile + PNG decode:
  1. launchable-activity is org.plyx.runtime.PicoHostActivity with ACTION_MAIN + CATEGORY_LAUNCHER
     and launcher display label matches expected --label (default "PLyx").
  2. application-icon resolves to ic_spatial_launcher.png, <application> sets both
     android:icon and android:roundIcon, <activity> sets android:icon, and the packaged
     fallback PNG is non-empty and decodable.
  3. <meta-data> icon.3d.list and icon.sdf.list exist in AndroidManifest.xml, resolve
     to non-empty resource arrays, and ALL icon_3d_layer_*.png and icon_3d_sdf_*.png
     entries exist inside the APK and decode cleanly.
  4. <meta-data android:name="pvr.app.type" android:value="vr" /> is present.

Exits 0 on full PASS, 1 immediately on ANY violation.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib
from pathlib import Path

PNG_SIG = b"\x89PNG\r\n\x1a\n"


def find_aapt2() -> str:
    env_aapt2 = os.environ.get("AAPT2")
    if env_aapt2 and Path(env_aapt2).is_file():
        return env_aapt2
    sdk = Path(os.environ.get("ANDROID_HOME", str(Path.home() / "Library/Android/sdk")))
    bt_dir = sdk / "build-tools"
    if bt_dir.is_dir():
        candidates = sorted(bt_dir.glob("*/aapt2"), reverse=True)
        for c in candidates:
            if c.is_file():
                return str(c)
    found = shutil.which("aapt2")
    if found:
        return found
    raise FileNotFoundError("aapt2 not found in $AAPT2, $ANDROID_HOME/build-tools, or PATH")


def run_aapt2(aapt2: str, args: list[str]) -> str:
    proc = subprocess.run([aapt2, *args], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"aapt2 {' '.join(args)} failed (rc={proc.returncode}): {proc.stderr.strip()}")
    return proc.stdout


def verify_png_bytes(data: bytes, label: str) -> dict:
    """Strictly verify PNG signature, chunk CRCs, IHDR geometry, zlib IDAT decode, and IEND."""
    if not data or len(data) < 33:
        raise ValueError(f"{label}: empty or truncated PNG ({len(data)} bytes)")
    if not data.startswith(PNG_SIG):
        raise ValueError(f"{label}: invalid PNG signature")

    pos = 8
    width = height = bit_depth = color_type = None
    idat_chunks: list[bytes] = []
    saw_iend = False

    while pos + 12 <= len(data):
        length, ctype = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        if pos + length + 4 > len(data):
            raise ValueError(f"{label}: truncated chunk {ctype!r}")
        cdata = data[pos : pos + length]
        pos += length
        (stored_crc,) = struct.unpack(">I", data[pos : pos + 4])
        pos += 4
        calc_crc = zlib.crc32(ctype + cdata) & 0xFFFFFFFF
        if calc_crc != stored_crc:
            raise ValueError(f"{label}: CRC mismatch in chunk {ctype!r}")

        if ctype == b"IHDR":
            if length != 13:
                raise ValueError(f"{label}: invalid IHDR length {length}")
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", cdata)
            if width <= 0 or height <= 0:
                raise ValueError(f"{label}: invalid dimensions {width}x{height}")
        elif ctype == b"IDAT":
            idat_chunks.append(cdata)
        elif ctype == b"IEND":
            saw_iend = True
            break

    if width is None or height is None:
        raise ValueError(f"{label}: missing IHDR chunk")
    if not idat_chunks:
        raise ValueError(f"{label}: missing IDAT chunks")
    if not saw_iend:
        raise ValueError(f"{label}: missing IEND chunk")

    raw = zlib.decompress(b"".join(idat_chunks))
    if not raw:
        raise ValueError(f"{label}: decompressed IDAT stream is empty")

    # Optional Pillow full-decode double check when Pillow is installed
    pil_verified = False
    try:
        import io
        from PIL import Image

        with Image.open(io.BytesIO(data)) as im:
            im.load()
            if im.size != (width, height):
                raise ValueError(f"{label}: Pillow size mismatch {im.size} != {(width, height)}")
            pil_verified = True
    except ImportError:
        pass

    return {
        "bytes": len(data),
        "width": width,
        "height": height,
        "bit_depth": bit_depth,
        "color_type": color_type,
        "zlib_decoded_bytes": len(raw),
        "pil_verified": pil_verified,
    }


def parse_manifest_xmltree(xmltree: str, expected_activity: str, expected_pkg: str = "") -> dict:
    """Extract key elements/attributes/meta-data from `aapt2 dump xmltree AndroidManifest.xml`."""
    lines = xmltree.splitlines()
    stack: list[tuple[int, str]] = []
    app_attrs: dict[str, str] = {}
    activity_attrs: dict[str, str] = {}
    in_target_activity = False
    target_activity_indent = -1
    current_activity_attrs: dict[str, str] = {}
    current_activity_actions: list[str] = []
    current_activity_categories: list[str] = []
    target_actions: list[str] = []
    target_categories: list[str] = []

    short_activity = (
        expected_activity[len(expected_pkg):]
        if expected_pkg and expected_activity.startswith(expected_pkg + ".")
        else expected_activity
    )

    meta_entries: list[dict] = []
    cur_meta: dict | None = None
    cur_meta_indent = -1

    def flush_meta() -> None:
        nonlocal cur_meta, cur_meta_indent
        if cur_meta is not None:
            meta_entries.append(cur_meta)
            cur_meta = None
            cur_meta_indent = -1

    def flush_activity() -> None:
        nonlocal in_target_activity, target_activity_indent
        nonlocal current_activity_attrs, current_activity_actions, current_activity_categories
        nonlocal activity_attrs, target_actions, target_categories
        act_name = current_activity_attrs.get("name", "")
        if act_name in (expected_activity, short_activity):
            activity_attrs = dict(current_activity_attrs)
            target_actions = list(current_activity_actions)
            target_categories = list(current_activity_categories)
        in_target_activity = False
        target_activity_indent = -1
        current_activity_attrs = {}
        current_activity_actions = []
        current_activity_categories = []

    for line in lines:
        stripped = line.lstrip(" ")
        indent = len(line) - len(stripped)

        if cur_meta is not None and indent <= cur_meta_indent:
            flush_meta()
        if in_target_activity and indent <= target_activity_indent:
            flush_activity()

        while stack and stack[-1][0] >= indent:
            stack.pop()

        m_elem = re.match(r"^E:\s+([A-Za-z0-9_.:-]+)", stripped)
        if m_elem:
            tag = m_elem.group(1)
            parent = stack[-1][1] if stack else ""
            stack.append((indent, tag))
            if tag == "activity":
                in_target_activity = True
                target_activity_indent = indent
                current_activity_attrs = {}
                current_activity_actions = []
                current_activity_categories = []
            elif tag == "meta-data":
                cur_meta = {"parent": parent, "name": None, "value": None, "resource": None}
                cur_meta_indent = indent
            continue

        m_attr = re.match(r"^A:\s+(?:http://schemas\.android\.com/apk/res/android:)?([A-Za-z0-9_]+)(?:\(0x[0-9a-fA-F]+\))?=(.+)$", stripped)
        if m_attr and stack:
            attr_name = m_attr.group(1)
            attr_raw = m_attr.group(2).strip()
            # Extract quoted string if present
            m_str = re.match(r'^"([^"]*)"', attr_raw)
            val = m_str.group(1) if m_str else attr_raw
            cur_tag = stack[-1][1]

            if cur_tag == "application":
                app_attrs[attr_name] = val
            elif cur_tag == "activity" and in_target_activity:
                current_activity_attrs[attr_name] = val
            elif cur_tag == "action" and in_target_activity and attr_name == "name":
                current_activity_actions.append(val)
            elif cur_tag == "category" and in_target_activity and attr_name == "name":
                current_activity_categories.append(val)
            elif cur_tag == "meta-data" and cur_meta is not None:
                if attr_name == "name":
                    cur_meta["name"] = val
                elif attr_name == "value":
                    cur_meta["value"] = val
                elif attr_name == "resource":
                    cur_meta["resource"] = val

    flush_meta()
    if in_target_activity:
        flush_activity()

    return {
        "application_attrs": app_attrs,
        "activity_attrs": activity_attrs,
        "activity_actions": target_actions,
        "activity_categories": target_categories,
        "meta_data": meta_entries,
    }


def parse_resource_arrays(res_dump: str) -> dict[str, list[str]]:
    """Extract array/<name> resource entries from `aapt2 dump resources`."""
    arrays: dict[str, list[str]] = {}
    cur_array: str | None = None
    for line in res_dump.splitlines():
        m_arr = re.match(r"^\s*resource\s+0x[0-9a-fA-F]+\s+array/([A-Za-z0-9_]+)", line)
        if m_arr:
            cur_array = m_arr.group(1)
            arrays[cur_array] = []
            continue
        if cur_array is not None:
            if re.match(r"^\s*resource\s+0x[0-9a-fA-F]+\s+", line) or re.match(r"^\s*type\s+", line):
                cur_array = None
                continue
            for ref in re.findall(r"@(?:drawable|mipmap)/[A-Za-z0-9_]+", line):
                arrays[cur_array].append(ref)
    return arrays


def verify_apk(
    apk_path: Path,
    expected_pkg: str,
    expected_activity: str,
    expected_label: str = "PLyx",
) -> dict:
    errors: list[str] = []
    if not apk_path.is_file():
        raise FileNotFoundError(f"APK not found: {apk_path}")

    aapt2 = find_aapt2()
    badging = run_aapt2(aapt2, ["dump", "badging", str(apk_path)])
    xmltree = run_aapt2(aapt2, ["dump", "xmltree", str(apk_path), "--file", "AndroidManifest.xml"])
    res_dump = run_aapt2(aapt2, ["dump", "resources", str(apk_path)])

    parsed = parse_manifest_xmltree(xmltree, expected_activity, expected_pkg)
    arrays = parse_resource_arrays(res_dump)

    # 1. Launchable activity + ACTION_MAIN + CATEGORY_LAUNCHER + launcher display label
    m_pkg = re.search(r"package:\s+name='([^']+)'", badging)
    actual_pkg = m_pkg.group(1) if m_pkg else ""
    if actual_pkg != expected_pkg:
        errors.append(f"Package mismatch: expected '{expected_pkg}', got '{actual_pkg}'")

    m_launch = re.search(r"launchable-activity:\s+name='([^']+)'", badging)
    actual_launch = m_launch.group(1) if m_launch else ""
    if actual_launch != expected_activity:
        errors.append(
            f"launchable-activity mismatch: expected '{expected_activity}', got '{actual_launch}'"
        )

    m_app_label = re.search(r"application-label:'([^']*)'", badging)
    if not m_app_label:
        m_app_label = re.search(r"application:.*?\blabel='([^']*)'", badging)
    actual_app_label = m_app_label.group(1) if m_app_label else ""

    m_launch_label = re.search(r"launchable-activity:.*?\blabel='([^']*)'", badging)
    actual_launch_label = m_launch_label.group(1) if m_launch_label else ""

    if expected_label:
        if actual_app_label != expected_label:
            errors.append(
                f"application-label mismatch: expected '{expected_label}', got '{actual_app_label}'"
            )
        if actual_launch_label and actual_launch_label != expected_label:
            errors.append(
                f"launchable-activity label mismatch: expected '{expected_label}', got '{actual_launch_label}'"
            )

    if "android.intent.action.MAIN" not in parsed["activity_actions"]:
        errors.append(f"{expected_activity} missing android.intent.action.MAIN in AndroidManifest.xml")
    if "android.intent.category.LAUNCHER" not in parsed["activity_categories"]:
        errors.append(f"{expected_activity} missing android.intent.category.LAUNCHER in AndroidManifest.xml")

    # 2. Application icon + roundIcon + activity icon -> ic_spatial_launcher.png
    icon_paths = re.findall(r"application-icon(?:-\d+)?:'([^']+)'", badging)
    m_app_icon = re.search(r"application:.*?\bicon='([^']+)'", badging)
    if m_app_icon and m_app_icon.group(1) not in icon_paths:
        icon_paths.append(m_app_icon.group(1))

    spatial_fallback_entries = [p for p in icon_paths if p.endswith("ic_spatial_launcher.png")]
    if not spatial_fallback_entries:
        errors.append(
            f"application-icon does not resolve to ic_spatial_launcher.png (found: {icon_paths})"
        )

    app_attrs = parsed["application_attrs"]
    act_attrs = parsed["activity_attrs"]
    if "label" not in app_attrs:
        errors.append("<application> missing android:label attribute")
    if "icon" not in app_attrs:
        errors.append("<application> missing android:icon attribute")
    if "roundIcon" not in app_attrs:
        errors.append("<application> missing android:roundIcon attribute")
    if "label" not in act_attrs:
        errors.append(f"<activity {expected_activity}> missing android:label attribute")
    if "icon" not in act_attrs:
        errors.append(f"<activity {expected_activity}> missing android:icon attribute")
    elif app_attrs.get("icon") and act_attrs.get("icon") != app_attrs.get("icon"):
        errors.append(
            f"<activity> android:icon ({act_attrs.get('icon')}) != <application> android:icon ({app_attrs.get('icon')})"
        )

    # 3. Meta-data checks: icon.3d.list, icon.sdf.list, pvr.app.type="vr"
    meta_by_name: dict[str, list[dict]] = {}
    for m in parsed["meta_data"]:
        if m["name"]:
            meta_by_name.setdefault(m["name"], []).append(m)

    if "icon.3d.list" not in meta_by_name or not any(m.get("resource") for m in meta_by_name["icon.3d.list"]):
        errors.append("AndroidManifest.xml missing <meta-data android:name='icon.3d.list' android:resource=... />")
    if "icon.sdf.list" not in meta_by_name or not any(m.get("resource") for m in meta_by_name["icon.sdf.list"]):
        errors.append("AndroidManifest.xml missing <meta-data android:name='icon.sdf.list' android:resource=... />")

    pvr_entries = meta_by_name.get("pvr.app.type", [])
    if not any(m.get("value") == "vr" for m in pvr_entries):
        errors.append("AndroidManifest.xml missing <meta-data android:name='pvr.app.type' android:value='vr' />")

    # Check resource arrays icon_3d_list and icon_sdf_list
    icon_3d_refs = arrays.get("icon_3d_list", [])
    icon_sdf_refs = arrays.get("icon_sdf_list", [])
    if len(icon_3d_refs) < 2:
        errors.append(f"array/icon_3d_list must reference >= 2 layers, found: {icon_3d_refs}")
    if len(icon_sdf_refs) < 2:
        errors.append(f"array/icon_sdf_list must reference >= 2 SDFs, found: {icon_sdf_refs}")
    if len(icon_3d_refs) != len(icon_sdf_refs):
        errors.append(
            f"Layer/SDF count mismatch: icon_3d_list={len(icon_3d_refs)} vs icon_sdf_list={len(icon_sdf_refs)}"
        )

    # 4. Inspect APK zip contents and decode fallback + all layer & SDF PNGs
    decoded_pngs: dict[str, dict] = {}
    with zipfile.ZipFile(apk_path, "r") as zf:
        names = set(zf.namelist())
        layer_files = sorted(n for n in names if re.search(r"/icon_3d_layer_\d+\.png$", n))
        sdf_files = sorted(n for n in names if re.search(r"/icon_3d_sdf_\d+\.png$", n))
        fallback_files = sorted(n for n in names if n.endswith("/ic_spatial_launcher.png"))

        if not fallback_files:
            errors.append("APK missing res/*/ic_spatial_launcher.png")
        for ref_path in spatial_fallback_entries:
            if ref_path not in names:
                errors.append(f"Badging fallback icon path missing inside APK zip: {ref_path}")

        if len(layer_files) < 2:
            errors.append(f"APK must package >= 2 icon_3d_layer_*.png files, found: {layer_files}")
        if len(sdf_files) < 2:
            errors.append(f"APK must package >= 2 icon_3d_sdf_*.png files, found: {sdf_files}")
        if len(layer_files) != len(sdf_files):
            errors.append(
                f"Packaged layer/SDF PNG count mismatch: layers={layer_files}, sdfs={sdf_files}"
            )

        # Ensure every resource referenced in icon_3d_list / icon_sdf_list exists in the APK
        packaged_stems = {Path(n).stem for n in (layer_files + sdf_files)}
        for ref in icon_3d_refs + icon_sdf_refs:
            stem = ref.split("/", 1)[-1]
            if stem not in packaged_stems:
                errors.append(f"Resource array entry {ref} has no packaged PNG in APK")

        for png_entry in sorted(set(fallback_files + spatial_fallback_entries + layer_files + sdf_files)):
            if png_entry not in names:
                continue
            try:
                decoded_pngs[png_entry] = verify_png_bytes(zf.read(png_entry), png_entry)
            except Exception as exc:
                errors.append(f"Failed to decode PNG {png_entry}: {exc}")

    return {
        "apk": str(apk_path.resolve()),
        "status": "PASS" if not errors else "FAIL",
        "package": actual_pkg,
        "launchable_activity": actual_launch,
        "application_label": actual_app_label,
        "launchable_activity_label": actual_launch_label,
        "application_icon_paths": sorted(set(icon_paths)),
        "application_attrs": {k: app_attrs.get(k) for k in ("icon", "roundIcon", "label")},
        "activity_attrs": {k: act_attrs.get(k) for k in ("name", "icon", "label", "launchMode", "exported")},
        "icon_3d_list_refs": icon_3d_refs,
        "icon_sdf_list_refs": icon_sdf_refs,
        "pvr_app_type_entries": pvr_entries,
        "decoded_pngs": decoded_pngs,
        "errors": errors,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk", help="Path to built APK to verify")
    parser.add_argument("--pkg", default="org.plyx.runtime", help="Expected Android package name")
    parser.add_argument(
        "--activity",
        default="org.plyx.runtime.PicoHostActivity",
        help="Expected launchable activity class name",
    )
    parser.add_argument(
        "--label",
        default="PLyx",
        help="Expected launcher display label (application-label)",
    )
    parser.add_argument("--json-out", help="Optional path to write JSON verification report")
    args = parser.parse_args()

    try:
        report = verify_apk(Path(args.apk), args.pkg, args.activity, args.label)
    except Exception as exc:
        print(f"[verify_launchpad_contract] FATAL: {exc}", file=sys.stderr)
        return 1

    if args.json_out:
        out_path = Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    png_summary = ", ".join(
        f"{Path(k).name}({v['width']}x{v['height']})" for k, v in report["decoded_pngs"].items()
    )
    print(
        f"[verify_launchpad_contract] {Path(args.apk).name}: {report['status']} | "
        f"pkg={report['package']} label='{report['application_label']}' "
        f"activity={report['launchable_activity']} | "
        f"layers={len(report['icon_3d_list_refs'])} sdfs={len(report['icon_sdf_list_refs'])} | "
        f"pngs=[{png_summary}]"
    )
    if report["errors"]:
        for err in report["errors"]:
            print(f"  FAIL: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
