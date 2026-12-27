/* GTK4 <-> Windows geometry synchronization.
 *
 * Design invariants:
 *   - The host toplevel follows the pointer/compositor immediately. Guest frame pixels never
 *     call gtk_window_set_default_size(), eliminating the old feedback loop where late Windows
 *     frames moved the Linux window after a drag ended.
 *   - Live resize coalesces to the newest target. The client sends SetWindowPos on a short
 *     throttle without waiting for stale acknowledgements; the Windows agent coalesces bursty
 *     SET_RECT commands so heavy applications jump straight to the latest geometry.
 *   - A bounded settle/alignment pass runs shortly after the last configure (currently 60 ms,
 *     with a 90 ms drag-end timeout) and may adjust the guest by at most a few pixels to match
 *     the host allocation 1:1. It never moves the host window.
 *   - Maximize/restore is synchronized in both directions with explicit agent commands, and
 *     WfView only stretches maximized content once its texture matches the current guest size.
 */
#include "wf_client.h"
#include <stdlib.h>

static void remove_source(guint *id) {
    if (*id) {
        g_source_remove(*id);
        *id = 0;
    }
}

static gint64 now_us(void) { return g_get_monotonic_time(); }

static int display_w(const WinState *st) {
    return st->app->windows_titlebar ? st->content_w : st->cw;
}
static int display_h(const WinState *st) {
    return st->app->windows_titlebar ? st->content_h : st->ch + MAX(0, st->menu_h);
}

static void pic_size(const WinState *st, int *w, int *h) {
    *w = gtk_widget_get_width(st->picture);
    *h = gtk_widget_get_height(st->picture);
}

static void visible_frame_border(const WinState *st, int *bx, int *by) {
    if (!st->app->windows_titlebar) {
        /* Linux native titlebar mode shows the Windows menu bar + client area. */
        *bx = 0;
        *by = MAX(0, st->menu_h);
        return;
    }
    /* Stable watcher geometry, not transient frame descriptors sampled during DWM resize.
     * The visible frame is the DWM extended frame bounds; client-relative offsets cannot
     * reconstruct it for maximized windows whose client extends outside the visible frame. */
    *bx = MAX(0, wf_ev_frame_w(&st->ev) - st->ev.cw);
    *by = MAX(0, wf_ev_frame_h(&st->ev) - st->ev.ch);
}

/* Clamp a guest client target to the Windows window's tracking constraints. The host
 * uses display-space units (visible frame in titlebar mode, client+menu otherwise), so
 * convert through the same nonclient offsets used by apply_window_constraints(). */
static void clamp_guest_target(const WinState *st, int *w, int *h) {
    if (!st || !st->resizable) return;
    int extra_w = st->app->windows_titlebar
        ? MAX(0, wf_ev_frame_w(&st->ev) - st->ev.cw) : 0;
    int extra_h = st->app->windows_titlebar
        ? MAX(0, wf_ev_frame_h(&st->ev) - st->ev.ch) : MAX(0, st->ev.menu_h);
    if (st->min_w > 0 && *w < st->min_w - extra_w) *w = MAX(1, st->min_w - extra_w);
    if (st->min_h > 0 && *h < st->min_h - extra_h) *h = MAX(1, st->min_h - extra_h);
    if (st->max_w > 0 && *w > st->max_w - extra_w) *w = MAX(1, st->max_w - extra_w);
    if (st->max_h > 0 && *h > st->max_h - extra_h) *h = MAX(1, st->max_h - extra_h);
}

static gboolean compute_guest_client_target(const WinState *st, int *out_w, int *out_h) {
    int pw, ph, bx, by;
    if (st->guest_maximized) return FALSE;
    /* While leaving maximize/fullscreen the host surface changes before the guest's restored
     * UPDATE arrives; the old event still carries maximized DWM insets. Wait for the restored
     * event instead of sending a bogus full-screen SET_RECT to Windows. */
    if (st->ev.flags & WF_EVTF_MAXIMIZED) return FALSE;
    pic_size(st, &pw, &ph);
    if (pw <= 0 || ph <= 0) return FALSE;
    visible_frame_border(st, &bx, &by);
    *out_w = MAX(1, pw - bx);
    *out_h = MAX(1, ph - by);
    clamp_guest_target(st, out_w, out_h);
    return TRUE;
}

