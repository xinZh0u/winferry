#!/bin/bash
# Restart winferry-agent.exe inside the running Windows guest via QGA (interactive admin task WinFerryAgent).
# Usage: restart-guest-agent.sh [libvirt-domain]   (default: win10-phys)
export LC_ALL=C
DOMAIN="${1:-win10-phys}"
CMD='{"execute":"guest-exec","arguments":{"path":"powershell.exe","arg":["-NoProfile","-Command","Stop-ScheduledTask -TaskName WinFerryAgent -ErrorAction SilentlyContinue; Stop-Process -Name winferry-agent -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 700; Start-ScheduledTask -TaskName WinFerryAgent"],"capture-output":false}}'
timeout 8 virsh qemu-agent-command "$DOMAIN" "$CMD" >/dev/null && echo "requested winferry-agent restart in guest $DOMAIN" || { echo "failed to talk to guest agent ($DOMAIN)"; exit 1; }
