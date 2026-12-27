# WinFerry 代码阅读文档（详细通俗版）

这份文档面向第一次接触 WinFerry 源码、或者想修改某个功能的开发者。目标不是逐行翻译代码，而是告诉你：

- 每个文件负责什么；
- 关键数据结构长什么样、为什么这样设计；
- 一个功能从入口到落地的完整调用链；
- 阅读和调试时应该先看哪里、常见坑是什么。

建议先读 [ARCHITECTURE.md](ARCHITECTURE.md) 和 [PROTOCOL.md](PROTOCOL.md)，再按本文顺序读源码。

---

## 1. 先建立三句话的全局印象

1. **Windows 代理写共享内存，Linux 客户端读共享内存**：画面、窗口事件、输入、命令、剪贴板全部通过 `protocol/winferry_protocol.h` 描述的固定布局交换。
2. **Linux 有两个可执行程序**：
   - `winferry-control`：一个 GTK4 控制中心，页面有“应用 / USB 直通 / 设置”；
   - `winferry-client`：独立的窗口转发器，把 Windows 窗口显示成 GTK4 窗口，把键鼠/输入法/剪贴板送回 Windows。
3. **Windows 只有一个 C++ 模块**：`agent-win/src/winferry_agent.cpp`，负责 WGC 抓帧、窗口跟踪、`SendInput`、Windows 剪贴板。

---

## 2. 推荐阅读顺序

### 路线 A：先跑起来再读（推荐）

1. [../README.md](../README.md) 的构建与运行章节。
2. `linux/CMakeLists.txt`：看两个可执行文件和 `winferry-core` 都包含哪些源文件。
3. `protocol/winferry_protocol.h`：先认清楚结构体字段。
4. `linux/core/`：公共基础，每个文件都不长。
5. `linux/control/main.c` → `apps.c` → `usb.c`：控制中心逻辑直观。
6. `linux/client/main.c` → `poll.c` → `window.c` → `resize.c` → `popup.c`：客户端是核心。
7. 最后按需翻 `agent-win/src/winferry_agent.cpp`。

### 路线 B：只想理解窗口转发

1. `docs/ARCHITECTURE.md` 的“窗口帧路径 / 输入路径 / 实时缩放架构”。
2. `linux/client/main.c` 的 `connect_agent()`、`on_activate()`。
3. `linux/client/poll.c` 的 `wf_poll_tick()`、`wf_on_frame()`。
4. `linux/client/window.c` 的 `wf_ensure_window()`、输入回调和 IME 回调。
5. `linux/client/resize.c`。
6. `agent-win/src/winferry_agent.cpp` 的线程入口和 `case WF_CMD_WINDOW_SET_RECT`。

---

## 3. 根目录与构建入口

```text
linux/CMakeLists.txt
```

- `winferry-core`（静态库）：`core/*.c`，所有不依赖具体 UI 窗口的代码。
- `winferry-client`：`client/*.c` + `winferry-core` + GTK4 + `libm`。
- `winferry-control`：`control/*.c` + `winferry-core` + GTK4 + `libm`。
- 链接库都是 `PkgConfig::GTK4`；GTK4 的 pkg-config 已经把 GLib/GObject/GIO 的编译和链接参数带上了。

`scripts/linux-env.sh` 的逻辑：如果系统找不到 `gtk4.pc`，就把 `.deps/gtkdev` 当作 `PKG_CONFIG_SYSROOT_DIR`，这样头文件和 `.pc` 指向本地解压的 dev 包。`scripts/build-linux.sh` 先 source 它，再用 CMake + Ninja 构建。

---

## 4. 公共核心库 `linux/core/`

### 4.1 `wf_json.[ch]`：极简 JSON 解析与转义

**为什么需要它**：QGA 返回的是 JSON，`guest-exec` 的 stdout 里的软件列表和启动结果也是 base64 编码的 JSON。项目不想引入 json-glib 依赖，所以写了 300 行左右的小解析器。

**数据结构**（`wf_json.h`）：

```c
typedef struct WfJson {
    WfJsonType type;       // NULL / BOOL / NUMBER / STRING / ARRAY / OBJECT
    union {
        gboolean b;
        double num;
        char *str;
        GPtrArray *arr;    // 元素是 WfJson*
        GHashTable *obj;   // key 是 char*，value 是 WfJson*
    } u;
} WfJson;
```

**关键函数**：

- `wf_json_parse(text, len, &error)`：递归下降解析。`\uXXXX` 支持代理对并转 UTF-8；错误时给偏移量。
- `wf_json_free(node)`：递归释放整棵树。
- `wf_json_obj_get()` / `wf_json_array_len()` / `wf_json_array_get()` / `wf_json_string()` / `wf_json_int()` / `wf_json_bool()`：安全访问，类型不匹配返回 `NULL` 或默认值。
- `wf_json_get_string/int/bool(obj, key, fallback)`：对象字段快捷读取。
- `wf_json_quote(s)`：把任意 C 字符串转成合法 JSON 字符串字面量（带引号、转义控制字符）。控制中心构造 USB 规则 JSON 时用它。

**阅读提示**：`parse_value()` 是总入口，按首字符分派到对象/数组/字符串/true/false/null/数字。`parse_object()` 里的 key 和 value 都放在 `GHashTable` 中，重复 key 后者覆盖前者（`g_hash_table_replace`）。

### 4.2 `wf_util.[ch]`：日志、子进程、文件、PID

这些函数很多文件都会用：

| 函数 | 作用 |
| --- | --- |
| `wf_log_init(tag)` / `wf_log(...)` | 给 Linux 原生程序输出带时间戳的 stderr 日志（客户端另有自己的 `wf_client_log`） |
| `wf_run_command(argv, timeout_ms)` | 不经过 shell 运行程序，同时捕获 stdout/stderr，带超时。返回 `WfCmdResult{ok, timeout, exit_code, out, err}` |
| `wf_cmd_result_error_text(r)` | 从结果里提取一行可读错误 |
| `wf_home_subpath(rel)` | 拼接 `$HOME/rel` |
| `wf_write_file_atomic(path, data, len)` | 先写临时文件再 `rename`，避免匹配词/配置写一半 |
| `wf_pid_alive(pid)` | `kill(pid, 0)` 判断进程存在 |
| `wf_proc_cmdline(pid)` | 读 `/proc/<pid>/cmdline`，把 NUL 换成空格 |
| `wf_read_pid_file` / `wf_write_pid_file` | 读写 `client.pid` |
| `wf_spawn_detached_bash(script, cwd, &pid)` | 双重 fork + `setsid` + `/bin/bash -c script`，返回孙进程 PID，避免控制中心退出时子进程收 SIGHUP 或留下僵尸 |

**`wf_run_command` 的实现要点**：

- `fork()` 后子进程 `setpgid(0,0)`，重定向 stdin 到 `/dev/null`，stdout/stderr 到两个 pipe 的写端，然后 `execvp()`。
- 父进程把两个读端设为非阻塞，`poll()` + `read()` 循环收集输出，同时 `waitpid(pid, &status, WNOHANG)` 非阻塞回收。
- 超过 `timeout_ms` 就 `kill(-pid, SIGKILL)` 杀掉整个进程组并设置 `timeout=TRUE`。
- **注意**：不要在调用 `wf_run_command` 的进程里设置 `SIGCHLD=SIG_IGN`，否则内核自动回收子进程，`waitpid` 永远等不到，循环会拖到超时（这是开发过程中实际踩过的坑，已在 `control/main.c` 移除该设置）。

### 4.3 `wf_qga.[ch]`：与 QEMU Guest Agent 通信

所有 QGA 交互都通过 `virsh qemu-agent-command <domain> <json>` 完成，避免直接管理 QMP socket。

- `wf_utf16le_base64(utf8)`：PowerShell 的 `-EncodedCommand` 要求 UTF-16LE 字节再 base64。用 `g_utf8_to_utf16` 得到 `gunichar2*`，逐 2 字节小端写入，再 `g_base64_encode`。
- `wf_qga_call(domain, request_json, &error)`：
  - 运行 `virsh qemu-agent-command`；
  - 解析返回 JSON 根对象；
  - 如果出现 `error` 字段，取出 `desc` 作为错误；
  - 成功则把 `return` 子树摘下来返回给调用者（`g_hash_table_steal`）。
- `clean_ps_stderr()`：如果 stderr 是 `#< CLIXML`，只抽取 `<S S="Error">...</S>` 里的真实错误文本并反转义（`_x000D_`、`_x000A_`、XML 实体）；只有进度噪声时返回空，失败时退化为 `PowerShell exit code N`。`wf_text_to_utf8()` 对非 UTF-8 的 Windows 控制台输出尝试 GB18030 → UTF-8 转换。
- `wf_qga_exec_powershell(domain, ps_script, &out, &err, timeout_ms)`：
  1. 构造 `guest-exec` 请求，运行 `powershell.exe -NoProfile -ExecutionPolicy Bypass -EncodedCommand <b64>`，`capture-output=true`；
  2. 拿到 guest 内进程 PID，循环发 `guest-exec-status`，每 150ms 一次；
  3. `exited=true` 后，把 `out-data`/`err-data` base64 解码成文本返回；`exitcode != 0` 视为失败。
- `wf_qga_read_guest_file(domain, guest_path, &data, &len, &error)`：
  - `guest-file-open`（mode `r`）→ 循环 `guest-file-read` 每次 65536 字节拼到 `GByteArray` → `guest-file-close`；
  - 客户端读取 `C:\Windows\Temp\winferry-shm.txt`（PFN 表）用它。

**调用者**：

- 客户端 `connect_agent()` 读取 PFN 文件；
- 控制中心 `apps.c` 列软件、启动快捷方式；
- 脚本 `restart-guest-agent.sh` 类似思路（用 `exec` 不发回包）。

### 4.4 `wf_shm.[ch]`：共享内存客户端核心

这是整个项目最“底层”的模块，理解了它，协议就通了一半。

#### 4.4.1 连接辅助

- `wf_find_qemu_pid(guest)`：遍历 `/proc/<pid>`，要求 `comm` 以 `qemu-system-x86` 开头，读 `cmdline` 把 NUL 换空格后查找 `guest=<guest>`。返回 PID。
- `wf_request_memfd(qemu_pid, socket_path, &fd, &size, &error)`：
  - 连接 Unix socket（默认 `/run/winferry/shm-helper.sock`）；
  - 发送 `GET <pid>\n`；
  - `recvmsg` 接收 8 字节大小 + `SCM_RIGHTS` 里的一个 fd；
  - 如果只收到 4 字节且没有 fd，那是 helper 返回的 errno，转成错误文本。

#### 4.4.2 PFN 表

Windows AWE 缓冲区是 16384 个 4 KiB 物理页。代理把每页的物理页号（PFN）写成文本：

```text
magic=WFBUF001 version=3 buffer_id=1 pages=16384 ...
0 0x1a
1 0x2b
...
```

- `wf_load_pfn_file(path, ...)` 读本地文件；
- `wf_load_pfn_qga(domain, guest_path, ...)` 用 QGA 读 guest 里的文件；
- 两者最终都走 `parse_pfn_text()`，校验 `declared_pages == WF_AWE_TOTAL_PAGES` 且页面数完整。

