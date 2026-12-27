#define _GNU_SOURCE
/* Shared-memory polling loop: Windows window events, WGC/PrintWindow frames, clipboard bridge
 * and live match-file reload.
 *
 * Every tick drains the event ring into window/popup state, decodes only the newest frame per
 * window (older descriptors are released without copying pixels), publishes/consumes the text
 * clipboard slot, and periodically reloads match terms. Geometry updates are driven by WfEvent
 * and GTK allocation signals; frame pixels never mutate logical window geometry. The polling
 * interval is intentionally short (2 ms) so resize acknowledgements and input stay responsive.
 */
#include "wf_client.h"
#include <string.h>
#include <sys/stat.h>

static gint64 now_us(void) { return g_get_monotonic_time(); }

static GArray *read_match_terms_from_file(const char *path, gint64 *mtime_out) {
    GArray *out = g_array_new(FALSE, FALSE, sizeof(char *));
    struct stat st;
    gint64 mtime = 0;
    if (stat(path, &st) == 0) mtime = (gint64)st.st_mtime * 1000000000ll + st.st_mtim.tv_nsec;
    if (mtime_out) *mtime_out = mtime;
    char *contents = NULL;
    if (mtime && g_file_get_contents(path, &contents, NULL, NULL)) {
        char **lines = g_strsplit(contents, "\n", -1);
        for (int i = 0; lines[i]; i++) {
            char *t = g_strstrip(g_strdup(lines[i]));
            if (!*t || t[0] == '#') { g_free(t); continue; }
            char *low = g_ascii_strdown(t, -1);
            g_free(t);
            gboolean dup = FALSE;
            for (guint j = 0; j < out->len; j++) {
                const char *e = g_array_index(out, char *, j);
                if (!strcmp(e, low)) { dup = TRUE; break; }
            }
            if (!dup) g_array_append_val(out, low); else g_free(low);
        }
        g_strfreev(lines);
        g_free(contents);
    }
    return out;
}

void wf_reload_match_terms(App *app, gboolean force) {
    if (!app->match_file || !*app->match_file) return;
    struct stat st;
    gint64 mtime = 0;
    if (stat(app->match_file, &st) == 0)
        mtime = (gint64)st.st_mtime * 1000000000ll + st.st_mtim.tv_nsec;
    if (!force && mtime == app->match_file_mtime_ns) return;
    gint64 new_mtime = 0;
    GArray *terms = read_match_terms_from_file(app->match_file, &new_mtime);
    app->match_file_mtime_ns = new_mtime;
    gboolean changed = (terms->len != app->match_terms->len);
    if (!changed) {
        for (guint i = 0; i < terms->len; i++) {
            const char *a = g_array_index(terms, char *, i);
            const char *b = g_array_index(app->match_terms, char *, i);
            if (strcmp(a, b)) { changed = TRUE; break; }
        }
    }
    for (guint i = 0; i < terms->len; i++) g_free(g_array_index(terms, char *, i));
    g_array_free(terms, TRUE);
    if (!changed) return;

    GArray *fresh = read_match_terms_from_file(app->match_file, NULL);
    for (guint i = 0; i < app->match_terms->len; i++)
        g_free(g_array_index(app->match_terms, char *, i));
    g_array_set_size(app->match_terms, 0);
    GString *dbg = g_string_new("[");
    for (guint i = 0; i < fresh->len; i++) {
        const char *t = g_array_index(fresh, char *, i);
        char *dup = g_strdup(t);
        g_array_append_val(app->match_terms, dup);
        if (i) g_string_append(dbg, ", ");
        g_string_append_printf(dbg, "'%s'", t);
    }
    g_string_append(dbg, "]");
    wf_client_log("match terms: %s", dbg->str);
    g_string_free(dbg, TRUE);
    for (guint i = 0; i < fresh->len; i++) g_free(g_array_index(fresh, char *, i));
    g_array_free(fresh, TRUE);
    if (app->activated) wf_app_command(app, WF_CMD_HELLO, 0, 0, 0, 0, 0);
}

