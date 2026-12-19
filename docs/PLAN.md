# WinFerry（窗渡）— 窗口透传先行规划（v0.4）

- 文档版本：v0.4（当前实施范围锁定：**只做窗口透传**）
- 日期：2026-12-19
- 项目目录：`/home/gzx/Project/winferry`
- 当前阶段：规划完成，待进入 Phase 0 技术验证
- 长期路线存档：`docs/PLAN-v0.3-all-in-one.md`（USB / 文件系统 / 音频 / 直连 QEMU VMM 全能版）

---

## 1. 当前范围与后续路线

### 1.1 最终目标（后续阶段，不在本轮实现）
WinFerry 最终是一个直接基于 KVM/QEMU、不依赖 libvirt / virt-manager 的一体化 Windows 透传软件，包含：
1. 自带 VMM：直接管理 `qemu-system-x86_64` + QMP；
2. USB 设备透传（`usb-host` 热插拔）；
3. 文件系统透传（VirtIO-FS + WinFsp，多共享/盘符）；
4. 音频透传（PipeWire + HDA duplex，播放与麦克风）；
5. 窗口透传（本文件当前核心）。

### 1.2 本轮实施范围（只做窗口透传）
**目标**：在现有 Windows 10 虚拟机中运行 `winferry-agent.exe`，把 Windows 顶层应用窗口作为**独立、原生的 Linux 窗口**显示在 GNOME Wayland 桌面上，并完成多窗口、键鼠、中文输入法、剪贴板、托盘/通知/模态框。

- **只做**窗口透传相关模块：Windows 代理、共享内存传输、Linux daemon、GTK4 窗口客户端、输入/IME/剪贴板/托盘/模态。
- **暂不做**：USB 透传、文件系统透传（现有 virtiofs `D:` 继续由现有环境提供，不属于本轮交付）、音频透传（Windows 声音沿用现有 SPICE 音频/virt-manager 控制台）、直连 QEMU VMM、`winferry-console` SPICE 回退客户端、安装器/升级器。
- **运行环境**：继续使用当前由 libvirt 运行的 `win10-phys`（Windows 10 22H2，12 vCPU / 12 GiB，QXL+SPICE、virtio-net、QGA、virtiofs `D:`）作为测试/使用对象；不改其 libvirt 定义，不切换直连 QEMU。
- **解耦要求**：窗口协议、Windows 代理、Linux 客户端不依赖 libvirt；只有“当前如何拿到 guest RAM memfd”这一步在现阶段使用一个临时 root 助手。后续切到直连 QEMU 时，QEMU 由同用户启动，可去掉 root 依赖，其余代码不变。

### 1.3 非目标（本轮明确不做）
- 不启用 RDP / RemoteApp；不改 Windows 账号密码；不替换控制台会话。
- 不做局域网/远程主机；只服务本机这台 KVM Windows VM。
- 不做 GPU 直通或高帧率 3D 串流；窗口捕获兼容性覆盖常规办公/IDE/自绘控件应用，3D 性能不作承诺。

---

## 2. 环境基线