#### 4.4.3 `WfGuestMem` 与地址翻译

```c
typedef struct {
    int fd;
    uint64_t size;
    uint8_t *mm;          // mmap 的 QEMU guest RAM
    uint64_t *page_off;   // 第 i 个 AWE 页的 PFN -> memfd 偏移
    uint32_t npages;
    ...
} WfGuestMem;
```

- QEMU 是 q35 机器，guest RAM 12 GiB：0–2 GiB 在 4 GiB PCI 洞以下，10 GiB 在 4 GiB 以上。
- `guest_phys_to_off(phys)` 做映射：
  - `phys < 2 GiB` → `phys`
  - `phys >= 4 GiB` → `phys - 4 GiB + 2 GiB`
  - 落在 2–4 GiB 之间的 PCI MMIO 洞返回失败。
- `wf_guest_mem_open()` 计算每个 AWE 页的 `page_off[i] = guest_phys_to_off(pfn[i] * 4096)`。

读写函数：

- `wf_guest_mem_read(gm, off, dst, len)` / `wf_guest_mem_write(...)`：`off` 是 AWE 缓冲区内偏移（不是 guest 物理地址）。每次按 4 KiB 页边界切分，跨页时依次从 `mm + page_off[page_index] + in_page` 拷贝。这保证协议里的结构体、环数据可以像线性内存一样访问，即使底层页在物理上不连续。
- 控制块操作：`wf_ctl_u64/set_u64/u32/set_u32(gm, offset)` 用 `page_off[0] + offset` 直接读写，因为控制块永远在 AWE 第 0 页。
- `wf_guest_mem_control_alive()`：检查魔数 `WFCTL001`、`agent_pid` 非零、250ms 内 `heartbeat_ms` 有变化。**为什么要心跳？** 虚拟机重启或代理崩溃后，旧 PFN 文件仍可能存在，映射到的页已经是垃圾数据；心跳能确认现在这块缓冲区确实属于活着的代理。

#### 4.4.4 环操作

- `wf_push_cmd(gm, type, window_id, a,b,c,d)`：
  - 读 `cmd_head`/`cmd_tail`，满（差值 ≥ 256）返回 FALSE；
  - 构造 `WfCommand`，写到 `WF_CMD_OFF + (head % 256) * 64`；
  - `cmd_head = head + 1`。
- `wf_push_input(gm, const WfInputEvent*)` 类似，槽大小 48，容量 1024。
- 方便函数：`wf_push_input_key / mouse_move / mouse_button / mouse_wheel / focus / text`。
  - 键盘特殊键：`wf_push_input_key` 只产生一个 key 事件；上层 `send_key_press_pair` 会先发按下再发抬起，修饰键则单独按下/抬起。
  - 文本输入 `wf_push_input_text`：把 UTF-8 转 UTF-16，每 16 个 UTF-16 码元（32 字节）一个事件。注意 `WfInputEvent` 的前 16 字节是头部（type/flags/window_id），后 32 字节（`a,b,c,d` 加 `pad[4]`）正好放 16 个 UTF-16LE 码元，所以 C 代码用 `memcpy((uint8_t*)&ev + 16, raw, 32)` 写入。
- `wf_read_data_ring(gm, ring_off, dst, len)`：帧数据环支持回绕，跨末尾时分两段读。

### 4.5 `wf_config.[ch]`：统一配置与旧配置迁移

当前统一配置文件是 `~/.config/WinFerry/winferry.conf`（GKeyFile/INI）：

```ini
[general]
domain=win10-phys
repoDir=/home/gzx/Project/winferry

[launch]
useWinferry=true
windowsTitlebar=true
minimizeOnLaunch=false

[usb]
autoRules=<base64 JSON>
```

- `wf_settings_defaults()` 设置默认值。
- `wf_settings_load(&settings)`：
  - 如果新配置存在，读取 `[general]` 和 `[launch]`；
  - 如果新配置不存在，用 `legacy_ini_get()` 从旧 `~/.config/WinFerry/winferry-appcenter.conf` 读 `domain/repoDir/useWinferry/windowsTitlebar/minimizeOnLaunch`（旧 QSettings 文件有 `[%General]` 这类分组，`legacy_ini_get` 兼容处理）。
- `wf_settings_save()`：写回三组设置；保留文件里已有其他键（如 `[usb] autoRules`），不会冲掉 USB 规则。
- `wf_match_file_path()`：返回 `~/.config/winferry-appcenter/match_terms.txt`（保持和旧配置路径兼容，用户已有匹配词自动沿用）。
- `wf_client_pid_path()` / `wf_client_log_path()`：`~/.local/state/winferry-appcenter/client.pid`、`client.log`。
- `wf_legacy_usb_rules_base64()`：从旧 Qt USB 工具配置 `winferry-usbhost-gui.conf` 的 `[usbhost] autoRules=` 读取 base64 规则，供 USB 页面首次迁移。

---

## 5. 控制中心 `linux/control/`

### 5.1 `control.h`：全局状态视图

`Control` 结构体把三个页面需要共享的东西放在一起：

- 通用：`GtkApplication *gtk_app`、`GtkWindow *window`、`WfSettings settings`、`notebook`、`log_view/log_buffer`、`status_label`。
- 应用页：`apps`（全部 `AppInfo*`）、`selected_app`、搜索框、列表、计数标签、刷新/启动按钮、`busy`。
- 设置页：`set_domain/set_repo/set_use_winferry/set_titlebar/set_forward_all/set_minimize`。
- USB 页：`usb_domain`、`usb_list`、`usb_status`、`usb_rows`、`usb_rules`、`usb_prev_bindings`、`usb_attempted`、`usb_signature`、`usb_updating/usb_busy`、`usb_timer`。

`Control` 定义里没有隐藏的 C++ 成员，全是 C 指针和布尔值，阅读时可以直接在 `main.c` 的 `on_activate()` 里看到它们在哪里初始化。

### 5.2 `main.c`：主窗口、设置、动作、客户端管理

#### 主窗口构建 `on_activate()`

1. 保存 `gtk_app`，`wf_settings_load(&c->settings)`；若命令行带 `--domain` 覆盖；立即 `wf_settings_save()`（确保迁移后的设置落盘，不会因为 USB 页面先写 `[usb]` 而丢掉 `[launch]`）。
2. 注册 `GSimpleAction`：
   - `app.refresh` → 刷新软件列表；
   - `app.restart-client` / `app.stop-client`；
   - `app.settings` → 切到“设置”页；
   - `app.quit`。
3. 建 `GtkApplicationWindow`（默认 1120×720），`GtkHeaderBar` 右侧 `GtkMenuButton` 挂菜单。
4. `GtkNotebook` 三个页签：“应用”/“USB 直通”/“设置”。
5. 底部共享状态栏 `status_label` 和只读 `GtkTextView` 日志区 `log_view`（`log_buffer` 保存文本）。`control_append_log()` 追加带 `[HH:MM:SS]` 的日志并滚动到底部，同时输出到 stderr 方便终端调试。
6. `gtk_window_present()` 后，180ms 定时触发 `control_apps_refresh()`（避免启动时窗口尚未显示就被 QGA 阻塞）。

**注意**：`control_append_log()` 在 `log_buffer` 还没创建时的调用做了空指针保护，只输出到 stderr。

#### 转发客户端生命周期

这几个函数都在 `main.c`：

- `control_is_managed_client_running(c, &cmdline)`：
  - 读 `client.pid`，`wf_pid_alive(pid)`；
  - 读 `/proc/<pid>/cmdline`，必须包含 `winferry-client`；
  - 可选返回命令行，用来判断是否带 `--windows-titlebar`。
- `control_stop_managed_client(c)`：校验 cmdline 后 `SIGTERM`，最多等 1 秒，还活着就 `SIGKILL`，删除 pid 文件并写日志。
- `control_ensure_client_running(c)`：
  - 如果 `settings.use_winferry` 为假直接成功；
  - 如果已有客户端且标题栏模式一致，直接返回 TRUE；
  - 否则先停旧的；
  - `find_client_binary()` 按顺序找：当前可执行文件同目录（安装到 `~/.local/bin` 时最方便）、`repoDir/linux/build/client/winferry-client`、`repoDir/linux/build/winferry-client`、`repoDir/build/winferry-client`、`~/.local/bin/winferry-client`、`PATH`；
  - 用 `wf_spawn_detached_bash()` 启动一段 bash：设置 `GDK_BACKEND`（默认 `wayland`，若已是 `x11` 保持）、Wayland 时设置 `WAYLAND_DISPLAY/XDG_RUNTIME_DIR` 并 `unset DISPLAY`、`GTK_IM_MODULE` 默认 `ibus`、尽量补 `IBUS_ADDRESS`，然后 `exec winferry-client --match-file ... --domain ... [--windows-titlebar] [--forward-all] >> client.log 2>&1`；`--forward-all` 对应设置页的“直接转发所有 Windows 窗口”，客户端会忽略匹配关键字转发所有符合条件的普通顶层窗口；
  - 把孙进程 PID 写入 `client.pid`，记日志。
- `control_set_forwarding(c, enabled)`：主界面“窗口直通：开/关”切换回调。更新设置并保存、刷新提示文字；开启时确保客户端运行，关闭时停止客户端。

#### 设置页 `settings_page_new()` / `on_settings_save()`

- 四个输入项直接对应 `WfSettings`。
- 保存时比较旧值：
  - 从开变关 → 停客户端；
  - 从关变开，或标题栏/项目目录/虚拟机名变化且客户端正在运行 → 重启客户端；
  - 虚拟机名变化 → 同步 USB 页的虚拟机输入框、刷新 USB、刷新软件列表。

### 5.3 `apps.c`：应用中心页面

#### 数据结构

```c
typedef struct {
    char *name;         // 快捷方式显示名
    char *lnk;          // .lnk 完整路径
    char *target;       // 目标 exe/bat/...
    char *args;         // 参数
    char *workdir;      // 工作目录
    char *description;  // 描述
    char *folder;       // 开始菜单下的分类目录
} AppInfo;
```

#### 读取 Windows 软件列表 `fetch_windows_apps()`

- 直接使用 `scripts_generated.h` 里的 `WF_PS_LIST_APPS`（由旧 Qt 工具验证过的 PowerShell 脚本生成）。脚本在 Windows 中用 `WScript.Shell` 遍历 `ProgramData` 和 `APPDATA` 下的 `Microsoft\Windows\Start Menu\Programs\*.lnk`，通过 `ConvertTo-Json` 生成数组并以 base64 输出。
- `wf_qga_exec_powershell()` 拿到 base64 文本 → `g_base64_decode` → `wf_json_parse`。
- 过滤规则：非空 name/lnk/target，且 target 扩展名必须在 `{exe, com, bat, cmd, msc, cpl}`。
- 用 `g_ptr_array_sort(apps, cmp_apps)` 按名称排序（locale-aware `g_utf8_collate`）。

#### 页面与筛选

