# WinFerry 共享内存协议说明

协议定义唯一来源：`protocol/winferry_protocol.h`（C/C++ 共用）。
客户端 C 实现见 `linux/core/wf_shm.[ch]`，Windows 代理实现见 `agent-win/src/winferry_agent.cpp`。

## 1. 整体内存布局

Windows 代理申请一块 **64 MiB AWE 缓冲区**（`WF_AWE_SIZE_BYTES`，锁定的物理页），按 4 KiB 分页。
Linux 端不直接知道这块虚拟地址，而是把 AWE 的每个物理页（PFN）通过 QEMU guest RAM `memfd` 映射出来，得到每个 AWE 页在 memfd 中的偏移。于是 AWE 缓冲区的任意偏移 `off` 可以翻译成：

```text
page_index = off / 4096
in_page    = off % 4096
host_addr  = mmap_base + page_off[page_index] + in_page
```

`page_off[i]` 由 PFN 表第 i 项计算（q35 guest 内存布局：物理地址 < 2 GiB 直接映射；≥ 4 GiB 时映射为 `phys - 4 GiB + 2 GiB`；落在 2–4 GiB PCI MMIO 洞则非法）。

### 1.1 AWE 缓冲区内的区域划分

| 常量 | 偏移 | 容量 | 说明 |
| --- | --- | --- | --- |
| `WF_CTL_OFF` | 0 | 4 KiB | 控制块 `WfControl` |
| `WF_EVT_OFF` | 4096 | 256 × 352 B | 窗口事件环 `WfEvent` |
| `WF_CMD_OFF` | 94208 | 256 × 64 B | 宿主→代理命令环 `WfCommand` |
| `WF_INPUT_OFF` | 110592 | 1024 × 48 B | 宿主→代理输入环 `WfInputEvent` |
| `WF_FRAME_OFF` | 163840 | 256 × 128 B | 帧描述符环 `WfFrameDesc` |
| `WF_DATA_OFF` | 1048576 | 48 MiB | 帧像素数据环（BGRA8 紧密排列） |
| `WF_CLIP_OFF` | 52428800 | 1 MiB | UTF-8 文本剪贴板槽 |

数据环是字节环，帧数据可能跨越 48 MiB 末尾回绕；读取时 `wf_read_data_ring()` 分两段拷贝。

## 2. 控制块 `WfControl`

结构体按 1 字节对齐（`#pragma pack(push,1)`），总大小必须为 4096 字节，头文件用 `_Static_assert`/`static_assert` 检查。

### 2.1 头部字段

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `char magic[8]` | 固定 `"WFCTL001"` |
| 8 | `uint32_t version` | 协议版本，当前 4（增补仅同步任务栏租约的命令 `WF_CMD_TASKBAR_SYNC`） |
| 12 | `uint32_t page_size` | 4096 |
| 16 | `uint32_t total_pages` | AWE 总页数 16384 |
| 20 | `uint32_t buffer_id` | 代理缓冲区 ID（当前 1） |
| 24..76 | `evt_off, evt_cap, cmd_off, cmd_cap, input_off, input_cap, frame_off, frame_cap, data_off, data_size` | 各区域偏移/容量，代理启动时写入 |

### 2.2 环形队列头尾指针

每个字段占 64 字节间隔（实际用 8 字节，其余 56 字节填充到下一个 cacheline/64 字节边界），偏移如下：

| 偏移 | 字段 | 偏移 | 字段 |
| --- | --- | --- | --- |
| 64 | `evt_head` | 128 | `evt_tail` |
| 192 | `cmd_head` | 256 | `cmd_tail` |
| 320 | `input_head` | 384 | `input_tail` |
| 448 | `frame_head` | 512 | `frame_tail` |
| 576 | `data_head` | 640 | `data_tail` |
| 704 | `heartbeat_ms` | 768 | `agent_pid` |

**队列语义**：

