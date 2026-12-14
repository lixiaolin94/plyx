#!/bin/sh
# =============================================================================
# android/tests/test_save_migration.sh — Offline POSIX sh unit test suite for
# PLyx atomic SHA-256-verified save migration, 30-minute benchmark sandbox TTL,
# and /sdcard/PLyx/game/hlvr/save symlink preservation.
# =============================================================================
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
RUN_SCRIPT="$SCRIPT_DIR/../scripts/run_plyx.sh"

TMP_ROOT="$(mktemp -d)"
cleanup() {
    # Ensure read-only test dirs can be removed cleanly
    chmod -R u+w "$TMP_ROOT" 2>/dev/null || true
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

fail() {
    echo "[test_save_migration] FAIL: $1" >&2
    exit 1
}

assert_eq() {
    if [ "$1" != "$2" ]; then
        fail "$3 (expected='$2', got='$1')"
    fi
}

# Source production functions directly from run_plyx.sh
PICO_FILES_DIR="$TMP_ROOT/init_files"
PICO_EXT_GAME_DIR="$TMP_ROOT/init_ext/PLyx/game"
PLYX_SOURCE_ONLY=1
# shellcheck source=../scripts/run_plyx.sh
. "$RUN_SCRIPT"

# ---------------------------------------------------------------------------
# Case (a): Newer private save wins + older shared backed up as .pre-migrate-*
# ---------------------------------------------------------------------------
echo "=== [a] Newer private save wins + older shared backed up ==="
CASE_A="$TMP_ROOT/case_a"
FILES_DIR="$CASE_A/files"
GAME_DIR="$FILES_DIR/game"
EXT_GAME_DIR="$CASE_A/sdcard/PLyx/game"
mkdir -p "$GAME_DIR/hlvr/save" "$EXT_GAME_DIR/hlvr/save" "$FILES_DIR/tmp"

printf 'OLD_SHARED_SAVE_CONTENT_A\n' > "$EXT_GAME_DIR/hlvr/save/autosave.sav"
touch -t 202601010100 "$EXT_GAME_DIR/hlvr/save/autosave.sav"

printf 'NEW_PRIVATE_SAVE_CONTENT_A\n' > "$GAME_DIR/hlvr/save/autosave.sav"
touch -t 202601010200 "$GAME_DIR/hlvr/save/autosave.sav"
printf 'PRIVATE_ONLY_SAVE_A\n' > "$GAME_DIR/hlvr/save/quick.sav"

plyx_configure_save_link "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR"

[ -L "$GAME_DIR/hlvr/save" ] || fail "(a) save path is not a symlink"
assert_eq "$(cat "$EXT_GAME_DIR/hlvr/save/autosave.sav")" "NEW_PRIVATE_SAVE_CONTENT_A" "(a) newer private save must win"
assert_eq "$(cat "$EXT_GAME_DIR/hlvr/save/quick.sav")" "PRIVATE_ONLY_SAVE_A" "(a) private-only save must be copied"
BAK_A="$(find "$EXT_GAME_DIR/hlvr/save" -maxdepth 1 -name 'autosave.sav.pre-migrate-*' | head -n 1)"
[ -n "$BAK_A" ] && [ -f "$BAK_A" ] || fail "(a) older shared save was not backed up as .pre-migrate-*"
assert_eq "$(cat "$BAK_A")" "OLD_SHARED_SAVE_CONTENT_A" "(a) backup content mismatch"
# Verify staged migrated dir was cleaned up
LEFT_A="$(find "$GAME_DIR/hlvr" -maxdepth 1 -name 'save.migrated.*' | head -n 1)"
[ -z "$LEFT_A" ] || fail "(a) leftover migrated dir $LEFT_A"
echo "[PASS] (a) newer private save won, older shared backed up at $(basename "$BAK_A")"

# ---------------------------------------------------------------------------
# Case (b): Newer shared save wins + older private backed up as .pre-migrate-*
# ---------------------------------------------------------------------------
echo "=== [b] Newer shared save wins + older private backed up ==="
CASE_B="$TMP_ROOT/case_b"
FILES_DIR="$CASE_B/files"
GAME_DIR="$FILES_DIR/game"
EXT_GAME_DIR="$CASE_B/sdcard/PLyx/game"
mkdir -p "$GAME_DIR/hlvr/save" "$EXT_GAME_DIR/hlvr/save" "$FILES_DIR/tmp"

printf 'OLD_PRIVATE_SAVE_CONTENT_B\n' > "$GAME_DIR/hlvr/save/autosave.sav"
touch -t 202601010100 "$GAME_DIR/hlvr/save/autosave.sav"

printf 'NEW_SHARED_SAVE_CONTENT_B\n' > "$EXT_GAME_DIR/hlvr/save/autosave.sav"
touch -t 202601010200 "$EXT_GAME_DIR/hlvr/save/autosave.sav"

plyx_configure_save_link "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR"

[ -L "$GAME_DIR/hlvr/save" ] || fail "(b) save path is not a symlink"
assert_eq "$(cat "$EXT_GAME_DIR/hlvr/save/autosave.sav")" "NEW_SHARED_SAVE_CONTENT_B" "(b) newer shared save must stay intact"
BAK_B="$(find "$EXT_GAME_DIR/hlvr/save" -maxdepth 1 -name 'autosave.sav.pre-migrate-*' | head -n 1)"
[ -n "$BAK_B" ] && [ -f "$BAK_B" ] || fail "(b) older private save was not backed up as .pre-migrate-*"
assert_eq "$(cat "$BAK_B")" "OLD_PRIVATE_SAVE_CONTENT_B" "(b) older private backup content mismatch"
echo "[PASS] (b) newer shared save preserved, older private backed up at $(basename "$BAK_B")"

# ---------------------------------------------------------------------------
# Case (c): Unwritable / read-only target aborts cleanly with 0 files lost
# ---------------------------------------------------------------------------
echo "=== [c] Unwritable target aborts cleanly with 0 files lost ==="
CASE_C="$TMP_ROOT/case_c"
FILES_DIR="$CASE_C/files"
GAME_DIR="$FILES_DIR/game"
EXT_GAME_DIR="$CASE_C/sdcard/PLyx/game"
mkdir -p "$GAME_DIR/hlvr/save" "$EXT_GAME_DIR/hlvr/save" "$FILES_DIR/tmp"

printf 'CRITICAL_SAVE_1\n' > "$GAME_DIR/hlvr/save/slot1.sav"
printf 'CRITICAL_SAVE_2\n' > "$GAME_DIR/hlvr/save/slot2.sav"
chmod 555 "$EXT_GAME_DIR/hlvr/save"

set +e
ERR_OUT="$(plyx_configure_save_link "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR" 2>&1)"
RC_C=$?
set -e
chmod 755 "$EXT_GAME_DIR/hlvr/save"

[ "$RC_C" -ne 0 ] || fail "(c) expected non-zero exit when target save dir is read-only"
[ -d "$GAME_DIR/hlvr/save" ] && [ ! -L "$GAME_DIR/hlvr/save" ] || fail "(c) private save dir must remain intact as real dir"
assert_eq "$(cat "$GAME_DIR/hlvr/save/slot1.sav")" "CRITICAL_SAVE_1" "(c) slot1.sav lost or altered"
assert_eq "$(cat "$GAME_DIR/hlvr/save/slot2.sav")" "CRITICAL_SAVE_2" "(c) slot2.sav lost or altered"
case "$ERR_OUT" in
    *"存档迁移校验失败，已保留原私有存档目录未删除"*) ;;
    *) fail "(c) missing Chinese abort error log: $ERR_OUT" ;;
