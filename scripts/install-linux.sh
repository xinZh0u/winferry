#!/bin/bash
# Build and install the native GTK4/C programs into ~/.local/bin and register the unified
# control-center desktop entry. Removes obsolete separate Qt tool desktop entries.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
"$ROOT/scripts/build-linux.sh"
BIN="$HOME/.local/bin"
APPS="$HOME/.local/share/applications"
mkdir -p "$BIN" "$APPS"
install -m 755 "$ROOT/linux/build/winferry-client" "$BIN/winferry-client"
install -m 755 "$ROOT/linux/build/winferry-control" "$BIN/winferry-control"
cat > "$APPS/winferry-control.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=WinFerry 控制中心
Comment=WinFerry 应用启动、USB 直通与设置（窗口转发客户端独立运行）
Exec=$BIN/winferry-control
Terminal=false
Categories=Utility;System;
StartupNotify=true
DESKTOP
rm -f "$APPS/winferry-appcenter.desktop" "$APPS/winferry-usbhost.desktop"
echo "Installed: $BIN/winferry-control, $BIN/winferry-client"
echo "Desktop entry: $APPS/winferry-control.desktop"