- `evt`：代理是生产者，写 `evt_head`；客户端是消费者，推进 `evt_tail`。
- `cmd`、`input`：客户端是生产者，写 `cmd_head` / `input_head`；代理是消费者，推进 `cmd_tail` / `input_tail`。
- `frame`、`data`：代理是生产者，写 `frame_head` / `data_head`；客户端读帧描述符和像素后推进 `frame_tail` / `data_tail`。
- 判断满：`head - tail >= capacity`（无符号差值）。索引 = `head % capacity` 或 `tail % capacity`。
- 数据环的 `data_tail` 推进量是所读取的全部帧描述符 `data_len` 之和，包括被客户端跳过的旧帧。

### 2.3 其他字段

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 832 | `session_state` | 会话状态（预留） |
| 896 | `char session_name[32]` | 会话名，如 `win10-phys` |
| 928 | `uint64_t clip_seq` | 剪贴板文本版本号（64 字节间隔） |
| 992 | `uint64_t clip_len` | 剪贴板文本 UTF-8 字节数（64 字节间隔） |
| 1056 | `uint32_t clip_source` | 1 = Windows/guest 写入，2 = Linux/host 写入（64 字节间隔） |
| 1120 | `char launch_path[1024]` | 控制中心经客户端 IPC 写入的 UTF-8 `.lnk` 路径，供 `WF_CMD_LAUNCH_APP` 使用 |
| 2144..4096 | `_pad` | 保留 |

**剪贴板序号协议**：

- 代理启动时把 `clip_seq` 作为本线程 `last_seq`。
- Linux 写文本：写 `WF_CLIP_OFF`、`clip_len`、`clip_source=2`，再把 `clip_seq = max(cur,本地序号)+1`。
- Windows 读线程发现 `clip_seq != last_seq` 且 `source==2`：读文本，若与 `last_text` 不同就写入 Windows 剪贴板；再检查 `clip_seq` 未变才接受该序号。
- Windows 文本变化：代理写 `WF_CLIP_OFF`、`clip_len`、`clip_source=1`，`InterlockedExchange64` 把 `clip_seq` 设为 `last_seq+1`。
- Linux 每 80ms 检查 `clip_seq`，变化且 `source==1` 时更新 `GdkClipboard`；通过 `app->clip_text` 比较抑制自己刚写入触发的回声。

## 3. 事件环 `WfEvent`（352 字节，代理→客户端）

```c
typedef struct WfEvent {
    uint32_t type;          // WF_EVT_WINDOW_ADD=1, UPDATE=2, REMOVE=3
    uint32_t flags;         // WF_EVTF_* 位标志
    uint64_t window_id;     // Windows HWND
    uint32_t pid;
    int32_t  menu_h;        // Windows 菜单栏高度（Linux 原生标题栏模式保留）
    int32_t  wx, wy, ww, wh; // 外框矩形 GetWindowRect（guest 屏幕坐标）
    int32_t  cx, cy, cw, ch; // 客户区相对可见帧原点的偏移 + 客户区大小
    uint32_t dpi;
    int32_t  caret_x, caret_y, caret_w, caret_h; // 文本光标相对客户区；w/h<=0 表示未知
    char     title[184];    // UTF-8，NUL 填充
    char     cls[52];       // 窗口类名 UTF-8
    uint16_t min_w, min_h;  // WM_GETMINMAXINFO 外框最小尺寸（0=未指定）
    uint16_t max_w, max_h;  // WM_GETMINMAXINFO 外框最大尺寸（0=未指定）
    int32_t  fx, fy, fw, fh; // DWM 扩展边框（可见窗口，含 1px 边框）原点和宽高
    int32_t  work_x, work_y, work_w, work_h; // 采样时的 guest 主工作区 rcWork
} WfEvent;
```

`flags` 取值：

