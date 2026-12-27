/* winferry-control: unified GTK4/C control center (Apps + USB passthrough + Settings).
 *
 * The forwarding client is a separate executable, winferry-client. This binary manages its
 * lifecycle (find the installed binary, reuse an existing correct instance, restart on settings
 * changes, stop on exit), renders the three notebook pages, and persists preferences through
 * wf_config. All widget updates happen on the GTK main thread; long guest/QGA/virsh work runs
 * in worker threads or child processes and reports back through idle callbacks.
 */
#define _GNU_SOURCE
#include "control.h"

#include <gio/gio.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define WF_HOTKEY_SCHEMA "org.gnome.settings-daemon.plugins.media-keys"
#define WF_HOTKEY_CHILD_SCHEMA "org.gnome.settings-daemon.plugins.media-keys.custom-keybinding"
#define WF_HOTKEY_PATH "/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings/winferry-hotkey/"

void control_append_log(Control *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *raw = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    /* Never feed unvalidated bytes from QGA/virsh diagnostics to GtkTextBuffer or the
     * terminal: GTK asserts on invalid UTF-8 and can leave the buffer inconsistent. */
    char *msg = wf_text_to_utf8(raw, strlen(raw));
    g_free(raw);
    GDateTime *now = g_date_time_new_now_local();
    char *ts = g_date_time_format(now, "%H:%M:%S");
    g_date_time_unref(now);
    char *line = g_strdup_printf("[%s] %s\n", ts, msg);
    if (c->log_buffer) {
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(c->log_buffer, &end);
        gtk_text_buffer_insert(c->log_buffer, &end, line, -1);
        gtk_text_buffer_get_end_iter(c->log_buffer, &end);
        gtk_text_view_scroll_to_iter(GTK_TEXT_VIEW(c->log_view), &end, 0.0, TRUE, 0.0, 1.0);
    }
    fputs(line, stderr);
    fflush(stderr);
    g_free(ts);
    g_free(line);
    g_free(msg);
}

void control_set_status(Control *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *raw = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    char *msg = wf_text_to_utf8(raw, strlen(raw));
    g_free(raw);
    if (c->status_label) gtk_label_set_text(GTK_LABEL(c->status_label), msg);
    g_free(msg);
}

static void show_settings_alert(Control *c, const char *title, const char *detail) {
    if (!c->window) return;
    GtkAlertDialog *dlg = gtk_alert_dialog_new("%s", title);
    gtk_alert_dialog_set_detail(dlg, detail);
    gtk_alert_dialog_show(dlg, c->window);
    g_object_unref(dlg);
}

static gboolean hotkey_accel_valid(const char *accel) {
    if (!accel || !*accel) return FALSE;
    const char *p = accel;
    int mods = 0;
    while (*p == '<') {
        const char *e = strchr(p, '>');
        if (!e) return FALSE;
        size_t n = (size_t)(e - p - 1);
        if (n == 7 && !g_ascii_strncasecmp(p + 1, "Control", n)) mods |= 1;
        else if (n == 3 && !g_ascii_strncasecmp(p + 1, "Alt", n)) mods |= 2;
        else if (n == 5 && !g_ascii_strncasecmp(p + 1, "Shift", n)) mods |= 4;
        else if (n == 5 && !g_ascii_strncasecmp(p + 1, "Super", n)) mods |= 8;
        else if (n == 4 && !g_ascii_strncasecmp(p + 1, "Meta", n)) mods |= 16;
        else if (n == 7 && !g_ascii_strncasecmp(p + 1, "Primary", n)) mods |= 1;
        else return FALSE;
        p = e + 1;
    }
    if (!*p || strpbrk(p, " \t\r\n")) return FALSE;
    if (mods == 0 && !(p[0] == 'F' && p[1] >= '1' && p[1] <= '9')) return FALSE;
    return TRUE;
}

static gboolean hotkey_gnome_available(void) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    if (!src) return FALSE;
    GSettingsSchema *a = g_settings_schema_source_lookup(src, WF_HOTKEY_SCHEMA, TRUE);
    GSettingsSchema *b = g_settings_schema_source_lookup(src, WF_HOTKEY_CHILD_SCHEMA, TRUE);
    gboolean ok = a && b;
    if (a) g_settings_schema_unref(a);
    if (b) g_settings_schema_unref(b);
    return ok;
}

/* Register or remove our GNOME custom keybinding from winferry.conf. The command invokes
 * this same executable in headless --launch-hotkey mode, so the shortcut works even when
 * the control-center window is not open. */
