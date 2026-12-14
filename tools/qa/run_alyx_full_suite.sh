#!/usr/bin/env bash
# =============================================================================
# tools/qa/run_alyx_full_suite.sh — Reusable Turnkey Hardware QA & Benchmark Suite
# Target: org.plyx.runtime (PLyx S5 clean-room stack on PICO Space Pro)
#
# Modes:
#   --mode phase1   App Library + In-VR Chinese HUD + Bindings verification
#   --mode ladder   Phase 2 Clarity & Resolution Ladder (50/56/60% x a1 + a2)
#   --mode suite    Phase 3 4-Scene Benchmark + Scripted Controller E2E + 120s soak
#   --mode single   Single custom scene run (--run-name, --map, --duration, ...)
#   --mode all      Run phase1 -> ladder -> suite end-to-end
#
# Safety Guarantees (enforced via pre-flight guard & EXIT trap, Opus C1 + N-H2):
#   - Hard-aborts if pidof org.plyx.runtime hlvr is non-empty
#   - Always takes a fresh timestamped backup of /sdcard/PLyx/game/hlvr/save at start
#   - Isolates all benchmark writes via files/bench_sandbox_saves="1 <epoch>" (30m TTL)
#   - Archives files/bench_save to host before deletion
#   - NEVER deletes or overwrites /sdcard/PLyx/game/hlvr/save (zero rm -rf on live saves)
#   - Always removes ALL override files (s5_map, s5_extra_args, s5_fdm, s5_fdm_no_offset,
#     s5_fdm_a8xx_mode, s5_fdm_disable_lrz, s5_fdm_ignore_zero_offsets,
#     s5_msaa, s5_post_fxaa, s5_wake_lead_ms, s5_grip_pitch_deg, s5_icd, s2_allow_lrz,
#     pico_async_workers, render_percent, sharpen_mode, launch_mode, test_input_script,
#     bench_sandbox_saves, tu_tune_small, m4_*, *.rgba)
#   - Always restores PICO sleep timeout (stay_on=0, screen_off_timeout=60000)
#   - Always verifies pre- vs post-suite /sdcard/PLyx/game/hlvr/save manifest + SHA-256 (SAVE_INTEGRITY=PASS)
#   - Always installs APKs via `adb install -r --no-incremental`
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -f "$ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$ROOT/.env.local"
  set +a
fi
SERIAL="${ADB_SERIAL:-}"
PKG="org.plyx.runtime"
ACTIVITY="org.plyx.runtime/.PicoHostActivity"
EXT_SAVE_DIR="/sdcard/PLyx/game/hlvr/save"
OUT_DIR="$ROOT/build/bench/latest"
BACKUPS_DIR="$ROOT/build/save_backups"
ANALYZER="$ROOT/tools/qa/analyze_suite.py"

MODE="suite"
APK_PATH=""
RENDER_PERCENT="64"
SHARPEN_MODE="normal"
MSAA="2"
S5_ICD="s2"
ALLOW_LRZ="1"
ASYNC_WORKERS="4"
TU_TUNE_SMALL="0"
VR_FDM="0"
PURE_DEFAULTS="0"
CAPTURE_SCREENSHOT=""
GRIP_PITCH_DEG=""
LADDER_PERCENTS="50,56,60"
DRY_RUN="0"
COOLDOWN_MAX_C="58"

# Single-run / E2E overrides
RUN_NAME=""
MAP_NAME="a1_intro_world"
DURATION="60"
MIN_ELAPSED=""
CONTROLLER_E2E="0"
E2E_START_MS="20000"
CUSTOM_TEST_SCRIPT=""
PHASE_TAG=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --serial) SERIAL="$2"; shift 2 ;;
    --pkg) PKG="$2"; ACTIVITY="${2}/.PicoHostActivity"; shift 2 ;;
    --ext-save-dir) EXT_SAVE_DIR="$2"; shift 2 ;;
    --apk) APK_PATH="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --render-percent) RENDER_PERCENT="$2"; shift 2 ;;
    --sharpen-mode) SHARPEN_MODE="$2"; shift 2 ;;
    --msaa) MSAA="$2"; shift 2 ;;
    --icd) S5_ICD="$2"; shift 2 ;;
    --allow-lrz) ALLOW_LRZ="$2"; shift 2 ;;
    --tu-tune-small) TU_TUNE_SMALL="$2"; shift 2 ;;
    --fdm) VR_FDM="$2"; shift 2 ;;
    --pure-defaults) PURE_DEFAULTS="1"; shift ;;
    --capture-screenshot) CAPTURE_SCREENSHOT="$2"; shift 2 ;;
    --grip-pitch-deg) GRIP_PITCH_DEG="$2"; shift 2 ;;
    --ladder-percents) LADDER_PERCENTS="$2"; shift 2 ;;
    --out-dir) OUT_DIR="$2"; shift 2 ;;
    --backup-tar)
      echo "FATAL: --backup-tar is disabled (Opus C1): suite always takes a fresh timestamped backup and uses sandboxed saves; live user saves are never overwritten." >&2
      exit 2
      ;;
    --run-name) RUN_NAME="$2"; shift 2 ;;
    --map) MAP_NAME="$2"; shift 2 ;;
    --duration) DURATION="$2"; shift 2 ;;
    --min-elapsed) MIN_ELAPSED="$2"; shift 2 ;;
    --controller-e2e) CONTROLLER_E2E="$2"; shift 2 ;;
    --e2e-start-ms) E2E_START_MS="$2"; shift 2 ;;
    --test-script) CUSTOM_TEST_SCRIPT="$2"; shift 2 ;;
    --phase-tag) PHASE_TAG="$2"; shift 2 ;;
    --cooldown-max-c) COOLDOWN_MAX_C="$2"; shift 2 ;;
    --dry-run) DRY_RUN="1"; shift ;;
    -h|--help)
      sed -n '1,25p' "$0"
      exit 0
      ;;
    *) echo "ERROR: Unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$SERIAL" && "$DRY_RUN" != "1" ]]; then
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

mkdir -p "$OUT_DIR" "$BACKUPS_DIR"
if [[ -n "$SERIAL" ]]; then
  ADB=(adb -s "$SERIAL")
else
  ADB=(adb)
fi
LOG_FILE="$OUT_DIR/suite_runner.log"
BACKUP_TAR=""
BACKUP_TAR_SHA=""
BACKUP_SHA=""
BACKUP_META=""
PRE_SAVE_DIGEST=""
VERIFY_COMPLETED="0"
DEVICE_MODIFIED="0"

log() {
  local msg="[plyx-qa $(date '+%H:%M:%S')] $*"
  echo "$msg" | tee -a "$LOG_FILE"
}

# ---------------------------------------------------------------------------
# Live Gameplay Guard (Opus N-H2): NEVER force-stop or install while playing!
# ---------------------------------------------------------------------------
assert_not_playing() {
  local running_pids
  running_pids=$("${ADB[@]}" shell "pidof $PKG hlvr || true" 2>/dev/null | tr -d '\r' | xargs || true)
  if [[ -n "$running_pids" ]]; then
    log "FATAL (Opus N-H2): Live gameplay detected (pidof $PKG hlvr -> '$running_pids')! Aborting before any force-stop or install."
    exit 1
  fi
}

archive_bench_save_if_present() {
  local tag="${1:-cleanup}"
  local has_files
  has_files=$("${ADB[@]}" shell "run-as $PKG sh -c '[ -d files/bench_save ] && [ -n \"\$(ls -A files/bench_save 2>/dev/null)\" ] && echo 1 || echo 0'" 2>/dev/null | tr -d '\r' || echo 0)
  if [[ "$has_files" == "1" ]]; then
    local ts archive_tar
    ts=$(date +%Y%m%d-%H%M%S)
    archive_tar="$BACKUPS_DIR/bench-save-${tag}-${ts}.tar.gz"
    log "[$tag] Archiving files/bench_save -> $archive_tar before deletion (Opus N-H2)"
    if "${ADB[@]}" exec-out "run-as $PKG tar -C files/bench_save -czf - ." > "$archive_tar" 2>/dev/null; then
      shasum -a 256 "$archive_tar" > "${archive_tar}.sha256" 2>/dev/null || true
    else
      log "[$tag] WARNING: Could not archive files/bench_save to $archive_tar"
    fi
  fi
}

