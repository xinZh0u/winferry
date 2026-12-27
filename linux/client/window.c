/* Forwarded Linux windows: GTK4 toplevel, rendering view, input, IME, drag/resize grips,
 * dialogs, and per-Windows-application taskbar identity.
 *
 * Each tracked HWND becomes an independent GtkApplicationWindow containing a WfView custom
 * widget. WfView deliberately avoids scaling lagging frames during live resizes: steady-state
 * frames match the allocation and draw 1:1; mismatched frames are anchored top-left at natural
 * size with blank background. The file also maps keyboard/mouse/wheel events to Windows client
 * coordinates, ties ibus composition to the guest caret rectangle, closes windows safely from
 * idle callbacks, and materializes per-app .desktop/icon assets from agent metadata so Wayland
 * taskbars show the Windows application's name and icon.
 */
#include "wf_client.h"
#include "../core/wf_qga.h"
#include <gdk/wayland/gdkwayland.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

typedef struct {
    App *app;
    guint64 wid;
} WinRetryCtx;

/* Custom view widget for a forwarded window. In normal steady state its texture matches the
 * widget allocation and is drawn 1:1. During live window drags/resizes Windows frames lag behind
 * the host size, so instead of stretching the old texture to fill (which deforms text/UI), we
 * draw the old pixels at natural 1:1 size anchored top-left and leave the not-yet-updated area
 * blank (window background white). Maximized windows may still use FILL/CONTAIN once the frame
 * matches the current guest geometry. */
typedef struct {
    GtkWidget parent_instance;
    GdkTexture *texture;
    GtkContentFit fit;
    int expected_w, expected_h;
    gboolean allow_stretch;
} WfView;

typedef struct { GtkWidgetClass parent_class; } WfViewClass;
G_DEFINE_TYPE(WfView, wf_view, GTK_TYPE_WIDGET)

static void wf_view_dispose(GObject *obj) {
    WfView *v = (WfView *)obj;
    g_clear_object(&v->texture);
    G_OBJECT_CLASS(wf_view_parent_class)->dispose(obj);
}

static void wf_view_measure(GtkWidget *widget, GtkOrientation orient, int for_size,
                            int *minimum, int *natural, int *minimum_baseline, int *natural_baseline) {
    (void)for_size; (void)minimum_baseline; (void)natural_baseline;
    WfView *v = (WfView *)widget;
    *minimum = 0;
    int nat = 0;
    if (v->texture) {
        int scale = MAX(1, gtk_widget_get_scale_factor(widget));
        nat = (orient == GTK_ORIENTATION_HORIZONTAL ? gdk_texture_get_width(v->texture)
                                                     : gdk_texture_get_height(v->texture)) / scale;
    }
    *natural = nat;
}

/* Apply Windows resize constraints to the Linux toplevel.
 *
 * Non-resizable windows (no WS_THICKFRAME, typically fixed dialogs such as Keil's target
 * options) must not expose CSD/borderless resize grips or let the compositor resize them.
 * Resizable windows get a minimum widget size derived from WM_GETMINMAXINFO (outer tracking
 * size converted to the visible display dimensions for the active titlebar mode). The
 * maximum tracking size is enforced by the agent when applying SetWindowPos; GTK4/Wayland
 * has no API to publish a hard maximum size on a toplevel. */
static void apply_window_constraints(WinState *st) {
    if (!st || !st->window || !st->picture) return;
    gboolean resizable = (st->ev.flags & WF_EVTF_RESIZABLE) != 0;
    int non_w = MAX(0, st->ev.ww - st->ev.cw);
    int non_h = MAX(0, st->ev.wh - st->ev.ch);
    int min_cw = (st->ev.min_w > non_w) ? st->ev.min_w - non_w : 0;
    int min_ch = (st->ev.min_h > non_h) ? st->ev.min_h - non_h : 0;
    int max_cw = (st->ev.max_w > non_w) ? st->ev.max_w - non_w : 0;
    int max_ch = (st->ev.max_h > non_h) ? st->ev.max_h - non_h : 0;
    int min_dw = 0, min_dh = 0, max_dw = 0, max_dh = 0;
    if (st->app->windows_titlebar) {
        int extra_w = MAX(0, wf_ev_frame_w(&st->ev) - st->ev.cw);
        int extra_h = MAX(0, wf_ev_frame_h(&st->ev) - st->ev.ch);
        if (min_cw > 0) min_dw = min_cw + extra_w;
        if (min_ch > 0) min_dh = min_ch + extra_h;
        if (max_cw > 0) max_dw = max_cw + extra_w;
        if (max_ch > 0) max_dh = max_ch + extra_h;
    } else {
        min_dw = min_cw;
        min_dh = min_ch > 0 ? min_ch + MAX(0, st->ev.menu_h) : 0;
        max_dw = max_cw;
        max_dh = max_ch > 0 ? max_ch + MAX(0, st->ev.menu_h) : 0;
    }
    gboolean newly_fixed = st->resizable && !resizable;
    gboolean changed = !st->constraints_applied || st->resizable != resizable ||
                       st->min_w != min_dw || st->min_h != min_dh ||
                       st->max_w != max_dw || st->max_h != max_dh;
    st->resizable = resizable;
    st->min_w = min_dw;
    st->min_h = min_dh;
    st->max_w = max_dw;
    st->max_h = max_dh;
    gtk_window_set_resizable(GTK_WINDOW(st->window), resizable);
    if (newly_fixed) wf_resize_cancel_timers(st);
    gtk_widget_set_size_request(st->picture,
                                resizable && min_dw > 0 ? min_dw : -1,
                                resizable && min_dh > 0 ? min_dh : -1);
    if (changed) {
        st->constraints_applied = TRUE;
        wf_client_log("window constraints %#llx resizable=%d min=%dx%d max=%dx%d",
                      (unsigned long long)st->wid, resizable ? 1 : 0,
                      min_dw, min_dh, max_dw, max_dh);
    }
}

/* Draw the latest texture into the current allocation.
 *
 * Three cases:
 *   1. Maximized/fullscreen windows may use FILL or CONTAIN, but only once the texture size
 *      matches the current guest display dimensions (avoids stretching the previous frame
 *      during a maximize transition).
 *   2. Normal windows stretch to fill only when texture pixels already match the widget
 *      allocation (1:1 steady state / pixel alignment).
 *   3. Otherwise (mid-resize, guest frame lagging behind host allocation) draw the old texture
 *      at its natural size anchored top-left and leave the remaining area transparent/blank.
 *      This guarantees text and UI are never deformed while Windows is still repainting.
 */
static void wf_view_snapshot(GtkWidget *widget, GtkSnapshot *snapshot) {
    WfView *v = (WfView *)widget;
    if (!v->texture) return;
    int aw = gtk_widget_get_width(widget), ah = gtk_widget_get_height(widget);
    int tw = gdk_texture_get_width(v->texture), th = gdk_texture_get_height(v->texture);
    if (aw <= 0 || ah <= 0 || tw <= 0 || th <= 0) return;
    int scale = MAX(1, gtk_widget_get_scale_factor(widget));
    double lw = (double)tw / scale, lh = (double)th / scale;
    graphene_rect_t dst;
    gboolean use_fit = FALSE;
    if (v->allow_stretch && v->expected_w > 0 && v->expected_h > 0 &&
        ABS(tw - v->expected_w) <= 2 && ABS(th - v->expected_h) <= 2) {
        use_fit = TRUE;
    } else if (!v->allow_stretch) {
        /* Normal window: only stretch when texture is already the current allocation size
         * (steady state / pixel alignment); mid-resize lagging frames are drawn 1:1. */
        if (ABS(lw - aw) <= 1.0 && ABS(lh - ah) <= 1.0) use_fit = TRUE;
    }
    if (!use_fit) {
        dst = GRAPHENE_RECT_INIT(0, 0, lw, lh);
    } else if (v->fit == GTK_CONTENT_FIT_CONTAIN) {
        double s = MIN((double)aw / tw, (double)ah / th);
        double dw = tw * s, dh = th * s;
        dst = GRAPHENE_RECT_INIT((aw - dw) / 2.0, (ah - dh) / 2.0, dw, dh);
    } else {
        dst = GRAPHENE_RECT_INIT(0, 0, aw, ah);
    }
    gtk_snapshot_push_clip(snapshot, &GRAPHENE_RECT_INIT(0, 0, aw, ah));
    gtk_snapshot_append_texture(snapshot, v->texture, &dst);
    gtk_snapshot_pop(snapshot);
}

