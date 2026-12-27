# WinFerry User Manual

This manual covers building, installing, running, configuring, and troubleshooting WinFerry
on a Linux host with a Windows 10 KVM/QEMU guest.

## 1. What WinFerry Does

WinFerry forwards individual Windows application windows to Linux as native GTK4 windows.
The Windows guest agent captures each window on its own (no desktop/screen capture) and
publishes frames and events through a shared-memory ring in guest RAM. The Linux client maps
the QEMU guest RAM `memfd` through a privileged helper, renders each window as an independent
GTK4 toplevel, and sends mouse, keyboard, IME, and clipboard data back to `SendInput` in the
guest.

The Linux implementation is pure C17 + GTK4/GLib/GIO. The Windows agent is C++20 and is the
only C++ component.

## 2. Host Requirements

- Linux desktop with GTK4/GLib/GIO runtime libraries.
- Build tools: CMake, a C17 compiler (GCC/Clang), pkg-config, and Ninja or Make.
- `libvirt` (`virsh`) and QEMU with a Windows 10 guest using a `memory-backend-memfd`
  memory backend.
- QEMU Guest Agent installed and running inside the Windows guest (for QGA file/exec access
  and interactive application launching).
- The WinFerry shared-memory helper installed as a root service for the QEMU `memfd`
  handoff. The helper validates the requesting UID, QEMU process/domain, and memfd size
  before sending the descriptor via `SCM_RIGHTS`.

If system GTK4 development headers are missing while GTK4 runtime packages are installed,
prepare a local development sysroot without root:

```bash
./scripts/setup-gtk4-dev-local.sh
```

## 3. Building and Installing

From the repository root:

```bash
./scripts/build-linux.sh
./scripts/install-linux.sh
```

`scripts/linux-env.sh` selects system `pkg-config` first and falls back to `.deps/gtkdev`
when needed. The install script writes:

- `~/.local/bin/winferry-client`
- `~/.local/bin/winferry-control`
- `~/.local/share/applications/winferry-control.desktop`

Install the root helper with:

```bash
./scripts/install-helper.sh
```

The helper service configuration is in `helper/winferry-shm-helper.service`; review its
socket path, allowed UID, VM name, and size bounds before enabling it.

The Windows agent source is `agent-win/src/winferry_agent.cpp` and is built inside the
Windows guest with MinGW-w64. See `docs/DEVELOPMENT.md` for the exact command and deployment
procedure.

## 4. Running the Control Center

Start the unified control center:

```bash
winferry-control
```

It contains three pages:

### Apps

The Apps page runs a PowerShell listing script through QGA and shows:

- Machine-wide Start Menu shortcuts (`ProgramData`).
- Start Menu shortcuts from every user profile under `C:\Users\*`.
- A curated set of built-in Windows tools (PowerShell, PowerShell ISE, Command Prompt,
  Control Panel, File Explorer, Task Manager, Registry Editor, Device Manager, Disk
  Management, Services, Task Scheduler, Event Viewer, Performance Monitor, Computer
  Management, System Information, System Configuration, Disk Cleanup, Optimize Drives,
  Windows Firewall, Windows Features, System Properties, Programs and Features, Power Options,
  Sound, Date and Time, Region, Mouse, Notepad, Paint, Calculator, Snipping Tool, Character
  Map, On-Screen Keyboard, Magnifier, Remote Desktop Connection).
- Built-in shortcuts are materialized under `%ProgramData%\WinFerry\Shortcuts` so they launch
  through the same interactive-session shortcut path as Start Menu entries.

Use the search box to filter by application name, executable, folder, description, or
shortcut path. Select a row with a single click and press Enter, double-click a row, or use
the Launch button. While launching, the control center displays a progress status and
disables the button until the guest reports the new foreground window. The launched window
then appears as an independent WinFerry window if window forwarding is enabled.

The **Window Forwarding: on/off** toggle starts/stops the forwarding client. Turning it off
leaves applications running inside the Windows guest desktop without forwarding them.

### USB Passthrough

The USB page lists host USB devices from `/sys/bus/usb/devices` and shows whether each device
is currently attached to the guest. Use the **Forward** checkbox to immediately attach or
detach a device via libvirt/QEMU `usb-host`. Use **Auto-forward** to persist a rule so the
device is attached automatically when plugged in.

- Rules match by serial number first, otherwise by VID:PID plus product name.
- Devices with saved rules remain visible in the list even when unplugged so rules can be
  reviewed or deleted.
