#!/usr/bin/env bash
set -euo pipefail

# Filter out --fix-cortex-a53-843419 which rustc adds for aarch64-unknown-linux-gnu
# but Zig 0.17's lld driver rejects as an unsupported linker arg (irrelevant on Oryon/Snapdragon XR2+ Gen 3).
args=()
for arg in "$@"; do
    case "$arg" in
        -Wl,--fix-cortex-a53-843419|--fix-cortex-a53-843419)
            continue
            ;;
        *)
            args+=("$arg")
            ;;
    esac
done

exec /opt/homebrew/bin/zig cc -target aarch64-linux-gnu.2.38 "${args[@]}"
