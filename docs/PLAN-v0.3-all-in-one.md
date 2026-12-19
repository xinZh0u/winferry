# WinFerry（窗渡）— 基于 KVM/QEMU 的全能 Windows 透传软件规划

- 文档版本：v0.3（目标升级：全能透传 + 直连 QEMU）
- 日期：2026-12-19
- 名称：**WinFerry（窗渡）**，项目目录 `/home/gzx/Project/winferry`
- 状态：规划阶段；待进入 Phase 0 直连 QEMU 技术验证

---

## 1. 产品定位与已确认决策

**一句话定位**：WinFerry 是一个直接基于 KVM/QEMU 的本地 Windows 虚拟机管理与全功能透传软件——自带虚拟机生命周期管理，把 Windows 虚拟机中的 **USB 设备、文件系统、声音、应用窗口** 无缝透传到 Linux 桌面，不再依赖 libvirt / virt-manager / virsh。

| 项目 | 决策 |
|---|---|
| 实现路线 | **自研原生完整方案**；窗口透传不使用 RDP / RemoteApp / SPICE 远程应用 |
| 虚拟化控制 | **直接启动和管理 `qemu-system-x86_64` + QMP（QEMU Monitor Protocol）**；不依赖 libvirt、virsh、virt-manager |
| 目标范围 | 仅本机 KVM 虚拟机（当前为 Windows 10 物理分区安装）；不做局域网/公网多主机、不做多用户并发 |
| 四大透传能力 | 1. **USB 设备透传**（整设备直通 + 热插拔）<br>2. **文件系统透传**（VirtIO-FS + WinFsp，目录共享映射盘符）<br>3. **音频透传**（Windows 声音输出到 Linux + Linux 麦克风输入到 Windows）<br>4. **窗口透传**（Windows 应用作为独立原生 Linux 窗口显示，含多窗口/输入法/剪贴板/托盘/通知/模态框） |
| 辅助能力 | 完整桌面回退入口（内置 SPICE 控制台，用于恢复/管理/无窗口代理时）、QGA 客户机代理通道（直接 Unix Socket）、虚拟机生命周期（启动/停止/重启/状态/日志/配置）、内存气球调节、共享盘管理、USB 热插拔管理 |
| 技术栈 | Windows 代理：**C++20 + MinGW-w64**（现有 `D:\Program\mingw64`，GCC 16.2）<br>Linux 主程序/守护进程：**Python 3 + PyGObject（GTK 4.22）+ GStreamer + numpy + mmap**，QMP/QGA 为自研协议客户端<br>SPICE 回退控制台：**Python + GTK3 + SpiceClientGtk**（系统已带 GI 绑定）<br>特权助手：**C**（小型 root systemd 服务，仅做 fd 转交/权限）<br>宿主机配置：TOML；协议：共享 C 头文件 `winferry_protocol.h` |
| 不打断现有桌面 | Windows 代理运行在控制台自动登录会话内，不改密码、不启用 RDP、不替换控制台会话 |

### 1.1 魔法原则（设计准则）
1. **QEMU 是唯一虚拟化底座**：所有虚拟机设备、热插拔、音频/显示/文件共享都通过对 QEMU 参数与 QMP 的直接控制实现；不生成 libvirt XML，不调用 virsh。
2. **用户态优先**：除读取物理块设备和 USB 权限外，所有守护进程、QEMU、virtiofsd、窗口客户端都以普通用户身份运行。
3. **同一数据面协议**：窗口帧/输入/剪贴板/窗口事件走 guest RAM 共享内存环；控制面走 QMP/QGA/Unix Socket。
4. **可恢复**：窗口透传代理异常时，仍可通过 SPICE 回退控制台进入完整 Windows 桌面。
5. **本机信任模型**：本地个人使用；不开放网络监听，控制面仅 Unix Socket / 回环地址。

---

## 2. 环境基线

### 宿主机
- Ubuntu 26.04.1 LTS，GNOME **Wayland**（`wayland-0`），XWayland 可用；AMD Radeon Vega 核显
- 12 线程（6 核 12 线程）；内存 14 GiB；`/home` 约 2.6 GiB 可用；数据盘 `/mnt/1B5373A67C417B0A` 约 9.9 GiB 可用
- 已具备：QEMU 10.2.1 / KVM、`qemu-system-x86_64`、`virtiofsd`（`/usr/libexec/virtiofsd`）、OVMF（`/usr/share/OVMF/OVMF_CODE_4M.fd` 等）、`spice-gtk` GI（GTK3 `SpiceClientGtk` 可用）、Python 3 + GTK4 GI + GStreamer GI + FFmpeg、`gcc/cmake/ninja`、Node
- QEMU 原生音频驱动支持：`pipewire`、`pa`、`alsa`、`sdl` 等（`-audiodev pipewire` 可用）
- 宿主 USB 设备当前可见示例：Goodix 指纹（27c6:5125）、YJX USB Receiver（a8a5:2255）、Foxconn Bluetooth（0489:e0df）、SunplusIT HD Camera（2b7e:b519）等，可用于 USB 透传测试（注意不要把宿主正在使用的键鼠接收器直通走）
- 不依赖 Rust/Go/.NET

