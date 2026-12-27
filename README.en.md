# WinFerry

WinFerry forwards individual application windows from a Windows 10 KVM/QEMU virtual
machine to the Linux desktop as independent native GTK4 windows. Frames and input travel
through a shared-memory channel between the Windows guest agent and a pure C17/GTK4 Linux
client; no RDP/SPICE display transport is involved.

中文 README: [README.md](README.md) · English manual: [docs/MANUAL.en.md](docs/MANUAL.en.md)

## Components

| Component | Stack | Role |
| --- | --- | --- |
| `winferry-control` | C17 + GTK4/GLib/GIO | Unified control center with **Apps**, **USB Passthrough**, and **Settings** pages |
| `winferry-client` | C17 + GTK4/GLib/GIO | Standalone forwarding client: GTK4 windows, input/IME, popup menus, clipboard, live resize, per-app taskbar identity |
| `winferry-core` | C17 + GLib/GIO | Shared static library: protocol helpers, guest-memory rings, QGA, JSON, config, process/utility helpers |
| `winferry-agent` | C++20 (Win32 + WGC + WinRT + D3D11) | Windows guest agent: window tracking, frame capture, `SendInput`, clipboard, app identity/icon export, command/event rings |
| `winferry-shm-helper` | C (root service) | Exchanges the QEMU guest RAM `memfd` with unprivileged clients over a Unix socket using `SCM_RIGHTS` |

The Linux tools are written entirely in C17 with GTK4/GLib/GIO. The Windows agent is the
only C++ module in the project. The legacy Qt tools and Python prototype have been removed;
this repository contains the current implementation only.

## Features

- **Shared-memory window forwarding**: Windows Graphics Capture (WGC) → AWE locked pages →
  QEMU guest RAM `memfd` → Linux direct mapping. Normal windows use a fixed monitor-sized
  WGC frame pool that is never recreated for ordinary resizes; maximized windows and menu
  popups use single-window `PrintWindow` so no screen-wide capture or cross-window duplication
  occurs.
- **Fast application launch**: the control center sends a launch request over the client's
  local Unix socket (`~/.local/state/winferry-appcenter/client.sock`) and the guest agent
  executes `ShellExecuteExW` directly in its interactive admin session, avoiding the slow
  QGA → Session-0 PowerShell → scheduled-task round trip; the client is started first so the
  launch socket is ready.
- **Non-blocking app identity/icons**: metadata/icons are generated asynchronously on the
  agent (in `C:\Windows\Temp\winferry-apps`, not the slow D: FUSE share) and fetched on a
  client worker thread after the window is already presented.
- **Unified control center**:
  - **Apps**: enumerates machine-wide and all-user Windows Start Menu shortcuts plus curated
    built-in Windows applications (PowerShell, Command Prompt, Control Panel, Device Manager,
    Disk Management, Services, Task Scheduler, System Information, Control Panel applets, and
    more). Supports search/filtering, single-click selection, double-click/Enter launching, and
    launches applications inside a separate WinFerry forwarded window.
  - **USB passthrough**: lists host USB devices, live-attaches/detaches them to the VM through
    `virsh`/QEMU `usb-host`, cleans up stale hostdev entries, and persists automatic-forward
    rules (matched by serial first, then VID:PID + product). Unplugged rule devices remain
    visible so rules can be reviewed or removed.
  - **Settings**: libvirt domain name, repository directory, window-forwarding toggle, native
    Windows titlebar mode, a "forward all Windows windows" switch (ignores application match
    terms), minimize-on-launch behavior, and an optional global shortcut that launches a
    selected Windows application through GNOME custom keybindings (works even when the control
    center window is closed).
