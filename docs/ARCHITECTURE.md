# WinFerry 架构说明

## 1. 一句话概括

WinFerry 是一座从 Windows 到 Linux 的“窗口摆渡桥”：

1. Windows 代理用 Windows Graphics Capture（WGC）抓取指定窗口的画面，把像素写入一块提前锁定的物理内存（AWE 缓冲区）。
2. Linux 客户端通过 QEMU 的 guest RAM `memfd` 和 PFN 表，把这块物理内存直接映射进自己的地址空间，按环形队列取帧，用 GTK4 显示成独立窗口。
3. 用户在 Linux 窗口里的鼠标、键盘、输入法、剪贴板事件，经共享内存输入环送回 Windows 代理，由 `SendInput` / 剪贴板 API 注入到 Windows 应用。

整个数据面不依赖 RDP/SPICE 画面通道，只有控制面使用 libvirt/QGA。

## 2. 进程与模块全景

```text
┌──────────────────────────── Linux 宿主 ────────────────────────────┐
│                                                                    │
│  winferry-control（统一 UI，GTK4/C）                               │
│    ├─ 应用页：QGA 读取开始菜单 .lnk、启动软件、维护匹配关键字        │
│    ├─ USB 页：sysfs 枚举 + virsh attach/detach-device + 自动直通规则 │
│    └─ 设置页：虚拟机名、项目目录、标题栏模式、窗口直通开关            │
│         │                                                          │
│         │ 启动/停止/重启（PID 文件 + 命令行参数 + match_terms 文件） │
│         ▼                                                          │
│  winferry-client（窗口转发，GTK4/C）                               │
│    ├─ 共享内存读取：事件环、帧描述环、帧数据环、剪贴板槽             │
│    ├─ GTK4 窗口：GtkPicture 实时渲染、GtkPopover 弹出菜单            │
│    ├─ 输入：GtkGesture / EventController → 输入环                   │
│    ├─ 输入法：GtkIMContext(IBus) + 候选窗锚定 Windows caret          │
│    ├─ 剪贴板：GdkClipboard ↔ 共享内存文本槽                         │
│    └─ 实时缩放状态机：单在途请求 + 最新待发尺寸 + 像素对齐            │
│         │                                                          │
│         ├── Unix socket SCM_RIGHTS ──► winferry-shm-helper (root)   │
│         │                                │ 返回 QEMU guest RAM fd   │
│         └── libvirt/QGA (virsh) ───────► QEMU Guest Agent           │
└────────────────────────────────────────────────────────────────────┘
                              │ mmap guest RAM memfd
                              ▼
┌──────────────────────── Windows 10 虚拟机 ──────────────────────────┐
│  winferry-agent.exe（C++20，Win32 + WGC + WinRT + D3D11）            │
│    ├─ watcher 线程：枚举顶层窗口、几何、标题、caret、flags，发事件      │
│    ├─ capture 线程：WGC FramePool 抓帧、D3D11 staging 读回、写入数据环  │
│    ├─ input 线程：从输入环取事件并 SendInput                          │
│    ├─ clipboard 线程：CF_UNICODETEXT ↔ 共享内存文本槽                 │
│    ├─ 主线程：消费命令环（Start/StopCapture、Close、SetRect、HELLO）    │
│    └─ 64 MiB AWE 物理内存：控制块 + 所有环 + 数据 + 剪贴板槽           │
└────────────────────────────────────────────────────────────────────┘
```

## 3. 为什么这样设计

### 3.1 共享内存而不是视频流

- 画面直接在 guest 物理内存和 Linux 进程地址空间之间传递，不需要编码/解码、网络协议栈和额外拷贝。
- AWE（Address Windowing Extensions）锁定的物理页地址通过 QEMU guest RAM `memfd` 映射到宿主，Linux 端按 4 KiB 页翻译访问。
- 帧环只保留最新帧：客户端落后时直接跳过旧帧，延迟有上界。

### 3.2 Linux 侧纯 C + GTK4

- GTK4 的 `GtkPicture`、`GtkPopover`、`GtkIMContext`、`GdkClipboard`、`GdkToplevel.begin_resize/move` 都是 C API，直接用 C17 写没有绑定层开销。
- 一个统一控制中心（`winferry-control`）+ 一个独立转发进程（`winferry-client`）：
  - 控制中心关闭后，已打开的转发窗口不受影响；
  - 转发客户端崩溃/重启不会拖垮控制中心；
  - 两者通过简单的 PID 文件、命令行参数和匹配关键字文件衔接，后续可平滑升级为 Unix socket IPC。

