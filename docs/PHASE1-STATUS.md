# WinFerry Phase 1 进度（窗口透传）

- 日期：2026-12-19（2026-12-20 更新：宿主中文输入法接入；候选窗跟随 Windows 文本光标；透传窗口缩放回写 guest 并重建采集池；采集帧率/延迟与缩放流畅度优化；可选无边框窗口 + Windows 标题栏）
- 状态：**端到端垂直切片已跑通**（Windows WGC → AWE 共享内存 → helper memfd → GTK4 独立窗口；Linux 输入环 → SendInput 中文注入；宿主 IBus/libpinyin 组词、候选与 commit 已接入，候选窗锚定真实输入光标；客户端显示帧率已追平当前 QXL 源约 30fps）

## 已实现并验证

1. **协议 v1**：`protocol/winferry_protocol.h` + `host/winferry/protocol.py`
   - 64 MiB AWE 缓冲区布局：Control(4K) / Event ring(256×320B) / Cmd ring(256×64B) / Input ring(1024×48B) / Frame desc ring(256×128B) / Data ring(48 MiB)
   - `WfEvent`（仍 320B）：窗口/client 矩形、标题/类名，以及 `caret_{x,y,w,h}`（Windows 文本光标在客户区内的矩形，w/h≤0 表示不可用）
   - `WfFrameDesc`（仍 128B）：纹理 `width/height`、WGC 可见帧 `content_w/content_h`（去掉不可见 DWM 边距，含 Windows 标题栏/边框）、窗口/client 矩形与时间戳
   - 控制块：heartbeat、agent_pid、各环 head/tail（64B 对齐）
   - PFN 表文件：`D:\winferry\run\shm.txt`（magic=WFBUF001，16384 行 `idx pfn`）
2. **Windows 代理**：`agent-win/src/winferry_agent.cpp` → `D:\winferry\bin\winferry-agent.exe`
   - AWE 锁页 64 MiB（SeLockMemoryPrivilege）、写 PFN 表、心跳
   - 窗口跟踪线程（EnumWindows + DWM cloaked 过滤；排除控制台/UWP/托盘/菜单等；事件 ADD/UPDATE/REMOVE）；同时用 `GetGUIThreadInfo(hwndCaret).rcCaret` 读取文本光标并随事件发送，光标变化也触发 `WINDOW_UPDATE`
   - WGC 采集线程：每窗口独立 D3D11 + FreeThreaded FramePool（4 buffers）+ staging copy；变化检测后在映射内存中直接比较，仅变化帧拷贝；取消 50ms 节流与每帧固定 Sleep，所有变化帧写入 48 MiB 数据环并每 5s 输出 `seen/changed/sent_fps` 统计；Windows 11 24H2+ 可用 `IGraphicsCaptureSession5.MinUpdateInterval=1ms`（Win10 19045 返回 E_NOINTERFACE，已兼容降级）
   - 输入线程：H2G 输入环 → `SendInput`（Unicode TEXT、虚拟键、鼠标移动/按键/滚轮、FOCUS 强制前台）
   - 命令线程：CAPTURE_START/STOP、WINDOW_CLOSE/MINIMIZE/FOCUS、HELLO 窗口快照重发
   - 重连支持：HELLO 重发当前窗口列表；对已运行采集线程设置 force 标志重发当前帧
   - 日志：`D:\winferry\logs\agent.log`；启动时隐藏控制台窗口
3. **Linux 客户端**：`host/winferry/phase1_demo.py`
   - `winferry.shm_helper_client` 向 root helper 请求 QEMU memfd（真机 12 GiB）
   - 读 PFN 表 → `GuestMemory` 按页翻译读写共享缓冲
   - 轮询事件/帧/数据环（4ms）；每个窗口创建独立 GTK4 Wayland 窗口（默认原生标题栏 + 裁剪客户区；可选 `--windows-titlebar` 无边框窗口 + 显示完整 Windows 窗口）；每轮只解码每个窗口最新帧，过期中间帧直接释放，避免排队延迟
   - `GLib.Bytes.new()` 只传不可变 `bytes`（PyGObject 对 bytearray/memoryview 逐元素转换约 115ms/2.6MB，对 bytes 约 1ms）；STATUS 每 2s 输出显示 fps、丢弃中间帧数
   - 键鼠/滚轮输入写入输入环；Ctrl/Alt 组合键、特殊键映射；可打印字符以 Unicode TEXT 发送
   - 调试参数：`--match <substr>` 只转发匹配标题/类名的窗口；`--test-text "<文本>"` 1.8s 后向每个窗口发送测试文本；`--test-ime` 1.8s 后向 IMContext 注入 `nihao<space>` 键码（固定 keycode 调试用）
   - 宿主输入法：每窗口 `Gtk.IMMulticontext`；`EventControllerKey` 先用 `filter_key` 喂给 IBus/fcitx，消费的键不再下发 Windows；`commit` 文本经输入环 `WF_INPUT_TEXT` 注入；`delete-surrounding` 映射退格；窗口焦点/光标位置同步给 IM（详见文末 2026-12-20 记录）
   - 窗口缩放同步：初始按 CSD 开销校正窗口总尺寸，使 `Gtk.Picture` 内容区与 guest 客户区 1:1；拖动中每个 compositor configure 直接由 `default-width/height - CSD 开销` 得到目标客户区并回写 guest（6ms 下限，上限约 166Hz，必要时由每次 configure 覆盖为最新尺寸）；裁剪优先使用帧描述符自带客户区；详情见文末记录

## 实测结果（2026-12-19）

- Windows 端 `WinFerryAgent` 计划任务（admin，交互会话，最高权限）启动成功；AWE `SeLockMemoryPrivilege enabled=1`
- WinFerry 捕获记事本（`hwnd=0x60082`，外框 1440×759，客户区 1424×700 @ 偏移 (8,51)）
- Linux 端成功收到帧：一次 7 秒测试中 `frames=1, 4.4 MB`（静态窗口仅首帧/重连强制帧）；捕获画面更新后（如输入文字）帧数增加到 9 帧/39.3 MB
- 端到端中文输入验证：`--test-text "WinFerry 端到端测试 中文输入 123"` → Windows 记事本中出现 `WinFerry 端到端测试 中文输入 123`（截图 `/tmp/guest_after_input3.png`，过程日志 `D:\winferry\logs\agent.log`）
- 客户端重连两次：无需重启代理，均通过 HELLO 快照成功出现 Notepad 窗口并拿到强制首帧

## 运行方式