static gboolean hotkey_apply_gnome(Control *c, gboolean verbose) {
    gboolean enabled = c->settings.hotkey_enabled && c->settings.hotkey_accel &&
                       *c->settings.hotkey_accel && c->settings.hotkey_app_lnk &&
                       *c->settings.hotkey_app_lnk && hotkey_accel_valid(c->settings.hotkey_accel);
    if (!hotkey_gnome_available()) {
        if (verbose && enabled)
            control_append_log(c, "当前桌面未提供 GNOME media-keys 全局快捷键接口，无法注册快捷键");
        return FALSE;
    }
    GSettings *mk = g_settings_new(WF_HOTKEY_SCHEMA);
    if (!mk) return FALSE;
    gchar **cur = g_settings_get_strv(mk, "custom-keybindings");
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    for (gchar **p = cur; p && *p; p++) {
        if (strcmp(*p, WF_HOTKEY_PATH) != 0) g_ptr_array_add(paths, g_strdup(*p));
    }
    g_strfreev(cur);
    if (enabled) g_ptr_array_add(paths, g_strdup(WF_HOTKEY_PATH));
    g_ptr_array_add(paths, NULL);
    g_settings_set_strv(mk, "custom-keybindings", (const gchar *const *)paths->pdata);
    g_ptr_array_free(paths, TRUE);

    GSettings *ck = g_settings_new_with_path(WF_HOTKEY_CHILD_SCHEMA, WF_HOTKEY_PATH);
    if (ck) {
        if (enabled) {
            char *exe = g_file_read_link("/proc/self/exe", NULL);
            if (!exe) exe = g_strdup("winferry-control");
            char *qexe = g_shell_quote(exe);
            char *cmd = g_strdup_printf("%s --launch-hotkey", qexe);
            g_settings_set_string(ck, "name", "WinFerry 快捷键启动");
            g_settings_set_string(ck, "command", cmd);
            g_settings_set_string(ck, "binding", c->settings.hotkey_accel);
            g_free(cmd); g_free(qexe); g_free(exe);
        } else {
            g_settings_reset(ck, "binding");
            g_settings_reset(ck, "command");
            g_settings_reset(ck, "name");
        }
        g_object_unref(ck);
    }
    g_settings_sync();
    g_object_unref(mk);
    if (verbose) {
        if (enabled)
            control_append_log(c, "已注册全局快捷键: %s → %s", c->settings.hotkey_accel,
                               c->settings.hotkey_app_name ? c->settings.hotkey_app_name : c->settings.hotkey_app_lnk);
        else
            control_append_log(c, "已关闭全局快捷键启动");
    }
    return TRUE;
}

static gboolean is_client_cmdline(const char *cmd) {
    if (!cmd || !*cmd) return FALSE;
    /* Check argv[0]'s basename so an unrelated process that merely mentions
     * "winferry-client" in an argument is never mistaken for a forwarding client. */
    size_t n = strcspn(cmd, " ");
    char *first = g_strndup(cmd, n);
    char *base = g_path_get_basename(first);
    gboolean ok = g_str_has_prefix(base, "winferry-client");
    g_free(base);
    g_free(first);
    return ok;
}

/* Older/manual clients (or hotkey launches racing with the GUI) may not be recorded in
 * client.pid. Scan /proc as a fallback so the control center never leaves an untracked
 * client consuming the guest rings next to a newly spawned managed client. */
static GArray *find_running_clients(void) {
    GArray *pids = g_array_new(FALSE, FALSE, sizeof(pid_t));
    GDir *dir = g_dir_open("/proc", 0, NULL);
    if (!dir) return pids;
    const char *name;
    pid_t self = getpid();
    while ((name = g_dir_read_name(dir)) != NULL) {
        char *end = NULL;
        long v = strtol(name, &end, 10);
        if (!end || *end || v <= 0 || v > INT_MAX) continue;
        pid_t pid = (pid_t)v;
        if (pid == self || !wf_pid_alive(pid)) continue;
        char *cmd = wf_proc_cmdline(pid);
        if (is_client_cmdline(cmd)) g_array_append_val(pids, pid);
        g_free(cmd);
    }
    g_dir_close(dir);
    return pids;
}

gboolean control_is_managed_client_running(Control *c, char **out_cmdline) {
    (void)c;
    char *pid_path = wf_client_pid_path();
    pid_t recorded = 0;
    gboolean ok = FALSE;
    if (wf_read_pid_file(pid_path, &recorded) && recorded > 0 && wf_pid_alive(recorded)) {
        char *cmd = wf_proc_cmdline(recorded);
        if (is_client_cmdline(cmd)) {
            ok = TRUE;
            if (out_cmdline) *out_cmdline = cmd; else g_free(cmd);
            g_free(pid_path);
            return TRUE;
        }
        g_free(cmd);
    }
    if (!ok) {
        GArray *pids = find_running_clients();
        if (pids->len > 0) {
            pid_t pid = g_array_index(pids, pid_t, 0);
            char *cmd = wf_proc_cmdline(pid);
            if (is_client_cmdline(cmd)) {
                ok = TRUE;
                /* Adopt the unmanaged instance so later stop/restart operations target it. */
                wf_write_pid_file(pid_path, pid);
                if (out_cmdline) *out_cmdline = cmd; else g_free(cmd);
            } else {
                g_free(cmd);
            }
        }
        g_array_free(pids, TRUE);
    }
    g_free(pid_path);
    return ok;
}

