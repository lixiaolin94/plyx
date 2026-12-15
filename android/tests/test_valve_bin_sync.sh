#!/bin/sh
# =============================================================================
# android/tests/test_valve_bin_sync.sh — Offline POSIX sh unit test suite for
# plyx_sync_external_valve_bins() in android/scripts/run_plyx.sh.
#
# Verifies:
#   1. Fresh sync copies non-zero binaries and sets executable permissions (0755)
#   2. 0-byte collapsed symlink placeholders are skipped
#   3. SONAME symlinks are created (from valve_symlinks.json & built-in fallback),
#      only when target exists
#   4. Duplicate unversioned FFmpeg copies are deduplicated into symlinks
#   5. Stamp cache hit on 2nd run performs 0 recopy (inode preserved)
#   6. Source file modification invalidates stamp and re-syncs destination
#   7. Missing depot binaries exit cleanly with bilingual/ERR boot stage
#   8. Self-healing: deleting or 0-byte-truncating a non-anchor private .so triggers re-sync
#   9. Atomic directory swap purges stale legacy files and leftover .new/.old dirs
#  10. Non-anchor external binary modification invalidates cache even when anchors & count match
#  11. Failed sync under `if !` (set -e disabled) returns 15, preserves live bins, no stamp written
# =============================================================================
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RUN_SCRIPT="$SCRIPT_DIR/../scripts/run_plyx.sh"