static void wf_view_class_init(WfViewClass *klass) {
    G_OBJECT_CLASS(klass)->dispose = wf_view_dispose;
    GTK_WIDGET_CLASS(klass)->measure = wf_view_measure;
    GTK_WIDGET_CLASS(klass)->snapshot = wf_view_snapshot;
}

static void wf_view_init(WfView *self) {
    self->fit = GTK_CONTENT_FIT_FILL;
    gtk_widget_set_overflow(GTK_WIDGET(self), GTK_OVERFLOW_HIDDEN);
}

static GtkWidget *wf_view_new(void) {
    return g_object_new(wf_view_get_type(), NULL);
}

void wf_view_set_texture(GtkWidget *view, GdkTexture *texture) {
    if (!view || !G_TYPE_CHECK_INSTANCE_TYPE(view, wf_view_get_type())) return;
    WfView *v = (WfView *)view;
    if (v->texture == texture) { gtk_widget_queue_draw(view); return; }
    g_clear_object(&v->texture);
    v->texture = texture ? g_object_ref(texture) : NULL;
    gtk_widget_queue_resize(view);
    gtk_widget_queue_draw(view);
}

void wf_view_set_fit(GtkWidget *view, GtkContentFit fit) {
    if (!view || !G_TYPE_CHECK_INSTANCE_TYPE(view, wf_view_get_type())) return;
    WfView *v = (WfView *)view;
    if (v->fit != fit) { v->fit = fit; gtk_widget_queue_draw(view); }
}

void wf_view_set_layout_state(GtkWidget *view, int expected_w, int expected_h, gboolean allow_stretch) {
    if (!view || !G_TYPE_CHECK_INSTANCE_TYPE(view, wf_view_get_type())) return;
    WfView *v = (WfView *)view;
    if (v->expected_w != expected_w || v->expected_h != expected_h || v->allow_stretch != allow_stretch) {
        v->expected_w = expected_w; v->expected_h = expected_h; v->allow_stretch = allow_stretch;
        gtk_widget_queue_draw(view);
    }
}

/* ---------------- geometry / helpers ---------------- */

WinState *wf_window_find(App *app, guint64 wid) {
    return wf_map_get_u64(app->windows, wid);
}

static gboolean window_matches_ev(App *app, const WfEvent *ev) {
    if (app->forward_all) return TRUE;
    char *title = wf_safe_str(ev->title, sizeof(ev->title));
    char *cls = wf_safe_str(ev->cls, sizeof(ev->cls));
    gboolean match = TRUE;
    if (app->match_file && *app->match_file) {
        match = FALSE;
        char *hay = g_strdup_printf("%s %s", title, cls);
        char *hay_l = g_ascii_strdown(hay, -1);
        for (guint i = 0; i < app->match_terms->len; i++) {
            const char *t = g_array_index(app->match_terms, char *, i);
            if (t && *t && strstr(hay_l, t)) { match = TRUE; break; }
        }
        g_free(hay_l); g_free(hay);
    } else if (app->match && *app->match) {
        match = FALSE;
        char *tl = g_ascii_strdown(title, -1);
        char *cl = g_ascii_strdown(cls, -1);
        char *needle = g_ascii_strdown(app->match, -1);
        match = strstr(tl, needle) || strstr(cl, needle);
        g_free(tl); g_free(cl); g_free(needle);
    }
    g_free(title); g_free(cls);
    return match;
}

static gboolean has_filter(const App *app) {
    if (app->forward_all) return FALSE;
    return (app->match && *app->match) || (app->match_file && *app->match_file);
}

static gboolean dialog_parent_for(App *app, const WfEvent *ev, guint64 *out_wid) {
    gboolean found = FALSE;
    guint64 fallback = 0;
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, app->windows);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        WinState *st = v;
        if (st->ev.pid != ev->pid || !strcmp(st->ev.cls, "#32770")) continue;
        fallback = st->wid;
        if (st->wid == app->active_wid) { *out_wid = st->wid; return TRUE; }
        found = TRUE;
    }
    if (found) { *out_wid = fallback; return TRUE; }
    return FALSE;
}

/* ---------------- Windows app identity for Linux taskbar ---------------- */

typedef struct {
    char *app_id;
    char *name;
} AppIdentity;

static GHashTable *g_app_identities = NULL; /* pid -> AppIdentity* (main thread only) */
static GHashTable *g_app_assets_done = NULL; /* app_id -> GINT_TO_POINTER(1) */
static GHashTable *g_app_identity_pending = NULL; /* pid -> GINT_TO_POINTER(1) */

typedef struct {
    App *app;
    char *domain;
    guint32 pid;
    char *meta;
    gsize meta_len;
    char *icon;
    gsize icon_len;
} IdentityFetch;

static void set_window_wayland_app_id(WinState *st, const char *app_id) {
    if (!st || !st->window || !app_id || !*app_id) return;
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(st->window));
    if (!surface) return;
    GdkDisplay *display = gdk_surface_get_display(surface);
    if (display && GDK_IS_WAYLAND_DISPLAY(display) && GDK_IS_TOPLEVEL(surface))
        gdk_wayland_toplevel_set_application_id(GDK_TOPLEVEL(surface), app_id);
}

static void apply_identity_to_window(WinState *st, const AppIdentity *id) {
    if (!st || !st->window || !id || !id->app_id || !*id->app_id) return;
    gtk_window_set_icon_name(GTK_WINDOW(st->window), id->app_id);
    set_window_wayland_app_id(st, id->app_id);
}

static void apply_identity_to_pid_windows(App *app, guint32 pid, const AppIdentity *id) {
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, app->windows);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        WinState *st = v;
        if (st->ev.pid == pid) apply_identity_to_window(st, id);
    }
}

static void parse_identity_meta(AppIdentity *id, const char *data, gsize len) {
    if (!id || !data) return;
    char *text = g_strndup(data, len);
    char **lines = g_strsplit(text, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *line = g_strstrip(lines[i]);
        if (g_str_has_prefix(line, "name=")) { g_free(id->name); id->name = g_strdup(line + 5); }
        else if (g_str_has_prefix(line, "id=")) {
            g_free(id->app_id);
            id->app_id = g_strdup(line + 3);
            for (char *q = id->app_id; *q; q++) {
                if (!g_ascii_isalnum(*q) && *q != '-' && *q != '_' && *q != '.') *q = '-';
            }
        }
    }
    g_strfreev(lines);
    g_free(text);
}