void control_stop_managed_client(Control *c) {
    char *pid_path = wf_client_pid_path();
    GArray *pids = g_array_new(FALSE, FALSE, sizeof(pid_t));
    pid_t pid = 0;
    if (wf_read_pid_file(pid_path, &pid) && pid > 0 && wf_pid_alive(pid)) {
        char *cmd = wf_proc_cmdline(pid);
        if (is_client_cmdline(cmd)) g_array_append_val(pids, pid);
        g_free(cmd);
    }
    GArray *found = find_running_clients();
    for (guint i = 0; i < found->len; i++) {
        pid_t p = g_array_index(found, pid_t, i);
        gboolean dup = FALSE;
        for (guint j = 0; j < pids->len; j++)
            if (g_array_index(pids, pid_t, j) == p) { dup = TRUE; break; }
        if (!dup) g_array_append_val(pids, p);
    }
    g_array_free(found, TRUE);
    for (guint i = 0; i < pids->len; i++) {
        pid_t p = g_array_index(pids, pid_t, i);
        if (!wf_pid_alive(p)) continue;
        kill(p, SIGTERM);
        for (int k = 0; k < 20; k++) {
            if (!wf_pid_alive(p)) break;
            g_usleep(50 * 1000);
        }
        if (wf_pid_alive(p)) kill(p, SIGKILL);
        control_append_log(c, "已停止 WinFerry 转发客户端 (pid %d)", (int)p);
    }
    g_array_free(pids, TRUE);
    unlink(pid_path);
    g_free(pid_path);
}

static char *find_client_binary(Control *c) {
    GPtrArray *cands = g_ptr_array_new_with_free_func(g_free);
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (exe) {
        char *dir = g_path_get_dirname(exe);
        g_ptr_array_add(cands, g_build_filename(dir, "winferry-client", NULL));
        g_free(dir);
        g_free(exe);
    }
    if (c->settings.repo_dir) {
        g_ptr_array_add(cands, g_build_filename(c->settings.repo_dir, "linux", "build", "client", "winferry-client", NULL));
        g_ptr_array_add(cands, g_build_filename(c->settings.repo_dir, "linux", "build", "winferry-client", NULL));
        g_ptr_array_add(cands, g_build_filename(c->settings.repo_dir, "build", "winferry-client", NULL));
    }
    char *home_bin = wf_home_subpath(".local/bin/winferry-client");
    g_ptr_array_add(cands, home_bin);
    for (guint i = 0; i < cands->len; i++) {
        const char *p = g_ptr_array_index(cands, i);
        if (g_file_test(p, G_FILE_TEST_IS_EXECUTABLE)) {
            char *ret = g_strdup(p);
            g_ptr_array_free(cands, TRUE);
            return ret;
        }
    }
    g_ptr_array_free(cands, TRUE);
    char *found = g_find_program_in_path("winferry-client");
    return found ? found : NULL;
}

void control_update_hints(Control *c) {
    if (c->app_hint_label) {
        const char *titlebar = c->settings.windows_titlebar ? "原生 Windows 标题栏" : "Linux 原生标题栏";
        char *hint = c->settings.use_winferry
            ? g_strdup_printf("VM: %s · %s%s", c->settings.domain ? c->settings.domain : "?",
                              titlebar, c->settings.forward_all_windows ? " · 转发所有窗口" : "")
            : g_strdup_printf("VM: %s · 窗口直通已关闭", c->settings.domain ? c->settings.domain : "?");
        gtk_label_set_text(GTK_LABEL(c->app_hint_label), hint);
        g_free(hint);
    }
    if (c->forward_switch) {
        c->updating_ui = TRUE;
        gtk_check_button_set_active(GTK_CHECK_BUTTON(c->forward_switch), c->settings.use_winferry);
        gtk_check_button_set_label(GTK_CHECK_BUTTON(c->forward_switch),
                                   c->settings.use_winferry ? "窗口直通：开" : "窗口直通：关");
        c->updating_ui = FALSE;
    }
}

