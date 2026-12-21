#!/bin/bash
# Source this file before running cmake/meson/gcc when GTK4 development files are not installed
# system-wide. The local sysroot can be created without root by scripts/setup-gtk4-dev-local.sh.
# Usage: source scripts/linux-env.sh
_WF_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if ! pkg-config --exists gtk4 2>/dev/null; then
    if [ -d "$_WF_ROOT/.deps/gtkdev/usr/lib/x86_64-linux-gnu/pkgconfig" ]; then
        export PKG_CONFIG_SYSROOT_DIR="$_WF_ROOT/.deps/gtkdev"
        export PKG_CONFIG_PATH="$_WF_ROOT/.deps/gtkdev/usr/lib/x86_64-linux-gnu/pkgconfig:$_WF_ROOT/.deps/gtkdev/usr/share/pkgconfig"
    else
        echo "GTK4 dev files not found. Install with: sudo apt install libgtk-4-dev" >&2
        echo "or run scripts/setup-gtk4-dev-local.sh first." >&2
    fi
fi
unset _WF_ROOT
