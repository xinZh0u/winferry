# GPU 虚拟化方案（virtio-gpu Venus 共享宿主核显）

本文档记录 WinFerry 机器上**不直通、共享宿主 GPU** 的 GPU 虚拟化路线：QEMU `virtio-gpu`
（Venus）+ Windows 侧 `vgpu3d` WDDM 驱动。宿主 Linux 桌面继续使用核显，Windows 通过
Vulkan-over-virtio 转发获得 Direct3D 9/10/11/12、Vulkan、OpenGL、OpenCL 加速。

> 当前状态：**环境准备阶段**。本机宿主侧已验证支持 Venus；当前运行中的 Windows 10 VM **没有改动**。
> 真正切换前需要 Windows 11 x64 客户机、释放/扩大 guest C: 盘、宿主机 sudo 配置和 VM 关机备份。

---

## 1. 为什么不用 GPU 直通

本机只有一块 AMD Cezanne 核显（`04:00.0`）：

- 它正在驱动宿主 Linux Wayland 桌面（1920×1080 eDP 屏）；
- 与 USB 控制器、音频、PSP 等同处 IOMMU group 5，不能单独拆出；
- 设备没有 `sriov_totalvfs` / `sriov_numvfs` / `mdev_supported_types`，不支持 SR-IOV/mdev 分片；
- VFIO 直通是独占的，把核显交给 Windows 会立刻让 Linux 失去显示输出，WinFerry 宿主无法显示窗口。

因此本机可行的“共享 GPU”方案是 **GPU 半虚拟化（Venus）**，而不是物理直通。

---

## 2. 方案架构

```text
Windows 应用
  │  Direct3D 9/10/11/12 / Vulkan / OpenGL / OpenCL
  ▼
vgpu3d WDDM 驱动（viogpu3d.sys + DXVK/vkd3d-proton/Zink）
  │  通过 virtio-gpu 共享环提交 Vulkan 命令与内存
  ▼
QEMU virtio-vga-gl（blob + hostmem + venus）
  │
  ▼
virgl_render_server（Venus 解码）
  │
  ▼
宿主 RADV / 内核 amdgpu（AMD Radeon Graphics）
```

- 宿主桌面也继续使用同一块 GPU，互不独占；轻负载下会与 VM 分享 GPU/CPU。
- 显示输出：SPICE 保持第一个 `<graphics>`；额外加 `<graphics type='egl-headless'>` 给 QEMU 提供
  host GL/Venus 上下文；`<video>` 改为 `virtio` + `accel3d=yes`（libvirt 选择 `virtio-vga-gl`）。
