# WinFerry 开发指南

本文档说明如何搭建环境、构建、安装、运行、调试和扩展 WinFerry 当前主线（Linux 纯 C + GTK4，Windows 代理 C++20）。

## 1. 当前主线与历史代码

| 部分 | 语言/技术 | 状态 |
| --- | --- | --- |
| `winferry-control` | C17 + GTK4/GLib/GIO | 当前主线，统一的应用 / USB / 设置控制中心 |
| `winferry-client` | C17 + GTK4/GLib/GIO | 当前主线，独立的窗口转发客户端 |
| `winferry-core` | C17 + GLib/GIO | 两个 Linux 程序共用静态库 |
| `winferry-agent` | C++20 + Win32/WGC/WinRT/D3D11 | 当前主线，唯一的 C++ 模块 |
| `helper/winferry-shm-helper` | C | root 系统服务，转发 guest RAM memfd |
| 旧 `tools/*-gui`（Qt6） | C++/Qt6 | 已删除，由 `winferry-control` 替换 |

## 2. Linux 开发环境依赖

运行时需要的共享库（Ubuntu/Debian 包名示例）：

- `libgtk-4-1`、`libglib2.0-0`、`libgio-3.0` 等 GTK4 运行时（一般桌面系统已装）；
- 构建工具：`gcc`（支持 C17）、`cmake >= 3.20`、`ninja`、`pkg-config`；
- 构建头文件：`libgtk-4-dev`（以及它的依赖 dev 包，如 `libglib2.0-dev`、`libcairo2-dev`、`libpango1.0-dev` 等）；
- 控制面命令：`virsh`（`libvirt-clients`）、`libvirt` 服务、当前用户属于 `libvirt` 组；
- 共享内存 helper 以 root systemd 服务运行（见第 6 节）。

标准做法：

```bash
sudo apt install build-essential cmake ninja-build pkg-config libgtk-4-dev libvirt-clients
```

### 2.1 没有 root / 系统没装 GTK4 dev 头文件时

如果只能安装 GTK4 运行时（例如桌面自带 `libgtk-4-1`），但没有 `libgtk-4-dev`，项目提供本地无 root 的 dev sysroot 方案：

```bash
scripts/setup-gtk4-dev-local.sh
source scripts/linux-env.sh
```

`setup-gtk4-dev-local.sh` 做的是：

1. 用 `apt-get download` 拉取 GTK4 及其依赖的 `-dev` 包到 `.deps/debs/`（不需要 root；不修改系统目录）；
2. `dpkg-deb -x` 解压到 `.deps/gtkdev/`；
3. 为其中指向 `.so` 的开发符号链接创建到系统运行时库的链接，并在需要时复用 `/usr/include/libpng16`；
4. `scripts/linux-env.sh` 会设置 `PKG_CONFIG_SYSROOT_DIR=.deps/gtkdev` 和 `PKG_CONFIG_PATH`，让 `pkg-config gtk4` 找到头文件和 `.pc`。

`.deps/` 已在 `.gitignore` 中忽略。当前工作区已经准备好 `.deps/gtkdev`，因此直接运行 `scripts/build-linux.sh` 即可构建。

## 3. 构建与安装 Linux 程序

### 3.1 一键构建

```bash
scripts/build-linux.sh
```

产物：

```text
linux/build/winferry-client
linux/build/winferry-control
```

脚本内部等价于：

```bash
source scripts/linux-env.sh
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
```

### 3.2 安装到用户目录并注册桌面入口

```bash
scripts/install-linux.sh
```

安装内容：

- `~/.local/bin/winferry-client`
- `~/.local/bin/winferry-control`
- `~/.local/share/applications/winferry-control.desktop`（名称“WinFerry 控制中心”）
- 删除旧的 `winferry-appcenter.desktop`、`winferry-usbhost.desktop` 桌面入口。

`winferry-control` 查找 `winferry-client` 的顺序是：自身可执行文件同目录 → 项目 `linux/build/...` → `~/.local/bin/winferry-client` → `PATH`。所以安装到同一个 `~/.local/bin` 最省事；开发时直接运行 `linux/build/winferry-control` 也能找到 `linux/build/winferry-client`。

