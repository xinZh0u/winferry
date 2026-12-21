# WinFerry 项目文档导航

WinFerry（窗渡）把 Windows 10 KVM/QEMU 虚拟机里的应用窗口作为独立 Linux（GTK4）窗口透传出来。
本目录是项目的 Markdown 文档集合，建议按下面的顺序阅读。

## 1. 新手入门

| 文档 | 内容 |
| --- | --- |
| [../README.md](../README.md) | 项目总览、核心特性、目录结构、最短构建与运行步骤 |
| [ARCHITECTURE.md](ARCHITECTURE.md) | 当前完整架构：Linux 控制中心、转发客户端、Windows 代理、共享内存、QGA、USB、剪贴板、弹出菜单、输入法 |
| [DEVELOPMENT.md](DEVELOPMENT.md) | 开发环境、依赖安装（含无 root 的本地 GTK4 dev sysroot）、构建、安装、运行、调试、编码规范与扩展指南 |

## 2. 深入代码

| 文档 | 内容 |
| --- | --- |
| [CODE-READING.md](CODE-READING.md) | 详细通俗的代码阅读文档：按模块和调用链讲解每个文件、关键函数、数据结构和阅读顺序 |
| [PROTOCOL.md](PROTOCOL.md) | 共享内存协议：AWE 缓冲区、控制块字段偏移、事件/命令/输入/帧/数据环、剪贴板槽、PFN 映射与 helper 通信 |
| [GPU-VIRTUALIZATION.md](GPU-VIRTUALIZATION.md) | GPU 虚拟化：为什么本机不能 VFIO 直通、virtio-gpu Venus + vgpu3d 共享核显方案、宿主/VM/客户机准备、回滚 |

## 3. 模块速查

- `linux/core/`：纯 C 核心库（JSON、工具函数、QGA、共享内存、配置）。
- `linux/client/`：`winferry-client`，GTK4 窗口转发客户端。
- `linux/control/`：`winferry-control`，统一的 GTK4 控制中心（应用 / USB 直通 / 设置）。
- `agent-win/src/winferry_agent.cpp`：Windows 端代理，项目中唯一的 C++20 模块。
- `protocol/winferry_protocol.h`：C/C++ 共用协议头。
- `helper/winferry-shm-helper.c`：root 系统服务，向客户端转交 QEMU guest RAM memfd。
- `scripts/`：Linux 构建、安装、本地开发依赖脚本，以及 guest 代理重启脚本。

## 4. 历史阶段记录（保留作参考）

这些文档记录了项目从 spike 到原型阶段的过程，部分命令和目录（如旧 Qt 工具、Python `phase1_demo.py`）已经过时，仅供了解背景：

- [PLAN.md](PLAN.md)：早期总体计划。
- [PLAN-v0.3-all-in-one.md](PLAN-v0.3-all-in-one.md)：早期一体化方案规划。
- [PHASE0-STATUS.md](PHASE0-STATUS.md)：Phase 0 技术验证（WGC、AWE、输入等）。
- [PHASE1-STATUS.md](PHASE1-STATUS.md)：Phase 1 垂直切片和交互细节迭代记录（缩放、弹出菜单、剪贴板、标题栏等）。

## 5. 当前主线状态

Linux 侧已经切换为 **纯 C17 + GTK4/GLib/GIO**：

- `winferry-control`：一个统一 UI 程序，包含“应用 / USB 直通 / 设置”三个页面。
- `winferry-client`：独立的窗口转发程序，负责显示 Windows 窗口、输入/输入法、弹出菜单、剪贴板与实时缩放。
- Windows 端代理 `winferry-agent` 保留 **C++20**，是项目中唯一的 C++ 模块。
- 旧 Qt 工具已移除；旧 Python 原型（`host/`、`run_demo.sh`）仅作为历史行为参考保留，不再是主线入口。