### 3.3 Windows 代理保留 C++20

WGC、WinRT 异步、D3D11、COM 接口在 C++ 里直接、安全、成熟。代理通过纯 C 布局的协议头和共享内存与 Linux 通信，是项目中唯一的 C++ 模块。

## 4. 目录结构

```text
winferry/
├── linux/
│   ├── CMakeLists.txt
│   ├── core/                 # 纯 C 公共库 winferry-core
│   │   ├── wf_json.[ch]      # 极简 JSON DOM 解析/转义（QGA 与软件列表）
│   │   ├── wf_util.[ch]      # 日志、带超时子进程、文件、PID、分离启动
│   │   ├── wf_qga.[ch]       # virsh qemu-agent-command / guest-exec / guest-file
│   │   ├── wf_shm.[ch]       # memfd helper、PFN 表、GuestMemory、环操作
│   │   └── wf_config.[ch]    # 统一配置与旧配置迁移
│   ├── client/               # winferry-client
│   │   ├── main.c            # CLI、连接代理、GtkApplication 启动
│   │   ├── wf_client.h       # App / WinState / Popup 与模块接口
│   │   ├── resize.c          # 实时缩放状态机、初始 fit、最大化/恢复
│   │   ├── window.c          # 窗口创建、IME、键鼠、拖动/缩放边框、对话框
│   │   ├── popup.c           # GtkPopover 渲染 #32768 / ComboLBox / MFC 弹出窗口
│   │   └── poll.c            # 事件/帧轮询、匹配文件热重载、剪贴板桥
│   └── control/              # winferry-control
│       ├── control.h         # 统一控制中心状态与模块接口
│       ├── main.c            # 主窗口、三页面框架、菜单、设置、客户端管理
│       ├── apps.c            # 应用页：QGA 软件列表、搜索筛选、启动、匹配词
│       ├── usb.c             # USB 页：设备枚举、virsh 直通、自动直通规则
│       └── scripts_generated.h # 应用枚举/启动 PowerShell 脚本
├── agent-win/src/winferry_agent.cpp  # Windows 代理（C++20）
├── protocol/winferry_protocol.h      # 共享内存协议头（C/C++ 共用）
├── helper/winferry-shm-helper.c      # root memfd helper
├── scripts/                  # 构建、安装、本地 GTK dev 环境、重启代理
├── docs/                     # 项目文档（本目录）
```

## 5. 启动与数据流

### 5.1 启动顺序

1. root 系统服务 `winferry-shm-helper` 监听 `/run/winferry/shm-helper.sock`。
2. Windows 虚拟机内计划任务 `WinFerryAgent` 运行 `C:\Windows\Temp\winferry-agent.exe`：
   - 申请 64 MiB AWE 缓冲区，初始化 `WfControl`（偏移 0）；
   - 写 PFN 表到 `C:\Windows\Temp\winferry-shm.txt`；
   - 启动 watcher / input / clipboard 线程，进入命令循环。
3. 用户启动 `winferry-control`：
   - 读取 `~/.config/WinFerry/winferry.conf`（首次运行会迁移旧配置）；
   - 构建应用/USB/设置三个页面；
   - 应用页通过 QGA 拉取开始菜单软件列表；USB 页启动 2 秒定时刷新。
4. 用户点击“启动选中软件”：
   - 控制中心用 QGA 在 Windows 交互式管理员会话中运行快捷方式，取得新窗口标题；
   - 把软件名、exe 基名、窗口标题追加到匹配文件 `~/.config/winferry-appcenter/match_terms.txt`；
   - 若“窗口直通：开”，启动 `winferry-client --match-file ... --domain ... [--windows-titlebar]`，把 PID 写入 `~/.local/state/winferry-appcenter/client.pid`，日志追加到 `client.log`。

### 5.2 客户端连接共享内存

`winferry-client` 的 `connect_agent()`：

1. 扫描 `/proc` 找到 `comm` 以 `qemu-system-x86` 开头且命令行包含 `guest=<domain>` 的 QEMU 进程 PID。
2. 向 `/run/winferry/shm-helper.sock` 发送 `GET <pid>\n`，通过 `SCM_RIGHTS` 收到 guest RAM 的 `memfd` 和字节大小。
3. 获取 16384 个页的 PFN 表：优先 QGA `guest-file-read` 读取 `C:\Windows\Temp\winferry-shm.txt`，失败再读本地 `run/shm.txt`。
4. `mmap` guest RAM，把每个 AWE 物理页翻译为 memfd 内偏移；读写控制块和环时按 4 KiB 页跨页拷贝。
5. 等待控制块魔数 `WFCTL001` 且 `heartbeat_ms` 在 250ms 内变化；若缓冲区是旧的，可调用 `scripts/restart-guest-agent.sh` 通过 QGA 重启代理后重试。

