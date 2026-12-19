# WinFerry Phase 0 技术验证状态

- 日期：2026-12-19
- 范围：仅窗口透传（当前 v0.4 计划）
- 结论：**Phase 0 全部完成**。root helper 已安装并在真机验证；Windows 重启后 admin 已具备 SeLockMemoryPrivilege 且 AWE 锁页成功；可以进入 Phase 1 正式实现。

## 验证结果总览

| # | 验证项 | 状态 | 证据 / 说明 |
|---|---|---|---|
| 1 | MinGW C++ WGC 逐窗口抓帧（Win32 窗口） | **PASS** | 记事本 1440×759 完整抓取（含标题栏/菜单），30 帧耗时 0.714s ≈ 42 fps；D3D11 feature level 11_0（QXL 虚拟机内可用）；截图 `docs/spike-wgc-notepad.png`，日志 `docs/phase0/wgc_run.log` |
| 1b | WGC 抓取弹窗/对话框 | **PASS** | `msiexec.exe` 的 SOLIDWORKS `#32770` 对话框 269×169，30 帧 45.3 fps，`docs/phase0/wgc_sw.log`，BMP 非黑 |
| 1c | WGC 抓取 UWP（计算器 / ApplicationFrameWindow / CoreWindow） | **受限（待处理）** | `CreateForWindow` 对 `ApplicationFrameWindow` 与其 `Windows.UI.Core.CoreWindow` 均返回 `0x80070057`（E_INVALIDARG），`docs/phase0/wgc_uwp*.log`。记录为 Phase 1 兼容性项（尝试先检查 cloaked/虚拟桌面、捕获 CoreWindow 的其它路径或 PrintWindow/DWM 回退）；QQ/飞书/记事本/浏览器等 Win32 主目标不受影响 |
| 2 | 同用户 QEMU memfd 映射 | **PASS** | 启动同用户小 QEMU (`memory-backend-memfd,share=on`)；从 `/proc/<pid>/fd` 找到 `/memfd:memory-backend-memfd` 并 mmap；host 写入模式串后通过 QMP `xp /16bx 0x100000` 从 guest 物理内存读回一致字节；`host/tests/spike_memfd_sameuser.py` |
| 2b | root helper SCM_RIGHTS fd 转交协议 | **PASS（同用户模拟）** | `helper/winferry-shm-helper.c` 编译通过；对临时 QEMU 校验 `SO_PEERCRED`、进程名、memfd 大小后 `sendmsg(SCM_RIGHTS)` 发 fd；Python 客户端 `host/winferry/shm_helper_client.py` 收到 fd/size 并 mmap，QMP 校验一致。真机（libvirt 的 `libvirt-qemu` 进程）需先安装 root 服务（见下） |
| 2c | 真机 libvirt QEMU memfd 访问 | **PASS** | 已执行 `sudo .../install-helper.sh`，`winferry-shm-helper.service` active。`request_memfd(qemu_pid=241447)` 返回 12 GiB fd；host mmap 与 QMP `xp` 在 `0x100000`、`0x200000`、`0x10000000` 的字节完全一致（`feff498b84fe7010...` 等） |
| 3 | Windows 锁页共享缓冲区 | **PASS（AWE 路线）** | 普通 `VirtualLock` 64/256 MiB 失败 err 1453（即使 SYSTEM 已启用 `SeLockMemoryPrivilege`），不可用。<br>**AWE**（`AllocateUserPhysicalPages` + `VirtualAlloc(MEM_PHYSICAL)` + `MapUserPhysicalPages`）在带 `SeLockMemoryPrivilege` 时成功锁定 64 MiB（16384 页）与 256 MiB（65536 页）；日志 `docs/phase0/shm_awe.log`。<br>分配 API 返回每页 **guest PFN**；临时程序 `awe_hold.exe` 写页头魔数 `WFBUF001` 并输出 PFN 表；通过 QMP `xp` 在 `PFN*4096 = 0x222d000` 读到 `57 46 42 55 46 30 30 31 01 00 00 00 4d ...`，证明 PFN 表可直接换算 guest 物理地址，宿主无需全 RAM 扫描（`docs/phase0/awe_hold.log`、`awe_pfns_head.txt`） |
| 3b | 交互会话（admin）锁页权限 | **PASS** | 通过 `secedit` 写入本地安全策略 `SeLockMemoryPrivilege = admin` 后重启 Windows；交互计划任务运行 `shm_spike.exe` 输出 `SeLockMemoryPrivilege enabled=1`，AWE 64/256 MiB 均成功（`docs/phase0/shm_admin_after_reboot.log`）。普通 `VirtualLock` 仍报 1453，正式方案固定使用 AWE |
| 4 | GTK4 原生 Wayland 独立多窗口 | **PASS** | `host/winferry/client/spike_gtk4_windows.py`：`GDK_DISPLAY=wayland-0`、`GDK_BACKEND=wayland`、3 个独立 xdg_toplevel 窗口成功 `MAPPED` 并正常退出（退出码 0） |
| 5 | Unicode 注入 / 中文文本输入链路（Windows 侧） | **PASS** | `input_spike.cpp`：聚焦记事本 → 清空编辑框 → `SendInput(KEYEVENTF_UNICODE)` 注入 `WinFerry 中文输入测试 ABC 123` → `WM_GETTEXT` 读回完全一致；`docs/phase0/input_run.log`。GTK IM context 的候选/commit 取文本由 GTK4 标准行为提供，待 Phase 1 接到共享环 |
| 6 | 窗口枚举 / 类型观察 | **PASS（部分）** | 交互会话枚举到 Notepad、#32770 对话框、Feishu (`Chrome_WidgetWin_1`)、UWP `ApplicationFrameWindow`+`Windows.UI.Core.CoreWindow`、cmd 控制台等；已确认 `PresentOnly` 过滤与按进程 exe 选择有效。窗口事件钩子与托盘通知区留 Phase 1 实现 |