### 当前 Windows 虚拟机资产（迁移前由 libvirt 运行）
- Windows 10 22H2 专业工作站版（10.0.19045），12 vCPU、12 GiB 上限（balloon 可调）
- 设备经验：QXL + SPICE、virtio-net、QEMU Guest Agent、virtio-balloon、Hyper-V enlightenments、QXL、VirtIO-FS（Windows `D:` = 宿主 `/mnt/1B5373A67C417B0A`，WinFsp 2.1）
- 系统盘：物理 `nvme0n1p3`（C:），通过合成 GPT（保留原始分区 GUID）+ 私有 ESP 镜像 + 实时分区导出启动；当前走 SATA/AHCI（virtio-blk 因引导驱动未绑定而回退到 SATA）
- 当前 libvirt 版本的 QEMU 实际设备参数已抓取到 `/tmp/win10-qemu-args.txt`（95 行），作为直连 QEMU 迁移基线
- 现有 `winferry` 相关旧组件名称：`win10-phys`（libvirt VM）、`win10-p3-export`（paused helper）、`kvm-win10-export.service`、`nbd-compose.py`（迁移验证完成后全部由 WinFerry 自己的 QEMU/QMP 与存储代理替代）

---

## 3. 总体架构（直连 QEMU 版）

```
┌───────────────────────────── 宿主机 Linux (GNOME Wayland) ─────────────────────────────┐
│                                                                                         │
│  ┌────────────────────┐        D-Bus / CLI         ┌─────────────────────────────────┐ │
│  │ winferry CLI       │ ◀────────────────────────▶ │ winferry-daemon (systemd --user)│ │
│  │ winferry-client    │                            │  （Python，用户 gzx）            │ │
│  │ (GTK4 主界面/窗口)  │                            │                                 │ │
│  └────────┬───────────┘                            │  ├─ vmm/       QEMU 进程/QMP     │ │
│           │ 窗口 surface/输入/剪贴板                 │  ├─ qmp/       QMP 客户端        │ │
│           │                                        │  ├─ qga/       QGA 客户端        │ │
│           │                                        │  ├─ storage/   合成 GPT NBD 代理 │ │
│           │                                        │  ├─ shares/    virtiofsd 管理    │ │
│           ▼                                        │  ├─ usb/       USB 设备管理      │ │
│  ┌────────────────────┐    mmap 共享环形区          │  ├─ audio/     PipeWire 音频配置  │ │
│  │ guest RAM memfd    │ ◀──────────────────────────│  ├─ windows/   窗口会话/托盘/IME  │ │
│  │ (QEMU pc.ram)      │   /proc/<qemu-pid>/fd/N     │  └─ dbus/      API 服务          │ │
│  └────────▲───────────┘   （同用户直接打开）         └───────┬─────────────┬───────────┘ │
│           │                                                 │             │             │
│  ┌────────┴───────────┐   SCM_RIGHTS fd（物理盘）  ┌────────▼────────┐ ┌──▼───────────┐ │
│  │ winferry-helper    │ ◀───────────────────────── │ qemu-system-    │ │ virtiofsd    │ │
│  │ (root systemd/C)   │  打开 /dev/nvme0n1p3       │ x86_64 (用户)    │ │ (每共享一个)  │ │
│  │ + udev USB 权限     │                            │ + QMP Unix sock │ └──────────────┘ │
│  └────────────────────┘                            └───┬─────────┬───┘                 │
│                                                        │ SPICE   │ virtio-serial      │
│                                                        ▼         ▼ (QGA/spicevmc)     │
│                                             ┌────────────────────────────┐             │
│                                             │ winferry-console (GTK3+    │             │
│                                             │ SpiceClientGtk) 回退控制台 │             │
│                                             └────────────────────────────┘             │
└─────────────────────────────────────────────────────────────────────────────────────────┘
                                       │ KVM (q35 + OVMF)
┌──────────────────────────────────────▼──────────────────────────────────────────────────┐
│ Windows 10 客户机（控制台会话 admin）                                                     │
│  QEMU 设备：                                                                             │
│   ├─ 系统盘 C:  ← NBD 合成 GPT（真实 nvme0n1p3），AHCI/SATA                              │
│   ├─ virtio-net ← QEMU user-mode 网络（无需 root tap）                                   │
│   ├─ virtio-balloon / virtio-serial / QXL + SPICE                                       │
│   ├─ USB xHCI (qemu-xhci) + 热插拔 usb-host 设备（USB 透传）                              │
│   ├─ intel-hda + hda-duplex ← QEMU `-audiodev pipewire`（声音输出 + 麦克风输入）           │
│   ├─ virtiofs (vhost-user-fs-pci) ← virtiofsd ← 宿主目录（如 D: = 数据分区）             │
│   └─ 共享内存 memfd（12 GiB guest RAM backend，窗口透传环形区所在）                       │
│                                                                                         │
│  winferry-agent.exe（C++20，交互会话，最高权限计划任务）                                   │
│   ├─ WindowTracker / CaptureEngine(WGC) / Encoder(瓦片，后续 H.264)                       │
│   ├─ InputInjector / ClipboardBridge / TrayBridge / WindowCommands                       │
│   └─ Shm / Control（共享内存环）                                                          │
│  标准组件：QEMU Guest Agent、SPICE vdagent、QXL 驱动、VirtIO 网卡/存储/气球驱动、WinFsp、viofs │
└─────────────────────────────────────────────────────────────────────────────────────────┘
```

