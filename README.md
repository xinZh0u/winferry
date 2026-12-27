# WinFerry（窗渡）

把 Windows 10 KVM/QEMU 虚拟机里的应用窗口，作为独立的 Linux（GTK4）桌面窗口透传出来。

## 当前实现

WinFerry 已经切换为原生程序：

| 组件 | 技术栈 | 作用 |
| --- | --- | --- |
| **WinFerry 控制中心** `winferry-control` | 纯 C17 + GTK4/GLib/GIO | 一个统一 UI 程序，包含 **应用 / USB 直通 / 设置** 三个页面 |
| **转发客户端** `winferry-client` | 纯 C17 + GTK4/GLib/GIO | 独立运行，把 Windows 窗口显示为 GTK4 窗口，处理输入、输入法、弹出菜单、剪贴板、实时缩放 |
| **公共核心** `winferry-core` | 纯 C17 + GLib/GIO | 协议、共享内存环、QGA、配置、JSON、子进程工具 |
| **Windows 代理** `winferry-agent` | C++20（项目中唯一 C++ 模块） | Win32 + WGC + WinRT + D3D11：窗口跟踪、抓帧、`SendInput`、剪贴板、命令处理 |
| **共享内存 helper** `winferry-shm-helper` | C | root 系统服务，向客户端转交 QEMU guest RAM memfd |

旧 Qt6 工具和早期 Python 原型已移除；当前主线为纯 C17 + GTK4 的 Linux 工具和 C++20 Windows 代理。English README: [README.en.md](README.en.md)，English manual: [docs/MANUAL.en.md](docs/MANUAL.en.md)。

## 主要能力

- **共享内存窗口透传**：WGC 抓帧 → AWE 物理内存 → QEMU guest RAM memfd → Linux 直接映射，不依赖 RDP/SPICE 画面通道。
- **统一控制中心**：
  - 应用页：通过 QGA 读取 Windows 开始菜单软件，搜索筛选，以独立 WinFerry 窗口启动；顶部有“窗口直通：开/关”开关。
  - USB 页：列出宿主 USB 设备，通过 libvirt/QEMU `usb-host` 即时转发/断开；支持持久化的“自动直通”规则（未插入设备可查看和取消），自动清理失效 hostdev。
  - 设置页：虚拟机名、项目目录、窗口直通开关、原生 Windows 标题栏模式、直接转发所有 Windows 窗口（忽略匹配关键字）、启动后最小化。
- **独立转发客户端**：
  - 默认保留 Linux 原生标题栏；`--windows-titlebar` 为无边框并直接显示 Windows 原生标题栏。
  - 拖动缩放实时更新：单在途请求 + 最新待发尺寸，绝不堆积队列；宿主窗口不被 guest 帧反向改尺寸，停止后做有界像素对齐。
  - 最大化/全屏时临时开启 Windows 任务栏自动隐藏，使工作区变为整屏、画面 1:1 无纵向拉伸；还原/关闭窗口、客户端退出或失联、代理退出或被强杀后都会恢复原任务栏状态。
  - 窗口边框按 DWM 可见帧规范裁剪并强制不透明，1px 边界线在 WGC/PrintWindow 各状态下稳定显示。
  - 遵守 Windows 缩放限制：固定大小对话框不可缩放；`WM_GETMINMAXINFO` 的最小/最大尺寸限制会同步到 Linux 窗口，代理侧也会拒绝固定窗口改尺寸并钳制越界请求。
  - 弹出菜单/下拉框/MFC 自定义弹出窗口用 `GtkPopover` 渲染并转发鼠标/滚轮。
  - IBus/libpinyin 输入法组合输入，候选窗锚定 Windows `GetGUIThreadInfo().rcCaret`。
  - 剪贴板纯文本双向同步（支持中文 UTF-8）。
  - 键盘快捷键（Ctrl/Alt 组合、Shift+方向键选择文本、F1–F12 等）与鼠标/滚轮输入。
  - 单实例保护：`winferry-client` 使用 `client.lock` 独占锁，第二个实例会直接退出；控制中心在启动/重启客户端前会扫描并接管或停止已有客户端（包括未写入 `client.pid` 的手动实例），避免两个客户端为同一 Windows 窗口创建重复宿主窗口。
  - 快速启动：控制中心/全局快捷键通过客户端本地 Unix socket 把启动请求交给代理，由代理在交互式会话中直接 `ShellExecuteExW` 启动快捷方式，不再走 QGA + 计划任务 + 嵌套 PowerShell；仅在客户端不可用时回退旧路径。应用图标/名字在代理后台线程生成并写入 `C:\Windows\Temp\winferry-apps`，客户端先把窗口显示出来再异步补齐 taskbar 身份，不阻塞首帧。

