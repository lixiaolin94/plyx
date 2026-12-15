#!/system/bin/sh
# =============================================================================
# run_plyx.sh — Clean-room Half-Life: Alyx launcher for PLyx (org.plyx.runtime)
#
# Stack (100% open-source APK; Valve ARM64 binaries staged from /sdcard/PLyx/game/):
#   User's unmodified Valve hlvr + depot .so's + untouched libopenvr_api.so
#   + runtime/steam:    gbe_fork libsteam_api.so (offline AppID 546560)
#   + runtime/turnip:   self-built Mesa Turnip (Adreno 840 ETFR + LRZ + ir3 OOB fix)
#   + runtime/platform: libpico_exec.so + libpico_platform.so (4-worker hot-queue)
#   + android:          clean-room libasound.so.2 + programmatically patched Ubuntu 24.04 glibc
#   + runtime/openvr:   xrizer vrclient.so (loaded via VR_OVERRIDE + openvrpaths.vrpath)
# =============================================================================
set -eu

FILES_DIR="${PICO_FILES_DIR:-/data/user/0/org.plyx.runtime/files}"
NATIVE_LIB_DIR="${PICO_NATIVE_LIB_DIR:-}"
RT_DIR="$FILES_DIR/guest_runtime"
RT_LIB="$RT_DIR/lib"
GAME_DIR="$FILES_DIR/game"
BIN_DIR="$GAME_DIR/bin/linuxsteamrtarm64"
HLVR_BIN_DIR="$GAME_DIR/hlvr/bin/linuxsteamrtarm64"
EXT_GAME_DIR="${PICO_EXT_GAME_DIR:-/sdcard/PLyx/game}"

TMP_DIR="$FILES_DIR/tmp"
CACHE_DIR="$FILES_DIR/mesa_cache"
OPENVR_CFG_DIR="$FILES_DIR/.config/openvr"

set_boot_stage_for() {
    _sbs_dir="$1"
    _sbs_msg="$2"
    mkdir -p "$_sbs_dir" 2>/dev/null || true
    printf '%s\n' "$_sbs_msg" > "$_sbs_dir/boot_stage.txt.sh.$$.tmp" 2>/dev/null && \
        mv -f "$_sbs_dir/boot_stage.txt.sh.$$.tmp" "$_sbs_dir/boot_stage.txt" 2>/dev/null || true
}

set_boot_stage() {
    set_boot_stage_for "$FILES_DIR" "$1"
}

read_opt() {
    if [ -r "$1" ]; then
        tr -d '\r\n ' < "$1"
    else
        printf '%s' "$2"
    fi
}

plyx_file_size() {
    wc -c < "$1" 2>/dev/null | tr -d ' \t\r\n'
}

plyx_file_bytes() {
    stat -c '%s' "$1" 2>/dev/null || stat -f '%z' "$1" 2>/dev/null || plyx_file_size "$1"
}

plyx_file_stat() {
    stat -c '%s:%Y' "$1" 2>/dev/null || stat -f '%z:%m' "$1" 2>/dev/null || printf '0:0'
}

plyx_stream_checksum() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 | awk '{print $1}'
    else
        cksum | awk '{print $1 ":" $2}'
    fi
}

plyx_emit_default_valve_symlinks() {
    cat <<'EOF'
game/bin/linuxsteamrtarm64/libfontconfig.so libfontconfig.so.1.14.0
game/bin/linuxsteamrtarm64/libfontconfig.so.1 libfontconfig.so.1.14.0
game/bin/linuxsteamrtarm64/libfreetype.so libfreetype.so.6.20.2
game/bin/linuxsteamrtarm64/libfreetype.so.6 libfreetype.so.6.20.2
game/bin/linuxsteamrtarm64/libharfbuzz-gobject.so libharfbuzz-gobject.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz-gobject.so.0 libharfbuzz-gobject.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz-icu.so libharfbuzz-icu.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz-icu.so.0 libharfbuzz-icu.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz-subset.so libharfbuzz-subset.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz-subset.so.0 libharfbuzz-subset.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz.so libharfbuzz.so.0.61010.0
game/bin/linuxsteamrtarm64/libharfbuzz.so.0 libharfbuzz.so.0.61010.0
game/bin/linuxsteamrtarm64/libpango-1.0.so libpango-1.0.so.0.5102.0
game/bin/linuxsteamrtarm64/libpango-1.0.so.0 libpango-1.0.so.0.5102.0
game/bin/linuxsteamrtarm64/libpangoft2-1.0.so libpangoft2-1.0.so.0.5102.0
game/bin/linuxsteamrtarm64/libpangoft2-1.0.so.0 libpangoft2-1.0.so.0.5102.0
game/bin/linuxsteamrtarm64/libavcodec.so libavcodec.so.58.91.100
game/bin/linuxsteamrtarm64/libavcodec.so.58 libavcodec.so.58.91.100
game/bin/linuxsteamrtarm64/libavformat.so libavformat.so.58.45.100
game/bin/linuxsteamrtarm64/libavformat.so.58 libavformat.so.58.45.100
game/bin/linuxsteamrtarm64/libavresample.so libavresample.so.4.0.0
game/bin/linuxsteamrtarm64/libavresample.so.4 libavresample.so.4.0.0
game/bin/linuxsteamrtarm64/libavutil.so libavutil.so.56.51.100
game/bin/linuxsteamrtarm64/libavutil.so.56 libavutil.so.56.51.100
game/bin/linuxsteamrtarm64/libswscale.so libswscale.so.5.7.100
game/bin/linuxsteamrtarm64/libswscale.so.5 libswscale.so.5.7.100
game/bin/linuxsteamrtarm64/libSDL2-2.0.so.0 libSDL2.so
EOF
}

# Preflight validation of storage permission and Steam Depot 546561 assets before launching.
# Distinguishes missing storage permission (rc=16), missing game dirs (rc=10), and
# incomplete VPK/gameinfo transfers (rc=12) with structured ERR:<CODE> HUD states.
plyx_preflight_check_assets() {
    _pfa_files="${1:-$FILES_DIR}"
    _pfa_ext="${2:-$EXT_GAME_DIR}"
    _pfa_perm="$(read_opt "$_pfa_files/storage_perm" "unknown")"

    if [ "$_pfa_perm" = "0" ] && [ ! -r "$_pfa_ext/hlvr/gameinfo.gi" ]; then
        set_boot_stage_for "$_pfa_files" "ERR:NO_STORAGE_PERMISSION"
        echo "[PLyx] FATAL: Storage permission not granted (storage_perm=0) and $_pfa_ext/hlvr/gameinfo.gi unreadable" >&2
        return 16
    fi

    if [ ! -d "$_pfa_ext/hlvr" ] || [ ! -d "$_pfa_ext/core" ]; then
        set_boot_stage_for "$_pfa_files" "ERR:MISSING_GAME_DIR"
        echo "[PLyx] FATAL: External game directories missing at $_pfa_ext/{core,hlvr}" >&2
        return 10
    fi

    if [ ! -s "$_pfa_ext/core/gameinfo.gi" ] || \
       [ ! -s "$_pfa_ext/hlvr/gameinfo.gi" ] || \
       [ ! -s "$_pfa_ext/hlvr/pak01_dir.vpk" ]; then
        set_boot_stage_for "$_pfa_files" "ERR:INCOMPLETE_GAME_ASSETS"
        echo "[PLyx] FATAL: Incomplete Depot 546561 assets in $_pfa_ext (need core/gameinfo.gi, hlvr/gameinfo.gi, hlvr/pak01_dir.vpk)" >&2
        return 12
    fi

    return 0
}