```bash
# Windows 侧（已在运行；重启方法）：
#   计划任务 WinFerryAgent 启动 D:\winferry\bin\winferry-agent.exe（admin 交互会话）
#   或 QGA:  Stop-Process winferry-agent; Start-ScheduledTask WinFerryAgent

cd /home/gzx/Project/winferry
./run_demo.sh --match Notepad        # 默认 GTK_IM_MODULE=ibus；fcitx 用户可 GTK_IM_MODULE=fcitx ./run_demo.sh ...
# 测试输入（直接注入，不经输入法）：./run_demo.sh --match Notepad --test-text "你好 WinFerry"
# 测试输入法链路（固定 keycode 注入 IMContext）：./run_demo.sh --match Notepad --test-ime

# 宿主 IBus/libpinyin 前置（本机已设置并持久化；换用户/重装后检查）：
gsettings get com.github.libpinyin.ibus-libpinyin.libpinyin init-chinese   # 必须为 true，否则 libpinyin 启动在英文直通模式
gsettings set com.github.libpinyin.ibus-libpinyin.libpinyin init-chinese true
ibus restart && ibus engine libpinyin

# 回归测试（会连接真实 guest 代理；需要 VM 中有 Notepad 窗口）
IBUS_ADDRESS="$(ibus address)" xvfb-run -a -s "-screen 0 1600x1000x24" \
  env -u WAYLAND_DISPLAY GDK_BACKEND=x11 GTK_IM_MODULE=ibus \
  /usr/bin/python3 host/tests/im_e2e_xtest.py
```

前置：`winferry-shm-helper.service` active；Windows `admin` 已具备锁页权限；宿主已安装 GTK4/GStreamer 等依赖。

## 当前已知限制（待下一步）

- 输入法已接入 IBus/libpinyin 并验证组词/候选/commit；尚未在本机实测 fcitx（接口同为 `Gtk.IMContext`，`GTK_IM_MODULE=fcitx` 可切换）。Preedit 不在转发窗口内联绘制（由 IBus 候选面板显示）。候选窗锚点已改用 Windows `GetGUIThreadInfo` 的真实文本光标（标准 Win32 Edit/RichEdit 有效）；没有 Win32 光标的窗口回退到最近一次左键位置/默认锚点。
- 鼠标点击已实现输入事件但没有自动化端到端断言；弹窗/右键菜单/工具提示（GtkPopover）、模态 transient-for 尚未实现。
- 窗口缩放回写已实现并验证（Linux 窗口 resize → `SetWindowPos` + WGC `FramePool.Recreate` + 新尺寸帧）；窗口移动同步、最小化/最大化状态联动、标题栏/客户区变化重算尚未完成或未验证。
- 剪贴板（文本/图片）、托盘（SNI）、通知尚未完成。
- UWP 窗口（ApplicationFrameWindow / CoreWindow）Capture 仍失败（E_INVALIDARG），待兼容处理。
- 当前 `winferry-agent` 为单文件开发版、`phase1_demo.py` 为单进程原型；下一步按 v0.4 拆分 daemon + D-Bus + GTK client + 安装脚本。
- 仅支持 SATA 路径的物理 C:（沿用现有 VM），不涉及 USB/音频/文件系统透传（后续路线）。
- 当前最小帧模式为整帧 BGRA 拷贝；已去掉 20fps 节流与客户端慢拷贝，客户端显示帧率追平当前 Windows/QXL 源（约 30fps）。进一步优化可做瓦片/局部刷新与零拷贝；更高帧率受刷新率路线限制（暂缓）。
- Windows 桌面刷新率当前仍受 QXL 驱动限制（约 60–75Hz），且实测当前 Win10 19045/QXL 上 WGC/DDA 实际交付约 30fps（DWM 标称 64Hz）；宿主为 1920x1080@144Hz，144Hz 方案见文末调研记录，尚未落地。

## 下一步（建议顺序）

1. 拆分正式宿主结构：`winferry-daemon`（映射/环/会话/重连）+ `winferry-client`（GTK4 界面）+ D-Bus，替代 `phase1_demo.py`
2. 弹窗/菜单 GtkPopover、模态 transient-for；窗口移动同步、最小化/最大化联动
3. 剪贴板（文本/图片）与托盘/通知；多窗口（对话框）验证
4. 安装/启动脚本：注册 Windows 登录计划任务、宿主用户服务、一键运行

## 2026-12-19 修复：画面雪花（PCI 空洞地址换算）

- 现象：GTK4 窗口显示雪花/横向噪点；直接导出共享内存帧也是噪声。
- 根因：q35 12 GiB guest RAM 在 guest 物理地址 2–4 GiB 处存在 PCI MMIO 空洞；Windows AWE 返回的 PFN 是 **guest 物理页号**，而 QEMU memfd 文件内 RAM 是连续的，物理地址 ≥ 4 GiB 的页在 memfd 中偏移应为 `phys - 4 GiB + 2 GiB`。原实现直接按 `PFN*4096` 读 memfd，2 GiB 以上的数据环页（第 256 页起）全部错位，导致画面噪声。
- 修复：`host/winferry/protocol.py` 新增 `guest_phys_to_memfd_offset()`：
  - `phys < 2 GiB` → `phys`
  - `phys >= 4 GiB` → `phys - 4 GiB + 2 GiB`
  - 2–4 GiB（PCI 空洞）→ 抛错（RAM 页不应落在此范围）
  `GuestMemory.page_off` 改为使用该函数换算后的 memfd 偏移。
- 验证：修复后导出帧 `/tmp/wf_fixed.png`（归档 `docs/spike-phase1-frame-fixed.png`），画面正常显示记事本标题栏/菜单/正文 `WinFerry 端到端测试 中文输入 123`；`phase1_demo` 重新运行 `STATUS windows=1 ... f=1 4.4 MB`。
- 注意：`BELOW_4G_SIZE=2 GiB`、`ABOVE_4G_BASE=4 GiB` 是当前 q35/12 GiB 配置的常量；若以后修改 VM 内存大小或 `ram-below-4g` 参数，需要同步更新（后续可从 QMP `info mtree` 自动获取）。

## 2026-12-19 修复：左右裁剪偏差 + 隐藏 Windows 光标

- **裁剪偏差**：WGC 帧的原点对应 `DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)` 的可见窗口边框，而非 `GetWindowRect`（后者包含 DWM 不可见缩放边框）。旧代码用 `client - GetWindowRect` 得出 cx=8，实际应为 cx=1，导致客户区左裁 7px、右多带 6px。
  - 修复：`WinInfo` 增加 `frame_origin`（EXTENDED_FRAME_BOUNDS 左上角）；事件/帧描述符的 `cx,cy` 改为 `ClientToScreen - frame_origin`。实测 Notepad 事件 `client (1,51,1424,700)`（原为 8,51），裁剪图 `docs/spike-phase1-crop-fixed.png` 正常。
- **隐藏 Windows 光标**：WGC 默认把 Windows 光标画进帧。代理在 `StartCapture` 前对采集会话 QueryInterface `IGraphicsCaptureSession2` 并调用 `put_IsCursorCaptureEnabled(FALSE)`；日志出现 `cursor capture disabled ... hr=0x00000000`。现在 Linux 窗口只显示 Linux 自己的光标，Windows 控制台里的真实光标不受影响。
- 追加修复：关闭 Windows 窗口后代理偶发崩溃（事件日志 `GraphicsCapture.dll_unloaded` 0xc0000005）。现在清理采集会话前显式对 session/frame pool 调用 `IClosable.Close()`，并不再在采集线程调用 `RoUninitialize`；重启代理后创建/关闭 Notepad 窗口保持稳定。
- 实测：修复后 `phase1_demo --match Notepad` 正常显示新开的空白记事本窗口，`STATUS windows=1 ... f=9 39.3 MB`（光标闪烁导致少量变化帧），`cursor capture disabled hr=0`。