- 宿主：Ubuntu 26.04 LTS，GNOME **Wayland**；12 线程；14 GiB 内存；`/home` 剩余约 2.6 GiB（项目放这里）；Python 3 + GTK 4.22 GI + GStreamer GI + FFmpeg + gcc/cmake/ninja
- Windows VM（`win10-phys`，当前 libvirt 管理）：
  - Windows 10 22H2（19045），`admin` 自动登录、无密码要求、控制台 Session 1
  - 设备：QXL+SPICE、virtio-net、virtio-balloon、QGA（virtio-serial）、VirtIO-FS（`D:` = 宿主 `/mnt/1B5373A67C417B0A`，WinFsp 2.1 + VirtioFsSvc）
  - QEMU 10.2.1；guest RAM 为 `memory-backend-memfd, share=true, size=12 GiB`；QEMU 进程当前以 `libvirt-qemu`（uid 64055）身份由 libvirt 启动
  - Windows 侧工具链：`D:\Program\mingw64`（GCC 16.2，含 WGC/D3D11/WASAPI/Media Foundation 头文件）
  - 当前 C: 剩余空间紧张（约 0.7 GiB），临时/产物/日志放 `D:\winferry\`
- 宿主可用的调试入口：virt-manager 的 SPICE 控制台（UAC 安全桌面/锁屏回退）；QGA 可通过 `virsh qemu-agent-command` 调用

---

## 3. 窗口透传架构（当前范围）

```
┌──────────────────────────── 宿主机 Linux (GNOME Wayland) ─────────────────────────┐
│                                                                                  │
│  winferry-client (Python + GTK4)          winferry-daemon (Python 用户服务)          │
│  ├─ 每个 Windows 顶层窗口 = 一个 Gtk.Window  ├─ 窗口会话/状态机/事件分发                 │
│  ├─ GTK IM context（中文输入法本地组词）      ├─ 共享环 Host 端读写                     │
│  ├─ 鼠标/键盘/滚轮 → 输入环                   ├─ 剪贴板/托盘(SNI)/通知 D-Bus            │
│  ├─ 剪贴板 → 剪贴板环                         └─ 通过 D-Bus 与 client/CLI 通信           │
│  └─ 弹窗/菜单 GtkPopover、模态 transient-for         │                             │
│            ▲ 共享内存 mmap（直接读写环形队列）         │ fd 转交（SCM_RIGHTS）           │
│            │                                       ▼                             │
│  ┌─────────┴──────────────┐             ┌─────────────────────────┐             │
│  │ guest RAM memfd        │ ◀────────── │ winferry-shm-helper     │             │
│  │ (12 GiB, QEMU pc.ram)  │ /proc fd    │ (root, systemd; 临时)    │             │
│  └─────────▲──────────────┘             └─────────────────────────┘             │
│            │ 当前由 libvirt-qemu 启动                                             │
│  ┌─────────┴──────────────────────────────────────────────────────┐             │
│  │ QEMU (win10-phys: q35, OVMF, QXL/SPICE, virtio-net, QGA...)     │             │
│  └───────────────────────────┬────────────────────────────────────┘             │
└──────────────────────────────┼──────────────────────────────────────────────────┘
                               │ KVM