- Windows 侧驱动使用第三方实验项目 [fastchain/vgpu3d](https://github.com/fastchain/vgpu3d)，
  不是微软/Red Hat 正式签署的驱动，需要开启测试签名（Secure Boot 不强制）。

---

## 3. 本机已核验结果（2026-12-21）

宿主侧（未修改系统，只读检查 + 独立最小 QEMU 实验）：

| 检查项 | 结果 |
| --- | --- |
| QEMU 版本 | 10.2.1（QEMU 10.2.1-1ubuntu3.4） |
| `virtio-vga-gl` 属性 | 存在 `blob`、`hostmem`、`venus` |
| QEMU GL 模块 | `hw-display-virtio-vga-gl.so`、`hw-display-virtio-gpu-gl.so` 存在，链接 `libvirglrenderer.so.1` |
| virglrenderer | 1.2.0，`/usr/libexec/virgl_render_server` 存在 |
| 宿主 Vulkan | RADV RENOIR，API 1.4.354；支持 `VK_EXT_external_memory_dma_buf`、`VK_EXT_image_drm_format_modifier`、`VK_KHR_external_memory_fd` |
| 渲染节点 | `/dev/dri/renderD128`（ACL 允许 `gzx`，`libvirt-qemu` 当前**不在** render 组） |
| 独立 Venus 启动实验 | `qemu-system-x86_64 ... -display egl-headless,rendernode=/dev/dri/renderD128 -device virtio-vga-gl,blob=true,hostmem=512M,venus=true` 初始化成功，无 `failed to initialize venus renderer` |

当前 Windows guest 情况：

| 检查项 | 当前值 | 是否满足 vgpu3d |
| --- | --- | --- |
| Windows 版本 | **Windows 10 Pro for Workstations 22H2，Build 19045.2965** | ❌ vgpu3d 要求 **Windows 11 x64** |
| C: 剩余空间 | **约 288 MB** | ❌ 驱动包约 200 MB，安装和系统缓冲需要更多空间（建议至少 3–5 GB） |
| 现有显示适配器 | Red Hat QXL controller (`qxldod.sys`) | 需要换成 virtio-gpu（DriverStore 里已经有 `viogpudo.inf` 基础驱动） |
| Secure Boot | 未强制（`Confirm-SecureBootUEFI` 不可用/未启用） | ✅ 可开启 test signing |
| 宿主内存 | 14 GiB 总内存，VM 配置 12 GiB，swap 已占用较多 | ⚠ 若 `hostmem=4G`，建议把 VM 内存降到 8 GiB，或把 hostmem 降到 2G |

> 结论：**宿主 GPU 虚拟化能力已具备；真正安装驱动前必须先解决 guest 的 Windows 11 和磁盘空间问题。**

---

## 4. 宿主侧准备（需要 sudo，不改当前 VM）

在 WinFerry 仓库根目录：

```bash
# 先只读检查
bash scripts/gpu-virtualization-host-setup.sh --check

# 正式应用（需要 sudo；会重启 libvirtd）
sudo bash scripts/gpu-virtualization-host-setup.sh
```

脚本 `scripts/gpu-virtualization-host-setup.sh` 会幂等地做这些事：

1. 检查 QEMU `virtio-vga-gl` 的 `blob/hostmem/venus` 属性、`virgl_render_server`、GL 模块和宿主 Vulkan 扩展；
2. 找到 libvirt QEMU 用户（Ubuntu 是 `libvirt-qemu`），如果不在 `render` 组就 `usermod -aG render libvirt-qemu`；
3. 备份 `/etc/libvirt/qemu.conf` 为 `/etc/libvirt/qemu.conf.bak-winferry-venus`，设置：
   ```ini
   seccomp_sandbox = 0
   ```
   否则 QEMU 的 `-sandbox` 阻止 virglrenderer 启动 Venus render server，VM 日志会出现
   `failed to initialize venus renderer`；
4. Ubuntu AppArmor：在 `/etc/apparmor.d/local/abstractions/libvirt-qemu` 加入 `/dev/dri/renderD* rw,`
   并 reload AppArmor（不同发行版若使用 SELinux，需要额外的 `allow svirt_t self:process setpgid;` 规则）；
5. 重启 `libvirtd`（或 `virtqemud`）。

重启 libvirtd 后，**正在运行的 VM 不会被自动改变**；但新启动的 VM 才会使用新配置，且之后需要重新启动 VM 才能读取 render 组权限。

手动步骤等价的命令：

```bash
sudo cp -a /etc/libvirt/qemu.conf /etc/libvirt/qemu.conf.bak-winferry-venus
sudo sed -i -E 's|^[[:space:]]*#?[[:space:]]*seccomp_sandbox[[:space:]]*=.*|seccomp_sandbox = 0|' /etc/libvirt/qemu.conf
sudo usermod -aG render libvirt-qemu
printf '\n/dev/dri/renderD* rw,\n' | sudo tee -a /etc/apparmor.d/local/abstractions/libvirt-qemu
sudo systemctl reload apparmor
sudo systemctl restart libvirtd
```

---

## 5. 准备一个可用的 Windows guest（不在当前 Win10 VM 上直接试）

推荐二选一（都要先备份/确保磁盘空间）：

### 方案 A：新建/准备 Windows 11 x64 VM

- Windows 11 x64（vgpu3d 当前测试于 build 26100 / 26300，22H2 也可启动）；
- 至少 8 GiB 内存、足够磁盘空间（C: 建议 ≥ 20 GiB 可用），固件 UEFI、TPM 2.0（如需要安装 Win11）；
- 确认 `virtio-win` 驱动已安装基础 `viogpudo`（virtio-gpu DOD）驱动，能够在切换到 virtio-gpu 后启动；
- 如果想复用当前 `win10-phys` 的安装，**必须先做完整备份/快照**，再考虑原地升级到 Windows 11；当前 C: 只有几百 MB，且系统盘是通过 NBD 导出的物理分区，不建议无备份直接升级。

### 方案 B：先解决现有 VM 的磁盘/版本问题，再升级到 Windows 11

- 当前 guest 的 C: 盘几乎写满（总容量约 80 GB，已用约 80 GB，剩余约 288 MB），先清理或扩容；
- 检查当前 Windows 10 Pro for Workstations 是否可原地升级到 Windows 11（需要 TPM/安全启动或相应绕过、磁盘空间、重启风险）；
- 升级前用虚拟机备份流程保存原盘/ESP 和 NVRAM。

---

## 6. 修改 VM XML（只在 guest 准备好、VM 关机后执行）

先生成并校验候选 XML，**不要直接 define 正在运行的 VM**：

```bash
# 1. 备份当前 XML
virsh dumpxml win10-phys > /var/backups/win10-phys-pre-venus.xml 2>/dev/null || \
  virsh dumpxml win10-phys > ~/win10-phys-pre-venus.xml

# 2. 生成 Venus 配置（宿主 14GB 内存建议 --memory-gib 8；hostmem 可按需 2G/4G）
python3 scripts/gpu-virtualization-patch-domain.py \
  ~/win10-phys-pre-venus.xml /tmp/win10-phys-venus.xml \
  --hostmem 2G --memory-gib 8 --rendernode /dev/dri/renderD128

# 3. 校验
virt-xml-validate /tmp/win10-phys-venus.xml domain
```

脚本会修改：

- `<memoryBacking>`：确保 `<source type='memfd'/>` + `<access mode='shared'/>`（blob 资源必需）；
- `<video>`：`<model type='virtio' heads='1' primary='yes'><acceleration accel3d='yes'/></model>`；
- `<graphics>`：保留 SPICE 为第一个 graphics，追加：
  ```xml
  <graphics type='egl-headless'>
    <gl rendernode='/dev/dri/renderD128'/>
  </graphics>
  ```
- `<qemu:commandline>`：添加
  ```xml
  <qemu:arg value='-global'/><qemu:arg value='virtio-vga-gl.blob=true'/>
  <qemu:arg value='-global'/><qemu:arg value='virtio-vga-gl.hostmem=4G'/>
  <qemu:arg value='-global'/><qemu:arg value='virtio-vga-gl.venus=true'/>
  ```
  （按 `--hostmem` 实际值生成）
- `<features><smm state='on'/></features>`，并把 `enrolled-keys` 保持 `no`（测试签名需要 Secure Boot 不强制）。

**执行切换步骤（确认已完成 Windows 11 准备和备份后）：**

1. 在 Windows 内正常关机（不要用“重启”或 Fast Startup 假关机；先 `powercfg /hibernate off`）；
2. 按项目现有 `win10-p3-export` / NBD 流程停止 VM 和导出辅助域；
3. 定义候选 XML 并启动：
   ```bash
   sudo virsh define /tmp/win10-phys-venus.xml
   sudo virsh start win10-phys
   sudo tail -f /var/log/libvirt/qemu/win10-phys.log   # 确认没有 failed to initialize venus renderer
   ```
4. 如启动失败或显示异常，回滚 XML（见第 9 节）。

---

## 7. Windows 11 客户机内安装 vgpu3d

在 guest 内以**管理员 PowerShell** 执行（可参考 `scripts/gpu-virtualization-guest-prep.ps1`）：

```powershell
# 1. 确认系统版本（必须 Windows 11 x64）、C: 剩余空间充足
Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' | Select ProductName, CurrentBuild, UBR
Get-PSDrive C

# 2. 关闭休眠 / Fast Startup（驱动不支持从休眠恢复的旧 GPU 状态）
powercfg /hibernate off

# 3. 开启测试签名（Secure Boot 不能启用/强制）
bcdedit /set testsigning on

# 4. 从 https://github.com/fastchain/vgpu3d/releases 下载 vgpu3d 安装包
#    例如 vgpu3d-setup-1.0.26340.12530.exe（请按项目 release 页核对版本与 SHA-256）
```

- 把安装包复制进 guest（可通过 `hostshare` VirtIO-FS 或 QGA `guest-file-write` / 网络下载）；
- 右键“以管理员身份运行”安装包；安装过程会启用测试签名、安装本地签名证书、签名并安装驱动；
  如提示重启，按提示完整关机/重启（不要 Fast Startup）；
- 安装后检查：
  - 设备管理器 → 显示适配器：`vgpu VirtIO GPU 3D (WDDM)`，状态正常；
  - `dxdiag`：Direct3D 加速启用；
  - 运行 `vulkaninfo --summary`：`Virtio-GPU Venus (AMD Radeon Graphics (RADV RENOIR))`（或类似）；
  - QEMU 日志无 `failed to initialize venus renderer` / `vrend` 致命错误。

可选环境变量（来自 vgpu3d 文档，用于个别程序兼容性）：

- `WGPU_BACKEND=opengl`：wgpu/Vulkan 程序走 OpenGL(Zink)；
- `DXVK_LOG_LEVEL=info`：需要排查 D3D 应用时再开日志。

---

## 8. 已知限制与 WinFerry 注意事项

- **只支持 Windows 11 x64**；Windows 10 不在支持列表内，强行安装可能蓝屏或无法启动。
- **测试签名驱动**：Secure Boot 不能强制；会显示 Test Mode 水印。
- **不会给 CUDA**；只有 Vulkan/D3D9-12/OpenGL/OpenCL。
- **性能是半虚拟化**：D3D/GL → Vulkan → Venus → 宿主 RADV，有 CPU 翻译开销；轻负载可能 CPU-bound，
  大量桌面分辨率（4K）下 CPU 开销更高；不能期待原生直通帧率。
- **显示路径**：桌面帧经 guest framebuffer copy + egl-headless + SPICE 传给查看器；WinFerry 的 WGC
  窗口抓取是在 Windows 内部通过 DWM 抓取，理论上 DWM 使用 vgpu3d 合成后 WGC 仍可正常工作，
  但**本项目尚未在 vgpu3d 驱动上实测**，切换后需要回归：
  1. WGC 抓帧/实时缩放/弹出菜单；
  2. Keil/SolidWorks 等 3D/2D 应用；
  3. client.log 中 fps 和输入延迟。
- 第三方驱动安装/升级会重启显示适配器，使用 GPU 的程序可能退出；先保存工作。
- 不要在 guest 里同时安装 Microsoft 的“OpenCL, OpenGL and Vulkan Compatibility Pack”（与 vgpu3d 的 D3D12 驱动互相死锁）。

---

## 9. 回滚步骤

### Windows 侧
- 设置 → 应用 → 卸载 `vgpu3d`（或使用 release 包里的 `uninstall`/`tools/windows/vgpu3d-rollback.ps1`），
  移除 `CN=vgpu test signing` 证书和 `vgpu3d.inf` 驱动；
- `bcdedit /set testsigning off`，完整关机。

### VM/host 侧
```bash
# 恢复切换前 XML（假设备份在 ~/win10-phys-pre-venus.xml；先正常关机）
sudo virsh shutdown win10-phys   # 或按项目停止 VM/NBD 的流程
sudo virsh define ~/win10-phys-pre-venus.xml
sudo virsh start win10-phys
```

> 如果你的 libvirt 工作流里 `win10-phys` 的磁盘只是 NBD/临时定义，回滚请按项目原有 NBD/导出脚本流程操作；
> 核心是恢复原始 `<graphics>/<video>/<qemu:commandline>` XML，保留原磁盘和 NVRAM。

宿主侧回滚：
```bash
sudo cp -a /etc/libvirt/qemu.conf.bak-winferry-venus /etc/libvirt/qemu.conf
sudo sed -i '/# WinFerry GPU virtualization/,+1d' /etc/apparmor.d/local/abstractions/libvirt-qemu
sudo gpasswd -d libvirt-qemu render   # 可选
sudo systemctl reload apparmor
sudo systemctl restart libvirtd
```

---

## 10. 参考

- fastchain/vgpu3d：<https://github.com/fastchain/vgpu3d>（安装/限制/排错）
- 完整可复现实验记录（Framework 13 AMD + Windows 11）：<https://github.com/egorsann/3D-acceleration-on-the-Framework-13-Pro-AMD>
- 本项目脚本：
  - `scripts/gpu-virtualization-host-setup.sh`（宿主检查/配置，需 sudo）
  - `scripts/gpu-virtualization-patch-domain.py`（生成候选 libvirt XML，不自动 define）
  - `scripts/gpu-virtualization-guest-prep.ps1`（Windows 11 客户机准备检查/设置测试签名与休眠）