gboolean control_ensure_client_running(Control *c) {
    if (!c->settings.use_winferry) return TRUE;
    char *cmdline = NULL;
    gboolean running = control_is_managed_client_running(c, &cmdline);
    gboolean has_titlebar = cmdline && strstr(cmdline, "--windows-titlebar") != NULL;
    gboolean has_forward_all = cmdline && strstr(cmdline, "--forward-all") != NULL;
    if (running && has_titlebar == c->settings.windows_titlebar &&
        has_forward_all == c->settings.forward_all_windows) {
        g_free(cmdline);
        return TRUE;
    }
    g_free(cmdline);
    if (running) control_stop_managed_client(c);

    char *client = find_client_binary(c);
    if (!client) {
        control_append_log(c, "未找到 winferry-client 可执行文件，请先构建 linux 目录并安装到 ~/.local/bin");
        return FALSE;
    }
    char *match_path = wf_match_file_path();
    char *log_path = wf_client_log_path();
    char *qclient = g_shell_quote(client);
    char *qmatch = g_shell_quote(match_path);
    char *qlog = g_shell_quote(log_path);
    char *qdomain = g_shell_quote(c->settings.domain ? c->settings.domain : "win10-phys");
    char *script = g_strdup_printf(
        "export GDK_BACKEND=\"${GDK_BACKEND:-wayland}\"; "
        "if [ \"$GDK_BACKEND\" = \"wayland\" ]; then export WAYLAND_DISPLAY=\"${WAYLAND_DISPLAY:-wayland-0}\"; "
        "export XDG_RUNTIME_DIR=\"${XDG_RUNTIME_DIR:-/run/user/1000}\"; unset DISPLAY; fi; "
        "export GTK_IM_MODULE=\"${GTK_IM_MODULE:-ibus}\"; "
        "export IBUS_ADDRESS=\"${IBUS_ADDRESS:-$(ibus address 2>/dev/null)}\"; "
        "exec %s --match-file %s --domain %s%s%s >> %s 2>&1",
        qclient, qmatch, qdomain,
        c->settings.windows_titlebar ? " --windows-titlebar" : "",
        c->settings.forward_all_windows ? " --forward-all" : "", qlog);
    const char *cwd = c->settings.repo_dir && g_file_test(c->settings.repo_dir, G_FILE_TEST_IS_DIR)
                          ? c->settings.repo_dir : g_get_home_dir();
    pid_t pid = 0;
    gboolean ok = wf_spawn_detached_bash(script, cwd, &pid);
    if (ok) {
        char *pid_path = wf_client_pid_path();
        wf_write_pid_file(pid_path, pid);
        g_free(pid_path);
        control_append_log(c, "已启动 WinFerry 转发客户端 (pid %d, %s%s)", (int)pid,
                           c->settings.windows_titlebar ? "原生 Windows 标题栏" : "Linux 原生标题栏",
                           c->settings.forward_all_windows ? ", 转发所有窗口" : "");
    } else {
        control_append_log(c, "启动 WinFerry 转发客户端失败");
    }
    g_free(script);
    g_free(qclient); g_free(qmatch); g_free(qlog); g_free(qdomain);
    g_free(client); g_free(match_path); g_free(log_path);
    return ok;
}

/* Headless entry point used by the GNOME global shortcut: launch the configured Windows
 * application and make sure the forwarding client is running, without opening a GUI. */
static int hotkey_launch_headless(void) {
    WfSettings s;
    wf_settings_load(&s);
    if (!s.hotkey_app_lnk || !*s.hotkey_app_lnk) {
        fprintf(stderr, "WinFerry hotkey: no application configured\n");
        wf_settings_clear(&s);
        return 1;
    }
    char *title = NULL, *err = NULL;
    const char *domain = s.domain && *s.domain ? s.domain : "win10-phys";
    Control tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.settings = s;
    gboolean prefer_client = FALSE;
    if (s.use_winferry) {
        prefer_client = control_ensure_client_running(&tmp);
        control_add_app_match_terms(&tmp, s.hotkey_app_name ? s.hotkey_app_name : "",
                                    s.hotkey_app_lnk,
                                    s.hotkey_app_target ? s.hotkey_app_target : "", NULL);
    }
    gboolean ok = control_launch_windows_shortcut(domain, s.hotkey_app_lnk, prefer_client,
                                                  &title, &err);
    if (!ok) {
        fprintf(stderr, "WinFerry hotkey launch failed: %s\n", err ? err : "unknown error");
        g_free(title); g_free(err);
        wf_settings_clear(&s);
        return 1;
    }
    if (title && *title)
        control_add_app_match_terms(&tmp, s.hotkey_app_name ? s.hotkey_app_name : "",
                                    s.hotkey_app_lnk,
                                    s.hotkey_app_target ? s.hotkey_app_target : "",
                                    title);
    if (s.use_winferry && !prefer_client && !control_ensure_client_running(&tmp)) ok = FALSE;
    g_free(title); g_free(err);
    wf_settings_clear(&s);
    return ok ? 0 : 1;
}

void control_set_forwarding(Control *c, gboolean enabled) {
    if (c->updating_ui) return;
    if (c->settings.use_winferry == enabled) {
        control_update_hints(c);
        return;
    }
    c->settings.use_winferry = enabled;
    wf_settings_save(&c->settings);
    control_update_hints(c);
    if (enabled) {
        control_append_log(c, "窗口直通已开启");
        control_set_status(c, "窗口直通已开启");
        if (!control_ensure_client_running(c)) control_append_log(c, "启动 WinFerry 转发客户端失败");
    } else {
        control_append_log(c, "窗口直通已关闭：停止 WinFerry 转发客户端，只在 Windows 虚拟机界面内显示");
        control_set_status(c, "窗口直通已关闭");
        control_stop_managed_client(c);
    }
    if (c->set_use_winferry) {
        c->updating_ui = TRUE;
        gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_use_winferry), enabled);
        c->updating_ui = FALSE;
    }
}

/* ---------------- settings page ---------------- */