`control_apps_page_new(c)` 创建：

- 顶部 `GtkSearchEntry`（`changed` → `rebuild_app_list`）；
- `GtkCheckButton` “窗口直通：开/关”（`toggled` → `control_set_forwarding`）；
- “刷新列表”按钮（`clicked` → `control_apps_refresh`）；
- 计数 `app_count_label` 和提示 `app_hint_label`；
- 列表表头网格；
- `GtkListBox app_list`，每行是一个 `GtkGrid`（4 列：名称、命令、分类、快捷方式），行上通过 `g_object_set_data(row, "app", a)` 绑定 `AppInfo*`；
- 单行选中信号 `row-selected` 更新 `c->selected_app`；
- 激活/双击信号 `row-activated` 调 `launch_selected`；
- 底部“启动选中软件”按钮。

`rebuild_app_list()` 每次搜索变化都清空并重建所有匹配行；`app_matches_filter` 把 `name/target/folder/description/lnk` 拼起来转小写后做 `strstr`。

#### 启动软件 `launch_windows_shortcut()` / `launch_selected()`

- `WF_PS_LAUNCH_INNER` 是一个在**交互式管理员会话**里运行的 PowerShell 脚本：记录启动前的 `GetForegroundWindow()`，`Start-Process` 快捷方式后每 200ms 轮询一次前台窗口（最多 60 次 ≈ 12 秒）；发现前台窗口变化就用轻量 P/Invoke 读取标题、类名、PID，找不到就退回当前前台窗口。结果 base64 编码 JSON 写到 `C:\Windows\Temp\winferry-launch-result.txt`。不再每轮调用昂贵的 `Get-Process` 全量枚举，避免慢机器上拖到几十秒。
- 为什么需要两层脚本？QGA 本身运行在 Session 0（SYSTEM 服务会话），直接 `Start-Process` 出来的 GUI 在 Session 0 不可见。所以 `WF_PS_LAUNCH_OUTER` 用 `Register-ScheduledTask -LogonType Interactive -RunLevel Highest` 注册临时任务 `WinFerryAppLaunch`，启动任务后轮询结果文件（最多约 16 秒），失败时快速返回；脚本最后总是 `exit 0`。新窗口出现较慢或找不到可识别的新窗口时不会误报“启动失败”，只是拿不到标题，匹配词仍包含软件名和 exe 名。
- `WF_PS_LAUNCH_OUTER` 用 `try/catch` 包住 `Register-ScheduledTask`（`-ErrorAction Stop`）与 `Start-ScheduledTask`：如果注册失败（例如 guest 的 C: 盘空间不足），立即往 stdout 写 `ERR:<原因>` 并 `exit 0`；C 侧 `launch_windows_shortcut()` 识别 `ERR:` 前缀后立刻以干净错误返回，不再等到超时。成功后等待最多约 16 秒结果文件后注销任务。
- 两个启动脚本和列表脚本都设置 `$ProgressPreference='SilentlyContinue'`：Windows PowerShell 在 stderr 被重定向时会把进度记录序列化成 CLIXML，关闭进度可避免把 XML 噪声误当成错误。内层最多约 12 秒；外层等待约 16 秒；C 侧超时 28 秒。
- `launch_windows_shortcut()` 把 app 的 `.lnk` 路径 base64 填进 inner 的 `%1`，把 inner 再 UTF-16LE base64 填进 outer 的 `%1`，执行 outer，解析结果里的 `title`。
- `launch_selected()`：
  1. 生成匹配关键字：软件名、去掉扩展名的 exe 名、新窗口标题，调 `add_match_terms()` 追加到 `match_terms.txt`（去重、转小写、长度≥2）。
  2. 若 `use_winferry` 为真，调 `control_ensure_client_running()`；否则只记录“仅在 Windows 内启动”。
  3. 若设置了 `minimize_on_launch`，最小化控制中心窗口。
- 匹配文件为什么能生效？客户端每 400ms 重载 `--match-file`，发现关键字变化后发 `WF_CMD_HELLO`，代理重新发所有窗口快照，新关键字就能匹配到已经存在的窗口或刚启动的窗口。

### 5.4 `usb.c`：USB 直通页面

#### 三类核心结构

```c
typedef struct { char *sysname; int bus, dev; char *vid,*pid,*manufacturer,*product,*serial; } UsbDevice;
typedef struct { char *vid,*pid,*bus,*dev,*port; } HostdevInfo;
typedef struct { gboolean present; UsbDevice dev; AutoRule rule; } UsbRow;
```

- `UsbDevice`：宿主 `/sys/bus/usb/devices` 里真实存在的设备；
- `HostdevInfo`：从 `virsh dumpxml` 解析出来的 live USB hostdev（含 guest 端口 `port`）；
- `UsbRow`：页面一行：`present=TRUE` 用 `dev`，`present=FALSE` 用 `rule`（未插入但保存了自动直通规则的设备）。

#### 身份键（关键设计）

- `device_key(vid,pid,bus,dev)` = `vid:pid:bus:dev`，标识“当前插在某个物理口上的设备”。
- `auto_rule_key(vid,pid,serial,product)`：序列号非空用 `vid:pid:s:serial`，否则用 `vid:pid:p:product`。**为什么不用 bus/dev？** 换一个 USB 口 bus/dev 就变了，规则会失效；序列号/产品名才稳定。
- `present_binding_key(d)` = `rule_key@bus/dev`，用来记住“这次插入已经尝试过自动直通”，用户手动取消“转发”后，只要设备没拔插，`usb_attempted` 里仍有这个绑定，就不会再次自动抢回。

#### 设备枚举 `list_host_usb_devices()`

- 打开 `/sys/bus/usb/devices`，跳过名字带 `:` 的接口目录；
- 读 `idVendor/idProduct` 并规范化成 4 位小写十六进制（`norm_hex_dup`）；
- 跳过 `bDeviceClass == 09` 的 hub；
- 读 `busnum/devnum`、`manufacturer/product/serial`；
- 按 bus、sysname、dev 排序。

#### 读取 live hostdev `list_live_usb_hostdevs()`

- 同步运行 `virsh dumpxml <domain>`（超时 8 秒）。
- 用 GLib 的 `GMarkupParser`（`xml_start`/`xml_end`）解析 XML，不依赖 libxml2：
  - 进入 `<hostdev type='usb'>` 时标记 `in_hostdev`；
  - `<source>` 内的 `<vendor id>`/`<product id>`/`<address bus device>` 收集 VID/PID/bus/dev；
  - `<address type='usb' port='...'>` 收集 guest 端口。
- 注意：旧的 `hostdev` 条目如果宿主 bus/dev 已经不存在，仍会占用 guest USB 端口，所以后面要先清理。

#### 刷新流程 `control_usb_refresh(c, manual)`

这是 USB 页面最核心的函数，步骤和旧 Qt 工具完全一致：

1. 取页面上虚拟机名输入框（`entry_domain`），枚举宿主设备 `devices` 和 live hostdev `hostdevs`；读取 XML 失败就更新状态并返回。
2. **清理失效 hostdev**：构建当前存在的 `device_key` 集合；遍历 `hostdevs`，`hostdev_key` 不在集合里的就是失效项，生成 XML 调 `virsh detach-device --live`，记录日志，若清理成功重新拉一次 `hostdevs`。
3. **自动直通**：
   - 对每个当前设备算 `present_binding_key`，收集到 `present_bindings`；
   - 如果这个绑定不在上一次 `usb_prev_bindings` 中（说明刚插入）、规则命中（`has_auto_rule`）、且不在 `usb_attempted` 中，加入候选；
   - 把 `usb_attempted` 里设备已拔出的条目删掉（这样下次插入会重新尝试）；
   - 对候选标记已尝试；若设备尚未在已转发集合中，调 `attach_device(d, automatic=TRUE)`；如果有新转发，重新拉 `hostdevs`。
   - 用本次 `present_bindings` 替换 `usb_prev_bindings`。
4. 构建 `fwd` 哈希表：`hostdev_key -> HostdevInfo*`。
5. 构建行列表 `rows`：
   - 所有当前设备 → `present=TRUE`，把 `dev` 所有权移入 `UsbRow`（原 `devices` 里清空避免重复释放）；
   - 所有 `usb_rules` 中身份键不在当前设备里的 → `present=FALSE`，复制规则字段，这样未插入的规则也能显示/取消。
6. 计算签名 `usb_row_signature()`（包含设备属性、是否已转发、是否自动、guest 端口等）。非手动刷新且签名没变就直接更新状态文本返回，避免每 2 秒重建列表造成勾选框闪烁。
7. 签名变化或手动刷新时 `rebuild_usb_list()`：
   - 清空旧行释放旧 `UsbRow`；
   - 每行创建一个 `GtkBox`，依次放：
     - “转发” `GtkCheckButton`：present 时按是否 forwarded 设置 active，connect `toggled` → `on_forward_toggled`，并把 `UsbRow*` 存到按钮的 `"row"` data；未插入时设为 insensitive。
     - “自动直通” `GtkCheckButton`：active 取 `has_auto_rule`（未插入规则恒为 TRUE）；同样 connect `on_auto_toggled`。
     - 设备名、VID:PID、宿主路径、序列号、状态标签。
   - 重建期间 `c->usb_updating = TRUE`，回调直接返回，避免程序设置 active 时触发操作。
8. 更新状态栏“共 X 个 USB 设备，已转发 Y 个，自动直通规则 Z 条”；手动刷新写日志。

#### 勾选回调

- `on_forward_toggled()`：未插入设备直接恢复未选中；否则立即 `attach_device`/`detach_device`，然后 `control_usb_refresh(c, TRUE)`。
- `on_auto_toggled()`：
  - present + 勾选：`add_auto_rule()` 保存规则并写日志；再检查当前是否已转发，如果没有就 `attach_device(automatic=TRUE)`；
  - present + 取消：`remove_auto_rule_key(device_rule_key)` 删除规则；
  - 未插入 + 取消：`remove_auto_rule_key(auto_rule_key(&row->rule))` 删除规则。

#### 规则持久化

`[usb] autoRules` 是 base64 编码的 JSON 数组，对象字段 `vid,pid,serial,product,manufacturer`。`load_auto_rules()` 先读新配置；为空时再读旧 Qt 配置迁移；页面构建时无条件 `save_auto_rules()` 把迁移结果写入统一配置。`add_auto_rule/remove_auto_rule_key` 修改后立即保存。

#### 定时刷新

页面创建时：

- 250ms 后 `control_usb_refresh(c, TRUE)` 首次刷新；
- `g_timeout_add(2000, usb_timer_cb, c)` 每 2 秒自动刷新一次（只读刷新，签名不变就不重建 UI）。

---

## 6. 转发客户端 `linux/client/`

### 6.1 `wf_client.h`：核心状态

#### `App`

全局单例，保存：