void wf_resize_cancel_timers(WinState *st) {
    remove_source(&st->initial_timeout);
    remove_source(&st->fit_timeout);
    remove_source(&st->stall_timeout);
    remove_source(&st->ack_timeout);
    remove_source(&st->send_timeout);
    remove_source(&st->live_timeout);
    remove_source(&st->settle_timeout);
    remove_source(&st->drag_timeout);
    remove_source(&st->restore_timeout);
    st->host_dragging = FALSE;
    st->req_active = FALSE;
    st->pending_active = FALSE;
    st->resize_pending_initial = FALSE;
}

static gboolean stall_cb(gpointer data) {
    WinState *st = data;
    st->stall_timeout = 0;
    if (!st->req_active) return G_SOURCE_REMOVE;
    st->req_active = FALSE;
    remove_source(&st->ack_timeout);
    if (g_getenv("WF_RESIZE_DEBUG"))
        wf_client_log("resize stall %#llx: req %dx%d guest %dx%d", (unsigned long long)st->wid,
                      st->req_cw, st->req_ch, st->cw, st->ch);
    wf_win_geometry_changed(st, "stall");
    return G_SOURCE_REMOVE;
}

/* A request that only differs by 1-2 px may be rounded away by Windows so no geometry
 * change/frame ever arrives to acknowledge it. Check shortly after sending and release the
 * single in-flight slot if the guest is already within the ack tolerance. */
static gboolean ack_check_cb(gpointer data) {
    WinState *st = data;
    st->ack_timeout = 0;
    if (!st->req_active) return G_SOURCE_REMOVE;
    if (ABS(st->cw - st->req_cw) <= 2 && ABS(st->ch - st->req_ch) <= 2) {
        st->req_active = FALSE;
        remove_source(&st->stall_timeout);
        if (g_getenv("WF_RESIZE_DEBUG"))
            wf_client_log("resize ok %#llx via ack-check: guest client now %dx%d",
                          (unsigned long long)st->wid, st->cw, st->ch);
        wf_win_geometry_changed(st, "ack-check");
    }
    return G_SOURCE_REMOVE;
}

static gboolean align_guest_to_host(WinState *st);
static void send_pending_if_possible(WinState *st);

static gboolean send_throttle_cb(gpointer data) {
    WinState *st = data;
    st->send_timeout = 0;
    send_pending_if_possible(st);
    return G_SOURCE_REMOVE;
}

static void send_pending_if_possible(WinState *st) {
    if (!st->initial_fit_done || st->guest_maximized || !st->resizable) {
        st->pending_active = FALSE;
        return;
    }
    if (!st->pending_active) return;
    int want_w = st->pending_cw, want_h = st->pending_ch;
    clamp_guest_target(st, &want_w, &want_h);
    if (want_w == st->cw && want_h == st->ch) {
        st->pending_active = FALSE;
        return;
    }
    /* Pace host-driven SetWindowPos calls (~28 Hz): smooth enough to feel live, while
     * avoiding a flood that can make heavy Windows apps (Keil/SOLIDWORKS) unresponsive. */
    gint64 throttle_now = now_us();
    gint64 since_last = throttle_now - st->last_resize_request_us;
    const gint64 min_gap = 12 * 1000;
    if (st->last_resize_request_us && since_last >= 0 && since_last < min_gap) {
        if (!st->send_timeout)
            st->send_timeout = g_timeout_add((guint)((min_gap - since_last + 999) / 1000),
                                             send_throttle_cb, st);
        return;
    }
    remove_source(&st->send_timeout);
    st->pending_active = FALSE;
    st->req_active = TRUE;
    st->req_cw = want_w;
    st->req_ch = want_h;
    gint64 now = now_us();
    st->last_resize_request_us = now;
    st->last_host_interaction_us = now;

    int d_ow = MAX(0, st->ev.ww - st->ev.cw);
    int d_oh = MAX(0, st->ev.wh - st->ev.ch);
    int outer_w = want_w + d_ow;
    int outer_h = want_h + d_oh;
    wf_app_command(st->app, WF_CMD_WINDOW_SET_RECT, st->wid,
                   st->ev.wx, st->ev.wy, outer_w, outer_h);
    char tsbuf[32];
    g_snprintf(tsbuf, sizeof(tsbuf), "%.3f", (double)st->last_resize_request_us / 1e6);
    wf_client_log("resize request %#llx: guest client %dx%d outer (%d,%d) %dx%d @%s",
                  (unsigned long long)st->wid, want_w, want_h,
                  st->ev.wx, st->ev.wy, outer_w, outer_h, tsbuf);
    remove_source(&st->stall_timeout);
    remove_source(&st->ack_timeout);
    if (ABS(want_w - st->cw) <= 2 && ABS(want_h - st->ch) <= 2) {
        st->ack_timeout = g_timeout_add(30, ack_check_cb, st);
    } else {
        st->stall_timeout = g_timeout_add(260, stall_cb, st);
    }
}

