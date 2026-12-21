/* Win32 popup menus (#32768), ComboBox drop-downs (ComboLBox) and MFC owned popups are
 * rendered as GtkPopover surfaces anchored to the owner window's Picture.
 *
 * Popups are short-lived top-level HWNDs detached from the owner's client coordinates. The
 * agent reports them with WF_EVTF_POPUP; the client captures their frames, positions a square
 * GtkPopover at the owner-relative screen offset (no arrow, no autohide), forwards motion,
 * buttons and wheel events in owner-client coordinates, and releases pressed buttons when the
 * popup disappears. Menus are matched to the owner by process id, preferring the active window.
 */
#include "wf_client.h"
#include <math.h>
#include <string.h>

typedef struct {
    App *app;
    guint64 wid;
} RetryCtx;

Popup *wf_popup_find(App *app, guint64 wid) {
    return wf_map_get_u64(app->popups, wid);
}

static void popup_owner_for(App *app, const WfEvent *ev, guint64 *out_wid, gboolean *found) {
    *found = FALSE;
    guint64 fallback = 0;
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, app->windows);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        WinState *st = v;
        if (st->ev.pid != ev->pid) continue;
        fallback = st->wid;
        if (st->wid == app->active_wid) {
            *out_wid = st->wid;
            *found = TRUE;
            return;
        }
    }
    if (fallback) { *out_wid = fallback; *found = TRUE; }
}

static void release_popup_buttons(Popup *pop) {
    if (!pop->pressed_mask) return;
    WinState *ost = wf_window_find(pop->app, pop->owner);
    if (!ost) { pop->pressed_mask = 0; return; }
    int gx = (int)lround(pop->popup_cx + pop->last_x / pop->sx - pop->owner_cx);
    int gy = (int)lround(pop->popup_cy + pop->last_y / pop->sy - pop->owner_cy);
    wf_push_input_mouse_move(&pop->app->gm, pop->owner, gx, gy);
    for (int b = 1; b <= 3; b++) {
        if (pop->pressed_mask & (1u << (b - 1))) {
            wf_push_input_mouse_button(&pop->app->gm, pop->owner, b, FALSE);
        }
    }
    pop->pressed_mask = 0;
}

static void free_popup(Popup *pop) {
    if (!pop) return;
    release_popup_buttons(pop);
    if (pop->popover) {
        if (pop->shown) gtk_popover_popdown(GTK_POPOVER(pop->popover));
        if (gtk_widget_get_parent(pop->popover)) gtk_widget_unparent(pop->popover);
        pop->popover = NULL;
    }
    g_clear_object(&pop->texture);
    g_free(pop);
}

void wf_remove_popup(App *app, guint64 wid) {
    wf_map_remove_u64(app->pending_popups, wid);
    wf_map_remove_u64(app->popup_retries, wid);
    Popup *pop = wf_map_get_u64(app->popups, wid);
    if (!pop) return;
    wf_app_command(app, WF_CMD_CAPTURE_STOP, wid, 0, 0, 0, 0);
    wf_map_remove_u64(app->popups, wid);
    free_popup(pop);
    wf_client_log("popup removed %#llx", (unsigned long long)wid);
}

void wf_remove_popups_for_owner(App *app, guint64 owner_wid) {
    GArray *to_remove = g_array_new(FALSE, FALSE, sizeof(guint64));
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, app->popups);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        Popup *p = v;
        if (p->owner == owner_wid) {
            guint64 wid = p->wid;
            g_array_append_val(to_remove, wid);
        }
    }
    for (guint i = 0; i < to_remove->len; i++)
        wf_remove_popup(app, g_array_index(to_remove, guint64, i));
    g_array_free(to_remove, TRUE);
}

static int map_button(guint button) {
    if (button == GDK_BUTTON_PRIMARY) return 1;
    if (button == GDK_BUTTON_SECONDARY) return 2;
    if (button == GDK_BUTTON_MIDDLE) return 3;
    return 0;
}