- `WfGuestMem gm`：共享内存映射；
- `WfSettings settings`：配置；
- 匹配相关：`match`（单子串）、`match_file`、`match_terms`（`GArray`，每个元素 `char*` 小写词）、`match_file_mtime_ns`、`last_match_reload_us`；
- 所有窗口：`GHashTable *windows`（key 是 `guint64*` HWND，value `WinState*`）；
- 弹出窗口：`popups`、`pending_popups`、`popup_retries`；
- 对话框等待：`pending_dialogs`、`dialog_retries`；
- `failed`：捕获失败的窗口，避免重复创建；
- `active_wid`：当前获得焦点的窗口；
- 剪贴板：`host_clipboard`、`clip_seq`、`clip_text`、`last_clip_poll_us`；
- 统计：`last_stats_us`、`skipped_frames` 等。

窗口哈希表统一用 `g_int64_hash/g_int64_equal`，因为 key 是分配出来的 `guint64` 指针；`wf_map_get/put/remove_u64` 是薄封装（`wf_map_get` 把 `&key` 传给 `g_hash_table_lookup`，相等函数按值比较）。

#### `WinState`

每个被转发的 Windows 窗口对应一个 `WinState`，主要字段：

| 字段 | 含义 |
| --- | --- |
| `wid`, `ev` | HWND 和最近一次窗口事件（外框 `wx/wy/ww/wh`、客户区偏移 `cx/cy` 和大小 `cw/ch`、标题、类名、pid、caret、flags） |
| `window`, `picture`, `overlay`, `im` | GTK 窗口、`GtkPicture`、`GtkOverlay`、`GtkIMContext` |
| `texture`, `frames`, `bytes` | 当前贴图、已显示帧数、累计字节 |
| `cw, ch`, `frame_*`, `content_w/h` | 当前 guest 客户区尺寸、WGC 帧纹理/客户区偏移、可见完整窗口尺寸 |
| `im_ax/ay/ah` | 最近一次 caret 在 guest 客户区中的坐标与高度 |
| `req_active, req_cw/ch` | 在途 resize 目标（最多一个） |
| `pending_active, pending_cw/ch` | 最新待发 resize 目标（下一次确认后发送） |
| `initial_timeout, live_timeout, settle_timeout, stall_timeout, drag_timeout, restore_timeout` | 各个 GLib 定时器 source id |
| `initial_fit_done` | 初始映射完成 1:1 fit 后为真，之后才允许 live resize |
| `host_dragging` | 无边框模式下正在拖动边缘/标题栏 |
| `host_align_active/attempts` | 停止拖动后的有界像素对齐状态 |
| `guest_minimized/maximized` | guest 窗口状态 |
| `pressed_mask` | 当前按下的鼠标键（用于释放事件兜底） |

#### `Popup`

弹窗状态：所属 `owner`、`ev`、`popover`、`picture`、`texture`、是否 `shown`、缩放比例 `sx/sy`、弹窗客户区在 guest 屏幕的坐标 `popup_cx/cy`、owner 客户区坐标 `owner_cx/cy`、当前 host 尺寸、已按下的键掩码 `pressed_mask`、最后坐标 `last_x/y`。

### 6.2 `main.c`：启动、连接、CLI

#### CLI 参数

```text
--match SUBSTR            单个匹配子串
--match-file PATH         每行一个匹配子串，热重载
--forward-all             忽略匹配关键字，直接转发所有普通顶层窗口
--windows-titlebar        无边框，显示完整 Windows 窗口（包含 Windows 标题栏）
--domain NAME             虚拟机名 / QEMU 命令行 guest 标签（默认 win10-phys）
--pfn PATH                PFN 表文件（默认优先 QGA guest 文件，再本地 run/shm.txt）
--socket PATH             shm helper socket
--no-auto-restart        代理不响应时不自动通过 QGA 重启
```

`main()` 做几件事：

1. `wf_settings_load()` 读配置（主要用到默认配置/兼容旧配置，客户端自己按 CLI 决定标题栏模式）。
2. 解析参数，创建 `App` 和各哈希表（注意 `pending_popups/pending_dialogs` 的 value free 是 `g_free`，key 也是 `g_free`）。
3. `connect_agent(app)`；失败打印提示并退出。
4. `gtk_application_new("org.winferry.Client", G_APPLICATION_NON_UNIQUE)`，连接 `activate`，跑 `g_application_run`。

#### `connect_agent()` / `try_connect_once()`

- 最多 4 次尝试。
- 每次：
  1. `wf_find_qemu_pid(domain)`；
  2. `wf_request_memfd()`；
  3. 解析 PFN：未指定 `--pfn` 或指定默认路径时先试 QGA（`wf_load_pfn_qga`），失败再试本地文件（`wf_load_pfn_file`）；显式指定其他 `--pfn` 时只读文件；
  4. `wf_guest_mem_open()`；
  5. `wf_guest_mem_control_alive()` 成功则打印版本/页数/buffer_id/agent_pid 并返回 TRUE。
- 失败且 `!no_auto_restart` 且是第一次尝试：调用 `repoDir/scripts/restart-guest-agent.sh`（超时 10s），等 2 秒再试；否则睡 0.5 秒再试。
- 当前日志打印里 `control magic` 的版本/页数/buffer_id 字段在早期版本曾读错偏移，已按 `WfControl` 布局修正为 version@8、total_pages@16、buffer_id@20。

#### `on_activate()`

- `g_application_hold()`：客户端没有主窗口时也要保持应用运行，否则 GtkApplication 会退出。
- 安装 CSS（`WF_POPUP_CSS`）：让 `popover.winferry-menu` 及其 `contents`、`picture` 背景透明、无边框/阴影，并把 `border-radius` 设为 0（避免 Ubuntu/Adwaita 默认圆角裁切 Windows 弹出菜单，保持和 Windows 一样的直角）；同时把 `window.winferry-forward(.csd/.solid-csd)` 的 `box-shadow/border-radius/margin/padding/border` 全部清零（否则 Wayland 下 GTK/Yaru 的 CSD 阴影会预留顶部约 8px 的 margin，黑色窗口背景露出来就是 Windows 原生标题栏全屏时顶部的黑边），窗口背景黑色。
- 发 `WF_CMD_HELLO`，打印 `winferry-client ready (GTK backend=... display=...)`。
- `wf_clipboard_init(app)`：连接 `GdkClipboard::changed` 并读一次当前宿主剪贴板。
- 若 `--match-file` 则强制重载一次匹配词。
- `g_timeout_add(4, poll_tick_cb, app)` 启动主循环轮询。

### 6.3 `poll.c`：共享内存轮询与剪贴板

#### `wf_poll_tick(app)` 每次执行

1. **匹配文件热重载**（每 400ms）：`wf_reload_match_terms(app, FALSE)`。
   - 用 `stat()` 的 mtime（秒+纳秒）判断是否变化；
   - 读文件按行 `g_strstrip`、跳过空行/`#`、转小写、去重；
   - 与 `app->match_terms` 比较；变化时更新数组、打印 `match terms: [...]`、若已激活则发 `WF_CMD_HELLO`。
2. **剪贴板轮询**（每 80ms）：`wf_poll_clipboard(app)`。
3. **事件环**：读 `evt_head/evt_tail`，一次最多处理 32 条；每条按 `WF_EVT_OFF + (tail % 256) * 352` 读出完整 `WfEvent`（协议结构体本身就是 C 布局，直接 `wf_guest_mem_read`）；先推进 `evt_tail` 再 `handle_event()`。
4. **帧环**：
   - 读 `frame_head/frame_tail`，一次最多读 256 个 `WfFrameDesc`；
   - 计算每个窗口最后一次出现的索引（`is_latest[]`），旧帧只释放不拷贝；
   - 从 `dt % WF_DATA_SIZE` 开始，按序推进 `ring_off` 累加每帧 `data_len`；只给最新帧分配 buffer 并用 `wf_read_data_ring` 读出像素数据；
   - 推进 `frame_tail` 和 `data_tail = dt + total_len`（注意总长度包含被跳过的旧帧）；
   - 对每个最新帧调 `wf_on_frame(app, &descs[i], payload)`，释放 payload。
5. **统计**：每 2 秒打印 `STATUS windows=... skipped=...`，每个窗口的 fps/帧数/MB。

#### `handle_event(app, ev)`

- `flags & WF_EVTF_CAPTURE_FAIL`：把窗口加入 `failed`，`wf_remove_window(app, wid, TRUE)`，记 `capture failed`。
- `wf_is_popup_event(ev)` 为真（非 `#32770`，且类名是 `#32768`/`ComboLBox` 或有 `WF_EVTF_POPUP` 标志）：
  - ADD → `wf_ensure_popup`；
  - UPDATE → 已有 popup 更新 `p->ev`，否则缓存 pending 再 `wf_ensure_popup`；
  - REMOVE → `wf_remove_popup`。
- 普通窗口：
  - ADD → `wf_ensure_window`，再尝试从事件 caret 更新 IME anchor；
  - UPDATE → `wf_handle_window_update`，再更新 caret；
  - REMOVE → 清理 failed/pending dialog 记录后 `wf_remove_window(app, wid, TRUE)`。

#### `wf_on_frame(app, d, payload)`

1. 如果是 popup 帧，转给 `wf_on_popup_frame`。
2. 查找 `WinState`；读取纹理 `w=d->width, h=d->height`，无效则忽略。
3. 计算裁剪区域并先做边界校验（越界说明这是实时缩放中旧尺寸纹理/新描述符的短暂错配，直接跳过等下一帧）：
   - `--windows-titlebar`：直接使用 agent 按 DWM `DWMWA_EXTENDED_FRAME_BOUNDS` 规范裁剪后的完整可见帧（含 Windows 标题栏和 1px 窗口边框），不再依赖 alpha 包围盒；
   - 默认（Linux 原生标题栏）：裁剪 `(def_x, def_y, def_w, def_h)`，即保留 Windows 菜单栏和客户区、去掉 Windows 标题栏（不会残留 Windows 标题栏，同时菜单栏文字/按钮仍在 Linux 标题栏下方）。
4. 更新 `frame_w/h`；记录最新帧对应的显示区域 `frame_disp_x/y/w/h = tex_x + crop_x, tex_y + crop_y, out_w, out_h` 和客户区屏幕原点 `frame_client_ox/oy = tex_x + cx, tex_y + cy`，供弹出菜单和 IME 使用。
5. 逐行 `memcpy` 拼出连续的 `out_w*out_h*4` BGRA 字节数组，`g_bytes_new_take()` 接管内存，`gdk_memory_texture_new(..., GDK_MEMORY_B8G8R8A8, bytes, out_w*4)` 创建纹理；`g_clear_object(&st->texture)` 释放旧纹理，保存新纹理并 `gtk_picture_set_paintable()`。
6. 增量帧数/字节数；若处于 guest 最大化状态，调用 `wf_update_content_fit(st)` 按宽高比选择 `FILL/CONTAIN`。
7. **重要**：帧只提供像素，不用帧描述符改动 `WinState` 的逻辑几何；实时缩放时 WGC 纹理尺寸和描述符客户区矩形可能短暂错配/滞后，写回几何会污染尺寸确认并造成宿主窗口反向跳动。任何尺寸/位置/最大化变化都以 `WfEvent`（代理在 `SetWindowPos` 后立即推送的 `WINDOW_UPDATE` + watcher 事件）为准。