TMP_ROOT="$(mktemp -d)"
cleanup() {
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

fail() {
    echo "[test_valve_bin_sync] FAIL: $1" >&2
    exit 1
}

assert_eq() {
    if [ "$1" != "$2" ]; then
        fail "$3 (expected='$2', got='$1')"
    fi
}

file_inode() {
    stat -c '%i' "$1" 2>/dev/null || stat -f '%i' "$1" 2>/dev/null
}

# Source production functions directly from run_plyx.sh
PICO_FILES_DIR="$TMP_ROOT/init_files"
PICO_EXT_GAME_DIR="$TMP_ROOT/init_ext/PLyx/game"
PLYX_SOURCE_ONLY=1
# shellcheck source=../scripts/run_plyx.sh
. "$RUN_SCRIPT"

# ---------------------------------------------------------------------------
# Case 1..4: Fresh sync, 0-byte placeholder skip, FFmpeg dedup, SONAME symlinks
# ---------------------------------------------------------------------------
echo "=== [1-4] Fresh sync + 0-byte skip + FFmpeg dedup + SONAME symlinks ==="
CASE1="$TMP_ROOT/case1"
FILES1="$CASE1/files"
GAME1="$FILES1/game"
RT1="$FILES1/guest_runtime"
EXT1="$CASE1/sdcard/PLyx/game"
mkdir -p "$EXT1/bin/linuxsteamrtarm64" "$EXT1/hlvr/bin/linuxsteamrtarm64" "$RT1"

printf '#!/bin/sh\necho hlvr_v1\n' > "$EXT1/bin/linuxsteamrtarm64/hlvr"
printf 'ENGINE2_V1_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libengine2.so"
printf 'OPENVR_V1_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libopenvr_api.so"
printf 'SDL2_V1_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libSDL2.so"
printf 'FONTCONFIG_REAL_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libfontconfig.so.1.14.0"
# 0-byte collapsed symlink placeholder (must be skipped & replaced with symlink)
: > "$EXT1/bin/linuxsteamrtarm64/libfontconfig.so"
# Duplicate unversioned FFmpeg copy alongside versioned sibling (must be deduped to symlink)
printf 'AVCODEC_REAL_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libavcodec.so.58.91.100"
printf 'AVCODEC_REAL_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libavcodec.so"
printf 'SWSCALE_REAL_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libswscale.so.5.7.100"
printf 'SWSCALE_REAL_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libswscale.so"
# Game hlvr/bin/linuxsteamrtarm64/
printf 'CLIENT_V1_PAYLOAD\n' > "$EXT1/hlvr/bin/linuxsteamrtarm64/libclient.so"
printf 'SERVER_V1_PAYLOAD\n' > "$EXT1/hlvr/bin/linuxsteamrtarm64/libserver.so"

# Provide valve_symlinks.json in guest_runtime (matching package_guest_runtime.py)
cat > "$RT1/valve_symlinks.json" <<'JSON'
{
  "game/bin/linuxsteamrtarm64/libavcodec.so": "libavcodec.so.58.91.100",
  "game/bin/linuxsteamrtarm64/libavcodec.so.58": "libavcodec.so.58.91.100",
  "game/bin/linuxsteamrtarm64/libfontconfig.so": "libfontconfig.so.1.14.0",
  "game/bin/linuxsteamrtarm64/libfontconfig.so.1": "libfontconfig.so.1.14.0",
  "game/bin/linuxsteamrtarm64/libharfbuzz-icu.so": "libharfbuzz-icu.so.0.61010.0",
  "game/bin/linuxsteamrtarm64/libSDL2-2.0.so.0": "libSDL2.so",
  "game/bin/linuxsteamrtarm64/libswscale.so": "libswscale.so.5.7.100",
  "game/bin/linuxsteamrtarm64/libswscale.so.5": "libswscale.so.5.7.100"
}
JSON

OUT1="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT1"

BIN1="$GAME1/bin/linuxsteamrtarm64"
HBIN1="$GAME1/hlvr/bin/linuxsteamrtarm64"

[ -f "$BIN1/hlvr" ] && [ -x "$BIN1/hlvr" ] || fail "(1) hlvr missing or not executable"
[ -f "$BIN1/libengine2.so" ] && [ -x "$BIN1/libengine2.so" ] || fail "(1) libengine2.so missing or not 0755"
[ -f "$HBIN1/libclient.so" ] && [ -x "$HBIN1/libclient.so" ] || fail "(1) libclient.so missing or not 0755"
[ -f "$HBIN1/libserver.so" ] && [ -x "$HBIN1/libserver.so" ] || fail "(1) libserver.so missing or not 0755"
assert_eq "$(cat "$BIN1/libengine2.so")" "ENGINE2_V1_PAYLOAD" "(1) libengine2.so content mismatch"

# 0-byte placeholder skipped & replaced with symlink
[ -L "$BIN1/libfontconfig.so" ] || fail "(2) libfontconfig.so must be a symlink (0-byte placeholder skipped)"
assert_eq "$(readlink "$BIN1/libfontconfig.so")" "libfontconfig.so.1.14.0" "(2) libfontconfig.so symlink target"
[ -L "$BIN1/libfontconfig.so.1" ] || fail "(3) libfontconfig.so.1 symlink missing"
[ -L "$BIN1/libSDL2-2.0.so.0" ] || fail "(3) libSDL2-2.0.so.0 symlink missing"
assert_eq "$(readlink "$BIN1/libSDL2-2.0.so.0")" "libSDL2.so" "(3) libSDL2-2.0.so.0 symlink target"
# Non-existent target must NOT get a dangling symlink
[ ! -e "$BIN1/libharfbuzz-icu.so" ] && [ ! -L "$BIN1/libharfbuzz-icu.so" ] || fail "(3) dangling symlink created for missing target"

# FFmpeg dedup: unversioned libavcodec.so & libswscale.so must be symlinks, not full copies
[ -L "$BIN1/libavcodec.so" ] || fail "(4) libavcodec.so must be deduped to a symlink"
assert_eq "$(readlink "$BIN1/libavcodec.so")" "libavcodec.so.58.91.100" "(4) libavcodec.so target"
[ -L "$BIN1/libavcodec.so.58" ] || fail "(4) libavcodec.so.58 symlink missing"
[ -L "$BIN1/libswscale.so" ] || fail "(4) libswscale.so must be deduped to a symlink"
assert_eq "$(readlink "$BIN1/libswscale.so")" "libswscale.so.5.7.100" "(4) libswscale.so target"
[ -f "$GAME1/.valve_bin_sync_stamp" ] || fail "(1) .valve_bin_sync_stamp not created"
echo "[PASS] (1-4) fresh sync, 0-byte skip, FFmpeg dedup, and SONAME symlinks verified"

# ---------------------------------------------------------------------------
# Case 5: Stamp cache hit on 2nd run (0 recopy)
# ---------------------------------------------------------------------------
echo "=== [5] Stamp cache hit on 2nd run (0 recopy) ==="
INO_BEFORE="$(file_inode "$BIN1/libengine2.so")"
OUT2="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT2"
INO_AFTER="$(file_inode "$BIN1/libengine2.so")"
assert_eq "$INO_AFTER" "$INO_BEFORE" "(5) libengine2.so inode changed on cache hit (recopied!)"
case "$OUT2" in
    *"cached (0 recopy"*) ;;
    *) fail "(5) expected cache hit log, got: $OUT2" ;;
esac
echo "[PASS] (5) 2nd run hit cache with 0 recopy (inode=$INO_AFTER preserved)"

