#!/bin/bash
set -euo pipefail
filtered=()
while [ "$#" -gt 0 ]; do
  case "$1" in
    -Wl,--version-script)
      shift
      filtered+=("-Wl,--version-script=$1")
      ;;
    -Wl,-rpath,/Users/*|-Wl,-rpath-link,/Users/*)
      ;;
    *)
      filtered+=("$1")
      ;;
  esac
  shift
done
exec /opt/homebrew/bin/zig c++ -target aarch64-linux-gnu.2.38 "${filtered[@]}"
