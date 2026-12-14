#!/usr/bin/env bash
exec /opt/homebrew/bin/zig cc -target aarch64-linux-gnu.2.38 "$@"