esac
echo "[PASS] (c) unwritable target aborted (rc=$RC_C) with 0 private files lost"

# ---------------------------------------------------------------------------
# Case (d): Expired bench_sandbox_saves (epoch = now - 3600) auto-reverts
# ---------------------------------------------------------------------------
echo "=== [d] Expired bench_sandbox_saves (>30m TTL) auto-reverts to shared ==="
CASE_D="$TMP_ROOT/case_d"
FILES_DIR="$CASE_D/files"
GAME_DIR="$FILES_DIR/game"
EXT_GAME_DIR="$CASE_D/sdcard/PLyx/game"
mkdir -p "$GAME_DIR/hlvr" "$EXT_GAME_DIR/hlvr/save" "$FILES_DIR/tmp"
printf 'LIVE_SAVE_D\n' > "$EXT_GAME_DIR/hlvr/save/live.sav"

NOW_EPOCH="$(date +%s)"
EXPIRED_EPOCH=$((NOW_EPOCH - 3600))
printf '1 %s\n' "$EXPIRED_EPOCH" > "$FILES_DIR/bench_sandbox_saves"

OUT_D="$(plyx_configure_save_link "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR" 2>&1)"
[ ! -e "$FILES_DIR/bench_sandbox_saves" ] || fail "(d) expired bench_sandbox_saves flag was not removed"
[ -L "$GAME_DIR/hlvr/save" ] || fail "(d) save link missing after sandbox expiry"
TARGET_D="$(readlink "$GAME_DIR/hlvr/save")"
assert_eq "$TARGET_D" "$EXT_GAME_DIR/hlvr/save" "(d) save link did not revert to shared save dir"
case "$OUT_D" in
    *"检测到超时沙盒标记(>30分钟)，已自动清除并恢复共享存档"*) ;;
    *) fail "(d) missing Chinese sandbox expiry warning log: $OUT_D" ;;