static gboolean identity_fetch_done(gpointer data) {
    IdentityFetch *job = data;
    App *app = job->app;
    if (!g_app_identities) g_app_identities = g_hash_table_new(NULL, NULL);
    if (!g_app_assets_done) g_app_assets_done = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    AppIdentity *id = g_hash_table_lookup(g_app_identities, GUINT_TO_POINTER(job->pid));
    if (!id) {
        id = g_new0(AppIdentity, 1);
        g_hash_table_insert(g_app_identities, GUINT_TO_POINTER(job->pid), id);
    }
    if (job->meta && job->meta_len) parse_identity_meta(id, job->meta, job->meta_len);
    if (!id->app_id || !*id->app_id) {
        /* Agent metadata was not ready yet; drop the placeholder so a later window can retry. */
        g_hash_table_remove(g_app_identities, GUINT_TO_POINTER(job->pid));
        g_hash_table_remove(g_app_identity_pending, GUINT_TO_POINTER(job->pid));
        g_free(job->meta); g_free(job->icon); g_free(job->domain);
        g_free(job);
        return G_SOURCE_REMOVE;
    }

    gboolean wrote_assets = FALSE;
    if (!g_hash_table_contains(g_app_assets_done, id->app_id)) {
        gboolean have_icon = FALSE;
        if (job->icon && job->icon_len >= 16 && memcmp(job->icon, "WFICON1", 7) == 0) {
            guint32 w = 0, h = 0;
            memcpy(&w, job->icon + 8, 4); memcpy(&h, job->icon + 12, 4);
            if (w > 0 && h > 0 && w <= 512 && h <= 512 &&
                job->icon_len == 16 + (gsize)w * h * 4) {
                GBytes *gb = g_bytes_new(job->icon + 16, (gsize)w * h * 4);
                GdkTexture *tex = gdk_memory_texture_new(w, h, GDK_MEMORY_B8G8R8A8, gb, (int)(w * 4));
                g_bytes_unref(gb);
                if (tex) {
                    char *icon_dir = g_build_filename(g_get_user_data_dir(), "icons", "hicolor",
                                                      w == 64 && h == 64 ? "64x64" : (w == 48 && h == 48 ? "48x48" : "64x64"),
                                                      "apps", NULL);
                    g_mkdir_with_parents(icon_dir, 0755);
                    char *icon_png = g_strdup_printf("%s/%s.png", icon_dir, id->app_id);
                    if (w != 64 || h != 64) {
                        char *flat_dir = g_build_filename(g_get_user_data_dir(), "icons", "hicolor", "64x64", "apps", NULL);
                        g_mkdir_with_parents(flat_dir, 0755);
                        g_free(icon_png);
                        icon_png = g_strdup_printf("%s/%s.png", flat_dir, id->app_id);
                        g_free(flat_dir);
                    }
                    if (gdk_texture_save_to_png(tex, icon_png)) have_icon = TRUE;
                    g_free(icon_png); g_free(icon_dir);
                    g_object_unref(tex);
                }
            }
        }
        char *apps_dir = g_build_filename(g_get_user_data_dir(), "applications", NULL);
        g_mkdir_with_parents(apps_dir, 0755);
        char *desk_path = g_strdup_printf("%s/%s.desktop", apps_dir, id->app_id);
        char *icon_path = g_strdup_printf("%s/icons/hicolor/64x64/apps/%s.png",
                                          g_get_user_data_dir(), id->app_id);
        GKeyFile *kf = g_key_file_new();
        g_key_file_set_string(kf, "Desktop Entry", "Type", "Application");
        g_key_file_set_string(kf, "Desktop Entry", "Name", (id->name && *id->name) ? id->name : id->app_id);
        g_key_file_set_string(kf, "Desktop Entry", "Comment", "WinFerry forwarded Windows application");
        g_key_file_set_string(kf, "Desktop Entry", "Exec", "winferry-client");
        g_key_file_set_string(kf, "Desktop Entry", "Icon", have_icon ? icon_path : "application-x-executable");
        g_key_file_set_boolean(kf, "Desktop Entry", "Terminal", FALSE);
        g_key_file_set_boolean(kf, "Desktop Entry", "NoDisplay", TRUE);
        g_key_file_set_boolean(kf, "Desktop Entry", "StartupNotify", FALSE);
        GError *kerr = NULL;
        if (!g_key_file_save_to_file(kf, desk_path, &kerr)) {
            wf_client_log("desktop entry write failed %s: %s", desk_path, kerr ? kerr->message : "?");
            g_clear_error(&kerr);
        }
        g_key_file_unref(kf);
        g_hash_table_insert(g_app_assets_done, g_strdup(id->app_id), GINT_TO_POINTER(1));
        wf_client_log("app identity pid=%u id=%s name=%s icon=%d", job->pid, id->app_id,
                      id->name ? id->name : "", have_icon ? 1 : 0);
        g_free(desk_path); g_free(icon_path); g_free(apps_dir);
        wrote_assets = TRUE;
    }
    (void)wrote_assets;
    g_hash_table_remove(g_app_identity_pending, GUINT_TO_POINTER(job->pid));
    apply_identity_to_pid_windows(app, job->pid, id);
    g_free(job->meta); g_free(job->icon); g_free(job->domain);
    g_free(job);
    return G_SOURCE_REMOVE;
}

static gpointer identity_fetch_worker(gpointer data) {
    IdentityFetch *job = data;
    char *meta_path = g_strdup_printf("C:/Windows/Temp/winferry-apps/%u.meta", job->pid);
    char *icon_path = g_strdup_printf("C:/Windows/Temp/winferry-apps/%u.icon", job->pid);
    for (int attempt = 0; attempt < 20; attempt++) {
        char *err = NULL;
        if (wf_qga_read_guest_file(job->domain, meta_path, &job->meta, &job->meta_len, &err)) {
            g_free(err);
            break;
        }
        g_free(err);
        g_usleep(50 * 1000);
    }
    if (job->meta) {
        char *err = NULL;
        if (!wf_qga_read_guest_file(job->domain, icon_path, &job->icon, &job->icon_len, &err)) {
            g_clear_pointer(&job->icon, g_free);
            job->icon_len = 0;
        }
        g_free(err);
    }
    g_free(meta_path);
    g_free(icon_path);
    g_idle_add(identity_fetch_done, job);
    return NULL;
}

static void schedule_identity_fetch(App *app, guint32 pid) {
    if (!pid) return;
    if (!g_app_identities) g_app_identities = g_hash_table_new(NULL, NULL);
    if (!g_app_identity_pending) g_app_identity_pending = g_hash_table_new(NULL, NULL);
    if (g_hash_table_contains(g_app_identity_pending, GUINT_TO_POINTER(pid))) return;
    AppIdentity *cached = g_hash_table_lookup(g_app_identities, GUINT_TO_POINTER(pid));
    if (cached && cached->app_id && *cached->app_id) return;
    if (!cached) {
        cached = g_new0(AppIdentity, 1);
        g_hash_table_insert(g_app_identities, GUINT_TO_POINTER(pid), cached);
    }
    g_hash_table_insert(g_app_identity_pending, GUINT_TO_POINTER(pid), GINT_TO_POINTER(1));
    IdentityFetch *job = g_new0(IdentityFetch, 1);
    job->app = app;
    job->pid = pid;
    job->domain = g_strdup(app->settings.domain ? app->settings.domain : "win10-phys");
    GThread *th = g_thread_new("winferry-identity", identity_fetch_worker, job);
    g_thread_unref(th);
}

/* Apply cached identity immediately; otherwise show the window first and fetch metadata/icon
 * from the guest on a worker thread so QGA and disk I/O never block window presentation. */
static void wf_identity_apply_or_fetch(App *app, WinState *st, guint32 pid) {
    if (!g_app_identities) g_app_identities = g_hash_table_new(NULL, NULL);
    AppIdentity *cached = g_hash_table_lookup(g_app_identities, GUINT_TO_POINTER(pid));
    if (cached && cached->app_id && *cached->app_id) {
        apply_identity_to_window(st, cached);
        return;
    }
    schedule_identity_fetch(app, pid);
}

/* ---------------- IME ---------------- */

static void apply_im_anchor_impl(WinState *st, const char *source) {
    if (!st || !st->im) return;
    int ax = st->im_ax, ay = st->im_ay, ah = st->im_ah;
    int pw = gtk_widget_get_width(st->picture), ph = gtk_widget_get_height(st->picture);
    double x, y, h;
    if (st->app->windows_titlebar) {
        int dw = st->content_w ? st->content_w : st->frame_w;
        int dh = st->content_h ? st->content_h : st->frame_h;
        if (pw > 0 && ph > 0 && dw > 0 && dh > 0) {
            double fx = ax + st->frame_cx, fy = ay + st->frame_cy;
            x = fx * pw / dw; y = fy * ph / dh; h = MAX(12.0, ah * ph / (double)dh);
        } else { x = ax; y = ay; h = MAX(12, ah); }
    } else if (pw > 0 && ph > 0 && st->cw > 0 && st->ch > 0) {
        int dh = st->ch + MAX(0, st->menu_h);
        x = (double)ax * pw / st->cw;
        y = (double)(ay + MAX(0, st->menu_h)) * ph / dh;
        h = MAX(12.0, ah * ph / (double)dh);
    } else { x = ax; y = ay; h = MAX(12, ah); }
    GdkRectangle r = { (int)lround(x), (int)lround(y), 1, MAX(12, (int)lround(h)) };
    gtk_im_context_set_cursor_location(st->im, &r);
    if ((!source || (strcmp(source, "resize") && strcmp(source, "frame"))) || g_getenv("WF_CURSOR_DEBUG"))
        wf_client_log("IM anchor %#llx client=(%d,%d,h=%d) widget=(%d,%d,h=%d) %s",
                      (unsigned long long)st->wid, ax, ay, ah, r.x, r.y, r.height, source ? source : "");
}