/* ---------------- clipboard ---------------- */

void wf_publish_host_clipboard(App *app, const char *text) {
    if (!text) return;
    const char *end = text + strlen(text);
    if ((gsize)(end - text) > WF_CLIP_SIZE) {
        const char *p = text + WF_CLIP_SIZE;
        while (p > text && ((unsigned char)*p & 0xC0) == 0x80) p--;
        end = p;
    }
    char *trunc = g_strndup(text, (gsize)(end - text));
    gsize len = strlen(trunc);
    g_free(app->clip_text);
    app->clip_text = g_strdup(trunc);
    wf_guest_mem_write(&app->gm, WF_CLIP_OFF, trunc, len);
    wf_ctl_set_u64(&app->gm, WF_CTL_CLIP_LEN, len);
    wf_ctl_set_u32(&app->gm, WF_CTL_CLIP_SOURCE, 2); /* host */
    uint64_t cur = wf_ctl_u64(&app->gm, WF_CTL_CLIP_SEQ);
    uint64_t seq = (cur > app->clip_seq ? cur : app->clip_seq) + 1;
    wf_ctl_set_u64(&app->gm, WF_CTL_CLIP_SEQ, seq);
    app->clip_seq = seq;
    wf_client_log("clipboard host->guest len=%" G_GSIZE_FORMAT, len);
    g_free(trunc);
}

static void clipboard_read_text_cb(GObject *source, GAsyncResult *res, gpointer data) {
    App *app = data;
    GError *err = NULL;
    char *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), res, &err);
    if (!text) {
        if (err) g_error_free(err);
        return;
    }
    if (g_strcmp0(text, app->clip_text) != 0) wf_publish_host_clipboard(app, text);
    g_free(text);
}

static void on_host_clipboard_changed(GdkClipboard *clipboard, gpointer data) {
    App *app = data;
    gdk_clipboard_read_text_async(clipboard, NULL, clipboard_read_text_cb, app);
}

static void poll_guest_clipboard(App *app) {
    uint64_t seq = wf_ctl_u64(&app->gm, WF_CTL_CLIP_SEQ);
    if (seq == app->clip_seq) return;
    uint32_t src = wf_ctl_u32(&app->gm, WF_CTL_CLIP_SOURCE);
    uint64_t ln = wf_ctl_u64(&app->gm, WF_CTL_CLIP_LEN);
    if (ln > WF_CLIP_SIZE) ln = WF_CLIP_SIZE;
    char *buf = g_malloc((gsize)ln + 1);
    if (ln && !wf_guest_mem_read(&app->gm, WF_CLIP_OFF, buf, (size_t)ln)) { g_free(buf); return; }
    buf[ln] = 0;
    if (wf_ctl_u64(&app->gm, WF_CTL_CLIP_SEQ) != seq) { g_free(buf); return; }
    app->clip_seq = seq;
    if (src != 1) { g_free(buf); return; }
    char *text = g_utf8_validate(buf, (gssize)ln, NULL) ? g_strdup(buf) : g_utf8_make_valid(buf, (gssize)ln);
    g_free(buf);
    if (g_strcmp0(text, app->clip_text) == 0) { g_free(text); return; }
    g_free(app->clip_text);
    app->clip_text = text;
    if (app->host_clipboard) {
        gdk_clipboard_set_text(app->host_clipboard, text);
        wf_client_log("clipboard guest->host len=%" G_GSIZE_FORMAT, strlen(text));
    }
}

void wf_poll_clipboard(App *app) {
    if (!app->host_clipboard) return;
    poll_guest_clipboard(app);
}