| 标志 | 值 | 含义 |
| --- | --- | --- |
| `WF_EVTF_VISIBLE` | 0x1 | 可见（预留） |
| `WF_EVTF_MINIMIZED` | 0x2 | 窗口最小化 |
| `WF_EVTF_MAXIMIZED` | 0x4 | 窗口最大化 |
| `WF_EVTF_TOOLWINDOW` | 0x8 | 工具窗口（预留） |
| `WF_EVTF_POPUP` | 0x10 | 弹出窗口（`#32768`、`ComboLBox`、无标题有 owner 的 `WS_POPUP`） |
| `WF_EVTF_CAPTURE_FAIL` | 0x80000000 | 该窗口 WGC 捕获失败，客户端跳过 |

**关键语义**：

- `WINDOW_ADD`/`UPDATE` 携带当前完整窗口信息；`REMOVE` 只需要 `window_id`（其余字段可为 0）。
- 客户端启动或收到 `WF_CMD_HELLO` 后，代理会把当前所有窗口以 `WINDOW_ADD` 重新推一遍，因此客户端可随时重连/重载匹配词。
- 事件环每 120ms watcher 轮询产生；帧描述符（下一节）里的几何更“新鲜”，客户端同时用帧描述符更新 `cw/ch/content_w/h`。
- `fx/fy/fw/fh` 是 `DWMWA_EXTENDED_FRAME_BOUNDS` 的可见帧矩形，必须显式下发：最大化窗口的客户区会超出可见帧（例如 Win10 最大化时 `cy=-8`、客户区高度比可见帧多 8px），只靠 `cx/cy/cw/ch` 无法还原可见窗口尺寸；客户端用 `fw/fh` 做 1:1 排版、鼠标/IME 坐标映射和边框裁剪。旧代理未填 `fw/fh` 时客户端回退到旧的 `cw+max(0,cx)+1` 公式。

## 4. 命令环 `WfCommand`（64 字节，客户端→代理）

```c
typedef struct WfCommand {
    uint32_t type;
    uint32_t flags;
    uint64_t window_id;
    int32_t  a, b, c, d;
    uint32_t reserved[8];
} WfCommand;
```

| 命令 | 值 | 参数与行为 |
| --- | --- | --- |
| `WF_CMD_CAPTURE_START` | 1 | 为 `window_id` 启动 WGC 捕获线程（已存在则忽略/重启） |
| `WF_CMD_CAPTURE_STOP` | 2 | 停止该窗口捕获线程 |
| `WF_CMD_WINDOW_CLOSE` | 3 | 向窗口 `PostMessage(WM_CLOSE)` |
| `WF_CMD_WINDOW_MINIMIZE` | 4 | `ShowWindow(SW_MINIMIZE)` |
| `WF_CMD_WINDOW_FOCUS` | 5 | 强制窗口到前台（`force_foreground`） |
| `WF_CMD_WINDOW_SET_RECT` | 6 | `a=x, b=y, c=外框宽, d=外框高`（guest 屏幕像素）；若最小化/最大化先 `SW_RESTORE`，再 `SetWindowPos(...SWP_NOZORDER|SWP_NOACTIVATE)` |
| `WF_CMD_HELLO` | 7 | 重新发送当前所有窗口的 `WINDOW_ADD` 快照 |
| `WF_CMD_WINDOW_RESTORE` | 8 | 恢复 guest 窗口（`SW_RESTORE`）并释放该窗口的任务栏租约 |
| `WF_CMD_WINDOW_MAXIMIZE` | 9 | 让 guest 窗口最大化；`flags & WF_CMDF_ZOOM_TASKBAR` 时先临时开启任务栏自动隐藏（`a`=客户端 session token），使工作区变成整屏后再最大化 |
| `WF_CMD_CLIENT_HEARTBEAT` | 10 | 客户端每秒发送的存活心跳；`a`=客户端 session token，代理按 token 在窗口租约丢失 5 秒后恢复任务栏 |
| `WF_CMD_CLIENT_SHUTDOWN` | 11 | 客户端正常退出时释放 `a`=session token 拥有的全部任务栏租约（不恢复/不关闭窗口） |
| `WF_CMD_LAUNCH_APP` | 12 | 代理在后台线程用 `ShellExecuteExW` 启动 `WF_CTL_LAUNCH_PATH` 中的快捷方式（控制中心快速启动路径，不经过 QGA/计划任务） |
| `WF_CMD_TASKBAR_SYNC` | 13 | 只申请/释放任务栏租约（`flags & WF_CMDF_ZOOM_TASKBAR` 为申请，否则释放；`a`=session token），不调用 `ShowWindow`，避免 guest 顶部最大化/还原按钮产生窗口状态回环 |

