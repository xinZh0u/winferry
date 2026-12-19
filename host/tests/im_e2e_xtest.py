#!/usr/bin/env python3
"""End-to-end IM regression test for phase1_demo (run under Xvfb / X11).

Starts phase1_demo with GDK_BACKEND=x11, finds the forwarded window, focuses it,
checks that the agent-reported text-caret anchor does not follow mouse motion, clicks
to set an immediate anchor, injects real XTest key events for "nihao<space>" and
asserts that the IBus/libpinyin IMContext commits the Chinese text through the
client's key-event path and that the caret anchor follows the committed text.

Usage:
    IBUS_ADDRESS="$(ibus address)" xvfb-run -a -s "-screen 0 1600x1000x24" \
        env -u WAYLAND_DISPLAY GDK_BACKEND=x11 GTK_IM_MODULE=ibus \
        /usr/bin/python3 host/tests/im_e2e_xtest.py
"""
import ctypes
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
HOST = os.path.dirname(HERE)

X11 = ctypes.CDLL('libX11.so.6')
XTST = ctypes.CDLL('libXtst.so.6')
X11.XOpenDisplay.restype = ctypes.c_void_p
X11.XOpenDisplay.argtypes = [ctypes.c_char_p]
X11.XDefaultRootWindow.restype = ctypes.c_ulong
X11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
X11.XQueryTree.argtypes = [
    ctypes.c_void_p, ctypes.c_ulong,
    ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
    ctypes.POINTER(ctypes.POINTER(ctypes.c_ulong)), ctypes.POINTER(ctypes.c_uint),
]
X11.XGetGeometry.argtypes = [
    ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
    ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
    ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
    ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
]
X11.XSetInputFocus.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
X11.XRaiseWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
X11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
X11.XFlush.argtypes = [ctypes.c_void_p]
X11.XStringToKeysym.restype = ctypes.c_ulong
X11.XStringToKeysym.argtypes = [ctypes.c_char_p]
X11.XKeysymToKeycode.restype = ctypes.c_uint
X11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
X11.XFree.argtypes = [ctypes.c_void_p]
XTST.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
XTST.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
XTST.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]


def find_largest_top_level(d):
    root = X11.XDefaultRootWindow(d)
    r = ctypes.c_ulong(); parent = ctypes.c_ulong()
    children = ctypes.POINTER(ctypes.c_ulong)(); n = ctypes.c_uint()
    if not X11.XQueryTree(d, root, ctypes.byref(r), ctypes.byref(parent),
                          ctypes.byref(children), ctypes.byref(n)):
        return None
    best = None
    for i in range(n.value):
        w = children[i]
        rr = ctypes.c_ulong(); x = ctypes.c_int(); y = ctypes.c_int()
        gw = ctypes.c_uint(); gh = ctypes.c_uint(); bw = ctypes.c_uint(); depth = ctypes.c_uint()
        if not X11.XGetGeometry(d, w, ctypes.byref(rr), ctypes.byref(x), ctypes.byref(y),
                                ctypes.byref(gw), ctypes.byref(gh), ctypes.byref(bw), ctypes.byref(depth)):
            continue
        area = gw.value * gh.value
        if area > 200 * 120 and (best is None or area > best[0]):
            best = (area, w, gw.value, gh.value, x.value, y.value)
    if children:
        X11.XFree(children)
    return best