static void owner_coords(Popup *pop, double lx, double ly, int *gx, int *gy) {
    *gx = (int)lround(pop->popup_cx + lx / pop->sx - pop->owner_cx);
    *gy = (int)lround(pop->popup_cy + ly / pop->sy - pop->owner_cy);
}

static void popup_motion(GtkEventControllerMotion *c, double x, double y, gpointer data) {
    (void)c;
    Popup *pop = data;
    if (!wf_window_find(pop->app, pop->owner)) return;
    int gx, gy;
    owner_coords(pop, x, y, &gx, &gy);
    if (g_getenv("WF_POPUP_DEBUG"))
        wf_client_log("popup motion %#llx local=(%.0f,%.0f)", (unsigned long long)pop->wid, x, y);
    wf_push_input_mouse_move(&pop->app->gm, pop->owner, gx, gy);
}

static void popup_click(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data) {
    (void)n_press;
    Popup *pop = data;
    if (!wf_window_find(pop->app, pop->owner)) return;
    int b = map_button(gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)));
    if (!b) return;
    int gx, gy;
    owner_coords(pop, x, y, &gx, &gy);
    pop->last_x = x; pop->last_y = y;
    if (g_getenv("WF_POPUP_DEBUG"))
        wf_client_log("popup click %#llx local=(%.0f,%.0f) btn=%d -> owner (%d,%d)",
                      (unsigned long long)pop->wid, x, y, b, gx, gy);
    wf_push_input_mouse_move(&pop->app->gm, pop->owner, gx, gy);
    wf_push_input_mouse_button(&pop->app->gm, pop->owner, b, TRUE);
    pop->pressed_mask |= 1u << (b - 1);
}

static void popup_released(GtkGestureClick *gesture, int n_press, double x, double y, gpointer data) {
    (void)n_press;
    Popup *pop = data;
    if (!wf_window_find(pop->app, pop->owner)) return;
    int b = map_button(gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)));
    if (!b) {
        for (int i = 1; i <= 3; i++)
            if (pop->pressed_mask == (1u << (i - 1))) { b = i; break; }
    }
    if (!b) return;
    int gx, gy;
    owner_coords(pop, x, y, &gx, &gy);
    wf_push_input_mouse_move(&pop->app->gm, pop->owner, gx, gy);
    if (pop->pressed_mask & (1u << (b - 1))) {
        wf_push_input_mouse_button(&pop->app->gm, pop->owner, b, FALSE);
        pop->pressed_mask &= ~(1u << (b - 1));
    }
}

static gboolean popup_scroll(GtkEventControllerScroll *c, double dx, double dy, gpointer data) {
    (void)dx;
    Popup *pop = data;
    if (wf_window_find(pop->app, pop->owner)) {
        GdkModifierType state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(c));
        uint32_t mods = 0;
        if (state & GDK_CONTROL_MASK) mods |= WF_INPUTF_CTRL;
        if (state & GDK_SHIFT_MASK) mods |= WF_INPUTF_SHIFT;
        if (state & GDK_ALT_MASK) mods |= WF_INPUTF_ALT;
        wf_push_input_mouse_wheel(&pop->app->gm, pop->owner, (int)(-dy * 120.0), mods);
    }
    return TRUE;
}

static gboolean retry_popup_cb(gpointer data) {
    RetryCtx *ctx = data;
    WfEvent *pending = wf_map_get_u64(ctx->app->pending_popups, ctx->wid);
    if (pending && !wf_map_get_u64(ctx->app->popups, ctx->wid)) {
        WfEvent ev = *pending;
        wf_ensure_popup(ctx->app, &ev);
    }
    g_free(ctx);
    return G_SOURCE_REMOVE;
}

gboolean wf_is_popup_event(const WfEvent *ev) {
    if (!ev) return FALSE;
    if (!strcmp(ev->cls, "#32770")) return FALSE;
    if (!strcmp(ev->cls, "#32768") || !strcmp(ev->cls, "ComboLBox")) return TRUE;
    return (ev->flags & WF_EVTF_POPUP) != 0;
}