#### 剪贴板

- `wf_publish_host_clipboard(app, text)`：
  - 按字节上限 `WF_CLIP_SIZE` 截断，并向前回退到 UTF-8 字符边界，避免切断多字节字符；
  - 写 `WF_CLIP_OFF`、`WF_CTL_CLIP_LEN`、`WF_CTL_CLIP_SOURCE=2`，序号取 `max(当前控制块序号, 本地记录序号)+1` 并写回，更新 `app->clip_seq` 和 `app->clip_text`。
- `on_host_clipboard_changed` → `gdk_clipboard_read_text_async` → 回调里如果文本与 `clip_text` 不同则发布。这样自己 `gdk_clipboard_set_text` 引起的 `changed` 会被文本比较忽略。
- `poll_guest_clipboard(app)`：读控制块序号，与 `app->clip_seq` 不同则读取 source/len/文本；读取后再校验一次序号，防止读到一半被改写；只有 `source==1` 才处理；文本与 `clip_text` 不同则更新并 `gdk_clipboard_set_text`。非 UTF-8 文本用 `g_utf8_make_valid` 容错。

### 6.4 `window.c`：窗口、输入、输入法、拖动

#### 创建窗口 `wf_ensure_window(app, ev, retry)`

1. 已存在或已在 failed 集合直接返回。
2. 对话框特殊逻辑：
   - `cls == "#32770"` 视为对话框；
   - `dialog_parent_for()` 查找同一 pid 的非对话框窗口（优先 `active_wid`）；
   - 如果对话框不匹配过滤词且还找不到 owner，把它放进 `pending_dialogs` 并每 100ms 重试（最多 30 次），等 owner 出现后自动显示（因为有些对话框标题为空，单靠匹配词无法识别）；
   - 无过滤条件时小窗口（`cw<160 || ch<100`）不转发。
3. 分配 `WinState`，初始化尺寸/geometry 字段，创建 `GtkApplicationWindow`：
   - 加 CSS 类 `winferry-forward`；
   - 若有 owner 窗口则 `gtk_window_set_transient_for`；
   - `--windows-titlebar`：`gtk_window_set_decorated(FALSE)`，初始尺寸 = 客户区 + `max(0,cx)+1` / `max(0,cy)+1`；
   - 默认模式：初始尺寸 = 客户区宽度 × (客户区高度 + `menu_h`)；
   - 创建 `GtkPicture`（`can_shrink=TRUE`, `content_fit=FILL`, hexpand/vexpand, focusable）放进 `GtkOverlay` 再设为窗口 child。
4. 连接信号（都以 `st` 为 user_data）：
   - 窗口 `notify::default-width/height` → `on_default_size_notify` → `wf_on_window_configure(st)`；
   - 窗口 `notify::maximized` / `notify::fullscreened` → `on_host_state_notify`：宿主被合成器最大化/全屏而 guest 仍普通时调用 `wf_handle_host_maximized()` 发 `WF_CMD_WINDOW_MAXIMIZE` 让 Windows 窗口也进入最大化（Windows 顶栏按钮同步为“还原”）；反过来 guest 仍最大化、宿主已退出最大化/全屏时调用 `wf_handle_host_unmaximized()` 发 `WF_CMD_WINDOW_RESTORE` 并同步尺寸，避免 Windows 顶栏还显示“还原”图标而宿主画面被 `CONTAIN` 挤出巨大黑边；
   - `GdkSurface` 的 `notify::width` / `notify::height` → `on_surface_size_notify` → `wf_on_window_configure(st)`：Wayland 合成器把窗口拖到屏幕边缘/角落分屏或最大化时，`GtkWindow:default-width/height` 可能不变，但 surface 尺寸会变；借此触发实时重排，让 guest 窗口按宿主 Picture 尺寸逐像素调整（不是把旧纹理拉伸）；
   - `close-request` → `on_close_request`（通知 guest 关闭并停捕获，然后通过 idle 调度 `wf_remove_window(..., TRUE)`）；`wf_remove_window()` 先断开窗口/图片信号，再 `gtk_window_destroy()`（此时 `WinState` 和 `GtkIMContext` 仍有效，销毁期间触发的 focus-out/leave 不会 use-after-free），最后才释放 IMContext/纹理/状态。
   - `map` → `on_map_cb`（设置 IM client widget、抢焦点、应用 anchor、安排初始尺寸同步、如果 guest 已最大化则最大化窗口）。
5. 创建输入法：
   - `gtk_im_multicontext_new()`，`set_client_widget(pic)`，`set_use_preedit(TRUE)`；
   - `commit` → `im_commit_cb`：发送 `wf_app_send_text(app, wid, text)`；
   - `preedit-changed` → 仅日志；
   - `delete-surrounding` → 发最多 64 次 Backspace（0x08）并返回 TRUE。
6. 控制器：
   - `GtkEventControllerFocus`：enter 时记录 `active_wid`、`gtk_im_context_focus_in`、应用 anchor、发 `WF_INPUT_FOCUS`；leave 时清 active、`im reset/focus_out`。
   - `GtkEventControllerKey`（CAPTURE 阶段）：`key-pressed`/`key-released`。
   - `GtkEventControllerMotion` 挂在 picture：motion/enter/leave。
   - `GtkGestureClick` button 0：pressed/released。
   - `GtkEventControllerScroll` 垂直：scroll。
7. `gtk_window_present()`，发 `WF_CMD_CAPTURE_START`，打印 `window add ...`（带 dialog-parent 如有）。
8. 如果新窗口不是对话框，扫描 `pending_dialogs` 中同 pid 的等待项并立即重试显示。

#### 最小化/恢复

- `wf_handle_window_update()` 看到 `ev->flags & WF_EVTF_MINIMIZED` 从无到有：置 `guest_minimized=TRUE`、发 `WF_CMD_CAPTURE_STOP`、调用 `gtk_window_minimize()`，宿主窗口最小化到任务栏而不是消失；
- 恢复时（标志清除）：发 `WF_CMD_CAPTURE_START`、`gtk_window_unminimize()` 并 `gtk_window_present()`；代理侧配合宽限期避免恢复瞬间把窗口当成关闭后重建。

#### 键盘处理 `on_key_pressed()`

按键分四类：

1. **特殊键/功能键**：`key_special()` 表把 `BackSpace/Tab/Return/KP_Enter/Escape/Delete/Home/End/Page_Up/Page_Down/Up/Down/Left/Right/Insert` 映射到 Windows VK 和是否 extended；`GDK_KEY_F1..F12` → `0x70..0x7B`。发送顺序：修饰键按下 → 目标键按下+抬起 → 修饰键逆序抬起。
2. **Ctrl/Alt 组合**：取 `gdk_keyval_to_unicode(keyval)`，ASCII 字母/数字转大写得到 VK；Shift 下特殊符号 `)!@#$%^&*(` 映射到数字键；发送修饰键包住目标键。
3. **Super/Meta**：交给宿主，返回 FALSE。
4. **普通字符**：`gdk_keyval_to_unicode` 得到码点，转 UTF-8 后调 `wf_app_send_text()`（UTF-16 文本事件）。

**输入法优先**：先查 `gtk_im_context_get_preedit_string()` 判断是否正在组字。没有 preedit 时，如果按的是 Ctrl/Alt 或 Shift+特殊/功能键，直接绕过输入法（避免 IBus 吞掉 `Shift+方向键选文本`、`Ctrl+C/V` 等 Windows 快捷键）；否则调用 `gtk_im_context_filter_key(im, TRUE, surface, device, time, keycode, state, 0)`，返回 TRUE 表示被输入法处理。

`on_key_released()` 对称地调用 `gtk_im_context_filter_key(..., FALSE, ...)`，让输入法收到释放事件。

#### 鼠标处理

- `window_to_guest_mouse(st,x,y,&gx,&gy)`：
  - `--windows-titlebar`：Picture 显示完整可见窗口 `content_w x content_h`，先把 widget 坐标按比例映射到可见窗口坐标 `(fx,fy)`；越界返回 FALSE；再减去 `frame_cx/frame_cy` 得到 guest 客户区坐标；
  - 默认：widget 坐标按 `st->cw/ch` 比例映射到客户区坐标。
- `on_motion`：非拖动时更新边缘鼠标指针并发送鼠标移动。
- `on_click`、`on_click_released`：
  - 按钮映射 `GDK_BUTTON_PRIMARY(1)->1`、`SECONDARY(3)->2`、`MIDDLE(2)->3`（对应 Windows 左/右/中键，代理 `SendInput` 按这个编号确认）；
  - 按下时如果正在 host_dragging 先清除拖动状态；无边框模式左键第一次按下先尝试标题栏拖动/边缘缩放；
  - 把坐标发给 guest，左键同时更新 IME anchor（点击位置作为候选窗锚点），然后发鼠标按钮按下事件并记录到 `pressed_mask`；
  - 释放时如果取不到当前按钮但只按了一个键，用 `pressed_mask` 反推按钮；发出移动+释放。
- `on_scroll`：`wf_push_input_mouse_wheel(app, wid, (int)(-dy*120))`。

#### 无边框拖动/缩放 `try_host_drag_or_resize()`

只在 `--windows-titlebar` 模式下启用：

1. 取窗口 `GdkSurface`、当前事件设备（没有就用 seat 的 pointer）、事件时间戳。
2. `edge_at()` 判断鼠标是否在距 Picture 边缘 6px 的区域内；如果是，调 `gdk_toplevel_begin_resize(GDK_TOPLEVEL(surface), edge, dev, 1, x, y, ts)`，打印 `host begin_resize`。
3. 不在边缘时判断是否点在 Windows 标题栏上：把 widget 坐标换算到完整窗口坐标 `(fx,fy)`，根据 DPI 缩放 `TITLEBAR_HEIGHT=32` 和 `CAPTION_BUTTONS_WIDTH=138`；若 `fy < title_h` 且 `fx < content_w - caption_w`（避开右上角三个按钮），调 `gdk_toplevel_begin_move(...)`，打印 `host begin_move`。
4. 两种拖动都调用 `begin_host_drag(st)`：
   - `host_dragging=TRUE`，清 `host_align_active/attempts/pending`，Picture 设 `FILL`；
   - 移除 settle 定时器，装 260ms 的 `drag_timeout`；
   - 拖动期间每次 configure 会刷新这个 90ms 超时，所以即使 Wayland 不把鼠标释放事件发给客户端，停止移动 90ms 后也会自动结束拖动状态；正常鼠标释放时 `on_click_released` 也会立即 `wf_clear_host_drag`。
5. 拖动开始后 `resize.c` 的实时更新逻辑接管。

#### 光标与拖动状态

- `set_picture_cursor()` 调 `gtk_widget_set_cursor_from_name(picture, name)`；边缘对应 `ns-resize/ew-resize/nwse-resize/nesw-resize`。
- `wf_clear_host_drag()` 在 `resize.c`，清除状态并安排 60ms 后的最终对齐。

#### IME 候选窗锚定