## 2026-12-19 修复：代理关闭窗口崩溃（DLL 卸载）+ 客户端自动恢复

- 崩溃仍在 `GraphicsCapture.dll_unloaded`（关闭最后一个被采集窗口时 WGC 内部回调/DLL 卸载）出现。
  - 修复：代理启动时 `LoadLibraryW(L"GraphicsCapture.dll")` 永久钉住该模块（日志 `GraphicsCapture.dll pinned=1`）；实测创建采集→杀掉被采集记事本→采集线程退出（`capture stopped ... window removed`）后代理进程保持 Running，Windows 事件日志无新崩溃。
- 代理若已死，AWE 页释放但共享内存内容在短时间内仍保留旧 `WFCTL001` 魔数，导致客户端误判为在线、报 `invalid control magic`/无帧。
  - 修复：客户端连接时同时校验 `heartbeat_ms` 在 250ms 内递增；检测失败会自动调用 `scripts/restart-guest-agent.sh`（经 QGA 重启 `WinFerryAgent`）并重新读取 PFN 表连接。
  - 实测：先手动杀掉 `winferry-agent`，再运行 `run_demo.sh`，日志显示 `WinFerry agent not responding ... restarting guest agent via QGA...` 后自动连上 `agent_pid=10256` 并获得窗口（`STATUS windows=1 ... f=1 4.4 MB`）。

## 2026-12-20：接入宿主中文输入法（IBus/libpinyin）

### 实现（`host/winferry/phase1_demo.py`、`run_demo.sh`）

- 每个转发窗口创建一个 `Gtk.IMMulticontext`：`set_client_widget(pic)`、`set_use_preedit(True)`。
- 键盘 `Gtk.EventControllerKey`（CAPTURE 阶段）：
  - `key-pressed` 先通过 `controller.get_current_event()` 取 `Gdk.KeyEvent` 的 surface/device/time，调用 `im.filter_key(True, surf, dev, time, keycode, state, 0)`；返回 `True` 表示输入法已消费（组词、选候选、回车提交、退格删拼音等），**不再**下发 Windows。
  - 未消费的按键继续走原有回退：特殊键/方向键/F1–F12、Ctrl/Alt 组合、可打印字符按 Unicode 文本发送。
  - `key-released` 对称调用 `filter_key(False, ...)`，让 IBus/libpinyin 正确维护按键状态。
- 输入法信号：
  - `commit` → `send_text(wid, text)`（UTF-16 文本走输入环，由 Windows 代理 `SendInput` Unicode 注入目标窗口）。
  - `preedit-changed`：GTK4 该信号不带文本，改为 `im.get_preedit_string()` 读取并记录；`preedit-start/end` 记录。
  - `delete-surrounding(offset, n_chars)` → 向 guest 发 `n_chars` 次退格并返回 `True`。
- 焦点与光标：
  - `Gtk.Picture` 设为 `set_focusable(True)`，窗口 `set_focus(pic)`，`map` 时 `grab_focus()`；否则 `Gtk.EventControllerFocus` 不会触发 `enter`，输入法上下文不会真正获得焦点。
  - `EventControllerFocus.enter` → `im.focus_in()` + 通知 guest 置前；`leave` → `im.reset(); im.focus_out()`。
  - 候选窗锚点：不再在鼠标移动时更新；改为使用 Windows 真实文本光标（见下节“候选窗跟随输入光标”），左键按下时用点击位置做即时锚点。
- `run_demo.sh` 默认导出 `GTK_IM_MODULE="${GTK_IM_MODULE:-ibus}"`。实测本机 GNOME Wayland 下若不设置该项，`Gtk.IMMulticontext` 会选择 `wayland` 上下文并逐字直通 ASCII（不组词）；如需 fcitx 可由调用者覆盖该环境变量。
- 调试参数 `--test-ime`：1.8s 后向该窗口 IMContext 依次注入 keycode `57,31,43,38,32,65`（`n i h a o space`）并打印 `TEST_IME`/preedit/commit 日志。

### 根因定位：libpinyin 之前为何只逐字提交 ASCII

- 本机 `gsettings get com.github.libpinyin.ibus-libpinyin.libpinyin init-chinese` 为 `false`，libpinyin 引擎启动后处于英文直通模式，所以每键都直接 `COMMIT 'n','i',...`。
- 设为 `true` 并 `ibus restart`/`ibus engine libpinyin` 后，拼音组词立即生效；另外在无窗口管理器的 Xvfb 中还需避开 `ibus-x11` 抢占焦点（使用独立 `Xvfb` + `IBUS_ADDRESS` 验证）。
- 该设置已在本机持久化；`ibus engine` 应为 `libpinyin`。

### 验证结果（2026-12-20）

- **真实按键 XTest 端到端（通过 `phase1_demo` 完整按键路径）**：`host/tests/im_e2e_xtest.py` 在 Xvfb 中启动 `phase1_demo --match Notepad`，对转发窗口 `XSetInputFocus`，检查光标锚点并发送 `n i h a o space`。日志：`IM focus-in 0x130454` → preedit 年→你→你和→你哈→你好 → `IM commit '你好'`；Windows 记事本控件文本在测试前基础上追加 `你好`。结果 **PASS**（后续加入鼠标移动/光标锚点断言，见下节）。
- **原生 Wayland 直接注入合成键**：`run_demo.sh --match Notepad --test-ime` 日志同上提交 `'你好'`（`TEST_IME ... handled=True`），Notepad 文本追加 `你好`；窗口创建后 `IM focus-in` 正常触发。
- **候选选择**：`host/tests/im_spike.py` 用 `IM_KEYS=57,31,43,38,32,11`（`nihao` 后按 `2` 选第二候选）得到 `COMMIT '你好吗'`，证明数字选候选有效。
- 回归：`--test-text` 仍可直接发送 Unicode 文本；未消费按键的回退逻辑保持不变。

### 复现/回归命令

```bash
# 同步 Wayland/IBus 环境
export XDG_RUNTIME_DIR=/run/user/1000 IBUS_ADDRESS="$(ibus address)"
# 1) 真实 XTest 按键回归（X11/Xvfb，仍走共享内存与 Windows 输入环）
xvfb-run -a -s "-screen 0 1600x1000x24" \
  env -u WAYLAND_DISPLAY GDK_BACKEND=x11 GTK_IM_MODULE=ibus \
  /usr/bin/python3 host/tests/im_e2e_xtest.py
# 2) 原生 Wayland 合成键验证（需 Windows 有 Notepad 窗口）
./run_demo.sh --match Notepad --test-ime
```

注意：同一时刻只应运行一个 `phase1_demo` 客户端，否则多个进程会竞争同一个事件/帧环，导致新客户端收不到窗口事件或输入被旧客户端截走。

