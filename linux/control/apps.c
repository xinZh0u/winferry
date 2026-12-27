/* Apps page: enumerate Windows Start Menu shortcuts and curated built-in Windows tools through
 * QGA, filter/search, launch them in the interactive Windows session, update the match-term
 * file and manage the forwarding client.
 *
 * Listing is performed by WF_PS_LIST_APPS (all user Start Menu roots + built-in shortcuts).
 * Launching runs through a worker thread so the GTK main loop stays responsive while an
 * elevated helper waits for the GUI process to create its window; results are delivered by
 * g_idle_add(). The selected shortcut path and arguments remain the single source of truth.
 */
#include "control.h"
#include "scripts_generated.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static void app_info_free(gpointer p) {
    AppInfo *a = p;
    if (!a) return;
    g_free(a->name); g_free(a->lnk); g_free(a->target); g_free(a->args);
    g_free(a->workdir); g_free(a->description); g_free(a->folder);
    g_free(a);
}

static char *replace_first(const char *src, const char *needle, const char *repl) {
    const char *pos = strstr(src, needle);
    if (!pos) return g_strdup(src);
    GString *sb = g_string_new_len(src, pos - src);
    g_string_append(sb, repl);
    g_string_append(sb, pos + strlen(needle));
    return g_string_free(sb, FALSE);
}

static char *base64_utf8(const char *s) {
    return g_base64_encode((const guchar *)s, strlen(s));
}

static void show_error_async(Control *c, const char *title, const char *detail) {
    const char *raw = detail ? detail : "未知错误";
    char *msg = wf_text_to_utf8(raw, strlen(raw));
    g_strstrip(msg);
    if (strlen(msg) > 1200) {
        /* Keep the dialog readable even if a guest tool prints a wall of diagnostic text. */
        char *cut = g_utf8_substring(msg, 0, g_utf8_strlen(msg, 1200));
        g_free(msg);
        msg = g_strconcat(cut, "\n…", NULL);
        g_free(cut);
    }
    GtkAlertDialog *dlg = gtk_alert_dialog_new("%s", title);
    gtk_alert_dialog_set_detail(dlg, msg);
    gtk_alert_dialog_show(dlg, c->window);
    g_object_unref(dlg);
    g_free(msg);
}

static int cmp_apps(gconstpointer pa, gconstpointer pb) {
    const AppInfo *a = *(AppInfo * const *)pa;
    const AppInfo *b = *(AppInfo * const *)pb;
    int r = g_utf8_collate(a->name, b->name);
    return r ? r : g_utf8_collate(a->lnk, b->lnk);
}

/* Run WF_PS_LIST_APPS via QGA, decode the base64 JSON array, filter unsupported targets, and
 * populate a sorted GPtrArray of AppInfo. Ownership of every AppInfo moves to the caller. */