### 3.1 与旧方案的关键差异
| 方面 | 旧 libvirt 方案 | WinFerry 直连 QEMU 方案 |
|---|---|---|
| VM 生命周期 | `virsh`/virt-manager + libvirt 守护进程 | 自研 VMM 直接 `posix_spawn`/`subprocess` 启动 `qemu-system-x86_64`，通过 QMP 控制 |
| 磁盘 C: | libvirt 自动 chown 物理盘 + helper 虚拟机持有 p3 | `winferry-helper` root 打开 `/dev/nvme0n1p3` 把 fd 传给用户态存储代理（NBD 合成 GPT），QEMU 连接本地 NBD |
| 共享内存映射 | 用户无法读 root 拥有的 QEMU memfd | QEMU 由同一用户启动，`winferry-daemon` 可直接打开 `/proc/<qemu-pid>/fd/N` 映射 12 GiB memfd，无需 root |
| USB 透传 | 未实现 | QMP 动态 `device_add usb-host` / `device_del` + udev 权限规则 |
| 音频 | SPICE 音频 | QEMU `-audiodev pipewire` + HDA duplex（系统播放 + 麦克风输入） |
| 文件系统 | virtiofsd 由 libvirt 拉起 | daemon 自行管理 virtiofsd 进程与 vhost-user socket，直接拼 QEMU 参数 |
| 完整桌面 | virt-manager SPICE 窗口 | `winferry-console`（GTK3 + SpiceClientGtk）内置回退控制台 |
| 配置 | libvirt domain XML | `~/.config/winferry/vms/<name>.toml` + 自动生成 NVRAM/运行时目录 |
| QGA 控制 | `virsh qemu-agent-command` | 直连 QEMU `-chardev socket` 暴露的 QGA Unix socket，自研 QGA 客户端 |

---

## 4. 核心子系统设计

### 4.1 VMM：直接使用 KVM/QEMU（无 libvirt）
**目标**：按 WinFerry 的配置直接启动 QEMU，能完整复现当前 Windows 的可启动设备组合，并支持后续热插拔与状态管理。

- **启动参数（基线，均来自已验证可启动的 libvirt QEMU 命令）**：
  - 机器：`-machine q35,accel=kvm`（沿用 `pc-q35-10.2` 等价参数）
  - 固件：`-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd` + `-drive if=pflash,format=raw,file=<vm>/nvram.fd`（初始从 `OVMF_VARS_4M.fd` 复制，每台 VM 独立 NVRAM；首次/重置支持）
  - 内存：`-object memory-backend-memfd,id=mem,size=12G,share=on -machine memory-backend=mem`；`-m 12G`；Hotplug/balloon 由 QMP 控制
  - CPU：`-cpu host` + Hyper-V enlightenments（`-cpu host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_vpindex,hv_runtime,hv_synic,hv_stimer,hv_reset,hv_frequencies,hv_tlbflush,hv_ipi`，以当前命令行实测为准）
  - 时钟：`-rtc base=localtime,clock=host,driftfix=slew`；`-global kvm-pit.lost_tick_policy=discard` 等沿用当前命令
  - 系统盘：`-blockdev` 连接 `nbd://127.0.0.1:<port>/win10`（存储代理），`-device ide-hd,bus=ide.0`（SATA/AHCI 稳定方案）
  - 网络：`-netdev user,id=hostnet0 -device virtio-net-pci,netdev=hostnet0,mac=...`（QEMU user-mode NAT，无需 root，Windows 有外网；可配置 `hostfwd`）
  - 显示：QXL + `-spice port=<port>,addr=127.0.0.1,disable-ticketing=on`（供 `winferry-console` 回退；窗口透传为主显示时仍保留该设备作为管理后路）
  - USB：`-device qemu-xhci,id=xhci`（默认 4 端口，可扩）；具体设备按需 QMP 热插拔（见 4.2）
  - 音频：`-audiodev pipewire,id=snd0 -device ich9-intel-hda -device hda-duplex,audiodev=snd0`（见 4.4）
  - 文件共享：`-chardev socket,id=charfs0,path=<run>/virtiofsd-<tag>.sock -device vhost-user-fs-pci,chardev=charfs0,tag=hostshare`（见 4.3）
  - virtio-serial / QGA：`-device virtio-serial-pci,id=virtio-serial0 -chardev socket,id=qga0,path=<run>/qga.sock,server=on,wait=off -device virtserialport,chardev=qga0,name=org.qemu.guest_agent.0`；SPICE vdagent 用 `-chardev spicevmc,id=vdagent,name=vdagent -device virtserialport,...`
  - 监控：`-qmp unix:<run>/qmp.sock,server=on,wait=off`（独占控制入口）
  - 启动：`-S` 可选（先连接 QMP 并配置热插拔，再 `cont`）；`-daemonize` 或由 daemon 子进程监管（stdout/stderr 写日志，崩溃自动记录/重启策略）
  - 安全：`-sandbox on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny`（沿用当前）
- **QMP 客户端**：自研（Python asyncio/同步 socket 均可）：能力协商 `qmp_capabilities`；命令如 `stop/cont/quit/system_reset/system_powerdown`、`query-status`、`balloon`/`query-balloon`、`device_add`/`device_del`/`query-pci`、`blockdev-add`、`human-monitor-command`（过渡期）等；订阅事件（`DEVICE_DELETED`、`SHUTDOWN`、`RESET`、`STOP`、`BALLOON_CHANGE` 等）。
- **QGA 客户端**：直接连接 QEMU 的 QGA Unix Socket；实现 `guest-ping`、`guest-exec`、`guest-info`、`guest-network-get-interfaces`、`guest-file-*`、`guest-shutdown` 等；不调用 `virsh`。用于首次部署引导、读取/写入 guest 文件、执行安装脚本、获取 IP、健康检查。
- **生命周期命令**：`winferry vm start|stop|reboot|status|console|logs|config`；优雅关机优先 QGA `guest-shutdown`，超时/失败再由 QMP `system_powerdown`（ACPI），仅在卡死时允许强制 `quit` 并明确警告。
- **配置与状态目录**：
  - `~/.config/winferry/vms/win10.toml`（CPU/内存/磁盘/共享/USB 策略/音频/SPICE 端口/VNC 或 SPICE 开关）
  - `~/.local/share/winferry/vms/win10/`（NVRAM、私有 ESP、日志、pid/run 文件）
  - `$XDG_RUNTIME_DIR/winferry/`（QMP socket、QGA socket、virtiofsd socket、NBD 端口）
