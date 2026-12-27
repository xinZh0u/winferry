/* winferry-client: native GTK4/C forwarding client.
 *
 * Separate from the unified WinFerry control center. This module bootstraps the connection to
 * the guest agent (QEMU memfd + PFN table via QGA, with optional stale-agent restart), registers
 * the GTK application and CSS provider, owns the map/logging/time helpers, and schedules the
 * main polling tick that drives events, frames, clipboard sync, and match-term hot reload.
 * Window/popup/input behavior lives in window.c, popup.c, resize.c, and poll.c.
 */
#define _GNU_SOURCE
#include "wf_client.h"
#include "wf_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <glib-unix.h>

void wf_client_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    GDateTime *now = g_date_time_new_now_local();
    char *ts = g_date_time_format(now, "%H:%M:%S.%f");
    g_date_time_unref(now);
    if (ts && strlen(ts) > 9) ts[9] = 0; /* HH:MM:SS.mmm */
    fprintf(stderr, "[%s winferry-client] %s\n", ts ? ts : "?", msg);
    fflush(stderr);
    g_free(ts);
    g_free(msg);
}

gpointer wf_map_get_u64(GHashTable *map, guint64 key) {
    return g_hash_table_lookup(map, &key);
}

void wf_map_put_u64(GHashTable *map, guint64 key, gpointer value) {
    guint64 *kp = g_new(guint64, 1);
    *kp = key;
    g_hash_table_replace(map, kp, value);
}

gboolean wf_map_remove_u64(GHashTable *map, guint64 key) {
    return g_hash_table_remove(map, &key);
}

void wf_app_command(App *app, uint32_t type, guint64 wid,
                    int32_t a, int32_t b, int32_t c, int32_t d) {
    wf_push_cmd(&app->gm, type, wid, a, b, c, d);
}

void wf_app_command_flags(App *app, uint32_t type, uint32_t flags, guint64 wid,
                          int32_t a, int32_t b, int32_t c, int32_t d) {
    wf_push_cmd_flags(&app->gm, type, flags, wid, a, b, c, d);
}

char *wf_safe_str(const char *buf, gsize cap) {
    gsize n = 0;
    while (n < cap && buf[n]) n++;
    return g_strndup(buf, n);
}

/* ---------------- connection setup ---------------- */

static gboolean try_connect_once(App *app, int attempt) {
    const char *domain = app->settings.domain ? app->settings.domain : "win10-phys";
    int qpid = wf_find_qemu_pid(domain);
    if (qpid <= 0) {
        wf_client_log("qemu process for guest %s not found", domain);
        return FALSE;
    }
    if (attempt == 0) wf_client_log("qemu pid %d", qpid);
    int fd = -1;
    uint64_t size = 0;
    char *err = NULL;
    if (!wf_request_memfd(qpid, app->socket_path, &fd, &size, &err)) {
        wf_client_log("memfd request failed: %s", err ? err : "unknown");
        g_free(err);
        return FALSE;
    }
    if (attempt == 0) wf_client_log("memfd size %" G_GUINT64_FORMAT, size);

    uint64_t *pfns = NULL;
    uint32_t pages = 0, buffer_id = 0, agent_pid = 0;
    gboolean have_pfn = FALSE;
    const char *pfn_path = (app->pfn_path && *app->pfn_path) ? app->pfn_path : NULL;
    /* Empty/default pfn path mirrors the Python demo: prefer QGA file read, then local file. */
    const char *default_pfn = "/mnt/1B5373A67C417B0A/winferry/run/shm.txt";
    if (!pfn_path || !strcmp(pfn_path, default_pfn)) {
        char *qerr = NULL;
        have_pfn = wf_load_pfn_qga(domain, NULL, &pfns, &pages, &buffer_id, &agent_pid, &qerr);
        if (have_pfn && attempt == 0) wf_client_log("PFN table source: QGA guest file");
        g_free(qerr);
        if (!have_pfn) {
            char *ferr = NULL;
            have_pfn = wf_load_pfn_file(pfn_path ? pfn_path : "", &pfns, &pages, &buffer_id, &agent_pid, &ferr);
            if (!have_pfn) wf_client_log("PFN table error: %s", ferr ? ferr : "unknown");
            g_free(ferr);
        }
    } else {
        char *ferr = NULL;
        have_pfn = wf_load_pfn_file(pfn_path, &pfns, &pages, &buffer_id, &agent_pid, &ferr);
        if (!have_pfn) wf_client_log("PFN table error: %s", ferr ? ferr : "unknown");
        g_free(ferr);
    }
    if (!have_pfn) {
        close(fd);
        return FALSE;
    }
    if (attempt == 0)
        wf_client_log("PFN table: pages=%u buffer_id=%u pid=%u", pages, buffer_id, agent_pid);

    if (!wf_guest_mem_open(&app->gm, fd, size, pfns, pages, &err)) {
        wf_client_log("map guest RAM failed: %s", err ? err : "unknown");
        g_free(err);
        g_free(pfns);
        return FALSE;
    }
    g_free(pfns);
    if (wf_guest_mem_control_alive(&app->gm)) {
        uint32_t version = wf_ctl_u32(&app->gm, 8);
        uint32_t total_pages = wf_ctl_u32(&app->gm, 16);
        uint32_t bid = wf_ctl_u32(&app->gm, 20);
        wf_client_log("control magic='WFCTL001' version=%u pages=%u buffer_id=%u agent_pid=%" G_GUINT64_FORMAT,
                      version, total_pages, bid, wf_ctl_u64(&app->gm, WF_CTL_AGENT_PID));
        return TRUE;
    }
    wf_guest_mem_close(&app->gm);
    return FALSE;
}