static void on_settings_save(GtkButton *btn, gpointer data) {
    (void)btn;
    Control *c = data;
    const char *hk_lnk = c->set_hotkey_app
        ? gtk_combo_box_get_active_id(GTK_COMBO_BOX(c->set_hotkey_app)) : NULL;
    const char *hk_accel_raw = c->set_hotkey_entry
        ? gtk_editable_get_text(GTK_EDITABLE(c->set_hotkey_entry)) : "";
    char *hk_accel = g_strstrip(g_strdup(hk_accel_raw ? hk_accel_raw : ""));
    gboolean hk_on = c->set_hotkey_enable && gtk_check_button_get_active(GTK_CHECK_BUTTON(c->set_hotkey_enable));
    if (hk_on && ((!hk_lnk || !*hk_lnk) || !hotkey_accel_valid(hk_accel))) {
        control_append_log(c, "快捷键设置无效：请选择应用并录制包含 Ctrl/Alt/Super 等修饰键的快捷键");
        show_settings_alert(c, "快捷键设置无效",
                            "请选择要启动的应用，并录制一个包含 Ctrl、Alt 或 Super 等修饰键的快捷键（例如 Control+Alt+K）。");
        g_free(hk_accel);
        return;
    }
    gboolean had_hk = c->settings.hotkey_enabled;
    WfSettings old;
    wf_settings_defaults(&old);
    old.domain = g_strdup(c->settings.domain);
    old.repo_dir = g_strdup(c->settings.repo_dir);
    old.use_winferry = c->settings.use_winferry;
    old.windows_titlebar = c->settings.windows_titlebar;
    old.forward_all_windows = c->settings.forward_all_windows;
    old.minimize_on_launch = c->settings.minimize_on_launch;

    const char *domain = gtk_editable_get_text(GTK_EDITABLE(c->set_domain));
    const char *repo = gtk_editable_get_text(GTK_EDITABLE(c->set_repo));
    if (!*domain) domain = "win10-phys";
    g_free(c->settings.domain); c->settings.domain = g_strdup(domain);
    g_free(c->settings.repo_dir); c->settings.repo_dir = g_strdup(repo);
    c->settings.use_winferry = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->set_use_winferry));
    c->settings.windows_titlebar = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->set_titlebar));
    c->settings.forward_all_windows = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->set_forward_all));
    c->settings.minimize_on_launch = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->set_minimize));

    c->settings.hotkey_enabled = hk_on;
    g_free(c->settings.hotkey_accel);
    c->settings.hotkey_accel = g_strdup(hk_accel);
    if (hk_lnk && *hk_lnk) {
        AppInfo *sel = NULL;
        for (guint i = 0; i < c->apps->len; i++) {
            AppInfo *a = g_ptr_array_index(c->apps, i);
            if (!strcmp(a->lnk, hk_lnk)) { sel = a; break; }
        }
        if (sel) {
            g_free(c->settings.hotkey_app_name); c->settings.hotkey_app_name = g_strdup(sel->name);
            g_free(c->settings.hotkey_app_target); c->settings.hotkey_app_target = g_strdup(sel->target);
            g_free(c->settings.hotkey_app_lnk); c->settings.hotkey_app_lnk = g_strdup(sel->lnk);
        } else if (!c->settings.hotkey_app_lnk || strcmp(c->settings.hotkey_app_lnk, hk_lnk) != 0) {
            g_free(c->settings.hotkey_app_name); c->settings.hotkey_app_name = g_strdup(hk_lnk);
            g_free(c->settings.hotkey_app_target); c->settings.hotkey_app_target = g_strdup("");
            g_free(c->settings.hotkey_app_lnk); c->settings.hotkey_app_lnk = g_strdup(hk_lnk);
        }
    }
    g_free(hk_accel);
    wf_settings_save(&c->settings);
    control_update_hints(c);
    control_append_log(c, "设置已保存");
    hotkey_apply_gnome(c, hk_on || had_hk);

    gboolean was_running = control_is_managed_client_running(c, NULL);
    gboolean turned_on = !old.use_winferry && c->settings.use_winferry;
    gboolean turned_off = old.use_winferry && !c->settings.use_winferry;
    gboolean opts_changed = old.windows_titlebar != c->settings.windows_titlebar ||
                            old.forward_all_windows != c->settings.forward_all_windows ||
                            g_strcmp0(old.repo_dir, c->settings.repo_dir) != 0 ||
                            g_strcmp0(old.domain, c->settings.domain) != 0;
    if (turned_off) {
        control_append_log(c, "窗口直通已关闭");
        control_stop_managed_client(c);
        control_set_status(c, "窗口直通已关闭");
    } else if (c->settings.use_winferry && (turned_on || (opts_changed && was_running))) {
        if (was_running) control_stop_managed_client(c);
        if (control_ensure_client_running(c))
            control_append_log(c, turned_on ? "窗口直通已开启" : "已按新设置重启 WinFerry 转发客户端");
    }
    if (g_strcmp0(old.domain, c->settings.domain) != 0) {
        if (c->usb_domain) {
            gtk_editable_set_text(GTK_EDITABLE(c->usb_domain), c->settings.domain);
            control_usb_refresh(c, TRUE);
        }
        control_apps_refresh(c);
    }
    wf_settings_clear(&old);
}

