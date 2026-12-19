# WinFerry（窗渡）

**把 KVM/QEMU 中 Windows 10 的应用窗口，直接透传成 Linux 上的原生 GTK4 Wayland 独立窗口。**

WinFerry 不依赖 RDP：Windows 代理通过 Windows Graphics Capture（WGC）抓取单个应用窗口，经 AWE 锁页缓冲区和 QEMU guest RAM memfd 共享给 Linux 客户端；每个窗口在 Linux 上是独立的 GTK4 窗口，可各自出现在任务栏、Alt+Tab 中，键鼠输入和宿主中文输入法（IBus/libpinyin）直接回注到对应的 Windows 窗口。

> 当前为 Phase 1 垂直切片原型：单文件 Windows 代理 + 单进程 Linux 客户端，已验证窗口采集显示、键鼠输入、中文输入法、候选窗定位与窗口缩放回写。

## 当前能力

- **窗口级共享内存透传**：WGC 逐窗口抓帧（BGRA），AWE 64 MiB 锁页缓冲区，QEMU guest RAM memfd 映射；Linux 轮询事件/帧/输入环并显示独立 GTK4 窗口。
- **窗口裁剪与光标**：按 DWM 可见边框计算客户区裁剪；采集时关闭 Windows 光标捕获，由 Linux 窗口显示本地光标。
- **键鼠输入回注**：键盘、鼠标移动/按键/滚轮经共享输入环，由 Windows 代理 `SendInput` 注入；支持 Ctrl/Alt 组合键和特殊键。
- **宿主中文输入法**：每窗口 `Gtk.IMMulticontext`（IBus/fcitx），组词、选候选、`commit` 文本注入 Windows；候选窗锚定 Windows 真实文本光标（`GetGUIThreadInfo`），不跟随鼠标。
- **窗口缩放同步**：Linux 窗口缩放后通过 `WF_CMD_WINDOW_SET_RECT` 回写 guest `SetWindowPos`，并重建 WGC FramePool，Windows 按新尺寸重新排版和采集，不再只是拉伸旧帧。
- **故障恢复**：客户端校验代理心跳，异常时可通过 QGA 自动重启 Windows 计划任务。

## 已知限制

- 仅支持 SATA 路径的物理 Windows C: 虚拟机；不包含 USB/音频/文件系统透传。
- UWP 窗口（`ApplicationFrameWindow` / `CoreWindow`）采集尚未兼容。
- 弹窗/菜单（GtkPopover）、模态 transient-for、剪贴板、托盘/通知、窗口移动同步尚未实现。
- 采集线程仍为整帧 BGRA 拷贝，并有 50ms（≤20fps）节流，尚未做瓦片差分和高刷新率优化。
- Windows 桌面刷新率受 QXL 驱动限制（约 60–75Hz）；144Hz 对齐宿主机方案待后续处理（见 `docs/PHASE1-STATUS.md`）。
- `phase1_demo.py` 为单进程开发原型，后续拆分 `winferry-daemon` + `winferry-client` + D-Bus。

## 目录结构

```text
agent-win/        Windows 代理（C++20 / MinGW-w64 / WGC + D3D11）
  src/            winferry_agent.cpp
  spike/          Phase 0 验证程序（AWE、WGC、SendInput 等）
protocol/         共享协议头 winferry_protocol.h
helper/           root 共享内存 fd 转交助手（C + systemd service）
host/winferry/    Linux 客户端（Python 3 / GTK4 / Wayland）
host/tests/       输入法、XTest 端到端等验证脚本
scripts/          helper 安装与 guest agent 重启脚本
docs/             Phase 0/1 进度记录与规划
run_demo.sh       客户端启动脚本
```

## 快速了解

- 进度与已验证结果：`docs/PHASE1-STATUS.md`
- Phase 0 验证记录：`docs/PHASE0-STATUS.md`
- 设计规划：`docs/PLAN.md`

### 运行前置

- 宿主机：KVM/QEMU、libvirt、GTK4/PyGObject、IBus/libpinyin（或 fcitx）、已安装的 `winferry-shm-helper.service`。
- Windows guest：管理员交互会话中运行的 `WinFerryAgent` 计划任务，已授予 `SeLockMemoryPrivilege`，并运行 QEMU Guest Agent。

```bash
# Linux 客户端（先确保 winferry-shm-helper.service 与 Windows 代理在运行）
./run_demo.sh --match Notepad

# 调试：直接发送 Unicode 文本 / 向 IMContext 注入拼音键码
./run_demo.sh --match Notepad --test-text "你好 WinFerry"
./run_demo.sh --match Notepad --test-ime
```

Windows 代理编译方式见 `agent-win/src/winferry_agent.cpp` 文件头注释（MinGW-w64，需要 `fixinc` 修正头文件，见 `agent-win/spike/make_fixinc.py`）。

## License

GPL-3.0，见 `LICENSE`。