## 2026-12-20 修复：候选窗跟随输入光标，不再跟随鼠标

### 问题

原实现在 `on_motion` 中对每次鼠标移动都调用 `im.set_cursor_location()`，导致 IBus 候选窗跟着 Linux 鼠标指针跑，而不是停在 Windows 文本光标附近。

### 实现（协议 + Windows 代理 + Linux 客户端）

- **协议 `protocol/winferry_protocol.h` / `host/winferry/protocol.py`**
  - `WfEvent` 仍为 320B，新增显式字段 `caret_x, caret_y, caret_w, caret_h`（客户区坐标，w/h≤0 表示无 Win32 光标）；`title`/`cls` 相应调整为 184/52 字节。C/Python 结构布局已同步，`pack_event/unpack_event` 返回 `caret` 四元组。
- **Windows 代理 `agent-win/src/winferry_agent.cpp`**
  - `get_window_info()` 对目标 GUI 线程调用 `GetGUIThreadInfo()`；关键点：`GUITHREADINFO.rcCaret` 是 **`hwndCaret` 的客户区坐标**（通常为子 EDIT/RichEdit 控件），不是屏幕坐标。使用 `MapWindowPoints(gti.hwndCaret, hwnd, &rc, 2)` 换算到顶层窗口客户区并裁剪到 client 范围。
  - 仅在光标窗口属于该顶层窗口时采纳（`hwndActive` 或 `hwndFocus` 匹配/为其子窗口），避免多顶层窗口线程误用其它窗口光标。
  - watcher 轮询（120ms）检测 `caret` 或 `has_caret` 变化，变化时随 `WINDOW_UPDATE` 发送并记录 `caret hwnd=... at (x,y) WxH` 日志。
- **Linux 客户端 `host/winferry/phase1_demo.py`**
  - 锚点以 guest 客户区逻辑坐标保存为 `(x, y, h)`；`apply_im_anchor()` 按 `Gtk.Picture` 当前实际尺寸等比换算为控件坐标后调用 `im.set_cursor_location()`。
  - `WINDOW_ADD/WINDOW_UPDATE` 若带有效 `caret`，更新锚点并设置 IM 光标位置；同一锚点不重复下发。
  - 鼠标移动 `on_motion` 只转发坐标给 Windows，**完全不再更新 IM 锚点**。
  - 左键按下时立即用点击位置作锚点（`source=click`），随后由代理的真实 caret 事件修正；`map`/`focus-in` 时重发当前锚点（无历史时为默认 `(24,64)`）。

### 验证

- 运行日志确认代理已上报真实 caret：`caret hwnd=0000000000130454 client at (200,42) 1x21`；客户端 `IM anchor ... client=(200,42,h=21) widget=(200,40,h=20) caret`。
- `host/tests/im_e2e_xtest.py` 新增锚点断言并 **PASS**：
  - `initial_caret=True`：窗口获得焦点后收到 Notepad 真实 caret 锚点；
  - `motion_stable=True`：鼠标在窗口内多次移动，IM anchor 数量/位置不变（候选窗不再跟鼠标）；
  - `click_anchor=True`：左键按下即时把锚点切到点击位置；
  - `commit=True`：真实 XTest 键入 `nihao<space>` 提交 `你好`；
  - `typing_caret_changed=True`：提交文本后 Windows 光标右移（日志锚点 `408→440`），客户端锚点随之更新——候选窗跟随输入位置。
- 注意：当前标准 Win32 Edit/RichEdit 光标可读；纯自绘/UWP/无 Win32 caret 的应用会回退到点击位置/默认锚点，后续可增加 UIA/TSF 光标兜底。

## 2026-12-20 修复：透传窗口缩放只拉伸 → 回写 guest 并重建采集池

### 问题

`phase1_demo.py` 原先只在窗口创建时设置一次尺寸，之后 Linux 窗口 resize 只改变 `Gtk.Picture` 的显示区域（`ContentFit.FILL` 拉伸旧帧），没有通知 Windows 调整窗口；代理也没有实现 `WF_CMD_WINDOW_SET_RECT`，且 WGC `FramePool` 未在窗口尺寸变化时重建，导致缩放后仍收到旧尺寸帧/停止收到新尺寸帧。

### 实现

- **协议**：明确 `WF_CMD_WINDOW_SET_RECT`（6）语义：`a=x, b=y, c=outer_w, d=outer_h`（guest 屏幕像素的顶层窗口外框矩形）。
- **Windows 代理 `winferry_agent.cpp`**
  - 命令线程新增 `WF_CMD_WINDOW_SET_RECT`：校验尺寸，必要时先 `SW_RESTORE` 最大化/最小化窗口，再调用 `SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER|SWP_NOACTIVATE)`，并记录 `window set rect ... before/after` 日志。
  - `capture_thread` 每轮检查 `IGraphicsCaptureItem::get_Size()`；尺寸变化时调用 `IDirect3D11CaptureFramePool::Recreate(rtDevice, B8G8R8A8UIntNormalized, 2, new_size)`，清空上一帧缓存并记录 `pool recreate WxH -> WxH hr=...`。随后 staging texture 按新帧尺寸自动重建，帧描述符/裁剪随新尺寸发送。
- **Linux 客户端 `phase1_demo.py`**
  - 初始 map 后测量 CSD 开销（窗口总尺寸 − `Gtk.Picture` 尺寸，本机标题栏 37px），用 `set_default_size(guest_client + csd)` 让转发窗口内容区与 Windows 客户区 **1:1**（此前初始画面纵向已压缩约 5%）。
  - 监听 `notify::default-width/default-height`，延迟到 configure 完成且分配尺寸更新后读取 `Picture` 尺寸，作为新的 guest 客户区目标。
  - 根据 guest 最近事件的 `outer-client` 边框差值计算新外框尺寸并发送 `WF_CMD_WINDOW_SET_RECT`；收到匹配的 `WINDOW_UPDATE` 后记录 `resize ok`。
  - 若 guest 因最小尺寸/应用自身限制得到不同客户区，350ms 后 `resize mismatch` 回退为调整 Linux 窗口尺寸以匹配 guest，保证画面不拉伸；guest 主动改尺寸时也自动把 Linux 窗口贴到 1:1。
  - 窗口尺寸变化后重新按 `Picture` 实际尺寸换算并下发 IM 候选窗锚点。

### 验证

- Xvfb 中真实 `XResizeWindow`（经 GTK configure → 客户端回写 → 代理）测试：
  - guest 初始 `1424x700` → 首次缩到 `900x600` → `800x500` → `1000x650`，均出现：
    - `resize request ... picture 800x500 -> guest outer ... 816x559`
    - 代理 `window set rect ... req=(...) 816x559 ok=1 before=... after=...`
    - 代理 `pool recreate 816x559 -> 1016x709 hr=0x00000000`（后一次）与 `capture ... texture 1016x709 fmt=87`
    - 客户端 `guest client 0x602a2: 800x500 -> 1000x650`、`resize ok`
  - 截图内容由 Windows 按新客户区重新排版并采集，不再是旧帧拉伸。
