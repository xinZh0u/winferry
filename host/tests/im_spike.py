#!/usr/bin/env python3
"""Spike: create GTK4 IMContext in a small Wayland window, feed pinyin keycodes to filter_key,
and observe preedit/commit from IBus/libpinyin."""
import os, sys, time
import gi
gi.require_version('Gtk', '4.0'); gi.require_version('Gdk', '4.0')
from gi.repository import Gtk, Gdk, GLib, Gio

class IMApp(Gtk.Application):
    def __init__(self):
        super().__init__(application_id='org.winferry.IMSpike', flags=Gio.ApplicationFlags.NON_UNIQUE)
    def do_activate(self):
        self.hold()
        self.win = Gtk.ApplicationWindow(application=self)
        self.win.set_title('WinFerry IM spike')
        self.win.set_default_size(360, 160)
        self.area = Gtk.DrawingArea()
        self.area.set_focusable(True)
        self.win.set_child(self.area)
        self.im = Gtk.IMMulticontext.new()
        print('IM context_id initial:', self.im.get_context_id(), flush=True)
        self.im.set_client_widget(self.area)
        self.im.set_use_preedit(True)
        self.im.connect('commit', self.on_commit)
        self.im.connect('preedit-changed', self.on_preedit)
        self.im.connect('preedit-start', lambda *a: print('PREEDIT_START', flush=True))
        self.im.connect('preedit-end', lambda *a: print('PREEDIT_END', flush=True))
        self.win.connect('map', self.on_map)
        fc = Gtk.EventControllerFocus()
        fc.connect('enter', lambda *a: (self.im.focus_in(), print('FOCUS_IN', flush=True)))
        fc.connect('leave', lambda *a: (self.im.focus_out(), print('FOCUS_OUT', flush=True)))
        self.win.add_controller(fc)
        kc = Gtk.EventControllerKey()
        kc.connect('key-pressed', self.on_key)
        self.win.add_controller(kc)
        self.win.present()
        GLib.timeout_add(300, self.on_map_drive)
        GLib.timeout_add(5000, self.quit)
        print('IM_SPIKE_START', flush=True)
    def on_map(self, *a):
        print('MAP surface=', self.win.get_surface(), flush=True)
    def on_key(self, c, keyval, keycode, state):
        print('KEY pressed keyval=%d keycode=%d state=%d current_event=%r' % (keyval, keycode, int(state), c.get_current_event()), flush=True)
        return False
    def on_commit(self, im, text):
        print('COMMIT %r' % text, flush=True)
    def on_preedit(self, im):
        text, attrs, cursor = im.get_preedit_string()
        print('PREEDIT %r' % text, flush=True)
    def on_map_drive(self):
        if not self.win.get_mapped():
            return True
        self.area.grab_focus()
        self.im.set_client_widget(self.area)
        self.im.focus_in()
        print('IM context_id after focus:', self.im.get_context_id(), flush=True)
        surface = self.win.get_surface()
        seat = self.win.get_display().get_default_seat()
        dev = seat.get_keyboard()
        print('DRIVE surface=%r device=%r' % (surface, dev), flush=True)
        # evdev keycodes + 8: n=49+8, i=23+8, h=35+8, a=30+8, o=24+8, space=57+8
        seq = [int(x) for x in os.environ.get('IM_KEYS', '57,31,43,38,32,65').split(',') if x]
        delay = 0
        for kc in seq:
            def press(kc=kc):
                handled = self.im.filter_key(True, surface, dev, 0, kc, Gdk.ModifierType(0), 0)
                print('filter_key press kc=%d -> %s' % (kc, handled), flush=True)
                self.im.filter_key(False, surface, dev, 0, kc, Gdk.ModifierType(0), 0)
                return False
            GLib.timeout_add(250 + delay, press)
            delay += 160
        return False

if __name__ == '__main__':
    IMApp().run(None)