static gboolean fetch_windows_apps(Control *c, const char *domain, GPtrArray *apps, char **error) {
    char *out = NULL, *e = NULL;
    if (!wf_qga_exec_powershell(domain, WF_PS_LIST_APPS, &out, &e, 15000)) {
        if (error) *error = e ? e : g_strdup("PowerShell 执行失败");
        else g_free(e);
        g_free(out);
        return FALSE;
    }
    g_strstrip(out);
    gsize jlen = 0;
    guchar *jbytes = g_base64_decode(out, &jlen);
    g_free(out);
    GError *perr = NULL;
    WfJson *root = wf_json_parse((const char *)jbytes, (gssize)jlen, &perr);
    g_free(jbytes);
    if (!root) {
        if (error) *error = g_strdup_printf("解析软件列表 JSON 失败: %s", perr ? perr->message : "parse error");
        g_clear_error(&perr);
        return FALSE;
    }
    WfJson *arr = root;
    WfJson *single = NULL;
    if (root->type == WF_JSON_OBJECT) { single = root; arr = NULL; }
    guint count = (root->type == WF_JSON_ARRAY) ? wf_json_array_len(root) : 1;
    static const char *allowed[] = { "exe", "com", "bat", "cmd", "msc", "cpl" };
    for (guint i = 0; i < count; i++) {
        WfJson *o = arr ? wf_json_array_get(arr, i) : single;
        if (!o || o->type != WF_JSON_OBJECT) continue;
        AppInfo *a = g_new0(AppInfo, 1);
        a->name = g_strstrip(g_strdup(wf_json_get_string(o, "name", "")));
        a->lnk = g_strstrip(g_strdup(wf_json_get_string(o, "lnk", "")));
        a->target = g_strstrip(g_strdup(wf_json_get_string(o, "target", "")));
        a->args = g_strstrip(g_strdup(wf_json_get_string(o, "args", "")));
        a->workdir = g_strstrip(g_strdup(wf_json_get_string(o, "workdir", "")));
        a->description = g_strstrip(g_strdup(wf_json_get_string(o, "description", "")));
        a->folder = g_strstrip(g_strdup(wf_json_get_string(o, "folder", "")));
        const char *dot = strrchr(a->target, '.');
        char *ext = dot ? g_ascii_strdown(dot + 1, -1) : g_strdup("");
        gboolean ok_ext = FALSE;
        for (size_t k = 0; k < G_N_ELEMENTS(allowed); k++)
            if (!strcmp(ext, allowed[k])) { ok_ext = TRUE; break; }
        g_free(ext);
        if (!*a->name || !*a->lnk || !*a->target || !ok_ext) { app_info_free(a); continue; }
        g_ptr_array_add(apps, a);
    }
    wf_json_free(root);
    g_ptr_array_sort(apps, cmp_apps);
    (void)c;
    return TRUE;
}

static gboolean app_matches_filter(const AppInfo *a, const char *query_lower) {
    if (!query_lower || !*query_lower) return TRUE;
    char *hay = g_strdup_printf("%s %s %s %s %s", a->name, a->target, a->folder, a->description, a->lnk);
    char *low = g_ascii_strdown(hay, -1);
    gboolean hit = strstr(low, query_lower) != NULL;
    g_free(low); g_free(hay);
    return hit;
}

static void on_row_click(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data);

static void update_app_count(Control *c, guint shown) {
    if (!c->app_count_label) return;
    char *t = g_strdup_printf("显示 %u / 共 %u 个软件", shown, c->apps->len);
    gtk_label_set_text(GTK_LABEL(c->app_count_label), t);
    g_free(t);
}