- `wf_apply_im_anchor(st, source)`：
  - 默认模式：caret 在客户区坐标 `(ax,ay)`，按 Picture 尺寸与实际客户区尺寸比例换算成 widget 坐标；
  - `--windows-titlebar`：caret 在 WGC 帧里的位置是 `ax+frame_cx, ay+frame_cy`，而 Picture 显示的是可见窗口裁剪 `(0,0,content_w,content_h)`，所以按 `content_w/h` 换算；
  - 构造 1px 宽、高度 ≥12px 的 `GdkRectangle`，调 `gtk_im_context_set_cursor_location()`。GTK/IBus 的候选窗就以这个位置为锚点，因此候选窗会跟着 Windows 光标走。
- `wf_set_im_anchor` 只在 anchor 变化时更新并应用；`wf_update_im_anchor_from_event` 只在事件 `caret_w>0 && caret_h>0` 时更新。

#### 列表交互

- “启动选中软件”使用后台线程执行 QGA/virsh，不阻塞 GTK 主线程：点击后立即更新状态栏为 `正在启动 …`、禁用启动/刷新按钮、把窗口光标设为 `progress`（等待/转圈光标），完成后通过 `g_idle_add()` 回到主线程恢复界面、写日志、启动转发客户端或弹出错误。
- 每行 grid 上挂着 `GtkGestureClick`：
  - 单击（`n_press==1`）：选中该行并把键盘焦点移到 `app_list`，随后按 Enter 会触发列表按键控制器；
  - 双击（`n_press>=2`）：直接调用 `launch_selected()`。
- `GtkSearchEntry` 的 `activate` 信号（按 Enter）调用 `launch_selected()`；过滤后第一行自动选中，所以输入软件名后直接按 Enter 就能启动。
- `GtkListBox` 上的 `GtkEventControllerKey`（CAPTURE 阶段）处理 Enter/KP_Enter 启动当前选中软件。
- 底部“启动选中软件”按钮以及以上入口都走同一个 `launch_selected()`，内部用 `c->busy` 防止重入。

### 6.5 `resize.c`：实时缩放状态机（重点）

建议对照 `docs/ARCHITECTURE.md` 的“实时缩放架构”一起读。核心不变量：

> **任何 guest 帧或 guest 几何事件都不会调用 `gtk_window_set_default_size` 来改变宿主窗口大小。宿主窗口大小只由用户拖动/合成器或明确的初始 fit/最大化恢复设置。**

#### 关键辅助

- `visible_frame_border(st,&bx,&by)`：`--windows-titlebar` 返回 `max(0,ev.fw-ev.cw), max(0,ev.fh-ev.ch)`（`fw/fh` 是事件下发的 DWM 可见帧尺寸），来自稳定的 watcher 事件，避开 D3D 缩放瞬时帧描述符造成的边框抖动；默认模式返回 `bx=0, by=menu_h`，所以宿主 Picture 高度 - 菜单栏高度 = 目标客户区高度。最大化窗口客户区超出可见帧时不能再用 `cx/cy/cw/ch` 推导。
- `compute_guest_client_target(st,&w,&h)`：取当前 Picture 分配尺寸 `pw,ph`，减去可见边框得到 guest 客户区目标。Picture 尺寸在每次 configure 后已由 GTK 更新，比 `get_default_size()` 在 Wayland/X11 上更可靠。
- `send_pending_if_possible(st)`：
  - 必须有 `pending_active` 且 `req_active==FALSE`；
  - 如果 pending 目标与当前 guest `cw/ch` 完全相同，清 pending 不发送；
  - 否则把 pending 变成 `req_active`，记录 `last_resize_request_us`，用当前 `ev` 的 `ww-cw`/`wh-ch` 算外框尺寸，`wf_app_command(WF_CMD_WINDOW_SET_RECT, wid, ev.wx, ev.wy, outer_w, outer_h)` 发送，装 500ms 超时并写 `resize request` 日志。
- `live_resize_cb`：读取最新 Picture 目标写入 pending 并尝试发送；1ms 合并后执行，避免一次 configure 发两个方向事件时重复计算。
- `final_resize_cb`（settle）：停止 60ms 后执行。设置 `host_align_active=TRUE`、尝试次数 0，计算最终目标写入 pending：
  - 若目标已等于当前 guest 尺寸，调 `align_guest_to_host()`；
  - 否则 `host_align_attempts=1` 并尝试发送。
- `align_guest_to_host(st)`：
  - 只在 `host_align_active`、非拖动、非最大化、无非在途/待发、无定时器时执行；
  - 如果 Picture 尺寸与显示尺寸完全相等（`pw==gw && ph==gh`），标记对齐完成、清状态、Picture 恢复 `FILL`；
  - 已经尝试 ≥3 次还不等 → 打印 `pixel align stop`，若差超过 2px 把 Picture 改成 `CONTAIN` 保留宽高比，避免无限拉伸；
  - 否则 `host_align_attempts++`，用 Picture 尺寸减边框生成新的 pending 目标发送。
- `wf_resize_cancel_timers(st)`：移除所有定时器（初始、stall、live、settle、drag、restore），清 `host_dragging/req/pending/resize_pending_initial`；窗口销毁时调用。

#### configure 入口 `wf_on_window_configure(st)`

1. 窗口未映射或当前时间在 `ignore_configure_until_us` 内返回（自己调用 `set_default_size`/最大化产生的 configure 不回声）。
2. 初始 fit 未完成返回。
3. `host_dragging` 时刷新 `drag_timeout` 90ms。
4. 调 `wf_schedule_live_resize(st,1)`：清对齐状态，Picture 设 `FILL`，重置 1ms 的 live 定时器。
5. 调 `wf_schedule_final_resize(st,60)`：重置 settle 定时器。因此只要 configure 持续到来，对齐就不会执行；停止 60ms 后才进入最终对齐。

#### 几何变化入口 `wf_win_geometry_changed(st, source)`

由 `poll.c` 的帧处理和 `window.c` 的 WINDOW_UPDATE 调用：

- 如果在途请求 `req_active`：
  - 当前 guest `cw/ch` 与 `req` 误差 ≤2px → 认为确认成功：清 `req_active`，移除 stall 定时器，debug 日志 `resize ok`；
  - 否则保持 in-flight（旧 watcher 事件不能提前释放槽位），只打 debug `resize progress`。
- 只有在确认之后（`!req_active`）才 `send_pending_if_possible` 和 `align_guest_to_host`。
- 最后 `maybe_auto_fit()`：只有距离上一次宿主 resize 请求和宿主交互都超过 4 秒、不在忽略期、非拖动/最大化/对齐/定时器状态，且 Picture 与显示尺寸差超过 96px 时，才调用 `wf_fit_linux_window_to_guest()` 跟随 guest 自主改尺寸，并设置 2 秒抑制期。宿主拖动/对齐期间 Windows 的尾部尺寸事件可能晚到，绝不能立刻把宿主窗口改回中间尺寸。
- 发送节流与确认：`send_pending_if_possible()` 以约 12ms 最小间隔发送；仍然只保留单在途请求，代理处理完 `SetWindowPos` 会立即推 `WINDOW_UPDATE` 确认，实测连续拖动几何更新约 25–30Hz；在途请求 260ms 无确认会清槽并发送最新 pending；若目标与当前 guest 尺寸只差 ≤2px，额外用 30ms 的 `ack_check_cb` 主动确认（避免 Windows 吸收 1px 调整导致永远收不到几何变化）。
- 代理侧 `case WF_CMD_WINDOW_SET_RECT`：`SetWindowPos` 成功后立刻 `get_window_info(hwnd, wi)` 更新 `g_wins` 并推一条 `WF_EVT_WINDOW_UPDATE`，确认延迟从 watcher 的百毫秒级降到几毫秒，真实 Wayland 拖动不再每 500ms 才发一次请求。
- 宿主侧退出最大化/全屏：`wf_handle_host_unmaximized()` 清掉本地 `guest_maximized`/任务栏租约和未完成的重排定时器、把 Picture 切回 `FILL`、发 `WF_CMD_WINDOW_RESTORE`，并等 guest 恢复 UPDATE 和宿主 Configure 完成后再由 `host_restore_sync_cb()`/`align_guest_to_host()` 按普通窗口 DWM 内边距对齐尺寸，避免用残留最大化 insets 发错误的全屏 `SET_RECT`。
- 宿主侧最大化/全屏同步：`wf_handle_host_maximized()` 把本地状态置为最大化并设置 `guest_maximize_pending`（在 guest 真正最大化前先保持 `FILL` 避免用旧尺寸计算出 `CONTAIN`），发带 `WF_CMDF_ZOOM_TASKBAR` 的 `WF_CMD_WINDOW_MAXIMIZE`，让代理临时开启任务栏自动隐藏；代理在 `g_wins_cs` 与过渡代数 `g_transition_gen` 保护下完成 taskbar/`SW_MAXIMIZE` 并推送最终事件，watcher 丢弃过渡中的中间快照；guest 的 `MAXIMIZED` 事件到达后清掉 pending，再按实际像素尺寸决定 `FILL`/`CONTAIN`。
- 最大化后画面重新适配：`wf_on_window_configure()` 在 `guest_maximized` 时立即调用 `wf_update_content_fit()` 并安排 1ms 的 `fit_recheck_cb`，确保宿主动画分配完成后用新的 Picture 尺寸重算 fit（静态窗口不再依赖新帧到达；之前残留的 `CONTAIN` 会让最大化窗口顶部出现细黑边）。

#### 初始映射适配 `window_size_sync_cb`

窗口 map 后 25ms 执行：

- 若窗口未映射或已经 fit 完成返回；
- 如果 `gtk_window_get_default_size()` 与当前窗口大小差 >1px，说明合成器 configure 已到但布局分配还没完成，2ms 后重试；
- 计算 `over_w = max(0, win_w - pic_w)`、`over_h`，记录 CSD 边框；`initial_fit_done=TRUE`；
- 计算 guest 显示尺寸（标题栏模式用 `content_w/h`，默认用 `cw/ch`），需要总尺寸 = guest + CSD；
- 不一致时打印 `window fit`，设 `ignore_configure_until_us = now+400ms` 后 `gtk_window_set_default_size()`。

#### 最大化/恢复

`wf_set_guest_maximized(st, maximized)`：

- 更新状态、清对齐和在途/pending、清 stall/settle；
- 最大化时先设 `FILL`，随后 `wf_update_content_fit()` 仅在宿主 Picture 分配与 guest 可见帧尺寸（事件 `fw/fh`）逐像素一致（误差 ≤2px）时用 `FILL`，否则用 `CONTAIN` 保持比例、绝不非等比纵向拉伸；宿主最大化/全屏会先通过任务栏租约让 guest 工作区变成整屏，因此正常路径下二者精确相等；恢复时恢复 `FILL`；
- 设置 0.8 秒 `ignore_*` 抑制；
- 调 `gtk_window_maximize` / `gtk_window_unmaximize`；恢复后 250ms 的 `after_unmaximize_cb` 在不拖动且 fit 完成后调用一次 `wf_fit_linux_window_to_guest()`。

#### 超时与清理