### 3.3 手动使用 gcc（可选，快速实验）

```bash
source scripts/linux-env.sh
gcc -std=c17 -O2 -Wall -Wextra -I linux/core -I protocol \
    linux/core/*.c linux/client/*.c -o /tmp/winferry-client \
    $(pkg-config --cflags --libs gtk4) -lm
gcc -std=c17 -O2 -Wall -Wextra -I linux/core -I linux/control -I protocol \
    linux/core/*.c linux/control/*.c -o /tmp/winferry-control \
    $(pkg-config --cflags --libs gtk4) -lm
```

## 4. 运行方式

### 4.1 正常桌面使用

从应用菜单打开 “WinFerry 控制中心”，或终端运行：

```bash
winferry-control
```

- “应用”页：自动读取 Windows 开始菜单软件，可搜索筛选、双击或点“启动选中软件”。顶部“窗口直通：开/关”控制是否打开独立转发窗口。
- “USB 直通”页：勾选“转发”立即直通/断开；“自动直通”记住设备（需要保持控制中心运行）。每 2 秒自动刷新。
- “设置”页：虚拟机名、项目目录、窗口直通开关、原生 Windows 标题栏模式、启动软件后最小化控制中心。
- 右上角菜单：刷新软件列表、重启/关闭转发客户端、首选项、退出。

控制中心关闭后已启动的 `winferry-client` 会继续运行，转发窗口不会消失。

### 4.2 单独运行转发客户端（调试/无控制中心）

```bash
# 默认：Linux 原生标题栏，只显示 Windows 客户区
winferry-client --match notepad --domain win10-phys

# 原生 Windows 标题栏：Linux 窗口无边框，显示完整 Windows 窗口
winferry-client --match notepad --domain win10-phys --windows-titlebar

# 匹配词文件（可被控制中心热更新，每行一个子串）
winferry-client --match-file ~/.config/winferry-appcenter/match_terms.txt --domain win10-phys --windows-titlebar
```

常用参数：

| 参数 | 作用 |
| --- | --- |
| `--match SUBSTR` | 只转发标题/类名包含该子串的窗口 |
| `--match-file PATH` | 每行一个匹配子串，每 400ms 检查变化并热重载 |
| `--windows-titlebar` | 无边框模式，显示完整 Windows 窗口（含 Windows 标题栏） |
| `--domain NAME` | libvirt 虚拟机名 / QEMU 命令行 `guest=` 标签，默认 `win10-phys` |
| `--pfn PATH` | 显式指定 PFN 表本地文件；不指定时优先 QGA 读 guest 文件，再读本地默认路径 |
| `--socket PATH` | shm helper socket 路径，默认 `/run/winferry/shm-helper.sock` |
| `--no-auto-restart` | 代理无响应时不自动通过 QGA 重启 |

**注意**：同一时刻只应有一个 `winferry-client` 连接同一个 Windows 代理（共享内存环和输入/命令环是单消费者/单生产者语义）。控制中心会通过 `client.pid` 避免重复启动；手动调试前先关闭由控制中心启动的客户端。

### 4.3 X11/Xvfb 测试环境

无头测试或强制走 X11：

```bash
xvfb-run -a -s "-screen 0 1500x950x24" bash -c '
  export GDK_BACKEND=x11 GTK_IM_MODULE=ibus XDG_RUNTIME_DIR=/run/user/1000
  unset WAYLAND_DISPLAY
  winferry-client --match notepad --windows-titlebar
'
```

控制中心与客户端的启动包装会尊重调用者已设置的 `GDK_BACKEND`：如果显式设为 `x11`，就保留 DISPLAY；否则默认 `wayland`。

## 5. 配置、状态与日志位置

| 路径 | 说明 |
| --- | --- |
| `~/.config/WinFerry/winferry.conf` | 统一设置：`[general] domain/repoDir`，`[launch] useWinferry/windowsTitlebar/minimizeOnLaunch`，`[usb] autoRules`（base64 JSON） |
| `~/.config/winferry-appcenter/match_terms.txt` | 软件匹配关键字（小写，每行一个）；控制中心追加，客户端热重载 |
| `~/.local/state/winferry-appcenter/client.pid` | 控制中心管理的客户端 PID |
| `~/.local/state/winferry-appcenter/client.log` | 客户端日志（bash 包装的 stdout/stderr） |
| `~/.config/winferry-appcenter/match_terms.txt` | 与上面相同（历史路径保留） |