- **VM 类型支持（分阶段）**：
  - Phase 0–1：优先支持“现有物理 Windows 安装”（p3 + 私有 ESP + NBD 合成 GPT）。
  - Phase 2：支持用 ISO 新建 Windows 虚拟机（VirtIO/IDE 磁盘镜像、qcow2/raw、Autounattend/手动安装）、导入/导出配置。
- **物理盘安全约束**：启动前检查 `/dev/nvme0n1p3` 未被宿主挂载；不允许同时被两个 QEMU/代理打开；卸载顺序、异常退出恢复、只读检测（NTFS dirty/休眠检测可做提示）。

### 4.2 USB 设备透传
**目标**：在 WinFerry 界面/CLI 中看到宿主 USB 设备列表，一键把指定设备直通给 Windows（热插拔），Windows 内出现为真实 USB 设备；可随时断开归还宿主。

- **技术路线（MVP）**：QEMU `usb-host` 整设备直通 + `qemu-xhci` 控制器。
  - 动态附加：QMP `device_add`，例如：
    `{"driver":"usb-host","id":"usb-<n>","bus":"xhci.0","port":"<free>","hostbus":<BBB>,"hostaddr":<DDD>,"vendorid":<VID>,"productid":<PID>}`（可选 `guest-reset=true`、`guest-reset-on-close`、ISO 传输相关属性如 `isobufs`）。
  - 动态拔出：QMP `device_del {"id":"usb-<n>"}`，等待 `DEVICE_DELETED`。
  - 设备枚举：扫描 `/sys/bus/usb/devices/*`（idVendor/idProduct/product/manufacturer/serial/busnum/devnum/speed/端口拓扑），结合 `/dev/bus/usb/BBB/DDD`；向用户展示设备名，不展示/不鼓励直通宿主键鼠、蓝牙、指纹等系统关键设备（可提示风险）。
- **权限方案**：
  - 安装脚本写入 udev 规则（需要 root 一次）：`SUBSYSTEM=="usb", MODE="0660", GROUP="winferry"`，把用户加入 `winferry` 组；或者由 `winferry-helper` root 服务协助调整所选设备节点的 ACL（更细粒度，推荐，仅授权已选择设备）。
  - 设备被 QEMU 打开后与宿主内核驱动冲突时，由 helper/udev 在绑定前解除 host 驱动（或 QEMU/libsub 自动 detach）；拔出/归还宿主时确保节点权限恢复。
- **行为与限制**：
  - 整设备直通期间宿主机不可使用该设备（USB 键鼠/U盘/摄像头/声卡都属于这种情况），UI 要明确提示；若用户需要“宿主同时可用”的远程重定向模式，作为 Phase 2 可选路线（SPICE usbredir/usb-redir，需要实现/集成 usbredir 客户端）。
  - 复合设备（摄像头+麦克风等）作为整体透传；Windows 端需有对应驱动（多数为系统自带，专有设备需先在 Windows 安装厂商驱动）。
  - 热插拔事件：QEMU QMP 事件 `DEVICE_DELETED`、USB 端口拓扑查询；宿主侧 udev/USB 设备变化监听，设备被物理拔出时 UI 更新状态。
  - 支持 USB 3.x（xHCI）与 USB 2.0 设备，支持 `usb-host` 的 `guest-reset` 等参数；不保证所有带音频/视频等实时等时传输设备完美工作（Phase 0 用摄像头/指纹/蓝牙设备实测）。
- **Windows 侧**：不需要额外代理参与 USB 透传；QGA 可选用于确认设备出现；驱动缺失时提供指引。

### 4.3 文件系统透传
**目标**：把宿主一个或多个目录共享给 Windows，以盘符形式出现（默认数据分区 `D:`），可在 WinFerry 配置界面管理共享路径/盘符/只读/开机挂载；后续支持多共享。

- **宿主机**：WinFerry 自己启动 `virtiofsd`（每共享一个进程，`--socket-path=$XDG_RUNTIME_DIR/winferry/virtiofsd-<tag>.sock --shared-dir=<hostdir> --cache=auto|xattr ...`，按需 `--sandbox=chroot|namespace` 与 `--announce-submounts`）；QEMU 用 `vhost-user-fs-pci` 连接其 socket；需要 QEMU `memory-backend-memfd,share=on` 已具备。
- **QEMU 参数**：`-chardev socket,id=charfs<tag>,path=... -device vhost-user-fs-pci,chardev=charfs<tag>,tag=<tag>,queue-size=1024`；可选多共享多个设备；热插拔 `vhost-user-fs` 需 QMP `device_add`（QEMU 支持热插拔时实现，否则重启生效，UI 标注）。
- **Windows 侧**：已安装 WinFsp 2.1 + VirtIO-FS 驱动/服务（virtio-win `VioFS`）；WinFsp.Launcher 与 `VirtioFsSvc` 开机自启；通过注册表 `HKLM\SOFTWARE\VirtIO-FS\MountPoint` 控制盘符（当前 `D:`）；多共享时按 tag/盘符配置（必要时调整 virtiofs service 启动参数/实例）。
- **迁移与配置**：
  - 当前 `D:`（`/mnt/1B5373A67C417B0A`）继续默认共享；新的 VMM 直接启动 virtiofsd 并拼 QEMU 参数，去掉 libvirt 对 virtiofsd/vhost-user socket 的管理。
  - 配置项：共享名称、宿主路径、盘符（A–Z 空闲盘符校验）、只读/读写、是否自动挂载、允许访问的 UID/GID（virtiofsd 参数）。
  - 冲突保护：不对宿主已挂载为系统关键路径的目录做写共享；`p4` 原始块设备仍不直通给 Windows（只通过 virtiofs 访问，避免与宿主 NTFS 驱动争用）。