static gboolean is_modifier_keyval(guint keyval) {
    switch (keyval) {
    case GDK_KEY_Control_L: case GDK_KEY_Control_R:
    case GDK_KEY_Shift_L: case GDK_KEY_Shift_R:
    case GDK_KEY_Alt_L: case GDK_KEY_Alt_R:
    case GDK_KEY_Super_L: case GDK_KEY_Super_R:
    case GDK_KEY_Meta_L: case GDK_KEY_Meta_R:
    case GDK_KEY_Hyper_L: case GDK_KEY_Hyper_R:
    case GDK_KEY_Caps_Lock: case GDK_KEY_Num_Lock:
        return TRUE;
    default:
        return FALSE;
    }
}

static void hotkey_cancel_capture(Control *c) {
    c->hotkey_capturing = FALSE;
    if (c->set_hotkey_record) gtk_button_set_label(GTK_BUTTON(c->set_hotkey_record), "录制快捷键");
}

static gboolean on_hotkey_key_pressed(GtkEventControllerKey *controller, guint keyval,
                                      guint keycode, GdkModifierType state, gpointer data) {
    (void)controller; (void)keycode;
    Control *c = data;
    if (!c || !c->hotkey_capturing) return FALSE;
    if (keyval == GDK_KEY_Escape) {
        hotkey_cancel_capture(c);
        return TRUE;
    }
    if (is_modifier_keyval(keyval)) return TRUE;
    GdkModifierType mods = state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK |
                                    GDK_SUPER_MASK | GDK_META_MASK);
    if (mods == 0 && !(keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F35)) {
        if (c->set_hotkey_record)
            gtk_button_set_label(GTK_BUTTON(c->set_hotkey_record), "需 Ctrl/Alt/Super+键，Esc 取消");
        return TRUE;
    }
    GString *acc = g_string_new(NULL);
    if (mods & GDK_CONTROL_MASK) g_string_append(acc, "<Control>");
    if (mods & GDK_ALT_MASK) g_string_append(acc, "<Alt>");
    if (mods & GDK_SHIFT_MASK) g_string_append(acc, "<Shift>");
    if (mods & GDK_SUPER_MASK) g_string_append(acc, "<Super>");
    if (mods & GDK_META_MASK) g_string_append(acc, "<Meta>");
    guint lower = gdk_keyval_to_lower(keyval);
    const char *name = gdk_keyval_name(lower);
    if (!name || !*name) name = gdk_keyval_name(keyval);
    if (!name || !*name) { g_string_free(acc, TRUE); return TRUE; }
    g_string_append(acc, name);
    if (hotkey_accel_valid(acc->str)) {
        gtk_editable_set_text(GTK_EDITABLE(c->set_hotkey_entry), acc->str);
        if (c->set_hotkey_enable) gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_hotkey_enable), TRUE);
        hotkey_cancel_capture(c);
    }
    g_string_free(acc, TRUE);
    return TRUE;
}

static void on_hotkey_record_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    Control *c = data;
    if (c->hotkey_capturing) {
        hotkey_cancel_capture(c);
        return;
    }
    c->hotkey_capturing = TRUE;
    gtk_button_set_label(GTK_BUTTON(c->set_hotkey_record), "请按快捷键…（Esc 取消）");
}