首次启动统一配置不存在时，会从旧 `winferry-appcenter.conf` 迁移设置，从 `winferry-usbhost-gui.conf` 迁移自动直通规则；USB 页面会把规则写回统一配置。

## 6. 虚拟机、代理与 memfd helper

### 6.1 QEMU / libvirt 要求

- 虚拟机名默认 `win10-phys`，QEMU 命令行需带 `guest=win10-phys`（helper 用它校验目标进程，客户端用它找 QEMU PID）。
- guest RAM 使用 `memory-backend-memfd`（helper 会找 `/proc/<qemu_pid>/fd` 里指向 memfd 的最大合适 fd）。
- QEMU 当前内存布局按 q35、12 GiB 配置（协议映射假定物理地址 0–2 GiB 与 ≥4 GiB 两段）；修改虚拟机内存大小时需要同步检查 `linux/core/wf_shm.c` 的 `WF_BELOW_4G_SIZE` / `WF_ABOVE_4G_BASE`。
- QGA（QEMU Guest Agent）在 guest 中可用，`virsh qemu-agent-command <domain> '{"execute":"guest-ping"}'` 能返回 `{}`。

### 6.2 memfd helper 服务

源码 `helper/winferry-shm-helper.c`，systemd 单元 `helper/winferry-shm-helper.service`，安装脚本 `scripts/install-helper.sh`。单元关键参数：

```text
ExecStart=/usr/local/libexec/winferry-shm-helper --socket /run/winferry/shm-helper.sock \
  --allow-uid 1000 --vm-name win10-phys --min-size-mb 1024 --max-size-mb 65536
```

检查状态：

```bash
systemctl status winferry-shm-helper
ls -l /run/winferry/shm-helper.sock
```

### 6.3 Windows 代理编译与部署

代理源码在 `agent-win/src/winferry_agent.cpp`，构建环境为 guest 内 MinGW（路径示例 `D:\Program\mingw64\bin\x86_64-w64-mingw32-g++.exe`），使用仓库源码 `D:\Project\winferry\agent-win\src\winferry_agent.cpp` 和协议头 `D:\Project\winferry\protocol\winferry_protocol.h`（或同步到 `D:\winferry\include\winferry_protocol.h`）：

```powershell
& 'D:\Program\mingw64\bin\x86_64-w64-mingw32-g++.exe' -std=c++20 -O2 -DUNICODE -D_UNICODE `
  -DINITGUID -D_WIN32_WINNT=0x0A00 -static -static-libgcc -static-libstdc++ `
  -I D:\winferry\spike\fixinc -I D:\Project\winferry\protocol `
  D:\Project\winferry\agent-win\src\winferry_agent.cpp `
  -o C:\Windows\Temp\winferry-agent-new.exe `
  -ld3d11 -ldxgi -lruntimeobject -lole32 -loleaut32 -luuid -luser32 -lgdi32 -lpsapi -ldwmapi -lshell32 -lversion