- 原生 Wayland 初始启动：`window fit ... total 1424x737 (guest client 1424x700, csd 0x37)`，内容区 1424x700 与 guest 完全一致。

## 2026-12-20 调研：Windows 刷新率对齐宿主 144Hz（尚未落地，已回滚 QXL）

- 宿主屏幕：`eDP-1` 1920x1080@**144.02Hz**（GNOME Mutter DisplayConfig 当前模式）。
- 当前 guest：`Red Hat QXL controller` / `qxl-wddm-dod` 10.0.0.21000。QXL DOD 源码内置 EDID 的 monitor range 上限约 80Hz、VSYNC_RATE=75，Windows 只显示 ~60/64Hz，无法提供 144Hz；QXL 设备也没有自定义 EDID/refresh_rate 属性。
- 已做的实验（配置已恢复）：
  1. 备份 inactive XML，临时将 `<video>` 改为 none，并通过 `<qemu:commandline>` 添加 `-device VGA,id=video0,edid=on,xres=1920,yres=1080,refresh_rate=144000,vgamem_mb=64`；VM 可启动，Windows 自动切到 `Microsoft Basic Display Adapter`。
  2. 交互会话枚举显示模式：仅有 `1920x1080@64` 一个模式（`EnumDisplaySettingsEx`）；Basic Display Adapter 不按 EDID 提供 144Hz。
  3. 结论：标准 VGA + Microsoft Basic Display Adapter 不可行。
  4. 已恢复原 QXL XML、重启 Windows；确认 `Red Hat QXL controller` 1920x1080 复位，重新启动 `WinFerryAgent`、Notepad 与客户端。
- 可行路线（需决策/额外工作）：
  - 安装签名的 Indirect Display Driver（如 Parsec VDD 0.45，内置 1920x1080@144 模式；或 Virtual-Display-Driver），将其虚拟显示器设为主屏并让 DWM 在 144Hz 合成；属于第三方内核显示驱动，且为软件合成/呈现，需要用户确认后再安装测试。
  - 或 GPU 直通/SR-IOV 给 Windows 提供真实 144Hz 显示适配器（改动大，需要硬件支持）。
- 额外注意（已部分处理）：代理的 20fps 节流与客户端慢拷贝已移除（详见下一节）；后续 Windows 桌面达到 144Hz 时仍需确认 WGC `MinUpdateInterval`（Win11 24H2+ 支持，Win10 不支持）并继续优化整帧 BGRA 传输带宽。

## 2026-12-20 优化：采集帧率/延迟与缩放流畅度

### 基线测量与根因

- 1000x650 动画窗口，Windows 动画绘制 62.6fps；代理 WGC 交付约 29–31fps。
- 优化前 Linux 客户端仅显示 **9fps**，每 2s 丢弃约 40 个中间帧，单核 CPU 约 **90–97%**，RSS 约 600MB。
- `cProfile`：`on_frame` 约 103ms/帧，其中 `crop+GLib.Bytes` 占约 104ms。微基准定位到 **PyGObject `GLib.Bytes.new(bytearray/memoryview)` 对 2.6MB 数据耗时 ~115ms**（逐元素转换），而传 `bytes` 仅 ~1.1ms，`Gdk.MemoryTexture.new` ~1–1.5ms。
- 代理侧仍有 `now - last_sent >= 50ms`（≤20fps）、每帧固定 `Sleep(4)`、未变化帧也先拷入 `cur`、`prev = cur` 又整帧拷贝等开销。
- 缩放拖动时旧实现的 45ms 定时器不与拖动节奏匹配，加上当时客户端仅约 9fps，拖动期间每次 `SetWindowPos` + `FramePool.Recreate` 都显得卡顿；随后临时改成 85ms 去抖，虽平滑但拖动过程中内容不再实时更新（用户反馈的问题）。

### 改动

- **Windows 代理 `winferry_agent.cpp`**
  - `kMinFrameIntervalMs = 0`：取消 50ms 节流；仅在 `TryGetNextFrame` 无帧时 `Sleep(1)`，有帧不 Sleep。
  - 映射 staging 后直接在 mapped 内存中 `memcmp` 比较上一帧；未变化帧不拷贝；变化帧只做 mapped→cur 一次拷贝，再用 `prev.swap(cur)` 避免 `prev = cur` 的整帧拷贝；`RowPitch == width*4` 时单次 memcpy。
  - FramePool buffer 数从 2 调到 4（2→4 实测 D3D 窗口采集 18.5→29fps；4→8 无进一步收益）。
  - 尝试 `IGraphicsCaptureSession5::put_MinUpdateInterval(1ms)` 规避 Win10/11 WGC 默认间隔丢帧：当前 Win10 19045 返回 `E_NOINTERFACE`，日志记录后正常降级；Win11 24H2+ 可用。
  - 每 5s 日志输出 `seen_fps/changed_fps/sent_fps/sent/dropped`，便于定位瓶颈。
- **Linux 客户端 `phase1_demo.py`**
  - 帧批次先解析最多一整环描述符，计算每个窗口最新帧；只读取/解码最新帧，旧帧只推进 `frame_tail/data_tail` 释放，不拷贝、不建纹理（延迟有界）。
  - `GLib.Bytes` 改传 `bytes`；全宽无裁剪用切片 bytes，需裁剪时 `bytes(out)` 再包装；`Gdk.MemoryTexture.new` 保持不变。
  - poll 周期 8ms→4ms；STATUS 每 2s 输出每窗口 `fps`、累计帧数和丢弃的中间帧数。
  - 缩放改为**逐 configure 实时回写**（先去抖，再移除 33ms 限频）：`notify::default-width/height` 触发后不等待 GTK 分配新 Picture，而是直接用最新 `default-size - 已测 CSD 开销` 计算目标客户区；`WINDOW_RESIZE_MIN_INTERVAL=6ms`（上限约 166Hz，足以覆盖 144Hz 拖动）；若拖动期间有更新 configure，下一次回调发送最新尺寸覆盖，不会积压旧尺寸。停止后一个回调周期内（约 2–8ms + 余量）发送最终尺寸。
  - `on_frame` 裁剪优先使用帧描述符 `d['client']`（采集时坐标）；watcher 的 `WINDOW_UPDATE` 有 120ms 轮询延迟，这样拖动中的新尺寸帧不会短暂按旧客户区裁剪。初始 fit 和 guest 主动缩放回写逻辑保留。
- **测试辅助（未提交，已清理）**：Windows WinForms/D3D11 动画窗口、DWM/DDA/前台窗口诊断工具。

### 优化后实测（Win10 19045 + QXL，宿主原生 Wayland）

- 同一动画窗口（WinForms paint 62.6fps；D3D11 Present 35–52fps）：
  - 代理：`seen_fps=29–31`、`changed_fps=29–31`、`sent_fps=29–31`、`dropped=0`。
  - 客户端：`fps=29.5–31.0`、`skipped=0`（稳态），单核 CPU 从 ~90–97% 降到 ~15–21%，RSS 稳定在 ~636MB（20s 内不再增长）。
  - 对比：显示 9fps → 约 30fps，提升约 3.3 倍，且不再积压过期帧。