# Stage user-supplied unmodified Valve ARM64 binaries from /sdcard/PLyx/game/ into app-private
# executable storage on first launch with atomic directory swap, full-manifest self-healing,
# fsync durability, and explicit error checks (POSIX/mksh/Toybox safe even under `if !`).
plyx_sync_external_valve_bins() {
    _svb_files="${1:-$FILES_DIR}"
    _svb_game="${2:-$GAME_DIR}"
    _svb_ext_game="${3:-$EXT_GAME_DIR}"
    _svb_rt="${4:-$RT_DIR}"

    _svb_ext_bin="$_svb_ext_game/bin/linuxsteamrtarm64"
    _svb_ext_hlvr_bin="$_svb_ext_game/hlvr/bin/linuxsteamrtarm64"
    _svb_bin_dir="$_svb_game/bin/linuxsteamrtarm64"
    _svb_hlvr_bin_dir="$_svb_game/hlvr/bin/linuxsteamrtarm64"
    _svb_stamp="$_svb_game/.valve_bin_sync_stamp"
    _svb_manifest="$_svb_game/.valve_bin_manifest"
    _svb_lock="$_svb_game/.valve_bin_sync.lock"

    if [ ! -f "$_svb_ext_bin/hlvr" ] || [ ! -s "$_svb_ext_bin/hlvr" ] || \
       [ ! -f "$_svb_ext_bin/libengine2.so" ] || [ ! -s "$_svb_ext_bin/libengine2.so" ] || \
       [ ! -f "$_svb_ext_hlvr_bin/libclient.so" ] || [ ! -s "$_svb_ext_hlvr_bin/libclient.so" ]; then
        set_boot_stage_for "$_svb_files" "ERR:MISSING_ARM64_BINARIES"
        echo "[PLyx] FATAL: Missing Half-Life: Alyx ARM64 binaries in $_svb_ext_game (expected bin/linuxsteamrtarm64/{hlvr,libengine2.so} and hlvr/bin/linuxsteamrtarm64/libclient.so)" >&2
        return 14
    fi

    _svb_count=0
    _svb_fp_input=""
    for _svb_f in "$_svb_ext_bin"/*; do
        if [ -f "$_svb_f" ] && [ -s "$_svb_f" ]; then
            _svb_count=$((_svb_count + 1))
            _svb_fp_input="${_svb_fp_input}bin/$(basename "$_svb_f"):$(plyx_file_stat "$_svb_f")
"
        fi
    done
    for _svb_f in "$_svb_ext_hlvr_bin"/*; do
        if [ -f "$_svb_f" ] && [ -s "$_svb_f" ]; then
            _svb_count=$((_svb_count + 1))
            _svb_fp_input="${_svb_fp_input}hlvr_bin/$(basename "$_svb_f"):$(plyx_file_stat "$_svb_f")
"
        fi
    done
    _svb_fp="$(printf '%s' "$_svb_fp_input" | LC_ALL=C sort | plyx_stream_checksum)"
    _svb_want="v2|count=${_svb_count}|fp=${_svb_fp}"

    _svb_cache_valid() {
        [ -r "$_svb_stamp" ] && [ -s "$_svb_manifest" ] || return 1
        [ -x "$_svb_bin_dir/hlvr" ] && [ -s "$_svb_bin_dir/hlvr" ] || return 1
        [ -s "$_svb_bin_dir/libengine2.so" ] && [ -s "$_svb_hlvr_bin_dir/libclient.so" ] || return 1
        _svb_have="$(tr -d '\r\n' < "$_svb_stamp" 2>/dev/null || true)"
        [ "$_svb_have" = "$_svb_want" ] || return 1
        _svb_m_seen=0
        while IFS=' ' read -r _svb_m_kind _svb_m_rel _svb_m_arg; do
            [ -n "$_svb_m_kind" ] || continue
            _svb_m_path="$_svb_game/$_svb_m_rel"
            case "$_svb_m_kind" in
                F)
                    [ -f "$_svb_m_path" ] && [ ! -L "$_svb_m_path" ] && [ -s "$_svb_m_path" ] || return 1
                    [ "$(plyx_file_bytes "$_svb_m_path")" = "$_svb_m_arg" ] || return 1
                    ;;
                L)
                    [ -L "$_svb_m_path" ] && [ -s "$_svb_m_path" ] || return 1
                    ;;
                *)
                    return 1
                    ;;
            esac
            _svb_m_seen=$((_svb_m_seen + 1))
        done < "$_svb_manifest"
        [ "$_svb_m_seen" -ge 3 ]
    }

    if _svb_cache_valid; then
        echo "[PLyx] Valve ARM64 binaries cached (0 recopy, count=$_svb_count)"
        return 0
    fi

    if ! mkdir -p "$_svb_files" "$_svb_game" "$_svb_game/hlvr" 2>/dev/null; then
        echo "[PLyx] FATAL: Failed creating app-private game directories under $_svb_game" >&2
        return 15
    fi

    # Atomic mkdir lock with stale-PID recovery so overlapping launches never race
    _svb_lock_acquired=0
    _svb_tries=0
    while [ "$_svb_tries" -lt 30 ]; do
        if mkdir "$_svb_lock" 2>/dev/null; then
            printf '%s\n' "$$" > "$_svb_lock/pid" 2>/dev/null || true
            _svb_lock_acquired=1
            break
        fi
        _svb_lpid="$(tr -d '\r\n ' < "$_svb_lock/pid" 2>/dev/null || true)"
        if [ -z "$_svb_lpid" ] || ! kill -0 "$_svb_lpid" 2>/dev/null; then
            rm -rf "$_svb_lock" 2>/dev/null || true
        else
            sleep 1 2>/dev/null || true
        fi
        _svb_tries=$((_svb_tries + 1))
    done
    if [ "$_svb_lock_acquired" != "1" ]; then
        echo "[PLyx] FATAL: Could not acquire sync lock $_svb_lock" >&2
        set_boot_stage_for "$_svb_files" "ERR:SYNC_FAILED|lock_busy"
        return 15
    fi

    # Re-check cache after acquiring lock in case a sibling process just completed syncing
    if _svb_cache_valid; then
        rm -rf "$_svb_lock" 2>/dev/null || true
        echo "[PLyx] Valve ARM64 binaries cached (0 recopy, count=$_svb_count)"
        return 0
    fi

    _svb_bin_new="$_svb_game/bin.new.$$"
    _svb_bin_old="$_svb_game/bin.old.$$"
    _svb_hlvr_new="$_svb_game/hlvr/bin.new.$$"
    _svb_hlvr_old="$_svb_game/hlvr/bin.old.$$"
    _svb_manifest_tmp="${_svb_manifest}.tmp.$$"
    _svb_stamp_tmp="${_svb_stamp}.tmp.$$"
    _svb_sym_list="$_svb_game/.valve_symlinks.list.$$"

    _svb_fail() {
        _svb_reason="$1"
        rm -rf "$_svb_bin_new" "$_svb_hlvr_new" "$_svb_manifest_tmp" "$_svb_stamp_tmp" "$_svb_sym_list" "$_svb_lock" 2>/dev/null || true
        set_boot_stage_for "$_svb_files" "ERR:SYNC_FAILED"
        echo "[PLyx] FATAL: $_svb_reason" >&2
        return 15
    }

    # Invalidate old stamp/manifest FIRST and purge any leftover staging dirs from interrupted runs
    rm -f "$_svb_stamp" "$_svb_manifest" 2>/dev/null || true
    rm -rf "$_svb_game"/bin.new.* "$_svb_game"/bin.old.* \
           "$_svb_game"/hlvr/bin.new.* "$_svb_game"/hlvr/bin.old.* 2>/dev/null || true

    mkdir -p "$_svb_bin_new/linuxsteamrtarm64" "$_svb_hlvr_new/linuxsteamrtarm64" || \
        { _svb_fail "Failed creating staging directories under $_svb_game"; return 15; }

    set_boot_stage_for "$_svb_files" "2/5 SYNCING_BINS"

    : > "$_svb_manifest_tmp" || { _svb_fail "Failed creating manifest $_svb_manifest_tmp"; return 15; }

    _svb_copied=0
    for _svb_f in "$_svb_ext_bin"/*; do
        [ -f "$_svb_f" ] && [ -s "$_svb_f" ] || continue
        _svb_base="$(basename "$_svb_f")"
        case "$_svb_base" in
            libavcodec.so)    [ -s "$_svb_ext_bin/libavcodec.so.58.91.100" ] && continue ;;
            libavformat.so)   [ -s "$_svb_ext_bin/libavformat.so.58.45.100" ] && continue ;;
            libavresample.so) [ -s "$_svb_ext_bin/libavresample.so.4.0.0" ] && continue ;;
            libavutil.so)     [ -s "$_svb_ext_bin/libavutil.so.56.51.100" ] && continue ;;
            libswscale.so)    [ -s "$_svb_ext_bin/libswscale.so.5.7.100" ] && continue ;;
        esac
        _svb_src_sz="$(plyx_file_bytes "$_svb_f")"
        _svb_dst="$_svb_bin_new/linuxsteamrtarm64/$_svb_base"
        cp "$_svb_f" "$_svb_dst" || { _svb_fail "Failed copying $_svb_f -> $_svb_dst"; return 15; }
        _svb_dst_sz="$(plyx_file_bytes "$_svb_dst")"
        if [ -z "$_svb_src_sz" ] || [ "$_svb_src_sz" != "$_svb_dst_sz" ]; then
            _svb_fail "Size mismatch after copying $_svb_f (src=$_svb_src_sz dst=$_svb_dst_sz)"
            return 15
        fi
        case "$_svb_base" in
            hlvr|*.so|*.so.*)
                chmod 755 "$_svb_dst" || { _svb_fail "Failed chmod 755 $_svb_dst"; return 15; }
                ;;
        esac
        printf 'F bin/linuxsteamrtarm64/%s %s\n' "$_svb_base" "$_svb_dst_sz" >> "$_svb_manifest_tmp" || \
            { _svb_fail "Failed appending manifest for $_svb_base"; return 15; }
        _svb_copied=$((_svb_copied + 1))
    done

    for _svb_f in "$_svb_ext_hlvr_bin"/*; do
        [ -f "$_svb_f" ] && [ -s "$_svb_f" ] || continue
        _svb_base="$(basename "$_svb_f")"
        _svb_src_sz="$(plyx_file_bytes "$_svb_f")"
        _svb_dst="$_svb_hlvr_new/linuxsteamrtarm64/$_svb_base"
        cp "$_svb_f" "$_svb_dst" || { _svb_fail "Failed copying $_svb_f -> $_svb_dst"; return 15; }
        _svb_dst_sz="$(plyx_file_bytes "$_svb_dst")"
        if [ -z "$_svb_src_sz" ] || [ "$_svb_src_sz" != "$_svb_dst_sz" ]; then
            _svb_fail "Size mismatch after copying $_svb_f (src=$_svb_src_sz dst=$_svb_dst_sz)"
            return 15
        fi
        case "$_svb_base" in
            *.so|*.so.*)
                chmod 755 "$_svb_dst" || { _svb_fail "Failed chmod 755 $_svb_dst"; return 15; }
                ;;
        esac
        printf 'F hlvr/bin/linuxsteamrtarm64/%s %s\n' "$_svb_base" "$_svb_dst_sz" >> "$_svb_manifest_tmp" || \
            { _svb_fail "Failed appending manifest for $_svb_base"; return 15; }
        _svb_copied=$((_svb_copied + 1))
    done

    if [ "$_svb_copied" -lt 3 ] || [ ! -x "$_svb_bin_new/linuxsteamrtarm64/hlvr" ]; then
        _svb_fail "Incomplete staged binary set (copied=$_svb_copied)"
        return 15
    fi

    _svb_json="$_svb_rt/valve_symlinks.json"
    if [ -r "$_svb_json" ]; then
        sed -n 's/^[[:space:]]*"\([^"]*\)"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1 \2/p' \
            "$_svb_json" > "$_svb_sym_list" || { _svb_fail "Failed parsing $_svb_json"; return 15; }
    else
        plyx_emit_default_valve_symlinks > "$_svb_sym_list" || { _svb_fail "Failed writing default symlink list"; return 15; }
    fi

    _svb_links=0
    _svb_exp_links=0
    while IFS=' ' read -r _svb_rel _svb_target; do
        [ -n "$_svb_rel" ] && [ -n "$_svb_target" ] || continue
        case "$_svb_rel" in
            game/bin/*)
                _svb_norm="bin/${_svb_rel#game/bin/}"
                _svb_link="$_svb_bin_new/${_svb_rel#game/bin/}"
                ;;
            bin/*)
                _svb_norm="$_svb_rel"
                _svb_link="$_svb_bin_new/${_svb_rel#bin/}"
                ;;
            game/hlvr/bin/*)
                _svb_norm="hlvr/bin/${_svb_rel#game/hlvr/bin/}"
                _svb_link="$_svb_hlvr_new/${_svb_rel#game/hlvr/bin/}"
                ;;
            hlvr/bin/*)
                _svb_norm="$_svb_rel"
                _svb_link="$_svb_hlvr_new/${_svb_rel#hlvr/bin/}"
                ;;
            *)
                continue
                ;;
        esac
        _svb_ldir="$(dirname "$_svb_link")"
        if [ -s "$_svb_ldir/$_svb_target" ]; then
            _svb_exp_links=$((_svb_exp_links + 1))
            rm -f "$_svb_link" 2>/dev/null || true
            ln -sfn "$_svb_target" "$_svb_link" || { _svb_fail "Failed creating symlink $_svb_link -> $_svb_target"; return 15; }
            printf 'L %s %s\n' "$_svb_norm" "$_svb_target" >> "$_svb_manifest_tmp" || \
                { _svb_fail "Failed appending symlink manifest $_svb_norm"; return 15; }
            _svb_links=$((_svb_links + 1))
        fi
    done < "$_svb_sym_list"
    rm -f "$_svb_sym_list" 2>/dev/null || true

    if [ "$_svb_links" != "$_svb_exp_links" ]; then
        _svb_fail "Symlink count mismatch (created=$_svb_links expected=$_svb_exp_links)"
        return 15
    fi

    # Flush staged files to flash BEFORE atomic directory swap
    sync 2>/dev/null || true

    _svb_had_bin=0
    if [ -e "$_svb_game/bin" ] || [ -L "$_svb_game/bin" ]; then
        mv "$_svb_game/bin" "$_svb_bin_old" || { _svb_fail "Failed moving existing $_svb_game/bin to backup"; return 15; }
        _svb_had_bin=1
    fi
    if ! mv "$_svb_bin_new" "$_svb_game/bin"; then
        if [ "$_svb_had_bin" = "1" ]; then
            mv "$_svb_bin_old" "$_svb_game/bin" 2>/dev/null || true
        fi
        _svb_fail "Failed committing staged $_svb_game/bin"
        return 15
    fi

    _svb_had_hlvr=0
    if [ -e "$_svb_game/hlvr/bin" ] || [ -L "$_svb_game/hlvr/bin" ]; then
        if ! mv "$_svb_game/hlvr/bin" "$_svb_hlvr_old"; then
            rm -rf "$_svb_game/bin" 2>/dev/null || true
            [ "$_svb_had_bin" = "1" ] && mv "$_svb_bin_old" "$_svb_game/bin" 2>/dev/null || true
            _svb_fail "Failed moving existing $_svb_game/hlvr/bin to backup"
            return 15
        fi
        _svb_had_hlvr=1
    fi
    if ! mv "$_svb_hlvr_new" "$_svb_game/hlvr/bin"; then
        [ "$_svb_had_hlvr" = "1" ] && mv "$_svb_hlvr_old" "$_svb_game/hlvr/bin" 2>/dev/null || true
        rm -rf "$_svb_game/bin" 2>/dev/null || true
        [ "$_svb_had_bin" = "1" ] && mv "$_svb_bin_old" "$_svb_game/bin" 2>/dev/null || true
        _svb_fail "Failed committing staged $_svb_game/hlvr/bin"
        return 15
    fi

    rm -rf "$_svb_bin_old" "$_svb_hlvr_old" 2>/dev/null || true

    mv -f "$_svb_manifest_tmp" "$_svb_manifest" || { _svb_fail "Failed committing $_svb_manifest"; return 15; }
    printf '%s\n' "$_svb_want" > "$_svb_stamp_tmp" || { _svb_fail "Failed writing $_svb_stamp_tmp"; return 15; }
    mv -f "$_svb_stamp_tmp" "$_svb_stamp" || { _svb_fail "Failed committing $_svb_stamp"; return 15; }
    sync 2>/dev/null || true

    rm -rf "$_svb_lock" 2>/dev/null || true
    echo "[PLyx] Synced $_svb_copied Valve ARM64 binaries + $_svb_links SONAME symlinks from $_svb_ext_game"
    return 0
}

plyx_file_checksum() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" 2>/dev/null | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" 2>/dev/null | awk '{print $1}'
    else
        cksum "$1" 2>/dev/null | awk '{print $1 ":" $2}'
    fi
}

plyx_copy_and_verify() {
    _pcv_src="$1"
    _pcv_dst="$2"
    _pcv_dir="$(dirname "$_pcv_dst")"
    mkdir -p "$_pcv_dir" 2>/dev/null || return 1
    _pcv_tmp="${_pcv_dst}.tmp.$$"
    rm -f "$_pcv_tmp" 2>/dev/null || true

    _pcv_src_sz="$(plyx_file_size "$_pcv_src")"
    _pcv_src_sum="$(plyx_file_checksum "$_pcv_src")"
    [ -n "$_pcv_src_sz" ] && [ -n "$_pcv_src_sum" ] || return 1

    if ! cp -p "$_pcv_src" "$_pcv_tmp" 2>/dev/null; then
        if ! cp "$_pcv_src" "$_pcv_tmp" 2>/dev/null; then
            rm -f "$_pcv_tmp" 2>/dev/null || true
            return 1
        fi
    fi

    _pcv_tmp_sz="$(plyx_file_size "$_pcv_tmp")"
    _pcv_tmp_sum="$(plyx_file_checksum "$_pcv_tmp")"
    if [ "$_pcv_src_sz" != "$_pcv_tmp_sz" ] || [ "$_pcv_src_sum" != "$_pcv_tmp_sum" ]; then
        rm -f "$_pcv_tmp" 2>/dev/null || true
        return 1
    fi

    if ! mv -f "$_pcv_tmp" "$_pcv_dst" 2>/dev/null; then
        rm -f "$_pcv_tmp" 2>/dev/null || true
        return 1
    fi

    _pcv_dst_sz="$(plyx_file_size "$_pcv_dst")"
    _pcv_dst_sum="$(plyx_file_checksum "$_pcv_dst")"
    [ "$_pcv_src_sz" = "$_pcv_dst_sz" ] && [ "$_pcv_src_sum" = "$_pcv_dst_sum" ]
}

# Opus N-H1: Atomic SHA-256/cksum-verified save migration (NEVER rm -rf on error or conflict!)
plyx_migrate_private_saves() {
    _pms_save_link="$1"
    _pms_ext_save_dir="$2"
    _pms_work_dir="${3:-$TMP_DIR}"

    if [ ! -d "$_pms_save_link" ] || [ -L "$_pms_save_link" ]; then
        return 0
    fi

    if ! mkdir -p "$_pms_ext_save_dir" 2>/dev/null; then
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi
    if [ ! -w "$_pms_ext_save_dir" ]; then
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi

    mkdir -p "$_pms_work_dir" 2>/dev/null || _pms_work_dir="/tmp"
    _pms_ts="$(date +%Y%m%d%H%M%S)"
    _pms_list="$_pms_work_dir/plyx_mig_list.$$"
    _pms_manifest="$_pms_work_dir/plyx_mig_manifest.$$"
    rm -f "$_pms_list" "$_pms_manifest" 2>/dev/null || true

    if ! find "$_pms_save_link" -type f > "$_pms_list" 2>/dev/null; then
        rm -f "$_pms_list" "$_pms_manifest" 2>/dev/null || true
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi

    _pms_ok=1
    while IFS= read -r _pms_src; do
        [ -n "$_pms_src" ] || continue
        _pms_rel="${_pms_src#"$_pms_save_link"/}"
        _pms_dst="$_pms_ext_save_dir/$_pms_rel"

        _pms_src_sz="$(plyx_file_size "$_pms_src")"
        _pms_src_sum="$(plyx_file_checksum "$_pms_src")"
        if [ -z "$_pms_src_sz" ] || [ -z "$_pms_src_sum" ]; then
            _pms_ok=0
            break
        fi

        if [ ! -e "$_pms_dst" ]; then
            if ! plyx_copy_and_verify "$_pms_src" "$_pms_dst"; then
                _pms_ok=0
                break
            fi
            printf '%s\t%s\t%s\n' "$_pms_dst" "$_pms_src_sz" "$_pms_src_sum" >> "$_pms_manifest"
        else
            _pms_dst_sz="$(plyx_file_size "$_pms_dst")"
            _pms_dst_sum="$(plyx_file_checksum "$_pms_dst")"
            if [ -z "$_pms_dst_sz" ] || [ -z "$_pms_dst_sum" ]; then
                _pms_ok=0
                break
            fi

            if [ "$_pms_src_sz" = "$_pms_dst_sz" ] && [ "$_pms_src_sum" = "$_pms_dst_sum" ]; then
                printf '%s\t%s\t%s\n' "$_pms_dst" "$_pms_dst_sz" "$_pms_dst_sum" >> "$_pms_manifest"
            else
                _pms_bak="${_pms_dst}.pre-migrate-${_pms_ts}"
                if [ "$_pms_src" -nt "$_pms_dst" ]; then
                    if ! plyx_copy_and_verify "$_pms_dst" "$_pms_bak"; then
                        _pms_ok=0
                        break
                    fi
                    if ! plyx_copy_and_verify "$_pms_src" "$_pms_dst"; then
                        _pms_ok=0
                        break
                    fi
                    printf '%s\t%s\t%s\n' "$_pms_bak" "$_pms_dst_sz" "$_pms_dst_sum" >> "$_pms_manifest"
                    printf '%s\t%s\t%s\n' "$_pms_dst" "$_pms_src_sz" "$_pms_src_sum" >> "$_pms_manifest"
                else
                    if ! plyx_copy_and_verify "$_pms_src" "$_pms_bak"; then
                        _pms_ok=0
                        break
                    fi
                    printf '%s\t%s\t%s\n' "$_pms_bak" "$_pms_src_sz" "$_pms_src_sum" >> "$_pms_manifest"
                    printf '%s\t%s\t%s\n' "$_pms_dst" "$_pms_dst_sz" "$_pms_dst_sum" >> "$_pms_manifest"
                fi
            fi
        fi
    done < "$_pms_list"

    if [ "$_pms_ok" != "1" ]; then
        rm -f "$_pms_list" "$_pms_manifest" 2>/dev/null || true
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi

    _pms_staged="${_pms_save_link}.migrated.${_pms_ts}"
    if ! mv "$_pms_save_link" "$_pms_staged" 2>/dev/null; then
        rm -f "$_pms_list" "$_pms_manifest" 2>/dev/null || true
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi

    if ! ln -s "$_pms_ext_save_dir" "$_pms_save_link" 2>/dev/null || [ ! -L "$_pms_save_link" ] || [ ! -d "$_pms_save_link" ]; then
        rm -f "$_pms_save_link" 2>/dev/null || true
        mv "$_pms_staged" "$_pms_save_link" 2>/dev/null || true
        rm -f "$_pms_list" "$_pms_manifest" 2>/dev/null || true
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi

    # Final post-link verification of every migrated file before removing staged private dir
    _pms_post_ok=1
    if [ -f "$_pms_manifest" ]; then
        while IFS="$(printf '\t')" read -r _pms_chk_path _pms_chk_sz _pms_chk_sum; do
            [ -n "$_pms_chk_path" ] || continue
            if [ ! -f "$_pms_chk_path" ]; then
                _pms_post_ok=0
                break
            fi
            _pms_cur_sz="$(plyx_file_size "$_pms_chk_path")"
            _pms_cur_sum="$(plyx_file_checksum "$_pms_chk_path")"
            if [ "$_pms_cur_sz" != "$_pms_chk_sz" ] || [ "$_pms_cur_sum" != "$_pms_chk_sum" ]; then
                _pms_post_ok=0
                break
            fi
        done < "$_pms_manifest"
    fi

    rm -f "$_pms_list" "$_pms_manifest" 2>/dev/null || true
    if [ "$_pms_post_ok" != "1" ]; then
        rm -f "$_pms_save_link" 2>/dev/null || true
        mv "$_pms_staged" "$_pms_save_link" 2>/dev/null || true
        echo "[PLyx][ERROR] 存档迁移校验失败，已保留原私有存档目录未删除" >&2
        return 1
    fi

    rm -rf "$_pms_staged"
    echo "[PLyx] 已安全迁移私有存档至 $_pms_ext_save_dir"
    return 0
}

# Opus N-H1 + N-H2: Configure live save symlink or non-expired 30m benchmark sandbox
plyx_configure_save_link() {
    _pcs_files_dir="${1:-$FILES_DIR}"
    _pcs_game_dir="${2:-$GAME_DIR}"
    _pcs_ext_game_dir="${3:-$EXT_GAME_DIR}"
    _pcs_save_link="$_pcs_game_dir/hlvr/save"
    _pcs_ext_save="$_pcs_ext_game_dir/hlvr/save"
    _pcs_sandbox_flag="$_pcs_files_dir/bench_sandbox_saves"

    mkdir -p "$_pcs_game_dir/hlvr"
    if [ -d "$_pcs_save_link" ] && [ ! -L "$_pcs_save_link" ]; then
        plyx_migrate_private_saves "$_pcs_save_link" "$_pcs_ext_save" "$_pcs_files_dir/tmp" || return 1
    else
        mkdir -p "$_pcs_ext_save"
    fi

    _pcs_use_sandbox=0
    if [ -r "$_pcs_sandbox_flag" ]; then
        _pcs_line="$(head -n 1 "$_pcs_sandbox_flag" 2>/dev/null | tr -d '\r' || true)"
        set -f
        # shellcheck disable=SC2086
        set -- $_pcs_line
        set +f
        _pcs_flag="${1:-0}"
        _pcs_epoch="${2:-}"
        if [ "$_pcs_flag" = "1" ]; then
            _pcs_expired=0
            _pcs_now="${PLYX_NOW_EPOCH:-$(date +%s)}"
            case "$_pcs_epoch" in
                ''|*[!0-9]*)
                    if [ -n "$(find "$_pcs_sandbox_flag" -mmin +30 2>/dev/null || true)" ]; then
                        _pcs_expired=1
                    fi
                    ;;
                *)
                    _pcs_age=$((_pcs_now - _pcs_epoch))
                    if [ "$_pcs_age" -gt 1800 ]; then
                        _pcs_expired=1
                    fi
                    ;;
            esac

            if [ "$_pcs_expired" = "1" ]; then
                echo "[PLyx][WARN] 检测到超时沙盒标记(>30分钟)，已自动清除并恢复共享存档"
                set_boot_stage "2/5 检测到超时沙盒标记(>30分钟)，已恢复共享存档..."
                rm -f "$_pcs_sandbox_flag"
                _pcs_use_sandbox=0
            else
                _pcs_use_sandbox=1
            fi
        fi
    fi

    if [ "$_pcs_use_sandbox" = "1" ]; then
        _pcs_bench_dir="$_pcs_files_dir/bench_save"
        mkdir -p "$_pcs_bench_dir"
        if [ -z "$(ls -A "$_pcs_bench_dir" 2>/dev/null || true)" ]; then
            cp -a "$_pcs_ext_save"/. "$_pcs_bench_dir/" 2>/dev/null || true
        fi
        ln -sfn "$_pcs_bench_dir" "$_pcs_save_link"
        echo "[PLyx][S5] Benchmark sandbox saves ACTIVE: $_pcs_save_link -> $_pcs_bench_dir (live saves isolated)"
    else
        ln -sfn "$_pcs_ext_save" "$_pcs_save_link"
        echo "[PLyx][S5] Live save symlink: $_pcs_save_link -> $_pcs_ext_save"
    fi

    if [ ! -L "$_pcs_save_link" ] || [ ! -d "$_pcs_save_link" ]; then
        echo "[PLyx][S5] FATAL: Save symlink assertion failed: $_pcs_save_link" >&2
        return 1
    fi
    return 0
}

if [ "${PLYX_SOURCE_ONLY:-0}" = "1" ]; then
    return 0 2>/dev/null || exit 0
fi

mkdir -p "$TMP_DIR" "$TMP_DIR/fontconfig" "$CACHE_DIR" "$CACHE_DIR/fontconfig" \
         "$CACHE_DIR/pipeline_cache" "$FILES_DIR/.fontconfig" \
         "$OPENVR_CFG_DIR" "$GAME_DIR/hlvr"
chmod 700 "$TMP_DIR/fontconfig" "$CACHE_DIR/fontconfig" "$FILES_DIR/.fontconfig" 2>/dev/null || true

echo "[PLyx][S5] Launching clean-room Half-Life: Alyx (org.plyx.runtime)"
echo "[PLyx][S5] files=$FILES_DIR nativeLib=$NATIVE_LIB_DIR ext=$EXT_GAME_DIR sock=${PICO_XR_SOCK:-unset} audio=${PICO_AUDIO_SOCK:-unset}"

# 1. Preflight-verify storage permission & Steam Depot 546561 assets BEFORE overwriting boot_stage
_preflight_rc=0
plyx_preflight_check_assets "$FILES_DIR" "$EXT_GAME_DIR" || _preflight_rc=$?
if [ "$_preflight_rc" -ne 0 ]; then
    exit "$_preflight_rc"
fi

set_boot_stage "2/5 挂载正版资源与简体中文配置..."

_sync_rc=0
plyx_sync_external_valve_bins "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR" "$RT_DIR" || _sync_rc=$?
if [ "$_sync_rc" -ne 0 ]; then
    exit "$_sync_rc"
fi

# 1a. Shadow game/core so we can replace desktop PC core/panorama/fonts/fonts.conf
#     (libpanorama_text_pango.so directly calls FcConfigParseAndLoad on panorama/fonts/fonts.conf)
if [ -L "$GAME_DIR/core" ]; then
    rm -f "$GAME_DIR/core"
fi
mkdir -p "$GAME_DIR/core" "$GAME_DIR/core/cfg"
for entry in "$EXT_GAME_DIR/core"/*; do
    [ -e "$entry" ] || continue
    base="$(basename "$entry")"
    case "$base" in
        bin|cfg|panorama) continue ;;
    esac
    dst="$GAME_DIR/core/$base"
    if [ ! -e "$dst" ] || [ -L "$dst" ]; then
        ln -sfn "$entry" "$dst"
    fi
done

# Shadow game/core/cfg (keep defaults/schemas, exclude any desktop PC machine_convars/video overrides)
if [ -d "$EXT_GAME_DIR/core/cfg" ]; then
    for entry in "$EXT_GAME_DIR/core/cfg"/*; do
        [ -e "$entry" ] || continue
        base="$(basename "$entry")"
        case "$base" in
            machine_convars*.vcfg|video*.txt) continue ;;
        esac
        ln -sfn "$entry" "$GAME_DIR/core/cfg/$base"
    done
fi

# Shadow game/core/panorama/fonts so fonts.conf points to Android + HL:A fonts & writable cache
if [ -L "$GAME_DIR/core/panorama" ]; then
    rm -f "$GAME_DIR/core/panorama"
fi
mkdir -p "$GAME_DIR/core/panorama/fonts"
if [ -d "$EXT_GAME_DIR/core/panorama" ]; then
    for entry in "$EXT_GAME_DIR/core/panorama"/*; do
        [ -e "$entry" ] || continue
        base="$(basename "$entry")"
        [ "$base" = "fonts" ] && continue
        ln -sfn "$entry" "$GAME_DIR/core/panorama/$base"
    done
    if [ -d "$EXT_GAME_DIR/core/panorama/fonts" ]; then
        for entry in "$EXT_GAME_DIR/core/panorama/fonts"/*; do
            [ -e "$entry" ] || continue
            base="$(basename "$entry")"
            [ "$base" = "fonts.conf" ] && continue
            ln -sfn "$entry" "$GAME_DIR/core/panorama/fonts/$base"
        done
    fi
fi

# 1b. Mount game/hlvr/* assets while preserving extracted unmodified game/hlvr/bin/,
#     shadowing game/hlvr/cfg/ & vr_fidelity_levels_override.csv, and handling save/ explicitly
for entry in "$EXT_GAME_DIR/hlvr"/*; do
    [ -e "$entry" ] || continue
    base="$(basename "$entry")"
    case "$base" in
        bin|cfg|save|vr_fidelity_levels_override.csv) continue ;;
    esac
    dst="$GAME_DIR/hlvr/$base"
    if [ ! -e "$dst" ] || [ -L "$dst" ]; then
        ln -sfn "$entry" "$dst"
    fi
done

# 1c. Save persistence (Opus H4 + N-H1 atomic migration) & 30m TTL sandbox isolation (Opus C1 + N-H2)
if ! plyx_configure_save_link "$FILES_DIR" "$GAME_DIR" "$EXT_GAME_DIR"; then
    set_boot_stage "ERR:SAVE_MOUNT_FAILED"
    exit 13
fi

if [ -L "$GAME_DIR/hlvr/cfg" ]; then
    rm -f "$GAME_DIR/hlvr/cfg"
fi
mkdir -p "$GAME_DIR/hlvr/cfg"
if [ -d "$EXT_GAME_DIR/hlvr/cfg" ]; then
    for entry in "$EXT_GAME_DIR/hlvr/cfg"/*; do
        [ -e "$entry" ] || continue
        base="$(basename "$entry")"
        case "$base" in
            video.txt|video_*.txt|machine_convars*.vcfg|autoexec.cfg|vr_fidelity_levels_override.csv|bindings_touch.json|bindings_touch_left.json|bindings_touch_single.json) continue ;;
        esac
        ln -sfn "$entry" "$GAME_DIR/hlvr/cfg/$base"
    done
    # Shadow Touch bindings for PICO controllers (Opus L4: include single-hand bindings):
    # remap /actions/dev/in/togglemenu from /user/hand/left/input/y to /user/hand/left/input/menu
    # (Left ≡ Menu button) so pressing Left Y never triggers an accidental pause!
    for bname in bindings_touch.json bindings_touch_left.json bindings_touch_single.json; do
        if [ -r "$EXT_GAME_DIR/hlvr/cfg/$bname" ]; then
            rm -f "$GAME_DIR/hlvr/cfg/$bname"
            sed '/\/actions\/dev\/in\/togglemenu/,/"path"/{ s|"/user/hand/left/input/y"|"/user/hand/left/input/menu"|; }' \
                "$EXT_GAME_DIR/hlvr/cfg/$bname" > "$GAME_DIR/hlvr/cfg/$bname"
            echo "[PLyx][S5] Shadowed $bname: /actions/dev/in/togglemenu -> /user/hand/left/input/menu"
        fi
    done
fi

# 2. Configure OpenVR runtime discovery (VR_OVERRIDE + openvrpaths.vrpath -> S5 xrizer vrclient.so)
XRIZER_ROOT="$RT_DIR/xrizer"
if [ ! -r "$XRIZER_ROOT/bin/linuxarm64/vrclient.so" ]; then
    set_boot_stage "ERR:RUNTIME_CORRUPT"
    echo "[PLyx][S5] FATAL: S5 xrizer vrclient.so missing at $XRIZER_ROOT/bin/linuxarm64/vrclient.so" >&2
    exit 11
fi

export VR_OVERRIDE="$XRIZER_ROOT"
cat > "$OPENVR_CFG_DIR/openvrpaths.vrpath" <<EOF
{
  "config": ["$OPENVR_CFG_DIR"],
  "external_drivers": null,
  "jsonid": "vrpathreg",
  "log": ["$TMP_DIR"],
  "runtime": ["$XRIZER_ROOT"],
  "version": 1
}
EOF
echo "[PLyx][S5] OpenVR runtime: VR_OVERRIDE=$VR_OVERRIDE (Valve untouched libopenvr_api.so -> xrizer vrclient.so)"

# 3. Clean-room Panorama & Fontconfig configuration (installed directly at shadowed core/panorama/fonts/fonts.conf)
FONT_CFG="$GAME_DIR/core/panorama/fonts/fonts.conf"
cat > "$FONT_CFG" <<EOF
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "fonts.dtd">
<fontconfig>
  <dir>$GAME_DIR/hlvr/panorama/fonts</dir>
  <dir>$GAME_DIR/hlvr/webui/fonts</dir>
  <dir>/system/fonts</dir>
  <cachedir>$TMP_DIR/fontconfig</cachedir>
  <cachedir>$CACHE_DIR/fontconfig</cachedir>
  <config>
    <rescan>
      <int>30</int>
    </rescan>
  </config>
  <match target="pattern">
    <edit name="family" mode="append_last">
      <string>Raju</string>
    </edit>
  </match>
</fontconfig>
EOF
export FONTCONFIG_FILE="$FONT_CFG"
export FONTCONFIG_PATH="$GAME_DIR/core/panorama/fonts"

set_boot_stage "3/5 初始化骁龙 Oryon Turnip 驱动..."

# 4. Vulkan ICD selection: files/s5_icd = s2 (default) | bundled (Valve depot Turnip)
S5_ICD="$(read_opt "$FILES_DIR/s5_icd" "s2")"
ALLOW_LRZ="$(read_opt "$FILES_DIR/s2_allow_lrz" "1")"
if [ "$S5_ICD" = "bundled" ] && [ -r "$BIN_DIR/freedreno_hlvr_icd.aarch64.json" ]; then
    ICD_JSON="$BIN_DIR/freedreno_hlvr_icd.aarch64.json"
    echo "[PLyx][S5] Vulkan ICD: Valve depot Turnip ($ICD_JSON)"
else
    ICD_JSON="$RT_DIR/turnip_icd.json"
    echo "[PLyx][S5] Vulkan ICD: Self-built S2 Turnip ($ICD_JSON)"
fi
export VK_ICD_FILENAMES="$ICD_JSON"
export VK_DRIVER_FILES="$ICD_JSON"
if [ -d "$RT_DIR/drirc.d" ]; then
    export DRIRC_CONFIGDIR="$RT_DIR/drirc.d"
fi

if [ "$S5_ICD" = "bundled" ]; then
    export TU_DEBUG="noconform,nolrz"
    echo "[PLyx][S5] Bundled Turnip selected: unconditionally forcing TU_DEBUG=$TU_DEBUG (Opus M3)"
elif [ "$ALLOW_LRZ" = "1" ]; then
    export TU_DEBUG="noconform"
else
    export TU_DEBUG="noconform,nolrz"
fi
export TU_AUTOTUNE_ALGO="profiled"
if [ "$(read_opt "$FILES_DIR/tu_tune_small" "0")" = "1" ]; then
    export TU_AUTOTUNE_FLAGS="tune_small"
    echo "[PLyx][S5] TU_AUTOTUNE_FLAGS=tune_small enabled"
fi
export MESA_SHADER_CACHE_DIR="$CACHE_DIR"
export MESA_SHADER_CACHE_MAX_SIZE="512M"

# 5. Clean-room S1 (gbe_fork), S3.1 (libpico_platform + libpico_exec), S4 (libasound.so.2 + glibc)
export HOME="$FILES_DIR"
export PLYX_FILES_DIR="$FILES_DIR"
export XDG_CONFIG_HOME="$FILES_DIR/.config"
export XDG_CACHE_HOME="$CACHE_DIR"
export XDG_RUNTIME_DIR="$TMP_DIR"
export QUEST_TMP_DIR="$TMP_DIR"
export TMPDIR="$TMP_DIR"
export GLIBC_TUNABLES="glibc.pthread.rseq=0"
export ENABLE_PATHMATCH="1"
ulimit -n 2048 2>/dev/null || true

# S1 gbe_fork offline single-player SteamAPI
export GseAppPath="$RT_LIB/s1_gbe"
export SteamAppId="546560"
export SteamGameId="546560"

# S3.1 clean-room platform layer (4-worker hot-queue async pipelines, flock off by default)
export HLVR_EXE_PATH="$BIN_DIR/hlvr"
export QUEST_ASYNC_PIPELINES="1"
export PICO_ASYNC_WORKERS="$(read_opt "$FILES_DIR/pico_async_workers" "4")"
export QUEST_PIPELINE_CACHE_DIR="$CACHE_DIR/pipeline_cache"
export QUEST_GPU_HEAP_MB="$(read_opt "$FILES_DIR/pico_gpu_heap_mb" "3200")"
export QUEST_MEM_RESERVE_MB="$(read_opt "$FILES_DIR/pico_mem_reserve_mb" "1536")"
export SDL_VIDEODRIVER="offscreen"
export SDL_AUDIODRIVER="alsa"

# NEVER export LD_PRELOAD inside Android Bionic /system/bin/sh (causes Bionic tr/cat to fail
# trying to link glibc libc.so.6!). Pass PRELOAD_LIST via glibc ld-linux-aarch64.so.1 --preload!
PRELOAD_LIST="$RT_LIB/libpico_platform.so"

# Strict library precedence: S1 gbe_fork > unmodified Valve depot > S4/Ubuntu clean-room sysroot
LIB_PATH="$RT_LIB/s1_gbe:$BIN_DIR:$HLVR_BIN_DIR:$RT_LIB:$RT_DIR"

# 6. Single-variable parity config matching same-session control (50% x 2x @ 72 Hz)
#    Writes shadowed hlvr/cfg/autoexec.cfg & hlvr/vr_fidelity_levels_override.csv so
#    autoexec + cmdline effective cvar state is 1:1 identical with the Wave 3 control (W3-D2).
HLVR_LANG="$(read_opt "$FILES_DIR/s5_lang" "")"
if [ -z "$HLVR_LANG" ]; then
    HLVR_LANG="$(read_opt "$FILES_DIR/system_lang" "")"
fi
if [ -z "$HLVR_LANG" ]; then
    SYS_LOCALE="$(getprop persist.sys.locale 2>/dev/null || true)"
    if [ -z "$SYS_LOCALE" ]; then
        SYS_LOCALE="$(getprop ro.product.locale 2>/dev/null || true)"
    fi
    case "$SYS_LOCALE" in
        zh*Hant*|zh*TW*|zh*HK*|zh*MO*|ZH*HANT*|ZH*TW*|ZH*HK*|ZH*MO*)
            HLVR_LANG="tchinese"
            ;;
        zh*|ZH*)
            HLVR_LANG="schinese"
            ;;
        en*|EN*)
            HLVR_LANG="english"
            ;;
        *)
            HLVR_LANG=""
            ;;
    esac
fi
case "$HLVR_LANG" in
    schinese|tchinese|english) ;;
    *)
        HLVR_LANG="schinese"
        ;;
esac
MSAA="$(read_opt "$FILES_DIR/s5_msaa" "2")"
POST_FXAA="$(read_opt "$FILES_DIR/s5_post_fxaa" "0")"
VR_FDM="$(read_opt "$FILES_DIR/s5_fdm" "1")"
case "$VR_FDM" in
    0|1) ;;
    *)
        echo "[PLyx][S5] WARN: invalid s5_fdm='$VR_FDM', defaulting to 1" >&2
        VR_FDM="1"
        ;;
esac
# Wave 16A shipping Eye-Tracked FDM defaults when VR_FDM=1
# (mode=4 + t288 + ignz=1 + max_frag_area=2 + native fove_level ultra 0.22..0.22: 1x1 core, 2x2 periphery, zero 4x4 blocks);
# when VR_FDM=0 (explicit override), leave all TU_FDM_* vars unset unless explicitly overridden.
if [ "$VR_FDM" = "1" ]; then
    _FDM_DEF_MODE="4"
    _FDM_DEF_TILE="288"
    _FDM_DEF_IGNZ="1"
    _FDM_DEF_FRAG="2"
    _FDM_DEF_FOVE_INNER=""
    _FDM_DEF_FOVE_OUTER=""
else
    _FDM_DEF_MODE=""
    _FDM_DEF_TILE=""
    _FDM_DEF_IGNZ="0"
    _FDM_DEF_FRAG=""
    _FDM_DEF_FOVE_INNER=""
    _FDM_DEF_FOVE_OUTER=""
fi
if [ "$(read_opt "$FILES_DIR/s5_fdm_no_offset" "0")" = "1" ]; then
    export PICO_VK_FILTER_FDM_OFFSET=1
    echo "[PLyx][S6] PICO_VK_FILTER_FDM_OFFSET=1 enabled"
fi
FDM_A8XX_MODE="$(read_opt "$FILES_DIR/s5_fdm_a8xx_mode" "$_FDM_DEF_MODE")"
case "$FDM_A8XX_MODE" in
    1|2|3|4|5)
        export TU_A8XX_FDM_OFFSET_EN="$FDM_A8XX_MODE"
        echo "[PLyx][S6] TU_A8XX_FDM_OFFSET_EN=$TU_A8XX_FDM_OFFSET_EN enabled"
        ;;
    ""|0) ;;
    *)
        echo "[PLyx][S6] WARN: invalid s5_fdm_a8xx_mode='$FDM_A8XX_MODE' (expected 1|2|3|4|5), leaving unset" >&2
        ;;
esac
FDM_MAX_TILE_DIM="$(read_opt "$FILES_DIR/s5_fdm_max_tile_dim" "$_FDM_DEF_TILE")"
case "$FDM_MAX_TILE_DIM" in
    ""|0) ;;
    *[!0-9]*)
        echo "[PLyx][S6] WARN: invalid s5_fdm_max_tile_dim='$FDM_MAX_TILE_DIM' (expected integer 96..512), leaving unset" >&2
        ;;
    *)
        if [ "$FDM_MAX_TILE_DIM" -ge 96 ] && [ "$FDM_MAX_TILE_DIM" -le 512 ]; then
            export TU_FDM_MAX_TILE_DIM="$FDM_MAX_TILE_DIM"
            echo "[PLyx][S6] TU_FDM_MAX_TILE_DIM=$TU_FDM_MAX_TILE_DIM enabled"
        else
            echo "[PLyx][S6] WARN: out-of-range s5_fdm_max_tile_dim='$FDM_MAX_TILE_DIM' (expected 96..512), leaving unset" >&2
        fi
        ;;
esac
if [ "$(read_opt "$FILES_DIR/s5_fdm_disable_lrz" "0")" = "1" ]; then
    export TU_FDM_DISABLE_LRZ=1
    echo "[PLyx][S6] TU_FDM_DISABLE_LRZ=1 enabled"
fi
if [ "$(read_opt "$FILES_DIR/s5_fdm_ignore_zero_offsets" "$_FDM_DEF_IGNZ")" = "1" ]; then
    export TU_FDM_IGNORE_ZERO_OFFSETS=1
    echo "[PLyx][S6] TU_FDM_IGNORE_ZERO_OFFSETS=1 enabled"
fi
FDM_MAX_FRAG_AREA="$(read_opt "$FILES_DIR/s5_fdm_max_frag_area" "$_FDM_DEF_FRAG")"
case "$FDM_MAX_FRAG_AREA" in
    1|2|4)
        export TU_FDM_MAX_FRAG_AREA="$FDM_MAX_FRAG_AREA"
        echo "[PLyx][S6] TU_FDM_MAX_FRAG_AREA=$TU_FDM_MAX_FRAG_AREA enabled"
        ;;
    ""|0) ;;
    *)
        echo "[PLyx][S6] WARN: invalid s5_fdm_max_frag_area='$FDM_MAX_FRAG_AREA' (expected 0|1|2|4), leaving unset" >&2
        ;;
esac
FOVE_LEVEL="$(read_opt "$FILES_DIR/s5_fove_level" "")"
FOVE_LEVEL_ARGS=""
case "$FOVE_LEVEL" in
    "") ;;
    lo|low|med|medium|hi|high|ultra)
        FOVE_LEVEL_ARGS="+fove_level $FOVE_LEVEL"
        echo "[PLyx][S6] fove_level=$FOVE_LEVEL enabled"
        ;;
    *)
        echo "[PLyx][S6] WARN: invalid s5_fove_level='$FOVE_LEVEL' (expected lo|low|med|medium|hi|high|ultra), leaving unset" >&2
        FOVE_LEVEL=""
        ;;
esac
GRIP_PITCH_DEG="$(read_opt "$FILES_DIR/s5_grip_pitch_deg" "")"
if [ -n "$GRIP_PITCH_DEG" ]; then
    export PICO_GRIP_PITCH_DEG="$GRIP_PITCH_DEG"
    echo "[PLyx][S5] PICO_GRIP_PITCH_DEG=$PICO_GRIP_PITCH_DEG"
fi
GAZE_VERGENCE_D="$(read_opt "$FILES_DIR/gaze_vergence_diopters" "0.85")"
export PICO_GAZE_VERGENCE_D="$GAZE_VERGENCE_D"
echo "[PLyx][S6] PICO_GAZE_VERGENCE_D=$PICO_GAZE_VERGENCE_D"

MAX_TICKS="$(read_opt "$FILES_DIR/s5_max_ticks" "36")"
TARGET_FPS="${PICO_REFRESH_HZ:-72}"
case "$TARGET_FPS" in
    72|90) ;;
    *) TARGET_FPS="72" ;;
esac
FIDELITY_AUTO="$(read_opt "$FILES_DIR/s5_fidelity_auto" "1")"
FIDELITY_EXTRA_MS="$(read_opt "$FILES_DIR/s5_fidelity_extra_ms" "1.5")"
TEX_POOL_MB="$(read_opt "$FILES_DIR/s5_tex_pool_mb" "2048")"
MAX_TEX_RES="$(read_opt "$FILES_DIR/s5_max_tex_res" "4096")"
ANISO_QUAL="$(read_opt "$FILES_DIR/s5_aniso" "5")"
TEX_THROTTLE_COUNT="$(read_opt "$FILES_DIR/s5_tex_throttle_count" "16")"
TEX_THROTTLE_MB="$(read_opt "$FILES_DIR/s5_tex_throttle_mb" "48")"
TEX_THROTTLE_OVER="$(read_opt "$FILES_DIR/s5_tex_throttle_over" "8")"
PRELOAD_TEX="$(read_opt "$FILES_DIR/s5_preload_tex" "0")"
MIP_BIAS="$(read_opt "$FILES_DIR/s5_mip_bias" "0.10")"
INDIRECT_SPEC="$(read_opt "$FILES_DIR/s5_indirect_spec" "-1")"
CUSTOM_RESOLVE="$(read_opt "$FILES_DIR/s5_custom_resolve" "0")"
DEPTH_PREPASS="$(read_opt "$FILES_DIR/s5_depth_prepass" "0")"
FOVE_SQUARE="$(read_opt "$FILES_DIR/s5_fove_square" "0")"
FOVE_INNER="$(read_opt "$FILES_DIR/s5_fove_inner" "$_FDM_DEF_FOVE_INNER")"
FOVE_OUTER="$(read_opt "$FILES_DIR/s5_fove_outer" "$_FDM_DEF_FOVE_OUTER")"
[ "$FOVE_INNER" = "def" ] && FOVE_INNER=""
[ "$FOVE_OUTER" = "def" ] && FOVE_OUTER=""
FOVE_MIN="$(read_opt "$FILES_DIR/s5_fove_min" "")"
SUN_CASCADE0="$(read_opt "$FILES_DIR/s5_sun_cascade0" "4.5")"
SUN_CASCADE1="$(read_opt "$FILES_DIR/s5_sun_cascade1" "1.0")"
LOD_SCALE="$(read_opt "$FILES_DIR/s5_lod_scale" "")"
SPOTLIGHT_SHADOWS="$(read_opt "$FILES_DIR/s5_spotlight_shadows" "1")"
SHADOWS_EN="$(read_opt "$FILES_DIR/s5_shadows" "1")"
case "$SHADOWS_EN" in 0|1) ;; *) SHADOWS_EN="1" ;; esac
FAST_HOLOGRAM="$(read_opt "$FILES_DIR/s5_fast_hologram" "")"
case "$FAST_HOLOGRAM" in ""|0|1) ;; *) FAST_HOLOGRAM="" ;; esac
CACHED_LIGHTS="$(read_opt "$FILES_DIR/s5_cached_lights" "1")"
case "$CACHED_LIGHTS" in 0|1) ;; *) CACHED_LIGHTS="1" ;; esac
MIN_SCALE_MODE="$(read_opt "$FILES_DIR/s5_min_scale_mode" "default")"
case "$MIN_SCALE_MODE" in default|soft_low) ;; *) MIN_SCALE_MODE="default" ;; esac
AOPROXY_EN="$(read_opt "$FILES_DIR/s5_aoproxy" "1")"
VOL_FOG_DECKARD="$(read_opt "$FILES_DIR/s5_vol_fog_deckard" "0")"
VOL_FOG_W="$(read_opt "$FILES_DIR/s5_vol_fog_w" "48")"
VOL_FOG_H="$(read_opt "$FILES_DIR/s5_vol_fog_h" "48")"
VOL_FOG_D="$(read_opt "$FILES_DIR/s5_vol_fog_d" "32")"
REPROJ_CPU_AUTO="$(read_opt "$FILES_DIR/s5_reproj_cpu_auto" "2")"
DECOUPLE_TICK="$(read_opt "$FILES_DIR/s5_decouple_tick" "0")"

_valid_range_float() {
    if ! command -v awk >/dev/null 2>&1; then
        echo "[PLyx][S6] WARN: awk unavailable; skipping float range check for '$1'" >&2
        return 0
    fi
    awk -v v="$1" -v lo="$2" -v hi="$3" 'BEGIN {
        if (v !~ /^-?[0-9]+(\.[0-9]+)?$/) exit 1;
        exit !(v + 0.0 >= lo + 0.0 && v + 0.0 <= hi + 0.0);
    }' 2>/dev/null
}
if ! _valid_range_float "$FIDELITY_EXTRA_MS" "0.5" "4.0"; then
    echo "[PLyx][S6] WARN: invalid s5_fidelity_extra_ms='$FIDELITY_EXTRA_MS' (expected 0.5..4.0), defaulting to 1.5" >&2
    FIDELITY_EXTRA_MS="1.5"
fi
if ! _valid_range_float "$SUN_CASCADE1" "0.0" "4.0"; then
    echo "[PLyx][S6] WARN: invalid s5_sun_cascade1='$SUN_CASCADE1' (expected 0.0..4.0), defaulting to 1.0" >&2
    SUN_CASCADE1="1.0"
fi
if [ -n "$LOD_SCALE" ] && ! _valid_range_float "$LOD_SCALE" "0.1" "8.0"; then
    echo "[PLyx][S6] WARN: invalid s5_lod_scale='$LOD_SCALE' (expected 0.1..8.0), ignoring" >&2
    LOD_SCALE=""
fi
for _vfn in VOL_FOG_W VOL_FOG_H VOL_FOG_D; do
    eval "_vfv=\$$_vfn"
    case "$_vfv" in
        *[!0-9]*|""|????*)
            eval "$_vfn=48"
            [ "$_vfn" = "VOL_FOG_D" ] && VOL_FOG_D="32"
            ;;
        *)
            if [ "$_vfv" -lt 16 ] || [ "$_vfv" -gt 256 ]; then
                eval "$_vfn=48"
                [ "$_vfn" = "VOL_FOG_D" ] && VOL_FOG_D="32"
            fi
            ;;
    esac
done

if [ "$SPOTLIGHT_SHADOWS" = "1" ]; then
    DISABLE_SPOT_SHADOWS="0"
else
    DISABLE_SPOT_SHADOWS="1"
fi
if [ "$VOL_FOG_DECKARD" = "1" ]; then
    VOL_FOG_DISABLE="0"
    VR_EN_VOL_FOG="1"
else
    VOL_FOG_DISABLE="1"
    VR_EN_VOL_FOG="0"
fi
_valid_unit_float() {
    case "$1" in
        0|1) return 0 ;;
        0.[0-9]*)
            case "${1#0.}" in
                *[!0-9]*|"") return 1 ;;
                *) return 0 ;;
            esac
            ;;
        1.0*)
            case "${1#1.}" in
                *[!0]*|"") return 1 ;;
                *) return 0 ;;
            esac
            ;;
        *) return 1 ;;
    esac
}
FOVE_RADIAL_ARGS=""
if [ -n "$FOVE_INNER" ]; then
    if ! _valid_unit_float "$FOVE_INNER"; then
        echo "[PLyx][S6] WARN: invalid s5_fove_inner='$FOVE_INNER' (expected float in [0,1]), ignoring" >&2
        FOVE_INNER=""
    fi
fi
if [ -n "$FOVE_OUTER" ]; then
    if ! _valid_unit_float "$FOVE_OUTER"; then
        echo "[PLyx][S6] WARN: invalid s5_fove_outer='$FOVE_OUTER' (expected float in [0,1]), ignoring" >&2
        FOVE_OUTER=""
    fi
fi
if [ -n "$FOVE_INNER" ] && [ -n "$FOVE_OUTER" ]; then
    if awk -v a="$FOVE_INNER" -v b="$FOVE_OUTER" 'BEGIN { exit !(a > b) }' 2>/dev/null; then
        echo "[PLyx][S6] WARN: s5_fove_inner='$FOVE_INNER' > s5_fove_outer='$FOVE_OUTER', clamping outer=inner" >&2
        FOVE_OUTER="$FOVE_INNER"
    fi
fi
[ -n "$FOVE_INNER" ] && FOVE_RADIAL_ARGS="$FOVE_RADIAL_ARGS +fove_radial_inner $FOVE_INNER"
[ -n "$FOVE_OUTER" ] && FOVE_RADIAL_ARGS="$FOVE_RADIAL_ARGS +fove_radial_outer $FOVE_OUTER"
if [ -n "$FOVE_MIN" ]; then
    case "$FOVE_MIN" in
        *[!0-9]*)
            echo "[PLyx][S6] WARN: non-integer s5_fove_min='$FOVE_MIN' (expected 0..255), ignoring" >&2
            FOVE_MIN=""
            ;;
        *)
            if [ "$FOVE_MIN" -lt 0 ] || [ "$FOVE_MIN" -gt 255 ]; then
                echo "[PLyx][S6] WARN: out-of-range s5_fove_min='$FOVE_MIN' (expected 0..255), ignoring" >&2
                FOVE_MIN=""
            fi
            ;;
    esac
fi

MAP_ARG="$(read_opt "$FILES_DIR/s5_map" "startup")"
case "$MAP_ARG" in
    ""|/*|*..*|*[!A-Za-z0-9_/-]*)
        echo "[PLyx][S6] WARN: invalid s5_map='$MAP_ARG', defaulting to startup" >&2
        MAP_ARG="startup"
        ;;
esac
LOAD_SAVE="$(read_opt "$FILES_DIR/s5_load_save" "")"
if [ -n "$LOAD_SAVE" ]; then
    case "$LOAD_SAVE" in
        /*|*..*|*[!A-Za-z0-9_/-]*)
            echo "[PLyx][S6] WARN: invalid s5_load_save='$LOAD_SAVE', ignoring" >&2
            LOAD_SAVE=""
            ;;
    esac
fi
EXTRA_ARGS=""
if [ -r "$FILES_DIR/s5_extra_args" ]; then
    EXTRA_ARGS="$(cat "$FILES_DIR/s5_extra_args")"
fi

rm -f "$GAME_DIR/hlvr/vr_fidelity_levels_override.csv"
if [ "$FIDELITY_AUTO" = "1" ] && [ "$MIN_SCALE_MODE" = "soft_low" ]; then
    cat > "$GAME_DIR/hlvr/vr_fidelity_levels_override.csv" <<EOF
hlvr,default,vr_msaa,vr_render_target_scale,min_gpu_memory,min_width,min_height,
0,,$MSAA,0.580,,,,
1,,$MSAA,0.635,,,,
2,,$MSAA,0.688,,,,
3,,$MSAA,0.745,,,,
4,1,$MSAA,0.810,,,,
5,,$MSAA,0.858,,,,
6,,$MSAA,0.905,,,,
7,,$MSAA,0.953,,,,
8,,$MSAA,1.000,,,,
end,,,,,,,
EOF
elif [ "$FIDELITY_AUTO" = "1" ]; then
    # Wave 15.1 dynamic super-resolution ladder inside 2176x2016 (84% OpenXR) with 2x2 FDM:
    # Levels 0-1 (1488x1392 / 1584x1440) keep heavy startup Vista locked at 72Hz;
    # gameplay climbs smoothly to 1776x1632 -> 2112x2016 with zero 4x4 peripheral blocks.
    cat > "$GAME_DIR/hlvr/vr_fidelity_levels_override.csv" <<EOF
hlvr,default,vr_msaa,vr_render_target_scale,min_gpu_memory,min_width,min_height,
0,,$MSAA,0.688,,,,
1,,$MSAA,0.725,,,,
2,,$MSAA,0.762,,,,
3,1,$MSAA,0.810,,,,
4,,$MSAA,0.858,,,,
5,,$MSAA,0.882,,,,
6,,$MSAA,0.930,,,,
7,,$MSAA,0.953,,,,
8,,$MSAA,1.000,,,,
end,,,,,,,
EOF
else
    cat > "$GAME_DIR/hlvr/vr_fidelity_levels_override.csv" <<EOF
hlvr,default,vr_msaa,vr_render_target_scale,min_gpu_memory,min_width,min_height,
0,,$MSAA,1.00,,,,
1,,$MSAA,1.00,,,,
2,1,$MSAA,1.00,,,,
3,,$MSAA,1.00,,,,
4,,$MSAA,1.00,,,,
5,,$MSAA,1.00,,,,
6,,$MSAA,1.00,,,,
7,,$MSAA,1.00,,,,
8,,$MSAA,1.00,,,,
end,,,,,,,
EOF
fi

cat > "$GAME_DIR/hlvr/cfg/autoexec.cfg" <<EOF
echo "=== PICO ALYX S5 PARITY AUTOEXEC ==="
sv_cheats 1
sv_pausable 0
hlvr_pause_after_loadsavegame 0
hlvr_pause_after_realmap 0
hlvr_menu_pause_main_menu 0
disableactivatepause 1
start_paused 0
unpause
fadein
sv_autosave 1
save_screenshot 1
autosave_fully_async 1

host_timescale 1
host_framerate 0
host_force_frametime_to_equal_tick_interval 0
engine_vr_max_ticks_to_simulate $MAX_TICKS

vr_companion_window_force_off 1
vr_target_fps $TARGET_FPS
vr_fidelity_level_auto $FIDELITY_AUTO
vr_fidelity_level_spew 0
vr_fidelity_target_extra_ms $FIDELITY_EXTRA_MS
vr_force_native_resolution_for_invisible_hands 0
vr_foveation_disable_for_invisible_hands 0

vr_msaa $MSAA
r_post_fxaa $POST_FXAA
vr_custom_msaa_resolve $CUSTOM_RESOLVE
vr_render_tiler_mode 1
vr_depth_prepass $DEPTH_PREPASS
vr_fdm $VR_FDM
fove_square $FOVE_SQUARE

vr_stencil_hidden_pixels 1
vr_hidden_pixels_use_depth 1
sc_bounds_group_cull 1
sc_perdrawculling 1

r_shadows $SHADOWS_EN
r_mixed_shadows 0
r_high_quality_shadows 0
vr_allow_time_sliced_shadow_map_rendering 1
vr_enable_cached_lights $CACHED_LIGHTS
vr_shadow_map_culling 1
r_mixed_shadows_max_important_shadow_casters 0
vr_single_light_fast_path_sun_cascade_0_texels_per_world $SUN_CASCADE0
vr_single_light_fast_path_sun_cascade_1_texels_per_world $SUN_CASCADE1
sc_disable_spotlight_shadows $DISABLE_SPOT_SHADOWS

r_translucent 1
r_drawsprites 1
r_indirect_specular_force_scale $INDIRECT_SPEC
vr_aoproxy_enable $AOPROXY_EN
vr_aoproxy_stencil_hidden_pixels 1
r_aoproxy_cull_dist 10
r_ssao 0
r_ssr 0
r_bloom_compute 0
r_post_bloom_kawase_steps 2
r_particle_max_detail_level 0
cl_particle_max_count 512
r_particle_max_draw_distance 1800
cl_particle_fallback_base 4
cl_particle_fallback_multiplier 2
volume_fog_disable $VOL_FOG_DISABLE
volume_fog_clipmaps_enabled 0
vr_enable_volume_fog $VR_EN_VOL_FOG

cl_phys_sleep_enable 1
sv_phys_sleep_enable 1
vr_hand_cloth_collider 0
vr_held_object_use_particle_glow 0
cl_ragdoll_limit 2
g_ragdoll_maxcount 2
cloth_rigid_update 1
r_texture_stream_max_resolution $MAX_TEX_RES
r_max_texture_pool_size $TEX_POOL_MB
r_texture_pool_size $TEX_POOL_MB
r_texture_stream_resolution_bias_min 1.0
r_texture_stream_throttle_count $TEX_THROTTLE_COUNT
r_texture_stream_throttle_amount $TEX_THROTTLE_MB
r_texture_stream_throttle_count_over_budget $TEX_THROTTLE_OVER
r_texture_pool_increase_rate 512.0
r_texture_eager_eviction 0
r_texture_budget_dynamic 1
r_texture_stream_mip_bias $MIP_BIAS
r_texturefilteringquality $ANISO_QUAL
r_texture_nonstreaming_load 1
r_texture_hookup_uses_threadpool 1

r_vulkan_reorder_submissions 1
vulkan_batch_submits 1
r_defer_async_texture_updates 0

closecaption 1
cc_subtitles 1
hlvr_closed_caption_type 1
cc_lang $HLVR_LANG
EOF
if [ "$VOL_FOG_DECKARD" = "1" ]; then
    cat >> "$GAME_DIR/hlvr/cfg/autoexec.cfg" <<EOF
volume_fog_width $VOL_FOG_W
volume_fog_height $VOL_FOG_H
volume_fog_depth $VOL_FOG_D
EOF
fi
if [ -n "$FAST_HOLOGRAM" ]; then
    printf 'vr_fast_hologram %s\n' "$FAST_HOLOGRAM" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
fi
if [ -n "$LOD_SCALE" ]; then
    printf 'sc_lod_distance_scale_override %s\n' "$LOD_SCALE" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
fi
if [ -n "$FOVE_LEVEL" ]; then
    printf 'fove_level %s\n' "$FOVE_LEVEL" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
fi
if [ -n "$FOVE_INNER" ]; then
    printf 'fove_radial_inner %s\n' "$FOVE_INNER" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
fi
if [ -n "$FOVE_OUTER" ]; then
    printf 'fove_radial_outer %s\n' "$FOVE_OUTER" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
fi
if [ -n "$FOVE_MIN" ]; then
    printf 'fove_radial_min %s\n' "$FOVE_MIN" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
fi
REPROJ_ARGS=""
if [ -n "$REPROJ_CPU_AUTO" ]; then
    printf 'vr_reprojection_cpu_auto %s\n' "$REPROJ_CPU_AUTO" >> "$GAME_DIR/hlvr/cfg/autoexec.cfg"
    REPROJ_ARGS="+vr_reprojection_cpu_auto $REPROJ_CPU_AUTO"
fi
DECOUPLE_ARGS=""
if [ "$DECOUPLE_TICK" = "1" ]; then
    DECOUPLE_ARGS="-dev +vr_decouple_tick_rate_and_display_rate 1"
fi

PRELOAD_ARGS=""
if [ "$PRELOAD_TEX" = "1" ]; then
    PRELOAD_ARGS="-preloadtextures"
fi

PICO_EXEC="$NATIVE_LIB_DIR/libpico_exec.so"
LD_LINUX="$NATIVE_LIB_DIR/libld_linux.so"
HLVR_BIN="$BIN_DIR/hlvr"

if [ ! -x "$PICO_EXEC" ] || [ ! -x "$LD_LINUX" ] || [ ! -x "$HLVR_BIN" ]; then
    set_boot_stage "ERR:RUNTIME_CORRUPT|missing_exec"
    echo "[PLyx] FATAL: Missing executable(s): exec=$PICO_EXEC ld=$LD_LINUX hlvr=$HLVR_BIN" >&2
    exit 12
fi

set_boot_stage "4/5 启动 Source 2 引擎与 OpenVR 桥接..."
echo "[PLyx][S5] Preset: ${PICO_EYE_WIDTH:-2176}x${PICO_EYE_HEIGHT:-2016} MSAA=${MSAA}x FXAA=$POST_FXAA resolve=$CUSTOM_RESOLVE prepass=$DEPTH_PREPASS aniso=$ANISO_QUAL mip=$MIP_BIAS tex_max=$MAX_TEX_RES pool=${TEX_POOL_MB}M preload_tex=$PRELOAD_TEX auto_fid=$FIDELITY_AUTO scale_mode=$MIN_SCALE_MODE extra_ms=$FIDELITY_EXTRA_MS FDM=$VR_FDM tile=${TU_FDM_MAX_TILE_DIM:-unset} max_frag_area=${TU_FDM_MAX_FRAG_AREA:-unset} fove_radial=${FOVE_INNER:-def}..${FOVE_OUTER:-def} shad=$SHADOWS_EN sun=$SUN_CASCADE0 sun1=$SUN_CASCADE1 spot=$SPOTLIGHT_SHADOWS cachel=$CACHED_LIGHTS fholo=${FAST_HOLOGRAM:-def} ao=$AOPROXY_EN vfog=${VOL_FOG_DECKARD}(${VOL_FOG_W}x${VOL_FOG_H}x${VOL_FOG_D}) lod=${LOD_SCALE:-def} ${PICO_REFRESH_HZ:-72}Hz TU_DEBUG=$TU_DEBUG map=$MAP_ARG load=${LOAD_SAVE:-none} subtitles=$HLVR_LANG preload=$PRELOAD_LIST"
cd "$GAME_DIR"

if [ -n "$LOAD_SAVE" ]; then
    set -- +map "$MAP_ARG" +load "$LOAD_SAVE"
else
    set -- +map "$MAP_ARG"
fi

# shellcheck disable=SC2086
exec "$PICO_EXEC" "$LD_LINUX" \
    --library-path "$LIB_PATH" \
    --preload "$PRELOAD_LIST" \
    "$HLVR_BIN" \
    -vr \
    -vulkan \
    -game hlvr \
    -novid \
    $PRELOAD_ARGS \
    -maxtextureres "$MAX_TEX_RES" \
    +hl_vr_intro_always 0 \
    +host_timescale 1 \
    +host_framerate 0 \
    +host_force_frametime_to_equal_tick_interval 0 \
    +engine_vr_max_ticks_to_simulate "$MAX_TICKS" \
    +vr_target_fps "$TARGET_FPS" \
    $REPROJ_ARGS \
    $DECOUPLE_ARGS \
    +vr_custom_resolve_depth 0 \
    +vr_enable_depth_resolve 0 \
    +vr_symmetric_fov 0 \
    +vr_fdm "$VR_FDM" \
    +fove_square "$FOVE_SQUARE" \
    $FOVE_LEVEL_ARGS \
    $FOVE_RADIAL_ARGS \
    +vr_msaa "$MSAA" \
    +r_post_fxaa "$POST_FXAA" \
    +vr_custom_msaa_resolve "$CUSTOM_RESOLVE" \
    +vr_depth_prepass "$DEPTH_PREPASS" \
    +r_texturefilteringquality "$ANISO_QUAL" \
    +r_texture_stream_mip_bias "$MIP_BIAS" \
    +r_indirect_specular_force_scale "$INDIRECT_SPEC" \
    +xen_foliage_clientanim 0 \
    +r_grass_quality 0 \
    +sc_force_lod_level -1 \
    +sc_lod_distance_scale_override "${LOD_SCALE:--1}" \
    +mat_dof_enabled 0 \
    +snd_mixahead 0.050 \
    -language "$HLVR_LANG" \
    -textlanguage "$HLVR_LANG" \
    +cl_language "$HLVR_LANG" \
    +closecaption 1 \
    +cc_subtitles 1 \
    +hlvr_closed_caption_type 1 \
    +cc_lang "$HLVR_LANG" \
    +default_enabled_addons_list "" \
    "$@" \
    $EXTRA_ARGS