static gboolean align_guest_to_host(WinState *st) {
    if (!st->resizable || !st->initial_fit_done || !st->host_align_active || st->host_dragging ||
        st->guest_maximized || st->req_active || st->pending_active || st->settle_timeout ||
        st->live_timeout)
        return FALSE;
    int pw, ph;
    pic_size(st, &pw, &ph);
    int gw = display_w(st), gh = display_h(st);
    if (pw <= 0 || ph <= 0) return FALSE;
    if (pw == gw && ph == gh) {
        if (st->host_align_attempts > 0 && g_getenv("WF_RESIZE_DEBUG"))
            wf_client_log("pixel align ok %#llx: %dx%d (attempts=%d)",
                          (unsigned long long)st->wid, pw, ph, st->host_align_attempts);
        st->host_align_active = FALSE;
        st->host_align_attempts = 0;
        wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
        return TRUE;
    }
    if (st->host_align_attempts >= 3) {
        wf_client_log("pixel align stop %#llx: picture %dx%d guest %dx%d (attempts=%d)",
                      (unsigned long long)st->wid, pw, ph, gw, gh, st->host_align_attempts);
        st->host_align_active = FALSE;
        st->host_align_attempts = 0;
        if (ABS(pw - gw) > 2 || ABS(ph - gh) > 2)
            wf_view_set_fit(st->picture, GTK_CONTENT_FIT_CONTAIN);
        return TRUE;
    }
    if (g_getenv("WF_RESIZE_DEBUG"))
        wf_client_log("pixel align %#llx: picture %dx%d guest %dx%d attempt=%d",
                      (unsigned long long)st->wid, pw, ph, gw, gh, st->host_align_attempts + 1);
    int bx, by;
    visible_frame_border(st, &bx, &by);
    st->host_align_attempts++;
    st->pending_active = TRUE;
    st->pending_cw = MAX(1, pw - bx);
    st->pending_ch = MAX(1, ph - by);
    clamp_guest_target(st, &st->pending_cw, &st->pending_ch);
    send_pending_if_possible(st);
    return TRUE;
}

static gboolean live_resize_cb(gpointer data) {
    WinState *st = data;
    st->live_timeout = 0;
    if (!st->resizable || !st->initial_fit_done ||
        !gtk_widget_get_mapped(GTK_WIDGET(st->window)))
        return G_SOURCE_REMOVE;
    if (st->guest_maximized) {
        wf_update_content_fit(st);
        return G_SOURCE_REMOVE;
    }
    int tw, th;
    if (!compute_guest_client_target(st, &tw, &th)) return G_SOURCE_REMOVE;
    st->pending_active = TRUE;
    st->pending_cw = tw;
    st->pending_ch = th;
    send_pending_if_possible(st);
    return G_SOURCE_REMOVE;
}

void wf_schedule_live_resize(WinState *st, guint delay_ms) {
    if (!st || !st->initial_fit_done) return;
    st->host_align_active = FALSE;
    st->host_align_attempts = 0;
    wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
    remove_source(&st->live_timeout);
    st->live_timeout = g_timeout_add(delay_ms, live_resize_cb, st);
}

static gboolean final_resize_cb(gpointer data) {
    WinState *st = data;
    st->settle_timeout = 0;
    if (!st->resizable || !st->initial_fit_done || st->host_dragging || st->guest_maximized)
        return G_SOURCE_REMOVE;
    if (!gtk_widget_get_mapped(GTK_WIDGET(st->window))) return G_SOURCE_REMOVE;
    int tw, th;
    if (!compute_guest_client_target(st, &tw, &th)) return G_SOURCE_REMOVE;
    st->host_align_active = TRUE;
    st->host_align_attempts = 0;
    st->pending_active = TRUE;
    st->pending_cw = tw;
    st->pending_ch = th;
    if (tw == st->cw && th == st->ch) align_guest_to_host(st);
    else {
        st->host_align_attempts = 1;
        send_pending_if_possible(st);
    }
    return G_SOURCE_REMOVE;
}

