#!/usr/bin/env bash
# =============================================================================
# tools/verify_device_launchpad.sh — Hard-Gated On-Device PICO OS 6 资源库 Gate
#
# Verifies on a connected PICO Space Pro (PICO OS 6) headset:
#   1. pm query-activities lists <pkg>/.PicoHostActivity for ACTION_MAIN + CATEGORY_LAUNCHER
#   2. dumpsys package <pkg> reports isVrApp: true and <pkg>.PicoHostActivity isVrActivity: true
#   3. cmd package resolve-activity reports non-zero icon resource IDs (Activity & Application)
#   4. SpatialSystemUI Launchpad logs confirm <pkg> is indexed in 资源库
#      (DataLoader status=Normal + pageID + cell={c,r} and/or resource_library_open
#      total_app_list, LaunchpadViewModel, DockManager/DockViewModel iconLayers),
#      printing exact 1-based 资源库 page (pageID + 1), grid cell (row + 1, col + 1),
#      and iconLayers count.
#
# Live Gameplay Safety Rule:
#   NEVER opens/closes Launchpad while `pidof <pkg>` is non-empty (or when --read-only is set).
#
# Exit code: 0 on PASS, 1 immediately on ANY gate violation.
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
if [ -f "$ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$ROOT/.env.local"
  set +a
fi
SERIAL="${ADB_SERIAL:-}"
PKG="org.plyx.runtime"
ACTIVITY_CLASS="PicoHostActivity"
JSON_OUT=""
FORCE_READ_ONLY="0"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --serial) SERIAL="$2"; shift 2 ;;
    --pkg) PKG="$2"; shift 2 ;;
    --json-out) JSON_OUT="$2"; shift 2 ;;
    --read-only) FORCE_READ_ONLY="1"; shift ;;
    -h|--help)
      sed -n '1,23p' "$0"
      exit 0
      ;;
    *) echo "ERROR: Unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$SERIAL" ]]; then
  _adb_devs="$(adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1}')"
  _adb_cnt="$(printf '%s\n' "$_adb_devs" | awk 'NF{c++} END{print c+0}')"
  if [[ "$_adb_cnt" -eq 1 ]]; then
    SERIAL="$(printf '%s\n' "$_adb_devs" | awk 'NF{print; exit}')"
  elif [[ "$_adb_cnt" -eq 0 ]]; then
    echo "ERROR: No connected adb device found. Connect PICO Space Pro or set ADB_SERIAL / --serial." >&2
    exit 1
  else
    echo "ERROR: Multiple adb devices connected; pass --serial or set ADB_SERIAL in .env.local:" >&2
    printf '%s\n' "$_adb_devs" >&2
    exit 1
  fi
fi

ADB=(adb -s "$SERIAL")
"${ADB[@]}" get-state >/dev/null

TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT

LIVE_PID=$("${ADB[@]}" shell "pidof '$PKG' hlvr || true" 2>/dev/null | tr -d '\r' | xargs || true)
READ_ONLY="$FORCE_READ_ONLY"
if [[ -n "$LIVE_PID" ]]; then
  READ_ONLY="1"
  echo "[verify_device_launchpad] Live gameplay detected (pid=$LIVE_PID for $PKG) — enforcing READ-ONLY mode (will NOT trigger Launchpad)."
fi

"${ADB[@]}" shell "pm query-activities --brief -a android.intent.action.MAIN -c android.intent.category.LAUNCHER" \
  | tr -d '\r' > "$TMP_DIR/pm_query.txt"

"${ADB[@]}" shell "dumpsys package '$PKG'" \
  | tr -d '\r' > "$TMP_DIR/dumpsys_pkg.txt"

"${ADB[@]}" shell "cmd package resolve-activity -a android.intent.action.MAIN -c android.intent.category.LAUNCHER '$PKG'" \
  | tr -d '\r' > "$TMP_DIR/resolve_activity.txt"

"${ADB[@]}" logcat -d -s SpatialSystemUI 2>/dev/null | tr -d '\r' > "$TMP_DIR/spatial_log.txt" || true

# Check if SpatialSystemUI already has BOTH resource_library_open total_app_list AND iconLayers=2 for PKG (Opus N-M4)
NEED_TRIGGER=$(python3 - "$TMP_DIR/spatial_log.txt" "$PKG" <<'PY'
import re, sys
txt = open(sys.argv[1], errors="replace").read()
pkg = sys.argv[2]
has_res_lib = bool(re.search(r"resource_library_open.*" + re.escape(pkg), txt))
has_icon_layers_2 = bool(
    re.search(re.escape(pkg) + r".*\biconLayers=2\b|\biconLayers=2\b.*" + re.escape(pkg), txt)
)
print("0" if (has_res_lib and has_icon_layers_2) else "1")
PY
)