static gboolean connect_agent(App *app) {
    for (int attempt = 0; attempt < 4; attempt++) {
        if (try_connect_once(app, attempt)) return TRUE;
        if (!app->no_auto_restart && attempt == 0) {
            wf_client_log("WinFerry agent not responding (stale shared buffer); restarting guest agent...");
            char *repo = app->settings.repo_dir ? app->settings.repo_dir : "/home/gzx/Project/winferry";
            char *script = g_build_filename(repo, "scripts", "restart-guest-agent.sh", NULL);
            if (g_file_test(script, G_FILE_TEST_EXISTS)) {
                const char *argv[] = { "/bin/bash", script,
                                       app->settings.domain ? app->settings.domain : "win10-phys", NULL };
                WfCmdResult r = wf_run_command(argv, 10000);
                wf_cmd_result_clear(&r);
            }
            g_free(script);
            g_usleep(2 * 1000 * 1000);
        } else {
            g_usleep(500 * 1000);
        }
    }
    return FALSE;
}

/* ---------------- local control-center IPC ---------------- */

static int g_ipc_fd = -1;
static guint g_ipc_watch = 0;

static gboolean on_client_ipc(GIOChannel *channel, GIOCondition cond, gpointer data) {
    (void)cond;
    App *app = data;
    int lfd = g_io_channel_unix_get_fd(channel);
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) break;
        struct timeval tv = { 1, 0 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        char buf[2048];
        size_t used = 0;
        char *nl = NULL;
        while (used + 1 < sizeof(buf)) {
            ssize_t n = recv(cfd, buf + used, sizeof(buf) - 1 - used, 0);
            if (n <= 0) break;
            used += (size_t)n;
            buf[used] = 0;
            nl = strchr(buf, '\n');
            if (nl) break;
        }
        const char *resp = "ERR\n";
        if (nl) {
            *nl = 0;
            if (used && buf[used - 1] == '\r') buf[used - 1] = 0;
            if (!strncmp(buf, "LAUNCH ", 7) && buf[7]) {
                if (wf_ctl_set_launch_path(&app->gm, buf + 7)) {
                    wf_app_command(app, WF_CMD_LAUNCH_APP, 0, 0, 0, 0, 0);
                    wf_client_log("IPC launch request: %s", buf + 7);
                    resp = "OK\n";
                }
            }
        }
        (void)!send(cfd, resp, strlen(resp), MSG_NOSIGNAL);
        close(cfd);
    }
    return G_SOURCE_CONTINUE;
}

static void cleanup_client_ipc(void);

static void setup_client_ipc(App *app) {
    cleanup_client_ipc();
    char *path = wf_client_socket_path();
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (fd < 0 || strlen(path) >= sizeof(sa.sun_path)) {
        wf_client_log("client IPC socket setup failed: %s", fd < 0 ? g_strerror(errno) : "path too long");
        if (fd >= 0) close(fd);
        g_free(path);
        return;
    }
    strcpy(sa.sun_path, path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        wf_client_log("client IPC bind %s failed: %s", path, g_strerror(errno));
        close(fd);
        g_free(path);
        return;
    }
    chmod(path, 0600);
    if (listen(fd, 8) != 0) {
        wf_client_log("client IPC listen %s failed: %s", path, g_strerror(errno));
        close(fd);
        unlink(path);
        g_free(path);
        return;
    }
    g_ipc_fd = fd;
    GIOChannel *ch = g_io_channel_unix_new(fd);
    g_io_channel_set_encoding(ch, NULL, NULL);
    g_io_channel_set_buffered(ch, FALSE);
    g_io_channel_set_close_on_unref(ch, FALSE);
    g_ipc_watch = g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_client_ipc, app);
    g_io_channel_unref(ch);
    wf_client_log("client IPC ready at %s", path);
    g_free(path);
}