void wf_schedule_final_resize(WinState *st, guint delay_ms) {
    if (!st || !st->initial_fit_done) return;
    remove_source(&st->settle_timeout);
    st->settle_timeout = g_timeout_add(delay_ms, final_resize_cb, st);
}

static void maybe_auto_fit(WinState *st, const char *source) {
    (void)source;
    if (!st->initial_fit_done || st->host_dragging || st->guest_maximized ||
        st->req_active || st->pending_active || st->initial_timeout || st->settle_timeout ||
        st->host_align_active)
        return;
    gint64 now = now_us();
    /* Host-driven drags and pixel alignment can take a while to settle in Windows (DWM
     * frames and watcher events arrive late). Never chase those trailing sizes by resizing
     * the host toplevel: that is the old feedback loop. Only follow an unmistakable
     * guest-initiated resize after a long quiet period with no host interaction. */
    if (now - st->last_resize_request_us < 4 * G_GINT64_CONSTANT(1000000)) return;
    if (now - st->last_host_interaction_us < 4 * G_GINT64_CONSTANT(1000000)) return;
    if (now < st->ignore_autofit_until_us) return;
    if (now - st->last_host_fit_us < 2 * G_GINT64_CONSTANT(1000000)) return;
    int pw, ph;
    pic_size(st, &pw, &ph);
    int gw = display_w(st), gh = display_h(st);
    if (pw <= 0 || ph <= 0 || gw <= 0 || gh <= 0) return;
    if (ABS(pw - gw) > 96 || ABS(ph - gh) > 96) {
        wf_fit_linux_window_to_guest(st);
        st->last_host_fit_us = now;
        st->last_host_interaction_us = now;
        st->ignore_autofit_until_us = now + 2 * G_GINT64_CONSTANT(1000000);
    }
}

void wf_win_geometry_changed(WinState *st, const char *source) {
    if (!st) return;
    if (st->req_active) {
        if (ABS(st->cw - st->req_cw) <= 2 && ABS(st->ch - st->req_ch) <= 2) {
            st->req_active = FALSE;
            remove_source(&st->stall_timeout);
            remove_source(&st->ack_timeout);
            if (g_getenv("WF_RESIZE_DEBUG"))
                wf_client_log("resize ok %#llx: guest client now %dx%d",
                              (unsigned long long)st->wid, st->cw, st->ch);
        } else if (g_getenv("WF_RESIZE_DEBUG")) {
            wf_client_log("resize progress %#llx via %s: req %dx%d guest now %dx%d",
                          (unsigned long long)st->wid, source ? source : "?",
                          st->req_cw, st->req_ch, st->cw, st->ch);
        }
    }
    if (!st->req_active) {
        send_pending_if_possible(st);
        align_guest_to_host(st);
    }
    maybe_auto_fit(st, source);
}

static gboolean drag_timeout_cb(gpointer data) {
    WinState *st = data;
    st->drag_timeout = 0;
    wf_clear_host_drag(st);
    return G_SOURCE_REMOVE;
}

static gboolean fit_recheck_cb(gpointer data) {
    WinState *st = data;
    st->fit_timeout = 0;
    wf_update_content_fit(st);
    return G_SOURCE_REMOVE;
}

void wf_on_window_configure(WinState *st) {
    if (!st || !gtk_widget_get_mapped(GTK_WIDGET(st->window))) return;
    /* Even during the programmatic-echo ignore window a maximized guest must re-evaluate
     * FILL/CONTAIN as soon as the host allocation changes; re-check one tick later so the
     * Picture has received its new allocation (static windows send no new frame). */
    if (st->guest_maximized) {
        wf_update_content_fit(st);
        remove_source(&st->fit_timeout);
        st->fit_timeout = g_timeout_add(1, fit_recheck_cb, st);
    }
    if (!st->resizable) return;
    gint64 now = now_us();
    if (now < st->ignore_configure_until_us) return;
    if (!st->initial_fit_done) return;
    st->last_host_interaction_us = now;
    if (st->host_dragging) {
        remove_source(&st->drag_timeout);
        st->drag_timeout = g_timeout_add(90, drag_timeout_cb, st);
    }
    wf_schedule_live_resize(st, 1);
    wf_schedule_final_resize(st, 60);
}

