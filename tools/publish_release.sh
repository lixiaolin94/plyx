#!/usr/bin/env bash
# tools/publish_release.sh — Local deterministic release gate & GitHub Releases publisher.
#
# Verifies build/dist/PLyx-${VERSION_NAME}-release.apk (+ .sha256) against all offline
# hygiene, manifest, launchpad, and zero-Valve-provenance gates, auto-formats structured
# Conventional-Commit release notes (making GitHub Releases the canonical version
# changelog for future GitHub Pages consumption), and uploads artifacts via `gh release`
# when invoked with --publish.
#
# Defaults to --dry-run (safe; never mutates remote releases without --publish).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
VERSION_FILE="$REPO_ROOT/VERSION"

DO_BUILD=0
DO_PUBLISH=0
PRINT_NOTES=0
NOTES_FILE=""

usage() {
  cat <<'EOF'
Usage: bash tools/publish_release.sh [options]

Options:
  --build          Run `./build.sh release` before verifying & publishing
  --notes <file>   Markdown file for GitHub Release notes (default: auto-generated from commits)
  --print-notes    Print the generated/selected Markdown release notes to stdout
  --dry-run        Verify all gates and print release notes + `gh release` command (default)
  --publish        Create or update GitHub Release v<VERSION_NAME> and upload APK + .sha256
  -h, --help       Show this help text
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --build)
      DO_BUILD=1
      shift
      ;;
    --notes)
      if [ $# -lt 2 ]; then
        echo "ERROR: --notes requires a file path" >&2
        exit 2
      fi
      NOTES_FILE="$2"
      shift 2
      ;;
    --print-notes)
      PRINT_NOTES=1
      shift
      ;;
    --dry-run)
      DO_PUBLISH=0
      shift
      ;;
    --publish)
      DO_PUBLISH=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [ ! -f "$VERSION_FILE" ]; then
  echo "ERROR: missing $VERSION_FILE" >&2
  exit 1
fi

# shellcheck disable=SC1090
. "$VERSION_FILE"
if [ -z "${VERSION_NAME:-}" ] || [ -z "${VERSION_CODE:-}" ]; then
  echo "ERROR: VERSION must define VERSION_NAME and VERSION_CODE" >&2
  exit 1
fi

TAG="v${VERSION_NAME}"
APK_NAME="PLyx-${VERSION_NAME}-release.apk"
DIST_DIR="$REPO_ROOT/build/dist"
APK_PATH="$DIST_DIR/$APK_NAME"
SHA_PATH="${APK_PATH}.sha256"

if [ "$DO_BUILD" -eq 1 ]; then
  echo "=== [Release] Building fresh Release APK via ./build.sh release ==="
  bash "$REPO_ROOT/build.sh" release
fi

if [ ! -f "$APK_PATH" ] || [ ! -f "$SHA_PATH" ]; then
  echo "ERROR: missing release artifact(s): $APK_PATH / $SHA_PATH" >&2
  echo "       Run './build.sh release' or re-run with '--build'." >&2
  exit 1
fi

echo "=== [1/5] Verifying SHA-256 sidecar ==="
EXPECTED_SHA="$(awk '{print $1}' "$SHA_PATH")"
if command -v shasum >/dev/null 2>&1; then
  ACTUAL_SHA="$(shasum -a 256 "$APK_PATH" | awk '{print $1}')"
else
  ACTUAL_SHA="$(sha256sum "$APK_PATH" | awk '{print $1}')"
fi
if [ -z "$EXPECTED_SHA" ] || [ "$EXPECTED_SHA" != "$ACTUAL_SHA" ]; then
  echo "ERROR: SHA-256 mismatch for $APK_NAME (expected=$EXPECTED_SHA actual=$ACTUAL_SHA)" >&2
  exit 1
fi
echo "[OK] SHA-256 verified: $ACTUAL_SHA  $APK_NAME"

echo "=== [2/5] Running 12-rule repository linter ==="
python3 "$REPO_ROOT/tools/lint_repo.py"

TMP_OUT="$(mktemp -d "${TMPDIR:-/tmp}/plyx_release_verify.XXXXXX")"
trap 'rm -rf "$TMP_OUT"' EXIT

echo "=== [3/5] Verifying PICO OS 6 Library launchpad contract ==="
python3 "$REPO_ROOT/android/verify_launchpad_contract.py" "$APK_PATH" \
  --pkg org.plyx.runtime \
  --activity org.plyx.runtime.PicoHostActivity \
  --label "PLyx" \
  --json-out "$TMP_OUT/launchpad_contract.json"

echo "=== [4/5] Verifying zero-Valve APK provenance ==="
python3 "$REPO_ROOT/android/verify_apk_provenance.py" "$APK_PATH" "$TMP_OUT/apk_provenance.json"

echo "=== [5/5] Running independent ELF provenance scan ==="
python3 "$REPO_ROOT/tools/qa/elf_audit.py" apkscan "$APK_PATH" > "$TMP_OUT/elf_audit.json"
echo "[OK] elf_audit.py apkscan PASS"

PRERELEASE_FLAG=()
case "$VERSION_NAME" in
  *-alpha*|*-beta*|*-rc*)
    PRERELEASE_FLAG=(--prerelease)
    ;;