static GtkWidget *settings_page_new(Control *c) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(page, 18);
    gtk_widget_set_margin_start(page, 22);
    gtk_widget_set_margin_end(page, 22);
    gtk_widget_set_margin_bottom(page, 18);

    GtkWidget *title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title), "<b>首选项</b>");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(page), title);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
    gtk_box_append(GTK_BOX(page), grid);

    GtkWidget *l1 = gtk_label_new("Windows 虚拟机名:");
    gtk_widget_set_halign(l1, GTK_ALIGN_START);
    c->set_domain = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(c->set_domain), c->settings.domain ? c->settings.domain : "win10-phys");
    gtk_widget_set_hexpand(c->set_domain, TRUE);
    gtk_grid_attach(GTK_GRID(grid), l1, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), c->set_domain, 1, 0, 1, 1);

    GtkWidget *l2 = gtk_label_new("WinFerry 项目目录:");
    gtk_widget_set_halign(l2, GTK_ALIGN_START);
    c->set_repo = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(c->set_repo), c->settings.repo_dir ? c->settings.repo_dir : "");
    gtk_widget_set_hexpand(c->set_repo, TRUE);
    gtk_grid_attach(GTK_GRID(grid), l2, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), c->set_repo, 1, 1, 1, 1);

    c->set_use_winferry = gtk_check_button_new_with_label("启用窗口直通（启动软件时打开独立 WinFerry 窗口）");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_use_winferry), c->settings.use_winferry);
    gtk_box_append(GTK_BOX(page), c->set_use_winferry);
    c->set_titlebar = gtk_check_button_new_with_label("启用原生 Windows 标题栏（无边框，直接显示 Windows 标题栏）");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_titlebar), c->settings.windows_titlebar);
    gtk_box_append(GTK_BOX(page), c->set_titlebar);
    c->set_forward_all = gtk_check_button_new_with_label("直接转发所有 Windows 窗口（忽略应用匹配关键字）");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_forward_all), c->settings.forward_all_windows);
    gtk_widget_set_tooltip_text(c->set_forward_all,
        "开启后，Windows 中所有普通顶层窗口都会直接显示为独立的 WinFerry Linux 窗口，无需匹配应用列表关键字。");
    gtk_box_append(GTK_BOX(page), c->set_forward_all);
    c->set_minimize = gtk_check_button_new_with_label("启动软件后最小化控制中心");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_minimize), c->settings.minimize_on_launch);
    gtk_box_append(GTK_BOX(page), c->set_minimize);

    GtkWidget *note = gtk_label_new("修改标题栏模式、全部窗口转发开关或虚拟机名后，已运行的 WinFerry 转发客户端会自动重启以应用新设置。");
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_widget_add_css_class(note, "dim-label");
    gtk_box_append(GTK_BOX(page), note);

    GtkWidget *hk_title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(hk_title), "<b>快捷键启动</b>");
    gtk_widget_set_halign(hk_title, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(page), hk_title);

    c->set_hotkey_enable = gtk_check_button_new_with_label("启用全局快捷键启动选定应用");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(c->set_hotkey_enable), c->settings.hotkey_enabled);
    gtk_box_append(GTK_BOX(page), c->set_hotkey_enable);

    GtkWidget *hk_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(hk_grid), 8);
    gtk_grid_set_column_spacing(GTK_GRID(hk_grid), 12);
    GtkWidget *hk_l1 = gtk_label_new("启动应用:");
    gtk_widget_set_halign(hk_l1, GTK_ALIGN_START);
    c->set_hotkey_app = gtk_combo_box_text_new();
    gtk_widget_set_hexpand(c->set_hotkey_app, TRUE);
    gtk_widget_set_tooltip_text(c->set_hotkey_app, "选择按下全局快捷键时要启动的 Windows 应用");
    gtk_grid_attach(GTK_GRID(hk_grid), hk_l1, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(hk_grid), c->set_hotkey_app, 1, 0, 1, 1);

    GtkWidget *hk_l2 = gtk_label_new("快捷键:");
    gtk_widget_set_halign(hk_l2, GTK_ALIGN_START);
    GtkWidget *hk_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    c->set_hotkey_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(c->set_hotkey_entry), "<Control><Alt>k");
    gtk_editable_set_text(GTK_EDITABLE(c->set_hotkey_entry), c->settings.hotkey_accel ? c->settings.hotkey_accel : "");
    gtk_widget_set_hexpand(c->set_hotkey_entry, TRUE);
    gtk_widget_set_tooltip_text(c->set_hotkey_entry, "GNOME 快捷键格式，例如 <Control><Alt>k；可点击右侧按钮录制");
    gtk_box_append(GTK_BOX(hk_hbox), c->set_hotkey_entry);
    c->set_hotkey_record = gtk_button_new_with_label("录制快捷键");
    g_signal_connect(c->set_hotkey_record, "clicked", G_CALLBACK(on_hotkey_record_clicked), c);
    gtk_box_append(GTK_BOX(hk_hbox), c->set_hotkey_record);
    gtk_grid_attach(GTK_GRID(hk_grid), hk_l2, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(hk_grid), hk_hbox, 1, 1, 1, 1);
    gtk_box_append(GTK_BOX(page), hk_grid);

    GtkWidget *hk_note = gtk_label_new("全局快捷键通过 GNOME 自定义快捷键实现，即使控制中心未打开也能启动所选应用；示例：<Control><Alt>k。");
    gtk_widget_set_halign(hk_note, GTK_ALIGN_START);
    gtk_label_set_wrap(GTK_LABEL(hk_note), TRUE);
    gtk_widget_add_css_class(hk_note, "dim-label");
    gtk_box_append(GTK_BOX(page), hk_note);
    control_apps_update_hotkey_choices(c);

    GtkWidget *save = gtk_button_new_with_label("保存设置");
    gtk_widget_set_halign(save, GTK_ALIGN_START);
    g_signal_connect(save, "clicked", G_CALLBACK(on_settings_save), c);
    gtk_box_append(GTK_BOX(page), save);
    return page;
}

/* ---------------- application actions / shell ---------------- */

static void action_app_refresh(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    control_apps_refresh(data);
}

static void action_client_restart(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Control *c = data;
    if (!c->settings.use_winferry) {
        control_append_log(c, "窗口直通已关闭，请先打开主界面的“窗口直通”开关");
        control_set_status(c, "窗口直通当前已关闭");
        return;
    }
    control_stop_managed_client(c);
    if (control_ensure_client_running(c)) control_append_log(c, "已重启 WinFerry 转发客户端");
}

static void action_client_stop(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Control *c = data;
    control_stop_managed_client(c);
    control_append_log(c, "已关闭 WinFerry 转发客户端");
}

static void action_win_settings(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Control *c = data;
    if (c->notebook) gtk_notebook_set_current_page(GTK_NOTEBOOK(c->notebook), 2);
}

static void action_win_quit(GSimpleAction *a, GVariant *p, gpointer data) {
    (void)a; (void)p;
    Control *c = data;
    g_application_quit(G_APPLICATION(c->gtk_app));
}