TRIGGERED_LAUNCHPAD="0"
LAUNCHPAD_TRIGGER_NOTE=""
if [[ "$NEED_TRIGGER" == "1" && "$READ_ONLY" == "0" ]]; then
  TRIGGERED_LAUNCHPAD="1"
  echo "[verify_device_launchpad] Attempting SpatialSystemUI Launchpad trigger to capture resource_library_open..."
  trig_out=$("${ADB[@]}" shell am startservice -n com.picoxr.systemui/.platform.SystemUIService \
    --es business Launchpad --es action showHideLaunchpad --ez enable true 2>&1 || true)
  if echo "$trig_out" | grep -qiE "Not found|Error"; then
    # Fallback to legacy component name if firmware exposes .SystemUIService
    trig_out2=$("${ADB[@]}" shell am startservice -n com.picoxr.systemui/.SystemUIService \
      --es business Launchpad --es action showHideLaunchpad --ez enable true 2>&1 || true)
    LAUNCHPAD_TRIGGER_NOTE=$(printf '%s | %s' "$trig_out" "$trig_out2" | tr '\r\n' ' ')
  else
    sleep 1.2
    "${ADB[@]}" shell am startservice -n com.picoxr.systemui/.platform.SystemUIService \
      --es business Launchpad --es action showHideLaunchpad --ez enable false >/dev/null 2>&1 || true
    sleep 0.5
    LAUNCHPAD_TRIGGER_NOTE="triggered_ok"
  fi
  "${ADB[@]}" logcat -d -s SpatialSystemUI 2>/dev/null | tr -d '\r' > "$TMP_DIR/spatial_log.txt" || true
fi

python3 - "$TMP_DIR" "$PKG" "$ACTIVITY_CLASS" "$SERIAL" "$LIVE_PID" "$READ_ONLY" "$TRIGGERED_LAUNCHPAD" "$LAUNCHPAD_TRIGGER_NOTE" "$JSON_OUT" <<'PY'
import json
import re
import sys
from pathlib import Path

tmp_dir = Path(sys.argv[1])
pkg = sys.argv[2]
act_cls = sys.argv[3]
serial = sys.argv[4]
live_pid = sys.argv[5].strip()
read_only = sys.argv[6] == "1"
triggered = sys.argv[7] == "1"
trigger_note = sys.argv[8].strip()
json_out = sys.argv[9].strip()

pm_txt = (tmp_dir / "pm_query.txt").read_text(errors="replace")
dump_txt = (tmp_dir / "dumpsys_pkg.txt").read_text(errors="replace")
res_txt = (tmp_dir / "resolve_activity.txt").read_text(errors="replace")
sp_lines = (tmp_dir / "spatial_log.txt").read_text(errors="replace").splitlines()

errors = []

# 1. pm query-activities
expected_component = f"{pkg}/.{act_cls}"
launcher_listed = expected_component in pm_txt
if not launcher_listed:
    errors.append(f"pm query-activities missing {expected_component}")

# 2. dumpsys package
m_ver_code = re.search(r"\bversionCode=(\d+)", dump_txt)
m_ver_name = re.search(r"\bversionName=([^\s]+)", dump_txt)
version_code = int(m_ver_code.group(1)) if m_ver_code else None
version_name = m_ver_name.group(1) if m_ver_name else None

is_vr_app = bool(re.search(r"\bisVrApp:\s*true\b", dump_txt))
is_vr_activity = bool(re.search(rf"{re.escape(pkg)}\.{re.escape(act_cls)}\s+isVrActivity:\s*true\b", dump_txt))
if not is_vr_app:
    errors.append(f"dumpsys package {pkg}: isVrApp is not true")
if not is_vr_activity:
    errors.append(f"dumpsys package {pkg}: {pkg}.{act_cls} isVrActivity is not true")

# 3. Non-zero icon resource ID (ActivityInfo & ApplicationInfo)
icon_ids = re.findall(r"\bicon=(0x[0-9a-fA-F]+)", res_txt)
nonzero_icons = [x for x in icon_ids if int(x, 16) != 0]
icon_res_nonzero = len(nonzero_icons) >= 1 and len(nonzero_icons) == len(icon_ids)
if not icon_res_nonzero:
    errors.append(f"resolve-activity icon resource IDs missing or zero: {icon_ids}")

# 4. SpatialSystemUI Launchpad log parsing
res_lib_events = []
dataloader_hits = []
viewmodel_hits = []
dock_hits = []
any_pkg_hits = []

page_id = None
cell_col = None
cell_row = None
icon_layers = None
dataloader_status = None
dataloader_source_launcher = False
total_app_list_has_pkg = None
latest_total_app_count = None
pkg_index_in_total_list = None