- **验证**：Windows 写入 `D:\` 后宿主立即可见，反之亦然；重启后自动恢复盘符；注销/重新登录服务自启。

### 4.4 音频透传
**目标**：Windows 应用声音直接经 Linux 音频系统（PipeWire）播放；Linux 麦克风/输入设备在 Windows 中作为录音设备可用；UI 提供静音/音量/设备选择。

- **MVP 路线：QEMU 原生音频后端（不做自定义音频协议）**
  - 宿主机：`-audiodev pipewire,id=snd0,out.frequency=48000,out.channels=2,in.frequency=48000,in.channels=2`（或 `pa`/`alsa` 回退；以 `qemu-system-x86_64 -audiodev help` 验证参数）。
  - 虚拟声卡：`-device ich9-intel-hda,id=hda0 -device hda-duplex,audiodev=snd0`（同时提供输出与输入；Windows 10 自带 Intel HDA 驱动）。
  - 去掉当前 SPICE 音频输出（或仅在回退控制台时启用且静音），避免与 PipeWire 输出重复。
  - 播放：Windows 系统混音（所有应用，或静音部分应用）→ HDA → PipeWire 默认输出；延迟目标 < 100 ms（可调 `out.latency`）。
  - 麦克风：PipeWire 默认输入 → HDA capture → Windows 录音设备（用于会议/语音/录音软件）。
- **Phase 2 可选增强**：per-application 音频（WASAPI per-process loopback + 自研共享内存音频环）；Windows 输出设备选择（pipewire target）、多个音频后端/路由配置；低延迟模式；Windows 端音量同步。
- **风险**：PipeWire 后端在 QEMU 10.2 的稳定性/默认设备选择、USB 音频设备的归属（若透传 USB 声卡则声音走该设备，需在 Windows 内切换默认输出）；两路同时使用需 UI 说明。

### 4.5 窗口透传
与 v0.1/v0.2 设计一致，架构上做了两处简化/强化：

1. **共享内存映射不再需要 root**：QEMU 由 WinFerry 用户进程启动，`memory-backend-memfd` 的 12 GiB memfd 在 `/proc/<qemu-pid>/fd/N` 中可直接由同用户 `winferry-daemon` 打开并 `mmap`。
2. **窗口代理与 VMM/QGA 由同一个 daemon 管理**：启动时通过 QGA 确认 `winferry-agent` 已运行；代理通过共享内存页魔数被发现；事件/帧/输入/剪贴板都走共享环。
3. 保留 `winferry-console`（SPICE）作为回退：代理未启动、崩溃、Windows 锁屏/UAC 安全桌面、需要完整 Windows 桌面时使用。
4. 核心能力与之前规划相同：
   - **多窗口独立显示**：Windows 顶层窗口映射为原生 GTK4 Wayland 窗口；弹出菜单/工具提示/下拉框用父窗口上的 GtkPopover；模态/owned 窗口设 transient-for。
   - **画面**：WGC 逐窗口采集 → D3D11 staging → 瓦片差分（无损，64×64/128×128）走共享内存环 → Linux 端贴图；快变窗口/视频在 Phase 2 引入 H.264（Media Foundation 或 FFmpeg）流模式。
   - **输入**：Linux 键鼠事件 → 输入环 → Windows `SendInput`；中文输入法由 Linux GTK IM context 完成组词，commit 文本以 Unicode 注入；特殊应用兼容性在 Phase 2 补强。
   - **剪贴板**：文本/位图双向（Go 的后续扩展：HTML/RTF/文件列表）；防回环序列号。
   - **托盘/通知/模态**：`Shell_NotifyIcon` → 宿主 StatusNotifierItem（Ubuntu AppIndicators）；通知 → `org.freedesktop.Notifications`；模态对话框保持父子与启用/禁用关系。
   - **窗口生命周期**：移动/缩放/最小化/最大化/关闭/焦点/标题/图标同步；Wayland 下以 Linux 窗口尺寸为准回写 guest `SetWindowPos`。
5. **输入/显示边界**：Windows 的 UAC 安全桌面/锁屏界面不经过代理（WGC 抓不到安全桌面），自动回退到 SPICE 控制台提示；这类情况在 UI 说明。

---

## 5. 进程、服务与安全模型

| 进程/服务 | 运行身份 | 职责 |
|---|---|---|
| `winferry-daemon`（用户 systemd） | 用户 `gzx` | VMM（启动 QEMU）、QMP、QGA、NBD 存储代理（通过 helper 拿 p3 fd）、virtiofsd 管理、USB 列表/热插拔、音频配置、共享内存映射、窗口会话、D-Bus 服务 |
| `winferry-client` / `winferry` CLI | 用户 | 控制面板（虚拟机状态、USB 设备列表、共享目录、音频、日志、设置）；独立窗口客户端；命令行管理工具 |
| `winferry-console` | 用户 | GTK3 + SpiceClientGtk 完整桌面回退/恢复控制台（独立进程，避免 GTK3/GTK4 同进程冲突） |
| `winferry-agent.exe`（Windows） | `admin` 交互会话（最高权限计划任务） | WGC 逐窗口采集、共享内存环、输入注入、剪贴板、托盘/通知、窗口控制 |
| `winferry-helper`（root systemd） | root | 1) 打开物理块设备 `/dev/nvme0n1p3` 并把 fd 通过 Unix Socket `SCM_RIGHTS` 交给 daemon；2) 按需对选定 USB 设备节点做权限授予/回收（或配合 udev 规则）；3) 校验调用者 uid、白名单路径，审计日志 |
| `qemu-system-x86_64` | 用户 `gzx` | 直接由 VMM 启动；QMP Unix socket 在 `$XDG_RUNTIME_DIR/winferry/`；无 libvirt/virsh 依赖 |
| `virtiofsd`（每共享一个） | 用户 `gzx` | 由 daemon 启动/监管；socket 位于 `$XDG_RUNTIME_DIR/winferry/` |
| 宿主机遗留 libvirt 组件 | — | 仅在迁移对照期保留；WinFerry 验收通过后停用/移除 `win10-phys`、`win10-p3-export`、`kvm-win10-export.service`、`nbd-compose.py` 等旧守护 |

- 所有控制 socket 仅本用户可访问（`$XDG_RUNTIME_DIR/winferry` 0700）。
- 只有 QMP 能控制 QEMU；不暴露 QEMU monitor TCP；不暴露 SPICE 到外网（仅 127.0.0.1，随机端口或固定回环端口）。
- USB 透传与物理盘打开需要 root 的仅限 helper 的窄接口；安装脚本明确列出 udev 规则/服务内容。

---

## 6. 配置格式草案（`winferry.toml`）

```toml
[vm]
name = "win10"
firmware = "/usr/share/OVMF/OVMF_CODE_4M.fd"
nvram_template = "/usr/share/OVMF/OVMF_VARS_4M.fd"
machine = "q35"
vcpus = 12
memory_mib = 12288
balloon_target_mib = 12288