### 5.3 窗口帧路径

1. 客户端收到 `WF_EVT_WINDOW_ADD` 后创建 `WinState` 和 GTK 窗口，发送 `WF_CMD_CAPTURE_START`。
2. Windows 代理为窗口创建 WGC 捕获线程：
   - 检测窗口尺寸变化时 `FramePool::Recreate`；
   - 读取 staging texture，与上一帧做 `memcmp`，仅变化时把整帧写入数据环并推入帧描述符；
   - 帧描述符包含窗口 ID、纹理大小、可见内容大小（`content_w/h`）、数据在数据环中的偏移、外框矩形、客户区矩形和客户端偏移。
3. 客户端 `poll_tick` 每约 4ms 执行：
   - 批量读取事件环（最多 32 条）；
   - 读取帧描述符环，按窗口只解码最新一帧，跳过并释放旧帧，推进 frame/data 尾部；
   - `wf_on_frame` 按窗口模式裁剪（`--windows-titlebar` 显示完整可见窗口，默认只显示客户区），构造 `GdkMemoryTexture` 贴到 `GtkPicture`。

### 5.4 输入路径

- 鼠标移动/按键/滚轮：GTK 控制器把坐标换算到 guest 客户区坐标，写入输入环；代理 `SendInput` 绝对移动/按键/滚轮。
- 键盘：
  - 特殊键、F1–F12、Ctrl/Alt 组合映射为 Windows 虚拟键码 `VK_*` 并附带修饰键按下/抬起；
  - 普通字符按 UTF-16LE 文本事件分块发送，代理用 `SendInput` Unicode 输入；
  - 宿主输入法（IBus）可用时，`GtkIMContext` 先处理按键；提交的文本同样以 UTF-16 文本事件发送，退格删除映射为 Backspace。
- 输入法候选窗：客户端跟踪 Windows caret（`WfEvent.caret_*`）并在每次点击、焦点、几何变化时把转换后的窗口坐标通过 `gtk_im_context_set_cursor_location` 告诉 GTK，候选窗跟随 Windows 光标位置。

### 5.5 弹出菜单路径

Windows 的菜单和下拉列表是独立顶层窗口：

- `#32768`（菜单/右键菜单/子菜单）
- `ComboLBox`（ComboBox 下拉）
- 带 `WF_EVTF_POPUP` 标志、无标题且有 owner 的 `WS_POPUP`（例如 Keil/MFC 自定义弹出菜单）

客户端不把它们显示为普通独立窗口，而是创建无边框、无箭头、自动隐藏关闭的 `GtkPopover`，内部放 `GtkPicture`，挂到 owner 窗口的 `GtkPicture` 上。每帧根据弹出窗口客户区在 guest 屏幕中的位置、owner 的显示区域和缩放比例计算 popover 的 `pointing_to` 与 host 尺寸；点击/移动/滚轮事件通过 owner 坐标转换后发给 owner HWND。

### 5.6 实时缩放架构

拖动窗口边缘时最重要的是“跟手”且不产生反馈环：

- GTK 窗口先由合成器/指针即时改变大小，`GtkPicture` 以 `FILL` 模式跟手显示。
- 每次 `notify::default-width/height` 触发 `wf_on_window_configure`，通过 1ms 合并定时器计算最新 guest 目标尺寸并调用“单在途”发送逻辑：
  - 同一时刻最多一个 `WF_CMD_WINDOW_SET_RECT` 在途；
  - 拖动过程中的新尺寸只覆盖 `pending` 最新目标，不排队；
  - guest 返回的几何只有与在途目标误差 ≤2px 才算确认，确认后立刻发送最新 pending。
