#!/usr/bin/env python3
"""WinFerry Phase 1 vertical-slice client.

Maps the QEMU guest RAM memfd via winferry-shm-helper, reads the AWE buffer PFN table written by
winferry-agent.exe, displays captured Windows windows as independent GTK4 windows and forwards
keyboard/mouse input through the shared input ring.
"""
import argparse
import base64
import json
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
# Live resize: follow interactive resize configures as fast as possible (cap ~166/s, well above
# a 144 Hz display); the compositor's configure cadence is the real rate during a drag.
WINDOW_RESIZE_MIN_INTERVAL = 0.006
# Win32 top-level popup classes rendered as transient Gtk.Popover overlays:
#   #32768    = menu / context menu / submenu
#   ComboLBox = ComboBox drop-down list
POPUP_CLASSES = ('#32768', 'ComboLBox')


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


def _parse_pfn_text(text):
    lines = text.splitlines()
    if not lines or not lines[0].startswith('magic=WFBUF001'):
        return None
    hdr = {}
    for kv in lines[0].split():
        if '=' in kv:
            k, v = kv.split('=', 1); hdr[k] = v
    pfns = []
    for ln in lines[1:]:
        parts = ln.split()
        if len(parts) == 2:
            try:
                pfns.append(int(parts[1], 16))
            except ValueError:
                pass
    if len(pfns) == int(hdr.get('pages', 0)) == P.WF_AWE_TOTAL_PAGES:
        hdr['pfns'] = pfns
        return hdr
    return None


def load_pfn_qga(guest_path='C:\\Windows\\Temp\\winferry-shm.txt', dom='win10-phys'):
    """Fetch the agent PFN table via QEMU Guest Agent guest-file-* commands."""
    def call(obj):
        p = subprocess.run(['virsh', 'qemu-agent-command', dom, json.dumps(obj)],
                           capture_output=True, text=True, timeout=4)
        if p.returncode != 0:
            raise RuntimeError(p.stderr.strip() or p.stdout.strip())
        d = json.loads(p.stdout)
        return d.get('return', d)
    handle = None
    try:
        r = call({'execute': 'guest-file-open', 'arguments': {'path': guest_path, 'mode': 'r'}})
        handle = r if isinstance(r, int) else r.get('handle')
        chunks = []
        while True:
            r = call({'execute': 'guest-file-read', 'arguments': {'handle': handle, 'count': 65536}})
            chunks.append(base64.b64decode(r.get('buf-b64') or r.get('buf', '')))
            if r.get('eof'):
                break
        return _parse_pfn_text(b''.join(chunks).decode('utf-8', 'replace'))
    except Exception:
        return None
    finally:
        if handle is not None:
            try:
                call({'execute': 'guest-file-close', 'arguments': {'handle': handle}})
            except Exception:
                pass