# ---------------------------------------------------------------------------
# Case 6: Re-sync when source file changes + fallback symlink table (no json)
# ---------------------------------------------------------------------------
echo "=== [6] Re-sync when source file changes (and fallback without valve_symlinks.json) ==="
rm -f "$RT1/valve_symlinks.json"
printf 'ENGINE2_V2_UPDATED_LONGER_PAYLOAD\n' > "$EXT1/bin/linuxsteamrtarm64/libengine2.so"
OUT3="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT3"
assert_eq "$(cat "$BIN1/libengine2.so")" "ENGINE2_V2_UPDATED_LONGER_PAYLOAD" "(6) updated libengine2.so not synced"
[ -L "$BIN1/libSDL2-2.0.so.0" ] || fail "(6) fallback symlink table did not create libSDL2-2.0.so.0"
case "$OUT3" in
    *"Synced "*) ;;
    *) fail "(6) expected fresh sync log after source change, got: $OUT3" ;;
esac
echo "[PASS] (6) source change invalidated stamp and re-synced cleanly (fallback symlinks OK)"

# ---------------------------------------------------------------------------
# Case 7: Missing depot binaries exit cleanly with ERR boot stage
# ---------------------------------------------------------------------------
echo "=== [7] Missing depot binaries exit cleanly with ERR boot stage ==="
CASE7="$TMP_ROOT/case7"
FILES7="$CASE7/files"
GAME7="$FILES7/game"
RT7="$FILES7/guest_runtime"
EXT7="$CASE7/sdcard/PLyx/game"
mkdir -p "$EXT7/bin/linuxsteamrtarm64" "$EXT7/hlvr/bin/linuxsteamrtarm64" "$RT7" "$FILES7"
# Missing hlvr executable!
printf 'ENGINE2_ONLY\n' > "$EXT7/bin/linuxsteamrtarm64/libengine2.so"
printf 'CLIENT_ONLY\n' > "$EXT7/hlvr/bin/linuxsteamrtarm64/libclient.so"

set +e
ERR7="$(plyx_sync_external_valve_bins "$FILES7" "$GAME7" "$EXT7" "$RT7" 2>&1)"
RC7=$?
set -e
[ "$RC7" -ne 0 ] || fail "(7) expected non-zero exit when hlvr is missing"
[ -f "$FILES7/boot_stage.txt" ] || fail "(7) boot_stage.txt was not written"
STAGE7="$(tr -d '\r\n' < "$FILES7/boot_stage.txt")"
assert_eq "$STAGE7" "ERR:MISSING_ARM64_BINARIES" "(7) unexpected boot_stage.txt"
echo "[PASS] (7) missing depot exited rc=$RC7 with boot_stage='$STAGE7'"

# ---------------------------------------------------------------------------
# Case 8: Self-healing when private non-anchor .so is deleted or 0-byte truncated
# ---------------------------------------------------------------------------
echo "=== [8] Self-healing on private non-anchor .so deletion & 0-byte truncation ==="
cat > "$RT1/valve_symlinks.json" <<'JSON'
{
  "game/bin/linuxsteamrtarm64/libavcodec.so": "libavcodec.so.58.91.100",
  "game/bin/linuxsteamrtarm64/libavcodec.so.58": "libavcodec.so.58.91.100",
  "game/bin/linuxsteamrtarm64/libfontconfig.so": "libfontconfig.so.1.14.0",
  "game/bin/linuxsteamrtarm64/libfontconfig.so.1": "libfontconfig.so.1.14.0",
  "game/bin/linuxsteamrtarm64/libSDL2-2.0.so.0": "libSDL2.so",
  "game/bin/linuxsteamrtarm64/libswscale.so": "libswscale.so.5.7.100",
  "game/bin/linuxsteamrtarm64/libswscale.so.5": "libswscale.so.5.7.100"
}
JSON
plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1" >/dev/null
rm -f "$BIN1/libopenvr_api.so"
OUT8A="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT8A"
[ -s "$BIN1/libopenvr_api.so" ] || fail "(8a) deleted libopenvr_api.so was not self-healed"
case "$OUT8A" in
    *"Synced "*) ;;
    *) fail "(8a) expected re-sync after private deletion, got: $OUT8A" ;;
esac
: > "$BIN1/libopenvr_api.so"
OUT8B="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT8B"
assert_eq "$(cat "$BIN1/libopenvr_api.so")" "OPENVR_V1_PAYLOAD" "(8b) 0-byte truncated libopenvr_api.so was not self-healed"
case "$OUT8B" in
    *"Synced "*) ;;
    *) fail "(8b) expected re-sync after 0-byte truncation, got: $OUT8B" ;;