static void rebuild_app_list(Control *c) {
    if (!c->app_list) return;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(c->app_list)))
        gtk_list_box_remove(GTK_LIST_BOX(c->app_list), child);
    c->selected_app = NULL;
    const char *q = c->app_search ? gtk_editable_get_text(GTK_EDITABLE(c->app_search)) : "";
    char *ql = g_ascii_strdown(q ? q : "", -1);
    g_strstrip(ql);
    guint shown = 0;
    for (guint i = 0; i < c->apps->len; i++) {
        AppInfo *a = g_ptr_array_index(c->apps, i);
        if (!app_matches_filter(a, ql)) continue;
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *grid = gtk_grid_new();
        gtk_grid_set_column_spacing(GTK_GRID(grid), 14);
        gtk_widget_set_margin_start(grid, 8);
        gtk_widget_set_margin_end(grid, 8);
        gtk_widget_set_margin_top(grid, 3);
        gtk_widget_set_margin_bottom(grid, 3);

        GtkWidget *name = gtk_label_new(a->name);
        gtk_label_set_xalign(GTK_LABEL(name), 0);
        gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
        gtk_label_set_width_chars(GTK_LABEL(name), 26);
        gtk_label_set_max_width_chars(GTK_LABEL(name), 26);
        gtk_widget_set_tooltip_text(name, *a->description ? a->description : a->name);

        char *cmd = g_strdup_printf("%s%s%s", a->target, *a->args ? " " : "", a->args);
        GtkWidget *cmd_l = gtk_label_new(cmd);
        gtk_label_set_xalign(GTK_LABEL(cmd_l), 0);
        gtk_label_set_ellipsize(GTK_LABEL(cmd_l), PANGO_ELLIPSIZE_MIDDLE);
        gtk_widget_set_hexpand(cmd_l, TRUE);
        gtk_widget_set_tooltip_text(cmd_l, cmd);
        g_free(cmd);

        GtkWidget *folder = gtk_label_new(*a->folder ? a->folder : "-");
        gtk_label_set_xalign(GTK_LABEL(folder), 0);
        gtk_label_set_ellipsize(GTK_LABEL(folder), PANGO_ELLIPSIZE_END);
        gtk_label_set_width_chars(GTK_LABEL(folder), 16);
        gtk_label_set_max_width_chars(GTK_LABEL(folder), 16);
        gtk_widget_set_tooltip_text(folder, *a->folder ? a->folder : "-");

        GtkWidget *lnk = gtk_label_new(a->lnk);
        gtk_label_set_xalign(GTK_LABEL(lnk), 0);
        gtk_label_set_ellipsize(GTK_LABEL(lnk), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_width_chars(GTK_LABEL(lnk), 34);
        gtk_label_set_max_width_chars(GTK_LABEL(lnk), 34);
        gtk_widget_set_tooltip_text(lnk, a->lnk);

        gtk_grid_attach(GTK_GRID(grid), name, 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), cmd_l, 1, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), folder, 2, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), lnk, 3, 0, 1, 1);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), grid);
        g_object_set_data(G_OBJECT(row), "app", a);
        GtkGesture *dbl = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(dbl), GDK_BUTTON_PRIMARY);
        g_signal_connect(dbl, "pressed", G_CALLBACK(on_row_click), c);
        gtk_widget_add_controller(grid, GTK_EVENT_CONTROLLER(dbl));
        gtk_list_box_append(GTK_LIST_BOX(c->app_list), row);
        shown++;
    }
    g_free(ql);
    update_app_count(c, shown);
    if (shown > 0)
        gtk_list_box_select_row(GTK_LIST_BOX(c->app_list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(c->app_list), 0));
}

static void on_search_changed(GtkEditable *editable, gpointer data) {
    (void)editable;
    rebuild_app_list(data);
}

static void on_app_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    Control *c = data;
    if (row) c->selected_app = g_object_get_data(G_OBJECT(row), "app");
    else if (c->selected_app) c->selected_app = NULL;
}

static char *strip_exe_ext(const char *target) {
    char *s = g_strdup(target ? target : "");
    char *p = s;
    while (*p == '"' || *p == '\'') p++;
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == '"' || p[len - 1] == '\'')) p[--len] = 0;
    char *slash = strrchr(p, '\\');
    char *slash2 = strrchr(p, '/');
    if (slash2 && (!slash || slash2 > slash)) slash = slash2;
    if (slash) p = slash + 1;
    char *dot = strrchr(p, '.');
    if (dot && dot > p) *dot = 0;
    char *res = g_strstrip(g_strdup(p));
    g_free(s);
    return res;
}

static void add_match_terms(Control *c, GPtrArray *new_terms) {
    char *path = wf_match_file_path();
    GPtrArray *terms = g_ptr_array_new_with_free_func(g_free);
    char *contents = NULL;
    if (g_file_get_contents(path, &contents, NULL, NULL)) {
        char **lines = g_strsplit(contents, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *t = g_ascii_strdown(g_strstrip(lines[i]), -1);
            if (!*t) { g_free(t); continue; }
            gboolean dup = FALSE;
            for (guint j = 0; j < terms->len; j++)
                if (!strcmp(g_ptr_array_index(terms, j), t)) { dup = TRUE; break; }
            if (!dup) g_ptr_array_add(terms, t); else g_free(t);
        }
        g_strfreev(lines);
        g_free(contents);
    }
    for (guint i = 0; i < new_terms->len; i++) {
        char *t = g_ascii_strdown(g_strstrip(g_ptr_array_index(new_terms, i)), -1);
        if (strlen(t) < 2) { g_free(t); continue; }
        gboolean dup = FALSE;
        for (guint j = 0; j < terms->len; j++)
            if (!strcmp(g_ptr_array_index(terms, j), t)) { dup = TRUE; break; }
        if (!dup) g_ptr_array_add(terms, t); else g_free(t);
    }
    GString *out = g_string_new(NULL);
    for (guint i = 0; i < terms->len; i++)
        g_string_append_printf(out, "%s\n", (const char *)g_ptr_array_index(terms, i));
    wf_write_file_atomic(path, out->str, out->len);
    g_string_free(out, TRUE);
    g_ptr_array_free(terms, TRUE);
    g_free(path);
    (void)c;
}