static void cleanup_client_ipc(void) {
    if (g_ipc_watch) {
        g_source_remove(g_ipc_watch);
        g_ipc_watch = 0;
    }
    if (g_ipc_fd >= 0) {
        close(g_ipc_fd);
        g_ipc_fd = -1;
    }
    char *path = wf_client_socket_path();
    unlink(path);
    g_free(path);
}

/* ---------------- GTK application ---------------- */

static gboolean poll_tick_cb(gpointer data) {
    App *app = data;
    wf_poll_tick(app);
    return G_SOURCE_CONTINUE;
}

static gboolean quit_signal_cb(gpointer data) {
    App *app = data;
    wf_app_command(app, WF_CMD_CLIENT_SHUTDOWN, 0, (int32_t)app->session_id, 0, 0, 0);
    if (app->gtk_app) g_application_quit(G_APPLICATION(app->gtk_app));
    return G_SOURCE_REMOVE;
}

static void discard_stale_rings(App *app) {
    WfGuestMem *gm = &app->gm;
    /* A new client may attach to an agent that has been running without a consumer for a
     * while. Consume/skip the queued events and frame payloads first; HELLO below then
     * re-emits a fresh current-window snapshot, avoiding replaying old ADD/REMOVE/MAXIMIZED
     * transitions or showing stale frames from a previous client session. */
    uint64_t eh = wf_ctl_u64(gm, WF_CTL_EVT_HEAD);
    wf_ctl_set_u64(gm, WF_CTL_EVT_TAIL, eh);
    uint64_t fh = wf_ctl_u64(gm, WF_CTL_FRAME_HEAD);
    uint64_t ft = wf_ctl_u64(gm, WF_CTL_FRAME_TAIL);
    uint64_t dt = wf_ctl_u64(gm, WF_CTL_DATA_TAIL);
    uint64_t total = 0;
    while (ft < fh) {
        WfFrameDesc d;
        if (!wf_guest_mem_read(gm, WF_FRAME_OFF + (ft % WF_FRAME_CAP) * WF_FRAME_SIZE, &d, sizeof(d)))
            break;
        ft++;
        total += d.data_len;
    }
    wf_ctl_set_u64(gm, WF_CTL_FRAME_TAIL, ft);
    wf_ctl_set_u64(gm, WF_CTL_DATA_TAIL, dt + total);
}

static void on_activate(GtkApplication *gtk_app, gpointer data) {
    App *app = data;
    app->gtk_app = gtk_app;
    g_application_hold(G_APPLICATION(gtk_app));
    app->activated = TRUE;
    GtkCssProvider *prov = gtk_css_provider_new();
    gtk_css_provider_load_from_string(prov, WF_POPUP_CSS);
    GdkDisplay *display = gdk_display_get_default();
    if (display) {
        gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(prov),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    g_object_unref(prov);
    discard_stale_rings(app);
    wf_app_command(app, WF_CMD_HELLO, 0, 0, 0, 0, 0);
    setup_client_ipc(app);
    const char *backend = g_getenv("GDK_BACKEND");
    wf_client_log("winferry-client ready (GTK backend=%s display=%s)",
                  backend ? backend : "default", display ? gdk_display_get_name(display) : "none");
    wf_clipboard_init(app);
    if (app->forward_all) wf_client_log("forward-all enabled: ignoring title/class match filters");
    if (app->match_file && *app->match_file) wf_reload_match_terms(app, TRUE);
    g_timeout_add(4, poll_tick_cb, app);
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --match SUBSTR            forward windows whose title/class contains SUBSTR\n"
        "  --match-file PATH         file with one title/class substring per line (live reload)\n"
        "  --forward-all             ignore match filters and forward all eligible Windows windows\n"
        "  --windows-titlebar        borderless Linux window showing Windows titlebar\n"
        "  --domain NAME             libvirt domain / QEMU guest tag (default win10-phys)\n"
        "  --pfn PATH                PFN table file (default: QGA guest file, then local file)\n"
        "  --socket PATH             shared-memory helper Unix socket\n"
        "  --no-auto-restart         do not restart a stale guest agent via QGA\n",
        argv0);
}