- **帧率上限归因**：DWM 名义报 64Hz，但同一前台动画窗口下实测 DDA（`IDXGIOutputDuplication`）也仅约 29.8fps（60 帧/2016ms），WGC 约 29–31fps；因此当前 Win10/QXL 虚拟显示的实际桌面合成/交付约 30fps，客户端已追平源上限。要突破到 60/144fps 需要先解决刷新率/显示驱动路线（IDD 或 GPU 直通；当前暂缓）。
- **缩放流畅度/实时性实测**：Xvfb 下高频拖动（80 步 `XResizeWindow`，每步 7ms，共 681–828ms）：
  - GTK 在该 X11 测试中实际合并为 42 次 `default-width` configure 通知；客户端发出 41 次 `resize request`（约 60Hz，**每个 configure 均有响应**；请求间隔 6–25ms），代理连续 `window set rect` + `pool recreate` + 新尺寸 `texture`；
  - 最终 `resize ok: guest client now 1100x750`，无 `resize mismatch`；
  - 吞吐上限由 `WINDOW_RESIZE_MIN_INTERVAL=6ms`（约 166Hz）决定；33ms 版本同场景只有约 21 次请求（30Hz），已被反馈为更新频率不足并替换；
  - 对比更早的 85ms 去抖版本：拖动期间不更新、停止后才跳变，已弃用。

### 复现/验证命令

```bash
# 静态 Notepad + 缩放/输入法回归
IBUS_ADDRESS="$(ibus address)" xvfb-run -a -s "-screen 0 1600x1000x24" \
  env -u WAYLAND_DISPLAY GDK_BACKEND=x11 GTK_IM_MODULE=ibus \
  /usr/bin/python3 host/tests/im_e2e_xtest.py

# 查看实际显示 fps / 丢弃中间帧数
./run_demo.sh --match Notepad   # 日志中的 STATUS ... fps=.. skipped=..
```

- 注意：`IGraphicsCaptureSession5` 在 Win10 19045 不可用；本机未改写 Windows 刷新率，暂按用户选择保留 QXL。

## 2026-12-20 新增：可选无边框窗口 + Windows 标题栏

- 需求：保留原来的 Linux 原生标题栏模式（默认），另加可选模式直接显示 Windows 标题栏且 Linux 窗口无边框。
- 协议：
  - `WfFrameDesc` 增加 `content_w/content_h`（WGC `ContentSize` 可见帧尺寸，仍 128B，原 reserved+pad 重排），Python `FRAME_FMT` 同步为 `<IIQIIIIIII8iQ44s`；代理 `frame_push` 从 `frame->get_ContentSize()` 取可见帧尺寸。
- Windows 代理：`winferry_agent.cpp` 的 `frame_push`/采集帧描述符携带可见帧尺寸；重新编译并部署（含此前的实时缩放/采集优化与 1ms 命令轮询）。
- Linux 客户端 `phase1_demo.py`：
  - 新增 CLI `--windows-titlebar`（默认关闭，原 Linux 原生标题栏与客户区裁剪模式保持不变）。
  - 开启时窗口 `set_decorated(False)`，初始尺寸和 1:1 内容区按可见完整帧 `content_w x content_h` 计算；拖拽缩放仍通过 `WF_CMD_WINDOW_SET_RECT` 回写，映射关系为 `目标客户区 = Picture 尺寸 - (content - client)`，再换算 guest outer。
  - 帧显示与裁剪：开启时显示完整可见帧 `(0,0,content_w,content_h)`（包含 Windows 标题栏、菜单、边框），去掉纹理右侧/底部不可见 DWM 填充；默认模式仍裁剪到 `(cx,cy,cw,ch)` 客户区。
  - 鼠标/输入法坐标：开启时 `picture -> WGC 帧坐标 -> client 坐标`（可负值，例如标题栏 y = 帧坐标 - cy），点击/移动/标题栏按钮均转发到 guest；IME 候选锚点从客户区坐标反向映射到完整窗口，`on_click` 会先补发对应位置的 mouse move 再按键。
  - 窗口标题/任务栏标题仍使用 guest 标题；“关闭”等 Windows 标题栏按钮由转发到 Windows 的点击触发 guest 关闭，随后 `WINDOW_REMOVE` 关闭本地窗口。
- 验证：
  - Xvfb 无边框模式：`xwininfo` 顶层窗口为 `997x799+0+0`（与 `content_w/content_h` 一致，无 Linux 标题栏）；截图 `/tmp/wtb_shot.png` 可见完整 Windows 记事本标题栏、菜单栏、正文与状态栏，无 Linux 装饰。
  - 无边框模式缩放：`XResizeWindow(800,600)` → 客户端 `resize request picture 800x600 -> guest client 798x548 outer (213,98) 814x607` → `guest client 995x747 -> 798x548`、`resize ok`，最终完整帧仍与 Picture 1:1。
  - 默认模式回归：仍按 guest client 尺寸显示和回写，日志无错误。
- 无边框模式的宿主窗口交互（后续补充）：
  - 四边/四角 6px 为宿主 resize 热区：左键按下调用 `Gdk.Toplevel.begin_resize(NORTH/SOUTH/EAST/WEST/...)`，由 GNOME Wayland compositor 交互缩放 Linux 窗口；窗口 configure 继续触发实时 guest resize 回写（6ms 限频）。
  - 悬停反馈：`EventControllerMotion` 的 `enter/motion/leave` 复用同一 `edge_at()` 判定，通过 `Gtk.Widget.set_cursor_from_name()` 设置 `ew-resize`（左右）、`ns-resize`（上下）、`nwse-resize`（左上/右下）、`nesw-resize`（右上/左下）；进入内部或离开窗口恢复默认光标；仅 `--windows-titlebar` 模式启用。`WF_CURSOR_DEBUG=1` 可打印 cursor 变化用于验证。
  - Windows 标题栏顶部可拖动区域（高度约 32px×DPI，右侧 138px×DPI 的三个 caption buttons 除外）左键单按下调用 `Gdk.Toplevel.begin_move(device, 1, x, y, timestamp)`，直接移动 Linux 窗口；不再把标题栏拖拽转发给 guest 导致只移动不可见的 guest 窗口。
  - 右侧 Windows 最小化/最大化/关闭按钮、菜单栏及客户区点击仍转发给 guest Windows；右击标题栏等非左键也转发。
  - 交互开始时置 `host_dragging` 标志并跳过 guest mouse move；`released` 或 5s 超时清除。
  - 验证：Xvfb 下注入标题栏左键拖动 → 日志 `host begin_move ...`；注入右下角按下 → `host begin_resize ... edge=south-east`；均无异常。GNOME Wayland 上由 compositor 执行实际移动/缩放。

## 2026-12-20 修复：无边框模式缩放反馈环路（窗口跳动/黑条/内容错位）