# ---------------------------------------------------------------------------
# Pre-Suite Read-Only Save Backup, Sandbox Isolation & Integrity Verification
# (Opus C1 + N-H2: NEVER delete or overwrite $EXT_SAVE_DIR!)
# ---------------------------------------------------------------------------
ensure_save_backup() {
  local ts
  ts=$(date +%Y%m%d-%H%M%S)
  BACKUP_TAR="$BACKUPS_DIR/hlvr-saves-suite-${ts}.tar.gz"
  BACKUP_TAR_SHA="$BACKUPS_DIR/hlvr-saves-suite-${ts}.tar.gz.sha256"
  BACKUP_SHA="$BACKUPS_DIR/hlvr-saves-suite-${ts}.manifest.sha256"
  BACKUP_META="$BACKUPS_DIR/hlvr-saves-suite-${ts}.meta"

  log "Taking fresh pre-suite read-only backup of $EXT_SAVE_DIR -> $BACKUP_TAR"
  "${ADB[@]}" shell "mkdir -p '$EXT_SAVE_DIR' && cd '$EXT_SAVE_DIR' && find . -type f | sort | while IFS= read -r f; do sha256sum \"\$f\"; done" \
    | tr -d '\r' > "$BACKUP_SHA"
  "${ADB[@]}" shell "cd '$EXT_SAVE_DIR' && find . -type f | sort | while IFS= read -r f; do stat -c '%s %Y %n' \"\$f\"; done" \
    | tr -d '\r' > "$BACKUP_META"
  "${ADB[@]}" exec-out "tar -C '$EXT_SAVE_DIR' -czf - ." > "$BACKUP_TAR"
  shasum -a 256 "$BACKUP_TAR" > "$BACKUP_TAR_SHA"
  PRE_SAVE_DIGEST=$(shasum -a 256 "$BACKUP_SHA" | awk '{print $1}')
  log "Fresh backup saved: $BACKUP_TAR ($(wc -l < "$BACKUP_SHA" | tr -d ' ') files, $(du -h "$BACKUP_TAR" | awk '{print $1}'), manifest_sha256=$PRE_SAVE_DIGEST)"
}

enable_sandbox_saves() {
  DEVICE_MODIFIED="1"
  archive_bench_save_if_present "pre_suite"
  log "Enabling benchmark save sandbox (files/bench_sandbox_saves='1 <epoch>' -> files/bench_save)"
  "${ADB[@]}" shell "run-as $PKG sh -c 'mkdir -p files && rm -rf files/bench_save && printf \"1 %s\n\" \"\$(date +%s)\" > files/bench_sandbox_saves'"
}

