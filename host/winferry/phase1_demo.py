#!/usr/bin/env python3
"""WinFerry Phase 1 vertical-slice client.

Maps the QEMU guest RAM memfd via winferry-shm-helper, reads the AWE buffer PFN table written by
winferry-agent.exe, displays captured Windows windows as independent GTK4 windows and forwards
keyboard/mouse input through the shared input ring.
"""
import argparse
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)) + '/..')
from winferry import protocol as P
from winferry.shm_helper_client import request_memfd

import gi
gi.require_version('Gtk', '4.0')
gi.require_version('Gdk', '4.0')
from gi.repository import Gtk, Gdk, GLib, Gio

PFN_DEFAULT = '/mnt/1B5373A67C417B0A/winferry/run/shm.txt'


def find_qemu_pid(guest='win10-phys'):
    for name in os.listdir('/proc'):
        if not name.isdigit():
            continue
        try:
            comm = open(f'/proc/{name}/comm').read().strip()
            if not comm.startswith('qemu-system-x86'):
                continue
            cmd = open(f'/proc/{name}/cmdline', 'rb').read().replace(b'\0', b' ')
            if f'guest={guest}'.encode() in cmd:
                return int(name)
        except OSError:
            continue
    raise RuntimeError('qemu process for guest not found')


def load_pfn_file(path):
    for _ in range(100):
        try:
            with open(path, 'r', encoding='utf-8', errors='replace') as f:
                lines = f.read().splitlines()
            if lines and lines[0].startswith('magic=WFBUF001'):
                hdr = {}
                for kv in lines[0].split():
                    if '=' in kv:
                        k, v = kv.split('=', 1); hdr[k] = v
                pfns = []
                for ln in lines[1:]:
                    parts = ln.split()
                    if len(parts) == 2:
                        pfns.append(int(parts[1], 16))
                if len(pfns) == int(hdr.get('pages', 0)) == P.WF_AWE_TOTAL_PAGES:
                    hdr['pfns'] = pfns
                    return hdr
        except FileNotFoundError:
            pass
        time.sleep(0.1)
    raise RuntimeError(f'PFN file not ready or invalid: {path}')


class WinState:
    def __init__(self, wid, ev, window, picture):
        self.wid = wid
        self.ev = ev
        self.window = window
        self.picture = picture
        self.texture = None
        self.frames = 0
        self.bytes = 0
        self.cw = ev['client'][2]
        self.ch = ev['client'][3]
        self.req_client = None      # (w,h) most recent resize requested from the guest
        self.resize_source = 0      # pending GTK resize-sync timeout id
        self.resize_timeout = 0     # pending guest-resize settle timeout id
        self.resize_pending_initial = False
        self.initial_fit_done = False
        self.last_ts = 0
        self.fps = 0.0
        self.last_fps_t = time.time()
        self.fps_frames = 0


