#!/usr/bin/env python3
"""Test real GdkEvent -> Gtk.IMContext.filter_keypress with IBus/libpinyin (run on X11/Xwayland)."""
import ctypes, os, sys, time
import gi
gi.require_version('Gtk', '4.0'); gi.require_version('Gdk', '4.0')
from gi.repository import Gtk, Gdk, GLib, Gio

# ---- XTest helper ----
X11 = ctypes.CDLL('libX11.so.6'); XTST = ctypes.CDLL('libXtst.so.6')
X11.XOpenDisplay.restype = ctypes.c_void_p
X11.XOpenDisplay.argtypes = [ctypes.c_char_p]
X11.XStringToKeysym.restype = ctypes.c_ulong
X11.XStringToKeysym.argtypes = [ctypes.c_char_p]
X11.XKeysymToKeycode.restype = ctypes.c_uint
X11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
XTST.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]

class App(Gtk.Application):
    def __init__(self):
        super().__init__(application_id='org.winferry.IMXTest', flags=Gio.ApplicationFlags.NON_UNIQUE)
    def do_activate(self):
        self.hold()
        self.win = Gtk.ApplicationWindow(application=self)
        self.win.set_title('WinFerry IM XTest')
        self.win.set_default_size(400, 200)
        self.area = Gtk.DrawingArea(); self.area.set_focusable(True)
        self.win.set_child(self.area)
        self.im = Gtk.IMMulticontext.new()
        print('context_id=', self.im.get_context_id(), flush=True)
        self.im.set_client_widget(self.area)
        self.im.set_use_preedit(True)
        self.im.connect('commit', lambda im, t: print('COMMIT %r' % t, flush=True))
        self.im.connect('preedit-changed', lambda im: print('PREEDIT %r' % im.get_preedit_string()[0], flush=True))
        self.im.connect('preedit-start', lambda *a: print('PREEDIT_START', flush=True))
        self.im.connect('preedit-end', lambda *a: print('PREEDIT_END', flush=True))
        fc = Gtk.EventControllerFocus()
        fc.connect('enter', lambda *a: (self.im.focus_in(), print('FOCUS_IN', flush=True)))
        fc.connect('leave', lambda *a: (self.im.focus_out(), print('FOCUS_OUT', flush=True)))
        self.win.add_controller(fc)
        kc = Gtk.EventControllerKey()
        kc.connect('key-pressed', self.on_key_pressed)
        kc.connect('key-released', self.on_key_released)
        self.win.add_controller(kc)
        self.win.present()
        GLib.timeout_add(700, self.send_keys)
        GLib.timeout_add(6000, self.quit)
        print('START', flush=True)
    def on_key_pressed(self, ctl, keyval, keycode, state):
        ev = ctl.get_current_event()
        surf = ev.get_surface() if ev else self.win.get_surface()
        dev = ev.get_device() if ev else self.win.get_display().get_default_seat().get_keyboard()
        tm = ev.get_time() if ev else 0
        print('KEY_PRESS keyval=%d keycode=%d state=%d ev=%r surf=%r dev=%r t=%s' % (
            keyval, keycode, int(state), type(ev).__name__ if ev else None, type(surf).__name__ if surf else None,
            type(dev).__name__ if dev else None, tm), flush=True)
        try:
            handled = self.im.filter_key(True, surf, dev, tm, keycode, state, 0)
        except Exception as e:
            print('  filter_key EXC', repr(e), flush=True); handled = False
        print('  filter_key -> %s' % handled, flush=True)
        if not handled:
            u = Gdk.keyval_to_unicode(keyval)
            if u:
                print('  would send unicode', repr(chr(u)), flush=True)
        return handled
    def on_key_released(self, ctl, keyval, keycode, state):
        ev = ctl.get_current_event()
        surf = ev.get_surface() if ev else self.win.get_surface()
        dev = ev.get_device() if ev else self.win.get_display().get_default_seat().get_keyboard()
        tm = ev.get_time() if ev else 0
        try:
            self.im.filter_key(False, surf, dev, tm, keycode, state, 0)
        except Exception as e:
            print('release filter_key EXC', repr(e), flush=True)
        return False
    def send_keys(self):
        d = X11.XOpenDisplay(None)
        print('XTest display=%r' % d, flush=True)
        if not d:
            return False
        pre = os.environ.get('PREKEYS', '')
        seq = [x.encode() for x in pre.split(',') if x] + [b'n', b'i', b'h', b'a', b'o', b'space']
        for ks in seq:
            kc = X11.XKeysymToKeycode(d, X11.XStringToKeysym(ks))
            print('  XTest key %s keycode=%d' % (ks.decode(), kc), flush=True)
            XTST.XTestFakeKeyEvent(d, kc, 1, 0); XTST.XTestFakeKeyEvent(d, kc, 0, 0); X11.XFlush(d)
            time.sleep(0.18)
        return False

if __name__ == '__main__':
    App().run(None)