void wf_apply_im_anchor(WinState *st, const char *source) {
    apply_im_anchor_impl(st, source);
}

void wf_set_im_anchor(WinState *st, int ax, int ay, int ah, const char *source) {
    if (!st) return;
    ah = MAX(12, ah);
    if (st->im_anchor_set && st->im_ax == ax && st->im_ay == ay && st->im_ah == ah) return;
    st->im_anchor_set = TRUE;
    st->im_ax = ax; st->im_ay = ay; st->im_ah = ah;
    wf_apply_im_anchor(st, source);
}

void wf_update_im_anchor_from_event(WinState *st, const WfEvent *ev) {
    if (ev->caret_w > 0 && ev->caret_h > 0)
        wf_set_im_anchor(st, ev->caret_x, ev->caret_y, ev->caret_h, "caret");
}

static void im_commit_cb(GtkIMContext *im, char *text, gpointer data) {
    (void)im;
    WinState *st = data;
    if (!text || !*text) return;
    wf_client_log("IM commit '%s' -> %#llx @%.3f", text, (unsigned long long)st->wid,
                  (double)g_get_monotonic_time() / 1e6);
    wf_app_send_text(st->app, st->wid, text);
}

static void im_preedit_changed_cb(GtkIMContext *im, gpointer data) {
    WinState *st = data;
    char *text = NULL;
    PangoAttrList *attrs = NULL;
    int cursor = 0;
    gtk_im_context_get_preedit_string(im, &text, &attrs, &cursor);
    if (text && *text)
        wf_client_log("IM preedit %#llx '%s' (cursor=%d) @%.3f", (unsigned long long)st->wid,
                      text, cursor, (double)g_get_monotonic_time() / 1e6);
    g_free(text);
    if (attrs) pango_attr_list_unref(attrs);
}

static gboolean im_delete_cb(GtkIMContext *im, int offset, int n_chars, gpointer data) {
    (void)im; (void)offset;
    WinState *st = data;
    if (n_chars > 0) {
        int count = MIN(n_chars, 64);
        for (int i = 0; i < count; i++)
            wf_push_input_key(&st->app->gm, st->wid, 0x08, FALSE, FALSE);
        return TRUE;
    }
    return FALSE;
}

/* ---------------- popup/dialog retry ---------------- */

static gboolean retry_dialog_cb(gpointer data) {
    WinRetryCtx *ctx = data;
    WfEvent *pending = wf_map_get_u64(ctx->app->pending_dialogs, ctx->wid);
    if (pending && !wf_map_get_u64(ctx->app->windows, ctx->wid)) {
        WfEvent ev = *pending;
        wf_ensure_window(ctx->app, &ev, TRUE);
    }
    g_free(ctx);
    return G_SOURCE_REMOVE;
}

static void schedule_dialog_retry(App *app, guint64 wid) {
    WinRetryCtx *ctx = g_new(WinRetryCtx, 1);
    ctx->app = app; ctx->wid = wid;
    g_timeout_add(100, retry_dialog_cb, ctx);
}

/* ---------------- resize configuration signals ---------------- */

static void on_default_size_notify(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)obj; (void)pspec;
    WinState *st = data;
    wf_on_window_configure(st);
}

static void on_host_state_notify(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    WinState *st = data;
    GtkWindow *win = GTK_WINDOW(obj);
    if (!gtk_widget_get_mapped(GTK_WIDGET(st->window))) return;
    gboolean host_max = gtk_window_is_maximized(win);
    gboolean host_fs = gtk_window_is_fullscreen(win);
    wf_handle_host_window_state(st, host_max, host_fs);
}

static void on_surface_size_notify(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)obj; (void)pspec;
    WinState *st = data;
    /* Compositor maximize/tile/snap changes the GdkSurface size without updating
     * GtkWindow:default-width/height; this drives point-to-point guest resizing. */
    wf_on_window_configure(st);
}

/* ---------------- close / remove ---------------- */

static gboolean destroy_window_idle(gpointer data) {
    WinState *st = data;
    wf_remove_window(st->app, st->wid, TRUE);
    return G_SOURCE_REMOVE;
}

static gboolean on_close_request(GtkWindow *win, gpointer data) {
    (void)win;
    WinState *st = data;
    App *app = st->app;
    guint64 wid = st->wid;
    wf_client_log("close window %#llx", (unsigned long long)wid);
    wf_remove_popups_for_owner(app, wid);
    wf_app_command(app, WF_CMD_WINDOW_CLOSE, wid, 0, 0, 0, 0);
    wf_app_command(app, WF_CMD_CAPTURE_STOP, wid, 0, 0, 0, 0);
    /* Keep WinState alive until GTK has finished destroying the toplevel so focus-out
     * callbacks fired during destruction cannot touch freed IM context/state. */
    g_idle_add(destroy_window_idle, st);
    return TRUE;
}

void wf_remove_window(App *app, guint64 wid, gboolean destroy_widget) {
    if (wf_map_get_u64(app->popups, wid)) { wf_remove_popup(app, wid); return; }
    wf_remove_popups_for_owner(app, wid);
    wf_map_remove_u64(app->pending_dialogs, wid);
    wf_map_remove_u64(app->dialog_retries, wid);
    if (app->active_wid == wid) app->active_wid = 0;
    WinState *st = wf_map_get_u64(app->windows, wid);
    if (!st) return;
    wf_map_remove_u64(app->windows, wid);
    wf_resize_cancel_timers(st);
    if (st->window) {
        GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(st->window));
        if (surf) g_signal_handlers_disconnect_by_data(surf, st);
        g_signal_handlers_disconnect_by_data(st->window, st);
    }
    if (st->picture) g_signal_handlers_disconnect_by_data(st->picture, st);
    /* Destroy while WinState/IMContext are still valid: GTK emits focus-out/leave during
     * destruction and those controllers still reference st. */
    if (st->window && destroy_widget) gtk_window_destroy(GTK_WINDOW(st->window));
    if (st->im) {
        g_signal_handlers_disconnect_by_data(st->im, st);
        gtk_im_context_reset(st->im);
        gtk_im_context_focus_out(st->im);
        g_clear_object(&st->im);
    }
    g_clear_object(&st->texture);
    g_free(st);
    wf_client_log("window removed %#llx", (unsigned long long)wid);
}

/* ---------------- window creation ---------------- */

static gboolean on_map_cb(GtkWidget *widget, gpointer data) {
    (void)widget;
    WinState *st = data;
    {
        AppIdentity *aid = g_app_identities
            ? g_hash_table_lookup(g_app_identities, GUINT_TO_POINTER(st->ev.pid)) : NULL;
        if (aid && aid->app_id && *aid->app_id) apply_identity_to_window(st, aid);
    }
    gtk_im_context_set_client_widget(st->im, st->picture);
    gtk_widget_grab_focus(st->picture);
    if (!st->im_anchor_set) {
        st->im_anchor_set = TRUE;
        st->im_ax = 24; st->im_ay = 64; st->im_ah = 20;
    }
    wf_apply_im_anchor(st, "map");
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(st->window));
    if (surf) {
        g_signal_handlers_disconnect_by_data(surf, st);
        g_signal_connect(surf, "notify::width", G_CALLBACK(on_surface_size_notify), st);
        g_signal_connect(surf, "notify::height", G_CALLBACK(on_surface_size_notify), st);
    }
    wf_schedule_window_size_sync(st, TRUE, 25);
    if (st->guest_maximized) {
        wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
        gtk_window_maximize(GTK_WINDOW(st->window));
        wf_handle_host_window_state(st, TRUE,
            gtk_window_is_fullscreen(GTK_WINDOW(st->window)));
        wf_update_content_fit(st);
    }
    return FALSE;
}