┌──────────────────────────────▼──────────────────────────────────────────────────┐
│ Windows 10 控制台会话 (admin)                                                     │
│  winferry-agent.exe (C++20, MinGW; 计划任务: 登录时启动、最高权限、交互会话)          │
│   ├─ WindowTracker    EnumWindows + SetWinEventHook + DWM：窗口树/owner/modal/几何   │
│   ├─ CaptureEngine    WGC 逐窗口采集 → D3D11 staging → 读回像素                      │
│   ├─ Encoder          瓦片差分（64×64/128×128，无损）→ 帧环；Phase 2 加 H.264          │
│   ├─ InputInjector    消费输入环 → SendInput（键鼠/滚轮/Unicode 文本）                 │
│   ├─ ClipboardBridge  CF_UNICODETEXT / CF_DIB / PNG 监听与写入                       │
│   ├─ TrayBridge       通知区图标、气泡通知、右键菜单                                 │
│   └─ Shm              锁页缓冲区 + 页魔数（供宿主发现）+ 环形队列 + 心跳               │
└─────────────────────────────────────────────────────────────────────────────────┘
```

### 3.1 组件说明
- **winferry-agent.exe（Windows，C++20 / MinGW）**：只负责客户机会话内的事：枚举/跟踪窗口、WGC 抓帧、瓦片差分、输入注入、剪贴板、托盘、通知、共享环。以登录计划任务（最高权限）启动，始终运行在控制台桌面会话。
- **winferry-shm-helper（宿主 root，C，systemd 系统服务）**：当前 libvirt 方案下 QEMU 由 `libvirt-qemu` 启动，普通用户无法打开其 `/proc/<pid>/fd`，因此用一个很小的 root 助手：
  - 只接受本机用户 `gzx` 的本地 Unix Socket 请求；
  - 校验目标进程是 `qemu-system-x86_64 -name guest=win10-phys`、memfd 大小为 12 GiB；
  - 打开 `/proc/<qemu-pid>/fd/<N>` 得到 memfd fd，通过 `SCM_RIGHTS` 交给 `winferry-daemon`；
  - 只发 fd，不参与后续数据路径；写审计日志。
  - 后续切换到直连 QEMU 后（QEMU 由同用户启动），直接 `/proc/<pid>/fd` 打开即可，本助手可删除。
- **winferry-daemon（宿主，Python 用户 systemd 服务）**：
  - 启动时向 helper 要 memfd fd 并 mmap 整个 guest RAM（只读映射或读写映射；写共享环需要读写页，但仅访问发现到的共享缓冲区页）；
  - 扫描共享缓冲区魔数页，建立页映射表；
  - 接收 G2H 窗口事件/帧/剪贴板/托盘事件，转成 D-Bus 信号给 client；
  - 接收 client 的输入/窗口命令/剪贴板，写入 H2G 环；
  - 监控 agent 心跳/Windows 会话状态，断线重连、窗口会话清理；
  - D-Bus 接口：`org.winferry.Daemon`。
- **winferry-client（宿主，Python + GTK4）**：
  - 每个 Windows 顶层窗口对应一个 `Gtk.Window`（原生 Wayland xdg_toplevel）；模态/owned 窗口设置 `transient-for`；
  - 弹出菜单/右键/工具提示/下拉列表显示为父窗口的 `Gtk.Popover`（xdg_popup），不创建独立顶层；
  - 渲染：GdkMemoryTexture / 瓦片纹理上传（Phase 1 无损瓦片，Phase 2 加 GStreamer H.264 解码）；
  - 输入：键鼠/滚轮事件打包写输入环；GTK IM context 处理中文输入法，commit 文本走输入环；
  - 剪贴板：GTK Clipboard ↔ 共享内存剪贴板区；
  - 托盘：StatusNotifierItem D-Bus（Ubuntu AppIndicators）；通知：`org.freedesktop.Notifications`。
- **winferry CLI**：开发/调试入口（查看状态、启动 agent、拉日志、触发重连），不实现完整 VMM；VM 仍由 virt-manager/libvirt 启停。

### 3.2 共享内存设计
- **获取映射**：`winferry-shm-helper` 把 QEMU 的 12 GiB `memory-backend-memfd` fd 传给 daemon；daemon `mmap`。
- **发现共享缓冲区**：agent 分配一块锁定缓冲区（Phase 0 先 64–128 MiB；目标 256–512 MiB），每页 4 KiB 写明魔数/版本/buffer_id/page_index；宿主扫描 guest RAM 找到这些页，建立“虚拟页序号 → 物理偏移”映射；双方以固定偏移定位环形队列。
- **缓冲区布局**（页对齐）：
  - Control（版本/能力/心跳/布局）
  - H2G Input ring（键鼠/Unicode 文本/焦点）
  - H2G Command ring（窗口操作、剪贴板请求）
  - G2H Event ring（窗口创建/销毁/标题/几何/状态/托盘/通知）
  - G2H Frame rings（每窗口 16–32 个帧槽；槽元数据含窗口ID、序号、瓦片坐标/长度/格式，后跟 BGRA 瓦片负载）
  - G2H/H2G Clipboard arena（文本/图片，分块）
- **SPSC 无锁环**：单调 64 位 head/tail + 内存屏障；槽大小 2 的幂；慢消费者丢旧帧（帧类消息）、事件/输入不丢。
- **轮询**：agent 输入线程 1 kHz 自适应轮询；宿主 client 主循环 1–4 ms 定时器轮询事件/帧；Phase 2 评估门铃优化（virtio-serial 通知）。
- **锁页**：agent 通过 `SetProcessWorkingSetSize` / `VirtualLock`（必要时启用 `SeLockMemoryPrivilege`）确保页不被换出；Phase 0 实测 64 MiB、256 MiB。

### 3.3 画面通道（Phase 1 仅无损瓦片）
- WGC 对每个窗口创建 `GraphicsCaptureItem` + `Direct3D11CaptureFramePool`（`CreateFreeThreaded`，BGRA8）；每帧映射 staging 纹理读回像素。
- 瓦片：64×64 或 128×128，比较上一帧 hash/内容；只发送变化瓦片；静态窗口不发帧。
- 宿主 client 维护每窗口完整画面缓存（BGRA），收到瓦片后更新对应区域并上传纹理/重绘。
- 1080p 全屏变化 ≈ 8.3 MiB/帧；共享内存带宽足够，Phase 0 实测吞吐/延迟后决定线程数、双缓冲和是否加 LZ4。
- Phase 2 再为高变化窗口加 H.264 流模式（Media Foundation 或 FFmpeg 静态包编码 + 宿主 GStreamer/VAAPI 解码）。本轮不实现视频流模式。

### 3.4 窗口模型
- 枚举：`EnumWindows` + `DwmGetWindowAttribute`（cloaked 过滤）+ `GetWindowLongPtr` + `GetWindowThreadProcessId` + 进程路径/图标；记录 HWND、标题、类名、owner、rect、DPI、可见/最小化/最大化、toolwindow/noactivate 等。
- 事件：`SetWinEventHook` 捕获创建/销毁/显示/隐藏/标题/位置/前台/最小化等，16 ms 防抖写事件环。
- Linux 映射：
  - 主窗口与可见 owned/modal 窗口 → 独立 `Gtk.Window`；
  - 弹出菜单/工具提示/下拉框（class `#32768`、tooltips 等）→ 捕获为 popup 帧流，由父窗口 `Gtk.Popover` 呈现（位置相对父窗口）；
  - Linux 窗口移动/缩放后回传 `SetWindowPos`（`SWP_NOZORDER|NOACTIVATE`）同步 guest 几何；最小化/恢复/关闭分别同步 `ShowWindow`/`WM_CLOSE`；
  - 标题/图标/状态实时同步；关闭主窗口时级联清理其 owned 弹窗。