/* Launch a shortcut in the interactive Windows admin session. The inner PowerShell script is
 * wrapped in a temporary scheduled task because QGA commands run in Session 0 and cannot create
 * desktop windows; the outer helper polls for the first new foreground window and returns its
 * title/class/pid. */
/* Fast path: ask the already-running forwarding client to submit the shortcut launch on the
 * agent's shared-memory command ring (the agent runs in the interactive admin session and
 * calls ShellExecuteExW directly). No QGA, Session-0 PowerShell or scheduled task involved. */
static gboolean launch_via_client_socket(const char *lnk, char **error, int *err_out) {
    char *sock_path = wf_client_socket_path();
    int fd = -1;
    if (strlen(sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        g_free(sock_path);
        if (error) *error = g_strdup("client IPC socket path too long");
        return FALSE;
    }
    for (int attempt = 0; attempt < 120; attempt++) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) break;
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, sock_path);
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) break;
        int e = errno;
        close(fd);
        fd = -1;
        if (e != ENOENT && e != ECONNREFUSED) {
            /* Socket exists but refuses connection: wait briefly for the client to finish bind. */
        }
        g_usleep(25 * 1000);
    }
    g_free(sock_path);
    if (fd < 0) {
        if (error) *error = g_strdup("forwarding client IPC socket not ready");
        if (err_out) *err_out = 0;
        return FALSE;
    }
    if (err_out) *err_out = 1;
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    char *line = g_strdup_printf("LAUNCH %s\n", lnk);
    size_t len = strlen(line), off = 0;
    gboolean sent = TRUE;
    while (off < len) {
        ssize_t n = send(fd, line + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) { sent = FALSE; break; }
        off += (size_t)n;
    }
    g_free(line);
    char resp[32] = {0};
    ssize_t rn = sent ? recv(fd, resp, sizeof(resp) - 1, 0) : -1;
    close(fd);
    if (rn > 0 && g_str_has_prefix(resp, "OK")) {
        if (error) *error = NULL;
        return TRUE;
    }
    if (error) *error = g_strdup("forwarding client rejected launch request");
    if (err_out) *err_out = 0;
    return FALSE;
}

gboolean control_launch_windows_shortcut(const char *domain, const char *lnk,
                                         gboolean prefer_agent_client,
                                         char **window_title, char **error) {
    if (window_title) *window_title = NULL;
    if (error) *error = NULL;
    int used_client = 0;
    if (prefer_agent_client) {
        char *cerr = NULL;
        if (launch_via_client_socket(lnk, &cerr, &used_client)) {
            return TRUE;
        }
        if (used_client) {
            /* The client accepted the socket connection but rejected the request; report
             * that instead of falling back to the slow QGA/scheduled-task path. */
            if (error) *error = cerr ? cerr : g_strdup("客户端拒绝启动请求");
            else g_free(cerr);
            return FALSE;
        }
        g_free(cerr);
        /* Socket never became ready (for example the client is still starting): fall back
         * to the legacy QGA/scheduled-task launcher so the application still starts. */
    }
    char *lnk64 = base64_utf8(lnk);
    char *inner = replace_first(WF_PS_LAUNCH_INNER, "%1", lnk64);
    g_free(lnk64);
    char *inner_enc = wf_utf16le_base64(inner);
    g_free(inner);
    char *outer = replace_first(WF_PS_LAUNCH_OUTER, "%1", inner_enc);
    g_free(inner_enc);
    char *out = NULL, *e = NULL;
    gboolean ok = wf_qga_exec_powershell(domain, outer, &out, &e, 28000);
    g_free(outer);
    if (!ok) {
        if (error) *error = e ? e : g_strdup("启动 Windows 软件失败");
        else g_free(e);
        g_free(out);
        return FALSE;
    }
    g_strstrip(out);
    if (out && g_str_has_prefix(out, "ERR:")) {
        if (error) *error = g_strdup(out + 4);
        g_free(out);
        return FALSE;
    }
    if (window_title) *window_title = NULL;
    if (out && *out) {
        gsize jlen = 0;
        guchar *jb = g_base64_decode(out, &jlen);
        WfJson *root = wf_json_parse((const char *)jb, (gssize)jlen, NULL);
        g_free(jb);
        if (root && root->type == WF_JSON_OBJECT && window_title) {
            const char *t = wf_json_get_string(root, "title", "");
            *window_title = g_strdup(t ? t : "");
        }
        wf_json_free(root);
    }
    g_free(out);
    return TRUE;
}