- **Forwarding client**:
  - Linux-native titlebars by default; `--windows-titlebar` renders a borderless host window
    showing the full Windows titlebar and menu bar.
  - Linux-native mode preserves the Windows menu bar and client area while removing only the
    Windows titlebar; maximized frames and menu offsets stay pixel-exact.
  - Live resize keeps the host window responsive, coalesces to the newest target, and avoids
    feedback loops. Lagging guest frames are never stretched: during resize, stale pixels are
    drawn 1:1 at the top-left and unfilled areas remain blank until a matching frame arrives.
  - Maximize/restore and maximize/fullscreen transitions stay synchronized in both directions
    with Windows, including host-initiated unmaximize and snapped/tiled edge sizes. While a
    forwarded window is maximized or fullscreen, the agent temporarily enables Windows taskbar
    auto-hide so the guest work area becomes the full monitor (1920x1080 instead of 1920x1040);
    the original taskbar state is restored on restore/close, client exit/disconnect, or agent
    termination/restart, and frames are never non-uniformly stretched.
  - The visible DWM window frame is cropped canonically and forced opaque, so the 1 px window
    border stays visible on normal windows and is not blended away by WGC alpha artifacts.
  - Window resize constraints are respected: fixed dialogs cannot be resized, and Windows
    minimum/maximum tracking sizes from `WM_GETMINMAXINFO` are enforced on the Linux host.
  - Popup menus (`#32768`), ComboBox drop-downs (`ComboLBox`), and MFC owned popups are
    rendered as square `GtkPopover` surfaces with forwarded mouse/wheel input.
  - IBus/libpinyin composition with the candidate window anchored to the Windows caret;
    keyboard shortcuts and mouse/wheel input are forwarded through `SendInput`.
  - Bidirectional plain-text clipboard sync, including Chinese UTF-8.
  - Per-application Wayland taskbar identity: the agent exports the Windows executable display
    name and icon; the client creates matching desktop/icon assets and sets each window's
    `xdg_toplevel.app_id` (for example `winferry-notepad`) so GNOME shows the Windows
    application's name and icon rather than a generic gear.

## Directory Layout

```text
winferry/
├── linux/
│   ├── CMakeLists.txt
│   ├── core/                 # winferry-core shared C library
│   ├── client/               # winferry-client forwarding client
│   ├── control/              # winferry-control unified GTK4 control center
│   └── README.md
├── agent-win/src/winferry_agent.cpp  # Windows agent (C++20)
├── protocol/winferry_protocol.h      # Shared-memory protocol header (C/C++)
├── helper/winferry-shm-helper.c      # Root memfd helper
├── scripts/                          # Build/install/helper/GPU preparation scripts
├── docs/                             # Architecture, protocol, development, code reading, manual, GPU guide
├── README.md                         # Chinese README
└── README.en.md                      # English README (this file)
```

## Quick Start (Linux host)

### Requirements

- A Linux desktop with GTK4, GLib/GIO, and CMake/Ninja or Make.
- `libvirt`/`virsh`, QEMU with a Windows 10 guest, and the QEMU Guest Agent installed and
  running in the guest.
- The root shared-memory helper installed (see `docs/MANUAL.en.md`).

### Build

```bash
git clone <your-repository> winferry
cd winferry
./scripts/build-linux.sh
```

If system GTK4 development headers are unavailable but GTK4 runtime libraries are installed,
fetch the local development sysroot once without root:

```bash
./scripts/setup-gtk4-dev-local.sh
```

`scripts/linux-env.sh` prefers system `pkg-config` and falls back to `.deps/gtkdev`.

### Install

```bash
./scripts/install-linux.sh
```

This installs `~/.local/bin/winferry-client` and `~/.local/bin/winferry-control`, plus the
desktop launcher `~/.local/share/applications/winferry-control.desktop`.

### Run

```bash
winferry-control
```

The control center starts or reuses `winferry-client` according to Settings. For direct
client debugging:

```bash
winferry-client --match notepad --domain win10-phys --windows-titlebar
```

Only one forwarding client can consume the shared agent rings at a time: `winferry-client`
holds an exclusive `client.lock` and exits if another instance is already running, while
`winferry-control` detects/adopts unmanaged client processes (scanning `/proc` as a fallback
when `client.pid` is stale) and stops all existing clients before restarting with new
settings. See [docs/MANUAL.en.md](docs/MANUAL.en.md) for the complete usage and troubleshooting
guide.

## Documentation

- [docs/MANUAL.en.md](docs/MANUAL.en.md) — English user manual and operations guide
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — architecture and data flow (Chinese)
- [docs/PROTOCOL.md](docs/PROTOCOL.md) — shared-memory protocol specification (Chinese)
- [docs/CODE-READING.md](docs/CODE-READING.md) — detailed code reading guide (Chinese)
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) — development, build, and debugging guide (Chinese)
- [docs/GPU-VIRTUALIZATION.md](docs/GPU-VIRTUALIZATION.md) — GPU virtualization preparation (Chinese)

## Security Model

`winferry-shm-helper` runs as a privileged service because it exports a QEMU `memfd` to an
unprivileged desktop user. It validates the peer UID, the QEMU process command line/domain,
and the size range of the memory backend before sending the descriptor. Keep the helper
socket private (default runtime directory) and do not expose it on a public network path.

## License

See [LICENSE](LICENSE).