- 几何与 DPI：Phase 1 先按 100% 缩放、1:1 像素映射验证；高 DPI 留到 Phase 2。

### 3.5 输入与中文输入法
- 键鼠：Linux keyval/evdev 到 Windows 虚拟键/扫描码映射表；鼠标窗口内相对/绝对坐标、按键、滚轮（含水平）；按下/抬起成对发送；`SendInput` 注入。
- 快捷键与释放：提供捕获/释放切换（例如在窗口内按快捷键释放键盘给 Linux，避免 Alt+Tab 等冲突；Phase 0 先做默认 Ctrl+Alt 释放）。
- 中文输入法：**Linux 端 IM context 负责组词**（ibus/fcitx5 候选窗显示在 Linux 本地）；提交的 UTF-16 文本经输入环发送；agent 优先用 `SendInput` `KEYEVENTF_UNICODE` 注入文本，必要时回退虚拟键序列。对依赖 Windows 本地 IME 的特殊控件（部分自绘控件）Phase 2 再补兼容。
- 剪贴板：文本（CF_UNICODETEXT ↔ UTF-8）和位图（CF_DIB/PNG）双向同步；用序列号防回环；Phase 2 增加 HTML/RTF/文件列表。

### 3.6 托盘、通知、模态
- 托盘：agent 从通知区获取图标/提示/点击事件与右键菜单；宿主 daemon 通过 D-Bus 注册 StatusNotifierItem（Ubuntu AppIndicators），点击/双击回传 guest。
- 通知：监听 `Shell_NotifyIcon` 气泡/Toast（优先 UserNotificationListener，回退枚举通知窗口），转成 `org.freedesktop.Notifications`。
- 模态：owned 模态窗口在 Linux 设为 parent 的 transient + modal；保证 guest 端模态语义与 Linux 焦点行为一致。
- 安全桌面（UAC/锁屏）：代理抓不到，继续用现有 virt-manager SPICE 控制台；本轮的 `winferry-console` 不做。

