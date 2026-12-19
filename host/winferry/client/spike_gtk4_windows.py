#!/usr/bin/env python3
"""Phase-0 spike: open several independent native GTK4 windows on GNOME Wayland."""
import os, sys, time
import gi
gi.require_version('Gtk', '4.0')
gi.require_version('Gdk', '4.0')
from gi.repository import Gtk, Gdk, GLib, Gio

COLORS = [(0.16, 0.42, 0.72), (0.20, 0.60, 0.38), (0.72, 0.35, 0.20)]

class SpikeApp(Gtk.Application):
    def __init__(self):
        super().__init__(application_id='org.winferry.SpikeGtk4',
                         flags=Gio.ApplicationFlags.NON_UNIQUE)

    def do_activate(self):
        disp = Gdk.Display.get_default()
        print('GDK_DISPLAY', disp.get_name() if disp else None, flush=True)
        print('WAYLAND_DISPLAY', os.environ.get('WAYLAND_DISPLAY'),
              'GDK_BACKEND', os.environ.get('GDK_BACKEND'), flush=True)
        self.wins = []
        for i in range(3):
            w = Gtk.ApplicationWindow(application=self)
            w.set_title(f'WinFerry GTK4 Spike {i}')
            w.set_default_size(360 + i * 20, 220)
            da = Gtk.DrawingArea()
            da.set_draw_func(self._draw, i)
            w.set_child(da)
            w.connect('map', self._on_map, i)
            w.connect('close-request', self._on_close, i)
            w.present()
            self.wins.append(w)

        def quit_later():
            print('QUIT_TIMER', flush=True)
            self.quit()
            return False
        GLib.timeout_add(1800, quit_later)

    def _draw(self, area, cr, width, height, i):
        r, g, b = COLORS[i % len(COLORS)]
        cr.set_source_rgb(r, g, b)
        cr.paint()
        cr.set_source_rgb(1, 1, 1)
        cr.select_font_face('Sans', 0, 1)
        cr.set_font_size(24)
        cr.move_to(24, 60)
        cr.show_text(f'WinFerry window {i}')
        cr.set_font_size(14)
        cr.move_to(24, 92)
        cr.show_text(f'{width} x {height}')

    def _on_map(self, w, i):
        print('MAPPED', i, w.get_width(), w.get_height(), flush=True)

    def _on_close(self, w, i):
        print('CLOSE_REQUEST', i, flush=True)
        return False

if __name__ == '__main__':
    app = SpikeApp()
    rc = app.run([])
    print('EXIT', rc, flush=True)
    sys.exit(rc)