static void on_focus_enter(GtkEventControllerFocus *c, gpointer data) {
    (void)c;
    WinState *st = data;
    wf_client_log("IM focus-in %#llx", (unsigned long long)st->wid);
    st->app->active_wid = st->wid;
    gtk_im_context_focus_in(st->im);
    if (!st->im_anchor_set) {
        st->im_anchor_set = TRUE;
        st->im_ax = 24; st->im_ay = 64; st->im_ah = 20;
    }
    wf_apply_im_anchor(st, "focus");
    wf_push_input_focus(&st->app->gm, st->wid);
}

static void on_focus_leave(GtkEventControllerFocus *c, gpointer data) {
    (void)c;
    WinState *st = data;
    wf_client_log("IM focus-out %#llx", (unsigned long long)st->wid);
    if (st->app->active_wid == st->wid) st->app->active_wid = 0;
    gtk_im_context_reset(st->im);
    gtk_im_context_focus_out(st->im);
    st->pressed_mask = 0;
}

/* ---------------- mouse/keyboard callbacks (forward declarations) ---------------- */

static gboolean on_key_pressed(GtkEventControllerKey *c, guint keyval, guint keycode,
                               GdkModifierType state, gpointer data);
static gboolean on_key_released(GtkEventControllerKey *c, guint keyval, guint keycode,
                                GdkModifierType state, gpointer data);
static void on_motion(GtkEventControllerMotion *c, double x, double y, gpointer data);
static void on_motion_enter(GtkEventControllerMotion *c, double x, double y, gpointer data);
static void on_motion_leave(GtkEventControllerMotion *c, gpointer data);
static void on_click(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data);
static void on_click_released(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data);
static gboolean on_scroll(GtkEventControllerScroll *c, double dx, double dy, gpointer data);

/* Create (or retry creating) the host GTK window for a Windows HWND.
 *
 * Dialogs (#32770) may wait in pending_dialogs until an owner window with the same PID exists;
 * filtered non-dialog windows must match the configured title/class terms. Once created, the
 * window wires GTK controllers/signals, loads per-process taskbar identity and Wayland app_id,
 * presents itself, and requests capture from the agent. All widget lifetime rules are documented
 * at the callbacks below (notably deferred destruction to keep focus-out callbacks safe). */
void wf_ensure_window(App *app, const WfEvent *ev, gboolean retry) {
    guint64 wid = ev->window_id;
    if (wf_map_get_u64(app->windows, wid) || wf_map_get_u64(app->failed, wid)) return;
    gboolean is_dialog = !strcmp(ev->cls, "#32770");
    /* DWM creates a temporary "Ghost" window when an app is not responding; it has no
     * useful content and would only create a duplicate black/unresponsive Linux window. */
    if (!strcmp(ev->cls, "Ghost")) return;
    guint64 parent_wid = 0;
    gboolean has_parent = is_dialog && dialog_parent_for(app, ev, &parent_wid);
    gboolean matches = window_matches_ev(app, ev);
    gboolean filter = has_filter(app);
    if (!has_parent) {
        if (is_dialog && !matches) {
            gint *tries_ptr = wf_map_get_u64(app->dialog_retries, wid);
            gint tries = tries_ptr ? *tries_ptr : 0;
            if (tries == 0 && !retry) {
                char *title = wf_safe_str(ev->title, sizeof(ev->title));
                wf_client_log("dialog %#llx waiting for owner window (pid=%u title='%s')",
                              (unsigned long long)wid, ev->pid, title);
                g_free(title);
            }
            WfEvent *copy = g_new(WfEvent, 1);
            *copy = *ev;
            wf_map_put_u64(app->pending_dialogs, wid, copy);
            if (tries < 30) {
                gint *nt = g_new(gint, 1);
                *nt = tries + 1;
                wf_map_put_u64(app->dialog_retries, wid, nt);
                schedule_dialog_retry(app, wid);
            }
            return;
        }
        if (filter && !matches) return;
        if (!filter && (ev->cw < 160 || ev->ch < 100)) return;
    }
    wf_map_remove_u64(app->pending_dialogs, wid);
    wf_map_remove_u64(app->dialog_retries, wid);

    WinState *st = g_new0(WinState, 1);
    st->app = app;
    st->wid = wid;
    st->ev = *ev;
    st->cw = ev->cw; st->ch = ev->ch;
    st->frame_cx = ev->cx; st->frame_cy = ev->cy;
    st->frame_client_x = ev->cx; st->frame_client_y = ev->cy;
    st->frame_client_w = ev->cw; st->frame_client_h = ev->ch;
    st->content_w = wf_ev_frame_w(ev);
    st->content_h = wf_ev_frame_h(ev);
    st->menu_h = MAX(0, ev->menu_h);
    st->resizable = (ev->flags & WF_EVTF_RESIZABLE) != 0;
    st->guest_maximized = (ev->flags & WF_EVTF_MAXIMIZED) != 0;
    st->im_anchor_set = TRUE;
    st->im_ax = 24; st->im_ay = 64; st->im_ah = 20;

    GtkWidget *w = gtk_application_window_new(app->gtk_app);
    st->window = w;
    gtk_widget_add_css_class(w, "winferry-forward");
    char *title = wf_safe_str(ev->title, sizeof(ev->title));
    gtk_window_set_title(GTK_WINDOW(w), *title ? title : "WinFerry");
    g_free(title);
    if (has_parent) {
        WinState *parent = wf_window_find(app, parent_wid);
        if (parent && parent->window)
            gtk_window_set_transient_for(GTK_WINDOW(w), GTK_WINDOW(parent->window));
    }
    if (app->windows_titlebar) {
        gtk_window_set_decorated(GTK_WINDOW(w), FALSE);
        int est_w = wf_ev_frame_w(ev);
        int est_h = wf_ev_frame_h(ev);
        gtk_window_set_default_size(GTK_WINDOW(w), MAX(est_w, 200), MAX(est_h, 120));
    } else {
        gtk_window_set_default_size(GTK_WINDOW(w), MAX(ev->cw, 200),
                                    MAX(ev->ch + MAX(0, ev->menu_h), 120));
    }
    GtkWidget *pic = wf_view_new();
    st->picture = pic;
    gtk_widget_set_hexpand(pic, TRUE);
    gtk_widget_set_vexpand(pic, TRUE);
    gtk_widget_set_focusable(pic, TRUE);
    GtkWidget *overlay = gtk_overlay_new();
    st->overlay = overlay;
    gtk_overlay_set_child(GTK_OVERLAY(overlay), pic);
    gtk_window_set_child(GTK_WINDOW(w), overlay);
    gtk_window_set_focus(GTK_WINDOW(w), pic);
    apply_window_constraints(st);
    wf_map_put_u64(app->windows, wid, st);

    g_signal_connect(w, "notify::default-width", G_CALLBACK(on_default_size_notify), st);
    g_signal_connect(w, "notify::default-height", G_CALLBACK(on_default_size_notify), st);
    g_signal_connect(w, "notify::maximized", G_CALLBACK(on_host_state_notify), st);
    g_signal_connect(w, "notify::fullscreened", G_CALLBACK(on_host_state_notify), st);
    g_signal_connect(w, "close-request", G_CALLBACK(on_close_request), st);
    g_signal_connect(w, "map", G_CALLBACK(on_map_cb), st);

    /* Linux input method: compose locally and send committed UTF-16 text. */
    GtkIMContext *im = gtk_im_multicontext_new();
    st->im = im;
    gtk_im_context_set_client_widget(im, pic);
    gtk_im_context_set_use_preedit(im, TRUE);
    g_signal_connect(im, "commit", G_CALLBACK(im_commit_cb), st);
    g_signal_connect(im, "preedit-changed", G_CALLBACK(im_preedit_changed_cb), st);
    g_signal_connect(im, "delete-surrounding", G_CALLBACK(im_delete_cb), st);

    GtkEventController *fc = gtk_event_controller_focus_new();
    g_signal_connect(fc, "enter", G_CALLBACK(on_focus_enter), st);
    g_signal_connect(fc, "leave", G_CALLBACK(on_focus_leave), st);
    gtk_widget_add_controller(w, fc);

    GtkEventController *kc = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(kc, GTK_PHASE_CAPTURE);
    g_signal_connect(kc, "key-pressed", G_CALLBACK(on_key_pressed), st);
    g_signal_connect(kc, "key-released", G_CALLBACK(on_key_released), st);
    gtk_widget_add_controller(w, kc);

    GtkEventController *mc = gtk_event_controller_motion_new();
    g_signal_connect(mc, "motion", G_CALLBACK(on_motion), st);
    g_signal_connect(mc, "enter", G_CALLBACK(on_motion_enter), st);
    g_signal_connect(mc, "leave", G_CALLBACK(on_motion_leave), st);
    gtk_widget_add_controller(pic, mc);

    GtkGesture *gc = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gc), 0);
    g_signal_connect(gc, "pressed", G_CALLBACK(on_click), st);
    g_signal_connect(gc, "released", G_CALLBACK(on_click_released), st);
    gtk_widget_add_controller(pic, GTK_EVENT_CONTROLLER(gc));

    GtkEventController *sc = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(sc, "scroll", G_CALLBACK(on_scroll), st);
    gtk_widget_add_controller(pic, sc);

    wf_identity_apply_or_fetch(app, st, ev->pid);
    gtk_window_present(GTK_WINDOW(w));
    wf_app_command(app, WF_CMD_CAPTURE_START, wid, 0, 0, 0, 0);

    char *cls = wf_safe_str(ev->cls, sizeof(ev->cls));
    char *ttl = wf_safe_str(ev->title, sizeof(ev->title));
    if (has_parent)
        wf_client_log("window add %#llx class=%s title='%s' client=%dx%d outer=%dx%d dialog-parent=%#llx",
                      (unsigned long long)wid, cls, ttl, ev->cw, ev->ch, ev->ww, ev->wh,
                      (unsigned long long)parent_wid);
    else
        wf_client_log("window add %#llx class=%s title='%s' client=%dx%d outer=%dx%d",
                      (unsigned long long)wid, cls, ttl, ev->cw, ev->ch, ev->ww, ev->wh);
    g_free(cls); g_free(ttl);

    if (strcmp(ev->cls, "#32770") != 0) {
        GArray *same_pid = g_array_new(FALSE, FALSE, sizeof(guint64));
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, app->pending_dialogs);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            WfEvent *dev = v;
            if (dev->pid == ev->pid) {
                guint64 dwid = dev->window_id;
                g_array_append_val(same_pid, dwid);
            }
        }
        for (guint i = 0; i < same_pid->len; i++) {
            guint64 dwid = g_array_index(same_pid, guint64, i);
            WfEvent *dev = wf_map_get_u64(app->pending_dialogs, dwid);
            if (dev && !wf_map_get_u64(app->windows, dwid)) {
                WfEvent copy = *dev;
                wf_ensure_window(app, &copy, TRUE);
            }
        }
        g_array_free(same_pid, TRUE);
    }
}