void wf_clear_host_drag(WinState *st) {
    if (!st) return;
    gboolean was = st->host_dragging;
    st->host_dragging = FALSE;
    remove_source(&st->drag_timeout);
    if (was) {
        st->last_host_interaction_us = now_us();
        wf_client_log("host interaction end %#llx", (unsigned long long)st->wid);
        if (st->initial_fit_done) wf_schedule_final_resize(st, 60);
    }
}

static gboolean after_unmaximize_cb(gpointer data) {
    WinState *st = data;
    st->restore_timeout = 0;
    if (st->guest_maximized) return G_SOURCE_REMOVE;
    if (st->host_dragging || !st->initial_fit_done) {
        st->restore_timeout = g_timeout_add(150, after_unmaximize_cb, st);
        return G_SOURCE_REMOVE;
    }
    /* Host-initiated unmaximize waits briefly for the agent's restored geometry event;
     * otherwise a stale maximized content size would be applied to the small host window. */
    if ((st->ev.flags & WF_EVTF_MAXIMIZED) && st->restore_wait_attempts < 8) {
        st->restore_wait_attempts++;
        st->restore_timeout = g_timeout_add(150, after_unmaximize_cb, st);
        return G_SOURCE_REMOVE;
    }
    st->restore_wait_attempts = 0;
    wf_fit_linux_window_to_guest(st);
    st->last_host_fit_us = now_us();
    st->ignore_autofit_until_us = st->last_host_fit_us + 600 * 1000;
    return G_SOURCE_REMOVE;
}

void wf_update_content_fit(WinState *st) {
    if (!st || !st->picture) return;
    GtkContentFit fit = GTK_CONTENT_FIT_FILL;
    if (st->guest_maximized && !st->guest_maximize_pending) {
        int pw, ph;
        pic_size(st, &pw, &ph);
        int gw = display_w(st), gh = display_h(st);
        if (pw > 0 && ph > 0 && gw > 0 && gh > 0) {
            /* Never deform forwarded content: FILL is only pixel-exact when the host
             * allocation equals the guest frame. Any remaining mismatch (for example the
             * Windows taskbar height before fullscreen suppression is applied) is contained
             * with aspect-preserving letterboxing. */
            if (ABS(pw - gw) > 2 || ABS(ph - gh) > 2) fit = GTK_CONTENT_FIT_CONTAIN;
        }
    }
    if (st->content_fit != fit) {
        st->content_fit = fit;
        wf_view_set_fit(st->picture, fit);
    }
    if (st->picture) {
        int ew = display_w(st), eh = display_h(st);
        gboolean allow = st->guest_maximized && !st->guest_maximize_pending;
        wf_view_set_layout_state(st->picture, ew, eh, allow);
    }
}

/* Sync a Windows maximize/restore transition initiated by the guest (Windows titlebar button,
 * double-click, etc.) to the host toplevel. The host flag is updated before calling
 * gtk_window_maximize/unmaximize so notify handlers do not echo the change back to the agent. */
void wf_set_guest_maximized(WinState *st, gboolean maximized) {
    gboolean was_fullscreen = st->window &&
        gtk_window_is_fullscreen(GTK_WINDOW(st->window));
    gboolean had_lease = st->taskbar_lease;
    st->guest_maximized = maximized;
    if (maximized) st->guest_maximize_pending = FALSE;
    if (!maximized) { st->host_fullscreen = FALSE; st->taskbar_lease = FALSE; }
    st->host_align_active = FALSE;
    st->host_align_attempts = 0;
    st->req_active = FALSE;
    st->pending_active = FALSE;
    remove_source(&st->stall_timeout);
    remove_source(&st->ack_timeout);
    remove_source(&st->settle_timeout);
    wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
    gint64 now = now_us();
    st->last_host_interaction_us = now;
    st->ignore_autofit_until_us = now + 800 * 1000;
    st->ignore_configure_until_us = now + 800 * 1000;
    wf_client_log("guest maximize %#llx -> %s; syncing host window",
                  (unsigned long long)st->wid, maximized ? "maximized" : "restored");
    wf_update_content_fit(st);
    if (maximized) gtk_window_maximize(GTK_WINDOW(st->window));
    else {
        if (was_fullscreen || had_lease) {
            /* The guest restored itself while the host was zoomed: release the taskbar
             * lease only. Never send SW_RESTORE back to Windows here, otherwise repeated
             * caption-button clicks queue window toggles and make the window bounce. */
            wf_app_command_flags(st->app, WF_CMD_TASKBAR_SYNC, 0, st->wid,
                                 (int32_t)st->app->session_id, 0, 0, 0);
            if (was_fullscreen) gtk_window_unfullscreen(GTK_WINDOW(st->window));
        }
        if (gtk_window_is_maximized(GTK_WINDOW(st->window)))
            gtk_window_unmaximize(GTK_WINDOW(st->window));
        remove_source(&st->restore_timeout);
        st->restore_timeout = g_timeout_add(250, after_unmaximize_cb, st);
    }
}