---

## 4. 进程、服务与安全（本轮）

| 组件 | 身份 | 说明 |
|---|---|---|
| `winferry-agent.exe` | Windows `admin` 交互会话，最高权限计划任务 | 仅窗口透传代理；日志 `D:\winferry\logs\agent.log` |
| `winferry-daemon` | 宿主机用户 `gzx`（systemd --user，开发期手动启动） | 共享环/窗口会话/D-Bus；启动时向 helper 要 memfd fd |
| `winferry-client` | 用户 `gzx` | GTK4 窗口客户端/D-Bus 消费者 |
| `winferry-shm-helper` | root（systemd 系统服务，临时） | 仅做 `/proc/<qemu-pid>/fd` memfd 打开 + SCM_RIGHTS；校验 uid/PID/进程名/memfd 大小 |
| `win10-phys` | 现有 libvirt VM | 本轮不改，仍由 virt-manager 启动/停止 |

- root helper 安装需要一次 `sudo` / 用户确认；如果暂时不想装 root 服务，Phase 0 可先用一次性验证脚本确认方案（仍需要 sudo），或回退到开发用 TCP 传输（不作为最终方案）。
- 所有 Unix Socket 位于 `$XDG_RUNTIME_DIR/winferry/`，权限 0700/0600；不监听外部网络。

---

## 5. 验收指标（本轮窗口 MVP）

| 指标 | 目标 |
|---|---|
| 多窗口 | ≥8 个独立窗口同时显示；各自出现在 GNOME 任务栏/Alt+Tab；可独立移动/缩放/最小化/关闭 |
| 窗口归属 | 模态对话框为父窗口 transient；弹出菜单/工具提示在父窗口内相对位置显示，不产生错位独立顶层 |
| 文本清晰度 | 无损瓦片模式下画面与 Windows 原始窗口像素级一致 |
| 延迟与流畅度 | 1080p 静态办公窗口输入→画面 P95 ≤ 50 ms；典型滚动窗口 ≥ 20 fps；静态窗口无变化时采集 CPU 接近 0 |
| 中文输入法 | 记事本/浏览器/飞书输入框可正常组词、提交、退格、删除；不丢字、不重复 |
| 剪贴板 | 文本双向；位图双向（截图/图片粘贴）；无回环风暴 |
| 托盘/通知 | 托盘图标显示，左键/右键菜单可用；气泡通知出现；至少用 QQ/飞书 实测 |
| 稳定性 | 8 小时运行；agent 或 client 重启后可自动重连/重建窗口；Windows 不蓝屏、不影响现有 SPICE 控制台 |
| 资源 | 代理/客户端常驻内存可控（client 不含帧缓存增长泄漏；帧环有界）；不持续占满单核 |

---

## 6. 实施阶段（窗口透传）

