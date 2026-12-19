# WinFerry Phase 1 进度（窗口透传）

- 日期：2026-12-19（2026-12-20 更新：宿主中文输入法接入；候选窗跟随 Windows 文本光标；透传窗口缩放回写 guest 并重建采集池）
- 状态：**端到端垂直切片已跑通**（Windows WGC → AWE 共享内存 → helper memfd → GTK4 独立窗口；Linux 输入环 → SendInput 中文注入；宿主 IBus/libpinyin 组词、候选与 commit 已接入，候选窗锚定真实输入光标）

## 已实现并验证

1. **协议 v1**：`protocol/winferry_protocol.h` + `host/winferry/protocol.py`
   - 64 MiB AWE 缓冲区布局：Control(4K) / Event ring(256×320B) / Cmd ring(256×64B) / Input ring(1024×48B) / Frame desc ring(256×128B) / Data ring(48 MiB)
   - `WfEvent`（仍 320B）：窗口/client 矩形、标题/类名，以及 `caret_{x,y,w,h}`（Windows 文本光标在客户区内的矩形，w/h≤0 表示不可用）
   - 控制块：heartbeat、agent_pid、各环 head/tail（64B 对齐）
   - PFN 表文件：`D:\winferry\run\shm.txt`（magic=WFBUF001，16384 行 `idx pfn`）
2. **Windows 代理**：`agent-win/src/winferry_agent.cpp` → `D:\winferry\bin\winferry-agent.exe`
   - AWE 锁页 64 MiB（SeLockMemoryPrivilege）、写 PFN 表、心跳
   - 窗口跟踪线程（EnumWindows + DWM cloaked 过滤；排除控制台/UWP/托盘/菜单等；事件 ADD/UPDATE/REMOVE）；同时用 `GetGUIThreadInfo(hwndCaret).rcCaret` 读取文本光标并随事件发送，光标变化也触发 `WINDOW_UPDATE`
   - WGC 采集线程：每窗口独立 D3D11 + FreeThreaded FramePool + staging copy；变化检测 + 50ms 间隔节流（≤20 fps）；全帧 BGRA 写入 48 MiB 数据环
   - 输入线程：H2G 输入环 → `SendInput`（Unicode TEXT、虚拟键、鼠标移动/按键/滚轮、FOCUS 强制前台）
   - 命令线程：CAPTURE_START/STOP、WINDOW_CLOSE/MINIMIZE/FOCUS、HELLO 窗口快照重发
   - 重连支持：HELLO 重发当前窗口列表；对已运行采集线程设置 force 标志重发当前帧
   - 日志：`D:\winferry\logs\agent.log`；启动时隐藏控制台窗口
3. **Linux 客户端**：`host/winferry/phase1_demo.py`
   - `winferry.shm_helper_client` 向 root helper 请求 QEMU memfd（真机 12 GiB）
   - 读 PFN 表 → `GuestMemory` 按页翻译读写共享缓冲
   - 轮询事件/帧/数据环；每个窗口创建独立 GTK4 Wayland 窗口（原生标题栏 + 裁剪客户区）
   - 键鼠/滚轮输入写入输入环；Ctrl/Alt 组合键、特殊键映射；可打印字符以 Unicode TEXT 发送
   - 调试参数：`--match <substr>` 只转发匹配标题/类名的窗口；`--test-text "<文本>"` 1.8s 后向每个窗口发送测试文本；`--test-ime` 1.8s 后向 IMContext 注入 `nihao<space>` 键码（固定 keycode 调试用）
   - 宿主输入法：每窗口 `Gtk.IMMulticontext`；`EventControllerKey` 先用 `filter_key` 喂给 IBus/fcitx，消费的键不再下发 Windows；`commit` 文本经输入环 `WF_INPUT_TEXT` 注入；`delete-surrounding` 映射退格；窗口焦点/光标位置同步给 IM（详见文末 2026-12-20 记录）
   - 窗口缩放同步：初始按 CSD 开销校正窗口总尺寸，使 `Gtk.Picture` 内容区与 guest 客户区 1:1；用户缩放后把 `Picture` 尺寸经 `WF_CMD_WINDOW_SET_RECT` 回写 guest（`SetWindowPos`），并重建 WGC FramePool；详情见文末 2026-12-20 缩放修复记录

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
- 当前最小帧模式为整帧 BGRA，采集线程仍有 `now - last_sent >= 50ms`（≤20fps）节流；瓦片差分、帧率提升和 144Hz 采集链路优化留待后续。
- Windows 桌面刷新率当前仍受 QXL 驱动限制（约 60–75Hz）；宿主为 1920x1080@144Hz，144Hz 方案见文末调研记录，尚未落地。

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
- 额外注意：当前代理采集线程仍有 `now - last_sent >= 50ms`（≤20fps）节流，且为整帧 BGRA 拷贝；即使 Windows 桌面达到 144Hz，WinFerry 窗口要真正流畅到高刷新率还需去掉/调整该节流并优化采集/传输路径。