/* The compositor can restore/unmaximize or leave fullscreen without Windows being
 * restored (e.g. dragging the Windows titlebar down from a maximized Linux window, or using
 * the desktop top bar). Ask the agent to SW_RESTORE the guest and immediately resize the
 * guest to the host's chosen size (including half/quarter-screen snap targets), rather than
 * fitting the host back to the guest's old restore rectangle. */
static gboolean host_restore_sync_cb(gpointer data) {
    WinState *st = data;
    st->restore_timeout = 0;
    if (st->guest_maximized || st->host_dragging || !st->initial_fit_done) return G_SOURCE_REMOVE;
    if (!gtk_widget_get_mapped(GTK_WIDGET(st->window))) return G_SOURCE_REMOVE;
    gboolean host_zoomed = gtk_window_is_fullscreen(GTK_WINDOW(st->window)) ||
                           gtk_window_is_maximized(GTK_WINDOW(st->window));
    if ((host_zoomed || (st->ev.flags & WF_EVTF_MAXIMIZED)) && st->restore_wait_attempts < 20) {
        st->restore_wait_attempts++;
        st->restore_timeout = g_timeout_add(100, host_restore_sync_cb, st);
        return G_SOURCE_REMOVE;
    }
    st->restore_wait_attempts = 0;
    st->host_align_active = TRUE;
    st->host_align_attempts = 0;
    if (!align_guest_to_host(st)) {
        /* An in-flight resize/alignment owns the slot; retry shortly if it was not ours. */
        if (!st->guest_maximized && st->restore_wait_attempts < 20) {
            st->restore_wait_attempts++;
            st->restore_timeout = g_timeout_add(100, host_restore_sync_cb, st);
        }
    }
    return G_SOURCE_REMOVE;
}

/* Handle a compositor-initiated unmaximize/unfullscreen (for example dragging a maximized
 * titlebar down or leaving fullscreen from the desktop shell). The guest is restored via an
 * explicit agent command, then resized to the host's new normal/snapped target without moving
 * or fitting the host window back to an old guest restore rectangle. */
void wf_handle_host_unmaximized(WinState *st) {
    if (!st || !st->guest_maximized) return;
    st->guest_maximized = FALSE;
    st->host_fullscreen = FALSE;
    st->taskbar_lease = FALSE;
    st->guest_maximize_pending = FALSE;
    st->host_align_active = FALSE;
    st->host_align_attempts = 0;
    st->req_active = FALSE;
    st->pending_active = FALSE;
    st->restore_wait_attempts = 0;
    remove_source(&st->fit_timeout);
    remove_source(&st->stall_timeout);
    remove_source(&st->ack_timeout);
    remove_source(&st->send_timeout);
    remove_source(&st->live_timeout);
    remove_source(&st->settle_timeout);
    remove_source(&st->restore_timeout);
    if (st->picture)
        wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
    gint64 now = now_us();
    st->last_host_interaction_us = now;
    st->ignore_autofit_until_us = now + 800 * 1000;
    st->ignore_configure_until_us = 0;
    wf_client_log("host unmaximized %#llx while guest maximized -> restoring guest window",
                  (unsigned long long)st->wid);
    wf_app_command(st->app, WF_CMD_WINDOW_RESTORE, st->wid, 0, 0, 0, 0);
    /* Wait for the guest's restored UPDATE (and the host surface's restored Configure) so
     * pixel alignment uses the normal-window DWM insets, never the stale maximized ones. */
    if (st->initial_fit_done)
        st->restore_timeout = g_timeout_add(120, host_restore_sync_cb, st);
}