void wf_clipboard_init(App *app) {
    GdkDisplay *display = gdk_display_get_default();
    if (!display) return;
    app->host_clipboard = gdk_display_get_clipboard(display);
    g_signal_connect(app->host_clipboard, "changed", G_CALLBACK(on_host_clipboard_changed), app);
    app->clip_seq = wf_ctl_u64(&app->gm, WF_CTL_CLIP_SEQ);
    app->clip_text = NULL;
    gdk_clipboard_read_text_async(app->host_clipboard, NULL, clipboard_read_text_cb, app);
}

/* ---------------- events ---------------- */

static void handle_event(App *app, const WfEvent *ev) {
    guint64 wid = ev->window_id;
    uint32_t typ = ev->type;
    if (ev->flags & WF_EVTF_CAPTURE_FAIL) {
        wf_map_put_u64(app->failed, wid, GINT_TO_POINTER(1));
        wf_remove_window(app, wid, TRUE);
        char *title = wf_safe_str(ev->title, sizeof(ev->title));
        wf_client_log("capture failed for %#llx '%s', skip", (unsigned long long)wid, title);
        g_free(title);
        return;
    }
    if (wf_is_popup_event(ev)) {
        if (typ == WF_EVT_WINDOW_ADD) {
            wf_ensure_popup(app, ev);
        } else if (typ == WF_EVT_WINDOW_UPDATE) {
            Popup *p = wf_map_get_u64(app->popups, wid);
            if (p) p->ev = *ev;
            else {
                WfEvent *copy = g_new(WfEvent, 1);
                *copy = *ev;
                wf_map_put_u64(app->pending_popups, wid, copy);
                wf_ensure_popup(app, ev);
            }
        } else if (typ == WF_EVT_WINDOW_REMOVE) {
            wf_remove_popup(app, wid);
        }
        return;
    }
    if (typ == WF_EVT_WINDOW_ADD) {
        wf_ensure_window(app, ev, FALSE);
        WinState *st = wf_window_find(app, wid);
        if (st) wf_update_im_anchor_from_event(st, ev);
    } else if (typ == WF_EVT_WINDOW_UPDATE) {
        wf_handle_window_update(app, ev);
        WinState *st = wf_window_find(app, wid);
        if (st && st->ev.window_id == wid) wf_update_im_anchor_from_event(st, ev);
    } else if (typ == WF_EVT_WINDOW_REMOVE) {
        wf_map_remove_u64(app->failed, wid);
        wf_map_remove_u64(app->pending_dialogs, wid);
        wf_map_remove_u64(app->dialog_retries, wid);
        wf_remove_window(app, wid, TRUE);
    }
}

/* Consume one latest frame for a window or popup. The agent already ships a tightly cropped
 * texture, so titlebar-mode frames hand the ring payload directly to GdkMemoryTexture (zero
 * extra copy); default-mode frames copy only the menu+client sub-rectangle. Returns TRUE when
 * this function took ownership of payload (caller must not g_free it). */