void wf_handle_window_update(App *app, const WfEvent *ev) {
    guint64 wid = ev->window_id;
    WfEvent *pending = wf_map_get_u64(app->pending_dialogs, wid);
    if (pending) *pending = *ev;
    WinState *st = wf_window_find(app, wid);
    if (!st) { wf_ensure_window(app, ev, FALSE); return; }
    st->ev = *ev;
    int old_cw = st->cw, old_ch = st->ch;
    int old_content_w = st->content_w, old_content_h = st->content_h;
    int old_menu_h = st->menu_h;
    st->cw = ev->cw;
    st->ch = ev->ch;
    st->menu_h = MAX(0, ev->menu_h);
    gboolean minimized = (ev->flags & WF_EVTF_MINIMIZED) != 0;
    if (minimized && !st->guest_minimized) {
        st->guest_minimized = TRUE;
        wf_client_log("guest minimized %#llx -> minimizing Linux window", (unsigned long long)wid);
        if (st->taskbar_lease) {
            st->taskbar_lease = FALSE;
            wf_app_command_flags(app, WF_CMD_TASKBAR_SYNC, 0, wid,
                                 (int32_t)app->session_id, 0, 0, 0);
        }
        wf_app_command(app, WF_CMD_CAPTURE_STOP, wid, 0, 0, 0, 0);
        gtk_window_minimize(GTK_WINDOW(st->window));
    } else if (!minimized && st->guest_minimized) {
        st->guest_minimized = FALSE;
        wf_client_log("guest restored %#llx -> restoring Linux window", (unsigned long long)wid);
        wf_app_command(app, WF_CMD_CAPTURE_START, wid, 0, 0, 0, 0);
        gtk_window_unminimize(GTK_WINDOW(st->window));
        gtk_window_present(GTK_WINDOW(st->window));
        if (st->guest_maximized) {
            GtkWindow *win = GTK_WINDOW(st->window);
            wf_handle_host_window_state(st, gtk_window_is_maximized(win),
                                        gtk_window_is_fullscreen(win));
        }
    }
    gboolean maximized = (ev->flags & WF_EVTF_MAXIMIZED) != 0;
    if (maximized) st->guest_maximize_pending = FALSE;
    /* Minimizing a maximized Windows window clears IsZoomed() while iconic; do not treat
     * that as a genuine restore, otherwise the host unmaximizes/re-maximizes on every
     * minimize/restore cycle and releases the taskbar lease unnecessarily. */
    if (!minimized && maximized != st->guest_maximized) {
        gboolean transient_restore = !maximized && st->guest_maximized &&
            st->guest_maximize_pending &&
            g_get_monotonic_time() < st->guest_maximize_pending_until_us;
        if (!transient_restore) wf_set_guest_maximized(st, maximized);
    }
    if (app->windows_titlebar) {
        st->frame_cx = ev->cx; st->frame_cy = ev->cy;
        st->frame_client_x = ev->cx; st->frame_client_y = ev->cy;
        st->frame_client_w = st->cw; st->frame_client_h = st->ch;
        st->content_w = wf_ev_frame_w(ev);
        st->content_h = wf_ev_frame_h(ev);
    }
    apply_window_constraints(st);
    char *title = wf_safe_str(ev->title, sizeof(ev->title));
    const char *cur = gtk_window_get_title(GTK_WINDOW(st->window));
    if (g_strcmp0(title, cur) != 0) gtk_window_set_title(GTK_WINDOW(st->window), *title ? title : "WinFerry");
    g_free(title);
    wf_map_remove_u64(app->failed, wid);
    if (old_cw != st->cw || old_ch != st->ch)
        wf_client_log("guest client %#llx: %dx%d -> %dx%d", (unsigned long long)wid,
                      old_cw, old_ch, st->cw, st->ch);
    if (old_cw != st->cw || old_ch != st->ch || old_menu_h != st->menu_h ||
        old_content_w != st->content_w || old_content_h != st->content_h) {
        wf_update_content_fit(st);
        wf_apply_im_anchor(st, "resize");
        wf_win_geometry_changed(st, "event");
    } else if (st->guest_maximized) {
        wf_update_content_fit(st);
    }
    wf_update_im_anchor_from_event(st, ev);
}

/* ---------------- input ---------------- */

void wf_app_send_text(App *app, guint64 wid, const char *utf8) {
    wf_push_input_text(&app->gm, wid, utf8);
}

static int map_button(guint button) {
    if (button == GDK_BUTTON_PRIMARY) return 1;
    if (button == GDK_BUTTON_SECONDARY) return 2;
    if (button == GDK_BUTTON_MIDDLE) return 3;
    return 0;
}