/* Host maximized/fullscreen by the compositor (e.g. dragging the Windows titlebar to the
 * top edge): maximize the Windows window too so the Windows titlebar reflects the restore
 * state and the guest renders at its full workarea resolution instead of being stretched. */
/* Handle a compositor-initiated maximize/fullscreen while the guest window is normal: ask the
 * agent to ShowWindow(SW_MAXIMIZE) so the Windows titlebar state and workarea match the host,
 * and suppress aspect-fit stretching until the real maximized guest frame arrives. */
void wf_handle_host_maximized(WinState *st, gboolean fullscreen) {
    if (!st || st->guest_maximized || !st->resizable) return;
    st->guest_maximized = TRUE;
    st->host_fullscreen = fullscreen;
    st->taskbar_lease = TRUE;
    st->guest_maximize_pending = TRUE;
    st->guest_maximize_pending_until_us = now_us() + 1200 * 1000;
    st->host_align_active = FALSE;
    st->host_align_attempts = 0;
    st->req_active = FALSE;
    st->pending_active = FALSE;
    st->restore_wait_attempts = 0;
    remove_source(&st->fit_timeout);
    remove_source(&st->stall_timeout);
    remove_source(&st->ack_timeout);
    remove_source(&st->send_timeout);
    remove_source(&st->live_timeout);
    remove_source(&st->settle_timeout);
    remove_source(&st->restore_timeout);
    if (st->picture)
        wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
    gint64 now = now_us();
    st->last_host_interaction_us = now;
    st->ignore_autofit_until_us = now + 800 * 1000;
    st->ignore_configure_until_us = 0;
    wf_client_log("host %s %#llx -> maximizing guest window (taskbar auto-hide)",
                  fullscreen ? "fullscreen" : "maximized", (unsigned long long)st->wid);
    wf_app_command_flags(st->app, WF_CMD_WINDOW_MAXIMIZE, WF_CMDF_ZOOM_TASKBAR, st->wid,
                         (int32_t)st->app->session_id, 0, 0, 0);
}

/* Reconcile host maximize/fullscreen state, including transitions between fullscreen and
 * ordinary maximize while the guest is already maximized. Any host zoom state asks the
 * agent to temporarily auto-hide the Windows taskbar so the guest work area becomes the
 * full monitor and zoomed frames match the host 1:1 instead of stretching vertically. */
void wf_handle_host_window_state(WinState *st, gboolean host_maximized, gboolean host_fullscreen) {
    if (!st) return;
    gboolean host_zoomed = host_maximized || host_fullscreen;
    if (!st->guest_maximized) {
        if (host_zoomed) wf_handle_host_maximized(st, host_fullscreen);
        return;
    }
    if (!host_zoomed) {
        wf_handle_host_unmaximized(st);
        return;
    }
    st->host_fullscreen = host_fullscreen;
    if (!st->taskbar_lease) {
        /* The guest maximized itself first (Windows caption button/double-click) and the
         * host toplevel is now zoomed: acquire only the taskbar auto-hide lease asynchronously.
         * The guest window is already maximized, so do not send another ShowWindow command
         * back to Windows (that caused multi-second restore/re-maximize stalls and toggling). */
        st->taskbar_lease = TRUE;
        st->guest_maximize_pending = FALSE;
        st->host_align_active = FALSE;
        st->host_align_attempts = 0;
        remove_source(&st->fit_timeout);
        remove_source(&st->stall_timeout);
        remove_source(&st->ack_timeout);
        remove_source(&st->send_timeout);
        remove_source(&st->live_timeout);
        remove_source(&st->settle_timeout);
        remove_source(&st->restore_timeout);
        if (st->picture) wf_view_set_fit(st->picture, GTK_CONTENT_FIT_FILL);
        gint64 now = now_us();
        st->last_host_interaction_us = now;
        st->ignore_autofit_until_us = now + 800 * 1000;
        st->ignore_configure_until_us = 0;
        wf_client_log("host %s %#llx -> acquiring taskbar lease only (auto-hide)",
                      host_fullscreen ? "fullscreen" : "maximized", (unsigned long long)st->wid);
        wf_app_command_flags(st->app, WF_CMD_TASKBAR_SYNC, WF_CMDF_ZOOM_TASKBAR, st->wid,
                             (int32_t)st->app->session_id, 0, 0, 0);
        wf_update_content_fit(st);
    }
}