- guest 帧/几何事件**绝不会**调用 `gtk_window_set_default_size` 回写宿主窗口；这消除了“停下后窗口还在动”的反馈环。
- 停止 configure 约 110ms 后触发 settle 定时器，做最多 3 次有界的像素对齐（让 guest 客户区 + 边框精确等于 Picture 尺寸），仍不移动宿主窗口。
- 边框偏移使用 watcher 事件中的稳定 DWM 可见帧尺寸 `fw/fh`（相对客户区 `cw/ch` 求差），不使用 D3D 缩放瞬态帧尺寸，避免尾随修正；最大化客户区超出可见帧时也不会算错。
- Windows 代理在 `SetWindowPos` 成功后立即推送 `WF_EVT_WINDOW_UPDATE`，确认延迟为毫秒级；客户端发送请求约 35ms 最小间隔（约 28Hz），避免高频重设矩形把重应用拖到“未响应”。
- 帧描述符只用于取像素，不用来改逻辑窗口几何；几何全部以 `WfEvent` 为准，避免 WGC 重建期间纹理尺寸/客户区矩形短暂错位污染确认状态。
- guest 主动最大化/恢复通过 `WF_EVTF_MAXIMIZED` 调用 `gtk_window_maximize/unmaximize`；宿主最大化/全屏时客户端向代理申请任务栏租约，代理临时开启 Windows 任务栏自动隐藏使工作区变成整屏（Win10 最大化可见帧因此为 1920x1080 而不是 1920x1040），`wf_update_content_fit()` 仅在宿主分配与 guest 可见帧逐像素一致时用 `FILL`，有偏差时用 `CONTAIN` 保持比例、绝不非等比拉伸；退出最大化/全屏、关闭窗口、客户端退出/失联或代理被终止/重启时都会恢复原任务栏状态；DWM 的 `Ghost`（未响应替身）窗口直接忽略。
- 输入延迟优化：代理只在焦点事件时抢前台（不再每次按键/点击都 `AttachThreadInput + Sleep(10)`），输入线程批量消费事件并把连续鼠标移动合并为最新位置；客户端窗口销毁时先完成 GTK destroy 再释放 IM/状态，避免 focus-out 回调 use-after-free。

### 5.7 剪贴板

协议保留 1 MiB UTF-8 文本槽 `WF_CLIP_OFF` 和控制字段 `clip_seq/clip_len/clip_source`：

- **Windows → Linux**：代理剪贴板线程每 100ms 读 `CF_UNICODETEXT`，变化时写入槽、`source=1`、递增序号；客户端每 80ms 比较序号，把新文本 `gdk_clipboard_set_text` 到 Linux 剪贴板。
- **Linux → Windows**：客户端监听 `GdkClipboard::changed`，异步读取文本，变化时写入槽、`source=2`、递增序号；代理发现序号变化且 `source=2` 时写回 Windows 剪贴板。
- 双方都比较“最后已知文本”抑制回声，避免互相覆盖形成循环。当前仅同步纯文本。

### 5.8 USB 直通

USB 页面完全用纯 C 实现旧 Qt 工具的功能：

- 枚举 `/sys/bus/usb/devices`（排除 hub 和接口）。
- 通过 `virsh dumpxml <domain>` + `GMarkupParser` 解析 live XML 中的 USB hostdev。
- `virsh attach-device --live` / `detach-device --live`，XML 使用 `managed='yes'` 和 bus/device 地址定位。
- 自动直通规则按设备稳定身份保存（优先序列号，否则 VID:PID + 产品名），存在统一配置的 `[usb] autoRules`（base64 JSON）。
- 每 2 秒刷新：自动清理宿主已不存在的失效 hostdev；检测新插入且规则命中的设备自动直通；未插入的规则仍显示在列表底部可取消删除；手动取消后设备重插前不会抢回。

## 6. 配置与状态文件

| 路径 | 用途 |
| --- | --- |
| `~/.config/WinFerry/winferry.conf` | 统一配置（GKeyFile）：`[general]` 虚拟机名/项目目录，`[launch]` 窗口直通/标题栏/启动后最小化，`[usb] autoRules` |
| `~/.config/winferry-appcenter/match_terms.txt` | 窗口匹配关键字，每行一个子串；客户端每 400ms 热重载，变化时发 `WF_CMD_HELLO` 让代理重发窗口快照 |
| `~/.local/state/winferry-appcenter/client.pid` | 控制中心管理的转发客户端 PID |
| `~/.local/state/winferry-appcenter/client.log` | 转发客户端标准输出/错误日志 |

首次运行统一配置不存在时，会从旧 `winferry-appcenter.conf` 迁移常规设置，并从旧 `winferry-usbhost-gui.conf` 迁移自动直通规则。

## 7. 与旧原型的边界

- `winferry-control` 和 `winferry-client` 是当前唯一的 Linux 主线实现。
- 旧 Qt 工具源码已删除。
- 旧 Python 原型已移除；协议与交互行为以当前 C/C++ 实现和本文档为准。
