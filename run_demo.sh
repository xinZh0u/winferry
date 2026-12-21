#!/bin/bash
# WinFerry Phase-1 demo launcher (GTK4 client).
# Usage: ./run_demo.sh [--match Notepad] [--windows-titlebar] [--test-text "中文测试"]
#   default: Linux native titlebar + guest client area
#   --windows-titlebar: undecorated Linux window + full Windows window (Windows titlebar)
set -e
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR/host"
export GDK_BACKEND="${GDK_BACKEND:-wayland}"
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-0}"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}"
export DISPLAY=
export GTK_IM_MODULE="${GTK_IM_MODULE:-ibus}"
if [ "$#" -eq 0 ]; then
  set -- --match Notepad
fi
exec /usr/bin/python3 -m winferry.phase1_demo "$@"