void wf_fit_linux_window_to_guest(WinState *st) {
    if (!st || st->host_dragging || st->guest_maximized) return;
    st->last_host_interaction_us = now_us();
    int win_w = gtk_widget_get_width(GTK_WIDGET(st->window));
    int win_h = gtk_widget_get_height(GTK_WIDGET(st->window));
    int pic_w, pic_h;
    pic_size(st, &pic_w, &pic_h);
    if (win_w <= 0 || win_h <= 0 || pic_w <= 0 || pic_h <= 0) return;
    int over_w = MAX(0, win_w - pic_w);
    int over_h = MAX(0, win_h - pic_h);
    int guest_w = display_w(st), guest_h = display_h(st);
    int need_w = guest_w + over_w, need_h = guest_h + over_h;
    if (ABS(win_w - need_w) > 1 || ABS(win_h - need_h) > 1) {
        wf_client_log("window fit %#llx: total %dx%d -> %dx%d (guest %s %dx%d)",
                      (unsigned long long)st->wid, win_w, win_h, need_w, need_h,
                      st->app->windows_titlebar ? "frame" : "client", guest_w, guest_h);
        st->ignore_configure_until_us = now_us() + 500 * 1000;
        gtk_window_set_default_size(GTK_WINDOW(st->window), need_w, need_h);
    }
}

static gboolean window_size_sync_cb(gpointer data) {
    WinState *st = data;
    st->initial_timeout = 0;
    if (!gtk_widget_get_mapped(GTK_WIDGET(st->window))) return G_SOURCE_REMOVE;
    int win_w = gtk_widget_get_width(GTK_WIDGET(st->window));
    int win_h = gtk_widget_get_height(GTK_WIDGET(st->window));
    int pic_w, pic_h;
    pic_size(st, &pic_w, &pic_h);
    if (win_w <= 0 || win_h <= 0 || pic_w <= 0 || pic_h <= 0) return G_SOURCE_REMOVE;
    if (st->initial_fit_done) return G_SOURCE_REMOVE;
    int dw = 0, dh = 0;
    gtk_window_get_default_size(GTK_WINDOW(st->window), &dw, &dh);
    if (dw > 0 && dh > 0 && (ABS(win_w - dw) > 1 || ABS(win_h - dh) > 1)) {
        st->initial_timeout = g_timeout_add(2, window_size_sync_cb, st);
        return G_SOURCE_REMOVE;
    }
    int over_w = MAX(0, win_w - pic_w);
    int over_h = MAX(0, win_h - pic_h);
    st->csd_w = over_w;
    st->csd_h = over_h;
    st->initial_fit_done = TRUE;
    int guest_w = display_w(st), guest_h = display_h(st);
    int need_w = guest_w + over_w, need_h = guest_h + over_h;
    if (ABS(win_w - need_w) > 1 || ABS(win_h - need_h) > 1) {
        wf_client_log("window fit %#llx: total %dx%d -> %dx%d (guest %s %dx%d, csd %dx%d)",
                      (unsigned long long)st->wid, win_w, win_h, need_w, need_h,
                      st->app->windows_titlebar ? "frame" : "client", guest_w, guest_h, over_w, over_h);
    }
    /* The first live configure from set_default_size is handled by notify callbacks. */
    if (ABS(win_w - need_w) > 1 || ABS(win_h - need_h) > 1) {
        st->ignore_configure_until_us = now_us() + 400 * 1000;
        gtk_window_set_default_size(GTK_WINDOW(st->window), need_w, need_h);
    }
    return G_SOURCE_REMOVE;
}

void wf_schedule_window_size_sync(WinState *st, gboolean initial, guint delay_ms) {
    if (!st) return;
    if (!initial) {
        wf_schedule_final_resize(st, delay_ms ? delay_ms : 90);
        return;
    }
    st->resize_pending_initial = TRUE;
    remove_source(&st->initial_timeout);
    st->initial_timeout = g_timeout_add(25, window_size_sync_cb, st);
}