```

部署（通过 QGA 的 PowerShell）：

```powershell
Stop-ScheduledTask -TaskName WinFerryAgent -ErrorAction SilentlyContinue
Get-Process winferry-agent -ErrorAction SilentlyContinue | Stop-Process -Force
Copy-Item C:\Windows\Temp\winferry-agent-new.exe C:\Windows\Temp\winferry-agent.exe -Force
Start-ScheduledTask -TaskName WinFerryAgent
```

- 计划任务 `WinFerryAgent` 以交互式管理员 `admin` 运行（Session 1），不是 Session 0；否则 WGC 看不到交互桌面窗口。
- 代理日志：`D:\winferry\logs\agent.log`；PFN 文件：`C:\Windows\Temp\winferry-shm.txt`；任务栏临时状态文件：`C:\Windows\Temp\winferry-taskbar-state.txt`。
- 代理启动时会额外拉起同名 `--taskbar-watchdog` 子进程；正常退出/重启时脚本按进程名停止两者，若强杀父进程，watchdog 会立即恢复任务栏；任务栏原状态丢失前代理不会开启 auto-hide。
- 编译约 30 秒，QGA 轮询要留足时间（不要用很短的超时）。
- 重启代理后，旧的共享内存映射会失效，正在运行的 `winferry-client` 需要重启（控制中心菜单“重启转发客户端”或重新启动软件）。
- 仓库 `scripts/restart-guest-agent.sh` 可在宿主直接通过 QGA 重启代理，客户端 `connect_agent()` 首次失败也会尝试调用它。

### 6.3.1 guest 磁盘空间不足的排查

控制中心通过任务计划程序注册临时任务 `WinFerryAppLaunch` 来启动 Windows GUI 软件；如果 guest 的 C: 盘写满，`Register-ScheduledTask` 会立刻报“磁盘空间不足”，控制中心会立即显示该原因（脚本 `try/catch` 输出 `ERR:`）。检查：

```powershell
Get-PSDrive C | Select Used,Free
```

可安全清理的常见缓存：用户 `AppData\Local\Temp`、`CrashDumps`、`C:\Windows\Temp`（保留 `winferry*`）、`SoftwareDistribution\Download`、`pip\cache`、VS Code 的 `Crashpad/CachedData` 等。不要删除 `Program Files`、`AppData\Local\Programs`、Keil/Arm 工具链或文档等用户数据。长期建议扩大虚拟机磁盘或把大型工具装到 D: 盘。

### 6.4 使用 QGA 做宿主端测试

```bash
# 执行 PowerShell
virsh qemu-agent-command win10-phys '{"execute":"guest-exec","arguments":{"path":"powershell.exe","arg":["-NoProfile","-Command","Get-Process notepad | Select-Object Id"],"capture-output":true}}'
# 用返回的 pid 查询结果（out-data 是 base64）
virsh qemu-agent-command win10-phys '{"execute":"guest-exec-status","arguments":{"pid":1234}}'
```

项目本地测试常用临时脚本 `/tmp/qga_run.py`（封装 guest-exec + 轮询 + base64 解码），不是仓库必需组件。测试交互式会话（剪贴板、启动软件）时，QGA 的 SYSTEM Session 0 直接运行 GUI/Set-Clipboard 不会影响用户桌面；应通过创建 `-LogonType Interactive -RunLevel Highest -UserId admin` 的临时计划任务在 Session 1 执行。

## 7. 调试与验证

### 7.1 客户端日志与调试变量

- `client.log` 中关键日志见 `docs/CODE-READING.md` 第 6.7 节。
- 环境变量：
  - `WF_RESIZE_DEBUG=1`：打印每次 resize 确认和像素对齐尝试；
  - `WF_POPUP_DEBUG=1`：打印 popup 点击/移动的坐标换算；
  - `WF_CURSOR_DEBUG=1`：打印边缘光标变化。
- 日志包含 `window add` 说明共享内存与 WGC 正常；包含 `resize request` 说明几何同步在跑；`STATUS` 每 2 秒打印各窗口 fps。

### 7.2 建议的改动验证项

- **共享内存/帧路径改动**：启动客户端匹配 Notepad，确认出现 `window add` 和 `STATUS windows=1 ... fps>0`。
- **缩放状态机改动**：Xvfb 下模拟连续 resize（如用 X11 `XResizeWindow` 50 步从 820x620 到 1120x820，间隔 8ms），确认：
  - 拖动期间有多次 `resize request` 且逐次确认；
  - `window fit` 次数为 0；
  - 停止后没有尾随尺寸请求；
  - 最终 Picture 尺寸与 guest 显示尺寸精确相等（像素对齐）。
- **剪贴板**：在 Xvfb 客户端上分别用宿主 GTK 程序设置/读取剪贴板，配合 Windows 交互式计划任务 `Set-Clipboard` / `Get-Clipboard -Raw` 验证中英文双向同步，日志出现 `clipboard host->guest` 与 `clipboard guest->host`。
- **应用中心**：启动控制中心等待加载软件数量（89 个左右取决于机器），`--search Notepad` 过滤后点击“启动选中软件”，确认 Windows 出现 Notepad、匹配词文件新增条目、`client.pid` 与 `client.log` 更新、转发窗口出现。
- **USB 页面**：确认设备行、已转发状态、未插入规则行与底部状态统计；勾选/取消“自动直通”后检查 `winferry.conf` 中 `[usb] autoRules` 变化。实际 attach/detach 需要谨慎，避免影响正在使用的键鼠/调试器。
- **弹出菜单**：在 Keil/记事本等窗口打开右键菜单或 ComboBox 下拉，客户端日志应有 `popup add` / `popup frame`，Xvfb 截图可见菜单且点击能触发菜单项。

### 7.3 纯 C 代码质量建议

- 编译保持 `-Wall -Wextra` 零警告；后续可在 CI 加 `-Werror`、ASan/UBSan 构建跑核心协议解析测试（`wf_json`、PFN 解析、`wf_run_command` 超时）。
- 所有 GLib 定时器的 source id 存在对象里，销毁前移除；所有信号回调的 user_data 在对象释放前 `g_signal_handlers_disconnect_by_data`。
- 手动内存管理容易出错的地方集中在 `usb.c` 的行/规则容器所有权转移和 `GHashTable` 的 key/value destroy 函数，修改时注意不要双重释放。
- 不要在主线程里 `fork` 后执行不安全的复杂操作；运行外部命令统一用 `wf_run_command` 或分离启动 `wf_spawn_detached_bash`。

## 8. 常见开发任务怎么改

### 8.1 增加一个新的窗口事件标志

1. 在 `protocol/winferry_protocol.h` 定义 `WF_EVTF_*`；
2. 同步到 Windows 代理构建目录的 `include/winferry_protocol.h`；
3. 代理 `watcher_thread` 填写 `WinInfo.flags` / `fill_event`；
4. 客户端在 `window.c` / `poll.c` 处理该标志。

### 8.2 增加控制中心页面

1. 在 `linux/control/control.h` 的 `Control` 中加该页面的 widget/数据字段；
2. 新建 `xxx.c`，实现 `GtkWidget *control_xxx_page_new(Control *c)` 及刷新/回调；
3. 加进 `linux/CMakeLists.txt` 的 `winferry-control` 源文件列表；
4. 在 `control/main.c` 的 `on_activate()` 中 `gtk_notebook_append_page()`；
5. 如需共享配置，用 `wf_config_keyfile_string/set_keyfile_string` 读写自定义 `[group]`，不要破坏现有 `[general]/[launch]/[usb]`。

### 8.3 替换或扩展弹出菜单策略

- 代理决定哪些窗口打 `WF_EVTF_POPUP`（`winferry_agent.cpp` 的窗口过滤/枚举逻辑）；
- 客户端 `popup.c` 决定如何渲染和映射输入；位置计算依赖 owner 的显示区域和 `WfEvent`/`WfFrameDesc` 几何字段，改坐标公式时务必同步检查 `popup_owner_coords()` 和 `wf_on_popup_frame()` 两边互为逆变换。

### 8.4 后续改进方向（可选）

- 控制中心 ↔ 客户端从 PID 文件/匹配文件升级为 Unix socket IPC（状态查询、按 HWND/应用直接请求转发、更可靠的停止/重启）。
- 控制中心 QGA/virsh 的同步调用改为 `GTask` 工作线程，避免刷新时界面短暂停顿。
- 剪贴板扩展支持图片/文件（协议新增独立区域/消息类型）。
- 无边框模式双击 Windows 标题栏最大化/还原。
- 144 Hz/刷新率与 QXL 图形配置优化（当前按需求暂不处理刷新率）。

## 9. 打包与发布检查清单

修改代码后建议至少执行：

```bash
scripts/build-linux.sh
```

并手动跑一遍：

1. 应用页刷新并启动一个软件，确认独立转发窗口出现；
2. 拖动缩放窗口（两种标题栏模式至少一种）；
3. 打开右键菜单/下拉框点击；
4. 中英文复制粘贴双向；
5. USB 页面刷新与规则保存/取消。

旧 Python 原型和旧 Qt 工具已移除，不再属于主线。