### Phase 0 — 技术验证（先做）
1. **WGC + MinGW C++ 验证**：用 `D:\Program\mingw64` 编译最小 WGC 逐窗口抓帧程序（记事本、资源管理器、SolidWorks、浏览器各测一次），输出 BGRA 帧/保存 PNG 验证；确认帧率/CPU 与 C++ COM 接口可行性；若受阻，评估备选 Python `windows-capture`（仅作验证，正式仍以 C++ 为目标）。
2. **memfd 映射验证**：最小 root 脚本/助手定位 libvirt 的 QEMU memfd，传 fd 给用户进程 mmap；guest 写入测试缓冲区（QGA 辅助或 agent PoC），宿主扫描魔数页并验证双向读写稳定（含 balloon 调节时）。
3. **锁页/页发现**：Windows 侧 64–256 MiB 缓冲区 `VirtualLock` 测试，页魔数发现成功率、扫描耗时、内存占用。
4. **GTK4 Wayland 独立窗口**：Python + GTK4 显示测试帧/多窗口/任务栏/Alt+Tab/移动缩放；验证 GNOME Wayland 下多个 xdg_toplevel 行为。
5. **输入 + 中文 IME 链路**：GTK4 输入框（ibus）捕获提交文本 → 共享环 → agent `SendInput` Unicode 写入记事本。
6. **窗口事件/托盘探测**：用 PowerShell/最小 C++ 程序枚举窗口树与通知区，验证 QQ/飞书/记事本的 owner/modal/popup 分类覆盖率。

**退出条件**：1–5 通过（6 结果可接受）→ 进入 Phase 1。

### Phase 1 — 窗口 MVP
- C++ agent 完整模块：WindowTracker、CaptureEngine（多窗口 WGC 线程/帧池）、瓦片差分、Shm、InputInjector、ClipboardBridge、TrayBridge、Control。
- 共享内存协议 `winferry_protocol.h` + Python 镜像；daemon（helper 客户端、memfd 映射、环轮询、会话管理、D-Bus）；GTK4 client（多窗口、渲染、输入/IME、剪贴板、弹窗、托盘/通知、设置/快捷键）。
- 部署脚本：用 QGA 把 agent 放到 `D:\winferry\bin\`，注册登录计划任务（最高权限），启动/重启/日志；宿主机 helper + 用户服务安装脚本。
- 按第 5 节全部指标验收；用 QQ、飞书、记事本、资源管理器、SolidWorks 空白文档/工程图做冒烟测试。

### Phase 2 — 窗口体验优化（仍属窗口线）
- 高变化窗口 H.264 视频流（Media Foundation / FFmpeg）与宿主 GStreamer/VAAPI 解码。
- HiDPI/多显示器；弹窗边缘情况（超出父窗口、全屏应用、多级菜单）；特殊应用 IME 兼容。
- 托盘/Toast 完整覆盖；剪贴板 HTML/图片增强；性能剖析（SIMD 差分、零拷贝纹理上传、轮询策略）。

### 后续 Phase（全能路线，另行启动）
- 音频透传（QEMU PipeWire HDA duplex）；USB 透传；文件系统多共享；直连 QEMU VMM 替代 libvirt；`winferry-console` 回退控制台；见 `docs/PLAN-v0.3-all-in-one.md`。

---

## 7. 仓库结构（本轮）

```
winferry/
  docs/
    PLAN.md                          # 本文件（v0.4 窗口优先）
    PLAN-v0.3-all-in-one.md          # 全能路线存档
  protocol/
    winferry_protocol.h              # 共享内存环/消息/魔数（C/C++）
    winferry_protocol.py             # Python 镜像（ctypes/struct）
  agent-win/
    CMakeLists.txt / build.bat
    src/{main,wintracker,capture_wgc,encoder_tile,shm_guest,input_inject,clipboard,tray,control}.cpp
  host/
    pyproject.toml
    winferry/
      __main__.py                    # CLI（status/logs/agent/restart）
      daemon.py                      # 用户守护进程入口
      shm_helper_client.py           # 向 root helper 请求 memfd fd
      qga_client.py                  # 经现有 QGA 部署/调试（开发期可调 virsh，产品期直连 socket）
      windows/                       # 环协议、窗口会话、剪贴板、托盘/通知
      client/                        # GTK4 独立窗口、渲染、输入/IME、剪贴板
    tests/
  helper/
    winferry-shm-helper.c
    winferry-shm-helper.service
  scripts/
    install-helper.sh                # root 安装 shm helper（需 sudo）
    deploy-agent.sh                  # 经 QGA 部署/更新 Windows 代理与计划任务
    dev-qga.py
  tests/acceptance/