class WinState:
    def __init__(self, wid, ev, window, picture):
        self.wid = wid
        self.ev = ev
        self.window = window
        self.picture = picture
        self.overlay = None
        self.texture = None
        self.frames = 0
        self.bytes = 0
        self.stat_frames = 0
        self.cw = ev['client'][2]
        self.ch = ev['client'][3]
        self.frame_w = 0            # WGC frame texture size (includes invisible DWM padding)
        self.frame_h = 0
        self.frame_cx = ev['client'][0]  # client offset inside the WGC frame
        self.frame_cy = ev['client'][1]
        self.frame_client = (ev['client'][0], ev['client'][1], ev['client'][2], ev['client'][3])
        self.content_w = ev['client'][2] + max(0, ev['client'][0]) + 1  # visible frame incl. Windows titlebar
        self.content_h = ev['client'][3] + max(0, ev['client'][1]) + 1
        self.req_client = None      # in-flight deferred guest resize request
        self.pending_client = None  # latest final desired size waiting for in-flight ack
        self.resize_source = 0      # initial map fit timeout id
        self.resize_timeout = 0     # in-flight resize stall timeout id
        self.live_timeout = 0       # coalesced live resize configure timer id
        self.settle_timeout = 0     # debounce timer for final alignment after resize stops
        self.resize_pending_initial = False
        self.initial_fit_done = False
        self.csd_w = 0
        self.csd_h = 0
        self.last_resize_request_t = 0.0
        self.last_host_fit_t = 0.0
        self.ignore_autofit_until = 0.0
        self.ignore_configure_until = 0.0
        self.host_dragging = False   # interactive host move/resize started via Gdk.Toplevel
        self.drag_timeout = 0
        self.cursor_name = None
        self.guest_minimized = False
        self.guest_maximized = bool(ev['flags'] & P.WF_EVTF_MAXIMIZED)
        self.host_align_active = False
        self.host_align_attempts = 0
        self.pressed_buttons = set()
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
        self.skipped_frames = 0
        self.popups = {}
        self.pending_popups = {}
        self.popup_retries = {}
        self.pending_dialogs = {}
        self.dialog_retries = {}
        self.active_wid = None
        self.match_terms = []
        self.match_file_mtime = None
        self._last_match_reload = 0.0
        self._clip_seq = gm.ctl_u64(P.WF_CTL_CLIP_SEQ)
        self._clip_text = None
        self._last_clip_poll = 0.0
        self.host_clipboard = None
        self.activated = False
        if self.args.match_file:
            self.reload_match_terms(force=True)

    def reload_match_terms(self, force=False):
        path = self.args.match_file
        if not path:
            return False
        try:
            mtime = os.stat(path).st_mtime_ns
        except OSError:
            mtime = None
        if not force and mtime == self.match_file_mtime:
            return False
        self.match_file_mtime = mtime
        terms = []
        if mtime is not None:
            try:
                with open(path, 'r', encoding='utf-8') as f:
                    for line in f:
                        t = line.strip().lower()
                        if t and not t.startswith('#') and t not in terms:
                            terms.append(t)
            except OSError:
                pass
        changed = (terms != self.match_terms)
        self.match_terms = terms
        if changed:
            print('match terms: %r' % terms, flush=True)
            # Re-emit current Windows windows so a newly added term can pick up an app that
            # was already running before the term was added.
            if self.activated:
                self.push_cmd(P.pack_command(P.WF_CMD_HELLO, 0))
        return changed

    def window_matches(self, ev):
        if self.args.match_file:
            hay = (ev.get('title', '') + ' ' + ev.get('cls', '')).lower()
            return any(t in hay for t in self.match_terms)
        if self.args.match:
            m = self.args.match.lower()
            return m in ev.get('title', '').lower() or m in ev.get('cls', '').lower()
        return True

    # Borderless mode: host-side interactive move/resize regions (guest pixels at 96 DPI).
    EDGE_GRIP = 6
    TITLEBAR_HEIGHT = 32
    CAPTION_BUTTONS_WIDTH = 138
    EDGE_CURSORS = {
        Gdk.SurfaceEdge.NORTH: 'ns-resize', Gdk.SurfaceEdge.SOUTH: 'ns-resize',
        Gdk.SurfaceEdge.WEST: 'ew-resize', Gdk.SurfaceEdge.EAST: 'ew-resize',
        Gdk.SurfaceEdge.NORTH_WEST: 'nwse-resize', Gdk.SurfaceEdge.SOUTH_EAST: 'nwse-resize',
        Gdk.SurfaceEdge.NORTH_EAST: 'nesw-resize', Gdk.SurfaceEdge.SOUTH_WEST: 'nesw-resize',
    }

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
        self.activated = True
        try:
            prov = Gtk.CssProvider()
            prov.load_from_data(self.POPUP_CSS)
            Gtk.StyleContext.add_provider_for_display(
                Gdk.Display.get_default(), prov, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
        except Exception as e:
            print('popup css install error:', repr(e), flush=True)
        self.push_cmd(P.pack_command(P.WF_CMD_HELLO, 0))
        print('phase1_demo: ready (GTK backend=%s display=%s)' % (
            os.environ.get('GDK_BACKEND'), Gdk.Display.get_default().get_name()), flush=True)
        try:
            self.host_clipboard = Gdk.Display.get_default().get_clipboard()
            self.host_clipboard.connect('changed', self.on_host_clipboard_changed)
            self._clip_seq = self.gm.ctl_u64(P.WF_CTL_CLIP_SEQ)
            self._clip_text = None
            self.read_host_clipboard()
        except Exception as e:
            print('clipboard init error:', repr(e), flush=True)
        if not self.windows:
            # If agent has already published windows, poll will create them.
            pass
        GLib.timeout_add(4, self.poll)

    def ensure_window(self, ev, _retry=False):
        wid = ev['window_id']
        if wid in self.windows or wid in self.failed:
            return
        cw, ch = ev['client'][2], ev['client'][3]
        # Dialogs (#32770, often empty title) belong to an already-forwarded window of the
        # same guest process: show them even if --match would not match their title.
        # The agent can emit a z-order snapshot with the dialog before its owner, so if an
        # unmatched dialog has no known parent yet, wait briefly for the owner window.
        is_dialog = ev.get('cls') == '#32770'
        parent_wid = self.dialog_parent_for(ev) if is_dialog else None
        matches = self.window_matches(ev)
        has_filter = bool(self.args.match or self.args.match_file)
        if parent_wid is None:
            if is_dialog and not matches:
                tries = self.dialog_retries.get(wid, 0)
                if tries == 0 and not _retry:
                    print('dialog %#x waiting for owner window (pid=%s title=%r)' % (
                        wid, ev.get('pid'), ev['title']), flush=True)
                if tries < 30:
                    self.pending_dialogs[wid] = ev
                    self.dialog_retries[wid] = tries + 1
                    GLib.timeout_add(100, self.retry_dialog, wid)
                return
            if has_filter and not matches:
                return
            if not has_filter and (cw < 160 or ch < 100):
                return
        self.pending_dialogs.pop(wid, None)
        self.dialog_retries.pop(wid, None)
        w = Gtk.ApplicationWindow(application=self)
        w.add_css_class('winferry-forward')
        w.set_title(ev['title'] or 'WinFerry')
        if parent_wid is not None:
            parent = self.windows.get(parent_wid)
            if parent is not None:
                try:
                    w.set_transient_for(parent.window)
                except Exception as e:
                    print('dialog transient-for error:', repr(e), flush=True)
        if self.args.windows_titlebar:
            # Optional mode: no Linux decorations; the captured full Windows window (including
            # its own titlebar) is shown edge-to-edge in the Linux toplevel.
            w.set_decorated(False)
            est_w = cw + max(0, ev['client'][0]) + 1
            est_h = ch + max(0, ev['client'][1]) + 1
            w.set_default_size(max(est_w, 200), max(est_h, 120))
        else:
            w.set_default_size(max(cw, 200), max(ch, 120))
        pic = Gtk.Picture()
        pic.set_can_shrink(True)
        pic.set_content_fit(Gtk.ContentFit.FILL)
        pic.set_hexpand(True); pic.set_vexpand(True)
        pic.set_focusable(True)
        overlay = Gtk.Overlay()
        overlay.set_child(pic)
        w.set_child(overlay)
        w.set_focus(pic)
        st = WinState(wid, ev, w, pic)
        st.overlay = overlay
        self.windows[wid] = st
        w.connect('notify::default-width', self.on_window_configure, wid)
        w.connect('notify::default-height', self.on_window_configure, wid)

        # close -> ask guest to close; remove local window
        def on_close(win, wid=wid):
            print(f'close window {wid:#x}', flush=True)
            self.remove_popups_for_owner(wid)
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
        def on_map(*a, im=im, pic=pic, st=st):
            im.set_client_widget(pic)
            pic.grab_focus()
            if wid not in self.im_anchors:
                self.im_anchors[wid] = (24, 64, 20)
            self.apply_im_anchor(wid, 'map')
            self.schedule_window_size_sync(wid, initial=True)
            if st.guest_maximized:
                st.picture.set_content_fit(Gtk.ContentFit.CONTAIN)
                st.window.maximize()
        w.connect('map', on_map)

        # focus -> bring guest window to foreground + IM focus
        fc = Gtk.EventControllerFocus()
        def on_focus_enter(c, wid=wid, im=im):
            print('IM focus-in %#x' % wid, flush=True)
            self.active_wid = wid
            im.focus_in()
            if wid not in self.im_anchors:
                self.im_anchors[wid] = (24, 64, 20)
            self.apply_im_anchor(wid, 'focus')
            self.push_input(P.pack_input(P.WF_INPUT_FOCUS, 0, wid))
        def on_focus_leave(c, wid=wid, im=im):
            print('IM focus-out %#x' % wid, flush=True)
            if self.active_wid == wid:
                self.active_wid = None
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
        mc.connect('enter', self.on_motion_enter, wid)
        mc.connect('leave', self.on_motion_leave, wid)
        pic.add_controller(mc)

        # mouse buttons
        gc = Gtk.GestureClick()
        gc.set_button(0)
        gc.connect('pressed', self.on_click, wid)
        gc.connect('released', self.on_click_released, wid)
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
        print('window add %#x class=%s title=%r client=%dx%d outer=%dx%d%s' % (
            wid, ev['cls'], ev['title'], cw, ch, ev['rect'][2], ev['rect'][3],
            (' dialog-parent=%#x' % parent_wid) if parent_wid is not None else ''), flush=True)
        if ev.get('cls') != '#32770':
            for dwid, dev in list(self.pending_dialogs.items()):
                if dev.get('pid') == ev.get('pid'):
                    self.ensure_window(dev, _retry=True)

    def display_size(self, st):
        """Guest size that maps 1:1 to the Picture content area."""
        if self.args.windows_titlebar:
            return st.content_w, st.content_h
        return st.cw, st.ch

    # ---------------- window geometry sync ----------------
    # Architecture: host-driven resizes (compositor edge drag or WM configure) follow the
    # pointer immediately in GTK; meanwhile Windows is resized live with ONE in-flight request
    # and only the newest pending target (never a FIFO queue). When a request is acked, the
    # latest pending size is sent; frames from Windows update the Picture in real time so the
    # window is not merely stretched until release. The host toplevel is NEVER resized from
    # guest frames/fits during host interaction, which removes the old feedback loop that made
    # the window keep moving after the drag ended. After the host resize stops, a short settle
    # timer performs at most a few bounded pixel-alignment corrections (guest -> host size)
    # without moving the host window. Guest-initiated maximize/restore is explicit.
    def cancel_resize_timers(self, st):
        for attr in ('resize_source', 'resize_timeout', 'live_timeout', 'settle_timeout', 'drag_timeout'):
            sid = getattr(st, attr, 0)
            if sid:
                try:
                    GLib.source_remove(sid)
                except Exception:
                    pass
                setattr(st, attr, 0)
        st.host_dragging = False
        st.req_client = None
        st.pending_client = None

    def on_window_configure(self, window, pspec, wid):
        st = self.windows.get(wid)
        if st is None or not st.window.get_mapped():
            return
        now = time.monotonic()
        if now < st.ignore_configure_until:
            # Configure caused by our own host fit / maximize / unmaximize.
            return
        if not st.initial_fit_done:
            return
        if st.host_dragging:
            # Interactive borderless edge drag: keep the drag alive and let the timeout end
            # it if Wayland never delivers a release event to this client.
            if st.drag_timeout:
                try:
                    GLib.source_remove(st.drag_timeout)
                except Exception:
                    pass
            st.drag_timeout = GLib.timeout_add(260, self.clear_host_drag, wid)
        # Live update: coalesce this configure into the latest pending guest size and send it
        # as soon as the single in-flight request is acked.
        self.schedule_live_resize(wid, 1)
        # Settle timer for final pixel alignment; reset on every new configure.
        self.schedule_final_resize(wid, 110)

    def schedule_live_resize(self, wid, delay_ms=1):
        st = self.windows.get(wid)
        if st is None or not st.initial_fit_done:
            return
        st.host_align_active = False
        st.host_align_attempts = 0
        st.picture.set_content_fit(Gtk.ContentFit.FILL)
        if st.live_timeout:
            try:
                GLib.source_remove(st.live_timeout)
            except Exception:
                pass
        st.live_timeout = GLib.timeout_add(delay_ms, self.live_resize_cb, wid)

    def live_resize_cb(self, wid):
        st = self.windows.get(wid)
        if st is None:
            return False
        st.live_timeout = 0
        if not st.initial_fit_done or st.guest_maximized or not st.window.get_mapped():
            return False
        target = self.compute_guest_client_target(wid, st)
        if target is None:
            return False
        st.pending_client = target
        self.maybe_send_resize(wid)
        return False

    def schedule_window_size_sync(self, wid, initial=False, delay_ms=None):
        st = self.windows.get(wid)
        if st is None:
            return
        if not initial:
            self.schedule_final_resize(wid, delay_ms if delay_ms is not None else 90)
            return
        st.resize_pending_initial = True
        if st.resize_source:
            try:
                GLib.source_remove(st.resize_source)
            except Exception:
                pass
        st.resize_source = GLib.timeout_add(25, self.window_size_sync_cb, wid)

    def window_size_sync_cb(self, wid):
        """Initial map only: size the Linux window so Picture matches the guest 1:1."""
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
        if not initial or st.initial_fit_done:
            return False
        if dw > 0 and dh > 0 and (abs(win_w - dw) > 1 or abs(win_h - dh) > 1):
            # Compositor configure was received but allocation has not happened yet.
            st.resize_pending_initial = True
            st.resize_source = GLib.timeout_add(2, self.window_size_sync_cb, wid)
            return False
        over_w = max(0, win_w - pic_w)
        over_h = max(0, win_h - pic_h)
        st.csd_w, st.csd_h = over_w, over_h
        st.initial_fit_done = True
        guest_w, guest_h = self.display_size(st)
        need_w = guest_w + over_w
        need_h = guest_h + over_h
        if abs(win_w - need_w) > 1 or abs(win_h - need_h) > 1:
            print('window fit %#x: total %dx%d -> %dx%d (guest %s %dx%d, csd %dx%d)' % (
                wid, win_w, win_h, need_w, need_h,
                'frame' if self.args.windows_titlebar else 'client',
                guest_w, guest_h, over_w, over_h), flush=True)
            st.ignore_configure_until = time.monotonic() + 0.4
            w.set_default_size(need_w, need_h)
        return False

    def visible_frame_border(self, st):
        """Stable client-inside-visible-frame border from the watcher event geometry.

        Do not derive this from transient frame descriptors during a live resize: their
        content size and client rect can be sampled a few ms apart while DWM is resizing,
        which made the computed border wobble and generated trailing correction requests.
        """
        if not self.args.windows_titlebar:
            return 0, 0
        cv = st.ev.get('client') or (0, 0, 0, 0)
        return max(0, cv[0]) + 1, max(0, cv[1]) + 1

    def compute_guest_client_target(self, wid, st):
        """Guest client size that maps 1:1 to the current Picture allocation.

        Uses the actual live Picture size (updated by GTK on every configure during a drag)
        rather than get_default_size(), which can lag the allocation on Wayland/X11.
        """
        pic_w, pic_h = st.picture.get_width(), st.picture.get_height()
        if pic_w <= 0 or pic_h <= 0:
            return None
        bx, by = self.visible_frame_border(st)
        return max(1, pic_w - bx), max(1, pic_h - by)

    def schedule_final_resize(self, wid, delay_ms=110):
        st = self.windows.get(wid)
        if st is None or not st.initial_fit_done:
            return
        if st.settle_timeout:
            try:
                GLib.source_remove(st.settle_timeout)
            except Exception:
                pass
        st.settle_timeout = GLib.timeout_add(delay_ms, self.final_resize_cb, wid)

    def final_resize_cb(self, wid):
        st = self.windows.get(wid)
        if st is None:
            return False
        st.settle_timeout = 0
        if not st.initial_fit_done or st.host_dragging or st.guest_maximized:
            return False
        if not st.window.get_mapped():
            return False
        target = self.compute_guest_client_target(wid, st)
        if target is None:
            return False
        st.host_align_active = True
        st.host_align_attempts = 0
        st.pending_client = target
        if target == (st.cw, st.ch):
            self.maybe_align_guest_to_host(wid)
        else:
            st.host_align_attempts = 1
            self.maybe_send_resize(wid)
        return False

    def maybe_align_guest_to_host(self, wid):
        """After a host-driven resize, make Windows converge to the exact Picture pixels
        (1 guest pixel = 1 host pixel) with at most a few correction requests; the host
        window itself never moves."""
        st = self.windows.get(wid)
        if (st is None or not st.initial_fit_done or not st.host_align_active
                or st.host_dragging or st.guest_maximized
                or st.req_client is not None or st.pending_client is not None
                or st.settle_timeout):
            return
        pw, ph = st.picture.get_width(), st.picture.get_height()
        gw, gh = self.display_size(st)
        if pw <= 0 or ph <= 0:
            return
        if pw == gw and ph == gh:
            if st.host_align_attempts > 0 and os.environ.get('WF_RESIZE_DEBUG'):
                print('pixel align ok %#x: %dx%d (attempts=%d)' % (wid, pw, ph, st.host_align_attempts), flush=True)
            st.host_align_active = False
            st.host_align_attempts = 0
            st.picture.set_content_fit(Gtk.ContentFit.FILL)
            return
        if st.host_align_attempts >= 3:
            # Windows refused/rounded further; preserve aspect ratio instead of stretching.
            print('pixel align stop %#x: picture %dx%d guest %dx%d (attempts=%d)' % (
                wid, pw, ph, gw, gh, st.host_align_attempts), flush=True)
            st.host_align_active = False
            st.host_align_attempts = 0
            if abs(pw - gw) > 2 or abs(ph - gh) > 2:
                st.picture.set_content_fit(Gtk.ContentFit.CONTAIN)
            return
        if os.environ.get('WF_RESIZE_DEBUG'):
            print('pixel align %#x: picture %dx%d guest %dx%d attempt=%d' % (
                wid, pw, ph, gw, gh, st.host_align_attempts + 1), flush=True)
        bx, by = self.visible_frame_border(st)
        desired = (max(1, pw - bx), max(1, ph - by))
        st.host_align_attempts += 1
        st.pending_client = desired
        self.maybe_send_resize(wid)

    def maybe_send_resize(self, wid):
        """Send at most one in-flight resize request to Windows; pending always holds only the
        newest target, so a fast drag can never build a FIFO queue on the guest side."""
        st = self.windows.get(wid)
        if st is None or not st.initial_fit_done or st.guest_maximized:
            return
        if st.req_client is not None:
            return
        desired = st.pending_client
        if desired is None:
            return
        if desired[0] == st.cw and desired[1] == st.ch:
            st.pending_client = None
            return
        st.pending_client = None
        st.req_client = desired
        st.last_resize_request_t = time.monotonic()
        ev = st.ev
        d_ow = max(0, ev['rect'][2] - ev['client'][2])
        d_oh = max(0, ev['rect'][3] - ev['client'][3])
        outer_w = desired[0] + d_ow
        outer_h = desired[1] + d_oh
        x, y = ev['rect'][0], ev['rect'][1]
        self.push_cmd(P.pack_command(P.WF_CMD_WINDOW_SET_RECT, wid, x, y, outer_w, outer_h))
        print('resize request %#x: guest client %dx%d outer (%d,%d) %dx%d @%.3f' % (
            wid, desired[0], desired[1], x, y, outer_w, outer_h, st.last_resize_request_t), flush=True)
        if st.resize_timeout:
            try:
                GLib.source_remove(st.resize_timeout)
            except Exception:
                pass
        st.resize_timeout = GLib.timeout_add(500, self.resize_stall_cb, wid)

    def resize_stall_cb(self, wid):
        """Clear an unanswered request so a later host resize can still be applied."""
        st = self.windows.get(wid)
        if st is None:
            return False
        st.resize_timeout = 0
        if st.req_client is None:
            return False
        req = st.req_client
        st.req_client = None
        if os.environ.get('WF_RESIZE_DEBUG'):
            print('resize stall %#x: req %dx%d guest %dx%d' % (
                wid, req[0], req[1], st.cw, st.ch), flush=True)
        self.maybe_send_resize(wid)
        self.maybe_align_guest_to_host(wid)
        return False

    def on_guest_geometry_changed(self, wid, old_geo, source=''):
        st = self.windows.get(wid)
        if st is None:
            return
        if st.req_client is not None:
            req = st.req_client
            # Only a geometry update matching the in-flight target acks it. Stale watcher
            # events from an older size must not clear the in-flight slot early and cause
            # another request to be sent on top of an unprocessed one.
            if abs(st.cw - req[0]) <= 2 and abs(st.ch - req[1]) <= 2:
                st.req_client = None
                if st.resize_timeout:
                    try:
                        GLib.source_remove(st.resize_timeout)
                    except Exception:
                        pass
                    st.resize_timeout = 0
                if os.environ.get('WF_RESIZE_DEBUG'):
                    print('resize ok %#x: guest client now %dx%d' % (wid, st.cw, st.ch), flush=True)
            elif os.environ.get('WF_RESIZE_DEBUG'):
                print('resize progress %#x via %s: req %dx%d guest now %dx%d' % (
                    wid, source, req[0], req[1], st.cw, st.ch), flush=True)
        if st.req_client is None:
            self.maybe_send_resize(wid)
            self.maybe_align_guest_to_host(wid)
        self.maybe_auto_fit(wid, source)

    def maybe_auto_fit(self, wid, source=''):
        """Follow only large guest-initiated size changes (e.g. an app resizing itself),
        never trailing frames from a host-driven resize."""
        st = self.windows.get(wid)
        if (st is None or not st.initial_fit_done or st.host_dragging or st.guest_maximized
                or st.req_client is not None or st.pending_client is not None
                or st.resize_source or st.settle_timeout or st.host_align_active):
            return
        now = time.monotonic()
        if now - st.last_resize_request_t < 2.0:
            return
        if now < st.ignore_autofit_until or now - st.last_host_fit_t < 0.8:
            return
        pw, ph = st.picture.get_width(), st.picture.get_height()
        gw, gh = self.display_size(st)
        if pw <= 0 or ph <= 0 or gw <= 0 or gh <= 0:
            return
        # A host-driven final resize can differ by a few border pixels (typically 2-16px);
        # only follow unmistakable guest-initiated changes.
        if abs(pw - gw) > 48 or abs(ph - gh) > 48:
            self.fit_linux_window_to_guest(wid)
            st.last_host_fit_t = now
            st.ignore_autofit_until = now + 0.6

    def set_guest_maximized(self, wid, st, maximized):
        st.guest_maximized = maximized
        st.host_align_active = False
        st.host_align_attempts = 0
        st.req_client = None
        st.pending_client = None
        # A Windows maximized window's visible frame is usually not exactly the Linux
        # workarea; preserve aspect ratio (1:1 when widths match) instead of stretching.
        st.picture.set_content_fit(Gtk.ContentFit.CONTAIN if maximized else Gtk.ContentFit.FILL)
        for attr in ('resize_timeout', 'settle_timeout'):
            sid = getattr(st, attr, 0)
            if sid:
                try:
                    GLib.source_remove(sid)
                except Exception:
                    pass
                setattr(st, attr, 0)
        st.ignore_autofit_until = time.monotonic() + 0.8
        st.ignore_configure_until = time.monotonic() + 0.8
        print('guest maximize %#x -> %s; syncing host window' % (wid, 'maximized' if maximized else 'restored'), flush=True)
        if maximized:
            st.window.maximize()
        else:
            st.window.unmaximize()
            GLib.timeout_add(250, self.after_unmaximize_cb, wid)

    def after_unmaximize_cb(self, wid):
        st = self.windows.get(wid)
        if st is None or st.guest_maximized:
            return False
        if st.host_dragging or not st.initial_fit_done:
            GLib.timeout_add(150, self.after_unmaximize_cb, wid)
            return False
        self.fit_linux_window_to_guest(wid)
        st.last_host_fit_t = time.monotonic()
        st.ignore_autofit_until = st.last_host_fit_t + 0.6
        return False

    def fit_linux_window_to_guest(self, wid):
        st = self.windows.get(wid)
        if st is None or st.host_dragging or st.guest_maximized:
            return
        w, pic = st.window, st.picture
        win_w, win_h = w.get_width(), w.get_height()
        pic_w, pic_h = pic.get_width(), pic.get_height()
        if win_w <= 0 or win_h <= 0 or pic_w <= 0 or pic_h <= 0:
            return
        over_w = max(0, win_w - pic_w)
        over_h = max(0, win_h - pic_h)
        guest_w, guest_h = self.display_size(st)
        need_w = guest_w + over_w
        need_h = guest_h + over_h
        if abs(win_w - need_w) > 1 or abs(win_h - need_h) > 1:
            print('window fit %#x: total %dx%d -> %dx%d (guest %s %dx%d)' % (
                wid, win_w, win_h, need_w, need_h,
                'frame' if self.args.windows_titlebar else 'client', guest_w, guest_h), flush=True)
            # This configure is our own fit, not a user resize: never echo it back to Windows.
            st.ignore_configure_until = time.monotonic() + 0.5
            w.set_default_size(need_w, need_h)

    def remove_window(self, wid):
        if wid in self.popups:
            self.remove_popup(wid)
            return
        self.remove_popups_for_owner(wid)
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
        if self.args.windows_titlebar:
            # The Picture shows the visible WGC crop (0,0,content_w,content_h), while frame_cx/cy
            # are offsets inside the WGC frame, so map against content_w/h (not frame_w/h).
            dw = st.content_w or st.frame_w
            dh = st.content_h or st.frame_h
            if pw > 0 and ph > 0 and dw > 0 and dh > 0:
                fx = ax + st.frame_cx
                fy = ay + st.frame_cy
                x = int(round(fx * pw / dw))
                y = int(round(fy * ph / dh))
                h = max(12, int(round(ah * ph / dh)))
            else:
                x, y, h = ax, ay, max(12, ah)
        elif pw > 0 and ph > 0 and st.cw > 0 and st.ch > 0:
            x = int(round(ax * pw / st.cw))
            y = int(round(ay * ph / st.ch))
            h = max(12, int(round(ah * ph / st.ch)))
        else:
            x, y, h = ax, ay, max(12, ah)
        try:
            r = Gdk.Rectangle(); r.x = x; r.y = y; r.width = 1; r.height = h
            im.set_cursor_location(r)
            if source not in ('resize', 'frame') or os.environ.get('WF_CURSOR_DEBUG'):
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

    # ---------------- dialog / popup ownership ----------------
    def dialog_parent_for(self, ev):
        """Return the GTK window (WinState) owning a #32770 dialog, matched by guest PID."""
        pid = ev.get('pid')
        cands = [wid for wid, st in self.windows.items()
                 if st.ev.get('pid') == pid and st.ev.get('cls') != '#32770']
        if not cands:
            return None
        if self.active_wid in cands:
            return self.active_wid
        return cands[-1]

    # ---------------- popup menus (#32768) & combo drop-downs (ComboLBox) via Gtk.Popover ----------------
    POPUP_CSS = b"""
popover.winferry-menu { background: transparent; padding: 0; margin: 0; border: none; box-shadow: none; }
popover.winferry-menu > contents { background: transparent; padding: 0; margin: 0; border: none; box-shadow: none; }
window.winferry-forward { background-color: #000000; }
"""

    def popup_owner_for(self, ev):
        pid = ev.get('pid')
        candidates = [wid for wid, st in self.windows.items() if st.ev.get('pid') == pid]
        if not candidates:
            return None
        if self.active_wid in candidates:
            return self.active_wid
        return candidates[-1]

    def ensure_popup(self, ev):
        wid = ev['window_id']
        if wid in self.popups:
            return
        self.pending_popups[wid] = ev
        owner_wid = self.popup_owner_for(ev)
        if owner_wid is None:
            tries = self.popup_retries.get(wid, 0)
            if tries == 0:
                print('popup %#x waiting for owner window (pid=%s)' % (wid, ev.get('pid')), flush=True)
            if tries < 30:
                self.popup_retries[wid] = tries + 1
                GLib.timeout_add(100, self.retry_popup, wid)
            return
        self.pending_popups.pop(wid, None)
        self.popup_retries.pop(wid, None)
        ost = self.windows.get(owner_wid)
        if ost is None:
            return
        # A Gtk.Popover creates a real popup surface anchored to the owner's Picture, so menus
        # and submenus can extend beyond the owner window instead of being clipped by it.
        ppic = Gtk.Picture()
        ppic.set_content_fit(Gtk.ContentFit.FILL)
        ppic.set_can_shrink(False)
        ppic.set_focusable(False)
        popover = Gtk.Popover()
        popover.set_css_classes(['winferry-menu'])
        popover.set_has_arrow(False)
        popover.set_autohide(False)
        popover.set_child(ppic)
        pop = {
            'owner': owner_wid, 'ev': ev, 'popover': popover, 'picture': ppic,
            'texture': None, 'frames': 0, 'shown': False, 'scale': (1.0, 1.0),
            'host_size': (0, 0), 'popup_client': (0, 0), 'owner_client': (0, 0),
            'pressed_buttons': set(), 'last_xy': (0, 0),
        }
        self.popups[wid] = pop
        mc = Gtk.EventControllerMotion()
        mc.connect('motion', self.on_popup_motion, wid)
        ppic.add_controller(mc)
        gc = Gtk.GestureClick()
        gc.set_button(0)
        gc.connect('pressed', self.on_popup_click, wid)
        gc.connect('released', self.on_popup_click_released, wid)
        ppic.add_controller(gc)
        sc = Gtk.EventControllerScroll.new(Gtk.EventControllerScrollFlags.VERTICAL)
        sc.connect('scroll', self.on_popup_scroll, wid)
        ppic.add_controller(sc)
        self.push_cmd(P.pack_command(P.WF_CMD_CAPTURE_START, wid))
        print('popup add %#x owner=%#x class=%s title=%r' % (wid, owner_wid, ev['cls'], ev['title']), flush=True)

    def retry_popup(self, wid):
        ev = self.pending_popups.get(wid)
        if ev is not None and wid not in self.popups:
            self.ensure_popup(ev)
        return False

    def retry_dialog(self, wid):
        ev = self.pending_dialogs.get(wid)
        if ev is not None and wid not in self.windows:
            self.ensure_window(ev, _retry=True)
        return False

    def remove_popups_for_owner(self, owner_wid):
        for pw in [w for w, p in self.popups.items() if p.get('owner') == owner_wid]:
            self.remove_popup(pw)

    def remove_popup(self, wid):
        self.pending_popups.pop(wid, None)
        self.popup_retries.pop(wid, None)
        if wid in self.popups:
            self.push_cmd(P.pack_command(P.WF_CMD_CAPTURE_STOP, wid))
        pop = self.popups.pop(wid, None)
        if pop is None:
            return False
        if pop.get('pressed_buttons'):
            gx, gy = self.popup_owner_coords(pop, *pop.get('last_xy', (0, 0)))
            self.send_mouse_move(pop['owner'], gx, gy)
            for b in list(pop['pressed_buttons']):
                self.send_mouse_button(pop['owner'], b, False)
            pop['pressed_buttons'].clear()
        popover = pop.get('popover')
        if popover is not None:
            try:
                if pop.get('shown'):
                    popover.popdown()
            except Exception:
                pass
            try:
                popover.unparent()
            except Exception:
                pass
        print('popup removed %#x' % wid, flush=True)
        return True

    def popup_owner_coords(self, pop, lx, ly):
        """Map coordinates inside the popup Picture to the owner HWND's client coordinates."""
        sx, sy = pop.get('scale', (1.0, 1.0))
        pcx, pcy = pop.get('popup_client', (0, 0))
        ocx, ocy = pop.get('owner_client', (0, 0))
        return int(round(pcx + lx / sx - ocx)), int(round(pcy + ly / sy - ocy))

    def on_popup_motion(self, controller, x, y, wid):
        pop = self.popups.get(wid)
        if pop is None:
            return
        if os.environ.get('WF_POPUP_DEBUG'):
            print('popup motion %#x local=(%.0f,%.0f)' % (wid, x, y), flush=True)
        gx, gy = self.popup_owner_coords(pop, x, y)
        self.send_mouse_move(pop['owner'], gx, gy)

    def on_popup_click(self, gesture, n_press, x, y, wid):
        pop = self.popups.get(wid)
        if pop is None:
            return False
        btn = gesture.get_current_button()
        b = 1 if btn == 1 else (2 if btn == 3 else (3 if btn == 2 else 0))
        if not b:
            return False
        owner = pop['owner']
        gx, gy = self.popup_owner_coords(pop, x, y)
        pop['last_xy'] = (x, y)
        if os.environ.get('WF_POPUP_DEBUG'):
            print('popup click %#x local=(%.0f,%.0f) btn=%d -> owner coords (%d,%d)' % (wid, x, y, b, gx, gy), flush=True)
        self.send_mouse_move(owner, gx, gy)
        self.send_mouse_button(owner, b, True)
        pop['pressed_buttons'].add(b)
        return True

    def on_popup_click_released(self, gesture, n_press, x, y, wid):
        pop = self.popups.get(wid)
        if pop is None:
            return False
        btn = gesture.get_current_button()
        b = 1 if btn == 1 else (2 if btn == 3 else (3 if btn == 2 else 0))
        if not b and len(pop['pressed_buttons']) == 1:
            b = next(iter(pop['pressed_buttons']))
        if not b:
            return False
        owner = pop['owner']
        gx, gy = self.popup_owner_coords(pop, x, y)
        self.send_mouse_move(owner, gx, gy)
        if b in pop['pressed_buttons']:
            self.send_mouse_button(owner, b, False)
            pop['pressed_buttons'].discard(b)
        return True

    def on_popup_scroll(self, controller, dx, dy, wid):
        pop = self.popups.get(wid)
        if pop is not None:
            self.send_wheel(pop['owner'], int(-dy * 120))
        return True

    def on_popup_frame(self, pop, d, payload):
        """Decode a popup frame and show/position it in its anchored Gtk.Popover."""
        ost = self.windows.get(pop['owner'])
        if ost is None:
            return
        w, h = d['width'], d['height']
        dc = d['client']
        cx, cy, cw, ch = dc[0], dc[1], dc[2], dc[3]
        if cx < 0 or cy < 0 or cw <= 0 or ch <= 0 or cx + cw > w or cy + ch > h:
            return
        stride = w * 4
        if cx == 0 and cw == w:
            gbytes = GLib.Bytes.new(payload[cy * stride:(cy + ch) * stride])
        else:
            mv = memoryview(payload)
            out = bytearray(cw * ch * 4)
            row = cw * 4
            for y in range(ch):
                src0 = (cy + y) * stride + cx * 4
                out[y * row:(y + 1) * row] = mv[src0:src0 + row]
            gbytes = GLib.Bytes.new(bytes(out))
        try:
            tex = Gdk.MemoryTexture.new(cw, ch, Gdk.MemoryFormat.B8G8R8A8, gbytes, cw * 4)
        except Exception as e:
            print('popup texture error:', e, flush=True)
            return
        ppic = pop['picture']
        ppic.set_paintable(tex)
        pop['texture'] = tex
        pop['frames'] += 1
        # Popup client origin in guest screen coordinates: capture frame origin is the DWM
        # visible frame, and the frame descriptor's client offset locates the menu interior.
        pev = pop['ev']
        ox, oy, ow, oh = pev['rect'][0], pev['rect'][1], pev['rect'][2], pev['rect'][3]
        p_vis_w = int(d.get('content_w') or ow)
        popup_fb_x = ox + max(0, (ow - p_vis_w) // 2)
        popup_fb_y = oy
        popup_client_x = popup_fb_x + cx
        popup_client_y = popup_fb_y + cy
        # Owner displayed picture origin in guest screen coordinates.
        oev = ost.ev
        orx, ory, orw, orh = oev['rect'][0], oev['rect'][1], oev['rect'][2], oev['rect'][3]
        o_vis_w = int(ost.content_w or orw)
        o_fb_x = orx + max(0, (orw - o_vis_w) // 2)
        o_fb_y = ory
        if self.args.windows_titlebar:
            disp_x, disp_y = o_fb_x, o_fb_y
            disp_w, disp_h = int(ost.content_w or orw), int(ost.content_h or orh)
        else:
            disp_x = o_fb_x + ost.frame_cx
            disp_y = o_fb_y + ost.frame_cy
            disp_w, disp_h = ost.cw, ost.ch
        pw, ph = ost.picture.get_width(), ost.picture.get_height()
        if pw <= 0 or ph <= 0 or disp_w <= 0 or disp_h <= 0:
            return
        sx = pw / float(disp_w)
        sy = ph / float(disp_h)
        host_w = max(1, int(round(cw * sx)))
        host_h = max(1, int(round(ch * sy)))
        hx = int(round((popup_client_x - disp_x) * sx))
        hy = int(round((popup_client_y - disp_y) * sy))
        pop['scale'] = (sx, sy)
        pop['popup_client'] = (popup_client_x, popup_client_y)
        pop['owner_client'] = (o_fb_x + ost.frame_cx, o_fb_y + ost.frame_cy)
        ppic.set_size_request(host_w, host_h)
        popover = pop['popover']
        # Gtk.Popover centres horizontally on the pointing rectangle and starts 1px below it.
        # Point to the menu centre (and shift up 1px) so the popup's top-left is exactly (hx, hy).
        rect = Gdk.Rectangle()
        rect.x = hx + host_w // 2
        rect.y = hy - 1
        rect.width = 1
        rect.height = 1
        popover.set_pointing_to(rect)
        if not pop['shown']:
            try:
                popover.set_parent(ost.picture)
                popover.popup()
                pop['shown'] = True
            except Exception as e:
                print('popup show error %#x:' % d['window_id'], repr(e), flush=True)
                return
        elif pop['host_size'] != (host_w, host_h):
            popover.queue_resize()
        pop['host_size'] = (host_w, host_h)
        print('popup frame %#x owner=%#x crop=(%d,%d %dx%d) tex=%dx%d at host=(%d,%d)' % (
            d['window_id'], pop['owner'], cx, cy, cw, ch, w, h, hx, hy), flush=True)

    def handle_event(self, ev):
        wid = ev['window_id']; typ = ev['type']; flags = ev['flags']
        if flags & P.WF_EVTF_CAPTURE_FAIL:
            if wid in self.popups:
                self.remove_popup(wid)
            else:
                self.failed.add(wid)
                self.remove_window(wid)
            print(f'capture failed for {wid:#x} {ev["title"]!r}, skip', flush=True)
            return
        is_popup = (ev.get('cls') in POPUP_CLASSES) or bool(flags & P.WF_EVTF_POPUP)
        if is_popup and ev.get('cls') != '#32770':
            if typ == P.WF_EVT_WINDOW_ADD:
                self.ensure_popup(ev)
            elif typ == P.WF_EVT_WINDOW_UPDATE:
                pop = self.popups.get(wid)
                if pop is not None:
                    pop['ev'] = ev
                else:
                    self.pending_popups[wid] = ev
                    self.ensure_popup(ev)
            elif typ == P.WF_EVT_WINDOW_REMOVE:
                self.remove_popup(wid)
            return
        if typ == P.WF_EVT_WINDOW_ADD:
            self.ensure_window(ev)
            self.update_im_anchor_from_event(wid, ev)
        elif typ == P.WF_EVT_WINDOW_UPDATE:
            if wid in self.pending_dialogs:
                self.pending_dialogs[wid] = ev
            st = self.windows.get(wid)
            if st:
                st.ev = ev
                old_cw, old_ch = st.cw, st.ch
                geom_before = (st.cw, st.ch, st.content_w, st.content_h)
                st.cw, st.ch = ev['client'][2], ev['client'][3]
                minimized = bool(ev['flags'] & P.WF_EVTF_MINIMIZED)
                if self.args.windows_titlebar:
                    if minimized and not st.guest_minimized:
                        st.guest_minimized = True
                        print('guest minimized %#x -> minimizing Linux window' % wid, flush=True)
                        st.window.minimize()
                    elif not minimized:
                        st.guest_minimized = False
                maximized = bool(ev['flags'] & P.WF_EVTF_MAXIMIZED)
                if maximized != st.guest_maximized:
                    self.set_guest_maximized(wid, st, maximized)
                if self.args.windows_titlebar and (old_cw, old_ch) != (st.cw, st.ch):
                    st.frame_client = (ev['client'][0], ev['client'][1], st.cw, st.ch)
                    st.content_w = st.cw + max(0, ev['client'][0]) + 1
                    st.content_h = st.ch + max(0, ev['client'][1]) + 1
                if ev['title'] != st.window.get_title():
                    st.window.set_title(ev['title'] or 'WinFerry')
                self.failed.discard(wid)
                if (old_cw, old_ch) != (st.cw, st.ch):
                    print('guest client %#x: %dx%d -> %dx%d' % (wid, old_cw, old_ch, st.cw, st.ch), flush=True)
                geom_after = (st.cw, st.ch, st.content_w, st.content_h)
                if geom_after != geom_before:
                    self.on_guest_geometry_changed(wid, geom_before, 'event')
            else:
                self.ensure_window(ev)
            self.update_im_anchor_from_event(wid, ev)
        elif typ == P.WF_EVT_WINDOW_REMOVE:
            self.failed.discard(wid)
            self.pending_dialogs.pop(wid, None)
            self.dialog_retries.pop(wid, None)
            self.remove_window(wid)

    def on_key_pressed(self, controller, keyval, keycode, state, wid):
        st = self.windows.get(wid)
        if not st:
            return False
        ctrl = bool(state & Gdk.ModifierType.CONTROL_MASK)
        alt = bool(state & Gdk.ModifierType.ALT_MASK)
        shift = bool(state & Gdk.ModifierType.SHIFT_MASK)
        # Special/navigation keys with modifiers (Shift+arrow text selection, Ctrl+Tab,
        # Shift+Home, Alt+F4, etc.).
        special = {
            Gdk.KEY_BackSpace: (0x08, False), Gdk.KEY_Tab: (0x09, False), Gdk.KEY_Return: (0x0D, False),
            Gdk.KEY_KP_Enter: (0x0D, False), Gdk.KEY_Escape: (0x1B, False), Gdk.KEY_Delete: (0x2E, True),
            Gdk.KEY_Home: (0x24, True), Gdk.KEY_End: (0x23, True), Gdk.KEY_Page_Up: (0x21, True),
            Gdk.KEY_Page_Down: (0x22, True), Gdk.KEY_Up: (0x26, True), Gdk.KEY_Down: (0x28, True),
            Gdk.KEY_Left: (0x25, True), Gdk.KEY_Right: (0x27, True), Gdk.KEY_Insert: (0x2D, True),
        }
        is_special = keyval in special
        is_func = Gdk.KEY_F1 <= keyval <= Gdk.KEY_F12
        im = self.ims.get(wid)
        if im is not None:
            preedit = ''
            try:
                preedit = im.get_preedit_string()[0] or ''
            except Exception:
                pass
            # With no preedit active, do not let the host IME swallow shortcuts or
            # Shift+navigation combinations (they belong to the focused Windows control).
            bypass_im = (not preedit) and (ctrl or alt or (shift and (is_special or is_func)))
            if not bypass_im:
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
        mods = []
        if ctrl: mods.append(0x11)   # VK_CONTROL
        if alt: mods.append(0x12)    # VK_MENU
        if shift: mods.append(0x10)  # VK_SHIFT
        def send_with_mods(vk, extended=False, include_mods=True):
            ms = mods if include_mods else []
            for m in ms:
                self.send_key_down(wid, m)
            self.send_key(wid, vk, False, extended)
            for m in reversed(ms):
                self.send_key_up(wid, m)
        if is_special:
            vk, ext = special[keyval]
            send_with_mods(vk, ext)
            return True
        if is_func:
            send_with_mods(0x70 + (keyval - Gdk.KEY_F1), False)
            return True
        if ctrl or alt:
            # map ASCII letters/digits (and common symbols with Shift) to VK with modifiers
            uni = Gdk.keyval_to_unicode(keyval)
            vk = None
            if uni and 0x20 <= uni < 0x7f:
                ch = chr(uni).upper()
                if 'A' <= ch <= 'Z' or '0' <= ch <= '9':
                    vk = ord(ch)
                elif shift:
                    sym = {')': '0', '!': '1', '@': '2', '#': '3', '$': '4', '%': '5',
                           '^': '6', '&': '7', '*': '8', '(': '9'}.get(ch)
                    if sym:
                        vk = ord(sym)
            if vk:
                send_with_mods(vk)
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

    def edge_at(self, st, x, y):
        """Return the Gdk.SurfaceEdge for borderless host resize grips, or None."""
        pw, ph = st.picture.get_width(), st.picture.get_height()
        if pw <= 0 or ph <= 0:
            return None
        g = self.EDGE_GRIP
        west = x <= g; east = x >= pw - g; north = y <= g; south = y >= ph - g
        if north and west: return Gdk.SurfaceEdge.NORTH_WEST
        if north and east: return Gdk.SurfaceEdge.NORTH_EAST
        if south and west: return Gdk.SurfaceEdge.SOUTH_WEST
        if south and east: return Gdk.SurfaceEdge.SOUTH_EAST
        if north: return Gdk.SurfaceEdge.NORTH
        if south: return Gdk.SurfaceEdge.SOUTH
        if west: return Gdk.SurfaceEdge.WEST
        if east: return Gdk.SurfaceEdge.EAST
        return None

    def set_picture_cursor(self, st, name):
        if st.cursor_name == name:
            return
        st.cursor_name = name
        try:
            st.picture.set_cursor_from_name(name)
            if os.environ.get('WF_CURSOR_DEBUG'):
                print('cursor %#x -> %s' % (st.wid, name or 'default'), flush=True)
        except Exception:
            pass

    def update_hover_cursor(self, st, x, y):
        if not self.args.windows_titlebar or st.host_dragging:
            return
        edge = self.edge_at(st, x, y)
        self.set_picture_cursor(st, self.EDGE_CURSORS.get(edge) if edge is not None else None)

    def clear_host_drag(self, wid):
        st = self.windows.get(wid)
        if st is None:
            return False
        was = st.host_dragging
        st.host_dragging = False
        sid = st.drag_timeout
        st.drag_timeout = 0
        if sid:
            try:
                GLib.source_remove(sid)
            except Exception:
                pass
        if was:
            print('host interaction end %#x' % wid, flush=True)
            if st.initial_fit_done:
                # The live single-in-flight loop already sent/queued the newest size; this
                # settle timer only performs bounded final pixel alignment once frames arrive.
                self.schedule_final_resize(wid, 110)
        return False

    def on_click_released(self, gesture, n_press, x, y, wid):
        st = self.windows.get(wid)
        if st is None:
            return False
        if st.host_dragging:
            self.clear_host_drag(wid)
            return False
        btn = gesture.get_current_button()
        b = 1 if btn == 1 else (2 if btn == 3 else (3 if btn == 2 else 0))
        if not b and len(st.pressed_buttons) == 1:
            b = next(iter(st.pressed_buttons))
        if b and b in st.pressed_buttons:
            coords = self.window_to_guest_mouse(st, x, y)
            if coords is not None:
                self.send_mouse_move(wid, coords[0], coords[1])
            self.send_mouse_button(wid, b, False)
            st.pressed_buttons.discard(b)
        return False

    def try_host_drag_or_resize(self, gesture, st, wid, x, y):
        """Borderless mode: edges resize and the Windows titlebar drag moves the Linux toplevel.

        Clicks on the Windows caption buttons (right side) or below the titlebar still fall
        through to the guest Windows window.
        """
        if not self.args.windows_titlebar or st.host_dragging:
            return False
        pw, ph = st.picture.get_width(), st.picture.get_height()
        surface = st.window.get_surface()
        if pw <= 0 or ph <= 0 or surface is None:
            return False
        ev = gesture.get_current_event()
        dev = gesture.get_current_event_device()
        if dev is None and ev is not None:
            dev = ev.get_device()
        if dev is None:
            return False
        timestamp = int(gesture.get_current_event_time() or (ev.get_time() if ev else 0) or 0)
        edge = self.edge_at(st, x, y)
        if edge is None:
            # Displayed picture is the visible frame crop (content_w x content_h), not the full
            # padded WGC texture (frame_w x frame_h).
            dw = st.content_w or st.frame_w
            dh = st.content_h or st.frame_h
            if dw <= 0 or dh <= 0:
                return False
            fx = x * dw / pw
            fy = y * dh / ph
            scale = (st.ev.get('dpi') or 96) / 96.0
            title_h = max(20, int(round(self.TITLEBAR_HEIGHT * scale)))
            caption_w = int(round(self.CAPTION_BUTTONS_WIDTH * scale))
            # Draggable Windows titlebar area, excluding the three caption buttons at right.
            if fy < title_h and fx < st.content_w - caption_w:
                try:
                    surface.begin_move(dev, 1, x, y, timestamp)
                    print('host begin_move %#x at (%.0f,%.0f) t=%d' % (wid, x, y, timestamp), flush=True)
                except Exception as e:
                    print('host begin_move error:', repr(e), flush=True)
                    return False
                st.host_dragging = True
                st.host_align_active = False
                st.host_align_attempts = 0
                st.picture.set_content_fit(Gtk.ContentFit.FILL)
                st.pending_client = None
                if st.settle_timeout:
                    try: GLib.source_remove(st.settle_timeout)
                    except Exception: pass
                    st.settle_timeout = 0
                if st.drag_timeout:
                    try: GLib.source_remove(st.drag_timeout)
                    except Exception: pass
                st.drag_timeout = GLib.timeout_add(260, self.clear_host_drag, wid)
                return True
            return False
        try:
            surface.begin_resize(edge, dev, 1, x, y, timestamp)
            print('host begin_resize %#x edge=%s at (%.0f,%.0f) t=%d' % (wid, edge.value_nick, x, y, timestamp), flush=True)
        except Exception as e:
            print('host begin_resize error:', repr(e), flush=True)
            return False
        st.host_dragging = True
        st.host_align_active = False
        st.host_align_attempts = 0
        st.picture.set_content_fit(Gtk.ContentFit.FILL)
        st.pending_client = None
        if st.settle_timeout:
            try: GLib.source_remove(st.settle_timeout)
            except Exception: pass
            st.settle_timeout = 0
        if st.drag_timeout:
            try: GLib.source_remove(st.drag_timeout)
            except Exception: pass
        st.drag_timeout = GLib.timeout_add(260, self.clear_host_drag, wid)
        return True

    def window_to_guest_mouse(self, st, x, y):
        """Map picture/widget coordinates to guest client coordinates (may be negative in full mode)."""
        pw, ph = st.picture.get_width(), st.picture.get_height()
        if pw <= 0 or ph <= 0:
            return None
        if self.args.windows_titlebar:
            dw = st.content_w or st.frame_w
            dh = st.content_h or st.frame_h
            if dw <= 0 or dh <= 0:
                return None
            # Widget coordinates map onto the displayed visible-frame crop (content_w x content_h).
            fx = x * dw / pw
            fy = y * dh / ph
            if fx < 0 or fy < 0 or fx >= dw or fy >= dh:
                return None
            return int(round(fx)) - st.frame_cx, int(round(fy)) - st.frame_cy
        gx = int(x * st.cw / pw); gy = int(y * st.ch / ph)
        if gx < 0 or gy < 0 or gx >= st.cw or gy >= st.ch:
            return None
        return gx, gy

    def on_motion(self, controller, x, y, wid):
        st = self.windows.get(wid)
        if not st or st.host_dragging:
            return
        self.update_hover_cursor(st, x, y)
        coords = self.window_to_guest_mouse(st, x, y)
        if coords is not None:
            self.send_mouse_move(wid, coords[0], coords[1])

    def on_motion_enter(self, controller, x, y, wid):
        st = self.windows.get(wid)
        if st is not None:
            self.update_hover_cursor(st, x, y)

    def on_motion_leave(self, controller, wid):
        st = self.windows.get(wid)
        if st is not None and self.args.windows_titlebar and not st.host_dragging:
            self.set_picture_cursor(st, None)

    def on_click(self, gesture, n_press, x, y, wid):
        st = self.windows.get(wid)
        if not st:
            return
        if st.host_dragging:
            self.clear_host_drag(wid)
        btn = gesture.get_current_button()
        b = 1 if btn == 1 else (2 if btn == 3 else (3 if btn == 2 else 0))
        if not b:
            return
        if self.args.windows_titlebar and b == 1 and n_press == 1:
            if self.try_host_drag_or_resize(gesture, st, wid, x, y):
                return
        coords = self.window_to_guest_mouse(st, x, y)
        if coords is not None:
            # Ensure the guest pointer is exactly at the clicked position (matters for titlebar
            # buttons in full-window mode and for plain XTest clicks without a prior motion).
            self.send_mouse_move(wid, coords[0], coords[1])
            if b == 1:
                gx = max(0, min(st.cw - 1, coords[0]))
                gy = max(0, min(st.ch - 1, coords[1]))
                self.set_im_anchor(wid, gx, gy, 20, 'click')
        elif b == 1:
            pw, ph = st.picture.get_width(), st.picture.get_height()
            gx = int(round(x * st.cw / pw)) if pw > 0 else int(x)
            gy = int(round(y * st.ch / ph)) if ph > 0 else int(y)
            self.set_im_anchor(wid, gx, gy, 20, 'click')
        self.send_mouse_button(wid, b, True)
        st.pressed_buttons.add(b)

    def on_scroll(self, controller, dx, dy, wid):
        self.send_wheel(wid, int(-dy * 120))
        return True

    # ---------------- clipboard bridge (UTF-8 text) ----------------
    def on_host_clipboard_changed(self, clipboard):
        self.read_host_clipboard()

    def read_host_clipboard(self):
        if self.host_clipboard is None:
            return
        try:
            self.host_clipboard.read_text_async(None, self.on_host_clipboard_text)
        except Exception as e:
            print('clipboard read error:', repr(e), flush=True)

    def on_host_clipboard_text(self, clipboard, result):
        try:
            text = clipboard.read_text_finish(result)
        except GLib.Error:
            return
        if text is None or text == self._clip_text:
            return
        self.publish_host_clipboard(text)

    def publish_host_clipboard(self, text):
        try:
            data = text.encode('utf-8')
        except Exception:
            return
        if len(data) > P.WF_CLIP_SIZE:
            data = data[:P.WF_CLIP_SIZE]
            while data and (data[-1] & 0xC0) == 0x80:
                data = data[:-1]
            if data and (data[-1] & 0xE0) == 0xC0:
                data = data[:-1]
        self._clip_text = text
        self.gm.write(P.WF_CLIP_OFF, data)
        self.gm.ctl_set_u64(P.WF_CTL_CLIP_LEN, len(data))
        self.gm.ctl_set_u32(P.WF_CTL_CLIP_SOURCE, 2)  # host (Linux)
        cur = self.gm.ctl_u64(P.WF_CTL_CLIP_SEQ)
        seq = max(cur, self._clip_seq) + 1
        self.gm.ctl_set_u64(P.WF_CTL_CLIP_SEQ, seq)
        self._clip_seq = seq
        print('clipboard host->guest len=%d' % len(data), flush=True)

    def poll_guest_clipboard(self):
        gm = self.gm
        seq = gm.ctl_u64(P.WF_CTL_CLIP_SEQ)
        if seq == self._clip_seq:
            return
        src = gm.ctl_u32(P.WF_CTL_CLIP_SOURCE)
        ln = gm.ctl_u64(P.WF_CTL_CLIP_LEN)
        if ln > P.WF_CLIP_SIZE:
            ln = P.WF_CLIP_SIZE
        data = gm.read(P.WF_CLIP_OFF, ln) if ln else b''
        if gm.ctl_u64(P.WF_CTL_CLIP_SEQ) != seq:
            return
        self._clip_seq = seq
        if src != 1:
            return
        text = data.decode('utf-8', errors='replace')
        if text == self._clip_text:
            return
        self._clip_text = text
        if self.host_clipboard is not None:
            self.host_clipboard.set(text)
            print('clipboard guest->host len=%d' % len(data), flush=True)

    def poll(self):
        gm = self.gm
        now_c = time.monotonic()
        if self.host_clipboard is not None and now_c - self._last_clip_poll >= 0.08:
            self._last_clip_poll = now_c
            try:
                self.poll_guest_clipboard()
            except Exception as e:
                print('clipboard poll error:', repr(e), flush=True)
        if self.args.match_file:
            now_m = time.monotonic()
            if now_m - self._last_match_reload >= 0.4:
                self._last_match_reload = now_m
                self.reload_match_terms()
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
            # Decode at most the newest frame per window in this batch. If the client fell
            # behind, older frames are released (tail advanced) without copying/rendering
            # them, keeping latency bounded instead of replaying stale frames.
            fh = gm.ctl_u64(P.WF_CTL_FRAME_HEAD)
            ft = gm.ctl_u64(P.WF_CTL_FRAME_TAIL)
            dt = gm.ctl_u64(P.WF_CTL_DATA_TAIL)
            descs = []
            while ft < fh and len(descs) < P.WF_FRAME_CAP:
                off = P.WF_FRAME_OFF + (ft % P.WF_FRAME_CAP) * P.WF_FRAME_SIZE
                descs.append(P.unpack_frame_desc(gm.read(off, P.WF_FRAME_SIZE)))
                ft += 1
            if descs:
                total_len = 0
                ring_off = dt % P.WF_DATA_SIZE
                for d in descs:
                    d['_ring_off'] = ring_off
                    ln = d['data_len']
                    total_len += ln
                    ring_off = (ring_off + ln) % P.WF_DATA_SIZE
                latest = {}
                for i, d in enumerate(descs):
                    latest[d['window_id']] = i
                payloads = {}
                for i in latest.values():
                    d = descs[i]; doff = d['_ring_off']; dlen = d['data_len']
                    if doff + dlen <= P.WF_DATA_SIZE:
                        payloads[i] = gm.read(P.WF_DATA_OFF + doff, dlen)
                    else:
                        first = P.WF_DATA_SIZE - doff
                        payloads[i] = (gm.read(P.WF_DATA_OFF + doff, first) +
                                       gm.read(P.WF_DATA_OFF, dlen - first))
                gm.ctl_set_u64(P.WF_CTL_FRAME_TAIL, ft)
                gm.ctl_set_u64(P.WF_CTL_DATA_TAIL, dt + total_len)
                self.skipped_frames += len(descs) - len(latest)
                for i in sorted(latest.values()):
                    self.on_frame(descs[i], payloads[i])
        except Exception as e:
            import traceback
            traceback.print_exc()
            print('poll error:', e, flush=True)
        # periodic stats (displayed fps after dropping stale frames)
        now = time.time()
        if now - self._last_stats >= 2.0:
            elapsed = max(now - self._last_stats, 1e-6)
            info = []
            for wid, st in self.windows.items():
                fps = (st.frames - st.stat_frames) / elapsed
                st.stat_frames = st.frames
                info.append('%#x[%s] fps=%.1f f=%d %.1f MB' % (
                    wid, st.ev.get('cls', ''), fps, st.frames, st.bytes / 1e6))
            print('STATUS windows=%d skipped=%d %s' % (
                len(self.windows), self.skipped_frames, '; '.join(info)), flush=True)
            self.skipped_frames = 0
            self._last_stats = now
        return True

    def on_frame(self, d, payload):
        pop = self.popups.get(d['window_id'])
        if pop is not None:
            self.on_popup_frame(pop, d, payload)
            return
        st = self.windows.get(d['window_id'])
        if not st:
            return
        wid = st.wid
        w, h = d['width'], d['height']
        # Prefer the frame descriptor's own client geometry: during a live resize the event
        # GEOMETRY_UPDATE through the watcher (120 ms poll) can lag this frame by one or two steps.
        dc = d['client']
        cx, cy, cw, ch = dc[0], dc[1], dc[2], dc[3]
        if cx < 0 or cy < 0 or cw <= 0 or ch <= 0 or cx + cw > w or cy + ch > h:
            cv = st.ev['client']
            cx, cy, cw, ch = cv[0], cv[1], cv[2], cv[3]
        if cx < 0 or cy < 0 or cw <= 0 or ch <= 0 or cx + cw > w or cy + ch > h:
            cx, cy, cw, ch = 0, 0, w, h
        old_geo = (st.frame_w, st.frame_h, st.frame_cx, st.frame_cy, st.frame_client,
                   st.content_w, st.content_h)
        old_client = (st.cw, st.ch)
        old_display = (st.content_w, st.content_h)
        st.frame_w, st.frame_h = w, h
        st.frame_cx, st.frame_cy = cx, cy
        st.frame_client = (cx, cy, cw, ch)
        # Frame descriptors are fresher than the 120 ms watcher poll; update client geometry
        # from them so resize acks and input mapping don't wait for WINDOW_UPDATE.
        st.cw, st.ch = cw, ch
        if self.args.windows_titlebar:
            # Show the full visible Windows window (titlebar + client), crop away the invisible
            # DWM padding that is present at the right/bottom of the WGC texture.
            vis_w = int(d.get('content_w') or w)
            vis_h = int(d.get('content_h') or h)
            vis_w = max(1, min(vis_w, w))
            vis_h = max(1, min(vis_h, h))
            st.content_w, st.content_h = vis_w, vis_h
            crop_x, crop_y, out_w, out_h = 0, 0, vis_w, vis_h
        else:
            crop_x, crop_y, out_w, out_h = cx, cy, cw, ch
        geom_changed = (old_client != (st.cw, st.ch)
                        or (self.args.windows_titlebar and old_display != (st.content_w, st.content_h)))
        prof = os.environ.get('WF_FRAME_TIMING')
        t0 = time.perf_counter() if prof else 0.0
        stride = w * 4
        if crop_x == 0 and out_w == w:
            crop = payload[crop_y * stride:(crop_y + out_h) * stride]
            gbytes = GLib.Bytes.new(crop)
        else:
            mv = memoryview(payload)
            out = bytearray(out_w * out_h * 4)
            row = out_w * 4
            for y in range(out_h):
                src0 = (crop_y + y) * stride + crop_x * 4
                out[y * row:(y + 1) * row] = mv[src0:src0 + row]
            # PyGObject's GLib.Bytes.new(bytearray/memoryview) converts element-by-element
            # (~115 ms for 2.6 MB!); passing immutable bytes takes ~1 ms.
            gbytes = GLib.Bytes.new(bytes(out))
        t1 = time.perf_counter() if prof else 0.0
        try:
            tex = Gdk.MemoryTexture.new(out_w, out_h, Gdk.MemoryFormat.B8G8R8A8,
                                        gbytes, out_w * 4)
        except Exception as e:
            print('texture error:', e, 'out_w,out_h=', out_w, out_h, flush=True)
            return
        t2 = time.perf_counter() if prof else 0.0
        st.texture = tex
        st.picture.set_paintable(tex)
        t3 = time.perf_counter() if prof else 0.0
        if prof:
            print('FRAME_TIMING crop+bytes=%.2fms texture=%.2fms set=%.2fms total=%.2fms' % (
                (t1-t0)*1000, (t2-t1)*1000, (t3-t2)*1000, (t3-t0)*1000), flush=True)
        st.frames += 1
        st.bytes += d['data_len']
        if self.args.windows_titlebar:
            new_geo = (st.frame_w, st.frame_h, st.frame_cx, st.frame_cy, st.frame_client,
                       st.content_w, st.content_h)
            if new_geo != old_geo:
                self.apply_im_anchor(wid, 'frame')
        if geom_changed:
            self.on_guest_geometry_changed(wid, old_geo, 'frame')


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
    ap.add_argument('--match-file', default='', help='file with one title/class substring per line; reloaded live')
    ap.add_argument('--test-text', default='', help='debug: send this text to each forwarded window after 1.8s')
    ap.add_argument('--test-ime', action='store_true', help='debug: feed pinyin keycodes nihao+space through the Linux IMContext')
    ap.add_argument('--windows-titlebar', action='store_true', help='undecorate the Linux window and show the full Windows window including its own titlebar (default: Linux native titlebar + guest client area)')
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
        h = None
        if args.pfn == PFN_DEFAULT:
            h = load_pfn_qga()
            if h is not None and attempt == 0:
                print('PFN table source: QGA guest file', flush=True)
        if h is None:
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