- 录屏现象：在 `--windows-titlebar` 模式用边缘拖拽缩放时，宿主窗口尺寸在多个值之间跳动，画面出现大片黑色未重绘区域、旧内容/错误裁剪和瞬间缩放回退。
- 根因：宿主交互缩放期间（`host_dragging=True`）仍有多条路径执行“按 guest 旧尺寸 fit 回 Linux 窗口”：
  1. `handle_event(WINDOW_UPDATE)` 在 `req_client is None` 时自动 `fit_linux_window_to_guest`；
  2. `on_frame` 在完整帧尺寸变化时执行 fit；
  3. 350ms `resize_settle_cb` 在 guest 尚在消化队列中的 `SetWindowPos` 时判定 mismatch 并 fit。
  guest 回写与 Linux 窗口 fit 互相驱动形成反馈环（`window fit → configure → SetWindowPos → WINDOW_UPDATE → window fit ...`），日志出现大量
  `resize mismatch requested (281,259), guest now 976x795` 等错位，主循环被刷屏/重绘阻塞，GTK 来不及提交新 buffer，录屏中表现为黑条和乱跳。
- 修复（`host/winferry/phase1_demo.py`）：
  - `fit_linux_window_to_guest()` 在 `st.host_dragging` 时直接返回，绝不与 compositor 拖拽抢窗口尺寸。
  - `handle_event(WINDOW_UPDATE)` 与 `on_frame` 的自动 fit 条件全部增加 `not host_dragging`；guest 在拖动中回传中间尺寸时不再 fit。
  - `resize_settle_cb` 在 `host_dragging` 时 200ms 后重查；拖动期间收到未匹配的 guest `WINDOW_UPDATE` 时重置 350ms settle 计时，等 guest 队列收敛后再判断是否被最小尺寸钳制。
  - 交互结束检测：除 `GestureClick.released` 外，每个 resize configure 都把 `drag_timeout` 重置为 600ms idle；停止拖动 600ms 后调用 `clear_host_drag`，再触发最终尺寸 sync 并检查 clamp。
  - 拖动期间 `apply_im_anchor('resize'/'frame')` 不再逐帧刷日志（`WF_CURSOR_DEBUG=1` 可开）。
- 验证：Xvfb 下模拟宿主交互 resize（按住右下角 `begin_resize`，按钮保持按下，直接 XResizeWindow 40 步缩小）：
  - `host begin_resize` → 22 次 `resize request`，12 次 `resize ok`，期间 **`window fit = 0`、`resize mismatch = 0`**；
  - 拖动停止后正常结束并完成最终尺寸同步；不再出现窗口回跳或反馈环。
- 说明：Xvfb 无窗口管理器，`begin_resize` 不执行实际 compositor 拖拽，因此只用于验证交互标志与同步逻辑；GNOME Wayland 下由 compositor 实际驱动宿主窗口尺寸。

## 2026-12-20 修复：无边框模式标题栏按钮/最小化同步/坐标缩放

- 现象：`--windows-titlebar` 下拖动标题栏可以移动宿主窗口，但点击 Windows 标题栏的最小化/最大化/关闭按钮无可见反应。
- 根因 1（坐标映射缩放错误）：完整窗口模式下 Picture 显示的是 WGC 可见裁剪 `(0,0,content_w,content_h)`，但鼠标/标题栏/输入法坐标换算错用了包含右侧/底部不可见 DWM 填充的完整纹理尺寸 `frame_w/frame_h`（例如可见 641 宽、纹理 655 宽），导致点击位置向右/向下偏移（最多约 14px），标题栏按钮区域较窄时会点偏或点到窗口外。
  - 修复：`window_to_guest_mouse()`、`try_host_drag_or_resize()` 标题栏判定、`apply_im_anchor()` 全部改用 `content_w/content_h` 做 Picture→WGC 帧坐标映射；`frame_cx/frame_cy` 只作为帧内 client 偏移。
- 根因 2（Windows 最小化后宿主无反应）：点击最小化按钮确实把 guest 窗口最小化了，但宿主 GTK 窗口没有联动，停留在旧画面，看起来像按钮没反应。
  - 修复：`handle_event(WINDOW_UPDATE)` 在 `--windows-titlebar` 模式下检测 `WF_EVTF_MINIMIZED` 从无到有，调用 `st.window.minimize()` 同步最小化 Linux 窗口；宿主窗口从任务栏恢复时 `EventControllerFocus.enter` 发送 `WF_INPUT_FOCUS`，代理 `force_foreground` 的 `ShowWindow(SW_RESTORE)` 恢复 guest 窗口。
  - 最大化/还原按钮仍转发给 guest：guest 最大化后 `WINDOW_UPDATE/frame` 触发宿主 fit 到完整 guest 帧尺寸。
- 验证与诊断结论：
  - 原 Notepad 因未保存内容弹出了 `#32770` 保存确认对话框（空标题，当前代理尚未转发），该模态框会禁用 Notepad 主窗口，导致后续按钮点击全部无效；诊断中已通过窗口子控件定位并关闭该对话框。
  - 用同一套 SendInput 鼠标点击验证：对 Notepad 实际标题栏按钮区域（WM_NCHITTEST=HTMAXBUTTON）点击后 `IsZoomed` 0→1；通过 WinFerry 无边框客户端点击后日志出现 `guest client ... -> 1920x997`，确认最大化按钮链路生效。
  - 注意：未保存文档时点击关闭按钮会弹出 Windows 保存确认对话框；在实现 `#32770` 模态/对话窗口转发前，该框不会出现在 WinFerry 中，可能再次让主窗口看起来无反应。后续应把与已转发窗口同 PID 的空标题对话框纳入转发（transient-for/模态）。

## 2026-12-20 修复：下拉/右键菜单与 `#32770` 对话框转发

- 现象：`--windows-titlebar` 下点击记事本“帮助(H)”/“文件(F)”等菜单按钮后，菜单项不显示；右键菜单、子菜单同样不可见；点击主窗口关闭按钮时弹出的“是否保存更改”确认框也不可见，guest 主窗口被模态禁用后看起来像所有按钮失效。
- 根因：
  1. Win32 弹出菜单是独立顶层窗口 `#32768`，代理 `excluded_class()` 显式排除了它，且主窗口的 WGC 帧不含独立的 DWM 弹出窗口。
  2. WGC `CreateForWindow` 对 `#32768` 及部分 owned 对话框返回 `E_INVALIDARG (0x80070057)`，不能直接走原有 WGC 采集路径。
  3. 模态对话框类为 `#32770`，空标题保存确认框被 `get_window_info()` 的 `GetWindowTextLengthW <= 0` 过滤；即使有标题，`--match Notepad` 只匹配主窗口标题/类名也会把对话框过滤掉；z-order 快照里对话框的 `WINDOW_ADD` 还可能先于 owner 主窗口到达，导致客户端找不到父窗口。
