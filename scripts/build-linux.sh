#!/bin/bash
# Build the native GTK4/C Linux programs (winferry-client and winferry-control).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$ROOT/scripts/linux-env.sh"
if ! pkg-config --exists gtk4 2>/dev/null; then
    echo "gtk4 pkg-config not available; cannot build." >&2
    exit 1
fi
cmake -S "$ROOT/linux" -B "$ROOT/linux/build" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT/linux/build"
echo "Built:"
echo "  $ROOT/linux/build/winferry-client"
echo "  $ROOT/linux/build/winferry-control"