static gboolean window_to_guest_mouse(WinState *st, double x, double y, int *gx, int *gy) {
    int pw = gtk_widget_get_width(st->picture), ph = gtk_widget_get_height(st->picture);
    if (pw <= 0 || ph <= 0) return FALSE;
    if (st->app->windows_titlebar) {
        int dw = st->content_w ? st->content_w : st->frame_w;
        int dh = st->content_h ? st->content_h : st->frame_h;
        if (dw <= 0 || dh <= 0) return FALSE;
        double fx = x * dw / pw, fy = y * dh / ph;
        if (fx < 0 || fy < 0 || fx >= dw || fy >= dh) return FALSE;
        *gx = (int)lround(fx) - st->frame_cx;
        *gy = (int)lround(fy) - st->frame_cy;
        return TRUE;
    }
    int dh = st->ch + MAX(0, st->menu_h);
    int tx = (int)(x * st->cw / pw), ty = (int)(y * dh / ph);
    if (tx < 0 || ty < 0 || tx >= st->cw || ty >= dh) return FALSE;
    *gx = tx; *gy = ty - MAX(0, st->menu_h);
    return TRUE;
}

static const char *edge_cursor_name(GdkSurfaceEdge edge) {
    switch (edge) {
    case GDK_SURFACE_EDGE_NORTH: case GDK_SURFACE_EDGE_SOUTH: return "ns-resize";
    case GDK_SURFACE_EDGE_WEST: case GDK_SURFACE_EDGE_EAST: return "ew-resize";
    case GDK_SURFACE_EDGE_NORTH_WEST: case GDK_SURFACE_EDGE_SOUTH_EAST: return "nwse-resize";
    case GDK_SURFACE_EDGE_NORTH_EAST: case GDK_SURFACE_EDGE_SOUTH_WEST: return "nesw-resize";
    default: return NULL;
    }
}

static void set_picture_cursor(WinState *st, const char *name) {
    if (st->cursor_name == name || (st->cursor_name && name && !strcmp(st->cursor_name, name))) return;
    st->cursor_name = name;
    gtk_widget_set_cursor_from_name(st->picture, name);
    if (g_getenv("WF_CURSOR_DEBUG"))
        wf_client_log("cursor %#llx -> %s", (unsigned long long)st->wid, name ? name : "default");
}

static gboolean edge_at(WinState *st, double x, double y, GdkSurfaceEdge *out) {
    if (!st->resizable) return FALSE;
    int pw = gtk_widget_get_width(st->picture), ph = gtk_widget_get_height(st->picture);
    if (pw <= 0 || ph <= 0) return FALSE;
    const double g = 6.0;
    gboolean west = x <= g, east = x >= pw - g, north = y <= g, south = y >= ph - g;
    if (north && west) *out = GDK_SURFACE_EDGE_NORTH_WEST;
    else if (north && east) *out = GDK_SURFACE_EDGE_NORTH_EAST;
    else if (south && west) *out = GDK_SURFACE_EDGE_SOUTH_WEST;
    else if (south && east) *out = GDK_SURFACE_EDGE_SOUTH_EAST;
    else if (north) *out = GDK_SURFACE_EDGE_NORTH;
    else if (south) *out = GDK_SURFACE_EDGE_SOUTH;
    else if (west) *out = GDK_SURFACE_EDGE_WEST;
    else if (east) *out = GDK_SURFACE_EDGE_EAST;
    else return FALSE;
    return TRUE;
}

static void update_hover_cursor(WinState *st, double x, double y) {
    if (!st->app->windows_titlebar || st->host_dragging) return;
    GdkSurfaceEdge edge;
    set_picture_cursor(st, edge_at(st, x, y, &edge) ? edge_cursor_name(edge) : NULL);
}

static gboolean drag_timeout_cb(gpointer data) {
    WinState *st = data;
    st->drag_timeout = 0;
    wf_clear_host_drag(st);
    return G_SOURCE_REMOVE;
}

static void begin_host_drag(WinState *st) {
    st->host_dragging = TRUE;
    st->last_host_interaction_us = g_get_monotonic_time();
    st->host_align_active = FALSE;
    st->host_align_attempts = 0;
    st->pending_active = FALSE;
    wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
    if (st->settle_timeout) { g_source_remove(st->settle_timeout); st->settle_timeout = 0; }
    if (st->drag_timeout) { g_source_remove(st->drag_timeout); st->drag_timeout = 0; }
    st->drag_timeout = g_timeout_add(90, drag_timeout_cb, st);
}

static gboolean try_host_drag_or_resize(GtkGestureClick *gesture, WinState *st, double x, double y) {
    if (!st->app->windows_titlebar || st->host_dragging) return FALSE;
    int pw = gtk_widget_get_width(st->picture), ph = gtk_widget_get_height(st->picture);
    if (pw <= 0 || ph <= 0) return FALSE;
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(st->window));
    if (!surface) return FALSE;
    GdkDevice *dev = gtk_event_controller_get_current_event_device(GTK_EVENT_CONTROLLER(gesture));
    if (!dev) {
        GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(st->window));
        if (seat) dev = gdk_seat_get_pointer(seat);
    }
    if (!dev) return FALSE;
    guint32 ts = gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(gesture));
    GdkSurfaceEdge edge;
    if (!edge_at(st, x, y, &edge)) {
        int dw = st->content_w ? st->content_w : st->frame_w;
        int dh = st->content_h ? st->content_h : st->frame_h;
        if (dw <= 0 || dh <= 0) return FALSE;
        double fx = x * dw / pw, fy = y * dh / ph;
        double scale = (st->ev.dpi ? st->ev.dpi : 96) / 96.0;
        double title_h = MAX(20.0, round(32 * scale));
        double caption_w = round(138 * scale);
        if (fy < title_h && fx < st->content_w - caption_w) {
            gdk_toplevel_begin_move(GDK_TOPLEVEL(surface), dev, 1, x, y, ts);
            wf_client_log("host begin_move %#llx at (%.0f,%.0f) t=%u",
                          (unsigned long long)st->wid, x, y, ts);
            begin_host_drag(st);
            return TRUE;
        }
        return FALSE;
    }
    gdk_toplevel_begin_resize(GDK_TOPLEVEL(surface), edge, dev, 1, x, y, ts);
    wf_client_log("host begin_resize %#llx edge=%s at (%.0f,%.0f) t=%u",
                  (unsigned long long)st->wid, edge_cursor_name(edge) ? edge_cursor_name(edge) : "?",
                  x, y, ts);
    begin_host_drag(st);
    return TRUE;
}

static void on_click(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data) {
    WinState *st = data;
    st->last_click_x = x; st->last_click_y = y;
    if (st->host_dragging) { wf_clear_host_drag(st); return; }
    int b = map_button(gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)));
    if (!b) return;
    if (st->app->windows_titlebar && b == 1 && n_press == 1) {
        if (try_host_drag_or_resize(gesture, st, x, y)) return;
    }
    int gx, gy;
    if (window_to_guest_mouse(st, x, y, &gx, &gy)) {
        wf_push_input_mouse_move(&st->app->gm, st->wid, gx, gy);
        if (b == 1) {
            int cx = CLAMP(gx, 0, MAX(0, st->cw - 1));
            int cy = CLAMP(gy, 0, MAX(0, st->ch - 1));
            wf_set_im_anchor(st, cx, cy, 20, "click");
        }
    } else if (b == 1) {
        int pw = gtk_widget_get_width(st->picture), ph = gtk_widget_get_height(st->picture);
        int dh = st->ch + MAX(0, st->menu_h);
        int gx2 = pw > 0 ? (int)lround(x * st->cw / pw) : (int)x;
        int gy2 = ph > 0 ? (int)lround(y * dh / ph) - MAX(0, st->menu_h) : (int)y;
        wf_set_im_anchor(st, gx2, gy2, 20, "click");
    }
    wf_push_input_mouse_button(&st->app->gm, st->wid, b, TRUE);
    st->pressed_mask |= 1u << (b - 1);
}

static void on_click_released(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data) {
    (void)n_press;
    WinState *st = data;
    if (st->host_dragging) { wf_clear_host_drag(st); return; }
    int b = map_button(gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)));
    if (!b) {
        for (int i = 1; i <= 3; i++)
            if (st->pressed_mask == (1u << (i - 1))) { b = i; break; }
    }
    if (!b) return;
    int gx, gy;
    if (window_to_guest_mouse(st, x, y, &gx, &gy))
        wf_push_input_mouse_move(&st->app->gm, st->wid, gx, gy);
    if (st->pressed_mask & (1u << (b - 1))) {
        wf_push_input_mouse_button(&st->app->gm, st->wid, b, FALSE);
        st->pressed_mask &= ~(1u << (b - 1));
    }
}