esac

# Bonus sub-check: fresh sandbox flag (now - 60s) remains active
FRESH_EPOCH=$((NOW_EPOCH - 60))
printf '1 %s\n' "$FRESH_EPOCH" > "$FILES_DIR/bench_sandbox_saves"
plyx_configure_save_link "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR" >/dev/null
[ -f "$FILES_DIR/bench_sandbox_saves" ] || fail "(d-fresh) non-expired sandbox flag was wrongly deleted"
TARGET_D2="$(readlink "$GAME_DIR/hlvr/save")"
assert_eq "$TARGET_D2" "$FILES_DIR/bench_save" "(d-fresh) non-expired sandbox should link to bench_save"
assert_eq "$(cat "$FILES_DIR/bench_save/live.sav")" "LIVE_SAVE_D" "(d-fresh) bench_save not seeded from live saves"
echo "[PASS] (d) expired sandbox auto-reverted to shared saves; fresh sandbox stayed isolated"

# ---------------------------------------------------------------------------
# Case (e): Multi-file save preservation across /sdcard/PLyx/game/hlvr/save link
# ---------------------------------------------------------------------------
echo "=== [e] Symlinked /sdcard/PLyx/game/hlvr/save preserves 20 mock save files ==="
CASE_E="$TMP_ROOT/case_e"
FILES_E="$CASE_E/files"
GAME_E="$FILES_E/game"
EXT_E="$CASE_E/sdcard/PLyx/game"
mkdir -p "$GAME_E/hlvr" "$EXT_E/hlvr/save" "$EXT_E/core" "$FILES_E/tmp"
printf 'MOCK_VPK_HEADER\n' > "$EXT_E/hlvr/pak01_dir.vpk"

MANIFEST_PRE="$CASE_E/pre.manifest"
MANIFEST_POST="$CASE_E/post.manifest"
: > "$MANIFEST_PRE"
i=1
while [ "$i" -le 20 ]; do
    FNAME="save_slot_${i}.sav"
    printf 'MOCK_SAVE_PAYLOAD_%02d_CHECKSUM_TEST_DATA_%s\n' "$i" "$((i * 1337))" > "$EXT_E/hlvr/save/$FNAME"
    printf '%s\t%s\n' "$FNAME" "$(plyx_file_checksum "$EXT_E/hlvr/save/$FNAME")" >> "$MANIFEST_PRE"
    i=$((i + 1))
done

plyx_configure_save_link "$FILES_E" "$GAME_E" "$EXT_E"
[ -L "$GAME_E/hlvr/save" ] || fail "(e) save symlink missing"
assert_eq "$(readlink "$GAME_E/hlvr/save")" "$EXT_E/hlvr/save" "(e) save symlink target mismatch"

: > "$MANIFEST_POST"
i=1
while [ "$i" -le 20 ]; do
    FNAME="save_slot_${i}.sav"
    [ -f "$GAME_E/hlvr/save/$FNAME" ] || fail "(e) missing linked file $FNAME"
    printf '%s\t%s\n' "$FNAME" "$(plyx_file_checksum "$GAME_E/hlvr/save/$FNAME")" >> "$MANIFEST_POST"
    i=$((i + 1))
done
diff -u "$MANIFEST_PRE" "$MANIFEST_POST" || fail "(e) SHA-256 manifest mismatch through save symlink"
echo "[PASS] (e) all 20 mock save files preserved byte-for-byte via /sdcard/PLyx/game/hlvr/save symlink"

echo "=== ALL 5 PLyx SAVE MIGRATION & SANDBOX TTL TESTS PASSED ==="