- The control center must stay running for insertion-time auto-forwarding.
- Stale/missing `hostdev` entries can be cleaned up from the USB page.
- Do not enable competing `winferry-*-host-attach` services at the same time.

### Settings

Settings edits:

- Libvirt domain name (for example `win10-phys`).
- Repository directory (used to locate helper scripts and build artifacts).
- Window forwarding enabled by default when launching apps.
- Native Windows titlebar mode (`--windows-titlebar` for the client).
- **Forward all Windows windows** (`--forward-all` for the client): ignores title/class match
  terms and forwards every eligible normal top-level Windows window, including console windows.
- Minimize the control center after launching an application.
- **Global shortcut launch**: choose a Windows application from the app list, record a shortcut
  (for example `<Control><Alt>k`), and enable global shortcut launching. The control center
  registers a GNOME custom keybinding that runs `winferry-control --launch-hotkey`; the
  shortcut launches the selected application and starts the forwarding client even when the
  control center window is closed.

Changing the titlebar mode, the forward-all switch, or the VM name restarts a running
forwarding client automatically.

## 5. Forwarding Client

`winferry-client` is normally managed by `winferry-control`, but can be run directly for
debugging:

```bash
winferry-client --match notepad --domain win10-phys
winferry-client --match notepad --domain win10-phys --windows-titlebar
```

Typical options:

- `--match SUBSTR`: forward windows whose title/class contains `SUBSTR`.
- `--match-file PATH`: load match terms from a file; the control center maintains
  `~/.config/winferry-appcenter/match_terms.txt` and launches matching apps with it.
- `--forward-all`: ignore title/class match filters and forward every eligible normal
  top-level Windows window.
- `--domain NAME`: libvirt domain name of the Windows VM.
- `--windows-titlebar`: borderless host window that displays the complete Windows window
  including its own titlebar and menu bar.

Only one forwarding client can consume the guest rings at a time. `winferry-client` enforces
this with an exclusive lock in `~/.local/state/winferry-appcenter/client.lock`: a second
instance logs "another winferry-client instance is already running" and exits immediately.
`winferry-control` also scans running processes and adopts or stops existing clients (even a
manually started one missing from `client.pid`) before launching a managed instance, so two
clients never create duplicate host windows for the same Windows HWND.

### Rendering and Resize Behavior

- Application launch from the control center or global shortcut uses the forwarding client's
  local Unix socket and the guest agent's direct `ShellExecuteExW` path; the legacy QGA
  scheduled-task launcher remains only as a fallback when the client is not running/ready.