gboolean wf_on_frame(App *app, const WfFrameDesc *d, guint8 *payload) {
    Popup *pop = wf_popup_find(app, d->window_id);
    if (pop) { wf_on_popup_frame(pop, d, payload); return FALSE; }
    WinState *st = wf_window_find(app, d->window_id);
    if (!st) return FALSE;
    uint64_t wid = st->wid;
    int w = (int)d->width, h = (int)d->height;
    if (w <= 0 || h <= 0) return FALSE;
    /* WGC's outer-sized texture holds the visible window frame at top-left (0,0) and may pad
     * the right/bottom with black; descriptor cx/cy are client offsets inside that visible
     * frame. Titlebar mode crops (vis_x,vis_y,content_w,content_h); default mode crops
     * (def_x,def_y,def_w,def_h) = Windows menu bar + client (no Windows titlebar). Validate before
     * rendering so a transient old-size texture during live resize is skipped. */
    int crop_x, crop_y, out_w, out_h;
    if (app->windows_titlebar) {
        crop_x = d->vis_x; crop_y = d->vis_y;
        out_w = d->content_w ? (int)d->content_w : w;
        out_h = d->content_h ? (int)d->content_h : h;
        if (crop_x < 0 || crop_y < 0 || out_w <= 0 || out_h <= 0 ||
            crop_x + out_w > w || crop_y + out_h > h) return FALSE;
    } else {
        if (d->def_w > 0 && d->def_h > 0) {
            crop_x = d->def_x; crop_y = d->def_y;
            out_w = d->def_w; out_h = d->def_h;
        } else {
            crop_x = d->cx; crop_y = d->cy;
            out_w = d->cw; out_h = d->ch;
        }
        if (crop_x < 0 || crop_y < 0 || out_w <= 0 || out_h <= 0 ||
            crop_x + out_w > w || crop_y + out_h > h) return FALSE;
    }
    st->frame_w = w; st->frame_h = h;
    st->frame_disp_x = d->tex_x + (crop_x - d->vis_x);
    st->frame_disp_y = d->tex_y + (crop_y - d->vis_y);
    st->frame_disp_w = out_w;
    st->frame_disp_h = out_h;
    st->frame_client_ox = d->tex_x + d->cx;
    st->frame_client_oy = d->tex_y + d->cy;

    size_t src_stride = (size_t)w * 4;
    size_t dst_stride = (size_t)out_w * 4;
    size_t out_size = dst_stride * (size_t)out_h;
    gboolean consumed = FALSE;
    GBytes *bytes = NULL;
    if (crop_x == 0 && crop_y == 0 && out_w == w && out_h == h &&
        out_size == (size_t)d->width * (size_t)d->height * 4) {
        /* Agent already ships a tightly cropped frame: hand the payload buffer straight to
         * GdkMemoryTexture without an extra allocation/row copy. */
        bytes = g_bytes_new_take(payload, out_size);
        consumed = TRUE;
    } else {
        guint8 *out = g_malloc(out_size);
        for (int y = 0; y < out_h; y++) {
            const guint8 *src = payload + (size_t)(crop_y + y) * src_stride + (size_t)crop_x * 4;
            memcpy(out + (size_t)y * dst_stride, src, dst_stride);
        }
        bytes = g_bytes_new_take(out, out_size);
    }
    GdkTexture *tex = gdk_memory_texture_new(out_w, out_h, GDK_MEMORY_B8G8R8A8, bytes, (int)dst_stride);
    g_bytes_unref(bytes);
    if (!tex) { wf_client_log("texture error %#llx out=%dx%d", (unsigned long long)wid, out_w, out_h); return consumed; }
    g_clear_object(&st->texture);
    st->texture = tex;
    wf_view_set_texture(st->picture, tex);
    st->frames++;
    st->bytes += d->data_len;
    wf_update_content_fit(st); /* sync expected guest size + fit for this new frame */
    return consumed;
}

/* ---------------- main poll tick ---------------- */