## 目录结构

```text
winferry/
├── linux/
│   ├── CMakeLists.txt
│   ├── core/                 # 纯 C 公共库
│   ├── client/               # winferry-client（窗口转发）
│   └── control/              # winferry-control（统一控制中心）
├── agent-win/src/winferry_agent.cpp   # Windows 代理（C++20）
├── protocol/winferry_protocol.h       # 共享内存协议头
├── helper/winferry-shm-helper.c       # root memfd helper
├── scripts/
│   ├── build-linux.sh
│   ├── install-linux.sh
│   ├── linux-env.sh
│   ├── setup-gtk4-dev-local.sh
│   └── restart-guest-agent.sh
└── docs/                     # 项目文档（架构、协议、代码阅读、开发指南、English manual）
```

## 快速开始（Linux）

### 1. 准备依赖与构建

推荐系统安装 `libgtk-4-dev`：

```bash
sudo apt install build-essential cmake ninja-build pkg-config libgtk-4-dev libvirt-clients
```

如果系统只有 GTK4 运行时、没有 root 权限，也可以用项目自带的无 root 本地 dev sysroot：

```bash
scripts/setup-gtk4-dev-local.sh
```

然后构建并安装：

```bash
scripts/build-linux.sh
scripts/install-linux.sh
```

产物：

- `linux/build/winferry-client`、`linux/build/winferry-control`
- 安装到 `~/.local/bin/winferry-client`、`~/.local/bin/winferry-control`
- 桌面入口：`~/.local/share/applications/winferry-control.desktop`

### 2. 准备虚拟机与代理

- QEMU 虚拟机（默认名 `win10-phys`）命令行包含 `guest=win10-phys`，使用 `memory-backend-memfd`，QGA 可用。
- root 服务 `winferry-shm-helper` 正在运行（见 `helper/winferry-shm-helper.service`、`scripts/install-helper.sh`）。
- Windows guest 内计划任务 `WinFerryAgent` 以交互式管理员会话运行 `C:\Windows\Temp\winferry-agent.exe`。
- 首次使用或更新协议后，按照 [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) 第 6 节重新编译并部署代理。

### 3. 使用

```bash
winferry-control
```

控制中心首次启动会自动读取 Windows 软件列表；“应用”页点击“启动选中软件”即可打开独立 WinFerry 窗口。也可以单独调试转发客户端：

```bash
winferry-client --match notepad --domain win10-phys --windows-titlebar
```

## 配置与日志

| 路径 | 说明 |
| --- | --- |
| `~/.config/WinFerry/winferry.conf` | 统一设置与 USB 自动直通规则（首次运行会迁移旧配置） |
| `~/.config/winferry-appcenter/match_terms.txt` | 窗口匹配关键字（每行一个，客户端热重载） |
| `~/.local/state/winferry-appcenter/client.pid` | 转发客户端 PID |
| `~/.local/state/winferry-appcenter/client.log` | 转发客户端日志 |

## 文档

- [docs/README.md](docs/README.md)：文档导航
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)：架构与数据流
- [docs/CODE-READING.md](docs/CODE-READING.md)：详细通俗的代码阅读文档
- [docs/PROTOCOL.md](docs/PROTOCOL.md)：共享内存协议说明
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)：开发、构建、部署、调试与扩展指南
- [docs/GPU-VIRTUALIZATION.md](docs/GPU-VIRTUALIZATION.md)：GPU 虚拟化（virtio-gpu Venus 共享核显 + vgpu3d）准备与切换指南
- [linux/README.md](linux/README.md)：Linux 原生源码目录速查

## 已知限制

- 剪贴板目前只同步纯文本，不同步图片、文件、HTML/富文本。
- USB 自动直通依赖控制中心保持运行；控制中心不会修改虚拟机持久 XML，VM 重启后 live hostdev 会清空。
- 无边框模式双击 Windows 标题栏最大化/还原尚未实现（单击拖动和 6px 边缘缩放已支持）。
- Windows 144Hz 刷新率优化按需求暂缓，当前保留 QXL。