- `stall_cb`：500ms 后仍在途就清掉 `req_active` 并重新走几何变化逻辑，防止 guest 不返回确认时状态卡死。
- `drag_timeout_cb`：清 `drag_timeout` 后调用 `wf_clear_host_drag(st)`。
- 所有定时器 source id 都保存在 `WinState` 中，窗口销毁时 `wf_resize_cancel_timers()` 统一移除，避免回调访问已释放内存。

### 6.6 `popup.c`：弹出菜单与下拉列表

#### 事件判定 `wf_is_popup_event(ev)`

- 类名 `#32770` 永远不是 popup（那是对话框）；
- 类名 `#32768`、`ComboLBox` 或带 `WF_EVTF_POPUP` 标志（且非 `#32770`）是 popup。

#### 创建 `wf_ensure_popup(app, ev)`

1. 先缓存事件到 `pending_popups`，通过 `popup_owner_for()` 找同一 pid 的 owner 窗口（优先 active）。
2. 找不到 owner：记录重试次数到 `popup_retries`，最多 30 次，每次 100ms 后 `retry_popup_cb` 重试。
3. 找到 owner 后：
   - 创建 `GtkPicture`（自适应填满、不可缩小、不可聚焦）；
   - 创建 `GtkPopover`，CSS 类 `winferry-menu`，无箭头、`autohide=FALSE`，`set_child(ppic)`；
   - 存 `Popup` 到 `app->popups`，挂 motion/click/scroll 控制器（user_data 是 `Popup*`）；
   - 发 `WF_CMD_CAPTURE_START` 给 popup HWND。
4. 注意此时还没有 parent 到宿主 Picture，也没显示；要等第一帧到达 `wf_on_popup_frame()` 计算位置后才 `gtk_widget_set_parent(popover, ost->picture)` + `gtk_popover_popup()`。

#### 坐标换算

- 代理帧描述符里 `tex_x/tex_y` 是捕获纹理中可见窗口原点在 guest 屏幕的坐标；`cx/cy` 是客户区相对可见窗口原点的偏移，`cw/ch` 是客户区尺寸。
- 弹窗客户区在 guest 屏幕的坐标：`popup_cx = tex_x + cx`，`popup_cy = tex_y + cy`；主机上弹窗显示尺寸为 `(cw* sx, ch* sy)`，其中 host 缩放来自 owner 帧的 `sx = owner_picture_w / disp_w`、`sy = owner_picture_h / disp_h`。
- owner 最新一帧的显示区域取 `ost->frame_disp_x/y/w/h`（标题栏模式是完整可见窗口，默认模式是客户区）；尚未收到帧时退回到基于 `WfEvent` 的估算。owner 客户区屏幕原点为 `ost->frame_client_ox/oy`（无帧时用 `ev.wx + ev.cx`、`ev.wy + ev.cy`）。
- 弹窗在 owner Picture 上的位置：`hx = round((popup_cx - disp_x)*sx)`，`hy = round((popup_cy - disp_y)*sy)`；host 尺寸 `host_w = round(cw*sx)`、`host_h = round(ch*sy)`。
- `GtkPopover` 的 `pointing_to` 指向矩形：x 指向弹窗水平中心 `hx + host_w/2`，y 指向 `hy-1`（GTK 会从 pointing 矩形下方 1px 开始显示），这样弹窗左上角正好落在 `(hx,hy)`。
- 鼠标事件反向换算：`owner_x = popup_cx + lx/sx - owner_cx`，`owner_y` 同理（`owner_cx/cy` 为 `frame_client_ox/oy`）；发给 owner HWND 的输入坐标是相对 owner 客户区的坐标。

#### 交互回调

- `popup_motion`：发鼠标移动到 owner 对应坐标。
- `popup_click`：记录 `last_x/y`，鼠标移动到 owner 坐标，发按钮按下，`pressed_mask` 记录。
- `popup_released`：按钮号取不到时用 `pressed_mask` 唯一按下的键反推，发移动+按钮抬起并清掩码。
- `popup_scroll`：发滚轮 `-dy*120` 给 owner。
- `wf_remove_popup()`：如果有按下的键，先向 owner 发释放事件；然后 `popdown`、若仍有 parent 则 `gtk_widget_unparent`，释放 texture 和结构体。`wf_remove_popups_for_owner()` 会批量移除属于某窗口的所有弹窗（owner 关闭时调用）。

### 6.7 日志与调试环境变量

客户端日志每行以 `[winferry-client]` 开头，常用关键字：

| 日志 | 含义 |
| --- | --- |
| `window add %#llx class=... title=... client=... outer=...` | 新窗口被转发 |
| `guest client %#llx: AxB -> CxD` | guest 窗口客户区尺寸变化 |
| `resize request ... outer ... @timestamp` | 发送给 Windows 的 `SetWindowRect` 请求 |
| `resize ok ...`（仅 `WF_RESIZE_DEBUG`） | 在途请求确认 |
| `pixel align ...` / `pixel align ok`（仅 `WF_RESIZE_DEBUG`） | 停止后的像素对齐过程 |
| `host begin_resize` / `host begin_move` / `host interaction end` | 无边框模式拖动边缘/标题栏开始与结束 |
| `popup add` / `popup frame` / `popup removed` | 弹出菜单生命周期 |
| `IM commit` / `IM anchor` | 输入法提交文本、候选窗锚点更新 |
| `clipboard host->guest` / `clipboard guest->host` | 剪贴板同步方向与字节数 |

调试环境变量：

- `WF_RESIZE_DEBUG=1`：打印 `resize ok`、pixel align 每次尝试等。
- `WF_POPUP_DEBUG=1`：打印 popup 点击/移动的坐标换算。
- `WF_CURSOR_DEBUG=1`：打印边缘光标变化。

---

## 7. Windows 代理 `agent-win/src/winferry_agent.cpp`（C++20）

这个文件较大，建议按下面顺序看：

1. **开头常量与全局变量**：
   - 路径：`kRunDir D:\winferry\run`、`kLogFile D:\winferry\logs\agent.log`、`kPfnFile C:\Windows\Temp\winferry-shm.txt`；
   - `g_buf`：AWE 缓冲区基地址；`g_ctl`：指向缓冲区偏移 0 的 `WfControl*`；
   - `g_wins`：HWND → `WinInfo`（标题、类名、rect、client origin、flags、caret 等）。
2. **环操作**：`evt_push`、`cmd_pop`、`input_pop`、`frame_push`，以及事件/帧填充辅助（`fill_event` 等）。注意它们都是单生产者/单消费者或加锁保护。
3. **逐应用身份与图标（Linux 任务栏）**：代理对新出现的顶层窗口调用 `ensure_app_files(pid)`，读取进程 exe 路径、版本资源 `FileDescription`（显示名）和 `PrivateExtractIconsW`/`ExtractIconExW` 图标，写到 guest 本地目录 `C:\Windows\Temp\winferry-apps\<pid>.meta`（`name=`/`id=`）与 `<pid>.icon`（`WFICON1` 头 + 32 位 BGRA 像素）；代理用后台线程先写 icon 再原子写 meta，watcher 不等它完成就推送 `WINDOW_ADD`；客户端先 present 窗口，再由 `winferry-identity` 工作线程通过 QGA 异步读取这两个文件，生成 `~/.local/share/applications/winferry-<exe>.desktop` 和 `~/.local/share/icons/hicolor/64x64/apps/winferry-<exe>.png`，并在 Wayland 下通过 `gdk_wayland_toplevel_set_application_id()` 把每个窗口的 `xdg_toplevel.app_id` 设为对应 Windows 应用的 id，使 GNOME/Ubuntu 任务栏显示该应用的名称和图标（而不是统一的 `org.winferry.Client` 齿轮图标）；同一 PID 的身份会缓存复用，对话框共享父进程身份。
3. **窗口跟踪 `watcher_thread`**：
   - 每 120ms 枚举顶层可见窗口并过滤 popup/dialog/tooltip 等；
   - 对每个窗口读 `GetWindowRect`、`GetClientRect`、`ClientToScreen`、`DwmGetWindowAttribute`、`GetGUIThreadInfo().rcCaret`、DPI 等；
   - 有菜单时用 `GetMenu` + `GetMenuBarInfo(OBJID_MENU)` 求菜单栏高度 `menu_h`（相对可见窗口坐标）；无菜单为 0；放入 `WinInfo`/`WfEvent` 并在变化时推送 `WINDOW_UPDATE`；
   - 窗口增加/属性变化时推 `WF_EVT_WINDOW_ADD/UPDATE`，消失推 `REMOVE`；
   - 最小化处理：`IsIconic` 为真的窗口仍保留在跟踪表里并带 `WF_EVTF_MINIMIZED`，沿用上次有效几何（避免使用 `-32000,-32000,160x28` 的最小化矩形）；首次扫描就最小化的窗口不主动创建宿主窗口；最小化窗口短暂从 `EnumWindows` 消失时给约 1.8 秒宽限（15 × 120ms），避免恢复瞬间被当成销毁+重建；
   - 对 `#32768`、`ComboLBox`、无标题且有 owner 的 `WS_POPUP` 设置 `WF_EVTF_POPUP`；
   - 更新 `heartbeat_ms`。
4. **输入线程 `input_thread` / `handle_input`**：
   - 一次批量弹出输入环事件；连续多个 `WF_INPUT_MOUSE_MOVE` 只保留最后一个再注入，避免高回报率鼠标的移动事件把后面的点击/按键拖慢。
   - `force_foreground()` 只在 `WF_INPUT_FOCUS`（客户端窗口获得焦点）时调用，不再在每次按键/文本/鼠标按下时调用；同时去掉了它内部的 `Sleep(10)`。之前每个输入事件都可能重新抢焦点并睡 10ms，是操作延迟的重要来源。
   - `WF_INPUT_KEY` → `inject_key(vk, keyup, extended)`；
   - `WF_INPUT_TEXT` → 从事件偏移 16 开始取最多 16 个 UTF-16 码元，`SendInput` 发 `KEYEVENTF_UNICODE` 按下+抬起；
   - `WF_INPUT_MOUSE_MOVE/BUTTON/WHEEL` → `SendInput` 鼠标事件；
   - `WF_INPUT_FOCUS` → `force_foreground(hwnd)`。
5. **剪贴板线程 `clipboard_thread`**：
   - 启动时读一次 Windows 剪贴板作为 `last_text`，`last_seq = g_ctl->clip_seq`；
   - 每 100ms：
     - 若 `clip_seq != last_seq`：读 `clip_source`、`clip_len`，`source==2`（宿主→guest）时从 `g_buf + WF_CLIP_OFF` 取文本，若与 `last_text` 不同则 `write_windows_clipboard(utf8_to_wide(text))`；再次校验 `clip_seq` 一致才更新 `last_seq`；
     - 读当前 Windows 剪贴板文本，若与 `last_text` 不同且非空：写入共享槽，设置 `clip_len`、`clip_source=1`，`InterlockedExchange64` 把 `clip_seq` 设为 `seq+1`，更新 `last_text`。
   - `read_windows_clipboard` / `write_windows_clipboard` 带重试 `OpenClipboard` 5 次，使用 `CF_UNICODETEXT`。