esac
echo "[PASS] (8) private deletion and 0-byte truncation both self-healed automatically"

# ---------------------------------------------------------------------------
# Case 9: Stale legacy files & leftover interrupted staging dirs purged by atomic swap
# ---------------------------------------------------------------------------
echo "=== [9] Atomic directory swap purges stale legacy files and leftover .new/.old dirs ==="
printf 'STALE_OLD_APK_LIB\n' > "$BIN1/libstale_legacy_valve_zip.so"
printf 'LEFT_OVER_TMP\n' > "$BIN1/libengine2.so.tmp.99999"
mkdir -p "$GAME1/bin.new.88888" "$GAME1/hlvr/bin.old.77777"
printf 'JUNK\n' > "$GAME1/bin.new.88888/junk"
rm -f "$GAME1/.valve_bin_sync_stamp"
OUT9="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT9"
[ ! -e "$BIN1/libstale_legacy_valve_zip.so" ] || fail "(9) stale legacy library survived atomic directory swap"
[ ! -e "$BIN1/libengine2.so.tmp.99999" ] || fail "(9) leftover .tmp.* file survived atomic directory swap"
[ ! -e "$GAME1/bin.new.88888" ] || fail "(9) leftover bin.new.* dir not cleaned"
[ ! -e "$GAME1/hlvr/bin.old.77777" ] || fail "(9) leftover hlvr/bin.old.* dir not cleaned"
echo "[PASS] (9) stale legacy files and interrupted staging dirs purged cleanly"

# ---------------------------------------------------------------------------
# Case 10: Non-anchor external update invalidates cache (anchors & file count unchanged)
# ---------------------------------------------------------------------------
echo "=== [10] Non-anchor external file update invalidates cache ==="
printf 'OPENVR_V2_UPDATED_PAYLOAD_LONGER\n' > "$EXT1/bin/linuxsteamrtarm64/libopenvr_api.so"
OUT10="$(plyx_sync_external_valve_bins "$FILES1" "$GAME1" "$EXT1" "$RT1")"
echo "$OUT10"
assert_eq "$(cat "$BIN1/libopenvr_api.so")" "OPENVR_V2_UPDATED_PAYLOAD_LONGER" "(10) non-anchor update not synced"
case "$OUT10" in
    *"Synced "*) ;;
    *) fail "(10) expected re-sync on non-anchor external update, got: $OUT10" ;;
esac
echo "[PASS] (10) non-anchor external file update invalidated cache and synced cleanly"

# ---------------------------------------------------------------------------
# Case 11: Sync failure inside 'if !' (set -e disabled) returns 15 without writing stamp
# ---------------------------------------------------------------------------
echo "=== [11] Sync failure under 'if !' returns 15 with distinct ERR stage and no stamp ==="
CASE11="$TMP_ROOT/case11"
FILES11="$CASE11/files"
GAME11="$FILES11/game"
RT11="$FILES11/guest_runtime"
EXT11="$CASE11/sdcard/PLyx/game"
mkdir -p "$EXT11/bin/linuxsteamrtarm64" "$EXT11/hlvr/bin/linuxsteamrtarm64" "$RT11" "$FILES11" "$GAME11/hlvr"
printf '#!/bin/sh\necho hlvr\n' > "$EXT11/bin/linuxsteamrtarm64/hlvr"
printf 'ENG\n' > "$EXT11/bin/linuxsteamrtarm64/libengine2.so"
printf 'CLI\n' > "$EXT11/hlvr/bin/linuxsteamrtarm64/libclient.so"
printf 'UNREADABLE\n' > "$EXT11/bin/linuxsteamrtarm64/libbroken.so"
chmod 000 "$EXT11/bin/linuxsteamrtarm64/libbroken.so"

RC11=0
if ! plyx_sync_external_valve_bins "$FILES11" "$GAME11" "$EXT11" "$RT11" >/dev/null 2>&1; then
    RC11=15
fi
set +e
plyx_sync_external_valve_bins "$FILES11" "$GAME11" "$EXT11" "$RT11" >/dev/null 2>&1
EXACT_RC11=$?
set -e
chmod 644 "$EXT11/bin/linuxsteamrtarm64/libbroken.so" 2>/dev/null || true

assert_eq "$RC11" "15" "(11) expected failure inside if !"
assert_eq "$EXACT_RC11" "15" "(11) expected exact return code 15 on copy failure"
[ ! -e "$GAME11/.valve_bin_sync_stamp" ] || fail "(11) stamp was written despite failed sync!"
[ ! -e "$GAME11/.valve_bin_sync.lock" ] || fail "(11) sync lock leaked after failure!"
STAGE11="$(tr -d '\r\n' < "$FILES11/boot_stage.txt")"
case "$STAGE11" in
    "ERR:SYNC_FAILED"*) ;;
    *) fail "(11) unexpected boot_stage on sync failure: $STAGE11" ;;