static void on_motion(GtkEventControllerMotion *c, double x, double y, gpointer data) {
    (void)c;
    WinState *st = data;
    if (st->host_dragging) return;
    update_hover_cursor(st, x, y);
    int gx, gy;
    if (window_to_guest_mouse(st, x, y, &gx, &gy))
        wf_push_input_mouse_move(&st->app->gm, st->wid, gx, gy);
}

static void on_motion_enter(GtkEventControllerMotion *c, double x, double y, gpointer data) {
    (void)c;
    update_hover_cursor(data, x, y);
}

static void on_motion_leave(GtkEventControllerMotion *c, gpointer data) {
    (void)c;
    WinState *st = data;
    if (st->app->windows_titlebar && !st->host_dragging) set_picture_cursor(st, NULL);
}

static uint32_t wheel_modifiers(GtkEventController *controller) {
    GdkModifierType state = gtk_event_controller_get_current_event_state(controller);
    uint32_t mods = 0;
    if (state & GDK_CONTROL_MASK) mods |= WF_INPUTF_CTRL;
    if (state & GDK_SHIFT_MASK) mods |= WF_INPUTF_SHIFT;
    if (state & GDK_ALT_MASK) mods |= WF_INPUTF_ALT;
    return mods;
}

static gboolean on_scroll(GtkEventControllerScroll *c, double dx, double dy, gpointer data) {
    (void)dx;
    WinState *st = data;
    /* Preserve Ctrl/Shift/Alt so Windows text editors receive Ctrl+wheel zoom just like
     * native input; the agent brackets the wheel with modifier key events. */
    wf_push_input_mouse_wheel(&st->app->gm, st->wid, (int)(-dy * 120.0),
                              wheel_modifiers(GTK_EVENT_CONTROLLER(c)));
    return TRUE;
}

static WfInputEvent input_key(uint64_t wid, uint32_t vk, gboolean keyup, gboolean extended) {
    return wf_input_make(WF_INPUT_KEY, (keyup ? WF_INPUTF_KEYUP : 0) | (extended ? WF_INPUTF_EXTENDED : 0),
                         wid, (int32_t)vk, 0, 0, 0);
}

static void send_key_event(App *app, guint64 wid, uint32_t vk, gboolean keyup, gboolean extended) {
    WfInputEvent ev = input_key(wid, vk, keyup, extended);
    wf_push_input(&app->gm, &ev);
}

static void send_key_press_pair(App *app, guint64 wid, uint32_t vk, gboolean extended) {
    send_key_event(app, wid, vk, FALSE, extended);
    send_key_event(app, wid, vk, TRUE, extended);
}

static gboolean key_special(guint keyval, uint32_t *vk, gboolean *ext) {
    struct { guint kv; uint32_t vk; gboolean ext; } table[] = {
        { GDK_KEY_BackSpace, 0x08, FALSE }, { GDK_KEY_Tab, 0x09, FALSE },
        { GDK_KEY_Return, 0x0D, FALSE }, { GDK_KEY_KP_Enter, 0x0D, FALSE },
        { GDK_KEY_Escape, 0x1B, FALSE }, { GDK_KEY_Delete, 0x2E, TRUE },
        { GDK_KEY_Home, 0x24, TRUE }, { GDK_KEY_End, 0x23, TRUE },
        { GDK_KEY_Page_Up, 0x21, TRUE }, { GDK_KEY_Page_Down, 0x22, TRUE },
        { GDK_KEY_Up, 0x26, TRUE }, { GDK_KEY_Down, 0x28, TRUE },
        { GDK_KEY_Left, 0x25, TRUE }, { GDK_KEY_Right, 0x27, TRUE },
        { GDK_KEY_Insert, 0x2D, TRUE },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(table); i++) {
        if (keyval == table[i].kv) { *vk = table[i].vk; *ext = table[i].ext; return TRUE; }
    }
    return FALSE;
}

static gboolean on_key_pressed(GtkEventControllerKey *controller, guint keyval, guint keycode,
                               GdkModifierType state, gpointer data) {
    WinState *st = data;
    App *app = st->app;
    gboolean ctrl = (state & GDK_CONTROL_MASK) != 0;
    gboolean alt = (state & GDK_ALT_MASK) != 0;
    gboolean shift = (state & GDK_SHIFT_MASK) != 0;
    uint32_t sk_vk = 0;
    gboolean sk_ext = FALSE;
    gboolean is_special = key_special(keyval, &sk_vk, &sk_ext);
    gboolean is_func = keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F12;

    /* Give the host IME the first chance to consume every key event, including Ctrl/Alt
     * combinations. IBus engine-switch hotkeys (Ctrl+Space, Alt+Shift, Alt+grave, ...) must
     * reach the input method context; consuming them here would make input-method switching
     * impossible in forwarded windows. If the IME does not consume the key, normal Windows
     * shortcuts and text input are handled below. */
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(st->window));
    GdkDevice *dev = gtk_event_controller_get_current_event_device(GTK_EVENT_CONTROLLER(controller));
    if (!dev) {
        GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(st->window));
        if (seat) dev = gdk_seat_get_keyboard(seat);
    }
    guint32 tm = gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(controller));
    if (gtk_im_context_filter_key(st->im, TRUE, surface, dev, tm, keycode, state, 0))
        return TRUE;

    uint32_t mods[3];
    guint nmods = 0;
    if (ctrl) mods[nmods++] = 0x11;
    if (alt) mods[nmods++] = 0x12;
    if (shift) mods[nmods++] = 0x10;

    if (is_special || is_func) {
        uint32_t vk = is_special ? sk_vk : (uint32_t)(0x70 + (keyval - GDK_KEY_F1));
        gboolean ext = is_special ? sk_ext : FALSE;
        for (guint i = 0; i < nmods; i++) send_key_event(app, st->wid, mods[i], FALSE, FALSE);
        send_key_press_pair(app, st->wid, vk, ext);
        for (guint i = nmods; i > 0; i--) send_key_event(app, st->wid, mods[i - 1], TRUE, FALSE);
        return TRUE;
    }
    if (ctrl || alt) {
        gunichar uni = gdk_keyval_to_unicode(keyval);
        uint32_t vk = 0;
        if (uni >= 0x20 && uni < 0x7f) {
            char ch = g_ascii_toupper((char)uni);
            if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) vk = (uint32_t)ch;
            else if (shift) {
                const char *syms = ")!@#$%^&*(";
                const char *pos = strchr(syms, ch);
                if (pos) vk = (uint32_t)('0' + (pos - syms));
            }
        }
        if (vk) {
            for (guint i = 0; i < nmods; i++) send_key_event(app, st->wid, mods[i], FALSE, FALSE);
            send_key_press_pair(app, st->wid, vk, FALSE);
            for (guint i = nmods; i > 0; i--) send_key_event(app, st->wid, mods[i - 1], TRUE, FALSE);
            return TRUE;
        }
        return FALSE;
    }
    if (state & (GDK_SUPER_MASK | GDK_META_MASK)) return FALSE;
    gunichar uni = gdk_keyval_to_unicode(keyval);
    if (uni >= 0x20 && uni != 0x7f) {
        char utf8[8];
        int n = g_unichar_to_utf8(uni, utf8);
        utf8[n] = 0;
        wf_app_send_text(app, st->wid, utf8);
        return TRUE;
    }
    return FALSE;
}

static gboolean on_key_released(GtkEventControllerKey *controller, guint keyval, guint keycode,
                                GdkModifierType state, gpointer data) {
    (void)keyval;
    WinState *st = data;
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(st->window));
    GdkDevice *dev = gtk_event_controller_get_current_event_device(GTK_EVENT_CONTROLLER(controller));
    if (!dev) {
        GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(st->window));
        if (seat) dev = gdk_seat_get_keyboard(seat);
    }
    guint32 tm = gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(controller));
    return gtk_im_context_filter_key(st->im, FALSE, surface, dev, tm, keycode, state, 0);
}