esac

generate_release_notes() {
  local out_file="$1"
  local feat_file="$TMP_OUT/notes_feat.md"
  local fix_file="$TMP_OUT/notes_fix.md"
  local other_file="$TMP_OUT/notes_other.md"
  : > "$feat_file"
  : > "$fix_file"
  : > "$other_file"

  local range_label="Recent commits"
  if [ -d "$REPO_ROOT/.git" ] && command -v git >/dev/null 2>&1; then
    local prev_tag=""
    prev_tag="$(git -C "$REPO_ROOT" tag -l 'v*' --sort=-version:refname | grep -Fxv "$TAG" | head -n 1 || true)"
    local log_args=()
    if [ -n "$prev_tag" ]; then
      log_args=("${prev_tag}..HEAD")
      range_label="Changes since \`${prev_tag}\`"
    elif git -C "$REPO_ROOT" show-ref --verify --quiet refs/remotes/origin/main; then
      log_args=("origin/main..HEAD")
      range_label="Changes since \`origin/main\`"
    else
      log_args=(-n 15)
    fi

    while IFS= read -r line; do
      [ -z "$line" ] && continue
      case "$line" in
        feat:*|feat\(*)
          printf -- '- %s\n' "$line" >> "$feat_file"
          ;;
        fix:*|fix\(*|perf:*|perf\(*)
          printf -- '- %s\n' "$line" >> "$fix_file"
          ;;
        *)
          printf -- '- %s\n' "$line" >> "$other_file"
          ;;
      esac
    done < <(git -C "$REPO_ROOT" log --no-merges --format='%s (%h)' "${log_args[@]}" || true)
  fi

  {
    printf '## PLyx %s (versionCode %s)\n\n' "$TAG" "$VERSION_CODE"
    printf '> %s — Target Hardware: **PICO Space Pro (PICO OS 6) ONLY**\n\n' "$range_label"
    if [ -s "$feat_file" ]; then
      printf '### Highlights & Features\n\n'
      cat "$feat_file"
      printf '\n'
    fi
    if [ -s "$fix_file" ]; then
      printf '### Bug Fixes\n\n'
      cat "$fix_file"
      printf '\n'
    fi
    if [ -s "$other_file" ]; then
      printf '### Documentation, QA & Engineering\n\n'
      cat "$other_file"
      printf '\n'
    fi
    cat <<EOF
### Release Artifact & Install

- **APK**: \`${APK_NAME}\` (100% open-source, zero Valve binaries, \`android:debuggable="false"\`)
- **SHA-256**: \`${ACTUAL_SHA}\`

\`\`\`bash
adb install -r --no-incremental ${APK_NAME}
\`\`\`

See \`README.md\` / \`README-CN.md\` for Steam ARM64 depot setup, permissions, and troubleshooting.
EOF
  } > "$out_file"
}

if [ -n "$NOTES_FILE" ]; then
  if [ ! -f "$NOTES_FILE" ]; then
    echo "ERROR: notes file not found: $NOTES_FILE" >&2
    exit 1
  fi
  EFFECTIVE_NOTES="$NOTES_FILE"
else
  EFFECTIVE_NOTES="$TMP_OUT/release_notes.md"
  generate_release_notes "$EFFECTIVE_NOTES"
fi

if [ "$PRINT_NOTES" -eq 1 ] || [ "$DO_PUBLISH" -eq 0 ]; then
  echo ""
  echo "=== Release Notes Preview ($TAG) ==="
  cat "$EFFECTIVE_NOTES"
fi

if [ "$DO_PUBLISH" -eq 0 ]; then
  echo ""
  echo "=== DRY-RUN PASS (all 5 release gates succeeded) ==="
  echo "Tag:        $TAG (${PRERELEASE_FLAG[*]:-stable})"
  echo "Artifacts:  $APK_PATH"
  echo "            $SHA_PATH"
  echo "Command to publish:"
  echo "  gh release create \"$TAG\" \"$APK_PATH\" \"$SHA_PATH\" --title \"PLyx $TAG\" ${PRERELEASE_FLAG[*]:-} --notes-file \"<notes.md>\""
  exit 0
fi

if ! command -v gh >/dev/null 2>&1; then
  echo "ERROR: GitHub CLI 'gh' is required for --publish" >&2
  exit 1
fi

echo "=== Publishing GitHub Release $TAG ==="
if gh release view "$TAG" >/dev/null 2>&1; then
  echo "[Release] Tag $TAG already exists on GitHub Releases; uploading/replacing assets..."
  gh release upload "$TAG" "$APK_PATH" "$SHA_PATH" --clobber
  gh release edit "$TAG" --title "PLyx $TAG" --notes-file "$EFFECTIVE_NOTES" "${PRERELEASE_FLAG[@]}"
else
  gh release create "$TAG" "$APK_PATH" "$SHA_PATH" \
    --title "PLyx $TAG" \
    --notes-file "$EFFECTIVE_NOTES" \
    "${PRERELEASE_FLAG[@]}"
fi

echo "=== RELEASE $TAG PUBLISHED ==="
