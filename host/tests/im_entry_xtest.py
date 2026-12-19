#!/usr/bin/env python3
import ctypes, time, os
import gi
gi.require_version('Gtk','4.0'); gi.require_version('Gdk','4.0')
from gi.repository import Gtk, GLib, Gio
import gi as _gi
_gi.require_version('GdkX11','4.0')
from gi.repository import GdkX11
X11=ctypes.CDLL('libX11.so.6'); XTST=ctypes.CDLL('libXtst.so.6')
X11.XOpenDisplay.restype=ctypes.c_void_p; X11.XOpenDisplay.argtypes=[ctypes.c_char_p]
X11.XStringToKeysym.restype=ctypes.c_ulong; X11.XStringToKeysym.argtypes=[ctypes.c_char_p]
X11.XKeysymToKeycode.restype=ctypes.c_uint; X11.XKeysymToKeycode.argtypes=[ctypes.c_void_p,ctypes.c_ulong]
X11.XSetInputFocus.argtypes=[ctypes.c_void_p,ctypes.c_ulong,ctypes.c_int,ctypes.c_ulong]
X11.XSync.argtypes=[ctypes.c_void_p,ctypes.c_int]
XTST.XTestFakeKeyEvent.argtypes=[ctypes.c_void_p,ctypes.c_uint,ctypes.c_int,ctypes.c_ulong]
class App(Gtk.Application):
    def __init__(self): super().__init__(application_id='org.winferry.EntryXTest', flags=Gio.ApplicationFlags.NON_UNIQUE)
    def do_activate(self):
        self.hold(); self.w=Gtk.ApplicationWindow(application=self); self.w.set_title('Entry IM test'); self.w.set_default_size(400,120)
        self.e=Gtk.Entry(); self.e.set_hexpand(True); self.w.set_child(self.e); self.w.present()
        GLib.timeout_add(800,self.send); GLib.timeout_add(4500,self.done)
    def send(self):
        d=X11.XOpenDisplay(None)
        try:
            xid=GdkX11.X11Surface.get_xid(self.w.get_surface()); print('XID',hex(xid),flush=True)
            X11.XSetInputFocus(d,xid,1,0); X11.XSync(d,0); time.sleep(0.25)
        except Exception as e: print('focus err',e,flush=True)
        pre=os.environ.get('PREKEYS','')
        seq=[x.encode() for x in pre.split(',') if x]+[b'n',b'i',b'h',b'a',b'o',b'space']
        for ks in seq:
            kc=X11.XKeysymToKeycode(d,X11.XStringToKeysym(ks)); XTST.XTestFakeKeyEvent(d,kc,1,0); XTST.XTestFakeKeyEvent(d,kc,0,0); X11.XFlush(d); time.sleep(0.18)
        return False
    def done(self):
        print('ENTRY_TEXT=%r' % self.e.get_text(), flush=True); self.quit(); return False
App().run(None)