`window_id == 0` 只对 `HELLO`、`CAPTURE_*`、心跳/退出等全局命令有意义；其余窗口命令对 0 无操作。`flags` 在 `WF_CMD_WINDOW_MAXIMIZE` 中使用 `WF_CMDF_ZOOM_TASKBAR`（0x1）：客户端最大化或全屏宿主窗口时临时 auto-hide Windows 任务栏，让 `rcWork == rcMonitor`；退出最大化/全屏或客户端消失后恢复原任务栏状态。

## 5. 输入环 `WfInputEvent`（48 字节，客户端→代理）

```c
typedef struct WfInputEvent {
    uint32_t type;       // WF_INPUT_KEY/TEXT/MOUSE_MOVE/MOUSE_BUTTON/MOUSE_WHEEL/FOCUS
    uint32_t flags;      // WF_INPUTF_KEYUP / EXTENDED / BUTTON_DOWN
    uint64_t window_id;
    int32_t  a, b, c, d;
    uint32_t pad[4];
} WfInputEvent;
```

| 类型 | 值 | `a/b/c/d` 含义 |
| --- | --- | --- |
| `WF_INPUT_KEY` | 1 | `a=vk` 虚拟键码；`flags` 可带 `KEYUP`（抬起）、`EXTENDED`（扩展键，如方向键/Home） |
| `WF_INPUT_TEXT` | 2 | 从偏移 16 开始的 32 字节是 UTF-16LE 文本（最多 16 个码元），`a..d` + `pad` 共同占用 |
| `WF_INPUT_MOUSE_MOVE` | 3 | `a=x, b=y`（guest 客户区坐标，代理换算为绝对屏幕坐标） |
| `WF_INPUT_MOUSE_BUTTON` | 4 | `a=button`（1=左，2=右，3=中）；`flags & BUTTON_DOWN` 表示按下，否则抬起 |
| `WF_INPUT_MOUSE_WHEEL` | 5 | `a=delta`（滚动量，通常 ±120 的倍数） |
| `WF_INPUT_FOCUS` | 6 | 使该窗口到前台 |

**修饰键约定**：Ctrl/Alt/Shift 不是靠标志位附带，而是由客户端显式先发 `WF_INPUT_KEY` 按下事件（`0x11`/`0x12`/`0x10`，不带 KEYUP），再发目标键按下+抬起，最后按相反顺序发修饰键 KEYUP 事件。

**文本事件布局细节**：`WfInputEvent` 头部正好 16 字节，后面 32 字节；`linux/core/wf_shm.c` 的 `wf_push_input_text()` 把 UTF-16 码元按小端写入一个 32 字节临时数组，再 `memcpy((uint8_t*)&ev + 16, raw, 32)`。代理 `handle_input` 同样从偏移 16 读取 16 个 `uint16_t` 转成 `KEYEVENTF_UNICODE` 注入。

## 6. 帧描述符 `WfFrameDesc`（128 字节）与数据环