static int g_instance_lock_fd = -1;
static gboolean acquire_single_instance_lock(App *app) {
    (void)app;
    char *state_dir = g_build_filename(g_get_user_state_dir(), "winferry-appcenter", NULL);
    if (g_mkdir_with_parents(state_dir, 0755) != 0) {
        wf_client_log("cannot create state directory %s: %s", state_dir, g_strerror(errno));
        g_free(state_dir);
        return TRUE; /* Do not break environments without a writable state dir. */
    }
    char *lock_path = g_build_filename(state_dir, "client.lock", NULL);
    int fd = g_open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        wf_client_log("cannot open client lock %s: %s", lock_path, g_strerror(errno));
        g_free(lock_path); g_free(state_dir);
        return TRUE;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        wf_client_log("another winferry-client instance is already running (%s); exiting",
                      errno == EWOULDBLOCK ? "lock held" : g_strerror(errno));
        close(fd);
        g_free(lock_path); g_free(state_dir);
        return FALSE;
    }
    if (ftruncate(fd, 0) == 0) {
        char buf[32];
        int n = g_snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
        (void)!write(fd, buf, (size_t)n);
    }
    g_instance_lock_fd = fd;
    g_free(lock_path); g_free(state_dir);
    return TRUE;
}

int main(int argc, char **argv) {
    wf_log_init("winferry-client");
    if (!acquire_single_instance_lock(NULL)) return 0;
    App *app = g_new0(App, 1);
    wf_settings_load(&app->settings);
    app->socket_path = NULL;
    app->no_auto_restart = FALSE;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { print_usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--windows-titlebar")) app->windows_titlebar = TRUE;
        else if (!strcmp(argv[i], "--forward-all")) app->forward_all = TRUE;
        else if (!strcmp(argv[i], "--no-auto-restart")) app->no_auto_restart = TRUE;
        else if (!strcmp(argv[i], "--match") && i + 1 < argc) app->match = g_strdup(argv[++i]);
        else if (!strcmp(argv[i], "--match-file") && i + 1 < argc) app->match_file = g_strdup(argv[++i]);
        else if (!strcmp(argv[i], "--domain") && i + 1 < argc) {
            g_free(app->settings.domain);
            app->settings.domain = g_strdup(argv[++i]);
        } else if (!strcmp(argv[i], "--pfn") && i + 1 < argc) app->pfn_path = g_strdup(argv[++i]);
        else if (!strcmp(argv[i], "--socket") && i + 1 < argc) app->socket_path = g_strdup(argv[++i]);
        else { fprintf(stderr, "unknown argument: %s\n", argv[i]); print_usage(argv[0]); return 2; }
    }

    app->match_terms = g_array_new(FALSE, FALSE, sizeof(char *));
    app->windows = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    app->popups = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    app->pending_popups = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
    app->popup_retries = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
    app->pending_dialogs = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
    app->dialog_retries = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
    app->failed = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    app->gm.fd = -1;
    app->session_id = (uint32_t)getpid() ^ (uint32_t)(g_get_monotonic_time() & 0xffffffffu);
    if (app->session_id == 0) app->session_id = 1;

    if (!connect_agent(app)) {
        fprintf(stderr, "WinFerry agent is not responding. Run: %s/scripts/restart-guest-agent.sh\n",
                app->settings.repo_dir ? app->settings.repo_dir : ".");
        return 1;
    }

    GtkApplication *gtk_app = gtk_application_new("org.winferry.Client", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(gtk_app, "activate", G_CALLBACK(on_activate), app);
    g_unix_signal_add(SIGTERM, quit_signal_cb, app);
    g_unix_signal_add(SIGINT, quit_signal_cb, app);
    char *gargv[] = { argv[0], NULL };
    int rc = g_application_run(G_APPLICATION(gtk_app), 1, gargv);
    /* Release any taskbar auto-hide lease this client owns on normal/graceful exit. */
    wf_app_command(app, WF_CMD_CLIENT_SHUTDOWN, 0, (int32_t)app->session_id, 0, 0, 0);
    cleanup_client_ipc();
    g_object_unref(gtk_app);
    wf_guest_mem_close(&app->gm);
    return rc;
}