class DemoApp(Gtk.Application):
    def __init__(self, gm, args):
        super().__init__(application_id='org.winferry.Phase1', flags=Gio.ApplicationFlags.NON_UNIQUE)
        self.gm = gm
        self.args = args
        self.windows = {}
        self.failed = set()
        self.ims = {}
        self.im_anchors = {}
        self._last_stats = time.time()
        self._total_frames = 0

    # ---------------- ring helpers ----------------
    def push_cmd(self, cmd_bytes):
        head = self.gm.ctl_u64(P.WF_CTL_CMD_HEAD)
        tail = self.gm.ctl_u64(P.WF_CTL_CMD_TAIL)
        if head - tail >= P.WF_CMD_CAP:
            return False
        self.gm.write(P.WF_CMD_OFF + (head % P.WF_CMD_CAP) * P.WF_CMD_SIZE, cmd_bytes)
        self.gm.ctl_set_u64(P.WF_CTL_CMD_HEAD, head + 1)
        return True

    def push_input(self, data):
        head = self.gm.ctl_u64(P.WF_CTL_INPUT_HEAD)
        tail = self.gm.ctl_u64(P.WF_CTL_INPUT_TAIL)
        if head - tail >= P.WF_INPUT_CAP:
            return False
        self.gm.write(P.WF_INPUT_OFF + (head % P.WF_INPUT_CAP) * P.WF_INPUT_SIZE, data)
        self.gm.ctl_set_u64(P.WF_CTL_INPUT_HEAD, head + 1)
        return True

    def send_text(self, wid, text):
        for chunk in P.pack_input_text(wid, text):
            self.push_input(chunk)

    def send_key(self, wid, vk, keyup=False, extended=False):
        flags = (P.WF_INPUTF_KEYUP if keyup else 0) | (P.WF_INPUTF_EXTENDED if extended else 0)
        self.push_input(P.pack_input(P.WF_INPUT_KEY, flags, wid, vk))
        if not keyup:
            self.push_input(P.pack_input(P.WF_INPUT_KEY, flags | P.WF_INPUTF_KEYUP, wid, vk))

    def send_mouse_move(self, wid, x, y):
        self.push_input(P.pack_input(P.WF_INPUT_MOUSE_MOVE, 0, wid, int(x), int(y)))

    def send_mouse_button(self, wid, button, down):
        self.push_input(P.pack_input(P.WF_INPUT_MOUSE_BUTTON, P.WF_INPUTF_BUTTON_DOWN if down else 0, wid, button))

    def send_wheel(self, wid, delta):
        self.push_input(P.pack_input(P.WF_INPUT_MOUSE_WHEEL, 0, wid, int(delta)))

    # ---------------- GTK ----------------
    def do_activate(self):
        self.hold()
        self.push_cmd(P.pack_command(P.WF_CMD_HELLO, 0))
        print('phase1_demo: ready (GTK backend=%s display=%s)' % (
            os.environ.get('GDK_BACKEND'), Gdk.Display.get_default().get_name()), flush=True)
        if not self.windows:
            # If agent has already published windows, poll will create them.
            pass
        GLib.timeout_add(8, self.poll)

    def ensure_window(self, ev):
        wid = ev['window_id']
        if wid in self.windows or wid in self.failed:
            return
        cw, ch = ev['client'][2], ev['client'][3]
        if self.args.match and self.args.match.lower() not in ev['title'].lower() and self.args.match.lower() not in ev['cls'].lower():
            return
        if not self.args.match and (cw < 160 or ch < 100):
            return
        w = Gtk.ApplicationWindow(application=self)
        w.set_title(ev['title'] or 'WinFerry')
        w.set_default_size(max(cw, 200), max(ch, 120))
        pic = Gtk.Picture()
        pic.set_can_shrink(True)
        pic.set_content_fit(Gtk.ContentFit.FILL)
        pic.set_hexpand(True); pic.set_vexpand(True)
        pic.set_focusable(True)
        w.set_child(pic)
        w.set_focus(pic)
        st = WinState(wid, ev, w, pic)
        self.windows[wid] = st
        w.connect('notify::default-width', self.on_window_configure, wid)
        w.connect('notify::default-height', self.on_window_configure, wid)

        # close -> ask guest to close; remove local window
        def on_close(win, wid=wid):
            print(f'close window {wid:#x}', flush=True)
            self.push_cmd(P.pack_command(P.WF_CMD_WINDOW_CLOSE, wid))
            self.push_cmd(P.pack_command(P.WF_CMD_CAPTURE_STOP, wid))
            old = self.windows.pop(wid, None)
            if old:
                self.cancel_resize_timers(old)
            self.im_anchors.pop(wid, None)
            im = self.ims.pop(wid, None)
            if im:
                try:
                    im.reset(); im.focus_out()
                except Exception:
                    pass
            return False
        w.connect('close-request', on_close)

        # Linux input method (IBus/fcitx): compose locally, send committed UTF-16 text via input ring
        im = Gtk.IMMulticontext.new()
        im.set_client_widget(pic)
        im.set_use_preedit(True)
        self.ims[wid] = im
        im.connect('commit', self.on_im_commit, wid)
        im.connect('preedit-changed', self.on_im_preedit, wid)
        im.connect('preedit-start', lambda *a, wid=wid: print('IM preedit-start %#x' % wid, flush=True))
        im.connect('preedit-end', lambda *a, wid=wid: print('IM preedit-end %#x' % wid, flush=True))
        im.connect('delete-surrounding', self.on_im_delete, wid)
        def on_map(*a, im=im, pic=pic):
            im.set_client_widget(pic)
            pic.grab_focus()
            if wid not in self.im_anchors:
                self.im_anchors[wid] = (24, 64, 20)
            self.apply_im_anchor(wid, 'map')
            self.schedule_window_size_sync(wid, initial=True)
        w.connect('map', on_map)

        # focus -> bring guest window to foreground + IM focus
        fc = Gtk.EventControllerFocus()
        def on_focus_enter(c, wid=wid, im=im):
            print('IM focus-in %#x' % wid, flush=True)
            im.focus_in()
            if wid not in self.im_anchors:
                self.im_anchors[wid] = (24, 64, 20)
            self.apply_im_anchor(wid, 'focus')
            self.push_input(P.pack_input(P.WF_INPUT_FOCUS, 0, wid))
        def on_focus_leave(c, wid=wid, im=im):
            print('IM focus-out %#x' % wid, flush=True)
            im.reset(); im.focus_out()
        fc.connect('enter', on_focus_enter)
        fc.connect('leave', on_focus_leave)
        w.add_controller(fc)

        # keyboard
        kc = Gtk.EventControllerKey()
        kc.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        kc.connect('key-pressed', self.on_key_pressed, wid)
        kc.connect('key-released', self.on_key_released, wid)
        w.add_controller(kc)

        # mouse motion
        mc = Gtk.EventControllerMotion()
        mc.connect('motion', self.on_motion, wid)
        pic.add_controller(mc)

        # mouse buttons
        gc = Gtk.GestureClick()
        gc.set_button(0)
        gc.connect('pressed', self.on_click, wid)
        pic.add_controller(gc)

        # wheel
        sc = Gtk.EventControllerScroll.new(Gtk.EventControllerScrollFlags.VERTICAL)
        sc.connect('scroll', self.on_scroll, wid)
        pic.add_controller(sc)

        w.present()
        self.push_cmd(P.pack_command(P.WF_CMD_CAPTURE_START, wid))
        if self.args.test_text:
            def send_once(wid=wid, text=self.args.test_text):
                print('TEST send_text -> %#x %r' % (wid, text), flush=True)
                self.send_text(wid, text)
                return False
            GLib.timeout_add(1800, send_once)
        if self.args.test_ime:
            def start_ime_test(wid=wid, im=im, win=w):
                im.focus_in()
                kcs = [57, 31, 43, 38, 32, 65]  # n i h a o space (X11/GTK keycodes = evdev+8)
                def step(idx=0):
                    if idx >= len(kcs):
                        return False
                    kc = kcs[idx]
                    surf = win.get_surface()
                    dev = win.get_display().get_default_seat().get_keyboard()
                    handled = im.filter_key(True, surf, dev, 0, kc, Gdk.ModifierType(0), 0)
                    print('TEST_IME kc=%d handled=%s @%.3f' % (kc, handled, time.monotonic()), flush=True)
                    im.filter_key(False, surf, dev, 0, kc, Gdk.ModifierType(0), 0)
                    GLib.timeout_add(160, step, idx + 1)
                    return False
                GLib.timeout_add(1800, step)
                return False
            GLib.timeout_add(100, start_ime_test)
        print('window add %#x class=%s title=%r client=%dx%d outer=%dx%d' % (
            wid, ev['cls'], ev['title'], cw, ch, ev['rect'][2], ev['rect'][3]), flush=True)

    # ---------------- window geometry sync ----------------
    def cancel_resize_timers(self, st):
        for attr in ('resize_source', 'resize_timeout'):
            sid = getattr(st, attr, 0)
            if sid:
                try:
                    GLib.source_remove(sid)
                except Exception:
                    pass
                setattr(st, attr, 0)

    def on_window_configure(self, window, pspec, wid):
        st = self.windows.get(wid)
        if st is None or not st.window.get_mapped():
            return
        self.schedule_window_size_sync(wid, initial=False)

    def schedule_window_size_sync(self, wid, initial=False):
        st = self.windows.get(wid)
        if st is None:
            return
        if initial:
            st.resize_pending_initial = True
        if st.resize_source:
            return
        st.resize_source = GLib.timeout_add(45, self.window_size_sync_cb, wid)

    def window_size_sync_cb(self, wid):
        st = self.windows.get(wid)
        if st is None:
            return False
        st.resize_source = 0
        initial = st.resize_pending_initial
        st.resize_pending_initial = False
        w, pic = st.window, st.picture
        if not w.get_mapped():
            return False
        win_w, win_h = w.get_width(), w.get_height()
        pic_w, pic_h = pic.get_width(), pic.get_height()
        if win_w <= 0 or win_h <= 0 or pic_w <= 0 or pic_h <= 0:
            return False
        dw, dh = w.get_default_size()
        if dw > 0 and dh > 0 and (abs(win_w - dw) > 1 or abs(win_h - dh) > 1):
            # The compositor configure was received (notify fired) but the new allocation is not
            # in place yet; wait a little instead of reading stale picture dimensions.
            st.resize_pending_initial = st.resize_pending_initial or initial
            st.resize_source = GLib.timeout_add(25, self.window_size_sync_cb, wid)
            return False
        over_w = max(0, win_w - pic_w)
        over_h = max(0, win_h - pic_h)
        if initial and not st.initial_fit_done:
            st.initial_fit_done = True
            # Gtk.ApplicationWindow size includes CSD (titlebar). Size the Linux window so that
            # its content area (the Picture) exactly matches the guest client area at 1:1.
            need_w = st.cw + over_w
            need_h = st.ch + over_h
            if abs(win_w - need_w) > 1 or abs(win_h - need_h) > 1:
                print('window fit %#x: total %dx%d -> %dx%d (guest client %dx%d, csd %dx%d)' % (
                    wid, win_w, win_h, need_w, need_h, st.cw, st.ch, over_w, over_h), flush=True)
                w.set_default_size(need_w, need_h)
            return False
        if st.initial_fit_done:
            # Picture dimensions changed: recompute the IME candidate anchor in widget coords.
            self.apply_im_anchor(wid, 'resize')
        # User/window resize: the Picture is the new client content size. Make the guest client
        # the same size so Windows re-lays out and captures at native resolution (no stretching).
        if abs(pic_w - st.cw) <= 1 and abs(pic_h - st.ch) <= 1:
            st.req_client = None
            return False
        if st.req_client == (pic_w, pic_h):
            return False
        st.req_client = (pic_w, pic_h)
        ev = st.ev
        d_ow = max(0, ev['rect'][2] - ev['client'][2])
        d_oh = max(0, ev['rect'][3] - ev['client'][3])
        outer_w = pic_w + d_ow
        outer_h = pic_h + d_oh
        x, y = ev['rect'][0], ev['rect'][1]
        self.push_cmd(P.pack_command(P.WF_CMD_WINDOW_SET_RECT, wid, x, y, outer_w, outer_h))
        print('resize request %#x: picture %dx%d -> guest outer (%d,%d) %dx%d' % (
            wid, pic_w, pic_h, x, y, outer_w, outer_h), flush=True)
        if st.resize_timeout:
            try:
                GLib.source_remove(st.resize_timeout)
            except Exception:
                pass
        st.resize_timeout = GLib.timeout_add(350, self.resize_settle_cb, wid)
        return False

    def resize_settle_cb(self, wid):
        st = self.windows.get(wid)
        if st is None:
            return False
        st.resize_timeout = 0
        if st.req_client is None or st.resize_source:
            return False
        req = st.req_client
        if (st.cw, st.ch) == req:
            st.req_client = None
            return False
        print('resize mismatch %#x: requested %s, guest now %dx%d; fitting Linux window to guest' % (
            wid, req, st.cw, st.ch), flush=True)
        st.req_client = None
        self.fit_linux_window_to_guest(wid)
        return False

    def fit_linux_window_to_guest(self, wid):
        st = self.windows.get(wid)
        if st is None or st.resize_source:
            return
        w, pic = st.window, st.picture
        win_w, win_h = w.get_width(), w.get_height()
        pic_w, pic_h = pic.get_width(), pic.get_height()
        if win_w <= 0 or win_h <= 0 or pic_w <= 0 or pic_h <= 0:
            return
        over_w = max(0, win_w - pic_w)
        over_h = max(0, win_h - pic_h)
        need_w = st.cw + over_w
        need_h = st.ch + over_h
        if abs(win_w - need_w) > 1 or abs(win_h - need_h) > 1:
            print('window fit %#x: total %dx%d -> %dx%d (guest client %dx%d)' % (
                wid, win_w, win_h, need_w, need_h, st.cw, st.ch), flush=True)
            w.set_default_size(need_w, need_h)

    def remove_window(self, wid):
        old = self.windows.get(wid)
        if old:
            self.cancel_resize_timers(old)
        self.im_anchors.pop(wid, None)
        im = self.ims.pop(wid, None)
        if im:
            try:
                im.reset(); im.focus_out()
            except Exception:
                pass
        st = self.windows.pop(wid, None)
        if st:
            st.window.destroy()
            print(f'window removed {wid:#x}', flush=True)

    # ---------------- IM callbacks ----------------
    def apply_im_anchor(self, wid, source=''):
        """Push the stored caret/client-coordinate anchor to the IMContext as widget coordinates.

        The anchor follows the real Windows text caret (reported in WfEvent.caret, client coords);
        a left click updates it immediately and mouse motion never touches it.
        """
        st = self.windows.get(wid)
        im = self.ims.get(wid)
        if st is None or im is None:
            return
        ax, ay, ah = self.im_anchors.get(wid, (24, 64, 20))
        pw, ph = st.picture.get_width(), st.picture.get_height()
        if pw > 0 and ph > 0 and st.cw > 0 and st.ch > 0:
            x = int(round(ax * pw / st.cw))
            y = int(round(ay * ph / st.ch))
            h = max(12, int(round(ah * ph / st.ch)))
        else:
            x, y, h = ax, ay, max(12, ah)
        try:
            r = Gdk.Rectangle(); r.x = x; r.y = y; r.width = 1; r.height = h
            im.set_cursor_location(r)
            print('IM anchor %#x client=(%d,%d,h=%d) widget=(%d,%d,h=%d) %s' % (
                wid, ax, ay, ah, x, y, h, source), flush=True)
        except Exception as e:
            print('IM set_cursor_location error:', repr(e), flush=True)

    def set_im_anchor(self, wid, ax, ay, ah, source=''):
        anchor = (int(ax), int(ay), max(12, int(ah)))
        if self.im_anchors.get(wid) == anchor:
            return
        self.im_anchors[wid] = anchor
        self.apply_im_anchor(wid, source)

    def update_im_anchor_from_event(self, wid, ev):
        caret = ev.get('caret') or (0, 0, 0, 0)
        if caret[2] > 0 and caret[3] > 0:
            self.set_im_anchor(wid, caret[0], caret[1], caret[3], 'caret')

    def on_im_commit(self, im, text, wid):
        if not text:
            return
        print('IM commit %r -> %#x @%.3f' % (text, wid, time.monotonic()), flush=True)
        self.send_text(wid, text)

    def on_im_preedit(self, im, wid):
        # GTK4's preedit-changed has no payload; query the context for the current preedit.
        try:
            text, attrs, cursor = im.get_preedit_string()
        except Exception:
            text = ''
        if text:
            print('IM preedit %#x %r (cursor=%d) @%.3f' % (wid, text, cursor, time.monotonic()), flush=True)

    def on_im_delete(self, im, offset, n_chars, wid):
        if n_chars and n_chars > 0:
            for _ in range(min(int(n_chars), 64)):
                self.send_key(wid, 0x08, False, False)
            return True
        return False

    def handle_event(self, ev):
        wid = ev['window_id']; typ = ev['type']; flags = ev['flags']
        if flags & P.WF_EVTF_CAPTURE_FAIL:
            self.failed.add(wid)
            self.remove_window(wid)
            print(f'capture failed for {wid:#x} {ev["title"]!r}, skip', flush=True)
            return
        if typ == P.WF_EVT_WINDOW_ADD:
            self.ensure_window(ev)
            self.update_im_anchor_from_event(wid, ev)
        elif typ == P.WF_EVT_WINDOW_UPDATE:
            st = self.windows.get(wid)
            if st:
                st.ev = ev
                old_cw, old_ch = st.cw, st.ch
                st.cw, st.ch = ev['client'][2], ev['client'][3]
                if ev['title'] != st.window.get_title():
                    st.window.set_title(ev['title'] or 'WinFerry')
                self.failed.discard(wid)
                if (old_cw, old_ch) != (st.cw, st.ch):
                    print('guest client %#x: %dx%d -> %dx%d' % (wid, old_cw, old_ch, st.cw, st.ch), flush=True)
                if st.req_client is not None and (st.cw, st.ch) == st.req_client:
                    st.req_client = None
                    if st.resize_timeout:
                        try:
                            GLib.source_remove(st.resize_timeout)
                        except Exception:
                            pass
                        st.resize_timeout = 0
                        print('resize ok %#x: guest client now %dx%d' % (wid, st.cw, st.ch), flush=True)
                # Guest-initiated or clamped resize: if no Linux resize is in flight, snap the
                # Linux window so its Picture (content area) matches the new guest client 1:1.
                if (st.initial_fit_done and st.req_client is None and not st.resize_source
                        and not st.resize_timeout):
                    pic_w, pic_h = st.picture.get_width(), st.picture.get_height()
                    if (pic_w > 0 and pic_h > 0 and
                            (abs(pic_w - st.cw) > 1 or abs(pic_h - st.ch) > 1)):
                        self.fit_linux_window_to_guest(wid)
            else:
                self.ensure_window(ev)
            self.update_im_anchor_from_event(wid, ev)
        elif typ == P.WF_EVT_WINDOW_REMOVE:
            self.failed.discard(wid)
            self.remove_window(wid)

    def on_key_pressed(self, controller, keyval, keycode, state, wid):
        st = self.windows.get(wid)
        if not st:
            return False
        im = self.ims.get(wid)
        if im is not None:
            try:
                ev = controller.get_current_event()
                surf = ev.get_surface() if ev else st.window.get_surface()
                dev = ev.get_device() if ev else None
                if dev is None:
                    dev = st.window.get_display().get_default_seat().get_keyboard()
                tm = ev.get_time() if ev else 0
                if im.filter_key(True, surf, dev, tm, keycode, state, 0):
                    return True
            except Exception as e:
                print('IM filter_key error:', repr(e), flush=True)
        ctrl = bool(state & Gdk.ModifierType.CONTROL_MASK)
        alt = bool(state & Gdk.ModifierType.ALT_MASK)
        # special keys
        special = {
            Gdk.KEY_BackSpace: (0x08, False), Gdk.KEY_Tab: (0x09, False), Gdk.KEY_Return: (0x0D, False),
            Gdk.KEY_KP_Enter: (0x0D, False), Gdk.KEY_Escape: (0x1B, False), Gdk.KEY_Delete: (0x2E, True),
            Gdk.KEY_Home: (0x24, True), Gdk.KEY_End: (0x23, True), Gdk.KEY_Page_Up: (0x21, True),
            Gdk.KEY_Page_Down: (0x22, True), Gdk.KEY_Up: (0x26, True), Gdk.KEY_Down: (0x28, True),
            Gdk.KEY_Left: (0x25, True), Gdk.KEY_Right: (0x27, True), Gdk.KEY_Insert: (0x2D, True),
        }
        if keyval in special:
            vk, ext = special[keyval]
            self.send_key(wid, vk, False, ext)
            return True
        if Gdk.KEY_F1 <= keyval <= Gdk.KEY_F12:
            self.send_key(wid, 0x70 + (keyval - Gdk.KEY_F1), False, False)
            return True
        if ctrl or alt:
            # map ASCII letters/digits to VK with modifiers pressed around it
            uni = Gdk.keyval_to_unicode(keyval)
            vk = None
            if uni and 0x20 <= uni < 0x7f:
                ch = chr(uni).upper()
                if 'A' <= ch <= 'Z' or '0' <= ch <= '9':
                    vk = ord(ch)
            if vk:
                mods = ([0x11] if ctrl else []) + ([0x12] if alt else [])
                for m in mods: self.send_key_down(wid, m)
                self.send_key(wid, vk)
                for m in reversed(mods): self.send_key_up(wid, m)
                return True
            return False
        if state & (Gdk.ModifierType.SUPER_MASK | Gdk.ModifierType.META_MASK):
            return False
        uni = Gdk.keyval_to_unicode(keyval)
        if uni and uni >= 0x20 and uni != 0x7f:
            self.send_text(wid, chr(uni))
            return True
        return False

    def on_key_released(self, controller, keyval, keycode, state, wid):
        im = self.ims.get(wid)
        st = self.windows.get(wid)
        if im is None or st is None:
            return False
        try:
            ev = controller.get_current_event()
            surf = ev.get_surface() if ev else st.window.get_surface()
            dev = ev.get_device() if ev else None
            if dev is None:
                dev = st.window.get_display().get_default_seat().get_keyboard()
            tm = ev.get_time() if ev else 0
            im.filter_key(False, surf, dev, tm, keycode, state, 0)
        except Exception as e:
            print('IM release filter_key error:', repr(e), flush=True)
        return False

    def send_key_down(self, wid, vk):
        self.push_input(P.pack_input(P.WF_INPUT_KEY, 0, wid, vk))

    def send_key_up(self, wid, vk):
        self.push_input(P.pack_input(P.WF_INPUT_KEY, P.WF_INPUTF_KEYUP, wid, vk))

    def on_motion(self, controller, x, y, wid):
        st = self.windows.get(wid)
        if not st:
            return
        pw, ph = st.picture.get_width(), st.picture.get_height()
        if pw <= 0 or ph <= 0:
            return
        gx = int(x * st.cw / pw); gy = int(y * st.ch / ph)
        if gx < 0 or gy < 0 or gx >= st.cw or gy >= st.ch:
            return
        self.send_mouse_move(wid, gx, gy)

    def on_click(self, gesture, n_press, x, y, wid):
        st = self.windows.get(wid)
        if not st:
            return
        btn = gesture.get_current_button()
        b = 1 if btn == 1 else (2 if btn == 3 else (3 if btn == 2 else 0))
        if not b:
            return
        if b == 1:
            # A left click can move the text caret; use it as an immediate anchor. The agent's
            # caret event (WfEvent.caret) will refine this to the real caret position if available.
            pw, ph = st.picture.get_width(), st.picture.get_height()
            gx = int(round(x * st.cw / pw)) if pw > 0 else int(x)
            gy = int(round(y * st.ch / ph)) if ph > 0 else int(y)
            self.set_im_anchor(wid, gx, gy, 20, 'click')
        # gesture 'pressed' only fires on press; released is handled by connecting to released below.
        # Here send down; release approximation after short delay via GLib timeout is not ideal.
        # We instead connect released via gesture signal in ensure_window (see patch below).
        self.send_mouse_button(wid, b, True)
        def up():
            self.send_mouse_button(wid, b, False)
            return False
        GLib.timeout_add(40, up)

    def on_scroll(self, controller, dx, dy, wid):
        self.send_wheel(wid, int(-dy * 120))
        return True

    def poll(self):
        gm = self.gm
        # events
        try:
            head = gm.ctl_u64(P.WF_CTL_EVT_HEAD)
            tail = gm.ctl_u64(P.WF_CTL_EVT_TAIL)
            n = 0
            while tail < head and n < 32:
                off = P.WF_EVT_OFF + (tail % P.WF_EVT_CAP) * P.WF_EVT_SIZE
                ev = P.unpack_event(gm.read(off, P.WF_EVT_SIZE))
                tail += 1
                gm.ctl_set_u64(P.WF_CTL_EVT_TAIL, tail)
                self.handle_event(ev)
                n += 1
            # frames
            fh = gm.ctl_u64(P.WF_CTL_FRAME_HEAD)
            ft = gm.ctl_u64(P.WF_CTL_FRAME_TAIL)
            dt = gm.ctl_u64(P.WF_CTL_DATA_TAIL)
            fn = 0
            while ft < fh and fn < 8:
                off = P.WF_FRAME_OFF + (ft % P.WF_FRAME_CAP) * P.WF_FRAME_SIZE
                d = P.unpack_frame_desc(gm.read(off, P.WF_FRAME_SIZE))
                ft += 1
                # read payload from data ring
                doff = d['data_off']; dlen = d['data_len']
                if doff + dlen <= P.WF_DATA_SIZE:
                    payload = gm.read(P.WF_DATA_OFF + doff, dlen)
                else:
                    first = P.WF_DATA_SIZE - doff
                    payload = gm.read(P.WF_DATA_OFF + doff, first) + gm.read(P.WF_DATA_OFF, dlen - first)
                dt += dlen
                gm.ctl_set_u64(P.WF_CTL_FRAME_TAIL, ft)
                gm.ctl_set_u64(P.WF_CTL_DATA_TAIL, dt)
                self.on_frame(d, payload)
                fn += 1
        except Exception as e:
            import traceback
            traceback.print_exc()
            print('poll error:', e, flush=True)
        # periodic stats
        now = time.time()
        if now - self._last_stats > 5:
            self._last_stats = now
            info = []
            for wid, st in self.windows.items():
                dt2 = now - st.last_fps_t
                info.append('%#x[%s] f=%d %.1f MB' % (wid, st.ev.get('cls', ''), st.frames, st.bytes / 1e6))
            print('STATUS windows=%d %s' % (len(self.windows), '; '.join(info)), flush=True)
        return True

    def on_frame(self, d, payload):
        st = self.windows.get(d['window_id'])
        if not st:
            return
        w, h = d['width'], d['height']
        cv = st.ev['client']
        cx, cy, cw, ch = cv[0], cv[1], cv[2], cv[3]
        if cx < 0 or cy < 0 or cw <= 0 or ch <= 0 or cx + cw > w or cy + ch > h:
            dc = d['client']
            cx, cy, cw, ch = dc[0], dc[1], dc[2], dc[3]
        if cx < 0 or cy < 0 or cw <= 0 or ch <= 0 or cx + cw > w or cy + ch > h:
            cx, cy, cw, ch = 0, 0, w, h
        stride = w * 4
        if cx == 0 and cw == w:
            crop = payload[cy * stride:(cy + ch) * stride]
        else:
            mv = memoryview(payload)
            out = bytearray(cw * ch * 4)
            row = cw * 4
            for y in range(ch):
                src0 = (cy + y) * stride + cx * 4
                out[y * row:(y + 1) * row] = mv[src0:src0 + row]
            crop = bytes(out)
        try:
            tex = Gdk.MemoryTexture.new(cw, ch, Gdk.MemoryFormat.B8G8R8A8,
                                        GLib.Bytes.new(crop), cw * 4)
        except Exception as e:
            print('texture error:', e, 'cw,ch=', cw, ch, flush=True)
            return
        st.texture = tex
        st.picture.set_paintable(tex)
        st.frames += 1
        st.bytes += d['data_len']


