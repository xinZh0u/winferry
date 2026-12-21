# Linux 原生程序（纯 C17 + GTK4）

这个目录是 WinFerry 当前 Linux 主线实现，包含一个公共核心静态库和两个可执行程序：

| 目录/产物 | 说明 |
| --- | --- |
| `core/` → `libwinferry-core.a` | JSON、工具函数、QGA、共享内存映射/环操作、配置 |
| `client/` → `winferry-client` | 独立的窗口转发客户端：显示 Windows 窗口、输入、输入法、弹出菜单、剪贴板、实时缩放 |
| `control/` → `winferry-control` | 统一的控制中心：应用 / USB 直通 / 设置三个页面 |

## 构建

```bash
# 在仓库根目录
scripts/build-linux.sh
```

如果系统没有安装 `libgtk-4-dev`（但已装 GTK4 运行时），先运行一次无 root 的本地 dev sysroot 脚本：

```bash
scripts/setup-gtk4-dev-local.sh
```

`scripts/linux-env.sh` 会自动优先使用系统 pkg-config，系统缺失时改用 `.deps/gtkdev`。

## 安装

```bash
scripts/install-linux.sh
```

安装到 `~/.local/bin/winferry-client`、`~/.local/bin/winferry-control`，并注册 `~/.local/share/applications/winferry-control.desktop`。

## 运行

```bash
winferry-control          # 统一控制中心（应用 / USB / 设置）
winferry-client --match notepad --domain win10-phys --windows-titlebar  # 单独调试转发客户端
```

控制中心在“窗口直通：开”时会自动启动/复用 `winferry-client`；同一时刻只应运行一个转发客户端实例。

English README: [../README.en.md](../README.en.md) · English manual: [../docs/MANUAL.en.md](../docs/MANUAL.en.md)

更详细的架构、协议、代码阅读和开发说明见 `docs/`：

- `docs/ARCHITECTURE.md`
- `docs/PROTOCOL.md`
- `docs/CODE-READING.md`
- `docs/DEVELOPMENT.md`
