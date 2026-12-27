/*
 * Forwarding client internal state and API.
 *
 * Threading: all GTK/UI objects and shared-memory ring consumption run on the GTK main thread.
 * The agent is a separate Windows process; communication is lock-free SPSC rings in guest RAM.
 *
 * Data flow:
 *   agent -> WfControl event ring -> handle_event() -> GTK toplevels / popups
 *   agent -> frame descriptor + data rings -> wf_poll_tick() -> wf_on_frame() -> WfView
 *   UI -> input/command rings -> agent -> SendInput / ShowWindow / SetWindowPos
 *
 * Pixel frames are tightly cropped by the agent; WfView draws them 1:1 when the host allocation
 * matches the guest content and leaves unfilled areas blank during live resize rather than
 * stretching stale pixels.
 */
#ifndef WF_CLIENT_H
#define WF_CLIENT_H

#include "../core/wf_config.h"
#include "../core/wf_shm.h"
#include "winferry_protocol.h"
#include <gtk/gtk.h>

#define WF_POPUP_CSS \
    "popover.winferry-menu { background: transparent; padding: 0; margin: 0; border: none; border-radius: 0; box-shadow: none; outline: none; }\n" \
    "popover.winferry-menu > contents { background: transparent; padding: 0; margin: 0; border: none; border-radius: 0; box-shadow: none; }\n" \
    "popover.winferry-menu picture { border-radius: 0; }\n" \
    "window.winferry-forward, window.winferry-forward.csd, window.winferry-forward.solid-csd { background-color: #ffffff; margin: 0; padding: 0; border: none; border-radius: 0; box-shadow: none; outline: none; }\n"

typedef struct App App;
typedef struct WinState WinState;
typedef struct Popup Popup;

struct Popup {
    App *app;
    guint64 wid;
    guint64 owner;
    WfEvent ev;
    GtkWidget *popover;
    GtkWidget *picture;
    GdkTexture *texture;
    guint frames;
    gboolean shown;
    double sx, sy;
    double popup_cx, popup_cy;
    double owner_cx, owner_cy;
    int host_w, host_h;
    guint pressed_mask; /* bit0=left, bit1=middle, bit2=right mapped like Python's b=1/2/3 */
    double last_x, last_y;
};

struct WinState {
    App *app;
    guint64 wid;
    WfEvent ev;
    GtkWidget *window;
    GtkWidget *picture;
    GtkWidget *overlay;
    GtkIMContext *im;
    GdkTexture *texture;
    guint frames;
    guint stat_frames;
    guint64 bytes;

    int cw, ch;
    int frame_w, frame_h, frame_cx, frame_cy;
    int frame_client_x, frame_client_y, frame_client_w, frame_client_h;
    int frame_disp_x, frame_disp_y, frame_disp_w, frame_disp_h; /* latest frame visible/client crop in screen coords */
    int frame_client_ox, frame_client_oy;                        /* latest frame client origin in screen coords */
    int content_w, content_h;
    int menu_h; /* Windows menu bar height kept by Linux-native-titlebar mode */

    int im_ax, im_ay, im_ah; /* caret/client-coordinate anchor */
    gboolean im_anchor_set;

    /* resize state machine */
    gboolean req_active;
    int req_cw, req_ch;
    gboolean pending_active;
    int pending_cw, pending_ch;
    guint initial_timeout;
    guint fit_timeout;
    guint stall_timeout;
    guint live_timeout;
    guint ack_timeout;
    guint send_timeout;
    guint settle_timeout;
    guint drag_timeout;
    guint restore_timeout;
    gboolean resize_pending_initial;
    gboolean initial_fit_done;
    int csd_w, csd_h;
    gint64 last_resize_request_us;
    gint64 last_host_fit_us;
    gint64 last_host_interaction_us;
    gint64 ignore_autofit_until_us;
    gint64 ignore_configure_until_us;
    int restore_wait_attempts;
    gboolean host_dragging;
    const char *cursor_name; /* static string or NULL */

    gboolean resizable;
    gboolean constraints_applied;
    int min_w, min_h;   /* guest-side minimum display size derived from WM_GETMINMAXINFO */
    int max_w, max_h;   /* guest-side maximum display size (0 = unlimited) */
    gboolean guest_minimized;
    gboolean guest_maximized;
    gboolean guest_maximize_pending;
    gboolean host_fullscreen; /* actual host fullscreen state (for logging/state) */
    gboolean taskbar_lease;   /* agent currently auto-hides taskbar for this zoomed window */
    gint64 guest_maximize_pending_until_us; /* ignore transient non-maximized events during transition */
    gboolean host_align_active;
    int host_align_attempts;
    GtkContentFit content_fit;
    guint pressed_mask; /* bit0=left, bit1=middle, bit2=right => Python b=1,2,3 */
    double last_click_x, last_click_y;
};

struct App {
    GtkApplication *gtk_app;
    WfGuestMem gm;
    WfSettings settings;
    char *match;        /* --match substring */
    char *match_file;   /* --match-file path */
    GArray *match_terms; /* char* */
    gint64 match_file_mtime_ns;
    gint64 last_match_reload_us;