```

---

## 8. 风险与缓解（窗口线）

| 风险 | 影响 | 缓解 |
|---|---|---|
| WGC 用 MinGW 原始 COM ABI 编译/运行不顺 | 代理无法采集 | Phase 0 第一天验证；先写最小 WGC 可执行文件；失败则临时用 Python `windows-capture` 验证其他链路，再决定代理实现（MSVC/其他） |
| WGC 对部分窗口黑帧/受保护内容 | 个别应用不可用 | 用记事本/资源管理器/SolidWorks/浏览器实测；黑帧窗口回退 PrintWindow/DWM 缩略图或标注不支持 |
| 用户态锁页失败/页被裁剪 | 共享环失效 | 调整工作集、启用 `SeLockMemoryPrivilege`、页魔数校验；必要时缩小缓冲；最坏方案是临时 root helper/kernel 驱动（不优先） |
| libvirt QEMU memfd 访问需 root helper | 安装摩擦/安全顾虑 | 助手极小、仅 fd 转交并严格校验；Phase 0 先用临时 sudo 验证；后续直连 QEMU 后可移除 |
| 托盘/通知实现分散（Win32/UWP/第三方） | 托盘通知不完整 | 先支持经典 Shell_NotifyIcon + 气泡；QQ/飞书专项测试；UWP Toast 用 UserNotificationListener |
| Wayland 弹窗无全局定位 | 菜单/提示错位 | GtkPopover/xdg_popup 相对父窗口；必要时扩大父 surface 或调整呈现策略 |
| 特殊应用 IME 不兼容（自绘控件/游戏） | 中文输入异常 | 先覆盖常规输入框；Phase 2 增加虚拟键/IME 消息回退；维护兼容性清单 |
| C: 剩余空间很小（~0.7 GiB） | 部署/日志失败 | agent、日志、临时文件全部放 `D:\winferry\`（现为 virtiofs 共享盘，实际落在宿主机 p4） |
| 宿主内存紧张（VM 12 GiB / 总 14 GiB） | 卡顿/掉帧 | 限制帧环大小、丢旧帧；client 侧不无限缓存；必要时 `set-mem.sh 10G` 释放给宿主 |
| 与现有 virt-manager/SPICE 控制台并存 | 焦点/资源冲突 | 窗口客户端只读共享环、不改 VM；UAC/锁屏用 SPICE 控制台处理；代理不抢系统全局钩子 |
| 只有当前一个 VM 会话 | 多会话并发不在范围 | 单 VM 单会话假设写入文档；D-Bus/协议预留 session_id |

---

## 9. 下一步（待确认/立即开始）

1. 按 Phase 0 开始技术验证：先做 **WGC MinGW 最小采集程序**、**memfd 映射+页发现 PoC**、**GTK4 多窗口原型**、**IME 注入链路**。
2. Phase 0 需要：
   - 在 Windows 侧通过 QGA 放置/编译测试程序（会往 `D:\winferry\` 写文件，不动系统盘；不动 `C:` 的大量空间）。
   - 宿主机侧临时使用 `sudo` 验证 memfd fd 访问（一次），验证通过后固化为 `winferry-shm-helper.service` 小 root 服务。
3. 验收测试应用优先级建议：记事本/资源管理器 → 飞书/QQ → 浏览器 → SolidWorks（空白零件/工程图）。

---

## 10. 变更记录
- 2026-12-19 v0.1：环境调研、需求确认、技术选型、初版规划（窗口透传）。
- 2026-12-19 v0.2：命名 **WinFerry（窗渡）**。
- 2026-12-19 v0.3：升级为直连 KVM/QEMU 的全能透传规划（USB/文件系统/音频/窗口/自带 VMM）。
- 2026-12-19 v0.4：当前实施范围收窄为**只做窗口透传**；期望中的直连 QEMU、USB、音频、文件系统等能力转入后续路线（详见 `PLAN-v0.3-all-in-one.md`）。