6. **WGC 帧捕获线程**（`start_capture` 里的 lambda/函数）：
   - 最大化/全屏窗口（`IsZoomed`）改用**单窗口** `PrintWindow(..., PW_RENDERFULLCONTENT)` 路径（`capture_gdi_fallback(..., zoom_only=true)`，不直接抓屏，不会把上面的弹窗/对话框重复录进父窗口画面）；Win10 的 WGC 对最大化窗口纹理底部会少约 7 行（状态栏文字下半截被裁掉），而 PrintWindow 的 WR 大小 DIB 里可见内容完整位于 `(fb-wr)` 偏移、尺寸 `fb`（1920x1040），可拿到完整像素；还原普通窗口后再切回 WGC；菜单 `#32768` 的 GDI 回退也使用单窗口 PrintWindow；
   - 创建 D3D11 device、`GraphicsCaptureItem`（`IGraphicsCaptureItemInterop::CreateForWindow`）和 `Direct3D11CaptureFramePool`（B8G8R8A8UIntNormalized）；
   - 循环：
     - FramePool 创建为固定的监视器尺寸（虚拟屏幕 +64px 余量，如 `1984x1144`），普通窗口 resize 不再每次 `pool->Recreate`；只有窗口 item 尺寸超过固定池时才扩大并 Recreate。帧按 DWM 可见帧矩形 `fb` 规范裁剪（`(0,0)` 起 `fw×fh`）；
     - `TryGetNextFrame`，取回 D3D11 texture，创建 staging texture 并 `CopyResource`/`Map`；
     - 与 `prev` 做整帧 `memcmp`（跳过未变化帧；`task->force` 时强制发送）；
     - 变化时拷贝到 `cur`，读当前 `GetWindowRect`、`DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)`、`GetClientRect`、`ClientToScreen` 计算可见窗口尺寸、客户区偏移和纹理原点；
     - `frame_push(...)` 从指定可见帧矩形裁剪并把 alpha 强制为 255，再逐行写入共享数据环（`width/height/content_w/h` 即裁剪后的尺寸，`vis_x=vis_y=0`），默认模式的 `def_x=cx`、`def_y=cy-menu_h` 相对裁剪后的纹理计算；强制不透明可避免 WGC 外圈 1px 边框因 alpha=0 被裁掉或与宿主背景混合而消失。客户端标题栏模式可直接 zero-copy 把 ring payload 交给 `GdkMemoryTexture`（环满则 `force` 重试并记 dropped）。
   - 每 5 秒打印 `capture stats ... seen_fps/changed_fps/sent_fps/dropped`。
7. **主线程命令循环**：
   - 启动 AWE 缓冲区、初始化 `g_ctl` 字段、写 PFN 表（临时文件 + `MoveFileEx` 原子替换）、启动三个线程；
   - 循环 `cmd_pop` 处理命令：
     - `WF_CMD_CAPTURE_START/STOP` → `start_capture/stop_capture`；
     - `WF_CMD_WINDOW_CLOSE` → `PostMessageW(WM_CLOSE)`；
     - `WF_CMD_WINDOW_MINIMIZE` → `ShowWindow(SW_MINIMIZE)`；
     - `WF_CMD_WINDOW_FOCUS` → `force_foreground`；
     - `WF_CMD_WINDOW_RESTORE` → 在 `g_wins_cs` + `g_transition_gen` 保护下若窗口最小化或最大化则 `ShowWindow(SW_RESTORE)`，释放任务栏租约（恢复原 auto-hide 状态），立刻 `get_window_info` + 推 `WINDOW_UPDATE`；
     - `WF_CMD_LAUNCH_APP` → 从 `WfControl.launch_path` 复制 UTF-8 快捷方式路径，在后台线程 `CoInitializeEx + ShellExecuteExW` 启动（不阻塞主命令循环）；
     - `WF_CMD_WINDOW_MAXIMIZE` → 若 `flags & WF_CMDF_ZOOM_TASKBAR` 则先获取任务栏租约（持久化原状态、临时开启 auto-hide、等工作区变为整屏），窗口已最大化时先 `SW_RESTORE` 再 `SW_MAXIMIZE` 以应用新工作区，随后立刻推 `WINDOW_UPDATE`；
     - `WF_CMD_CLIENT_HEARTBEAT`/`WF_CMD_CLIENT_SHUTDOWN` 按 session token 维护/释放租约；`--taskbar-watchdog` 子进程在代理被强杀时恢复状态文件并清理；
     - `WF_CMD_WINDOW_SET_RECT`：主命令循环每次批量弹出命令，同一 HWND 的多条 `SET_RECT` 只保留最新一条（跳过旧目标），避免重窗口追赶过期尺寸；校验宽高 ≥120/80，如果最小化或最大化先 `SW_RESTORE`，然后 `SetWindowPos(hwnd, NULL, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE)`，记录 before/after 日志；
     - `WF_CMD_HELLO`：在锁内把所有 `g_wins` 重新以 `WINDOW_ADD` 推一遍（用于客户端新连接或匹配词变化）。
   - 每次循环 `Sleep(1)`。

**重要细节**：`WfEvent.fx/fy/fw/fh` 与 `WfFrameDesc.tex_x/tex_y` 来自 DWM `DWMWA_EXTENDED_FRAME_BOUNDS`，是可见窗口（含 1px 边框）的规范矩形；最大化时 Win10 客户区会超出可见帧（`cy=-8`），因此宿主尺寸/鼠标映射/边框都必须使用 `fw/fh`，不能再用 `cw+max(0,cx)+1` 反推（旧代理未填 `fw/fh` 时客户端保留该回退）。`cx/cy/cw/ch` 是客户区相对可见帧原点的偏移和大小。协议保留 `wx/wy/ww/wh` 为 `GetWindowRect` 外框（Windows 逻辑坐标），用于请求 `SetWindowPos` 时保持位置。

---

## 8. 常见问题式阅读

### 8.1 为什么我改了 `WfEvent` 字段，客户端读出来不对？

检查三处必须同步：

1. `protocol/winferry_protocol.h`（C/C++ 结构体与 `_Static_assert` 大小/偏移）；
2. 代理构建目录里的头文件副本（如果代理在 guest 构建使用的是 `D:\winferry\include\winferry_protocol.h`）；
3. 客户端的读取逻辑（客户端直接读结构体；字段变化时同步更新 `docs/PROTOCOL.md`）。

### 8.2 拖动缩放后窗口为什么还会动？应该看哪里？

先看 `resize.c` 的三个不变量是否被破坏：

- `wf_win_geometry_changed` 路径里有没有调用 `gtk_window_set_default_size`；
- `maybe_auto_fit` 的 2 秒冷却、48px 阈值和抑制标志有没有被绕开；
- 在途确认是否只在 `|cw-req_cw|<=2 && |ch-req_ch|<=2` 时清空；否则旧事件会提前释放槽位造成多发请求；
- 边框是否来自 `visible_frame_border(st)` 的稳定事件值。

### 8.3 弹出菜单不显示或位置偏了？

按顺序检查：

1. 代理 watcher 是否正确识别 popup（类名/flags）并上报 `window add`？客户端日志是否有 `popup add ... owner=...`？
2. 是否有 `popup frame ... crop=... at host=(...)` 日志？没有帧就检查 `WF_CMD_CAPTURE_START` 的 popup HWND 是否被代理捕获（有些菜单类 WGC 失败会走 GDI 回退）；
3. 位置依赖 `owner` 的 `content_w/h`、`frame_cx/cy` 和 popup 帧描述符的 `client` 矩形，检查 owner 的窗口事件是否最新；
4. 交互是否命中：`popup_owner_coords()` 用的是弹窗客户区相对 owner 客户区的差，把最后一次 `popup click` 日志坐标和 Windows 菜单实际位置对照。

### 8.4 剪贴板不同步？

- 检查 `wf_poll_tick` 是否在跑（有 `STATUS` 日志说明轮询正常）；
- 双向分别看 `clipboard host->guest` 和 `clipboard guest->host` 日志是否出现；
- 只在文本变化时发送；Host 剪贴板是图片/文件等非文本时 `gdk_clipboard_read_text_async` 会失败并忽略；
- 确认代理构建时用的 `winferry_protocol.h` 包含 `WF_CLIP_OFF`、`WF_CTL_CLIP_*` 字段（旧代理不会同步剪贴板）。

### 8.5 控制中心启动软件失败 / 客户端起不来？

- 应用启动日志会显示 `启动失败: ...`，错误来自 QGA PowerShell；检查 Windows 计划任务权限、`admin` 用户名是否存在、`virsh qemu-agent-command` 是否可用。
- 客户端启动失败检查 `find_client_binary()` 的查找路径：最省事是把 `winferry-control` 和 `winferry-client` 都安装到同一个目录（`~/.local/bin`）。
- 在终端直接运行 `winferry-client --match notepad --domain win10-phys --windows-titlebar` 可以看到完整 stderr 日志；`client.log` 也会记录 bash 包装后的输出。

### 8.6 USB 设备直通失败？

- 先看 USB 页面底部日志里的 virsh 错误文本；常见原因：guest xHCI 端口被旧的失效 hostdev 占用、旧 `winferry-*-host-attach.service` 服务在抢设备、当前用户无 libvirt 权限（需在 `libvirt` 组）。
- 手动测试：`virsh dumpxml <domain>`、`virsh attach-device --live <domain> file.xml`。页面每 2 秒刷新时会自动清理宿主 bus/dev 已消失的旧 hostdev。

---

## 9. 代码风格小结（读代码时的心智模型）

- **C17 + GLib 容器**：字符串用 `g_strdup/g_strdup_printf/g_strsplit`，数组用 `GPtrArray/GArray`，映射用 `GHashTable`，错误用 `GError` 或 `char **error`。
- **所有权**：带 `free_func` 的 `GPtrArray/GHashTable` 自动释放元素；把元素从临时容器转交到长期容器时，先取指针再把原槽置 `NULL`（如 `apps.c` 和 `usb.c` 的行转移）。`g_clear_pointer/g_clear_object` 用于置空并释放。
- **GTK 信号 user_data**：窗口/输入回调的 user_data 基本是 `WinState*` 或 `Control*`；窗口销毁时必须 `g_signal_handlers_disconnect_by_data` 并移除所有 `g_timeout_add` source，否则会出现 use-after-free 崩溃。
- **同步与异步的取舍**：控制中心里 QGA 拉软件列表、virsh USB 刷新仍是主线程同步调用（1–2 秒）；启动软件已经改为后台线程 `launch_worker` + `g_idle_add` 回主线程，避免 QGA 启动 PowerShell 的数秒内界面冻结。后续可把 `fetch_windows_apps`、`control_usb_refresh` 也放入 `GTask` 工作线程，但 GTK 对象只能在主线程操作。
- **Windows 代理不做业务判断**：代理只忠实上报窗口事件和画面、执行输入/命令，窗口过滤、弹窗样式、缩放策略都在 Linux 客户端，方便在宿主侧快速迭代。