esac
echo "[PASS] (11) failed sync returned rc=$EXACT_RC11, wrote no stamp, released lock, boot_stage='$STAGE11'"

# ---------------------------------------------------------------------------
# Cases 12..16: Preflight validation (permission vs missing dir vs incomplete VPK)
# ---------------------------------------------------------------------------
echo "=== [12] Preflight: storage_perm=0 + unreadable game dir -> rc=16 ERR:NO_STORAGE_PERMISSION ==="
CASE12="$TMP_ROOT/case12"
mkdir -p "$CASE12/files"
printf '0\n' > "$CASE12/files/storage_perm"
set +e
plyx_preflight_check_assets "$CASE12/files" "$CASE12/nonexistent/game" >/dev/null 2>&1
RC12=$?
set -e
assert_eq "$RC12" "16" "(12) expected rc=16 for missing storage permission"
assert_eq "$(tr -d '\r\n' < "$CASE12/files/boot_stage.txt")" "ERR:NO_STORAGE_PERMISSION" "(12) unexpected boot_stage"
echo "[PASS] (12) storage_perm=0 produced rc=16 ERR:NO_STORAGE_PERMISSION"

echo "=== [13] Preflight: storage_perm=0 but readable assets -> no false block ==="
CASE13="$TMP_ROOT/case13"
mkdir -p "$CASE13/files" "$CASE13/game/core" "$CASE13/game/hlvr"
printf '0\n' > "$CASE13/files/storage_perm"
printf 'CORE_GI\n' > "$CASE13/game/core/gameinfo.gi"
printf 'HLVR_GI\n' > "$CASE13/game/hlvr/gameinfo.gi"
printf 'VPK_DIR\n' > "$CASE13/game/hlvr/pak01_dir.vpk"
plyx_preflight_check_assets "$CASE13/files" "$CASE13/game"
echo "[PASS] (13) readable assets passed without false permission block"

echo "=== [14] Preflight: storage_perm=1 + missing game dir -> rc=10 ERR:MISSING_GAME_DIR ==="
CASE14="$TMP_ROOT/case14"
mkdir -p "$CASE14/files"
printf '1\n' > "$CASE14/files/storage_perm"
set +e
plyx_preflight_check_assets "$CASE14/files" "$CASE14/missing_game" >/dev/null 2>&1
RC14=$?
set -e
assert_eq "$RC14" "10" "(14) expected rc=10 for missing game dir"
assert_eq "$(tr -d '\r\n' < "$CASE14/files/boot_stage.txt")" "ERR:MISSING_GAME_DIR" "(14) unexpected boot_stage"
echo "[PASS] (14) missing game dir produced rc=10 ERR:MISSING_GAME_DIR"

echo "=== [15] Preflight: dirs present but missing pak01_dir.vpk -> rc=12 ERR:INCOMPLETE_GAME_ASSETS ==="
CASE15="$TMP_ROOT/case15"
mkdir -p "$CASE15/files" "$CASE15/game/core" "$CASE15/game/hlvr"
printf '1\n' > "$CASE15/files/storage_perm"
printf 'CORE_GI\n' > "$CASE15/game/core/gameinfo.gi"
printf 'HLVR_GI\n' > "$CASE15/game/hlvr/gameinfo.gi"
set +e
plyx_preflight_check_assets "$CASE15/files" "$CASE15/game" >/dev/null 2>&1
RC15=$?
set -e
assert_eq "$RC15" "12" "(15) expected rc=12 for incomplete Depot 546561 assets"
assert_eq "$(tr -d '\r\n' < "$CASE15/files/boot_stage.txt")" "ERR:INCOMPLETE_GAME_ASSETS" "(15) unexpected boot_stage"
echo "[PASS] (15) missing pak01_dir.vpk produced rc=12 ERR:INCOMPLETE_GAME_ASSETS"

echo "=== [16] Preflight: complete Depot 546561 assets -> rc=0 ==="
printf 'VPK_DIR\n' > "$CASE15/game/hlvr/pak01_dir.vpk"
plyx_preflight_check_assets "$CASE15/files" "$CASE15/game"
echo "[PASS] (16) complete Depot 546561 assets passed preflight"

echo "=== ALL 16 PLyx PREFLIGHT & VALVE BINARY SYNC TESTS PASSED ==="