def main():
    env = os.environ.copy()
    env['GDK_BACKEND'] = 'x11'
    env['GTK_IM_MODULE'] = env.get('GTK_IM_MODULE') or 'ibus'
    env.pop('WAYLAND_DISPLAY', None)
    if not env.get('IBUS_ADDRESS'):
        env['IBUS_ADDRESS'] = subprocess.check_output(['ibus', 'address'], text=True).strip()

    proc = subprocess.Popen(
        [sys.executable, '-m', 'winferry.phase1_demo', '--match', 'Notepad'],
        cwd=HOST, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, bufsize=1)
    lines = []
    lock = threading.Lock()

    def reader():
        for line in proc.stdout:
            print(line, end='', flush=True)
            with lock:
                lines.append(line.rstrip('\n'))

    t = threading.Thread(target=reader, daemon=True)
    t.start()

    def have(substr):
        with lock:
            return any(substr in ln for ln in lines)

    ok = False
    try:
        deadline = time.time() + 8
        while time.time() < deadline and not have('window add'):
            time.sleep(0.05)
        if not have('window add'):
            print('E2E FAIL: forwarded window did not appear', flush=True)
            return 1
        time.sleep(0.5)

        d = X11.XOpenDisplay(None)
        if not d:
            print('E2E FAIL: cannot open X display', flush=True)
            return 1
        win = find_largest_top_level(d)
        if not win:
            print('E2E FAIL: no forwarded window found on X display', flush=True)
            return 1
        _, xid, gw, gh, win_x, win_y = win
        print('E2E target XID=%#x %dx%d at (%d,%d)' % (xid, gw, gh, win_x, win_y), flush=True)
        X11.XRaiseWindow(d, xid)
        X11.XSetInputFocus(d, xid, 1, 0)
        X11.XSync(d, 0)
        time.sleep(0.3)

        def anchor_count(substr='IM anchor'):
            with lock:
                return sum(1 for ln in lines if substr in ln)

        def caret_anchors():
            with lock:
                return [ln for ln in lines if 'IM anchor' in ln and ' caret' in ln]

        # The agent should report the real Windows caret soon after Notepad is foregrounded.
        deadline = time.time() + 2.0
        while time.time() < deadline and not caret_anchors():
            time.sleep(0.05)
        time.sleep(0.3)
        initial_caret = bool(caret_anchors())
        anchors_before_motion = anchor_count()

        # Moving the mouse over the forwarded window must NOT move the IME candidate anchor.
        for mx, my in ((gw - 60, 80), (gw // 2, gh - 40), (120, gh // 2), (gw // 2, 100)):
            XTST.XTestFakeMotionEvent(d, 0, win_x + mx, win_y + my, 0)
            X11.XFlush(d)
            time.sleep(0.08)
        time.sleep(0.4)
        motion_stable = anchor_count() == anchors_before_motion

        # Left-clicking should immediately anchor the candidate popup at the clicked input position.
        cx, cy = gw // 3, gh // 3
        XTST.XTestFakeMotionEvent(d, 0, win_x + cx, win_y + cy, 0)
        XTST.XTestFakeButtonEvent(d, 1, 1, 0)
        XTST.XTestFakeButtonEvent(d, 1, 0, 0)
        X11.XFlush(d)
        deadline = time.time() + 2.0
        while time.time() < deadline and not any('IM anchor' in ln and ' click' in ln for ln in lines):
            time.sleep(0.05)
        with lock:
            click_anchor = any('IM anchor' in ln and ' click' in ln for ln in lines)
        time.sleep(0.6)

        before_typing_carets = len(caret_anchors())
        for name in ('n', 'i', 'h', 'a', 'o', 'space'):
            kc = X11.XKeysymToKeycode(d, X11.XStringToKeysym(name.encode()))
            print('E2E XTest key=%s keycode=%d' % (name, kc), flush=True)
            XTST.XTestFakeKeyEvent(d, kc, 1, 0)
            XTST.XTestFakeKeyEvent(d, kc, 0, 0)
            X11.XFlush(d)
            time.sleep(0.2)

        deadline = time.time() + 3
        while time.time() < deadline and not have("IM commit '你好'"):
            time.sleep(0.05)
        commit_ok = have("IM commit '你好'")
        # After the committed text is inserted, Notepad's caret moves right and the anchor follows.
        deadline = time.time() + 1.5
        while time.time() < deadline and len(caret_anchors()) <= before_typing_carets:
            time.sleep(0.05)
        typing_caret_changed = len(caret_anchors()) > before_typing_carets
        print('E2E checks: initial_caret=%s motion_stable=%s click_anchor=%s commit=%s typing_caret_changed=%s' % (
            initial_caret, motion_stable, click_anchor, commit_ok, typing_caret_changed), flush=True)
        if commit_ok:
            # Let on_im_commit push the text chunk into the input ring and the guest consume it
            # before this test terminates the client.
            time.sleep(0.6)
        ok = bool(initial_caret and motion_stable and click_anchor and commit_ok and typing_caret_changed)
        print('E2E %s: IM commit + caret anchoring via real key/mouse events' % ('PASS' if ok else 'FAIL'), flush=True)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