[storage.system]
type = "physical-partition"      # 由 helper 打开 nvme0n1p3 -> 合成 GPT NBD
device = "/dev/nvme0n1p3"
esp_image = "/home/gzx/.local/share/winferry/vms/win10/esp.img"
bus = "sata"                      # 保持已验证可启动的 SATA/AHCI

[network]
mode = "user"                     # QEMU user-mode NAT，无需 root
mac = "52:54:00:63:af:3c"
hostfwd = []                      # 可选 ["tcp::3389-:3389"]

[[shares]]                        # 文件系统透传（virtiofs + WinFsp）
tag = "hostshare"
host_dir = "/mnt/1B5373A67C417B0A"
drive = "D:"
readonly = false

[usb]
controller = "qemu-xhci"
auto_attach = []                  # 可选：按 vid:pid/serial 自动附加（不保存宿主键鼠等）
allow_removable = true

[audio]
backend = "pipewire"
model = "hda-duplex"
mic = true
latency_ms = 40
spice_audio = false

[display]
type = "qxl"
spice = true
spice_port = 5900                 # 仅供 winferry-console 回退，仅 127.0.0.1

[window_passthrough]
enabled = true
agent_path = "D:\\winferry\\bin\\winferry-agent.exe"
log_dir = "D:\\winferry\\logs"
```

---

## 7. MVP 范围与验收指标

### 7.1 MVP（全能基础版）必须完成
1. **不依赖 libvirt/virt-manager 的 VM 管理**：`winferry vm start/stop/status/reboot/console/logs` 直接管 QEMU/QMP；能启动现有 Windows 10 安装并进入桌面。
2. **USB 透传**：WinFerry 列出宿主 USB 设备，热插拔直通至少两种真实设备，Windows 能识别/使用，断开后宿主恢复；支持 UI/CLI 操作。
3. **文件系统透传**：virtiofsd 由 WinFerry 启动；`D:`（宿主数据分区）以及至少一个新增配置共享可在 Windows 读写并持久化。
4. **音频透传**：Windows 播放声音从宿主 PipeWire 输出；宿主麦克风可在 Windows 中录音/识别；可在 WinFerry 中静音/控制。
5. **窗口透传**：多窗口独立显示（≥8 窗口）、输入/中文输入法/剪贴板文本+图片、模态/托盘/通知、基础音频由系统音频透传承担。
6. **回退控制台**：`winferry-console` 可显示完整 Windows 桌面（SPICE），用于恢复/UAC 安全桌面/代理故障。
7. **状态与日志**：start/stop/崩溃日志、QEMU/QMP/QGA 健康状态、USB/共享/窗口服务状态可查。

### 7.2 量化验收指标
| 项目 | MVP 目标 |
|---|---|
| VM 直连 QEMU 启动 | 不调用 virsh/virt-manager；QEMU 子进程由 winferry-daemon 拉起；Windows 冷启动到桌面 ≤ 同配置 libvirt 基线 +10% |
| 宿主服务依赖 | 运行时无 libvirtd、无 helper 虚拟机、无旧 virtiofsd 由 libvirt 启动（`pgrep` 核对） |
| USB 透传 | 列表刷新 ≤ 2 s；附加/分离 ≤ 3 s；透明 USB2/USB3；支持热拔插；≥2 种真实设备（摄像头/指纹/蓝牙/U盘 中选测）通过 |
| virtiofs | 读写正确性 100%；大文件 >1 GiB 传输稳定；重启后盘符自动恢复 |
| 音频 | 播放端到端延迟 ≤ 100 ms；无持续爆音/断流；麦克风输入在 Windows 录音机可录制 |
| 窗口 | 8 窗口并发；输入延迟 P95 ≤ 50 ms；1080p 静态/滚动 ≥ 20 fps（无损瓦片）；中文 IME 正常；剪贴板文本/图片双向 |
| 托盘/通知/模态 | 托盘图标显示且菜单可用；气泡通知出现；模态框父子关系正确 |
| 回退控制台 | SPICE 连接 ≤ 3 s；Windows 锁屏/UAC 安全桌面能显示并操作 |
| 内存 | 12 GiB 上限可通过 balloon 在 9–12 GiB 调节；宿主不 OOM |
| 稳定性 | 8 小时持续运行；QEMU 崩溃/客户端断连后可恢复；不破坏 Windows 文件系统 |

---

## 8. 里程碑

### Phase 0 — 关键技术验证（直连 QEMU 优先）
按风险从高到低逐个做独立 PoC：
1. **直连 QEMU 启动现有 Windows（最高优先级）**
   - 从 `/tmp/win10-qemu-args.txt` 提取设备组合；用独立 QEMU 进程 + 自管 NVRAM + 本地 QMP socket 启动 Windows（物理 p3 经 helper 打开 + 存储代理，ESP 镜像，virtiofsd 直接拉起，QGA Unix socket）。
   - 退出条件：不依赖 libvirt/virsh 启到 Windows 桌面；QMP `query-status` 正常；QGA `guest-ping` 正常；能通过 QMP+QGA 实现正常关机/重启。
2. **USB 直通**：udev/helper 权限 + QMP `device_add usb-host` 附加一个设备（先用不关键的 U 盘/摄像头/指纹），Windows 设备管理器可见，`device_del` 可归还。
3. **音频**：`-audiodev pipewire` + `ich9-intel-hda/hda-duplex`；Windows 播放声音到宿主；宿主麦克风到 Windows；确认与 SPICE 音频不冲突。
4. **virtiofs 直连**：自起 virtiofsd + `vhost-user-fs-pci`；Windows `D:` 正常读写；多共享实验。
5. **共享内存窗口链路**：QEMU memfd 经 `/proc/<pid>/fd` 映射；guest buffer 页发现 + 环形队列；Windows C++/MinGW WGC 抓单窗口 → Linux GTK4 显示；IME 注入通。
6. **SPICE 回退控制台**：Python GTK3 SpiceClientGtk 连接 QEMU SPICE，显示/输入正常。

**Phase 0 退出评审**：1–5 全部通过（6 可并行）；任何一项失败给出替代方案（如音频换 PA/ALSA、USB 换 helper ACL 等）。

### Phase 1 — MVP（全能基础版）
- VMM/配置/QMP/QGA/日志/生命周期完整实现；`winferry-helper`、udev 规则、systemd 用户服务与 root helper 安装脚本。
- 存储代理：物理 p3 合成 GPT + 私有 ESP + 数据完整性/脏标记检查；NBD 代理进程化。
- virtiofsd 管理 + 共享配置 + 盘符配置（默认 D:）。
- USB 管理器（枚举、选择、附加/分离、热插拔、异常清理）。
- 音频 PipeWire HDA duplex + UI 控制。
- Windows 侧：`winferry-agent`（多窗口 WGC 采集、瓦片差分、输入、中文 IME、剪贴板、模态/托盘/通知、窗口控制）+ 共享内存协议 + QGA 引导部署。
- Linux 侧：`winferry-client` GTK4 多窗口、GStreamer 解码/音频状态、剪贴板、托盘 SNI、通知；`winferry` CLI；`winferry-console` 回退。
- 完成第 7 节全部验收项；使用 QQ、飞书、记事本、资源管理器、SolidWorks 等做冒烟测试。

### Phase 2 — 体验与能力增强
- 窗口视频流模式（H.264 硬件/软件编码）；高 DPI/多显示器；弹窗/菜单边缘情况；H.264 时延优化。
- USB 高级策略：自动附加规则、设备白名单、宿主驱动解绑/重绑、USB 重定向（可选）。
- 文件系统：多共享/只读/权限、文件剪贴板与拖拽（可选）、共享盘性能。
- 音频：设备选择、音量同步、per-app 音频（可选）、低延迟调优。
- VM 管理：ISO 新建 Windows VM、快照/备份、Windows 更新保护、自动启动策略；配置 UI 完善。

### Phase 3 — 产品化与迁移收尾
- 安装器/卸载器/升级；日志轮转；崩溃恢复；诊断包；安全审计。
- 移除旧 libvirt 依赖（`win10-phys`、`win10-p3-export`、`kvm-win10-export.service`、`nbd-compose.py`、`winefi*.iso` 等清理）。
- 性能剖析与优化（共享内存带宽、轮询策略、virtiofs/网络调优）。

---

## 9. 仓库结构（拟定）

```
winferry/
  docs/PLAN.md
  README.md
  protocol/
    winferry_protocol.h          # 共享内存/窗口/输入/剪贴板协议
    winferry_protocol.py
  agent-win/                     # Windows 端 C++20 / MinGW-w64
    CMakeLists.txt / build.ps1
    src/{main,wintracker,capture_wgc,encoder_tile,input_inject,clipboard,tray,shm_guest,control}.cpp
  host/
    pyproject.toml
    winferry/
      __main__.py                # CLI: vm/usb/share/audio/window/console/status
      daemon.py                  # 用户 systemd 服务入口
      config.py                  # TOML 配置
      vmm/                       # QEMU 参数生成、进程监管、NVRAM
      qmp.py                     # QMP 客户端
      qga.py                     # QGA 客户端
      storage/                   # 物理盘 fd、合成 GPT、NBD 服务、ESP 管理
      shares.py                  # virtiofsd 管理、共享配置、盘符同步
      usb.py                     # /sys 枚举、QMP usb-host 热插拔
      audio.py                   # pipewire 后端参数/状态/控制
      windows/                   # memfd 映射、共享环、窗口会话、输入/剪贴板/托盘
      dbus_service.py            # 对外 D-Bus API
    winferry_client/             # GTK4 主界面、独立窗口、托盘/通知
    winferry_console/            # GTK3 + SpiceClientGtk 回退控制台
    tests/
  helper/
    winferry-helper.c            # root：块设备 fd 转交、USB 权限（按需）
    winferry-helper.service
    winferry-udev.rules
  scripts/
    install-host.sh              # 安装依赖、用户服务、udev/root helper
    deploy-agent.ps1             # 经 QGA 部署 Windows 代理
    dev-qemu-direct.sh           # Phase 0 直连 QEMU 验证脚本
  tests/
    acceptance/