typedef struct {
    Control *c;
    char *name;
    char *lnk;
    char *target;
    char *domain;
    gboolean prefer_client;
    gboolean ok;
    char *title;
    char *error;
} LaunchJob;

static gboolean launch_done_idle(gpointer data);

static gpointer launch_worker(gpointer data) {
    LaunchJob *job = data;
    job->ok = control_launch_windows_shortcut(job->domain, job->lnk, job->prefer_client, &job->title, &job->error);
    g_idle_add(launch_done_idle, job);
    return NULL;
}

/* Add the display name, executable base name and first window title to the live
 * match-term file, then refresh the client's matching rules. Shared by the Apps page
 * and the headless global-hotkey launcher. */
void control_add_app_match_terms(Control *c, const char *name, const char *lnk,
                                 const char *target, const char *title) {
    (void)lnk;
    GPtrArray *terms = g_ptr_array_new_with_free_func(g_free);
    if (name && *name) g_ptr_array_add(terms, g_ascii_strdown(name, -1));
    char *base = strip_exe_ext(target);
    if (base && *base) g_ptr_array_add(terms, g_ascii_strdown(base, -1));
    g_free(base);
    if (title && *title) {
        char *t = g_strstrip(g_strdup(title));
        if (*t) g_ptr_array_add(terms, g_ascii_strdown(t, -1));
        g_free(t);
    }
    add_match_terms(c, terms);
    GString *term_dbg = g_string_new(NULL);
    for (guint i = 0; i < terms->len; i++) {
        if (i) g_string_append(term_dbg, ", ");
        g_string_append(term_dbg, g_ptr_array_index(terms, i));
    }
    control_append_log(c, "窗口匹配关键字: %s", term_dbg->str);
    g_string_free(term_dbg, TRUE);
    g_ptr_array_free(terms, TRUE);
}

/* Keep the settings-page application selector populated from the current Windows
 * app list while preserving the saved/current selection. */
void control_apps_update_hotkey_choices(Control *c) {
    if (!c->set_hotkey_app) return;
    char *saved_lnk = g_strdup(c->settings.hotkey_app_lnk ? c->settings.hotkey_app_lnk : "");
    char *saved_name = g_strdup(c->settings.hotkey_app_name ? c->settings.hotkey_app_name : "");
    const char *active = gtk_combo_box_get_active_id(GTK_COMBO_BOX(c->set_hotkey_app));
    if (active && *active) {
        g_free(saved_lnk);
        saved_lnk = g_strdup(active);
    }
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(c->set_hotkey_app));
    gboolean selected = FALSE;
    for (guint i = 0; i < c->apps->len; i++) {
        AppInfo *a = g_ptr_array_index(c->apps, i);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c->set_hotkey_app), a->lnk, a->name);
        if (!selected && saved_lnk && *saved_lnk && !strcmp(a->lnk, saved_lnk)) {
            gtk_combo_box_set_active_id(GTK_COMBO_BOX(c->set_hotkey_app), a->lnk);
            selected = TRUE;
        }
    }
    if (!selected && saved_lnk && *saved_lnk) {
        char *label = (saved_name && *saved_name)
            ? g_strdup_printf("%s（已保存）", saved_name)
            : g_strdup(saved_lnk);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(c->set_hotkey_app), saved_lnk, label);
        g_free(label);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(c->set_hotkey_app), saved_lnk);
        selected = TRUE;
    }
    if (!selected && c->apps->len > 0) {
        AppInfo *a = g_ptr_array_index(c->apps, 0);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(c->set_hotkey_app), a->lnk);
    }
    g_free(saved_lnk);
    g_free(saved_name);
}