static gboolean initial_refresh_cb(gpointer data) {
    Control *c = data;
    control_apps_refresh(c);
    return G_SOURCE_REMOVE;
}

static void on_activate(GtkApplication *app, gpointer data) {
    Control *c = data;
    c->gtk_app = app;
    wf_settings_load(&c->settings);
    if (c->cli_domain && *c->cli_domain) {
        g_free(c->settings.domain);
        c->settings.domain = g_strdup(c->cli_domain);
    }
    /* Persist migrated settings immediately so a later USB page write cannot leave the
     * unified config with only a [usb] section. */
    wf_settings_save(&c->settings);

    static const GActionEntry actions[] = {
        { .name = "refresh", .activate = action_app_refresh },
        { .name = "restart-client", .activate = action_client_restart },
        { .name = "stop-client", .activate = action_client_stop },
        { .name = "settings", .activate = action_win_settings },
        { .name = "quit", .activate = action_win_quit },
    };
    g_action_map_add_action_entries(G_ACTION_MAP(app), actions, G_N_ELEMENTS(actions), c);

    c->window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(c->window, "WinFerry 控制中心");
    gtk_window_set_default_size(c->window, 1120, 720);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(c->window, root);

    GtkWidget *header = gtk_header_bar_new();
    GtkWidget *htitle = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(htitle), "<b>WinFerry 控制中心</b>");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), htitle);
    GMenu *menu = g_menu_new();
    g_menu_append(menu, "刷新软件列表", "app.refresh");
    g_menu_append(menu, "重启转发客户端", "app.restart-client");
    g_menu_append(menu, "关闭转发客户端", "app.stop-client");
    GMenu *sect = g_menu_new();
    g_menu_append(sect, "首选项", "app.settings");
    g_menu_append(sect, "退出", "app.quit");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(sect));
    GtkWidget *menu_btn = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_btn), "open-menu-symbolic");
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu_btn), G_MENU_MODEL(menu));
    gtk_widget_set_tooltip_text(menu_btn, "菜单");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), menu_btn);
    gtk_window_set_titlebar(c->window, header);
    g_object_unref(sect);
    g_object_unref(menu);

    c->notebook = gtk_notebook_new();
    gtk_widget_set_vexpand(c->notebook, TRUE);
    gtk_box_append(GTK_BOX(root), c->notebook);

    c->apps_page = control_apps_page_new(c);
    gtk_notebook_append_page(GTK_NOTEBOOK(c->notebook), c->apps_page, gtk_label_new("应用"));
    c->usb_page = control_usb_page_new(c);
    gtk_notebook_append_page(GTK_NOTEBOOK(c->notebook), c->usb_page, gtk_label_new("USB 直通"));
    GtkWidget *settings = settings_page_new(c);
    gtk_notebook_append_page(GTK_NOTEBOOK(c->notebook), settings, gtk_label_new("设置"));

    c->status_label = gtk_label_new("就绪");
    gtk_widget_set_halign(c->status_label, GTK_ALIGN_START);
    gtk_widget_set_margin_start(c->status_label, 10);
    gtk_widget_set_margin_end(c->status_label, 10);
    gtk_widget_set_margin_top(c->status_label, 4);
    gtk_widget_set_margin_bottom(c->status_label, 4);
    gtk_box_append(GTK_BOX(root), c->status_label);

    GtkWidget *log_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(log_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(log_scroll, -1, 120);
    c->log_view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(c->log_view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(c->log_view), FALSE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(c->log_view), GTK_WRAP_WORD_CHAR);
    c->log_buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(c->log_view));
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(log_scroll), c->log_view);
    gtk_box_append(GTK_BOX(root), log_scroll);

    control_update_hints(c);
    control_append_log(c, "控制中心已启动，虚拟机: %s", c->settings.domain ? c->settings.domain : "?");
    GtkEventController *hotkey_keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(hotkey_keys, GTK_PHASE_CAPTURE);
    g_signal_connect(hotkey_keys, "key-pressed", G_CALLBACK(on_hotkey_key_pressed), c);
    gtk_widget_add_controller(GTK_WIDGET(c->window), hotkey_keys);
    hotkey_apply_gnome(c, FALSE);
    gtk_window_present(c->window);
    if (c->settings.use_winferry && !control_ensure_client_running(c))
        control_append_log(c, "启动 WinFerry 转发客户端失败");
    g_timeout_add(180, initial_refresh_cb, c);
}

int main(int argc, char **argv) {
    wf_log_init("winferry-control");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--launch-hotkey")) return hotkey_launch_headless();
    }
    Control *c = g_new0(Control, 1);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--search") && i + 1 < argc) c->cli_search = g_strdup(argv[++i]);
        else if (!strcmp(argv[i], "--domain") && i + 1 < argc) {
            c->cli_domain = g_strdup(argv[++i]);
        }
    }
    GtkApplication *app = gtk_application_new("org.winferry.Control", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), c);
    char *gargv[] = { argv[0], NULL };
    int rc = g_application_run(G_APPLICATION(app), 1, gargv);
    g_object_unref(app);
    return rc;
}