- Windows 代理 `agent-win/src/winferry_agent.cpp`：
  - 放开 `#32768` 与 `#32770`：允许无标题、`WS_EX_TOOLWINDOW`；菜单弹出窗口使用较小最小尺寸阈值（20x12 外框 / 10x10 客户区），普通窗口阈值不变。
  - 新增 GDI 回退采集 `capture_gdi_fallback()`：当 WGC `CreateForWindow` 失败时，按 DWM 可见外框建立 DIB section，`BitBlt(SRCCOPY|CAPTUREBLT)` 抓取屏幕可见区域，强制 alpha 不透明、逐帧比对变化并经同一个 AWE/共享内存环输出 BGRA 帧（`content_w/h`、client 偏移等描述符保持与 WGC 一致）；`start_capture()` 处理关闭中旧 HWND 任务未及时清理时复用窗口的重入竞争（旧 task 已 stop 则替换表项新建采集线程）。
- Linux 客户端 `host/winferry/phase1_demo.py`：
  - 弹出菜单（`cls == '#32768'`）不创建主窗口，而是作为 owner 的 `Gtk.Popover` 显示：`has_arrow=False`、`autohide=False`、透明无边框 CSS；通过 `set_pointing_to()` 精确锚定到菜单客户区 top-left，**菜单/子菜单可延伸到 owner 窗口外而不被裁剪**，支持同一 owner 同时显示父菜单和子菜单。
  - 菜单内容由 `Gtk.Picture` 显示，直接在菜单 Picture 上安装 motion/click/scroll 控制器，将局部坐标按 `popup_client - owner_client` 换算成 owner HWND 客户区坐标，再通过共享输入环注入 guest；菜单靠 Windows 自身的鼠标捕获处理点击外部关闭、悬停高亮和动作触发。
  - 对话框（`cls == '#32770'`）按同 PID 主窗口作为 owner 创建 `Gtk.ApplicationWindow`，设置 `set_transient_for(owner.window)`；`--match` 不匹配对话框标题时只要存在同 PID owner 仍显示；对话框 `WINDOW_ADD` 先于 owner 时暂存 `pending_dialogs` 并重试（owner 到达时立即认领，最多 3s）。
  - owner 关闭或 `WINDOW_REMOVE` 时调用 `remove_popups_for_owner()` 清理其 Popover，避免残留。
- 验证（Xvfb + 真实 XTest 鼠标事件，最终代理 `C:\Windows\Temp\winferry-agent.exe` PID 7556）：
  - 无边框模式：点击“帮助(H)”→ 日志 `popup add ... class=#32768`、`popup frame ... tex=166x79 at host=(219,53)`，截图菜单项完整显示；悬停“关于记事本(A)”产生 `popup motion`，点击产生 `popup click ... -> owner coords (259,60)`，随后菜单移除并出现 `window add ... class=#32770 title='关于“记事本”' ... dialog-parent=...`，截图显示完整“关于记事本”对话框。
  - 默认模式右键菜单：右侧 233x305 上下文菜单显示；悬停“插入 Unicode 控制字符(I)”打开 335x380 子菜单，位置 `host=(531,451)`，超出 706x525 主窗口的右侧/底部仍完整显示；继续移动到子项时 Windows 高亮 LRE（`popup motion` 转发），不再被 owner 窗口裁剪。
  - `#32770` 顺序与按钮：已打开的对话框在 owner 之前出现在 HELLO 快照时，日志先 `dialog ... waiting for owner window`，owner 到达后立即 `window add ... dialog-parent=...`；点击对话框“确定”（host 482,492）后对话框移除、焦点回到 owner、caret 恢复。
  - 保存确认框：`--test-text abc` 写入文本后点击记事本标题栏关闭按钮（host 684,16）→ `window add ... class=#32770 title='记事本' client=350x104 outer=366x143 dialog-parent=...`，截图显示“你想将更改保存到 无标题 吗？”及保存/不保存/取消按钮；点击“不保存(N)”（host 216,112）后日志 `window removed` 同时移除主窗口与对话框，guest Notepad 进程退出。
  - 回归：默认模式右键菜单、无边框标题栏点击、弹出菜单点击/悬停均正常；`#32768`/owned `#32770` 的 GDI 回退日志为 `WGC CreateForWindow hr=0x80070057; using GDI fallback`，主窗口仍走 WGC。
- 说明/仍有限制：
  - 之前“空标题 `#32770` 尚未转发、保存确认框不可见”的记录已由本节修复取代。
  - `tooltips_class32` 仍排除；自定义非 `#32768/#32770` 弹出窗口未单独适配。
  - GDI 回退抓取屏幕可见区域，若菜单/对话框区域被其他 guest 窗口遮挡会包含遮挡内容；透明菜单阴影边距被裁掉，只显示客户区内容。

## 剪贴板文本互通（2026-12-21）

- 共享内存控制块新增 `clip_seq` / `clip_len` / `clip_source`，并在 50 MiB 偏移处划出 1 MiB UTF-8 文本槽 `WF_CLIP_OFF`；协议头、`host/winferry/protocol.py` 与代理构建副本已同步。
- Windows 代理新增剪贴板线程：轮询 `CF_UNICODETEXT`，变化时写入共享槽并递增序号；收到宿主写入（`source=2`）时写回 Windows 剪贴板，带回声抑制。
- GTK4 客户端监听 `Gdk.Clipboard` 变化并轮询共享序号：Windows → Linux 调用 `Gdk.Clipboard.set()`，Linux → Windows 写入共享槽并递增序号，支持中文 UTF-8。
- 已重新编译并部署代理（会话 1 运行），在 Xvfb 客户端上用隐藏计划任务验证双向中文文本复制粘贴通过；当前只桥接纯文本，图片/文件/HTML 等格式尚未处理。

## 实时缩放架构修正（2026-12-21）

- 恢复拖动过程中的实时窗口更新：宿主每次 configure 通过 `schedule_live_resize`（1 ms 合并）计算目标尺寸并调用 `maybe_send_resize`；Windows 侧始终保持**单在途请求 + 仅最新待发尺寸**，不会堆积 FIFO 队列，也不会在松手后回放旧尺寸。
- 取消“拖动期间只拉伸、停止后才发一次请求”的延迟策略；拖动中按在途确认持续发送最新目标，Windows 帧随时替换纹理。松手后最多一次最终像素对齐（`attempts<=3`），宿主窗口本身绝不被 guest 帧反向 `set_default_size`。
- 修复在途确认误判：只有 guest 几何与在途目标匹配（±2px）才清空在途槽，旧 watcher 事件不会提前释放槽位造成叠加请求。
- 修复标题栏模式边框偏移抖动：`visible_frame_border()` 使用稳定的 watcher 事件 client 偏移，不再用 DRS 缩放过程中瞬态帧描述的 `content_w - client` 计算边框，消除停止后的尾随尺寸请求。
- Xvfb 50 步快速拖动验证（`--windows-titlebar` 与 Linux 原生标题栏两种模式）：拖动期间产生 7 次连续实时 resize 请求并逐次确认，`window fit` 0 次，停止后无尾随请求，最终 Picture 像素与 guest client 精确 1:1（1120x820 对应 1118x768 + 2x52 边框）。