void wf_poll_tick(App *app) {
    WfGuestMem *gm = &app->gm;
    gint64 now = now_us();
    if (now - app->last_heartbeat_us >= 1000000) {
        wf_app_command(app, WF_CMD_CLIENT_HEARTBEAT, 0, (int32_t)app->session_id, 0, 0, 0);
        app->last_heartbeat_us = now;
    }
    if (app->match_file && *app->match_file && now - app->last_match_reload_us >= 400 * 1000) {
        app->last_match_reload_us = now;
        wf_reload_match_terms(app, FALSE);
    }
    if (app->host_clipboard && now - app->last_clip_poll_us >= 80 * 1000) {
        app->last_clip_poll_us = now;
        wf_poll_clipboard(app);
    }
    /* Events */
    uint64_t head = wf_ctl_u64(gm, WF_CTL_EVT_HEAD);
    uint64_t tail = wf_ctl_u64(gm, WF_CTL_EVT_TAIL);
    int n = 0;
    while (tail < head && n < 32) {
        WfEvent ev;
        if (!wf_guest_mem_read(gm, WF_EVT_OFF + (tail % WF_EVT_CAP) * WF_EVT_SIZE, &ev, sizeof(ev))) break;
        tail++;
        wf_ctl_set_u64(gm, WF_CTL_EVT_TAIL, tail);
        handle_event(app, &ev);
        n++;
    }
    /* Frames: decode only the newest frame per window in this batch, drop stale ones. */
    uint64_t fh = wf_ctl_u64(gm, WF_CTL_FRAME_HEAD);
    uint64_t ft = wf_ctl_u64(gm, WF_CTL_FRAME_TAIL);
    uint64_t dt = wf_ctl_u64(gm, WF_CTL_DATA_TAIL);
    WfFrameDesc descs[WF_FRAME_CAP];
    guint nd = 0;
    while (ft < fh && nd < WF_FRAME_CAP) {
        if (!wf_guest_mem_read(gm, WF_FRAME_OFF + (ft % WF_FRAME_CAP) * WF_FRAME_SIZE, &descs[nd], sizeof(WfFrameDesc)))
            break;
        ft++; nd++;
    }
    if (nd > 0) {
        uint64_t ring_off = dt % WF_DATA_SIZE;
        uint64_t total_len = 0;
        gboolean is_latest[WF_FRAME_CAP];
        for (guint i = 0; i < nd; i++) is_latest[i] = TRUE;
        for (guint i = 0; i < nd; i++)
            for (guint j = i + 1; j < nd; j++)
                if (descs[j].window_id == descs[i].window_id) { is_latest[i] = FALSE; break; }
        guint8 *payloads[WF_FRAME_CAP];
        memset(payloads, 0, sizeof(payloads));
        for (guint i = 0; i < nd; i++) {
            uint32_t ln = descs[i].data_len;
            if (is_latest[i] && ln > 0 && ln <= WF_DATA_SIZE) {
                payloads[i] = g_malloc(ln);
                if (!wf_read_data_ring(gm, ring_off, payloads[i], ln)) {
                    g_free(payloads[i]); payloads[i] = NULL;
                }
            }
            total_len += ln;
            ring_off = (ring_off + ln) % WF_DATA_SIZE;
        }
        wf_ctl_set_u64(gm, WF_CTL_FRAME_TAIL, ft);
        wf_ctl_set_u64(gm, WF_CTL_DATA_TAIL, dt + total_len);
        guint latest_count = 0;
        for (guint i = 0; i < nd; i++) if (is_latest[i]) latest_count++;
        app->skipped_frames += nd - latest_count;
        for (guint i = 0; i < nd; i++) {
            if (is_latest[i] && payloads[i]) {
                if (wf_on_frame(app, &descs[i], payloads[i])) payloads[i] = NULL;
            }
            g_free(payloads[i]);
        }
    }
    /* Periodic stats */
    gint64 now_stats = g_get_monotonic_time();
    if (app->last_stats_us == 0) app->last_stats_us = now_stats;
    if (now_stats - app->last_stats_us >= 2 * G_GINT64_CONSTANT(1000000)) {
        double elapsed = (double)(now_stats - app->last_stats_us) / 1e6;
        GString *info = g_string_new(NULL);
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, app->windows);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            WinState *st = v;
            double fps = (st->frames - st->stat_frames) / elapsed;
            st->stat_frames = st->frames;
            char *cls = wf_safe_str(st->ev.cls, sizeof(st->ev.cls));
            if (info->len) g_string_append(info, "; ");
            g_string_append_printf(info, "%#llx[%s] fps=%.1f f=%u %.1f MB",
                                   (unsigned long long)st->wid, cls, fps, st->frames,
                                   st->bytes / 1e6);
            g_free(cls);
        }
        wf_client_log("STATUS windows=%u skipped=%" G_GUINT64_FORMAT " %s",
                      g_hash_table_size(app->windows), app->skipped_frames, info->str);
        g_string_free(info, TRUE);
        app->skipped_frames = 0;
        app->last_stats_us = now_stats;
    }
}