cleanup_suite() {
  local caller="${1:-exit}"
  log "[$caller] Stopping $PKG, archiving bench_save, removing ALL override/sandbox/debug flags, restoring sleep timeout..."
  "${ADB[@]}" shell am force-stop "$PKG" >/dev/null 2>&1 || log "[$caller] WARNING: am force-stop failed (device disconnected?)"
  archive_bench_save_if_present "$caller"
  if ! "${ADB[@]}" shell "run-as $PKG sh -c '
    rm -rf files/bench_save
    rm -f files/s5_map files/s5_extra_args files/s5_fdm files/s5_fdm_no_offset \
          files/s5_fdm_a8xx_mode files/s5_fdm_max_tile_dim files/s5_fdm_max_frag_area files/s5_fove_level files/s5_fdm_disable_lrz files/s5_fdm_ignore_zero_offsets \
          files/pico_vk_filter_fdm_offset \
          files/s5_msaa files/s5_post_fxaa files/s5_wake_lead_ms files/s5_grip_pitch_deg \
          files/s5_icd files/s2_allow_lrz files/pico_async_workers files/render_percent \
          files/sharpen_mode files/launch_mode files/test_input_script \
          files/bench_sandbox_saves files/tu_tune_small files/m4_* files/*.rgba
    if [ -d files/game/hlvr ] && { [ -L files/game/hlvr/save ] || [ ! -e files/game/hlvr/save ]; }; then
      ln -sfn \"$EXT_SAVE_DIR\" files/game/hlvr/save
    fi
  '" >/dev/null 2>&1; then
    log "[$caller] WARNING: run-as cleanup failed (device disconnected?); 30m sandbox TTL will auto-recover on launch."
  fi
  "${ADB[@]}" shell "rm -rf /data/local/tmp/wave4_* /data/local/tmp/plyx_*" >/dev/null 2>&1 || true
  "${ADB[@]}" shell settings put global stay_on_while_plugged_in 0 >/dev/null 2>&1 || true
  "${ADB[@]}" shell settings put system screen_off_timeout 60000 >/dev/null 2>&1 || true
}

verify_saves_and_hygiene() {
  local caller="${1:-exit}"
  cleanup_suite "$caller"

  if [[ -z "$BACKUP_SHA" || ! -f "$BACKUP_SHA" ]]; then
    log "[$caller] WARNING: No pre-suite save manifest set; skipping SAVE_INTEGRITY check."
    return 0
  fi

  local tmp_sha tmp_meta sha_rc meta_rc post_digest file_count
  tmp_sha=$(mktemp)
  tmp_meta=$(mktemp)
  "${ADB[@]}" shell "cd '$EXT_SAVE_DIR' && find . -type f | sort | while IFS= read -r f; do sha256sum \"\$f\"; done" \
    | tr -d '\r' > "$tmp_sha"
  "${ADB[@]}" shell "cd '$EXT_SAVE_DIR' && find . -type f | sort | while IFS= read -r f; do stat -c '%s %Y %n' \"\$f\"; done" \
    | tr -d '\r' > "$tmp_meta"
  post_digest=$(shasum -a 256 "$tmp_sha" | awk '{print $1}')
  file_count=$(wc -l < "$tmp_sha" | tr -d ' ')

  sha_rc=0
  diff -u "$BACKUP_SHA" "$tmp_sha" > "${OUT_DIR}/last_save_sha_diff.txt" 2>&1 || sha_rc=$?
  meta_rc=0
  if [[ -f "$BACKUP_META" ]]; then
    diff -u "$BACKUP_META" "$tmp_meta" > "${OUT_DIR}/last_save_meta_diff.txt" 2>&1 || meta_rc=$?
  fi
  rm -f "$tmp_sha" "$tmp_meta"

  local stay_val scr_val integrity_status
  stay_val=$("${ADB[@]}" shell settings get global stay_on_while_plugged_in 2>/dev/null | tr -d '\r')
  scr_val=$("${ADB[@]}" shell settings get system screen_off_timeout 2>/dev/null | tr -d '\r')

  if [[ "$sha_rc" -eq 0 && "$PRE_SAVE_DIGEST" == "$post_digest" ]]; then
    integrity_status="PASS"
    VERIFY_COMPLETED="1"
    log "[$caller] SAVE_INTEGRITY=PASS (files=$file_count pre_sha=$PRE_SAVE_DIGEST post_sha=$post_digest sha_diff=0 meta_diff=$meta_rc stay_on=$stay_val screen_off_timeout=$scr_val)"
  else
    integrity_status="FAIL"
    log "[$caller] SAVE_INTEGRITY=FAIL (files=$file_count pre_sha=$PRE_SAVE_DIGEST post_sha=$post_digest sha_diff=$sha_rc meta_diff=$meta_rc)! Inspect ${OUT_DIR}/last_save_sha_diff.txt; read-only pre-suite backup preserved at $BACKUP_TAR"
  fi

  python3 - "${OUT_DIR}/save_integrity.json" "$integrity_status" "$PRE_SAVE_DIGEST" "$post_digest" "$file_count" "$sha_rc" "$meta_rc" "$BACKUP_TAR" <<'PY' || true
import json, sys
out_p, st, pre, post, cnt, sha_rc, meta_rc, tar = sys.argv[1:]
with open(out_p, "w") as f:
    json.dump({
        "save_integrity": st,
        "file_count": int(cnt),
        "pre_manifest_sha256": pre,
        "post_manifest_sha256": post,
        "sha_diff_exit": int(sha_rc),
        "meta_diff_exit": int(meta_rc),
        "pre_suite_backup_tar": tar,
    }, f, indent=2)
    f.write("\n")
PY

  [[ "$integrity_status" == "PASS" ]]
}

cleanup_on_exit() {
  local rc=$?
  set +e
  if [[ "$DRY_RUN" == "0" && "$DEVICE_MODIFIED" == "1" ]]; then
    if [[ "$VERIFY_COMPLETED" != "1" ]]; then
      verify_saves_and_hygiene "exit_trap(rc=$rc)" || true
    else
      cleanup_suite "exit_trap_recheck(rc=$rc)" || true
    fi
  fi
}
trap cleanup_on_exit EXIT INT TERM

# ---------------------------------------------------------------------------
# Device Setup, APK Install (--no-incremental) & Thermal Cooldown
# ---------------------------------------------------------------------------
enable_awake_for_bench() {
  DEVICE_MODIFIED="1"
  "${ADB[@]}" shell settings put global stay_on_while_plugged_in 3
  "${ADB[@]}" shell settings put system screen_off_timeout 1800000
  "${ADB[@]}" shell cmd power wakeup >/dev/null 2>&1 || true
  "${ADB[@]}" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true
}

install_apk_and_grant() {
  local apk="$1"
  if [[ ! -f "$apk" ]]; then
    log "FATAL: APK not found: $apk"
    exit 1
  fi
  local sha
  sha=$(shasum -a 256 "$apk" | awk '{print $1}')
  log "Installing $apk (sha256=$sha) via adb install -r --no-incremental..."
  "${ADB[@]}" install -r --no-incremental "$apk" | tee -a "$LOG_FILE"
  log "Granting runtime & storage permissions to $PKG..."
  "${ADB[@]}" shell pm grant "$PKG" com.picovr.permission.EYE_TRACKING 2>&1 | tee -a "$LOG_FILE" || true
  "${ADB[@]}" shell pm grant "$PKG" com.picovr.permission.HAND_TRACKING 2>&1 | tee -a "$LOG_FILE" || true
  "${ADB[@]}" shell pm grant "$PKG" android.permission.READ_EXTERNAL_STORAGE 2>/dev/null || true
  "${ADB[@]}" shell pm grant "$PKG" android.permission.WRITE_EXTERNAL_STORAGE 2>/dev/null || true
  "${ADB[@]}" shell appops set "$PKG" MANAGE_EXTERNAL_STORAGE allow 2>&1 | tee -a "$LOG_FILE" || true
}

wait_thermal_cooldown() {
  local target_c="${1:-$COOLDOWN_MAX_C}"
  local waited=0
  while (( waited < 90 )); do
    local t_mc c33 t_c
    t_mc=$("${ADB[@]}" shell "cat /sys/class/thermal/thermal_zone60/temp 2>/dev/null || echo 0" | tr -d '\r')
    c33=$("${ADB[@]}" shell "cat /sys/class/thermal/cooling_device33/cur_state 2>/dev/null || echo 0" | tr -d '\r')
    t_c=$(( ${t_mc:-0} / 1000 ))
    if (( t_c <= target_c && ${c33:-0} == 0 )); then
      log "Thermal ready: gpu_virt_max=${t_c}°C cool33=${c33}"
      return 0
    fi
    log "Cooling down... gpu_virt_max=${t_c}°C (target <=${target_c}°C) cool33=${c33} (${waited}s)"
    sleep 5
    waited=$((waited + 5))
  done
  log "WARNING: Thermal cooldown timed out after 90s; proceeding."
}

# ---------------------------------------------------------------------------
# 1 Hz Hardware Telemetry Sampler (captures GfxGpuMapOnly + cool33 + tz60 + gpubusy)
# ---------------------------------------------------------------------------
sample_telemetry_1hz() {
  local duration="$1"
  local out_tsv="$2"
  local t1_out="${3:-}"
  local t2_out="${4:-}"
  local tmeta_out="${5:-}"

  "${ADB[@]}" shell "sh -s '$duration' '$PKG'" <<'DEVSCRIPT'
export TMPDIR=/data/local/tmp
DURATION="$1"
PKG="$2"
OUT="/data/local/tmp/wave4_telemetry.tsv"
T1_OUT="/data/local/tmp/wave4_threads_t1.tsv"
T2_OUT="/data/local/tmp/wave4_threads_t2.tsv"
TMETA="/data/local/tmp/wave4_threads_meta.txt"
rm -f "$OUT" "$T1_OUT" "$T2_OUT" "$TMETA"

printf "sample\tuptime_s\tgpu_busy\tgpu_total\tgpuclk_hz\tmem_total_kb\tmem_free_kb\tmem_avail_kb\tcached_kb\tswap_total_kb\tswap_free_kb\tswap_cached_kb\tgfx_gpu_map_only_kb\tpswpin\tpswpout\tpgmajfault\tpgfault\tsys_busy_ticks\tsys_total_ticks\thlvr_pid\thlvr_rss_kb\thlvr_swap_kb\thlvr_threads\thlvr_cpu_ticks\thost_pid\thost_rss_kb\thost_swap_kb\thost_cpu_ticks\tcool_kgsl_state\tcool_gpu_state\tgpu_virt_max_mc\n" > "$OUT"

find_pids() {
  host_pid=$(pidof "$PKG" 2>/dev/null | awk '{print $1}' || true)
  # Opus M4: robust hlvr PID discovery (pidof hlvr -> ps ARGS fallback -> run-as /proc cmdline scan)
  hlvr_pid=$(pidof hlvr 2>/dev/null | awk '{print $1}' || true)
  if [ -z "$hlvr_pid" ]; then
    hlvr_pid=$(ps -A -o PID,NAME,ARGS 2>/dev/null | awk '/linuxsteamrtarm64\/hlvr|libhlvr_bin\.so|libld_linux\.so|(^| )hlvr($| )/ {print $1; exit}' || true)
  fi
  if [ -z "$hlvr_pid" ]; then
    hlvr_pid=$(run-as "$PKG" sh -c '
      host="$1"
      found=""
      for p in /proc/[0-9]*; do
        pid="${p#/proc/}"
        [ "$pid" = "$$" ] && continue
        [ "$pid" = "$host" ] && continue
        [ -r "$p/cmdline" ] || continue
        cmd=$(tr "\0" " " < "$p/cmdline" 2>/dev/null || true)
        case "$cmd" in
          *linuxsteamrtarm64/hlvr*|*libhlvr_bin.so*|*libld_linux.so*|*libpico_exec.so*|*" hlvr "*) found="$pid"; break ;;
        esac
      done
      echo "${found:-0}"
    ' _ "${host_pid:-0}" 2>/dev/null || echo 0)
  fi
  echo "${hlvr_pid:-0} ${host_pid:-0}"
}

read HLVR_PID HOST_PID <<EOF
$(find_pids)
EOF

snap_threads() {
  local pid="$1"
  local dest="$2"
  run-as "$PKG" sh -c '
    pid="$1"
    for t in /proc/"$pid"/task/*; do
      tid="${t##*/}"
      [ -r "$t/stat" ] || continue
      comm=$(cat "$t/comm" 2>/dev/null | tr "\t\r\n" "   ")
      statline=$(cat "$t/stat" 2>/dev/null || true)
      rest="${statline##*) }"
      set -- $rest
      ut="${12:-0}"
      st="${13:-0}"
      printf "%s\t%s\t%s\n" "$tid" "$comm" "$((ut + st))"
    done
  ' _ "$pid" > "$dest" 2>/dev/null || true
}

MID1=$((DURATION / 2))
MID2=$((MID1 + 5))
T1_UP=""

i=0
while [ "$i" -le "$DURATION" ]; do
  if [ -z "$HLVR_PID" ] || [ "$HLVR_PID" = "0" ] || [ -z "$HOST_PID" ] || [ "$HOST_PID" = "0" ]; then
    read HLVR_PID HOST_PID <<EOF