static void launch_job_free(LaunchJob *job) {
    g_free(job->name); g_free(job->lnk); g_free(job->target); g_free(job->domain);
    g_free(job->title); g_free(job->error);
    g_free(job);
}

static gboolean launch_done_idle(gpointer data) {
    LaunchJob *job = data;
    Control *c = job->c;
    gtk_widget_set_cursor_from_name(GTK_WIDGET(c->window), NULL);
    if (c->app_launch_btn) gtk_widget_set_sensitive(c->app_launch_btn, TRUE);
    if (c->app_refresh_btn) gtk_widget_set_sensitive(c->app_refresh_btn, TRUE);

    if (!job->ok) {
        control_set_status(c, "启动失败");
        control_append_log(c, "启动失败: %s", job->error ? job->error : "未知错误");
        show_error_async(c, "启动失败", job->error ? job->error : "无法启动 Windows 软件");
        c->busy = FALSE;
        launch_job_free(job);
        return G_SOURCE_REMOVE;
    }

    if (job->title && *job->title)
        control_add_app_match_terms(c, job->name, job->lnk, job->target, job->title);

    if (c->settings.use_winferry) {
        if (!control_ensure_client_running(c)) {
            control_set_status(c, "Windows 已启动，但 WinFerry 客户端启动失败");
            show_error_async(c, "WinFerry 客户端", "软件已在 Windows 中启动，但 WinFerry 转发客户端启动失败。请检查首选项中的项目目录。");
            c->busy = FALSE;
            launch_job_free(job);
            return G_SOURCE_REMOVE;
        }
        control_set_status(c, "已启动 %s（独立 WinFerry 窗口）", job->name);
    } else {
        control_append_log(c, "窗口直通已关闭：软件仅在 Windows 虚拟机界面内启动");
        control_set_status(c, "已启动 %s（仅 Windows 内）", job->name);
    }
    if (c->settings.minimize_on_launch) gtk_window_minimize(c->window);
    c->busy = FALSE;
    launch_job_free(job);
    return G_SOURCE_REMOVE;
}

static void launch_selected(Control *c) {
    if (c->busy) return;
    if (!c->selected_app) {
        control_set_status(c, "请先选择一个软件");
        return;
    }
    AppInfo *a = c->selected_app;
    c->busy = TRUE;
    /* Give immediate visual feedback, then run QGA/virsh off the GTK main thread so the
     * window stays responsive and the pointer shows a busy cursor while Windows starts. */
    control_set_status(c, "正在启动 %s...", a->name);
    control_append_log(c, "启动 Windows 软件: %s (%s)", a->name, a->lnk);
    gtk_widget_set_cursor_from_name(GTK_WIDGET(c->window), "progress");
    if (c->app_launch_btn) gtk_widget_set_sensitive(c->app_launch_btn, FALSE);
    if (c->app_refresh_btn) gtk_widget_set_sensitive(c->app_refresh_btn, FALSE);

    gboolean prefer_client = FALSE;
    if (c->settings.use_winferry) {
        /* Ensure the client is up before launching so the fast IPC launch path is ready and
         * match terms are written before the new window is detected by the client. */
        prefer_client = control_ensure_client_running(c);
        control_add_app_match_terms(c, a->name, a->lnk, a->target, NULL);
    }
    LaunchJob *job = g_new0(LaunchJob, 1);
    job->c = c;
    job->name = g_strdup(a->name);
    job->lnk = g_strdup(a->lnk);
    job->target = g_strdup(a->target);
    job->domain = g_strdup(c->settings.domain ? c->settings.domain : "win10-phys");
    job->prefer_client = prefer_client;
    GThread *th = g_thread_new("winferry-launch", launch_worker, job);
    g_thread_unref(th);
}