void wf_ensure_popup(App *app, const WfEvent *ev) {
    guint64 wid = ev->window_id;
    if (wf_map_get_u64(app->popups, wid)) return;
    WfEvent *copy = g_new(WfEvent, 1);
    *copy = *ev;
    wf_map_put_u64(app->pending_popups, wid, copy);

    guint64 owner_wid = 0;
    gboolean found = FALSE;
    popup_owner_for(app, ev, &owner_wid, &found);
    if (!found) {
        gint *tries_ptr = wf_map_get_u64(app->popup_retries, wid);
        gint tries = tries_ptr ? *tries_ptr : 0;
        if (tries == 0)
            wf_client_log("popup %#llx waiting for owner window (pid=%u)", (unsigned long long)wid, ev->pid);
        if (tries < 30) {
            gint *nt = g_new(gint, 1);
            *nt = tries + 1;
            wf_map_put_u64(app->popup_retries, wid, nt);
            RetryCtx *ctx = g_new(RetryCtx, 1);
            ctx->app = app; ctx->wid = wid;
            g_timeout_add(100, retry_popup_cb, ctx);
        }
        return;
    }
    wf_map_remove_u64(app->pending_popups, wid);
    wf_map_remove_u64(app->popup_retries, wid);
    WinState *ost = wf_window_find(app, owner_wid);
    if (!ost) return;

    Popup *pop = g_new0(Popup, 1);
    pop->app = app;
    pop->wid = wid;
    pop->owner = owner_wid;
    pop->ev = *ev;
    pop->sx = pop->sy = 1.0;

    GtkWidget *ppic = gtk_picture_new();
    gtk_picture_set_content_fit(GTK_PICTURE(ppic), GTK_CONTENT_FIT_FILL);
    gtk_picture_set_can_shrink(GTK_PICTURE(ppic), FALSE);
    gtk_widget_set_focusable(ppic, FALSE);
    GtkWidget *popover = gtk_popover_new();
    gtk_widget_add_css_class(popover, "winferry-menu");
    gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
    gtk_popover_set_autohide(GTK_POPOVER(popover), FALSE);
    gtk_popover_set_child(GTK_POPOVER(popover), ppic);
    pop->picture = ppic;
    pop->popover = popover;
    wf_map_put_u64(app->popups, wid, pop);

    GtkEventController *mc = gtk_event_controller_motion_new();
    g_signal_connect(mc, "motion", G_CALLBACK(popup_motion), pop);
    gtk_widget_add_controller(ppic, mc);
    GtkGesture *gc = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gc), 0);
    g_signal_connect(gc, "pressed", G_CALLBACK(popup_click), pop);
    g_signal_connect(gc, "released", G_CALLBACK(popup_released), pop);
    gtk_widget_add_controller(ppic, GTK_EVENT_CONTROLLER(gc));
    GtkEventController *sc = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(sc, "scroll", G_CALLBACK(popup_scroll), pop);
    gtk_widget_add_controller(ppic, sc);

    wf_app_command(app, WF_CMD_CAPTURE_START, wid, 0, 0, 0, 0);
    char *cls = wf_safe_str(ev->cls, sizeof(ev->cls));
    char *title = wf_safe_str(ev->title, sizeof(ev->title));
    wf_client_log("popup add %#llx owner=%#llx class=%s title='%s'",
                  (unsigned long long)wid, (unsigned long long)owner_wid, cls, title);
    g_free(cls); g_free(title);
}

