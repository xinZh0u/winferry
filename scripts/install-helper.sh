#!/bin/bash
# Install the WinFerry shared-memory helper as a root systemd service.
# Needs sudo/root once. The helper only hands out the guest RAM memfd fd to uid 1000
# for qemu-system-x86_64 with cmdline guest=win10-phys or guest=win11-phys.
set -euo pipefail
if [ "$(id -u)" != "0" ]; then echo "run with sudo: sudo $0"; exit 1; fi
SRC="$(cd "$(dirname "$0")/.." && pwd)"
BIN=/usr/local/libexec/winferry-shm-helper
UNIT=/etc/systemd/system/winferry-shm-helper.service
install -d -m 755 /usr/local/libexec
gcc -O2 -Wall -o "$BIN" "$SRC/helper/winferry-shm-helper.c"
chmod 755 "$BIN"
install -m 644 "$SRC/helper/winferry-shm-helper.service" "$UNIT"
systemctl daemon-reload
systemctl enable winferry-shm-helper.service
# Restart even if the service was already active: ExecStart may have changed.
systemctl restart winferry-shm-helper.service
sleep 0.5
systemctl --no-pager --full status winferry-shm-helper.service | head -8
ls -l /run/winferry/shm-helper.sock
echo "OK: helper installed. Clients (uid 1000) can request memfd for guest=win10-phys,win11-phys."