```c
typedef struct WfFrameDesc {
    uint32_t type;        // WF_FRAME_FULL = 1
    uint32_t format;      // WF_FMT_BGRA8 = 1
    uint64_t window_id;
    uint32_t seq;         // 递增序号（当前是 frame_head+1）
    uint32_t width;       // 交付给客户端的可见帧宽（已按 DWM 边框裁剪）
    uint32_t height;      // 交付给客户端的可见帧高
    uint32_t content_w;   // 与 width 相同（兼容字段）
    uint32_t content_h;   // 与 height 相同（兼容字段）
    uint32_t data_off;    // 在数据环内的起始偏移（客户端实际按 data_tail 顺序计算 ring_off）
    uint32_t data_len;    // 本帧字节数 = width * height * 4
    int32_t  wx, wy, ww, wh; // 捕获时外框矩形（GetWindowRect）
    int32_t  cx, cy, cw, ch; // 客户区相对可见帧原点的偏移 + 客户区大小
    uint64_t timestamp_ms;
    int32_t  vis_x, vis_y; // 标题栏模式裁剪起点（当前为 0,0）
    int32_t  tex_x, tex_y; // 可见帧在 guest 屏幕中的原点（DWM 边框 left/top）
    int32_t  def_x, def_y, def_w, def_h; // Linux 原生标题栏模式裁剪区域（菜单栏+客户区）
    uint8_t  pad[12];
} WfFrameDesc;
```

### 6.1 像素格式与裁剪

- 像素格式 BGRA8，紧密排列，每行 `width * 4` 字节（staging texture 的 RowPitch 在代理端已按行拷贝成紧密排列）。
- 代理不再通过扫描像素 alpha 推导裁剪框，而是按 `DWMWA_EXTENDED_FRAME_BOUNDS` 的可见窗口矩形做规范裁剪（WGC 取纹理左上 `(0,0)` 起 `fw×fh`，PrintWindow 取 `fb-wr` 偏移起 `vw×vh`），并把交付像素的 alpha 强制为 255。这样外层 1px 窗口边框不会因 WGC 偶发 alpha=0 被当作透明 padding 裁掉，也不会与 Linux 背景混合而时隐时现。
  - `--windows-titlebar`：直接显示完整可见窗口（含 Windows 标题栏、1px 边框与菜单栏）；
  - 默认模式：裁剪 `def_x/def_y/def_w/def_h`（Windows 菜单栏 + 客户区，不含 Windows 标题栏），由 Linux 窗口自己的标题栏装饰。
- 帧描述符每次产生时会现场读取当前窗口几何，因此它比 120ms 事件 watcher 更及时；客户端 `wf_on_frame()` 会用帧描述符的 `cx/cy/cw/ch` 更新 `WinState`，并触发 `wf_win_geometry_changed(st,"frame")` 用于缩放确认。

### 6.2 客户端读帧策略

`wf_poll_tick()` 一次读取最多 256 个帧描述符；对同一 `window_id` 只保留最后一个索引的最新帧，其余帧仅累加 `data_len` 推进 `ring_off` 并跳过。这样客户端处理慢时延迟不会无界增长，只会失去中间帧。

## 7. PFN 表文件（代理 → 客户端）

代理把 AWE 物理页号写到 `C:\Windows\Temp\winferry-shm.txt`（临时文件 + `MoveFileEx` 原子替换），格式：

```text
magic=WFBUF001 version=4 buffer_id=1 pages=16384 page_size=4096 size_mb=64 pid=<agent_pid>
0 0x<pfn0>
1 0x<pfn1>
...
16383 0x<pfn_last>
```

Linux 客户端解析要求 `magic` 匹配、`pages == 16384`、实际 PFN 行数完整。优先通过 QGA `guest-file-read` 读取 guest 内文件；失败再读本地文件（默认 `/mnt/1B5373A67C417B0A/winferry/run/shm.txt`，可用 `--pfn` 覆盖）。

## 8. memfd helper 协议

`helper/winferry-shm-helper.c` 作为 root systemd 服务监听 `/run/winferry/shm-helper.sock`。协议非常简单：