void wf_on_popup_frame(Popup *pop, const WfFrameDesc *d, const guint8 *payload) {
    App *app = pop->app;
    WinState *ost = wf_window_find(app, pop->owner);
    if (!ost) return;
    int w = (int)d->width, h = (int)d->height;
    int cx = d->cx, cy = d->cy, cw = d->cw, ch = d->ch;
    int csx = d->vis_x + cx, csy = d->vis_y + cy;
    if (csx < 0 || csy < 0 || cw <= 0 || ch <= 0 || csx + cw > w || csy + ch > h) return;
    size_t out_size = (size_t)cw * (size_t)ch * 4;
    guint8 *out = g_malloc(out_size);
    const guint8 *src = payload;
    size_t src_stride = (size_t)w * 4;
    size_t dst_stride = (size_t)cw * 4;
    for (int y = 0; y < ch; y++)
        memcpy(out + (size_t)y * dst_stride, src + (size_t)(csy + y) * src_stride + (size_t)csx * 4, dst_stride);
    GBytes *bytes = g_bytes_new_take(out, out_size);
    GdkTexture *tex = gdk_memory_texture_new(cw, ch, GDK_MEMORY_B8G8R8A8, bytes, (int)dst_stride);
    g_bytes_unref(bytes);
    if (!tex) { wf_client_log("popup texture error %#llx", (unsigned long long)pop->wid); return; }
    g_clear_object(&pop->texture);
    pop->texture = tex;
    gtk_picture_set_paintable(GTK_PICTURE(pop->picture), GDK_PAINTABLE(tex));
    pop->frames++;

    /* tex_x/tex_y are the visible-frame origin in guest screen coordinates and descriptor
     * cx/cy are client offsets relative to that frame; add them to get the popup's client
     * origin in guest screen coordinates for both WGC and GDI fallback captures. */
    int popup_client_x = d->tex_x + cx;
    int popup_client_y = d->tex_y + cy;

    int disp_x, disp_y, disp_w, disp_h;
    if (ost->frame_disp_w > 0 && ost->frame_disp_h > 0) {
        disp_x = ost->frame_disp_x; disp_y = ost->frame_disp_y;
        disp_w = ost->frame_disp_w; disp_h = ost->frame_disp_h;
    } else {
        const WfEvent *oev = &ost->ev;
        if (app->windows_titlebar) {
            disp_x = oev->wx; disp_y = oev->wy;
            disp_w = ost->content_w ? ost->content_w : oev->ww;
            disp_h = ost->content_h ? ost->content_h : oev->wh;
        } else {
            disp_x = oev->wx + oev->cx;
            disp_y = oev->wy + oev->cy - MAX(0, oev->menu_h);
            disp_w = ost->cw;
            disp_h = ost->ch + MAX(0, oev->menu_h);
        }
    }
    int owner_client_x = (ost->frame_disp_w > 0) ? ost->frame_client_ox
                                                 : ost->ev.wx + ost->ev.cx;
    int owner_client_y = (ost->frame_disp_w > 0) ? ost->frame_client_oy
                                                 : ost->ev.wy + ost->ev.cy;
    int pw = gtk_widget_get_width(ost->picture), ph = gtk_widget_get_height(ost->picture);
    if (pw <= 0 || ph <= 0 || disp_w <= 0 || disp_h <= 0) return;
    double sx = pw / disp_w, sy = ph / disp_h;
    int host_w = MAX(1, (int)lround(cw * sx));
    int host_h = MAX(1, (int)lround(ch * sy));
    int hx = (int)lround((popup_client_x - disp_x) * sx);
    int hy = (int)lround((popup_client_y - disp_y) * sy);
    pop->sx = sx; pop->sy = sy;
    pop->popup_cx = popup_client_x; pop->popup_cy = popup_client_y;
    pop->owner_cx = owner_client_x;
    pop->owner_cy = owner_client_y;
    gtk_widget_set_size_request(pop->picture, host_w, host_h);
    GdkRectangle rect;
    rect.x = hx + host_w / 2;
    rect.y = hy - 1;
    rect.width = 1; rect.height = 1;
    gtk_popover_set_pointing_to(GTK_POPOVER(pop->popover), &rect);
    if (!pop->shown) {
        gtk_widget_set_parent(pop->popover, ost->picture);
        gtk_popover_popup(GTK_POPOVER(pop->popover));
        pop->shown = TRUE;
    } else if (pop->host_w != host_w || pop->host_h != host_h) {
        gtk_widget_queue_resize(pop->popover);
    }
    pop->host_w = host_w; pop->host_h = host_h;
    wf_client_log("popup frame %#llx owner=%#llx crop=(%d,%d %dx%d) tex=%dx%d at host=(%d,%d)",
                      (unsigned long long)pop->wid, (unsigned long long)pop->owner,
                      cx, cy, cw, ch, w, h, hx, hy);
}