    char *pfn_path;
    char *socket_path;
    gboolean no_auto_restart;

    GHashTable *windows;        /* guint64* -> WinState* */
    GHashTable *popups;         /* guint64* -> Popup* */
    GHashTable *pending_popups; /* guint64* -> PendingEv* */
    GHashTable *popup_retries;  /* guint64* -> gint* */
    GHashTable *pending_dialogs;/* guint64* -> PendingEv* */
    GHashTable *dialog_retries; /* guint64* -> gint* */
    GHashTable *failed;         /* guint64* -> GINT_TO_POINTER(1) */

    guint64 active_wid;
    gboolean activated;
    gboolean windows_titlebar;
    gboolean forward_all; /* --forward-all: ignore match filters and forward every window */

    gint64 last_stats_us;
    guint64 total_frames;
    guint64 skipped_frames;

    /* clipboard */
    GdkClipboard *host_clipboard;
    guint64 clip_seq;
    char *clip_text; /* last known text (host or guest) */
    gint64 last_clip_poll_us;
    gint64 last_heartbeat_us;
    uint32_t session_id; /* per-client token for fullscreen taskbar liveness */
};

/* ---- utility shared by client modules ---- */
gpointer wf_map_get_u64(GHashTable *map, guint64 key);
void wf_map_put_u64(GHashTable *map, guint64 key, gpointer value);
gboolean wf_map_remove_u64(GHashTable *map, guint64 key);
void wf_client_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
char *wf_safe_str(const char *buf, gsize cap);
void wf_app_send_text(App *app, guint64 wid, const char *utf8);
void wf_app_command(App *app, uint32_t type, guint64 wid, int32_t a, int32_t b, int32_t c, int32_t d);
void wf_app_command_flags(App *app, uint32_t type, uint32_t flags, guint64 wid,
                          int32_t a, int32_t b, int32_t c, int32_t d);

/* Forwarded event geometry helpers. fw/fh are explicit DWM visible-frame dimensions;
 * fall back to the legacy client-offset formula only if an older agent omits them. */
static inline int wf_ev_frame_w(const WfEvent *ev) {
    return ev->fw > 0 ? ev->fw : ev->cw + (ev->cx > 0 ? ev->cx : 0) + 1;
}
static inline int wf_ev_frame_h(const WfEvent *ev) {
    return ev->fh > 0 ? ev->fh : ev->ch + (ev->cy > 0 ? ev->cy : 0) + 1;
}

/* ---- window.c ---- */
WinState *wf_window_find(App *app, guint64 wid);
void wf_ensure_window(App *app, const WfEvent *ev, gboolean retry);
void wf_remove_window(App *app, guint64 wid, gboolean destroy_widget);
void wf_handle_window_update(App *app, const WfEvent *ev);
void wf_apply_im_anchor(WinState *st, const char *source);
void wf_set_im_anchor(WinState *st, int ax, int ay, int ah, const char *source);
void wf_update_im_anchor_from_event(WinState *st, const WfEvent *ev);
void wf_win_geometry_changed(WinState *st, const char *source);
void wf_schedule_window_size_sync(WinState *st, gboolean initial, guint delay_ms);

/* ---- popup.c ---- */
Popup *wf_popup_find(App *app, guint64 wid);
void wf_ensure_popup(App *app, const WfEvent *ev);
void wf_remove_popup(App *app, guint64 wid);
void wf_remove_popups_for_owner(App *app, guint64 owner_wid);
void wf_on_popup_frame(Popup *pop, const WfFrameDesc *d, const guint8 *payload);
gboolean wf_is_popup_event(const WfEvent *ev);

/* ---- poll.c ---- */
void wf_poll_tick(App *app);
gboolean wf_on_frame(App *app, const WfFrameDesc *d, guint8 *payload);
void wf_reload_match_terms(App *app, gboolean force);
void wf_poll_clipboard(App *app);
void wf_publish_host_clipboard(App *app, const char *text);
void wf_clipboard_init(App *app);

/* ---- resize helpers implemented in resize.c ---- */
void wf_resize_cancel_timers(WinState *st);
void wf_on_window_configure(WinState *st);
void wf_set_guest_maximized(WinState *st, gboolean maximized);
void wf_handle_host_unmaximized(WinState *st);
void wf_handle_host_maximized(WinState *st, gboolean fullscreen);
void wf_handle_host_window_state(WinState *st, gboolean host_maximized, gboolean host_fullscreen);
void wf_update_content_fit(WinState *st);
void wf_view_set_texture(GtkWidget *view, GdkTexture *texture);
void wf_view_set_fit(GtkWidget *view, GtkContentFit fit);
void wf_view_set_layout_state(GtkWidget *view, int expected_w, int expected_h, gboolean allow_stretch);
void wf_clear_host_drag(WinState *st);
void wf_schedule_live_resize(WinState *st, guint delay_ms);
void wf_schedule_final_resize(WinState *st, guint delay_ms);
void wf_fit_linux_window_to_guest(WinState *st);

#endif