1. 客户端连接 Unix socket，发送 ASCII 行：`GET <qemu_pid>\n`。
2. helper 校验对端 uid（默认 1000，`--allow-uid`）以及目标进程确实是以 `guest=<vm-name>` 运行的 `qemu-system-x86_64`，然后在 `/proc/<pid>/fd` 中找指向 memfd、大小在允许范围内的最大文件描述符。
3. 成功：`sendmsg` 发送一个 `uint64_t size` 数据 + `SCM_RIGHTS` 控制消息携带该 memfd 的 fd。
4. 失败：发送一个 `int32_t errno`（4 字节），不附带 fd。
5. 客户端用 `recvmsg()` 接收；如果只有 4 字节且无 fd 则按 errno 报错。

## 9. QGA 控制面

Linux 不直接连 QMP，而是统一调用 `virsh qemu-agent-command <domain> <json-request>`，由 `linux/core/wf_qga.c` 封装。

### 9.1 常用请求

读取文件：

```json
{"execute":"guest-file-open","arguments":{"path":"C:\\Windows\\Temp\\winferry-shm.txt","mode":"r"}}
{"execute":"guest-file-read","arguments":{"handle":N,"count":65536}}
{"execute":"guest-file-close","arguments":{"handle":N}}
```

`guest-file-read` 返回 `buf-b64`（base64 数据）和 `eof`。

执行 PowerShell：

```json
{"execute":"guest-exec","arguments":{"path":"powershell.exe","arg":["-NoProfile","-ExecutionPolicy","Bypass","-EncodedCommand","<utf16le-base64>"],"capture-output":true}}
{"execute":"guest-exec-status","arguments":{"pid":<guest_pid>}}
```

`guest-exec-status` 返回 `exited`、`exitcode`、`out-data`（base64）、`err-data`（base64）。

注意：Windows PowerShell 在 stderr 被重定向时，会把进度流序列化成 `#< CLIXML ...>` 文本写入 `err-data`。控制中心的 PowerShell 脚本都设置了 `$ProgressPreference='SilentlyContinue'`，启动脚本始终 `exit 0` 并通过 stdout 返回结果；C 侧 `clean_ps_stderr()` 还会从 CLIXML 中只抽取真正的 `<S S="Error">` 错误。因此不要把 CLIXML 进度记录本身当作失败依据。

### 9.2 控制中心使用 QGA 的场景

1. **软件列表**：执行 PowerShell 枚举开始菜单 `.lnk`，脚本输出 base64(JSON 数组)，字段 `name/lnk/target/args/workdir/description/folder`。
2. **启动软件**：外层 PowerShell 注册临时交互式管理员计划任务 `WinFerryAppLaunch` 运行内层脚本；内层 `Start-Process` 快捷方式，等待新窗口出现，把 `{ok,title,cls,pid}` 的 base64 JSON 写到 `C:\Windows\Temp\winferry-launch-result.txt`；外层轮询读取后输出 base64 结果。两层的原因见 `docs/ARCHITECTURE.md` 与 `docs/CODE-READING.md`（QGA 在 Session 0，GUI 必须在交互会话启动）。
3. **PFN 读取**（客户端）：`wf_load_pfn_qga()`。
4. **重启代理**：`scripts/restart-guest-agent.sh` 通过 `guest-exec` 停止计划任务/进程再启动 `WinFerryAgent`。

## 10. 版本演进建议

- 任何结构体布局或偏移修改都只改 `protocol/winferry_protocol.h`，并同步给代理构建目录的 `include/winferry_protocol.h` 副本；同时更新 `linux/core/wf_shm.[ch]` 中相关读写逻辑。
- 新增环或字段时优先利用控制块里的保留区，并在 `WfControl` 尾部保留足够 `_pad`；用 `_Static_assert` 保持总大小 4096。
- 若未来加入二进制剪贴板/文件传输，建议新增独立环或控制消息，不要在现有 1 MiB 文本槽里混用格式，保持文本路径简单可靠。