$(find_pids)
EOF
  fi
  read UP _ < /proc/uptime
  read GB GT < /sys/class/kgsl/kgsl-3d0/gpubusy
  GPUCLK=$(cat /sys/class/kgsl/kgsl-3d0/gpuclk 2>/dev/null || cat /sys/class/kgsl/kgsl-3d0/devfreq/cur_freq 2>/dev/null || echo -1)

  MEM_VALS=$(awk '
    /^MemTotal:/ {mt=$2}
    /^MemFree:/ {mf=$2}
    /^MemAvailable:/ {ma=$2}
    /^Cached:/ {ca=$2}
    /^SwapTotal:/ {st=$2}
    /^SwapFree:/ {sf=$2}
    /^SwapCached:/ {sc=$2}
    /^GfxGpuMapOnly:/ {gm=$2}
    END {printf "%d %d %d %d %d %d %d %d", mt, mf, ma, ca, st, sf, sc, (gm==""?-1:gm)}
  ' /proc/meminfo)
  read MT MF MA CA ST SF SC GM <<EOF
$MEM_VALS
EOF

  VM_VALS=$(awk '
    /^pswpin / {pi=$2}
    /^pswpout / {po=$2}
    /^pgmajfault / {pm=$2}
    /^pgfault / {pf=$2}
    END {printf "%d %d %d %d", pi, po, pm, pf}
  ' /proc/vmstat)
  read PI PO PM PF <<EOF
$VM_VALS
EOF

  CPU_VALS=$(awk 'NR==1 {
    total=$2+$3+$4+$5+$6+$7+$8+$9;
    busy=total-$5-$6;
    printf "%d %d", busy, total
  }' /proc/stat)
  read SYS_BUSY SYS_TOTAL <<EOF
$CPU_VALS
EOF

  PROC_VALS=$(run-as "$PKG" sh -c '
    read_one() {
      pid="$1"
      if [ -z "$pid" ] || [ "$pid" = "0" ] || [ ! -r "/proc/$pid/status" ]; then
        echo "-1 -1 -1 -1"
        return
      fi
      rss=0; swp=0; thr=0
      while read k v _; do
        case "$k" in
          VmRSS:) rss="$v" ;;
          VmSwap:) swp="$v" ;;
          Threads:) thr="$v" ;;
        esac
      done < "/proc/$pid/status"
      statline=$(cat "/proc/$pid/stat" 2>/dev/null || true)
      rest="${statline##*) }"
      set -- $rest
      ut="${12:-0}"
      st="${13:-0}"
      echo "$rss $swp $thr $((ut + st))"
    }
    echo "$(read_one "$1") $(read_one "$2")"
  ' _ "$HLVR_PID" "$HOST_PID" 2>/dev/null || echo "-1 -1 -1 -1 -1 -1 -1 -1")
  read HRSS HSWP HTHR HCPU ORSS OSWP OTHR OCPU <<EOF
$PROC_VALS
EOF

  CKGSL=$(cat /sys/class/thermal/cooling_device33/cur_state 2>/dev/null || echo -1)
  CGPU=$(cat /sys/class/thermal/cooling_device34/cur_state 2>/dev/null || echo -1)
  GMAXT=$(cat /sys/class/thermal/thermal_zone60/temp 2>/dev/null || echo -1)

  printf "%d\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n" \
    "$i" "$UP" "$GB" "$GT" "${GPUCLK:--1}" "$MT" "$MF" "$MA" "$CA" "$ST" "$SF" "$SC" "$GM" \
    "$PI" "$PO" "$PM" "$PF" "$SYS_BUSY" "$SYS_TOTAL" \
    "$HLVR_PID" "$HRSS" "$HSWP" "$HTHR" "$HCPU" \
    "$HOST_PID" "$ORSS" "$OSWP" "$OCPU" \
    "${CKGSL:--1}" "${CGPU:--1}" "${GMAXT:--1}" >> "$OUT"

  if [ "$i" -eq "$MID1" ] && [ "$HLVR_PID" != "0" ]; then
    T1_UP="$UP"
    snap_threads "$HLVR_PID" "$T1_OUT"
  fi
  if [ "$i" -eq "$MID2" ] && [ "$HLVR_PID" != "0" ]; then
    snap_threads "$HLVR_PID" "$T2_OUT"
    awk -v a="$T1_UP" -v b="$UP" 'BEGIN {printf "t1=%s\nt2=%s\ndt_s=%.3f\n", a, b, b-a}' > "$TMETA"
  fi

  i=$((i + 1))
  if [ "$i" -le "$DURATION" ]; then sleep 1; fi
done
DEVSCRIPT

  "${ADB[@]}" pull /data/local/tmp/wave4_telemetry.tsv "$out_tsv" >/dev/null 2>&1 || true
  [[ -n "$t1_out" ]] && "${ADB[@]}" pull /data/local/tmp/wave4_threads_t1.tsv "$t1_out" >/dev/null 2>&1 || true
  [[ -n "$t2_out" ]] && "${ADB[@]}" pull /data/local/tmp/wave4_threads_t2.tsv "$t2_out" >/dev/null 2>&1 || true
  [[ -n "$tmeta_out" ]] && "${ADB[@]}" pull /data/local/tmp/wave4_threads_meta.txt "$tmeta_out" >/dev/null 2>&1 || true
  "${ADB[@]}" shell "rm -f /data/local/tmp/wave4_telemetry.tsv /data/local/tmp/wave4_threads_t1.tsv /data/local/tmp/wave4_threads_t2.tsv /data/local/tmp/wave4_threads_meta.txt" >/dev/null 2>&1 || true
}

# ---------------------------------------------------------------------------
# Generate Scripted Controller E2E Script (files/test_input_script)
# Line format: t_start_ms t_end_ms hand buttons trigger grip stick_x stick_y lin_vx lin_vy lin_vz ang_wx ang_wy ang_wz
# Button bits (pico_xr_protocol.h):
#   PICO_BTN_MENU = 0x2, PICO_BTN_A_OR_X = 0x4, PICO_BTN_B_OR_Y = 0x8,
#   PICO_BTN_THUMBSTICK = 0x10, PICO_BTN_TRIGGER_CLICK = 0x20, PICO_BTN_GRIP_CLICK = 0x40,
#   PICO_TOUCH_THUMBSTICK = 0x40000
# ---------------------------------------------------------------------------
generate_controller_e2e_script() {
  local dest="$1"
  local t0="${2:-$E2E_START_MS}"
  cat > "$dest" <<EOF
# Automated Wave 6 PLyx Controller E2E script (t0=${t0}ms)
# 1. Left Stick forward walk/teleport with PICO_TOUCH_THUMBSTICK=0 (buttons=0x0)
$((t0 + 0)) $((t0 + 2500)) 0 0x0 0.00 0.00 0.00 0.85 0.0 0.0 0.0 0.0 0.0 0.0
# 2. Right Stick snap-turn right then left with PICO_TOUCH_THUMBSTICK=0 (buttons=0x0)
$((t0 + 3500)) $((t0 + 4500)) 1 0x0 0.00 0.00 0.90 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 5500)) $((t0 + 6500)) 1 0x0 0.00 0.00 -0.90 0.00 0.0 0.0 0.0 0.0 0.0 0.0
# 3. Right Trigger Schmitt hysteresis: 0.72 (latch ON) -> 0.60 (stay ON) -> 0.50 (release OFF)
$((t0 + 7500)) $((t0 + 8500)) 1 0x0 0.72 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 8500)) $((t0 + 9500)) 1 0x0 0.60 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 9500)) $((t0 + 10500)) 1 0x0 0.50 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
# 4. Right Grip Schmitt hysteresis: 0.58 (latch ON) -> 0.45 (stay ON) -> 0.30 (release OFF)
$((t0 + 11500)) $((t0 + 12500)) 1 0x0 0.00 0.58 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 12500)) $((t0 + 13500)) 1 0x0 0.00 0.45 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 13500)) $((t0 + 14500)) 1 0x0 0.00 0.30 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
# 5. Wrist-flick throw velocity (12.0 rad/s angular velocity + 1.8 m/s linear velocity)
$((t0 + 15500)) $((t0 + 17000)) 1 0x0 0.00 0.80 0.00 0.00 0.40 1.20 -1.80 12.00 0.00 0.00
$((t0 + 17000)) $((t0 + 18000)) 1 0x0 0.00 0.00 0.00 0.00 0.40 1.20 -1.80 12.00 0.00 0.00
# 6. Left Y press (PICO_BTN_B_OR_Y = 0x8) -> MUST produce 0 pauses!
$((t0 + 20000)) $((t0 + 21000)) 0 0x8 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
# 7. Right Thumbstick Click (R3 / ShowInventory, PICO_BTN_THUMBSTICK = 0x10) x3 consecutive press/release (Wave 6.1 regression gate)
#    Press #1 (hold 1100 ms), Press #2 (hold 1100 ms), Press #3 (quick click 250 ms)
$((t0 + 22000)) $((t0 + 23100)) 1 0x10 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 23100)) $((t0 + 23600)) 1 0x0 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 23600)) $((t0 + 24700)) 1 0x10 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 24700)) $((t0 + 25200)) 1 0x0 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 25200)) $((t0 + 25450)) 1 0x10 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 25450)) $((t0 + 26000)) 1 0x0 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
# 8. Left Menu (PICO_BTN_MENU = 0x2) -> clean PAUSE, hold 4s, press again -> UNPAUSE + 0 FPS droop
$((t0 + 27500)) $((t0 + 28100)) 0 0x2 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
$((t0 + 32500)) $((t0 + 33100)) 0 0x2 0.00 0.00 0.00 0.00 0.0 0.0 0.0 0.0 0.0 0.0
EOF
}

