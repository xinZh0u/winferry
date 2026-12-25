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

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

static gboolean is_client_cmdline(const char *cmd) {
    return cmd && strstr(cmd, "winferry-client") != NULL;
}

gboolean control_is_managed_client_running(Control *c, char **out_cmdline) {
    (void)c;
    char *pid_path = wf_client_pid_path();
    pid_t pid = 0;
    gboolean ok = FALSE;
    if (wf_read_pid_file(pid_path, &pid) && wf_pid_alive(pid)) {
        char *cmd = wf_proc_cmdline(pid);
        if (is_client_cmdline(cmd)) {
            ok = TRUE;
            if (out_cmdline) *out_cmdline = cmd; else g_free(cmd);
        } else {
            g_free(cmd);
        }
    }
    g_free(pid_path);
    return ok;
}

void control_stop_managed_client(Control *c) {
    char *pid_path = wf_client_pid_path();
    pid_t pid = 0;
    if (wf_read_pid_file(pid_path, &pid) && wf_pid_alive(pid)) {
        char *cmd = wf_proc_cmdline(pid);
        if (is_client_cmdline(cmd)) {
            kill(pid, SIGTERM);
            for (int i = 0; i < 20; i++) {
                if (!wf_pid_alive(pid)) break;
                g_usleep(50 * 1000);
            }
            if (wf_pid_alive(pid)) kill(pid, SIGKILL);
            control_append_log(c, "已停止 WinFerry 转发客户端 (pid %d)", (int)pid);
        }
        g_free(cmd);
    }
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
    wf_settings_save(&c->settings);
    control_update_hints(c);
    control_append_log(c, "设置已保存");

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
    gtk_window_present(c->window);
    g_timeout_add(180, initial_refresh_cb, c);
}

int main(int argc, char **argv) {
    wf_log_init("winferry-control");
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