def _wait_control(gm, timeout):
    """Wait for valid control magic AND a live heartbeat (heartbeat_ms changes within 250ms)."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            if gm.ctl_header()['magic'] == P.WF_PROTO_MAGIC_CTL and gm.ctl_u64(P.WF_CTL_AGENT_PID):
                hb1 = gm.ctl_u64(P.WF_CTL_HEARTBEAT_MS)
                time.sleep(0.25)
                hb2 = gm.ctl_u64(P.WF_CTL_HEARTBEAT_MS)
                if hb1 and hb2 != hb1:
                    return True
        except Exception:
            pass
        time.sleep(0.12)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--pfn', default=PFN_DEFAULT)
    ap.add_argument('--match', default='', help='only forward windows whose title/class contains this substring')
    ap.add_argument('--test-text', default='', help='debug: send this text to each forwarded window after 1.8s')
    ap.add_argument('--test-ime', action='store_true', help='debug: feed pinyin keycodes nihao+space through the Linux IMContext')
    ap.add_argument('--no-auto-restart', action='store_true', help='do not auto-restart winferry-agent if stale')
    args = ap.parse_args()
    restart_script = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'scripts', 'restart-guest-agent.sh')
    gm = None
    hdr = None
    for attempt in range(4):
        qpid = find_qemu_pid()
        if attempt == 0:
            print('qemu pid', qpid, flush=True)
        fd, size = request_memfd(qpid)
        if attempt == 0:
            print('memfd size', size, flush=True)
        h = load_pfn_file(args.pfn)
        if attempt == 0:
            print('PFN table: pages=%d buffer_id=%s pid=%s' % (len(h['pfns']), h.get('buffer_id'), h.get('pid')), flush=True)
        cand = P.GuestMemory(fd, size, h['pfns'])
        if _wait_control(cand, 2.5 if attempt else 0.8):
            gm, hdr = cand, h
            break
        cand.close()
        if not args.no_auto_restart and attempt == 0:
            print('WinFerry agent not responding (stale shared buffer); restarting guest agent via QGA...', flush=True)
            try:
                subprocess.run([restart_script], check=False, timeout=10)
            except Exception as e:
                print('auto-restart failed:', e, flush=True)
            time.sleep(2.0)
        else:
            time.sleep(0.5)
    if gm is None:
        raise SystemExit('WinFerry agent is not responding. Run: /home/gzx/Project/winferry/scripts/restart-guest-agent.sh')
    h = gm.ctl_header()
    print('control magic=%r version=%d pages=%d buffer_id=%d agent_pid=%s' % (
        h['magic'], h['version'], h['total_pages'], h['buffer_id'], gm.ctl_u64(P.WF_CTL_AGENT_PID)), flush=True)
    app = DemoApp(gm, args)
    app.run(None)


if __name__ == '__main__':
    main()