for line in sp_lines:
    if pkg in line:
        any_pkg_hits.append(line)
        m_layers = re.search(r"\biconLayers=(\d+)", line)
        if m_layers:
            icon_layers = int(m_layers.group(1))
        m_page = re.search(r"\bpageI[dD]\s*[:=]\s*(\d+)", line)
        if m_page:
            page_id = int(m_page.group(1))
        m_cell = re.search(r"\bcell\s*=\s*\{?\s*(\d+)\s*,\s*(\d+)\s*\}?", line)
        if m_cell:
            cell_col = int(m_cell.group(1))
            cell_row = int(m_cell.group(2))
        if "DataLoader" in line:
            dataloader_hits.append(line)
            m_st = re.search(r"\bstatus=([A-Za-z0-9_]+)", line)
            if m_st:
                dataloader_status = m_st.group(1)
            if "source=Launcher" in line:
                dataloader_source_launcher = True
        if "LaunchpadViewModel" in line:
            viewmodel_hits.append(line)
        if "DockManager" in line or "DockViewModel" in line or "DockItemClick" in line:
            dock_hits.append(line)

    if "resource_library_open" in line:
        m_json = re.search(r"params=(\{.*\})", line)
        if m_json:
            try:
                params = json.loads(m_json.group(1))
                res_lib_events.append(params)
                tal = params.get("total_app_list", "")
                if isinstance(tal, str):
                    apps = [a.strip() for a in tal.split(",") if a.strip()]
                elif isinstance(tal, list):
                    apps = [str(a).strip() for a in tal if str(a).strip()]
                else:
                    apps = []
                latest_total_app_count = len(apps)
                total_app_list_has_pkg = pkg in apps
                if total_app_list_has_pkg:
                    pkg_index_in_total_list = apps.index(pkg)
            except Exception:
                pass

dataloader_indexed = (
    page_id is not None
    and cell_col is not None
    and cell_row is not None
    and (dataloader_status == "Normal" or len(dataloader_hits) > 0)
)

# Strict SpatialSystemUI 资源库 gate (Opus N-M4: fail closed on null / missing evidence):
# - Require in_resource_library_total_app_list == True (no pass on null!)
# - Require iconLayers == 2 (no pass on null or != 2!)
if total_app_list_has_pkg is not True:
    errors.append(
        f"SpatialSystemUI in_resource_library_total_app_list={total_app_list_has_pkg} "
        f"(expected True for {pkg}; fail-closed per Opus N-M4)"
        + (f" (trigger={trigger_note})" if trigger_note else "")
    )

if icon_layers != 2:
    errors.append(
        f"SpatialSystemUI iconLayers={icon_layers} "
        f"(expected == 2 for 2-layer 3D spatial icon; fail-closed per Opus N-M4)"
    )

page_1based = (page_id + 1) if page_id is not None else None
cell_1based = {"row": cell_row + 1, "col": cell_col + 1} if (cell_row is not None and cell_col is not None) else None

result = {
    "status": "PASS" if not errors else "FAIL",
    "serial": serial,
    "package": pkg,
    "version_code": version_code,
    "version_name": version_name,
    "live_gameplay_pid": live_pid or None,
    "read_only_mode": read_only,
    "triggered_launchpad": triggered,
    "launchpad_trigger_note": trigger_note or None,
    "checks": {
        "launcher_activity_listed": launcher_listed,
        "is_vr_app": is_vr_app,
        "is_vr_activity": is_vr_activity,
        "icon_res_nonzero": icon_res_nonzero,
        "icon_res_ids": icon_ids,
        "dataloader_indexed": dataloader_indexed,
        "dataloader_status": dataloader_status,
        "dataloader_source_launcher": dataloader_source_launcher,
        "resource_library_open_events": len(res_lib_events),
        "resource_library_total_app_count": latest_total_app_count,
        "in_resource_library_total_app_list": total_app_list_has_pkg,
        "index_in_total_app_list": pkg_index_in_total_list,
        "dataloader_hits": len(dataloader_hits),
        "viewmodel_hits": len(viewmodel_hits),
        "dock_hits": len(dock_hits),
        "icon_layers": icon_layers,
        "page_id_0based": page_id,
        "launchpad_page_1based": page_1based,
        "cell_0based": {"col": cell_col, "row": cell_row} if (cell_col is not None and cell_row is not None) else None,
        "cell_1based": cell_1based,
    },
    "errors": errors,
}

if json_out:
    out_p = Path(json_out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

loc_parts = []
if page_1based is not None:
    loc_parts.append(f"资源库第 {page_1based} 页 (pageID={page_id})")
if cell_1based is not None:
    loc_parts.append(f"第 {cell_1based['row']} 行 第 {cell_1based['col']} 列 (cell={{{cell_col},{cell_row}}})")
if pkg_index_in_total_list is not None:
    loc_parts.append(f"total_app_list idx={pkg_index_in_total_list}/{latest_total_app_count}")
if icon_layers is not None:
    loc_parts.append(f"iconLayers={icon_layers}")
loc_str = " | ".join(loc_parts) if loc_parts else "page/cell not in current ring"

print(
    f"[verify_device_launchpad] {pkg} v{version_name} (code={version_code}): {result['status']} | "
    f"isVrApp={is_vr_app} isVrActivity={is_vr_activity} icon={icon_ids} | {loc_str}"
)
if errors:
    for e in errors:
        print(f"  FAIL: {e}", file=sys.stderr)
    raise SystemExit(1)
PY