# ---------------------------------------------------------------------------
# Run One Session (compatible with telemetry_recompute.py & analyze_suite.py)
# ---------------------------------------------------------------------------
run_single_scene() {
  local subname="$1"
  local map_name="$2"
  local render_pct="$3"
  local sharpen="$4"
  local duration="$5"
  local min_elapsed="$6"
  local phase_tag="$7"
  local do_e2e="${8:-0}"
  local tune_small="${9:-$TU_TUNE_SMALL}"
  local launch_intent="${10:-launcher}" # launcher | direct

  local sub_dir="$OUT_DIR/$subname"
  mkdir -p "$sub_dir"

  log "=== Run [$subname] phase=$phase_tag map=$map_name res=${render_pct}% msaa=${MSAA}x sharpen=$sharpen tune_small=$tune_small dur=${duration}s min_el=${min_elapsed}s e2e=$do_e2e ==="
  if [[ "$DRY_RUN" == "1" ]]; then
    log "[DRY-RUN] Would run $subname -> $sub_dir"
    return 0
  fi

  "${ADB[@]}" shell am force-stop "$PKG" >/dev/null 2>&1 || true
  sleep 2
  wait_thermal_cooldown "$COOLDOWN_MAX_C"

  "${ADB[@]}" shell dumpsys meminfo > "$sub_dir/meminfo_pre_launch.txt"
  "${ADB[@]}" shell cat /proc/meminfo > "$sub_dir/proc_meminfo_pre_launch.txt"
  "${ADB[@]}" shell cat /proc/vmstat > "$sub_dir/proc_vmstat_pre_launch.txt"

  # Write clean runtime configuration flags inside app-private files/
  # Always keep bench_sandbox_saves="1 <epoch>" active during automated runs (Opus C1 + N-H2)
  if [[ "$PURE_DEFAULTS" == "1" ]]; then
    "${ADB[@]}" shell "run-as $PKG sh -s" <<EOF
set -eu
mkdir -p files
printf '1 %s\n' "\$(date +%s)" > files/bench_sandbox_saves
rm -f files/s5_map files/s5_extra_args files/s5_fdm files/s5_fdm_no_offset \
      files/s5_fdm_a8xx_mode files/s5_fdm_max_tile_dim files/s5_fdm_max_frag_area files/s5_fove_level files/s5_fdm_disable_lrz files/s5_fdm_ignore_zero_offsets \
      files/pico_vk_filter_fdm_offset \
      files/s5_msaa files/s5_post_fxaa files/s5_wake_lead_ms files/s5_grip_pitch_deg \
      files/s5_icd files/s2_allow_lrz files/pico_async_workers files/render_percent \
      files/sharpen_mode files/launch_mode files/test_input_script \
      files/s4_host_metrics.json files/s4_guest.log files/hlvr.log \
      files/tu_tune_small files/m4_* files/*.rgba
if [ "$map_name" != "startup" ]; then
  printf '%s\n' "$map_name" > files/s5_map
fi
EOF
  else
    "${ADB[@]}" shell "run-as $PKG sh -s" <<EOF
set -eu
mkdir -p files
printf '1 %s\n' "\$(date +%s)" > files/bench_sandbox_saves
printf 'hlvr\n' > files/launch_mode
printf '%s\n' "$map_name" > files/s5_map
printf '%s\n' "$S5_ICD" > files/s5_icd
printf '%s\n' "$MSAA" > files/s5_msaa
printf '%s\n' "$ALLOW_LRZ" > files/s2_allow_lrz
printf '%s\n' "$ASYNC_WORKERS" > files/pico_async_workers
printf '%s\n' "$render_pct" > files/render_percent
printf '%s\n' "$sharpen" > files/sharpen_mode
printf '%s\n' "$VR_FDM" > files/s5_fdm
rm -f files/s5_extra_args files/s5_fdm_no_offset \
      files/s5_fdm_a8xx_mode files/s5_fdm_max_tile_dim files/s5_fdm_max_frag_area files/s5_fove_level files/s5_fdm_disable_lrz files/s5_fdm_ignore_zero_offsets \
      files/pico_vk_filter_fdm_offset \
      files/s5_post_fxaa files/s5_wake_lead_ms \
      files/s4_host_metrics.json files/s4_guest.log files/hlvr.log \
      files/test_input_script files/tu_tune_small files/s5_grip_pitch_deg files/m4_* files/*.rgba
if [ "$tune_small" = "1" ]; then
  printf '1\n' > files/tu_tune_small
fi
if [ -n "$GRIP_PITCH_DEG" ]; then
  printf '%s\n' "$GRIP_PITCH_DEG" > files/s5_grip_pitch_deg
fi
EOF
  fi

  if [[ "$do_e2e" == "1" ]]; then
    local script_file="$sub_dir/test_input_script.txt"
    if [[ -n "$CUSTOM_TEST_SCRIPT" && -f "$CUSTOM_TEST_SCRIPT" ]]; then
      cp "$CUSTOM_TEST_SCRIPT" "$script_file"
    else
      generate_controller_e2e_script "$script_file" "$E2E_START_MS"
    fi
    log "[$subname] Installing scripted controller E2E -> files/test_input_script (start=${E2E_START_MS}ms)"
    "${ADB[@]}" shell "run-as $PKG sh -c 'cat > files/test_input_script'" < "$script_file"
  fi

  "${ADB[@]}" logcat -c
  "${ADB[@]}" shell cmd power wakeup >/dev/null 2>&1 || true
  "${ADB[@]}" shell input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true

  local launch_epoch
  launch_epoch=$(date +%s)
  if [[ "$launch_intent" == "launcher" ]]; then
    "${ADB[@]}" shell am start -W -a android.intent.action.MAIN -c android.intent.category.LAUNCHER -n "$ACTIVITY" >/dev/null
  else
    "${ADB[@]}" shell am start -W -n "$ACTIVITY" >/dev/null
  fi

  local max_wait=$((min_elapsed + 180))
  local cur_hz="0"
  local cur_frame="0"
  local host_pid="0"
  local ready="0"
  while true; do
    local now elapsed
    now=$(date +%s)
    elapsed=$((now - launch_epoch))
    if (( elapsed > max_wait )); then
      log "[$subname] WARNING: Timed out waiting for steady state at t=${elapsed}s (hz=$cur_hz, frames=$cur_frame)"
      break
    fi
    local st_line
    st_line=$("${ADB[@]}" shell "
      w=\$(dumpsys power 2>/dev/null | grep -m1 'mWakefulness=' | sed 's/.*=//')
      [ \"\$w\" != 'Awake' ] && cmd power wakeup >/dev/null 2>&1 || true
      hz=\$(run-as $PKG sh -c 'grep -oE \"\[(xrizer|OpenVR-Shim)\] PERF loop_hz=[0-9.]+\" files/hlvr.log 2>/dev/null | tail -n 1 | sed \"s/.*loop_hz=//\"' 2>/dev/null || true)
      gf=\$(run-as $PKG sh -c 'grep -oE \"\\\"guest_frames\\\": [0-9]+\" files/s4_host_metrics.json 2>/dev/null | grep -oE \"[0-9]+\"' 2>/dev/null || true)
      pid=\$(pidof $PKG 2>/dev/null | awk '{print \$1}' || true)
      echo \"\${gf:-0} \${hz:-0} \${pid:-0}\"
    " | tr -d '\r')
    read -r cur_frame cur_hz host_pid <<<"$st_line"
    log "[$subname] t=${elapsed}s guest_frames=${cur_frame} loop_hz=${cur_hz} host_pid=${host_pid}"

    if [[ "$host_pid" == "0" && "$elapsed" -gt 15 ]]; then
      log "[$subname] ERROR: $PKG exited prematurely at t=${elapsed}s!"
      break
    fi
    local hz_ok
    hz_ok=$(python3 -c "print(1 if float('${cur_hz:-0}') > 5.0 else 0)" 2>/dev/null || echo 0)
    if (( elapsed >= min_elapsed && hz_ok == 1 )); then
      ready="1"
      break
    fi
    sleep 4
  done

  "${ADB[@]}" shell dumpsys meminfo > "$sub_dir/meminfo_post_load.txt"
  "${ADB[@]}" shell cat /proc/meminfo > "$sub_dir/proc_meminfo_post_load.txt"
  "${ADB[@]}" shell cat /proc/vmstat > "$sub_dir/proc_vmstat_post_load.txt"

  local win_start_epoch win_start_hlvr_line win_start_host_line win_start_frame
  win_start_epoch=$(date +%s)
  win_start_hlvr_line=$("${ADB[@]}" shell "run-as $PKG sh -c 'wc -l < files/hlvr.log 2>/dev/null || echo 0'" | tr -d ' \r\n')
  win_start_host_line=$("${ADB[@]}" logcat -d -s PicoXRHost:* 2>/dev/null | grep -c "S4_PERF " || true)
  win_start_frame="$cur_frame"

  log "[$subname] Sampling ${duration}s 1 Hz telemetry (hlvr_line=$win_start_hlvr_line host_perf_line=$win_start_host_line)..."
  sample_telemetry_1hz "$duration" "$sub_dir/telemetry.tsv" \
    "$sub_dir/threads_t1.tsv" "$sub_dir/threads_t2.tsv" "$sub_dir/threads_meta.txt"

  local win_end_epoch win_end_hlvr_line win_end_frame
  win_end_epoch=$(date +%s)
  win_end_hlvr_line=$("${ADB[@]}" shell "run-as $PKG sh -c 'wc -l < files/hlvr.log 2>/dev/null || echo 0'" | tr -d ' \r\n')
  win_end_frame=$("${ADB[@]}" shell "run-as $PKG sh -c 'grep -oE \"\\\"guest_frames\\\": [0-9]+\" files/s4_host_metrics.json 2>/dev/null | grep -oE \"[0-9]+\"'" | tr -d ' \r\n')
  win_end_frame="${win_end_frame:-0}"

  "${ADB[@]}" shell dumpsys meminfo > "$sub_dir/meminfo_post_window.txt"
  "${ADB[@]}" shell cat /proc/meminfo > "$sub_dir/proc_meminfo_post_window.txt"
  "${ADB[@]}" shell cat /proc/vmstat > "$sub_dir/proc_vmstat_post_window.txt"

  # Pull raw artifacts BEFORE stopping
  "${ADB[@]}" shell "run-as $PKG cat files/s4_host_metrics.json" > "$sub_dir/s4_host_metrics.json" 2>/dev/null || true
  "${ADB[@]}" shell "run-as $PKG cat files/hlvr.log" > "$sub_dir/hlvr.log" 2>/dev/null || true
  "${ADB[@]}" shell "run-as $PKG cat files/boot_stage.txt" > "$sub_dir/boot_stage.txt" 2>/dev/null || true
  "${ADB[@]}" logcat -d -s PicoXRHost:* PicoHostActivity:* OpenXR:* xrizer:* AudioTrack:* AAudio:* AndroidRuntime:* DEBUG:* > "$sub_dir/s5_logcat.txt" 2>/dev/null || true

  if [[ -n "$CAPTURE_SCREENSHOT" ]]; then
    mkdir -p "$(dirname "$CAPTURE_SCREENSHOT")"
    pico-cli capture screenshot --device "$SERIAL" --spatial --size 2560x1440 --replace --out "$CAPTURE_SCREENSHOT" >/dev/null 2>&1 || true
    log "[$subname] Captured post-window 2560x1440 VR screenshot -> $CAPTURE_SCREENSHOT ($(wc -c < "$CAPTURE_SCREENSHOT" 2>/dev/null | tr -d ' ') bytes)"
  fi

  # Stop app and immediately clear test_input_script so it cannot leak into next run
  "${ADB[@]}" shell am force-stop "$PKG" >/dev/null 2>&1 || true
  "${ADB[@]}" shell "run-as $PKG rm -f files/test_input_script files/tu_tune_small" >/dev/null 2>&1 || true

  # Materialize [HOST_PERF] host.log from S4_PERF for telemetry_recompute.py compatibility
  local win_end_host_line
  win_end_host_line=$(python3 - "$sub_dir/s5_logcat.txt" "$sub_dir/host.log" <<'PY'
import re, sys
from pathlib import Path
src = Path(sys.argv[1]).read_text(errors="replace").splitlines() if Path(sys.argv[1]).exists() else []
out_lines = []
rx = re.compile(
    r"S4_PERF\s+mode=\S+\s+fps=([0-9.]+).*?"
    r"host_added_ms\[p50=([0-9.]+)\s+p99=([0-9.]+).*?\]\s+"
    r"p2s_ms\[p50=([0-9.]+)\s+p99=([0-9.]+)\]\s+guest_ms_p50=([0-9.]+)"
)
for line in src:
    m = rx.search(line)
    if m:
        fps, ha50, ha99, p2s50, p2s99, g50 = m.groups()
        out_lines.append(
            f"[HOST_PERF] host_fps={fps} game_fps={fps} repeated_fps=0.0 dropped=0 | "
            f"eng_render={g50}ms trans_gpu=0.00ms trans_tot={ha50}ms sc_wait=0.00ms "
            f"host_fence=0.00ms host_gpu={ha50}ms xr_end=0.00ms | "
            f"pose_to_submit={p2s50}ms worst={p2s99}ms pose_over_period=0"
        )
Path(sys.argv[2]).write_text("\n".join(out_lines) + ("\n" if out_lines else ""))
print(len(out_lines))
PY
  )

  # Write run_meta.json (compatible with tools/qa/telemetry_recompute.py & tools/qa/analyze_suite.py)
  python3 - "$sub_dir/run_meta.json" "$subname" "$SERIAL" "$PKG" "$phase_tag" "$map_name" \
    "$render_pct" "$MSAA" "$S5_ICD" "$ALLOW_LRZ" "$VR_FDM" "$GRIP_PITCH_DEG" "$sharpen" "$tune_small" "$do_e2e" \
    "$launch_epoch" "$win_start_epoch" "$win_end_epoch" "$duration" "$min_elapsed" \
    "$win_start_frame" "$win_end_frame" "$win_start_hlvr_line" "$win_end_hlvr_line" \
    "$win_start_host_line" "$win_end_host_line" "$ready" <<'PY'
import json, sys
(
    out_p, name, serial, pkg, phase, map_name,
    rp, msaa, icd, allow_lrz, vr_fdm, grip_pitch, sharpen, tune_small, do_e2e,
    l_ep, ws_ep, we_ep, dur, min_el,
    ws_f, we_f, ws_hl, we_hl, ws_ho, we_ho, ready
) = sys.argv[1:]
meta = {
    "run_name": name,
    "device_serial": serial,
    "package": pkg,
    "phase": phase,
    "stack": "s5_wave85_org_plyx_runtime",
    "ready_gate_reached": ready == "1",
    "controller_e2e": do_e2e == "1",
    "bench_sandbox_saves": True,
    "preset": {
        "map": map_name,
        "render_percent": int(rp),
        "quest3_msaa": int(msaa),
        "display_refresh_rate": 72,
        "gpu_driver": f"s5_{icd}",
        "sharpen_mode": sharpen,
        "tu_tune_small": tune_small == "1",
        "s2_allow_lrz": (allow_lrz == "1" and icd != "bundled"),
        "vr_fdm": int(vr_fdm),
        "grip_pitch_deg": grip_pitch if grip_pitch else None,
        "async_pipelines": True,
        "reprojection_mode": "off",
    },
    "timing": {
        "launch_epoch": int(l_ep),
        "window_start_epoch": int(ws_ep),
        "window_end_epoch": int(we_ep),
        "duration_requested_s": int(dur),
        "min_elapsed_gate_s": int(min_el),
    },
    "window_start_frame": int(ws_f),
    "window_end_frame": int(we_f),
    "window_start_hlvr_line": int(ws_hl),
    "window_end_hlvr_line": int(we_hl),
    "window_start_host_line": int(ws_ho),
    "window_end_host_line": int(we_ho),
}
with open(out_p, "w") as f:
    json.dump(meta, f, indent=2)
    f.write("\n")
PY

  # Print quick single-run analysis summary
  python3 "$ANALYZER" --run-dir "$sub_dir" --out-json "$sub_dir/analysis.json" >/dev/null || true
  python3 - "$sub_dir/analysis.json" <<'PY' | tee -a "$LOG_FILE"
import json, sys
d = json.load(open(sys.argv[1]))
print(
    f"  -> [{d['run_name']}] gate={'PASS' if d['strict_72hz_pass'] else 'FAIL'} "
    f"fps_p50={d['delivered_fps_p50']} fps_p1={d.get('delivered_fps_p1')} (min={d['delivered_fps_min']}) "
    f"eng_p50={d['engine_ms_p50']}ms worst_max={d['worst_ms_max']}ms "
    f"p2s={d.get('pose_to_submit_effective_p50_ms')}ms repeat={d.get('repeat_ratio')} "
    f"hlvr_rss_peak_kb={d.get('hlvr_rss_peak_kb')} "
    f"gpu={d['gpu_busy_pct_p50']}% temp_max={d['gpu_temp_max_c']}C cool33={d['cool33_max']} "
    f"mem_min={d['MemAvailable_min_mb']}MiB audio_err={d['audio_active_underruns']}"
)
PY
}

# ---------------------------------------------------------------------------
# Phase 1: App Library, Chinese Loading HUD, Extension & Bindings Verification
# ---------------------------------------------------------------------------
run_phase1() {
  log "=== PHASE 1: App Library, Chinese Boot HUD & Bindings Verification ==="
  local p1_dir="$OUT_DIR/phase1_hud_verify"
  mkdir -p "$p1_dir"

  if [[ "$DRY_RUN" == "1" ]]; then
    log "[DRY-RUN] Would verify App Library, SpatialSystemUI, Chinese HUD, XR_FB_composition_layer_settings, bindings_touch.json"
    return 0
  fi

  local query_out spatial_out
  query_out=$("${ADB[@]}" shell pm query-activities --brief -a android.intent.action.MAIN -c android.intent.category.LAUNCHER 2>/dev/null | tr -d '\r')
  printf '%s\n' "$query_out" > "$p1_dir/pm_query_launcher.txt"

  # Hard-gated on-device PICO OS 6 资源库 (SpatialSystemUI Launchpad) verification
  local launchpad_rc=0
  bash "$ROOT/tools/verify_device_launchpad.sh" \
    --serial "$SERIAL" \
    --pkg "$PKG" \
    --json-out "$p1_dir/device_launchpad_verify.json" | tee -a "$LOG_FILE" || launchpad_rc=$?
  if [[ "$launchpad_rc" -ne 0 ]]; then
    log "FATAL [Phase 1]: verify_device_launchpad.sh failed (rc=$launchpad_rc) — aborting!"
    exit 1
  fi

  # Check SpatialSystemUI indexing of PLyx / Half-Life: Alyx
  spatial_out=$("${ADB[@]}" shell "dumpsys activity service SpatialSystemUI 2>/dev/null | grep -i -E 'alyx|plyx|org.plyx.runtime' || dumpsys package $PKG | grep -i -E 'LAUNCHER|isVrApp|versionCode|versionName|Half-Life: Alyx|PLyx'" | tr -d '\r' || true)
  printf '%s\n' "$spatial_out" > "$p1_dir/spatial_ui_check.txt"
  "${ADB[@]}" shell "dumpsys package $PKG" | tr -d '\r' > "$p1_dir/dumpsys_package.txt"

  # Launch startup via ACTION_MAIN + CATEGORY_LAUNCHER and sample 25s
  run_single_scene "phase1_hud_verify" "startup" "$RENDER_PERCENT" "$SHARPEN_MODE" 25 20 "phase1_hud" 0 0 "launcher"

  # Pull shadowed bindings_touch.json + bindings_touch_single.json and verify neither is a raw symlink
  local is_symlink is_single_symlink
  is_symlink=$("${ADB[@]}" shell "run-as $PKG sh -c '[ -L files/game/hlvr/cfg/bindings_touch.json ] && echo 1 || echo 0'" | tr -d '\r')
  is_single_symlink=$("${ADB[@]}" shell "run-as $PKG sh -c '[ -L files/game/hlvr/cfg/bindings_touch_single.json ] && echo 1 || echo 0'" | tr -d '\r')
  "${ADB[@]}" shell "run-as $PKG cat files/game/hlvr/cfg/bindings_touch.json" > "$p1_dir/bindings_touch.json" 2>/dev/null || true
  "${ADB[@]}" shell "run-as $PKG cat files/game/hlvr/cfg/bindings_touch_single.json" > "$p1_dir/bindings_touch_single.json" 2>/dev/null || true

  python3 - "$p1_dir" "$OUT_DIR/phase1_checks.json" "$PKG" "$is_symlink" "$is_single_symlink" <<'PY'
import json, re, sys
from pathlib import Path

p1_dir = Path(sys.argv[1])
out_json = Path(sys.argv[2])
pkg = sys.argv[3]
is_symlink = sys.argv[4].strip() == "1"
is_single_symlink = sys.argv[5].strip() == "1"

pm_txt = (p1_dir / "pm_query_launcher.txt").read_text(errors="replace")
sp_txt = (p1_dir / "spatial_ui_check.txt").read_text(errors="replace")
lc_txt = (p1_dir / "s5_logcat.txt").read_text(errors="replace") if (p1_dir / "s5_logcat.txt").is_file() else ""
hl_txt = (p1_dir / "hlvr.log").read_text(errors="replace") if (p1_dir / "hlvr.log").is_file() else ""
bt_path = p1_dir / "bindings_touch.json"
bts_path = p1_dir / "bindings_touch_single.json"
lp_path = p1_dir / "device_launchpad_verify.json"
lp_data = json.loads(lp_path.read_text(errors="replace")) if lp_path.is_file() else {}

def extract_togglemenu(path: Path) -> tuple[bool, list[str]]:
    paths: list[str] = []
    if not (path.is_file() and path.stat().st_size > 0):
        return False, paths
    try:
        bt = json.loads(path.read_text(errors="replace"))
        def walk(obj):
            if isinstance(obj, dict):
                txt = json.dumps(obj)
                if "togglemenu" in txt and "path" in obj and isinstance(obj["path"], str):
                    paths.append(obj["path"])
                for v in obj.values():
                    walk(v)
            elif isinstance(obj, list):
                for item in obj:
                    walk(item)
        walk(bt)
        return True, paths
    except Exception:
        return False, paths

bindings_valid_json, togglemenu_paths = extract_togglemenu(bt_path)
bindings_single_valid_json, togglemenu_single_paths = extract_togglemenu(bts_path)

fc_lines = [ln for ln in (hl_txt + "\n" + lc_txt).splitlines() if "Fontconfig error" in ln]
fc_non_benign = [ln for ln in fc_lines if "No writable cache directories" not in ln]

checks = {
    "launcher_activity_listed": f"{pkg}/.PicoHostActivity" in pm_txt,
    "device_launchpad_verified": lp_data.get("status") == "PASS",
    "device_launchpad_page_1based": (lp_data.get("checks") or {}).get("launchpad_page_1based"),
    "device_launchpad_cell_1based": (lp_data.get("checks") or {}).get("cell_1based"),
    "device_launchpad_icon_layers": (lp_data.get("checks") or {}).get("icon_layers"),
    "spatial_ui_or_pkg_indexed": ("Half-Life: Alyx" in sp_txt or "PLyx" in sp_txt or pkg in sp_txt),
    "xr_fb_layer_settings_enabled": "Enabling OpenXR ext: XR_FB_composition_layer_settings" in lc_txt,
    "hud_quad_active": "S4_BOOT_HUD rendered via JNI" in lc_txt,
    "hud_disabled_on_first_frame": "S4_BOOT_HUD disabled on first guest frame" in lc_txt,
    "hud_jni_or_xr_errors": len(re.findall(r"(JNI DETECTED ERROR|hud_swapchain.*fail|XrCompositionLayerQuad.*fail|xrEndFrame.*err)", lc_txt, re.I)),
    "first_guest_frame_logged": "S4_FIRST_GUEST_FRAME" in lc_txt,
    "fontconfig_error_count": len(fc_lines),
    "fontconfig_non_benign_error_count": len(fc_non_benign),
    "fontconfig_benign_cache_allowance_note": "<=2 benign 'No writable cache directories' lines permitted (expected on Android app sandbox)",
    "bindings_touch_shadowed_copy": (not is_symlink) and bindings_valid_json,
    "bindings_touch_single_shadowed_copy": (not is_single_symlink) and bindings_single_valid_json,
    "bindings_togglemenu_paths": sorted(set(togglemenu_paths)),
    "bindings_single_togglemenu_paths": sorted(set(togglemenu_single_paths)),
    "togglemenu_mapped_to_left_menu": (
        any("/user/hand/left/input/menu" in p for p in togglemenu_paths)
        and not any("/user/hand/left/input/y" in p for p in togglemenu_paths)
        and (not bindings_single_valid_json or not any("/user/hand/left/input/y" in p for p in togglemenu_single_paths))
    ),
}
checks["phase1_pass"] = (
    checks["launcher_activity_listed"]
    and checks["device_launchpad_verified"]
    and checks["xr_fb_layer_settings_enabled"]
    and checks["hud_quad_active"]
    and checks["hud_disabled_on_first_frame"]
    and checks["hud_jni_or_xr_errors"] == 0
    and checks["first_guest_frame_logged"]
    and checks["fontconfig_non_benign_error_count"] == 0
    and checks["fontconfig_error_count"] <= 2
    and checks["bindings_touch_shadowed_copy"]
    and checks["bindings_touch_single_shadowed_copy"]
    and checks["togglemenu_mapped_to_left_menu"]
)
out_json.write_text(json.dumps(checks, indent=2, ensure_ascii=False) + "\n")
print("[Phase 1 Checks]", json.dumps(checks, indent=2, ensure_ascii=False))
if not checks["phase1_pass"]:
    sys.stderr.write("FATAL [Phase 1]: phase1_pass is false — failing hard!\n")
    raise SystemExit(1)
PY
}

# ---------------------------------------------------------------------------
# Phase 2: Clarity & Resolution Ladder (50% / 56% / 60% x a1_intro_world + a2_quarantine_entrance)
# ---------------------------------------------------------------------------
run_phase2_ladder() {
  log "=== PHASE 2: Clarity & Resolution Ladder ($LADDER_PERCENTS% @ 2x MSAA, sharpen=$SHARPEN_MODE) ==="
  IFS=',' read -r -a percents <<<"$LADDER_PERCENTS"
  for pct in "${percents[@]}"; do
    pct="${pct// /}"
    run_single_scene "ladder_${pct}pct_a1_intro_world" "a1_intro_world" "$pct" "$SHARPEN_MODE" 60 85 "phase2_ladder" 0 0 "direct"
    run_single_scene "ladder_${pct}pct_a2_quarantine" "a2_quarantine_entrance" "$pct" "$SHARPEN_MODE" 60 35 "phase2_ladder" 0 0 "direct"
  done
  python3 "$ANALYZER" --suite-dir "$OUT_DIR"
}

# ---------------------------------------------------------------------------
# Phase 3: 4-Scene Comprehensive Automated Benchmark + Scripted Controller E2E
# ---------------------------------------------------------------------------
run_phase3_suite() {
  log "=== PHASE 3: 4-Scene Benchmark + Scripted Controller E2E (render=${RENDER_PERCENT}% sharpen=${SHARPEN_MODE} tune_small=${TU_TUNE_SMALL}) ==="
  run_single_scene "s5_w4_1_startup_30s" "startup" "$RENDER_PERCENT" "$SHARPEN_MODE" 30 25 "phase3_suite" 0 "$TU_TUNE_SMALL" "launcher"
  run_single_scene "s5_w4_2_a1_intro_world_60s" "a1_intro_world" "$RENDER_PERCENT" "$SHARPEN_MODE" 60 85 "phase3_suite" 0 "$TU_TUNE_SMALL" "direct"
  run_single_scene "s5_w4_3_a1_intro_world_2_e2e_60s" "a1_intro_world_2" "$RENDER_PERCENT" "$SHARPEN_MODE" 60 35 "phase3_suite" 1 "$TU_TUNE_SMALL" "direct"
  run_single_scene "s5_w4_4_a2_quarantine_soak_120s" "a2_quarantine_entrance" "$RENDER_PERCENT" "$SHARPEN_MODE" 120 35 "phase3_suite" 0 "$TU_TUNE_SMALL" "direct"
  python3 "$ANALYZER" --suite-dir "$OUT_DIR"
}

# ---------------------------------------------------------------------------
# Main Entrypoint
# ---------------------------------------------------------------------------
main() {
  log "Starting tools/qa/run_alyx_full_suite.sh (mode=$MODE serial=$SERIAL pkg=$PKG ext_save=$EXT_SAVE_DIR out=$OUT_DIR dry_run=$DRY_RUN)"
  if [[ "$DRY_RUN" == "0" ]]; then
    "${ADB[@]}" get-state >/dev/null
    assert_not_playing
    ensure_save_backup
    enable_sandbox_saves
    enable_awake_for_bench
    if [[ -n "$APK_PATH" ]]; then
      install_apk_and_grant "$APK_PATH"
    fi
  fi

  case "$MODE" in
    phase1)
      run_phase1
      ;;
    ladder)
      run_phase2_ladder
      ;;
    suite)
      run_phase3_suite
      ;;
    single)
      local rn="${RUN_NAME:-single_${MAP_NAME}_${RENDER_PERCENT}pct}"
      local me="$MIN_ELAPSED"
      if [[ -z "$me" ]]; then
        if [[ "$MAP_NAME" == "a1_intro_world" ]]; then me=85
        elif [[ "$MAP_NAME" == "startup" ]]; then me=25
        else me=35
        fi
      fi
      local pt="${PHASE_TAG:-single}"
      run_single_scene "$rn" "$MAP_NAME" "$RENDER_PERCENT" "$SHARPEN_MODE" "$DURATION" "$me" "$pt" "$CONTROLLER_E2E" "$TU_TUNE_SMALL" "direct"
      python3 "$ANALYZER" --suite-dir "$OUT_DIR"
      ;;
    all)
      run_phase1
      run_phase2_ladder
      # Auto-pick winning render_percent from Phase 2 if available
      local win_pct
      win_pct=$(python3 - "$OUT_DIR/suite_summary.json" "$RENDER_PERCENT" <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1]))
    w = d.get("winning_preset") or {}
    print(w.get("winning_render_percent", sys.argv[2]))
except Exception:
    print(sys.argv[2])
PY
      )
      RENDER_PERCENT="$win_pct"
      log "Phase 2 selected winning render_percent=$RENDER_PERCENT%"
      run_phase3_suite
      ;;
    *)
      log "FATAL: Unknown --mode '$MODE' (expected phase1|ladder|suite|single|all)"
      exit 2
      ;;
  esac

  if [[ "$DRY_RUN" == "0" ]]; then
    verify_saves_and_hygiene "normal_exit"
  fi
  log "Done (mode=$MODE)."
}

main