- Application metadata/icons are written asynchronously under
  `C:\Windows\Temp\winferry-apps\` on the guest and fetched off the GTK main thread after
  the window is presented, so taskbar identity work never delays first display.
- The host window border follows the pointer/compositor immediately.
- Windows window geometry is synchronized through shared-memory commands. Bursty resize
  targets are coalesced so the Windows window jumps to the newest requested size instead of
  chasing stale intermediate sizes.
- Normal windows use a fixed monitor-sized WGC frame pool; resizing does not rebuild the
  capture pool for every pointer step. Maximized windows and popup menus use single-window
  `PrintWindow` capture so no other window (for example a dialog) is duplicated into the
  parent frame.
- During a live resize, if the guest frame has not caught up with the host window yet, the
  old pixels are displayed at their original 1:1 size anchored top-left; the not-yet-updated
  area is left blank (white) instead of stretching the old image. Once the frame matches the
  window, it is displayed pixel-exact.
- Linux-native titlebar mode removes only the Windows titlebar and keeps the Windows menu
  bar plus client area. `--windows-titlebar` mode displays the complete visible Windows window.
- Maximize/restore and fullscreen transitions are synchronized both ways between the guest
  and host, including host-initiated unmaximize or tiling/snapping. When a Linux window is
  maximized or fullscreen, the agent temporarily turns on Windows taskbar auto-hide so the
  guest work area becomes the full monitor and the frame matches 1:1 without vertical
  stretching. The original taskbar state is restored when the window is restored or closed,
  when the client exits or stops responding, or when the agent is terminated/restarted (a
  detached watchdog also restores it if the agent is killed abruptly).
- The 1 px Windows window border is part of the canonical DWM visible-frame crop and is
  always written with opaque alpha, so it remains visible and consistent across WGC and
  PrintWindow capture states instead of disappearing or blending into the desktop.
- Windows resize restrictions are honored: fixed-size dialogs (no `WS_THICKFRAME`) are
  non-resizable on Linux, and `WM_GETMINMAXINFO` tracking limits are propagated so resizable
  windows cannot be shrunk below their Windows minimum size or enlarged beyond their maximum.
  The Windows agent also rejects fixed-window size changes and clamps `SetWindowPos` requests.

### Popups, Input, and Clipboard

- Win32 popup menus, ComboBox dropdowns, and MFC owned popups are rendered as square
  `GtkPopover` surfaces positioned in owner-relative coordinates. Mouse, buttons, and wheel
  events are forwarded to the popup and translated back to owner-client coordinates.
- IBus/libpinyin input composition is supported; the candidate window is anchored to the
  Windows caret rectangle reported by the guest.
- Keyboard, mouse, wheel, and focus events are sent through the shared input ring and
  injected with `SendInput`.
- Plain-text clipboard sync is bidirectional and supports Chinese UTF-8.

### Taskbar Name and Icon

The Windows agent exports each process's executable display name and extracted icon. The
client creates matching desktop/icon assets under `~/.local/share/applications` and
`~/.local/share/icons/hicolor/64x64/apps` and sets the wayland `xdg_toplevel.app_id` to
`winferry-<executable>` (for example `winferry-notepad`). GNOME/Ubuntu taskbars therefore
show the Windows application's own name and icon. Dialogs share the identity of their
process/parent application.

## 6. Configuration and File Locations

- Main config: `~/.config/WinFerry/winferry.conf` (`GKeyFile`, sections `[general]`,
  `[launch]`, `[usb]`).
- Match terms: `~/.config/winferry-appcenter/match_terms.txt` (kept for compatibility).
- Client state/log: `~/.local/state/winferry-appcenter/client.log`, `client.pid`, the
  single-instance lock `client.lock`, and the control-center IPC socket `client.sock`.
- Guest taskbar lease state (temporary): `C:\Windows\Temp\winferry-taskbar-state.txt`;
  removed after the taskbar is restored.
- Generated app desktop entries/icons: `~/.local/share/applications/winferry-*.desktop`,
  `~/.local/share/icons/hicolor/64x64/apps/winferry-*.png`.

## 7. Troubleshooting

### No windows appear

- Confirm the forwarding client is running (`pgrep -a winferry-client`) and only one
  instance is active.
- Check `~/.local/state/winferry-appcenter/client.log` for `window add`, `STATUS`, or
  connection errors.
- Ensure the guest agent is running and its PID matches the control block's `agent_pid`.

### Starting an application fails

- Verify QGA works from the host (`virsh qemu-agent-command ...`).
- Ensure the Windows guest has enough free disk space on `C:` for scheduled-task creation
  and logs.
- The control center suppresses PowerShell CLIXML progress noise and reports `ERR:` details
  when launch/registration fails.

### Window resize lags or leaves blank areas

- Brief blank areas during active resizing are expected by design: stale content is not
  stretched. Content fills in when the Windows frame for the new size arrives.
- Heavy Windows applications may take longer to repaint; reducing simultaneous resizes or
  closing resource-heavy apps helps.
- Check client log `STATUS` lines for frame rate/dropped/skipped counters.

### Copy/paste does not work

- Both sides exchange UTF-8 text in a dedicated shared slot (`WF_CLIP_OFF`). Re-focus the
  source/target window and retry; ensure the Windows agent clipboard thread is running.

### USB device not found or auto-forward not firing

- Ensure the control center is running and the device is visible in the USB page.
- Check the persisted `autoRules` entry in the config and host `/sys/bus/usb/devices`.
- Remove stale hostdev entries before re-attaching.

### GPU virtualization notes

See `docs/GPU-VIRTUALIZATION.md` for the virtio-gpu Venus + vgpu3d shared-GPU preparation
plan. Windows 10 does not support vgpu3d; Windows 11 x64 and host-side preparation are
required.

## 8. Uninstalling / Cleaning Up

- Remove `~/.local/bin/winferry-client`, `~/.local/bin/winferry-control`, and the desktop
  entry installed by `scripts/install-linux.sh`.
- Disable/remove the helper service installed by `scripts/install-helper.sh` if no longer
  needed.
- Remove `~/.config/WinFerry`, `~/.config/winferry-appcenter`, and generated
  `winferry-*.desktop`/icon files if desired.

For architecture and development details, see `README.en.md`, `docs/ARCHITECTURE.md`,
`docs/PROTOCOL.md`, `docs/CODE-READING.md`, and `docs/DEVELOPMENT.md`.