## 编译/环境要点（MinGW-w64 GCC 16.2）

1. **头文件兼容补丁**：直接 `#include <windows.foundation.h>`（经 `windows.graphics.*` 间接引入）在 C++ 模式会因 MinGW 同时特化 `IReference<BYTE>` 与 `IReference<boolean>`（两者均为 `unsigned char`）而重复定义报错。
   - 解决：复制一份本地 `fixinc/windows.foundation.h`，删除 `IReference<boolean>` 整个接口块；编译时在默认 include 之前加 `-I D:\winferry\spike\fixinc`。
   - 这是本机 MinGW 头文件的问题，不修改原工具链；Phase 1 需把该补丁生成脚本/固定头纳入 `agent-win/third_party` 或改用其它编译方案（MSVC 如果后续可得）。
2. **GUID 定义**：链接需要 `-DINITGUID`（否则 `IID_*` 未定义）——仅在 spike 单文件编译时用；正式工程应只在一个 TU 定义 `INITGUID` 或显式给出 IID。
3. **静态链接**：`-static -static-libgcc -static-libstdc++` 必须加上；否则以 SYSTEM/计划任务运行时 PATH 找不到 `libstdc++-6.dll` 等，报 `0xc0000135`。
4. 链接库：`-ld3d11 -ldxgi -lruntimeobject -lole32 -loleaut32 -luuid -luser32 -lgdi32 -lpsapi`。
5. Windows 内执行位置：交互窗口/输入测试必须用**登录用户 admin 的交互式计划任务**（`LogonType Interactive`, `RunLevel Highest`）；QGA `guest-exec` 是 Session 0 SYSTEM，启动的 GUI 窗口在 Session 0 不可见。
6. WGC 输出细节：`GraphicsCaptureItem.get_Size()` 返回 1440×759，而帧 `ContentSize` 返回 1426×752；D3D11 帧纹理为 1440×759（含边框/标题栏区域）。拷贝 staging 必须用**纹理实际 desc 尺寸**而不是 ContentSize，否则 `CopyResource` 尺寸不匹配，staging 保持全 0（本次调试踩坑并已修正）。

## 现在可直接使用的产物

- `agent-win/spike/wgc_spike.cpp`：WGC 抓帧器（输出 BMP + 统计），编译参数见上
- `agent-win/spike/input_spike.cpp`：Unicode 输入注入 PoC
- `agent-win/spike/shm_spike.cpp` / `awe_hold.cpp`：VirtualLock/AWE 锁页与 PFN 发现 PoC
- `host/tests/spike_memfd_sameuser.py`：同用户 memfd 映射验证
- `host/winferry/shm_helper_client.py`：root helper 客户端（SCM_RIGHTS）
- `helper/winferry-shm-helper.c` + `.service` + `scripts/install-helper.sh`
- `host/winferry/client/spike_gtk4_windows.py`：GTK4 Wayland 多窗口 PoC
- `docs/phase0/`：全部原始日志；`docs/spike-wgc-notepad.png`：抓帧截图

## Phase 0 收尾结论

- 宿主机 root helper 已安装并验证（真机 12 GiB memfd；SCM_RIGHTS 客户端可用）。
- Windows 侧 `SeLockMemoryPrivilege` 已对 admin 生效，AWE 共享缓冲区与 PFN 表路线验证通过。
- WGC 逐窗口抓帧（Win32/对话框）、GTK4 原生 Wayland 多窗口、Unicode 输入注入均验证通过。
- 已知限制：UWP 窗口（ApplicationFrameWindow / CoreWindow）`CreateForWindow` 返回 E_INVALIDARG，列为 Phase 1 兼容性项。
- 测试期间创建的 Windows 计划任务、测试记事本、WGC/AWE 临时程序已清理；测试产物保留在 `D:\winferry\spike\`。

## 下一步（Phase 1 起点）

- 按 v0.4 计划落地正式工程骨架：
  - `protocol/winferry_protocol.h`（Control/Input/Command/Event/Frame/Clipboard 环 + AWE PFN 表头）
  - Windows 代理：WindowTracker（SetWinEventHook）、WGC 多窗口采集线程池、瓦片差分、AWE 共享环、SendInput、剪贴板、托盘（渐进）
  - 宿主 daemon：请求 helper fd → 根据 PFN 表 mmap 访问页 → 环轮询 → D-Bus
  - GTK4 client：多窗口渲染、输入映射、GtkPopover 弹窗、transient 模态、IME commit、剪贴板
- 优先以记事本 + 飞书/QQ 做端到端单窗口 → 多窗口闭环，再补 SolidWorks 与托盘通知。