```

---

## 10. 风险与缓解

| 风险 | 影响 | 缓解 |
|---|---|---|
| 直连 QEMU 参数与 libvirt 存在细节差异（CPU/ACPI/启动顺序/显示/USB 总线） | Windows 无法启动或设备缺失 | Phase 0 以 `/tmp/win10-qemu-args.txt` 为基线逐项对齐；保留旧 libvirt 启动作为回滚，直到直连验证通过后才停用旧组件 |
| 物理盘权限与安全（p3 裸分区） | 打不开盘/误写/数据损坏 | root helper 白名单 `/dev/nvme0n1p3` + 挂载检查 + 单实例锁；ESP 私有镜像与 GPT 合成逻辑复用已验证代码；写保护错误检测 |
| USB 设备直通时宿主驱动/权限冲突；误透传键鼠导致宿主失控 | 设备不可用或宿主机失去输入 | udev/helper 精确授权；UI 对键鼠/蓝牙/指纹等高危设备警告/默认禁止；一键归还；Phase 0 用非关键设备测试；不给 usb-host 加 `guest-reset` 全局滥用 |
| QEMU PipeWire 音频后端行为/延迟 | 无声或卡顿 | Phase 0 立即验证；准备 `pa`/`alsa` 回退；SPICE 音频禁用防重复；提供 `latency` 参数 |
| virtiofsd 进程安全与共享路径 | 越权访问/退出后残留 | 以用户运行、限制共享根目录、`--sandbox` 可选；daemon 统一监管/回收 socket |
| QEMU memfd 经 `/proc/<pid>/fd` 映射依赖同用户与 Yama ptrace 限制 | 无法映射 guest RAM | QEMU 必须由同一用户启动（本方案已满足）；Phase 0 验证；备选：显式 `memory-backend-file` 或 root helper 传 fd |
| 窗口捕获/输入/IME/托盘兼容性 | 部分应用异常 | Phase 0 先验证 WGC+MinGW 路径；按窗口回退（PrintWindow/DWM 缩略图）；UAC 安全桌面自动切 `winferry-console` |
| Wayland 无全局窗口定位 | 弹窗/菜单位置异常 | GtkPopover/xdg_popup 相对父窗口；父窗口尺寸同步 guest |
| 宿主 14 GiB 内存 / 磁盘空间紧张（/home 2.6 GiB、p4 9.9 GiB） | 构建/运行受限 | 项目代码/配置放 /home；构建产物/日志/ESP 放数据盘或 `~/.local/share` 小文件；帧缓存走共享内存不落盘 |
| 旧 libvirt 与新 VMM 双轨冲突（同一 p3 被两个 QEMU 打开） | 严重数据损坏 | 迁移期严格互斥：启动 WinFerry 前卸载/停止旧 VM 与 helper；单实例 pid/lock；Phase 0 用只读/暂停测试或先安全关机旧 VM |
| Windows 控制台会话被单用户限制 / 自动启动应用抢占焦点 | 测试干扰 | 代理不依赖焦点；测试时关闭自动启动应用；QGA 作为保底控制路径 |
| 音频/麦克风与 USB 透传声卡冲突 | 声音路由复杂 | UI 明确默认音频路径；文档提示；Phase 2 做设备路由选择 |

---

## 11. 待确认事项与下一步

1. **USB 透传模式**：MVP 按“整设备直通（宿主期间不可用该设备）”实现；是否需要同时支持“宿主保留、按需重定向（usbredir）”由 Phase 2 评估。
2. **音频范围**：MVP 按“Windows 系统混音输出 + 宿主默认麦克风输入”双向透传；per-app 音频作为 Phase 2 可选增强。
3. **启动迁移**：进入 Phase 0 时需要先安全关闭当前运行中的 libvirt Windows VM（`win10-phys`）并停用旧 helper/proxy 服务，才能在互斥前提下用直连 QEMU 启动同一块 p3；旧配置（XML/脚本）保留作回滚。
4. **确认开始 Phase 0**：建议按“直连 QEMU 启动 → USB → 音频 → virtiofs → 共享内存窗口 → SPICE 控制台”的顺序验证。

---

## 12. 变更记录
- 2026-12-19 v0.1：完成环境调研、需求确认、技术选型与初版规划（仅窗口透传、libvirt 基线）。
- 2026-12-19 v0.2：项目正式命名 **WinFerry（窗渡）**。
- 2026-12-19 v0.3：目标升级为“直接基于 KVM/QEMU 的全能透传软件”，新增 USB/文件系统/音频透传与自带 VMM、回退 SPICE 控制台，去除 libvirt/virt-manager 运行时依赖。