static void on_launch_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    launch_selected(data);
}

static void on_row_click(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data) {
    (void)x; (void)y;
    Control *c = data;
    GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GtkWidget *row = widget ? gtk_widget_get_parent(widget) : NULL;
    AppInfo *a = row ? g_object_get_data(G_OBJECT(row), "app") : NULL;
    if (!a || !row) return;
    c->selected_app = a;
    if (n_press >= 2) { launch_selected(c); return; }
    /* Single click: select the row and move keyboard focus to the list so Enter/Space
     * activates the selected software (typing in the search entry still activates there). */
    gtk_list_box_select_row(GTK_LIST_BOX(c->app_list), GTK_LIST_BOX_ROW(row));
    if (c->app_list) gtk_widget_grab_focus(c->app_list);
}

static gboolean on_apps_list_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
                                 GdkModifierType state, gpointer data) {
    (void)controller; (void)keycode;
    if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) &&
        !(state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK))) {
        launch_selected(data);
        return TRUE;
    }
    return FALSE;
}

static void on_forward_toggled(GtkCheckButton *btn, gpointer data) {
    Control *c = data;
    control_set_forwarding(c, gtk_check_button_get_active(btn));
}

static void on_refresh_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    control_apps_refresh(data);
}

static void on_search_activate(GtkSearchEntry *entry, gpointer data) {
    (void)entry;
    Control *c = data;
    if (!c->busy) launch_selected(c);
}

void control_apps_refresh(Control *c) {
    if (c->busy) return;
    c->busy = TRUE;
    control_set_status(c, "正在读取 Windows 软件列表...");
    control_append_log(c, "正在从 %s 读取开始菜单软件列表...", c->settings.domain ? c->settings.domain : "?");
    GPtrArray *apps = g_ptr_array_new_with_free_func(app_info_free);
    char *err = NULL;
    gboolean ok = fetch_windows_apps(c, c->settings.domain, apps, &err);
    /* c->apps owns its AppInfo entries through app_info_free. */
    g_ptr_array_set_size(c->apps, 0);
    if (ok) {
        for (guint i = 0; i < apps->len; i++) {
            AppInfo *a = g_ptr_array_index(apps, i);
            g_ptr_array_index(apps, i) = NULL;
            g_ptr_array_add(c->apps, a);
        }
        g_ptr_array_free(apps, TRUE);
        rebuild_app_list(c);
        control_apps_update_hotkey_choices(c);
        control_set_status(c, "就绪");
        control_append_log(c, "已加载 %u 个 Windows 软件", c->apps->len);
    } else {
        g_ptr_array_free(apps, TRUE);
        rebuild_app_list(c);
        control_apps_update_hotkey_choices(c);
        control_set_status(c, "读取 Windows 软件列表失败");
        control_append_log(c, "读取失败: %s", err ? err : "未知错误");
        show_error_async(c, "读取失败", err ? err : "无法读取 Windows 软件列表");
    }
    g_free(err);
    c->busy = FALSE;
}

GtkWidget *control_apps_page_new(Control *c) {
    c->apps = g_ptr_array_new_with_free_func(app_info_free);
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(page, 12);
    gtk_widget_set_margin_start(page, 12);
    gtk_widget_set_margin_end(page, 12);
    gtk_widget_set_margin_bottom(page, 10);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    c->app_search = gtk_search_entry_new();
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(c->app_search), "搜索软件名称、可执行文件、分类或快捷方式...");
    gtk_widget_set_hexpand(c->app_search, TRUE);
    g_signal_connect(c->app_search, "changed", G_CALLBACK(on_search_changed), c);
    g_signal_connect(c->app_search, "activate", G_CALLBACK(on_search_activate), c);
    gtk_box_append(GTK_BOX(top), c->app_search);

    c->forward_switch = gtk_check_button_new_with_label("窗口直通：开");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(c->forward_switch), c->settings.use_winferry);
    gtk_widget_set_tooltip_text(c->forward_switch,
        "开启：Windows 软件在独立 WinFerry 窗口中显示。\n关闭：停止窗口直通，只在虚拟机 Windows 界面内显示，避免与控制台冲突。");
    g_signal_connect(c->forward_switch, "toggled", G_CALLBACK(on_forward_toggled), c);
    gtk_box_append(GTK_BOX(top), c->forward_switch);

    c->app_refresh_btn = gtk_button_new_with_label("刷新列表");
    g_signal_connect(c->app_refresh_btn, "clicked", G_CALLBACK(on_refresh_clicked), c);
    gtk_box_append(GTK_BOX(top), c->app_refresh_btn);
    gtk_box_append(GTK_BOX(page), top);

    GtkWidget *info = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    c->app_count_label = gtk_label_new("尚未加载");
    gtk_widget_set_halign(c->app_count_label, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(info), c->app_count_label);
    c->app_hint_label = gtk_label_new("");
    gtk_widget_set_halign(c->app_hint_label, GTK_ALIGN_END);
    gtk_widget_set_hexpand(c->app_hint_label, TRUE);
    gtk_widget_add_css_class(c->app_hint_label, "dim-label");
    gtk_box_append(GTK_BOX(info), c->app_hint_label);
    gtk_box_append(GTK_BOX(page), info);

    GtkWidget *hdr = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(hdr), 14);
    gtk_widget_set_margin_start(hdr, 8);
    gtk_widget_set_margin_end(hdr, 8);
    const char *htext[] = { "软件名称", "可执行文件", "分类", "快捷方式路径" };
    int hwidth[] = { 26, -1, 16, 34 };
    for (int col = 0; col < 4; col++) {
        GtkWidget *lab = gtk_label_new(NULL);
        char *mu = g_markup_printf_escaped("<b>%s</b>", htext[col]);
        gtk_label_set_markup(GTK_LABEL(lab), mu);
        g_free(mu);
        gtk_label_set_xalign(GTK_LABEL(lab), 0);
        if (hwidth[col] > 0) {
            gtk_label_set_width_chars(GTK_LABEL(lab), hwidth[col]);
            gtk_label_set_max_width_chars(GTK_LABEL(lab), hwidth[col]);
        } else {
            gtk_widget_set_hexpand(lab, TRUE);
        }
        gtk_grid_attach(GTK_GRID(hdr), lab, col, 0, 1, 1);
    }
    gtk_box_append(GTK_BOX(page), hdr);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    c->app_list = gtk_list_box_new();
    gtk_widget_set_focusable(c->app_list, TRUE);
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(c->app_list), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(c->app_list), FALSE);
    g_signal_connect(c->app_list, "row-selected", G_CALLBACK(on_app_row_selected), c);
    GtkEventController *list_keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(list_keys, GTK_PHASE_CAPTURE);
    g_signal_connect(list_keys, "key-pressed", G_CALLBACK(on_apps_list_key), c);
    gtk_widget_add_controller(c->app_list, list_keys);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), c->app_list);
    gtk_box_append(GTK_BOX(page), scroll);

    GtkWidget *bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    c->app_launch_btn = gtk_button_new_with_label("启动选中软件");
    g_signal_connect(c->app_launch_btn, "clicked", G_CALLBACK(on_launch_clicked), c);
    gtk_box_append(GTK_BOX(bottom), c->app_launch_btn);
    gtk_box_append(GTK_BOX(page), bottom);

    if (c->cli_search) gtk_editable_set_text(GTK_EDITABLE(c->app_search), c->cli_search);
    return page;
}
