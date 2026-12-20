#!/usr/bin/env python3
"""Pointer-lock acceptance: a locked page really moves the host pointer.

The client can lock the pointer (0.12.351) and the host accepts relative steps
(`k: "rel"`, 0.12.346), but nothing yet proves the two halves meet: a locked
page whose motion never reaches the host looks exactly like a working one from
inside the browser. This probe closes that gap by judging the *host's* pointer
position, read with `XQueryPointer` from the X server the host injects into --
not from anything the page or the host reports about itself.

What it does:

  1. starts a real molink-core on an X display (Xvfb in CI) and opens the real
     web client in headless Chrome;
  2. moves the host pointer to the middle of the picture through the ordinary
     absolute path, so the measurement starts away from every screen edge;
  3. clicks the client's own "lock pointer" button with a real CDP mouse press
     (a pointer lock needs a user gesture, so a scripted `.click()` is not the
     same thing and is not used);
  4. dispatches relative motion with CDP, which the locked renderer reports as
     `movementX/Y`, and records every `k: "rel"` message the page writes;
  5. reads the host pointer again and compares the displacement it actually
     travelled with the displacement the dispatched motion implies.

The verdict covers both directions of the contract:

  * the page sums motion per frame instead of dropping it: the rel steps it
    sent add up to the motion it was given, within the sub-pixel rounding;
  * the host applies it: the pointer moved by `sum(movementX) / picture width`
    of the host display, which is the same normalized space the page used;
  * the locked client sends no absolute positions -- a stray `k: "move"` would
    yank the remote pointer back to a stale spot, so any of them fails the run;
  * a burst of moves inside one animation frame comes out as fewer messages
    than moves (the per-frame queue), and never as one message per move;
  * ending the lock (the same path Esc takes) closes the queue: motion after it
    must not produce another rel message.

The lock does not cover the keyboard, the wheel or the buttons, so the probe
presses, scrolls and clicks while held, and judges each against the X server:

  * a key pressed while locked reaches the host keyboard -- `XQueryKeymap`
    shows it held, and released after the key-up -- and the `k: "key"` message
    carries no position;
  * a wheel notch arrives as a wheel message with no position, and as a real
    button 4/5 press on the host (a `ButtonPress` selection on the root
    window), one press per notch in the right direction;
  * a left, middle and right click each arrive as a `button` down and a
    `button` up with no position, and as a real press of *that* button
    *and its release* on the host -- a release the server never saw is a
    button left stuck down on the user's desktop, which looks like a working
    click from inside the browser, and a right click that arrived as button 1
    opens the wrong menu on the host while the browser shows nothing wrong;
  * a drag (press, move while held, release) keeps the button down on the host
    for the whole motion -- read from the server's button mask between the
    steps -- moves the pointer by the steps it carried, and comes up once at
    the end with no button left held;
  * a modifier held over a click (Shift, Ctrl) reaches the host keyboard
    before the button and is still down when the button event arrives -- read
    from the `state` mask the server puts on its own `ButtonPress` -- and is
    let go afterwards; a shifted click that arrives without the modifier is
    indistinguishable from a plain click inside the browser;
  * the host's own `cursor-position` report lands where `XQueryPointer` says
    the pointer is: a second view of the same landing point, over a different
    path (the page's socket).

`--self-test` runs the analysis on synthetic runs (no host, no browser): a good
run passes, and a lost host displacement, an absolute move while locked, a
missing rel claim, one message per move, a rel after unlock, a key the host
never held (or left down), a wheel that carried a position or lost a notch, a
click whose press or release never reached the wire, the host or came back in
the wrong order, a right or middle click the page sent as button 1 (or the
host kept down), a drag whose motion never left the page or whose button the
host dropped, or left down, or that moved the pointer without the button, and
a cursor report away from the pointer are each rejected on its own line.

Requirements: an X display or a Windows desktop for the host, headless Chrome,
and libX11 for the pointer read on X11. On CI: `xvfb-run -a python3
tools/pointerlock_probe.py ...` on Linux, or the same command without xvfb-run
on Windows (the Windows host is read with `GetCursorPos` and friends).

The host side is split behind a small input interface: `X11HostInput` asks the
X server (`XQueryPointer`, `XQueryKeymap`, a root-window `ButtonPress`
selection), and `Win32HostInput` asks Windows (`GetCursorPos`,
`GetAsyncKeyState`, a `WH_MOUSE_LL` hook). The verdict, the report and the
thresholds are the same on both, so a Windows run answers the same question an
X11 run does -- and `--host-self-check` exercises the reader alone (no core,
no Chrome) so a broken hook cannot be mistaken for a pointer lock that was
never taken.

Usage:
  python3 tools/pointerlock_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/pointerlock_probe.py --core ... --chrome /path/to/chrome
  python3 tools/pointerlock_probe.py --core ... --json /tmp/pointerlock.json
  python3 tools/pointerlock_probe.py --host-self-check
  python3 tools/pointerlock_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import ctypes
import ctypes.util
import json
import math
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

# The session plumbing (core process, CDP client, connect form, JSON report) is
# the same as the drag probe's; sharing it keeps the two probes from drifting
# apart on details like the ready-line contract or the connect flow.
from drag_probe import (  # noqa: E402
    CONNECT_JS,
    Cdp,
    Core,
    find_chrome,
    session_transport,
    wait_for,
    wait_for_carrier,
    write_summary,
)

# The lock entry is found by its accessible name, which is localized: match the
# two shipped labels rather than a DOM position, so a layout change does not
# quietly point the probe at another button. It lives in the toolbar when the
# control row is open and in the quick-actions menu otherwise, so the search
# covers menu items too -- and `aria-pressed` is kept in the answer because the
# toggle reports its state there.
FIND_LOCK_JS = """
(() => {
  const wanted = /锁定指针|Lock pointer/i;
  const visible = (el) => {
    const r = el.getBoundingClientRect();
    return r.width > 0 && r.height > 0;
  };
  const items = [...document.querySelectorAll(
    'button, [role="menuitem"], [role="menuitemradio"], [role="menuitemcheckbox"]')];
  const hit = items.find((el) => visible(el) && wanted.test(
    (el.getAttribute('aria-label') || '') + ' ' + (el.textContent || '')));
  if (!hit) {
    return { found: false,
             labels: items.filter(visible)
               .map((el) => ((el.getAttribute('aria-label') || el.textContent || '').trim()))
               .filter((label) => label.length > 0).slice(0, 40) };
  }
  const r = hit.getBoundingClientRect();
  return { found: true,
           label: (hit.getAttribute('aria-label') || hit.textContent || '').trim(),
           pressed: hit.getAttribute('aria-pressed'),
           x: r.x + r.width / 2, y: r.y + r.height / 2,
           w: r.width, h: r.height, visible: true };
})()
"""

# The entry sits in the quick-actions menu when the control row is closed. Its
# own accessible name is localized as well.
OPEN_MENU_JS = """
(() => {
  const wanted = /快捷操作|Quick actions/i;
  const visible = (el) => {
    const r = el.getBoundingClientRect();
    return r.width > 0 && r.height > 0;
  };
  const hit = [...document.querySelectorAll('button')].find((el) => visible(el) &&
    wanted.test((el.getAttribute('aria-label') || '') + ' ' + (el.textContent || '')));
  if (!hit) return { found: false };
  const r = hit.getBoundingClientRect();
  return { found: true, x: r.x + r.width / 2, y: r.y + r.height / 2,
           label: (hit.getAttribute('aria-label') || '').trim() };
})()
"""

# Records what the page put on the wire, and when the lock changed. Every
# transport the client can use is wrapped (JSON text on the socket and the data
# channel, a MOLK control packet on the WebTransport stream) because a rel step
# that never left the page is indistinguishable from one the host ignored.
PROBE_JS = """
(() => {
  const probe = window.__lockProbe = {
    rels: [], moves: [], keys: [], wheels: [], buttons: [], events: 0, locked: null,
    lockAt: null, unlockAt: null, errors: [], started: performance.now(),
    browser: { dx: 0, dy: 0, moves: 0, samples: [] },
  };
  probe.locked = document.pointerLockElement !== null;
  const note = (data) => {
    let text = null;
    if (typeof data === 'string') text = data;
    else if (data instanceof Uint8Array && data.length < 8192) {
      try { text = new TextDecoder().decode(data) } catch (e) { return }
    }
    if (text === null || text.indexOf('"input"') === -1) return;
    let message = null;
    try { message = JSON.parse(text.slice(text.indexOf('{'))) } catch (e) { return }
    if (!message || message.type !== 'input') return;
    const events = message.events || [message];
    probe.events += events.length;
    const locked = document.pointerLockElement !== null;
    let rels = 0;
    let moves = 0;
    for (const event of events) {
      if (!event) continue;
      if (event.k === 'rel') {
        rels += 1;
        probe.rels.push({ t: Date.now(), dx: event.dx, dy: event.dy, locked });
      } else if (event.k === 'move') {
        moves += 1;
        if (locked) probe.moves.push(Date.now());
      } else if (event.k === 'key') {
        probe.keys.push({ t: Date.now(), code: event.code, down: event.down !== false,
                          x: event.x !== undefined, y: event.y !== undefined, locked });
        if (locked && (event.x !== undefined || event.y !== undefined)) {
          probe.errors.push('key event carried a position');
        }
      } else if (event.k === 'wheel') {
        probe.wheels.push({ t: Date.now(), dx: event.dx, dy: event.dy,
                            x: event.x !== undefined, y: event.y !== undefined,
                            locked });
        if (locked && (event.x !== undefined || event.y !== undefined)) {
          probe.errors.push('wheel event carried a position');
        }
      } else if (event.k === 'button') {
        probe.buttons.push({ t: Date.now(), button: event.button,
                             down: event.down !== false,
                             x: event.x !== undefined, y: event.y !== undefined,
                             locked });
        if (locked && (event.x !== undefined || event.y !== undefined)) {
          probe.errors.push('button event carried a position');
        }
      }
    }
    // Positions belong to the unlocked pointer. While locked the client must
    // send steps only: an absolute move would drag the remote pointer to a
    // spot the locked page cannot even see.
    if (locked && moves > 0) probe.errors.push('absolute move while locked: ' + moves);
    if (!locked && rels > 0) probe.errors.push('rel after unlock: ' + rels);
  };
  try {
    const socketSend = WebSocket.prototype.send;
    WebSocket.prototype.send = function (data) {
      note(data);
      return socketSend.call(this, data);
    };
    if (typeof RTCDataChannel !== 'undefined') {
      const channelSend = RTCDataChannel.prototype.send;
      RTCDataChannel.prototype.send = function (data) {
        note(data);
        return channelSend.call(this, data);
      };
    }
    if (typeof WritableStreamDefaultWriter !== 'undefined') {
      const streamWrite = WritableStreamDefaultWriter.prototype.write;
      WritableStreamDefaultWriter.prototype.write = function (chunk) {
        note(chunk);
        return streamWrite.call(this, chunk);
      };
    }
  } catch (error) {
    return 'hook-failed: ' + error;
  }
  const sync = () => {
    probe.locked = document.pointerLockElement !== null;
    const now = Date.now();
    if (probe.locked) probe.lockAt = now;
    else probe.unlockAt = now;
  };
  document.addEventListener('pointerlockchange', sync);
  document.addEventListener('pointerlockerror', () => probe.errors.push('pointerlockerror'));
  // What the browser itself reported while locked. This is the client's input:
  // comparing it with the rel steps proves the queue forwards the motion it was
  // given, and comparing the dispatched motion with it separates a client that
  // loses motion from a renderer that adds some of its own (a locked pointer
  // is warped back to the window centre, which shows up as one extra move).
  const surface = document.querySelector('canvas') &&
    document.querySelector('canvas').closest('div[tabindex]');
  if (surface) {
    surface.addEventListener('pointermove', (event) => {
      if (document.pointerLockElement === null) return;
      probe.browser.dx += event.movementX;
      probe.browser.dy += event.movementY;
      probe.browser.moves += 1;
      if (probe.browser.samples.length < 60) {
        probe.browser.samples.push([event.movementX, event.movementY]);
      }
    }, true);
  }
  return 'ready';
})()
"""


class XButtonEvent(ctypes.Structure):
    """Xlib's XButtonEvent, its own fields only (XEvent is a union of these)."""

    _fields_ = [
        ("type", ctypes.c_int),
        ("serial", ctypes.c_ulong),
        ("send_event", ctypes.c_int),
        ("display", ctypes.c_void_p),
        ("window", ctypes.c_ulong),
        ("root", ctypes.c_ulong),
        ("subwindow", ctypes.c_ulong),
        ("time", ctypes.c_ulong),
        ("x", ctypes.c_int),
        ("y", ctypes.c_int),
        ("x_root", ctypes.c_int),
        ("y_root", ctypes.c_int),
        ("state", ctypes.c_uint),
        ("button", ctypes.c_uint),
        ("same_screen", ctypes.c_int),
    ]


class X11HostInput:
    """The host pointer's position, straight from the X server.

    Read with `XQueryPointer` instead of asking the host to report: the verdict
    must not be built from the same code path it is testing. On a host without
    X11 the probe says so rather than reporting an unmeasured success.

    The same connection also answers the other three questions a locked session
    raises: is a pressed key held on the host (`XQueryKeymap`), is a button
    down right now (the pointer mask `XQueryPointer` returns, which is how a
    drag is judged), and did a wheel notch arrive as a real button press (a
    `ButtonPress` selection on the root window)? All of them are the X server's
    own view, like the pointer.
    """

    # X.h: ButtonPressMask is 1 << 2, ButtonReleaseMask 1 << 3; the event types
    # are 4 and 5.
    BUTTON_PRESS_MASK = 1 << 2
    BUTTON_RELEASE_MASK = 1 << 3
    BUTTON_PRESS = 4
    BUTTON_RELEASE = 5

    backend = "x11"

    def __init__(self, display_name: str | None = None) -> None:
        library = ctypes.util.find_library("X11")
        if not library:
            raise RuntimeError(
                "libX11 is not available, so the host pointer cannot be read")
        self.x11 = ctypes.CDLL(library)
        self.x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        self.x11.XOpenDisplay.restype = ctypes.c_void_p
        name = display_name or os.environ.get("DISPLAY", "")
        self.display = self.x11.XOpenDisplay(name.encode() if name else None)
        if not self.display:
            raise RuntimeError(f"cannot open the X display {name!r} to read the pointer")
        self.x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        self.x11.XDefaultRootWindow.restype = ctypes.c_ulong
        self.root = self.x11.XDefaultRootWindow(self.display)
        self.x11.XDisplayWidth.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.x11.XDisplayWidth.restype = ctypes.c_int
        self.x11.XDisplayHeight.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.x11.XDisplayHeight.restype = ctypes.c_int
        self.width = int(self.x11.XDisplayWidth(self.display, 0))
        self.height = int(self.x11.XDisplayHeight(self.display, 0))
        self.x11.XStringToKeysym.argtypes = [ctypes.c_char_p]
        self.x11.XStringToKeysym.restype = ctypes.c_ulong
        self.x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        self.x11.XKeysymToKeycode.restype = ctypes.c_ubyte
        self.x11.XQueryKeymap.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        self.x11.XQueryKeymap.restype = ctypes.c_int
        self.x11.XSelectInput.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                                           ctypes.c_long]
        self.x11.XSelectInput.restype = ctypes.c_int
        self.x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.x11.XPending.argtypes = [ctypes.c_void_p]
        self.x11.XPending.restype = ctypes.c_int
        self.x11.XNextEvent.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        self.x11.XNextEvent.restype = ctypes.c_int
        self._event = ctypes.create_string_buffer(192)
        self._watching_buttons = False

    def _pointer_state(self) -> tuple[int, int, int]:
        """The pointer's position and button mask, in one round trip."""
        root_return = ctypes.c_ulong()
        child_return = ctypes.c_ulong()
        rx, ry, wx, wy = (ctypes.c_int() for _ in range(4))
        mask = ctypes.c_uint()
        ok = self.x11.XQueryPointer(
            self.display, self.root,
            ctypes.byref(root_return), ctypes.byref(child_return),
            ctypes.byref(rx), ctypes.byref(ry),
            ctypes.byref(wx), ctypes.byref(wy), ctypes.byref(mask))
        if not ok:
            raise RuntimeError("XQueryPointer failed: the display is gone")
        return int(rx.value), int(ry.value), int(mask.value)

    def position(self) -> tuple[int, int]:
        x, y, _ = self._pointer_state()
        return x, y

    def button_held(self, button: int = 1) -> bool:
        """Whether X currently sees @p button down, without any event.

        The press and release events say what the injector sent; this is what
        the desktop under the pointer is holding *right now*, which is the
        state a drag depends on. `XQueryPointer`'s mask carries one bit per
        button (X.h: `Button1Mask` is `1 << 8`).
        """
        if not 1 <= button <= 5:
            raise RuntimeError(f"button {button} has no state bit in X.h")
        _, _, mask = self._pointer_state()
        return bool(mask & (1 << (7 + button)))

    def keycode(self, keysym_name: str) -> int:
        """The X keycode a keysym name (`a`, `Return`) sits on."""
        symbol = self.x11.XStringToKeysym(keysym_name.encode())
        if symbol == 0:
            raise RuntimeError(f"no keysym named {keysym_name!r} on this display")
        code = int(self.x11.XKeysymToKeycode(self.display, symbol))
        if code == 0:
            raise RuntimeError(f"keysym {keysym_name!r} is not on the keymap")
        return code

    def key_held(self, keycode: int) -> bool:
        """Whether the X server currently sees @p keycode pressed.

        `XQueryKeymap` is the server's keyboard state, which is what an
        application on the host would see -- not what the injector believes it
        pressed.
        """
        keys = ctypes.create_string_buffer(32)
        if not self.x11.XQueryKeymap(self.display, keys):
            raise RuntimeError("XQueryKeymap failed: the display is gone")
        raw = keys.raw
        return bool(raw[keycode // 8] & (1 << (keycode % 8)))

    def watch_buttons(self) -> None:
        """Turns this connection into a listener for root-window buttons.

        A wheel notch is not state a query can read back -- X11 turns it into a
        press and release of button 4/5 -- so the probe selects those events on
        the root window and counts them as they arrive. Releases are selected
        too: a click whose release the server never saw leaves the button held
        down on the user's desktop, and only the server can say which happened.
        """
        self.x11.XSelectInput(self.display, self.root,
                              self.BUTTON_PRESS_MASK | self.BUTTON_RELEASE_MASK)
        self.x11.XSync(self.display, False)
        self._watching_buttons = True

    def button_events_detail(self, settle: float = 0.4) -> list[dict]:
        """Drains the buttons that arrived, with the state mask each carried.

        Each entry is `{button, down, state}`: `state` is the modifier mask
        the server put on the event, which is what the application under the
        pointer reads -- a shifted click is a click whose `ButtonPress` had
        `ShiftMask` set, not a click that also happened to send a key.
        """
        if not self._watching_buttons:
            raise RuntimeError("watch_buttons() was not called")
        events: list[dict] = []
        quiet_until = time.time() + settle
        while time.time() < quiet_until:
            drained = False
            while self.x11.XPending(self.display) > 0:
                self.x11.XNextEvent(self.display, ctypes.byref(self._event))
                event = ctypes.cast(self._event,
                                    ctypes.POINTER(XButtonEvent)).contents
                if event.type == self.BUTTON_PRESS:
                    events.append({"button": int(event.button), "down": True,
                                   "state": int(event.state)})
                elif event.type == self.BUTTON_RELEASE:
                    events.append({"button": int(event.button), "down": False,
                                   "state": int(event.state)})
                drained = True
                quiet_until = time.time() + settle
            if not drained:
                time.sleep(0.02)
        return events

    def button_events(self, settle: float = 0.4) -> list[tuple[int, bool]]:
        """Drains the presses and releases that arrived, waiting @p settle s.

        Each entry is `(button, down)`: down for `ButtonPress`, up for
        `ButtonRelease`, in the order the server delivered them.
        """
        return [(e["button"], e["down"]) for e in self.button_events_detail(settle)]

    def button_presses(self, settle: float = 0.4) -> list[int]:
        """Drains just the presses, one entry per press."""
        return [button for button, down in self.button_events(settle) if down]


# The probe's button events carry the X11 `state` mask because that is what
# `judge()` compares against: `ShiftMask` is 0x1 and `ControlMask` is 0x4 (X.h).
# Windows reports the modifiers as keys, not as a mask, so the two are sampled
# when the button event arrives and folded through this one function.
SHIFT_MASK = 0x1
CONTROL_MASK = 0x4


def windows_state_mask(shift: bool, control: bool) -> int:
    """The X11 modifier mask a Windows button event's state corresponds to."""
    return (SHIFT_MASK if shift else 0) | (CONTROL_MASK if control else 0)


class _WinPoint(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


class _WinMsg(ctypes.Structure):
    """The Win32 `MSG`, fields only.

    `GetMessageW` writes one whole `MSG` into the buffer it is given, so the
    `lPrivate` tail (Win8+) has to be present even though the loop never reads
    it -- without it the last four bytes would land past the struct.
    """

    _fields_ = [
        ("hwnd", ctypes.c_void_p),
        ("message", ctypes.c_uint),
        ("wParam", ctypes.c_size_t),
        ("lParam", ctypes.c_ssize_t),
        ("time", ctypes.c_uint),
        ("pt", _WinPoint),
        ("lPrivate", ctypes.c_uint),
    ]


class _WinMouseHookStruct(ctypes.Structure):
    """Win32 `MSLLHOOKSTRUCT`: where the mouse was and what the message carried."""

    _fields_ = [
        ("pt", _WinPoint),
        ("mouseData", ctypes.c_uint),
        ("flags", ctypes.c_uint),
        ("time", ctypes.c_uint),
        ("dwExtraInfo", ctypes.c_size_t),
    ]


class Win32HostInput:
    """The host pointer and buttons as Windows itself sees them.

    The X11 reader asks the server; the equivalent questions here are
    `GetCursorPos` (where is the pointer), `GetAsyncKeyState` (is this key or
    button down right now) and a `WH_MOUSE_LL` hook (what button messages
    arrived, and with which modifiers held). A low-level hook sees the
    `SendInput` events the host injects, which is the same property the root
    window's `ButtonPress` selection has on X11: the verdict comes from the
    platform, not from the host's own report.

    The process is made per-monitor DPI aware, the same way the core is
    (`platform/process.cpp`): `GetCursorPos`, `GetSystemMetrics` and the
    relative `SendInput` steps then all live in physical pixels, which is the
    space the host's own injector works in. An unaware probe would read a
    150 %-scaled desktop in its virtualized 96-DPI grid and compare that
    against steps the host applied in physical pixels.
    """

    backend = "win32"

    # Win32 message numbers and virtual keys this reader needs.
    WH_MOUSE_LL = 14
    WM_QUIT = 0x0012
    WM_LBUTTONDOWN = 0x0201
    WM_LBUTTONUP = 0x0202
    WM_RBUTTONDOWN = 0x0204
    WM_RBUTTONUP = 0x0205
    WM_MBUTTONDOWN = 0x0207
    WM_MBUTTONUP = 0x0208
    WM_MOUSEWHEEL = 0x020A
    WM_XBUTTONDOWN = 0x020B
    WM_XBUTTONUP = 0x020C
    XBUTTON1 = 0x0001
    XBUTTON2 = 0x0002
    WHEEL_DELTA = 120
    VK_LBUTTON = 0x01
    VK_RBUTTON = 0x02
    VK_MBUTTON = 0x04
    VK_SHIFT = 0x10
    VK_CONTROL = 0x11
    VK_LSHIFT = 0xA0
    # 0xA1 is VK_RSHIFT; the left-hand Control key is 0xA2. Reading the
    # wrong one makes `key_held("Control_L")` watch a key nobody pressed and
    # the acceptance times out after the host really held the modifier.
    VK_LCONTROL = 0xA2
    SM_CXSCREEN = 0
    SM_CYSCREEN = 1
    SPI_GETMOUSE = 0x0003
    SPI_SETMOUSE = 0x0004
    SPI_GETMOUSESPEED = 0x0070
    SPI_SETMOUSESPEED = 0x0071

    def __init__(self) -> None:
        if sys.platform != "win32":
            raise RuntimeError("Win32HostInput is only available on Windows")
        self.user32 = ctypes.WinDLL("user32", use_last_error=True)
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self.user32.GetSystemMetrics.argtypes = [ctypes.c_int]
        self.user32.GetSystemMetrics.restype = ctypes.c_int
        self.user32.GetCursorPos.argtypes = [ctypes.POINTER(_WinPoint)]
        self.user32.GetCursorPos.restype = ctypes.c_int
        self.user32.GetAsyncKeyState.argtypes = [ctypes.c_int]
        self.user32.GetAsyncKeyState.restype = ctypes.c_short
        self.user32.SystemParametersInfoW.argtypes = [
            ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p, ctypes.c_uint]
        self.user32.SystemParametersInfoW.restype = ctypes.c_int
        self.user32.SetWindowsHookExW.argtypes = [
            ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint]
        self.user32.SetWindowsHookExW.restype = ctypes.c_void_p
        self.user32.CallNextHookEx.argtypes = [
            ctypes.c_void_p, ctypes.c_int, ctypes.c_size_t, ctypes.c_ssize_t]
        self.user32.CallNextHookEx.restype = ctypes.c_ssize_t
        self.user32.UnhookWindowsHookEx.argtypes = [ctypes.c_void_p]
        self.user32.UnhookWindowsHookEx.restype = ctypes.c_int
        self.user32.GetMessageW.argtypes = [
            ctypes.POINTER(_WinMsg), ctypes.c_void_p, ctypes.c_uint, ctypes.c_uint]
        self.user32.GetMessageW.restype = ctypes.c_int
        self.user32.PeekMessageW.argtypes = [
            ctypes.POINTER(_WinMsg), ctypes.c_void_p, ctypes.c_uint, ctypes.c_uint,
            ctypes.c_uint]
        self.user32.PeekMessageW.restype = ctypes.c_int
        self.user32.TranslateMessage.argtypes = [ctypes.POINTER(_WinMsg)]
        self.user32.DispatchMessageW.argtypes = [ctypes.POINTER(_WinMsg)]
        self.user32.PostThreadMessageW.argtypes = [
            ctypes.c_uint, ctypes.c_uint, ctypes.c_size_t, ctypes.c_ssize_t]
        self.user32.PostThreadMessageW.restype = ctypes.c_int
        self._msg = _WinMsg()
        self.kernel32.GetCurrentThreadId.restype = ctypes.c_uint
        # Before the first size read: awareness applies to the calls made
        # after it, and GetSystemMetrics is one of them.
        self._set_dpi_aware()
        self.width = int(self.user32.GetSystemMetrics(self.SM_CXSCREEN))
        self.height = int(self.user32.GetSystemMetrics(self.SM_CYSCREEN))
        if self.width <= 0 or self.height <= 0:
            raise RuntimeError(
                f"GetSystemMetrics returned {self.width}x{self.height}: no desktop to read")
        # `WINFUNCTYPE` only exists on Windows, and the class body runs on
        # import, which is also why it is built here rather than at class scope.
        self._hook_proc_type = ctypes.WINFUNCTYPE(
            ctypes.c_ssize_t, ctypes.c_int, ctypes.c_size_t, ctypes.c_ssize_t)
        self._hook_proc = self._hook_proc_type(self._on_hook)
        self._events: list[dict] = []
        self._events_lock = threading.Lock()
        self._hook: int | None = None
        self._thread: threading.Thread | None = None
        self._thread_id = 0
        self._ready = threading.Event()
        self._hook_error: str | None = None
        # The pointer curve is saved when it is flattened and restored by
        # close(); None means it was never touched.
        self._saved_mouse: tuple[int, int, int] | None = None
        self._saved_speed: int | None = None

    def flatten_pointer_curve(self) -> None:
        """Turns off "Enhance pointer precision" and pins the speed while held.

        `SendInput`'s relative motion goes through the same pointer curve a
        physical mouse does, which is the right behaviour for a remote pointer
        (`windows_input.cpp` says so) but makes the rel -> pixel relation
        nonlinear: the verdict compares the pointer's displacement with the
        sum of the steps, and that comparison only holds on the raw mapping.
        Windows is put on the linear mapping for the run and `close()` puts the
        user's settings back; a runner whose registry refuses the write keeps
        the curve it had and says so, because the numbers that follow are then
        only valid at that curve.
        """
        curve = (ctypes.c_int * 3)()
        speed = ctypes.c_int()
        if not self.user32.SystemParametersInfoW(self.SPI_GETMOUSE, 0,
                                                 ctypes.byref(curve), 0):
            print("warning: could not read the pointer curve; the run keeps "
                  "the runner's acceleration setting", file=sys.stderr)
            return
        if not self.user32.SystemParametersInfoW(self.SPI_GETMOUSESPEED, 0,
                                                 ctypes.byref(speed), 0):
            print("warning: could not read the pointer speed; the run keeps "
                  "the runner's setting", file=sys.stderr)
            return
        saved_mouse = (int(curve[0]), int(curve[1]), int(curve[2]))
        saved_speed = int(speed.value)
        flat = (ctypes.c_int * 3)(0, 0, 0)
        ok = self.user32.SystemParametersInfoW(self.SPI_SETMOUSE, 0,
                                               ctypes.byref(flat), 0)
        ok = ok and self.user32.SystemParametersInfoW(
            self.SPI_SETMOUSESPEED, 0, ctypes.c_void_p(10), 0)
        if not ok:
            print("warning: could not flatten the pointer curve; the run keeps "
                  "the runner's acceleration setting", file=sys.stderr)
            # Restore whichever half did land, so a partial write is not left
            # behind.
            self._saved_mouse, self._saved_speed = saved_mouse, saved_speed
            self.restore_pointer_curve()
            return
        self._saved_mouse = saved_mouse
        self._saved_speed = saved_speed

    def restore_pointer_curve(self) -> None:
        if self._saved_mouse is None:
            return
        curve = (ctypes.c_int * 3)(*self._saved_mouse)
        self.user32.SystemParametersInfoW(self.SPI_SETMOUSE, 0,
                                          ctypes.byref(curve), 0)
        if self._saved_speed is not None:
            self.user32.SystemParametersInfoW(
                self.SPI_SETMOUSESPEED, 0, ctypes.c_void_p(self._saved_speed), 0)
        self._saved_mouse = None
        self._saved_speed = None

    def position(self) -> tuple[int, int]:
        point = _WinPoint()
        if not self.user32.GetCursorPos(ctypes.byref(point)):
            raise RuntimeError("GetCursorPos failed: there is no desktop to read")
        return int(point.x), int(point.y)

    @staticmethod
    def _set_dpi_aware() -> None:
        """Per-monitor DPI awareness, resolved newest API first.

        The calls live in user32/shcore and are missing on old Windows, so each
        step is a `GetProcAddress` and a silent fall-through, exactly the order
        `platform/process.cpp` uses: per-monitor v2, then per-monitor, then the
        Windows 7 system-DPI API. A failure here is not fatal -- an unaware
        process still reads a consistent (if virtualized) desktop -- but the
        numbers would then be in a different space than the core's, so it is
        reported.
        """
        try:
            user32 = ctypes.WinDLL("user32")
            attempt = getattr(user32, "SetProcessDpiAwarenessContext", None)
            if attempt is not None:
                attempt.argtypes = [ctypes.c_void_p]
                # DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is -4.
                if attempt(ctypes.c_void_p(-4)):
                    return
            shcore = ctypes.WinDLL("shcore")
            attempt = getattr(shcore, "SetProcessDpiAwareness", None)
            if attempt is not None:
                attempt.argtypes = [ctypes.c_int]
                # PROCESS_PER_MONITOR_DPI_AWARE = 2.
                if attempt(2) == 0:
                    return
            attempt = getattr(user32, "SetProcessDPIAware", None)
            if attempt is not None:
                attempt()
        except OSError:
            pass

    def keycode(self, name: str) -> int:
        """The virtual-key code `name` names.

        The probe only asks for a letter and the two modifiers. A letter is its
        ASCII capital (`VK_A` is `0x41`), and the modifiers are the left-hand
        keys -- the probe presses those so the state it reads back belongs to
        the side it asked for. Anything else is named in the error rather than
        silently becoming `0`, which would read as "no key".
        """
        if len(name) == 1 and name.isascii() and name.isalnum():
            return ord(name.upper())
        table = {"Shift_L": self.VK_LSHIFT, "Control_L": self.VK_LCONTROL}
        if name in table:
            return table[name]
        raise RuntimeError(
            f"no virtual-key mapping for {name!r} in this probe (only letters, "
            "Shift_L and Control_L are used)")

    def key_held(self, vk: int) -> bool:
        """Whether Windows currently sees virtual key @p vk down.

        `GetAsyncKeyState` reads the live keyboard state of the session, which
        is what an application on the host would see -- not what the injector
        believes it pressed.
        """
        return bool(self.user32.GetAsyncKeyState(int(vk)) & 0x8000)

    def button_held(self, button: int = 1) -> bool:
        """Whether Windows currently sees @p button down, without any event.

        `GetAsyncKeyState` is the live state, which is what a drag depends on.
        Only the three buttons the hook can report as held have a virtual key;
        the side buttons have no such state and are refused the way the X11
        reader refuses a button with no state bit.
        """
        virtual_keys = {1: self.VK_LBUTTON, 2: self.VK_MBUTTON, 3: self.VK_RBUTTON}
        if button not in virtual_keys:
            raise RuntimeError(
                f"button {button} has no virtual-key state on Windows")
        return self.key_held(virtual_keys[button])

    def _state_mask_now(self) -> int:
        """The modifiers held at this instant, as the X11 `state` mask.

        Sampled inside the hook callback: a modifier is carried on the click
        only if it is down when the button message arrives, which is the
        property the X11 `ButtonPress` state shows directly.
        """
        return windows_state_mask(
            bool(self.user32.GetAsyncKeyState(self.VK_SHIFT) & 0x8000),
            bool(self.user32.GetAsyncKeyState(self.VK_CONTROL) & 0x8000))

    def _record(self, message: int, mouse_data: int) -> None:
        """Turns one low-level mouse message into `{button, down, state}`.

        `state` is sampled when the message is classified, not when the list is
        drained: by then the modifier may already have been let go.
        """
        message = int(message)
        down = message in (self.WM_LBUTTONDOWN, self.WM_RBUTTONDOWN,
                           self.WM_MBUTTONDOWN, self.WM_XBUTTONDOWN)
        if message in (self.WM_LBUTTONDOWN, self.WM_LBUTTONUP):
            button = 1
        elif message in (self.WM_MBUTTONDOWN, self.WM_MBUTTONUP):
            button = 2
        elif message in (self.WM_RBUTTONDOWN, self.WM_RBUTTONUP):
            button = 3
        elif message in (self.WM_XBUTTONDOWN, self.WM_XBUTTONUP):
            # MSLLHOOKSTRUCT.mouseData carries XBUTTON1/XBUTTON2 in its high
            # word; the protocol numbers those 4 (back) and 5 (forward).
            which = (int(mouse_data) >> 16) & 0xFFFF
            button = 4 if which == self.XBUTTON1 else 5
        elif message == self.WM_MOUSEWHEEL:
            # A wheel notch is not a state anything can read back, so it is
            # synthesised into the X11 shape: one press of button 4 for a
            # forward notch, button 5 for a backward one. One notch is one
            # press, which is what `judge()` expects on both hosts.
            # `MSLLHOOKSTRUCT.mouseData` keeps the signed delta in its high
            # word (the low word is unused for a wheel message), and a positive
            # rotation is the one X11 turns into Button4 (scroll up), so the
            # sign maps straight across.
            delta = ctypes.c_short((int(mouse_data) >> 16) & 0xFFFF).value
            notches = int(round(abs(delta) / float(self.WHEEL_DELTA)))
            if notches <= 0:
                return
            button = 4 if delta > 0 else 5
            state = self._state_mask_now()
            with self._events_lock:
                self._events.extend({"button": button, "down": True, "state": state}
                                    for _ in range(notches))
            return
        else:
            # WM_MOUSEMOVE and the horizontal wheel: the verdict reads neither
            # (it compares positions with GetCursorPos, and the probe never
            # scrolls sideways), so they cost no state sampling.
            return
        state = self._state_mask_now()
        with self._events_lock:
            self._events.append({"button": button, "down": down, "state": state})

    def _on_hook(self, ncode: int, wparam: int, lparam: int) -> int:
        if ncode >= 0:
            try:
                info = ctypes.cast(
                    lparam, ctypes.POINTER(_WinMouseHookStruct)).contents
                self._record(int(wparam), int(info.mouseData))
            except Exception:  # noqa: BLE001 - a hook must never throw
                # A raising callback gets the hook removed by the system, and
                # then every later event is silently missing; the probe would
                # read that as a host that never saw the click.
                pass
        return self.user32.CallNextHookEx(None, ncode, wparam, lparam)

    def _pump(self) -> None:
        """Installs the hook and runs the message loop that feeds it."""
        self._thread_id = int(self.kernel32.GetCurrentThreadId())
        # A thread's message queue is created on first use, and
        # PostThreadMessageW (the shutdown below) fails against a thread that
        # has none. Peeking once creates the queue before anything can post
        # to it.
        self.user32.PeekMessageW(ctypes.byref(self._msg), None, 0, 0, 0)
        hook = self.user32.SetWindowsHookExW(
            self.WH_MOUSE_LL, self._hook_proc, None, 0)
        if not hook:
            code = ctypes.get_last_error()
            self._hook_error = (
                f"SetWindowsHookExW(WH_MOUSE_LL) failed: {ctypes.FormatError(code)}")
            self._ready.set()
            return
        self._hook = hook
        self._ready.set()
        try:
            while True:
                result = self.user32.GetMessageW(ctypes.byref(self._msg), None, 0, 0)
                if result <= 0:
                    break
                self.user32.TranslateMessage(ctypes.byref(self._msg))
                self.user32.DispatchMessageW(ctypes.byref(self._msg))
        finally:
            self.user32.UnhookWindowsHookEx(hook)
            self._hook = None

    def watch_buttons(self) -> None:
        """Starts recording button messages, installing the hook once.

        The hook must live on a thread that pumps messages, so it gets its own
        thread here. Calling this again only opens a new recording window --
        re-installing would duplicate every event and a duplicated press reads
        as a second click.
        """
        with self._events_lock:
            self._events.clear()
        if self._hook is not None:
            return
        self._hook_error = None
        self._ready.clear()
        self._thread = threading.Thread(target=self._pump, name="win32-mouse-hook",
                                        daemon=True)
        self._thread.start()
        if not self._ready.wait(5.0) or self._hook_error:
            self._thread = None
            raise RuntimeError(self._hook_error or
                               "the mouse hook thread did not start")

    def button_events_detail(self, settle: float = 0.4) -> list[dict]:
        """Returns the buttons that arrived, with the state mask each carried.

        Each entry is `{button, down, state}`, the same shape the X11 reader
        returns; waiting `settle` seconds with no new event lets one call cover
        an event the host has not injected yet.
        """
        if self._thread is None:
            raise RuntimeError("watch_buttons() was not called")
        quiet_until = time.time() + settle
        seen = 0
        while time.time() < quiet_until:
            with self._events_lock:
                count = len(self._events)
            if count != seen:
                seen = count
                quiet_until = time.time() + settle
            else:
                time.sleep(0.02)
        with self._events_lock:
            events = list(self._events)
            self._events.clear()
        return events

    def button_events(self, settle: float = 0.4) -> list[tuple[int, bool]]:
        """Drains the presses and releases that arrived, waiting @p settle s."""
        return [(e["button"], e["down"]) for e in self.button_events_detail(settle)]

    def button_presses(self, settle: float = 0.4) -> list[int]:
        """Drains just the presses, one entry per press."""
        return [button for button, down in self.button_events(settle) if down]

    def close(self) -> None:
        """Ends the hook thread and restores the pointer settings.

        A short run must not leave a hook installed or the desktop's pointer
        curve flattened.
        """
        if self._thread is not None:
            if self._thread_id:
                self.user32.PostThreadMessageW(self._thread_id, self.WM_QUIT, 0, 0)
            self._thread.join(2.0)
            self._thread = None
        self.restore_pointer_curve()


# The interface is the four questions `run()` asks of the host; the two
# implementations answer them from their platform. The alias keeps the old
# name working for anything that imported it.
HostCursor = X11HostInput


def open_host_input() -> "X11HostInput | Win32HostInput":
    """The host reader for this platform, labelled with the platform's name."""
    if sys.platform == "win32":
        return Win32HostInput()
    return X11HostInput()


def _median(values: list[float]) -> float:
    ordered = sorted(values)
    if not ordered:
        return 0.0
    middle = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle - 1] + ordered[middle]) / 2.0


def motion_totals(events: list[dict]) -> tuple[float, float]:
    """Sums the steps of a message list, in whatever units they carry."""
    dx = sum(float(e.get("dx") or 0.0) for e in events)
    dy = sum(float(e.get("dy") or 0.0) for e in events)
    return dx, dy


def normalised(dispatched: list[tuple[int, int]],
               rect: tuple[float, float]) -> tuple[float, float]:
    """The dispatched pixel motion as the fraction of the picture it covered.

    This is the unit the client writes and the host reads (`1.0` is a full
    width or height), so it is the one number both sides of the run can be
    compared on, whatever the window size or the display scale is.
    """
    width = rect[0] if rect[0] > 0 else 1.0
    height = rect[1] if rect[1] > 0 else 1.0
    dx = sum(float(d[0]) for d in dispatched) / width
    dy = sum(float(d[1]) for d in dispatched) / height
    return dx, dy


# The largest step one message may carry, in the host's input units. The host
# clamps the sum of a step and its carried rest to this (`display_rect.h`).
MAX_RELATIVE_UNITS = 4096.0


def rounded_pixels(rels: list[dict], host_size: tuple[int, int]) -> tuple[float, float]:
    """What the host pointer should travel, carrying the rest like the host.

    `relative_carry` (input/display_rect.h) multiplies each step by the display
    size, adds whatever the previous steps did not turn into a pixel, and
    `lround`s the sum. Predicting that here is what lets the verdict hold the
    host to two pixels instead of excusing half a pixel per message -- and it
    is the whole point of a run whose picture is drawn larger than the host
    display: one renderer pixel is then a fraction of a host pixel, and a host
    that rounded each message on its own would leave the pointer exactly where
    it was while the page moved a whole sweep.
    """
    def lround(value: float) -> int:
        return int(math.floor(value + 0.5)) if value >= 0 else int(math.ceil(value - 0.5))

    rest_x = rest_y = 0.0
    dx = dy = 0
    for r in rels:
        want_x = max(-MAX_RELATIVE_UNITS, min(MAX_RELATIVE_UNITS,
                                              float(r.get("dx") or 0.0) * host_size[0] + rest_x))
        want_y = max(-MAX_RELATIVE_UNITS, min(MAX_RELATIVE_UNITS,
                                              float(r.get("dy") or 0.0) * host_size[1] + rest_y))
        step_x = lround(want_x)
        step_y = lround(want_y)
        dx += step_x
        dy += step_y
        rest_x = want_x - step_x
        rest_y = want_y - step_y
    return float(dx), float(dy)


def judge(*, dispatched: list[tuple[int, int]], rect: tuple[float, float],
          host_size: tuple[int, int], rels: list[dict],
          browser: dict | None = None,
          moves_while_locked: int,
          host_before: tuple[int, int], host_after: tuple[int, int],
          locked: bool, page_errors: list[str], page_events: int,
          burst: dict | None = None, session: dict | None = None,
          inputs: dict | None = None, cursor: dict | None = None,
          click: dict | None = None, clicks: list[dict] | None = None,
          drag: dict | None = None,
          modifier_clicks: list[dict] | None = None,
          lock_move: dict | None = None,
          norm_tolerance: float = 2e-4, pixel_tolerance: float = 2.0) -> dict:
    """The whole run as numbers plus the problems that make it a failure.

    The motion is compared in the unit the client writes and the host reads:
    the fraction of the picture (`1.0` is a full width or height). Three
    totals meet here:

      dispatched  what the probe asked the browser for;
      browser     what the locked renderer reported as movementX/Y -- the
                  client's actual input, and the number the queue is supposed
                  to forward;
      rel         what the client sent the host.

    A locked pointer is warped back to the window centre by the renderer, which
    can add a move of its own, so `dispatched` is reported but not judged: the
    client answers for `browser` -> `rel`, and the host answers for `rel` ->
    pixels. Tolerance in normalized units follows the five decimals kept on the
    wire (a 36-message run cannot drift past 1.8e-4); in pixels the injector
    rounds each message, so one pixel per message is arithmetic, not error.
    """
    want_dx, want_dy = normalised(dispatched, rect)
    got_dx, got_dy = motion_totals(rels)
    raw_dx = float((browser or {}).get("dx") or 0.0)
    raw_dy = float((browser or {}).get("dy") or 0.0)
    if raw_dx == 0.0 and raw_dy == 0.0:
        # A page that reported no movement while locked cannot be judged on
        # forwarding; the dispatched totals are the only thing left, and the
        # run says so instead of pretending the two agree.
        raw_dx = want_dx * (rect[0] or 1.0)
        raw_dy = want_dy * (rect[1] or 1.0)
        reported = "dispatched"
    else:
        reported = "browser"
    claim_dx = raw_dx / (rect[0] or 1.0)
    claim_dy = raw_dy / (rect[1] or 1.0)
    expected_px = rounded_pixels(rels, host_size)
    measured_px = (float(host_after[0] - host_before[0]),
                   float(host_after[1] - host_before[1]))
    problems: list[str] = []

    if not locked:
        problems.append("the page never took the pointer lock")
    if not rels:
        problems.append("the locked page sent no rel motion at all")
    if moves_while_locked:
        problems.append(
            f"the locked page sent {moves_while_locked} absolute moves; "
            "a locked client must send steps only")
    if lock_move is not None:
        # Entering a lock must not move the remote pointer: the renderer
        # reports the distance it warped the pointer to the locked element's
        # centre as the first movement after the lock, and a page that forwards
        # it jumps the host pointer before the user has moved anything.
        moved = lock_move.get("moved") or [0, 0]
        if int(moved[0]) != 0 or int(moved[1]) != 0:
            problems.append(
                "taking the pointer lock moved the host pointer %+d/%+d px "
                "(%s -> %s): the renderer's lock warp was forwarded"
                % (int(moved[0]), int(moved[1]),
                   tuple(lock_move.get("before") or ()),
                   tuple(lock_move.get("after") or ())))
    for error in page_errors:
        if error not in ("pointerlockerror",) or locked:
            problems.append(f"page reported {error}")

    if rels and (abs(got_dx - claim_dx) > norm_tolerance or
                 abs(got_dy - claim_dy) > norm_tolerance):
        problems.append(
            "the page sent %.5f/%.5f of the picture for the %.5f/%.5f the "
            "%s reported" % (got_dx, got_dy, claim_dx, claim_dy, reported))
    if rels:
        # The host rounds the sum of each step and its carried rest to whole
        # pixels, and the expected displacement above applies exactly that;
        # what is left is the X pointer's own pixel grid, so two pixels is the
        # bar.
        slack = max(pixel_tolerance, 2.0)
        at_edge = (host_after[0] <= 0 or host_after[1] <= 0 or
                   host_after[0] >= host_size[0] - 1 or host_after[1] >= host_size[1] - 1)
        if at_edge:
            # A clamped pointer reports a smaller displacement than the motion
            # asked for, which reads exactly like a host that lost steps. Say
            # which it was instead of blaming the host for the display size.
            problems.append(
                "the host pointer reached the display edge at %s, so the "
                "displacement was clamped and cannot be judged"
                % (tuple(host_after),))
        elif (abs(measured_px[0] - expected_px[0]) > slack or
                abs(measured_px[1] - expected_px[1]) > slack):
            problems.append(
                "the host pointer moved %.0f/%.0f px for a claimed %.0f/%.0f px"
                % (measured_px[0], measured_px[1], expected_px[0], expected_px[1]))
    if burst is not None:
        if burst["events"] < 2:
            problems.append(
                f"the burst dispatched {burst['events']} moves; nothing to coalesce")
        elif burst["messages"] >= burst["events"]:
            problems.append(
                "the burst produced one message per move (%d of %d): the "
                "per-frame queue is not merging" % (burst["messages"], burst["events"]))
    if session is not None:
        if session.get("opens") != 1 or session.get("closes") != 0:
            problems.append(
                "session opened %sx / closed %sx during the run"
                % (session.get("opens"), session.get("closes")))
    # Keys and wheel share the locked session with the motion, so they answer
    # the two questions the motion cannot: a locked page still has a keyboard,
    # and scrolling must not smuggle a position past the lock.
    if inputs is not None:
        key = inputs.get("key") or {}
        wire = key.get("wire") or []
        downs = sum(1 for k in wire if k.get("down"))
        ups = sum(1 for k in wire if not k.get("down"))
        if downs < 1 or ups < 1:
            problems.append(
                "%s was pressed while locked but the page sent %d down / %d up"
                % (key.get("code") or "a key", downs, ups))
        if any(k.get("position") for k in wire):
            problems.append("a key event carried a position while locked")
        if not key.get("held"):
            problems.append(
                "the host never held %s: the press did not reach the host keyboard"
                % (key.get("code") or "the key"))
        elif not key.get("released"):
            problems.append(
                "the host still holds %s after the release" % (key.get("code") or "the key"))
        wheel = inputs.get("wheel") or {}
        notches = int(wheel.get("notches") or 0)
        wheel_wire = wheel.get("wire") or []
        if notches and not wheel_wire:
            problems.append(
                "the locked page sent no wheel event for %d notch(es)" % notches)
        if any(w.get("position") for w in wheel_wire):
            problems.append("a wheel event carried a position while locked")
        presses = wheel.get("presses") or []
        if notches:
            if len(presses) != notches:
                problems.append(
                    "the host saw %d wheel button press(es) for %d notch(es)"
                    % (len(presses), notches))
            elif wheel.get("buttons") and presses[0] not in wheel["buttons"]:
                problems.append(
                    "the host wheel arrived as button %d, not %s"
                    % (presses[0], wheel["buttons"]))
    # A click is two claims the browser cannot check for the user: the press
    # reached the host, and so did the release. A release the server never saw
    # leaves a button held down on the desktop -- the session then drags
    # whatever window happens to be under the pointer.
    #
    # The lock covers every button, not just the left one: the right button is
    # how a remote context menu opens and the middle button is how a remote
    # window pastes or opens a link, so each is judged on its own number. A
    # page that sent everything as button 1 would look fine to a left-only
    # criterion and put the wrong gesture on the host desktop.
    click_runs = ([click] if click else []) + list(clicks or [])
    for entry in click_runs:
        button = int(entry.get("button") or 1)
        click_wire = entry.get("wire") or []
        downs = [w for w in click_wire if w.get("down")]
        ups = [w for w in click_wire if not w.get("down")]
        if not downs or not ups:
            problems.append(
                "a locked button %d click reached the wire as %d down / %d up"
                % (button, len(downs), len(ups)))
        elif int(downs[0].get("button") or 0) != button:
            problems.append(
                "the locked page sent button %d for a button %d click"
                % (int(downs[0].get("button") or 0), button))
        if any(w.get("position") for w in click_wire):
            problems.append(
                "a button %d event carried a position while locked" % button)
        host_events = [(int(b), bool(down)) for b, down in (entry.get("host") or [])]
        saw_down = [i for i, (b, down) in enumerate(host_events) if down and b == button]
        saw_up = [i for i, (b, down) in enumerate(host_events) if not down and b == button]
        if not saw_down:
            problems.append("the host never saw button %d pressed" % button)
        elif not saw_up:
            problems.append(
                "the host still holds button %d after the release: the click "
                "left the button down" % button)
        elif saw_up[0] < saw_down[0]:
            problems.append(
                "the host saw button %d released before it was pressed" % button)
    if clicks is not None:
        # The three buttons a locked session uses are a set: a run that judged
        # only the left one would pass while the right and middle clicks never
        # left the page.
        judged = {int(entry.get("button") or 0) for entry in clicks}
        missing = [b for b in (1, 2, 3) if b not in judged]
        if missing:
            problems.append("no locked click was judged for button(s) %s" % missing)
    # A drag is the click plus the part a click cannot see: the button has to
    # stay down on the host while motion flows through the lock, and come up
    # once at the end. A press and a release on the wire are not enough -- what
    # the desktop does is hold the button, so the probe reads the server's own
    # mask between the steps and its events afterwards.
    if drag is not None:
        button = int(drag.get("button") or 1)
        drag_wire = drag.get("wire") or []
        downs = [w for w in drag_wire if w.get("down")]
        ups = [w for w in drag_wire if not w.get("down")]
        if len(downs) != 1 or len(ups) != 1:
            problems.append(
                "a locked drag reached the wire as %d down / %d up"
                % (len(downs), len(ups)))
        elif int(downs[0].get("button") or 0) != button:
            problems.append(
                "the locked page sent button %d for a button %d drag"
                % (int(downs[0].get("button") or 0), button))
        if any(w.get("position") for w in drag_wire):
            problems.append("a drag button event carried a position while locked")
        steps = drag.get("rels") or []
        if not steps:
            problems.append(
                "the locked page sent no rel step between the drag's press and "
                "its release: the desktop never saw the drag")
        elif downs and ups and all(w.get("at") is not None for w in downs + ups):
            first = float(downs[0]["at"])
            last = float(ups[0]["at"])
            between = [s for s in steps if first <= float(s.get("at") or 0) <= last]
            if not between:
                problems.append(
                    "the drag's %d rel step(s) fell outside its press and "
                    "release: the motion never left the page while the button "
                    "was down" % len(steps))
        host_events = [(int(b), bool(down)) for b, down in (drag.get("host") or [])]
        if not any(down and b == button for b, down in host_events):
            problems.append(
                "the host never saw button %d pressed for the drag" % button)
        if not drag.get("held_after_press"):
            problems.append(
                "the host did not hold button %d after the drag's press" % button)
        elif steps and not drag.get("held_after_motion"):
            problems.append(
                "the host dropped button %d while the drag moved: the desktop "
                "saw a click, not a drag" % button)
        if drag.get("held_after_release"):
            problems.append(
                "the host still holds button %d after the drag: the release "
                "did not reach the desktop" % button)
        if steps:
            drag_px = rounded_pixels(steps, host_size)
            moved = drag.get("moved") or [0, 0]
            slack = max(pixel_tolerance, 2.0)
            if (abs(float(moved[0]) - drag_px[0]) > slack or
                    abs(float(moved[1]) - drag_px[1]) > slack):
                problems.append(
                    "the drag moved the host pointer %.0f/%.0f px for a claimed "
                    "%.0f/%.0f px" % (float(moved[0]), float(moved[1]),
                                      drag_px[0], drag_px[1]))

    # A modifier click asks the question the plain click cannot: the button
    # message carries no flags, so a shifted click is only shifted on the host
    # if the key reached the host keyboard *before* the button and was still
    # down when it arrived. The server puts that state in the button event
    # itself, which is what the application under the pointer reads -- a
    # missing bit is a range selection that collapsed into a plain click, and
    # the page cannot tell the difference.
    for entry in modifier_clicks or []:
        code = entry.get("code") or "a modifier"
        keysym = entry.get("keysym") or code
        mask = int(entry.get("mask") or 0)
        wire = entry.get("wire") or []
        downs = sum(1 for w in wire if w.get("down"))
        ups = sum(1 for w in wire if not w.get("down"))
        if downs < 1 or ups < 1:
            problems.append(
                "%s was held over a click but the page sent %d down / %d up"
                % (code, downs, ups))
        if any(w.get("position") for w in wire):
            problems.append(
                "the %s key event carried a position while locked" % code)
        if not entry.get("held"):
            problems.append(
                "the host never held %s before the click: the modifier did not "
                "reach the host keyboard" % keysym)
        elif not entry.get("released"):
            problems.append(
                "the host still holds %s after the click: the next click on the "
                "desktop would land shifted" % keysym)
        host = [(int(b), bool(down)) for b, down in (entry.get("host") or [])]
        if not any(down and b == 1 for b, down in host):
            problems.append(
                "the %s click never reached the host" % code)
        elif not any(not down and b == 1 for b, down in host):
            problems.append(
                "the %s click left button 1 down on the host" % code)
        press_state = entry.get("press_state")
        if entry.get("state_known") and press_state is not None and mask:
            if not (int(press_state) & mask):
                problems.append(
                    "the click reached the host without %s in the button "
                    "event's state: the desktop saw a plain click" % keysym)

    if cursor is not None:
        report = cursor.get("report")
        if not report:
            problems.append(
                "the host sent no cursor-position while the pointer was locked")
        else:
            dx = float(report["x"]) - float(host_after[0])
            dy = float(report["y"]) - float(host_after[1])
            slack = float(cursor.get("tolerance") or 2.0)
            if abs(dx) > slack or abs(dy) > slack:
                problems.append(
                    "the host's cursor-position landed at (%d,%d) but its pointer "
                    "is at (%d,%d)" % (int(report["x"]), int(report["y"]),
                                       int(host_after[0]), int(host_after[1])))

    return {
        "verdict": "fail" if problems else "pass",
        "problems": problems,
        "locked": locked,
        "dispatched": {"events": len(dispatched),
                       "dx": round(float(sum(d[0] for d in dispatched)), 1),
                       "dy": round(float(sum(d[1] for d in dispatched)), 1)},
        "page": {"events": int(page_events), "messages": len(rels),
                 "rel_dx": round(got_dx, 5), "rel_dy": round(got_dy, 5),
                 "claim_dx": round(claim_dx, 5), "claim_dy": round(claim_dy, 5),
                 "claim_from": reported,
                 "browser_moves": int((browser or {}).get("moves") or 0),
                 "answered_at_ms": round(_median([float(r.get("t") or 0) for r in rels]), 1)
                 if rels else 0.0},
        "host": {"size": list(host_size), "before": list(host_before),
                 "after": list(host_after),
                 "moved": [round(measured_px[0], 1), round(measured_px[1], 1)],
                 "expected": [round(expected_px[0], 1), round(expected_px[1], 1)]},
        "burst": burst,
        "session": session,
        "inputs": inputs,
        "click": click,
        "clicks": clicks,
        "drag": drag,
        "modifier_clicks": modifier_clicks or [],
        "lock_move": lock_move,
        "cursor": cursor,
    }


def report_lines(result: dict) -> list[str]:
    """The run as a few lines a human reads once, in the order it happened."""
    host = result["host"]
    page = result["page"]
    lines = [
        "  lock   %s" % ("held" if result["locked"] else "NOT held"),
        "  page   %d rel messages for %d browser moves (%d wire events); "
        "rel %+.5f/%+.5f of the picture for the %+.5f/%+.5f the %s reported"
        % (page["messages"], page["browser_moves"], page["events"],
           page["rel_dx"], page["rel_dy"], page["claim_dx"], page["claim_dy"],
           page["claim_from"]),
        "  host   pointer %s -> %s, moved %+.0f/%+.0f px for %+.0f/%+.0f expected"
        % (tuple(host["before"]), tuple(host["after"]),
           host["moved"][0], host["moved"][1],
           host["expected"][0], host["expected"][1]),
    ]
    if result.get("lock_move"):
        lm = result["lock_move"]
        lines.append(
            "  lock   host pointer %s -> %s while the lock was taken, "
            "moved %+d/%+d px (the renderer reported a %+.0f/%+.0f px warp)"
            % (tuple(lm["before"]), tuple(lm["after"]),
               int(lm["moved"][0]), int(lm["moved"][1]),
               float((lm.get("warp") or [0, 0])[0]),
               float((lm.get("warp") or [0, 0])[1])))
    if result.get("burst"):
        burst = result["burst"]
        lines.append("  burst  %d moves in one frame window -> %d messages"
                     % (burst["events"], burst["messages"]))
    inputs = result.get("inputs") or {}
    key = inputs.get("key") or {}
    if key:
        held = "held" if key.get("held") else "NOT held"
        released = "released" if key.get("released") else "still down"
        lines.append(
            "  keys   %s on the wire (%s) -> host %s then %s; %s carried a position"
            % (key.get("code") or "?", "no position" if not key.get("position")
               else "WITH a position", held, released,
               "none" if not key.get("position") else "some"))
    wheel = inputs.get("wheel") or {}
    if wheel:
        lines.append(
            "  wheel  %d notch(es) -> %d wheel message(s) with no position, "
            "host buttons %s"
            % (int(wheel.get("notches") or 0), len(wheel.get("wire") or []),
               wheel.get("presses") or []))
    click_entries = ([result["click"]] if result.get("click") else
                     []) + list(result.get("clicks") or [])
    for entry in click_entries:
        wire = entry.get("wire") or []
        host = entry.get("host") or []
        downs = sum(1 for w in wire if w.get("down"))
        ups = sum(1 for w in wire if not w.get("down"))
        positions = [w for w in wire if w.get("position")]
        host_text = ", ".join(
            "button %d %s" % (int(b), "down" if down else "up") for b, down in host)
        lines.append(
            "  click  %s (button %d) -> %d down / %d up on the wire (%s position); "
            "host saw %s"
            % (entry.get("name") or "button %d" % int(entry.get("button") or 1),
               int(entry.get("button") or 1), downs, ups,
               "WITH a" if positions else "no", host_text or "nothing"))
    drag = result.get("drag") or {}
    if drag:
        wire = drag.get("wire") or []
        host = drag.get("host") or []
        downs = sum(1 for w in wire if w.get("down"))
        ups = sum(1 for w in wire if not w.get("down"))
        host_text = ", ".join(
            "button %d %s" % (int(b), "down" if down else "up") for b, down in host)
        lines.append(
            "  drag   button %d -> %d down / %d up on the wire around %d rel "
            "step(s), moved %+.0f/%+.0f px; host saw %s; held mid-drag %s, "
            "released %s"
            % (int(drag.get("button") or 1), downs, ups,
               len(drag.get("rels") or []),
               float((drag.get("moved") or [0, 0])[0]),
               float((drag.get("moved") or [0, 0])[1]),
               host_text or "nothing",
               "yes" if drag.get("held_after_press") and drag.get("held_after_motion")
               else "no",
               "yes" if not drag.get("held_after_release") else "no"))
    for entry in result.get("modifier_clicks") or []:
        mask = int(entry.get("mask") or 0)
        state = entry.get("press_state")
        carried = ("yes" if state is not None and (int(state) & mask) else "no")
        lines.append(
            "  mod    %s on the wire -> host %s %s; the button 1 press carried "
            "the modifier: %s"
            % (entry.get("code") or "?",
               entry.get("keysym") or "?",
               "held then released" if entry.get("held") and entry.get("released")
               else ("held, NOT released" if entry.get("held")
                     else "never held"),
               carried))
    cursor = result.get("cursor") or {}
    if cursor and cursor.get("report"):
        report = cursor["report"]
        lines.append("  cursor host reported (%d,%d) as the pointer's landing point"
                     % (int(report["x"]), int(report["y"])))
    for problem in result["problems"]:
        lines.append("  FAIL   " + problem)
    return lines


def selftest() -> int:
    """Runs the verdict over synthetic runs, without a host or a browser."""
    from typing import Any

    failures: list[str] = []
    # The picture and the host display are the same size here on purpose: the
    # normalized motion then maps to whole pixels one to one, so each expected
    # number below is the dispatched pixel count itself.
    rect = (1280.0, 800.0)
    host_size = (1280, 800)
    sweep = [(10, 4)] * 24
    burst = {"events": 12, "messages": 2}
    step = {"dx": round(10 / 1280.0, 7), "dy": round(4 / 800.0, 7)}

    def rel_run(**overrides: Any) -> dict:
        base: dict[str, Any] = dict(
            dispatched=sweep, rect=rect, host_size=host_size,
            rels=[{"t": 1.0, "dx": step["dx"], "dy": step["dy"], "locked": True}] * 24,
            browser={"dx": 240, "dy": 96, "moves": 24},
            moves_while_locked=0, host_before=(600, 400), host_after=(840, 496),
            locked=True, page_errors=[], page_events=36, burst=dict(burst),
            session={"opens": 1, "closes": 0},
            inputs={
                "key": {"code": "KeyA", "host_keycode": 38, "held": True,
                        "released": True,
                        "wire": [{"down": True, "position": False},
                                 {"down": False, "position": False}]},
                "wheel": {"notches": 2, "presses": [4, 4], "buttons": [4],
                          "wire": [{"dx": 0, "dy": -2, "position": False}]},
            },
            cursor=dict(report={"x": 840, "y": 496}, tolerance=2.0),
            click={
                "button": 1,
                "wire": [{"button": 1, "down": True, "position": False},
                         {"button": 1, "down": False, "position": False}],
                "host": [[1, True], [1, False]],
            },
            drag={
                "button": 1,
                "wire": [{"button": 1, "down": True, "position": False, "at": 1.0},
                         {"button": 1, "down": False, "position": False, "at": 40.0}],
                "rels": [{"dx": step["dx"], "dy": step["dy"], "at": 10.0}] * 6,
                "host": [[1, True], [1, False]],
                "held_after_press": True, "held_after_motion": True,
                "held_after_release": False, "held_steps": [True] * 6,
                "moved": [60, 24], "steps": 6,
            },
            modifier_clicks=[{
                "code": "ShiftLeft", "keysym": "Shift_L", "host_keycode": 50,
                "mask": 1, "held": True, "released": True,
                "wire": [{"down": True, "position": False, "at": 1.0},
                         {"down": False, "position": False, "at": 30.0}],
                "host": [[1, True], [1, False]],
                "press_state": 1, "state_known": True,
            }],
        )
        base.update(overrides)
        return judge(**base)

    # 24 moves of +10 px on a 1280 px picture is 0.1875 of the width; the host
    # display is the same width, so the pointer must travel 240 px and 96 px.
    good = rel_run()
    if good["verdict"] != "pass":
        failures.append("clean run rejected: %s" % good["problems"])
    if abs(good["host"]["expected"][0] - 240.0) > 0.5 or \
            abs(good["host"]["expected"][1] - 96.0) > 0.5:
        failures.append("clean run expected %s px, not 240/96" % (good["host"]["expected"],))

    # The host ignored the steps: the page reported them, the pointer never moved.
    still = rel_run(host_after=(600, 400))
    if still["verdict"] != "fail" or not any("pointer moved" in p for p in still["problems"]):
        failures.append("a host that never moved passed: %s" % still["problems"])

    # Sub-pixel steps. A picture drawn three times wider than the host display
    # turns one renderer pixel into a third of a host pixel, which is what a
    # phone showing a small host sends. Sixty of them are twenty host pixels:
    # the carry makes the sum move the pointer, and a host that rounded each
    # message on its own stayed where it was for the whole sweep.
    thin_rect = (3840.0, 2400.0)
    thin_step = {"t": 1.0, "dx": round(1 / 3840.0, 7), "dy": 0.0, "locked": True}
    thin_kwargs = dict(dispatched=[(1, 0)] * 60, rect=thin_rect,
                       host_size=(1280, 800), rels=[thin_step] * 60,
                       browser={"dx": 60, "dy": 0, "moves": 60},
                       host_before=(100, 100), burst=None, session=None,
                       inputs=None, cursor=None, click=None, drag=None,
                       modifier_clicks=None)
    thin = rel_run(**thin_kwargs, host_after=(120, 100))
    if thin["verdict"] != "pass":
        failures.append("sub-pixel steps that moved the pointer were rejected: %s"
                        % thin["problems"])
    if abs(thin["host"]["expected"][0] - 20.0) > 1.0:
        failures.append("sixty thirds of a pixel expected %s px, not 20"
                        % (thin["host"]["expected"],))
    dropped = rel_run(**thin_kwargs, host_after=(100, 100))
    if dropped["verdict"] != "fail" or not any("pointer moved" in p
                                               for p in dropped["problems"]):
        failures.append("a host that rounded the sub-pixel steps away passed: %s"
                        % dropped["problems"])

    # The page dropped motion: fewer rel steps than the browser reported to it.
    short = rel_run(rels=[{"t": 1.0, "dx": step["dx"], "dy": step["dy"]}] * 12)
    if short["verdict"] != "fail" or not any("browser reported" in p for p in short["problems"]):
        failures.append("lost page motion passed: %s" % short["problems"])

    # A stray absolute position while locked: it would yank the remote pointer.
    stray = rel_run(moves_while_locked=2)
    if stray["verdict"] != "fail" or not any("absolute moves" in p for p in stray["problems"]):
        failures.append("an absolute move while locked passed: %s" % stray["problems"])

    # Entering the lock warps the pointer to the centre of the locked element.
    # The page drops that first move, so the host pointer must not move at all
    # while the lock is taken; a page that forwards the warp jumps it.
    still_lock = rel_run(lock_move={"before": [640, 400], "after": [640, 400],
                                    "moved": [0, 0], "warp": [101.0, 205.0]})
    if still_lock["verdict"] != "pass":
        failures.append("a lock taken without moving the host pointer was "
                        "rejected: %s" % still_lock["problems"])
    jumped = rel_run(lock_move={"before": [640, 400], "after": [741, 605],
                                "moved": [101, 205], "warp": [101.0, 205.0]})
    if jumped["verdict"] != "fail" or not any("lock warp was forwarded" in p
                                              for p in jumped["problems"]):
        failures.append("a lock warp forwarded to the host passed: %s"
                        % jumped["problems"])

    # The lock was never taken: nothing else can be trusted.
    unlocked = rel_run(locked=False, rels=[], burst=None)
    if unlocked["verdict"] != "fail" or not any("never took" in p for p in unlocked["problems"]):
        failures.append("a run without a lock passed: %s" % unlocked["problems"])

    # No coalescing: one message per dispatched move.
    flood = rel_run(burst={"events": 12, "messages": 12})
    if flood["verdict"] != "fail" or not any("one message per move" in p for p in flood["problems"]):
        failures.append("one message per move passed: %s" % flood["problems"])

    # A rel that arrived after the lock ended, and a lock error the page saw.
    late = rel_run(page_errors=["rel after unlock: 3"])
    if late["verdict"] != "fail" or not any("rel after unlock" in p for p in late["problems"]):
        failures.append("a rel after unlock passed: %s" % late["problems"])
    refused = rel_run(page_errors=["pointerlockerror"])
    if refused["verdict"] != "fail" or not any("pointerlockerror" in p for p in refused["problems"]):
        failures.append("a refused lock passed: %s" % refused["problems"])

    # A session that reconnects mid-run says the measurement is not one gesture.
    reset = rel_run(session={"opens": 2, "closes": 1})
    if reset["verdict"] != "fail" or not any("session opened" in p for p in reset["problems"]):
        failures.append("a reconnected session passed: %s" % reset["problems"])

    # The keyboard: a press the host never saw is a lock that ate the key.
    base_inputs = rel_run()["inputs"]

    def with_inputs(**changes: Any) -> dict:
        merged = {k: dict(v) for k, v in base_inputs.items()}
        for target, fields in changes.items():
            merged[target].update(fields)
        return merged

    lost_key = rel_run(inputs=with_inputs(key={"held": False}))
    if lost_key["verdict"] != "fail" or not any("never held" in p for p in lost_key["problems"]):
        failures.append("a key the host never held passed: %s" % lost_key["problems"])
    stuck_key = rel_run(inputs=with_inputs(key={"released": False}))
    if stuck_key["verdict"] != "fail" or not any("still holds" in p for p in stuck_key["problems"]):
        failures.append("a key left down on the host passed: %s" % stuck_key["problems"])
    unheard_key = rel_run(inputs=with_inputs(key={"wire": []}))
    if unheard_key["verdict"] != "fail" or not any("sent 0 down / 0 up" in p
                                                   for p in unheard_key["problems"]):
        failures.append("a key the page never forwarded passed: %s" % unheard_key["problems"])
    positioned_key = rel_run(inputs=with_inputs(
        key={"wire": [{"down": True, "position": True},
                      {"down": False, "position": False}]}))
    if positioned_key["verdict"] != "fail" or not any(
            "key event carried a position" in p for p in positioned_key["problems"]):
        failures.append("a key carrying a position passed: %s" % positioned_key["problems"])

    # The wheel: same story, plus the notch has to arrive as a host button.
    silent_wheel = rel_run(inputs=with_inputs(wheel={"wire": []}))
    if silent_wheel["verdict"] != "fail" or not any("no wheel event" in p
                                                    for p in silent_wheel["problems"]):
        failures.append("a wheel the page never sent passed: %s" % silent_wheel["problems"])
    positioned_wheel = rel_run(inputs=with_inputs(
        wheel={"wire": [{"dx": 0, "dy": -2, "position": True}]}))
    if positioned_wheel["verdict"] != "fail" or not any(
            "wheel event carried a position" in p for p in positioned_wheel["problems"]):
        failures.append("a wheel carrying a position passed: %s" % positioned_wheel["problems"])
    short_wheel = rel_run(inputs=with_inputs(wheel={"presses": [4]}))
    if short_wheel["verdict"] != "fail" or not any("1 wheel button press" in p
                                                   for p in short_wheel["problems"]):
        failures.append("a wheel that lost a notch passed: %s" % short_wheel["problems"])
    backward_wheel = rel_run(inputs=with_inputs(wheel={"presses": [5, 5]}))
    if backward_wheel["verdict"] != "fail" or not any("arrived as button 5" in p
                                                      for p in backward_wheel["problems"]):
        failures.append("a wheel that scrolled the other way passed: %s"
                        % backward_wheel["problems"])

    # The click: two claims, and the second one is the dangerous one. Each
    # failure below is something a real locked session has been seen to do.
    base_click = rel_run()["click"]

    def with_click(**changes: Any) -> dict:
        merged = {"button": base_click["button"],
                  "wire": [dict(w) for w in base_click["wire"]],
                  "host": [list(e) for e in base_click["host"]]}
        merged.update(changes)
        return merged

    no_press = rel_run(click=with_click(
        wire=[{"button": 1, "down": False, "position": False}]))
    if no_press["verdict"] != "fail" or not any("0 down / 1 up" in p
                                                for p in no_press["problems"]):
        failures.append("a click without a press passed: %s" % no_press["problems"])
    no_release = rel_run(click=with_click(
        wire=[{"button": 1, "down": True, "position": False}]))
    if no_release["verdict"] != "fail" or not any("1 down / 0 up" in p
                                                  for p in no_release["problems"]):
        failures.append("a click whose release the page never sent passed: %s"
                        % no_release["problems"])
    wrong_button = rel_run(click=with_click(
        wire=[{"button": 2, "down": True, "position": False},
              {"button": 2, "down": False, "position": False}]))
    if wrong_button["verdict"] != "fail" or not any("sent button 2" in p
                                                    for p in wrong_button["problems"]):
        failures.append("a click that arrived as another button passed: %s"
                        % wrong_button["problems"])
    placed_click = rel_run(click=with_click(
        wire=[{"button": 1, "down": True, "position": True},
              {"button": 1, "down": False, "position": False}]))
    if placed_click["verdict"] != "fail" or not any(
            "event carried a position" in p for p in placed_click["problems"]):
        failures.append("a click carrying a position passed: %s" % placed_click["problems"])
    lost_press = rel_run(click=with_click(host=[[1, False]]))
    if lost_press["verdict"] != "fail" or not any("never saw button 1 pressed" in p
                                                  for p in lost_press["problems"]):
        failures.append("a click the host never saw pressed passed: %s"
                        % lost_press["problems"])
    stuck_click = rel_run(click=with_click(host=[[1, True]]))
    if stuck_click["verdict"] != "fail" or not any("still holds button 1" in p
                                                   for p in stuck_click["problems"]):
        failures.append("a click that left the button down on the host passed: %s"
                        % stuck_click["problems"])
    reversed_click = rel_run(click=with_click(host=[[1, False], [1, True]]))
    if reversed_click["verdict"] != "fail" or not any("released before it was pressed" in p
                                                      for p in reversed_click["problems"]):
        failures.append("a release before the press passed: %s"
                        % reversed_click["problems"])

    # The locked session uses three buttons, and the criterion is one entry per
    # button. The clean triple must pass, and each way a page or a host can get
    # the right and middle buttons wrong must fail -- a left-only criterion saw
    # none of them.
    def trio(**overrides: Any) -> dict:
        entries = [
            {"button": b, "name": name,
             "wire": [{"button": b, "down": True, "position": False},
                      {"button": b, "down": False, "position": False}],
             "host": [[b, True], [b, False]]}
            for b, name in ((1, "left"), (2, "middle"), (3, "right"))
        ]
        entries = overrides.pop("entries", entries)
        return rel_run(click=None, clicks=entries, **overrides)

    clean_trio = trio()
    if clean_trio["verdict"] != "pass":
        failures.append("a clean left/middle/right click set was rejected: %s"
                        % clean_trio["problems"])
    left_only = trio(entries=[{"button": 1, "name": "left",
                               "wire": [{"button": 1, "down": True, "position": False},
                                        {"button": 1, "down": False, "position": False}],
                               "host": [[1, True], [1, False]]}])
    if left_only["verdict"] != "fail" or not any("button(s) [2, 3]" in p
                                                 for p in left_only["problems"]):
        failures.append("a run that only judged the left button passed: %s"
                        % left_only["problems"])
    right_as_left = rel_run(click=None, clicks=[
        {"button": 3, "name": "right",
         "wire": [{"button": 1, "down": True, "position": False},
                  {"button": 1, "down": False, "position": False}],
         "host": [[1, True], [1, False]]}])
    if right_as_left["verdict"] != "fail" or not any("sent button 1 for a button 3" in p
                                                     for p in right_as_left["problems"]):
        failures.append("a right click that arrived as button 1 passed: %s"
                        % right_as_left["problems"])
    middle_stuck = rel_run(click=None, clicks=[
        {"button": 2, "name": "middle",
         "wire": [{"button": 2, "down": True, "position": False},
                  {"button": 2, "down": False, "position": False}],
         "host": [[2, True]]}])
    if middle_stuck["verdict"] != "fail" or not any("still holds button 2" in p
                                                    for p in middle_stuck["problems"]):
        failures.append("a middle click the host kept down passed: %s"
                        % middle_stuck["problems"])
    placed_right = rel_run(click=None, clicks=[
        {"button": 3, "name": "right",
         "wire": [{"button": 3, "down": True, "position": True},
                  {"button": 3, "down": False, "position": False}],
         "host": [[3, True], [3, False]]}])
    if placed_right["verdict"] != "fail" or not any("button 3 event carried a position" in p
                                                    for p in placed_right["problems"]):
        failures.append("a right click carrying a position passed: %s"
                        % placed_right["problems"])
    silent_right = rel_run(click=None, clicks=[
        {"button": 3, "name": "right", "wire": [], "host": []}])
    if silent_right["verdict"] != "fail" or not any("0 down / 0 up" in p
                                                    for p in silent_right["problems"]):
        failures.append("a right click the page never forwarded passed: %s"
                        % silent_right["problems"])

    # The drag: the button has to be down on the host *while* the motion flows,
    # so every case below is one the click's two events cannot see.
    base_drag = rel_run()["drag"]

    def with_drag(**changes: Any) -> dict:
        merged = {k: (list(v) if isinstance(v, list) else v)
                  for k, v in base_drag.items()}
        merged["wire"] = [dict(w) for w in base_drag["wire"]]
        merged["rels"] = [dict(r) for r in base_drag["rels"]]
        merged["host"] = [list(e) for e in base_drag["host"]]
        merged.update(changes)
        return merged

    silent_drag = rel_run(drag=with_drag(
        wire=[{"button": 1, "down": True, "position": False, "at": 1.0}]))
    if silent_drag["verdict"] != "fail" or not any("1 down / 0 up" in p
                                                  for p in silent_drag["problems"]):
        failures.append("a drag whose release the page never sent passed: %s"
                        % silent_drag["problems"])
    still_drag = rel_run(drag=with_drag(rels=[]))
    if still_drag["verdict"] != "fail" or not any("no rel step between the drag's press"
                                                 in p for p in still_drag["problems"]):
        failures.append("a drag with no motion on the wire passed: %s"
                        % still_drag["problems"])
    late_steps = rel_run(drag=with_drag(
        rels=[{"dx": step["dx"], "dy": step["dy"], "at": 99.0}] * 6))
    if late_steps["verdict"] != "fail" or not any(
            "fell outside its press and release" in p for p in late_steps["problems"]):
        failures.append("a drag whose steps came after the release passed: %s"
                        % late_steps["problems"])
    dropped_drag = rel_run(drag=with_drag(held_after_motion=False,
                                          held_steps=[True, True, False, False, False, False]))
    if dropped_drag["verdict"] != "fail" or not any(
            "dropped button 1 while the drag moved" in p for p in dropped_drag["problems"]):
        failures.append("a drag that lost the button mid-way passed: %s"
                        % dropped_drag["problems"])
    stuck_drag = rel_run(drag=with_drag(held_after_release=True))
    if stuck_drag["verdict"] != "fail" or not any(
            "still holds button 1 after the drag" in p for p in stuck_drag["problems"]):
        failures.append("a drag that left the button down passed: %s"
                        % stuck_drag["problems"])
    never_pressed = rel_run(drag=with_drag(held_after_press=False, host=[[1, False]]))
    if never_pressed["verdict"] != "fail" or not any(
            "did not hold button 1 after the drag's press" in p
            for p in never_pressed["problems"]):
        failures.append("a drag the host never held passed: %s"
                        % never_pressed["problems"])
    unmoved = rel_run(drag=with_drag(moved=[0, 0]))
    if unmoved["verdict"] != "fail" or not any(
            "drag moved the host pointer" in p for p in unmoved["problems"]):
        failures.append("a drag that moved nothing on the host passed: %s"
                        % unmoved["problems"])
    placed_drag = rel_run(drag=with_drag(
        wire=[{"button": 1, "down": True, "position": True, "at": 1.0},
              {"button": 1, "down": False, "position": False, "at": 40.0}]))
    if placed_drag["verdict"] != "fail" or not any(
            "drag button event carried a position" in p for p in placed_drag["problems"]):
        failures.append("a drag carrying a position passed: %s" % placed_drag["problems"])

    # A modifier over a click: the key has to be down when the button arrives,
    # and the server's own button event is the only place that shows it.
    base_mod = rel_run()["modifier_clicks"][0]

    def with_mod(**changes: Any) -> list[dict]:
        merged = dict(base_mod)
        merged["wire"] = [dict(w) for w in base_mod["wire"]]
        merged["host"] = [list(e) for e in base_mod["host"]]
        merged.update(changes)
        return [merged]

    lost_mod = rel_run(modifier_clicks=with_mod(held=False))
    if lost_mod["verdict"] != "fail" or not any(
            "never held Shift_L" in p for p in lost_mod["problems"]):
        failures.append("a modifier the host never held passed: %s"
                        % lost_mod["problems"])
    stuck_mod = rel_run(modifier_clicks=with_mod(released=False))
    if stuck_mod["verdict"] != "fail" or not any(
            "still holds Shift_L" in p for p in stuck_mod["problems"]):
        failures.append("a modifier left down on the host passed: %s"
                        % stuck_mod["problems"])
    plain = rel_run(modifier_clicks=with_mod(press_state=0))
    if plain["verdict"] != "fail" or not any(
            "the desktop saw a plain click" in p for p in plain["problems"]):
        failures.append("a shifted click that landed plain passed: %s"
                        % plain["problems"])
    swallowed = rel_run(modifier_clicks=with_mod(
        wire=[{"down": False, "position": False, "at": 30.0}]))
    if swallowed["verdict"] != "fail" or not any(
            "sent 0 down / 1 up" in p for p in swallowed["problems"]):
        failures.append("a modifier the page never pressed passed: %s"
                        % swallowed["problems"])
    placed_mod = rel_run(modifier_clicks=with_mod(
        wire=[{"down": True, "position": True, "at": 1.0},
              {"down": False, "position": False, "at": 30.0}]))
    if placed_mod["verdict"] != "fail" or not any(
            "ShiftLeft key event carried a position" in p
            for p in placed_mod["problems"]):
        failures.append("a modifier carrying a position passed: %s"
                        % placed_mod["problems"])
    lost_mod_click = rel_run(modifier_clicks=with_mod(host=[]))
    if lost_mod_click["verdict"] != "fail" or not any(
            "ShiftLeft click never reached the host" in p
            for p in lost_mod_click["problems"]):
        failures.append("a shifted click the host never saw passed: %s"
                        % lost_mod_click["problems"])
    stuck_mod_click = rel_run(modifier_clicks=with_mod(host=[[1, True]]))
    if stuck_mod_click["verdict"] != "fail" or not any(
            "ShiftLeft click left button 1 down" in p
            for p in stuck_mod_click["problems"]):
        failures.append("a shifted click that left the button down passed: %s"
                        % stuck_mod_click["problems"])

    # The host's own cursor report is a second view of the landing point.
    off_cursor = rel_run(cursor={"report": {"x": 700, "y": 496}, "tolerance": 2.0})
    if off_cursor["verdict"] != "fail" or not any("cursor-position landed" in p
                                                  for p in off_cursor["problems"]):
        failures.append("a cursor report away from the pointer passed: %s"
                        % off_cursor["problems"])
    no_cursor = rel_run(cursor={"report": None, "tolerance": 2.0})
    if no_cursor["verdict"] != "fail" or not any("no cursor-position" in p
                                                 for p in no_cursor["problems"]):
        failures.append("a run without any cursor report passed: %s" % no_cursor["problems"])

    # Carrier: the host log says whether the page upgraded to WebTransport. A
    # plain WebSocket log satisfies the ordinary run, but a job that requires
    # the modern carrier has to fail on it.
    ws_only = ["INFO session.connect peer=::ffff:127.0.0.1 port=1 proto=websocket path=direct"]
    with_wt = ws_only + ["INFO session.connect peer=webtransport port=0 proto=webtransport path=direct"]
    if session_transport(ws_only) != "websocket" or session_transport(with_wt) != "webtransport":
        failures.append("transport: the host log carrier was misread")
    if transport_complaint("websocket", False):
        failures.append("transport: a WebSocket run failed without --require-webtransport")
    if not any("stayed on the WebSocket" in p
               for p in transport_complaint("websocket", True)):
        failures.append("transport: --require-webtransport did not refuse a WebSocket run")
    if transport_complaint("webtransport", True):
        failures.append("transport: a WebTransport run was refused")

    # The rendered lines name the three numbers a reader needs.
    rendered = report_lines(good)
    for needle in ("lock   held", "24 rel messages", "moved +240/+96 px",
                   "keys   KeyA", "wheel  2 notch", "button 1 -> 1 down / 1 up",
                   "host saw button 1 down, button 1 up",
                   "around 6 rel step(s)", "held mid-drag yes, released yes",
                   "mod    ShiftLeft on the wire -> host Shift_L held then "
                   "released; the button 1 press carried the modifier: yes",
                   "cursor host reported (840,496)"):
        if not any(needle in line for line in rendered):
            failures.append("the report line %r is missing: %s" % (needle, rendered))
    if any("FAIL" in line for line in rendered):
        failures.append("a passing run printed a failure line: %s" % rendered)

    # The Windows reader reports the modifiers as the X11 mask the verdict
    # already compares against, so the conversion itself is pinned here: the
    # two bits are independent, and a shifted click must not also look
    # controlled (or the other way round).
    if windows_state_mask(False, False) != 0:
        failures.append("windows_state_mask(False, False) is not 0")
    if windows_state_mask(True, False) != 0x1:
        failures.append("windows_state_mask(True, False) is not ShiftMask")
    if windows_state_mask(False, True) != 0x4:
        failures.append("windows_state_mask(False, True) is not ControlMask")
    if windows_state_mask(True, True) != 0x5:
        failures.append("windows_state_mask(True, True) is not ShiftMask|ControlMask")

    # The reader's virtual-key table has to name the left-hand keys the probe
    # presses; an off-by-one constant reads another key's state and looks
    # exactly like a modifier that never reached the host.
    if (Win32HostInput.VK_LSHIFT, Win32HostInput.VK_LCONTROL) != (0xA0, 0xA2):
        failures.append(
            "Win32HostInput virtual-key constants are wrong: lshift=0x%x "
            "lcontrol=0x%x" % (Win32HostInput.VK_LSHIFT,
                               Win32HostInput.VK_LCONTROL))

    if failures:
        print("pointer-lock probe self-test: FAIL")
        for failure in failures:
            print("  - " + failure)
        return 1
    print("pointer-lock probe self-test: PASS (lock held, page rel sum vs "
          "dispatched motion, host displacement, absolute move while locked, "
          "missing lock, per-frame coalescing, rel after unlock, refused lock, "
          "session reset, key reaching the host keyboard, key left down, key "
          "the page never sent, key carrying a position, wheel notches on the "
          "wire and as host buttons, wheel carrying a position, click press "
          "and release on the wire and on the host, the left/middle/right click "
          "set, click without a press, "
          "click without a release, click as another button, click carrying a "
          "position, click the host never saw, click left down on the host, "
          "release before press, drag press and release on the wire, drag "
          "without motion, drag steps after the release, drag dropped mid-way, "
          "drag left down, drag the host never held, drag that moved nothing, "
          "drag carrying a position, modifier held over a click, modifier the "
          "host never held, modifier left down, shifted click that landed "
          "plain, modifier the page never pressed, modifier carrying a "
          "position, shifted click the host never saw, shifted click left "
          "down, missing cursor report, cursor landing "
          "point, Windows modifier-mask conversion, page carrier, report lines)")
    return 0


def transport_complaint(transport: str, required: bool) -> list[str]:
    """The failure a run owes when the page never took the WebTransport leg.

    The acceptance is about the locked page's motion, so it would pass just as
    well over the compatibility WebSocket. When a job requires the modern
    carrier, a host log without a WebTransport session.connect has to fail
    instead of quietly covering only the fallback path.
    """
    if required and transport != "webtransport":
        return ["the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"]
    return []


def parse_session(lines: list[str], session_id: str) -> dict:
    """How many times the session opened and closed while the probe ran."""
    opens = 0
    closes = 0
    for line in lines:
        if f"session_id={session_id}" not in line:
            continue
        if "session.open" in line:
            opens += 1
        elif "session.close" in line:
            closes += 1
    return {"opens": opens, "closes": closes}


async def wait_still(cursor: "HostCursor", quiet: float = 0.35,
                     timeout: float = 3.0) -> tuple[int, int]:
    """Waits until the host pointer has not moved for @p quiet seconds.

    The chain is asynchronous end to end: a rel step leaves the page, crosses
    the session, and is injected a few milliseconds later. Reading the pointer
    at a fixed moment catches it mid-flight and makes the measurement depend on
    how fast the runner happens to be, so every read that starts or ends a
    measurement waits for the pointer to come to rest instead.
    """
    deadline = time.time() + timeout
    last = cursor.position()
    stable_since = time.time()
    while time.time() < deadline:
        await asyncio.sleep(0.05)
        now = cursor.position()
        if now != last:
            last = now
            stable_since = time.time()
        elif time.time() - stable_since >= quiet:
            return now
    return cursor.position()


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-lock-"))
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir, args.code,
                # The pointer-lock page draws the host cursor from
                # `cursor-position`; the host only sends it when the remote
                # cursor is enabled, which is off by default.
                extra_settings={"show_remote_cursor": "1"})
    chrome = find_chrome(args.chrome)
    cursor = open_host_input()
    profile = workdir / "chrome-profile"
    chrome_proc = None
    try:
        core.start()
        print(f"core ready  port={core.port}  input={core.ready.get('input')}  "
              f"capture={core.ready.get('capture')}  "
              f"host-input={cursor.backend}  "
              f"display={cursor.width}x{cursor.height}")
        # The verdict holds the pointer's displacement to the sum of the steps,
        # which assumes the linear pointer mapping. Windows ships with
        # acceleration on; it is pinned for the run (close() restores it) so
        # the same threshold means the same thing on both hosts.
        flatten = getattr(cursor, "flatten_pointer_curve", None)
        if flatten is not None:
            flatten()
        env = dict(os.environ)
        env["DISPLAY"] = env.get("DISPLAY", ":99")
        chrome_args = [
            chrome,
            # Headless on purpose: a headful Chrome under Xvfb grabs the X
            # pointer for the lock, and the grab can warp it back, which would
            # make the pointer read below say nothing. The host side still
            # injects into the real X display the core was started on.
            "--headless=new",
            "--disable-gpu",
            "--no-sandbox",
            "--disable-dev-shm-usage",
            f"--window-size={args.width},{args.height}",
            "--remote-debugging-port=0",
            f"--user-data-dir={profile}",
        ]
        if args.lang:
            chrome_args.append(f"--lang={args.lang}")
        chrome_args.append(core.ui_url)
        chrome_proc = subprocess.Popen(
            chrome_args, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, env=env)
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            return int(port_file.read_text().splitlines()[0])

        port = await wait_for(devtools_port, "Chrome DevTools port")

        def page_target():
            try:
                with urllib.request.urlopen(
                        f"http://127.0.0.1:{port}/json/list", timeout=3) as response:
                    targets = json.load(response)
            except Exception:
                return None
            pages = [t for t in targets
                     if t.get("type") == "page" and t.get("webSocketDebuggerUrl")]
            for target in pages:
                if f":{core.port}" in (target.get("url") or ""):
                    return target
            return pages[0] if pages else None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        # Cursor reports come back from the host on whatever transport the
        # session is using, so they are read from the page's own record of
        # them (see below); the socket frames still give us `welcome` while
        # the session is still on the socket.
        cursor_reports: list[dict] = []
        # The welcome says whether this host draws the remote cursor at all
        # (`tiles.remote_cursor`). A host whose capture does not provide the
        # pointer -- Windows DXGI duplicates the screen without it -- never
        # sends `cursor-position`, and the landing-point check has nothing to
        # compare; the run says so instead of failing the host for an absent
        # capability it advertised as absent.
        welcome: dict = {}

        def on_frame(params: dict) -> None:
            response = params.get("response") or {}
            if response.get("opcode") != 1:
                return
            payload = response.get("payloadData") or ""
            if "cursor-position" not in payload and '"welcome"' not in payload:
                return
            try:
                data = json.loads(payload)
            except Exception:  # noqa: BLE001 - not a JSON text frame
                return
            if data.get("type") == "welcome":
                welcome.clear()
                welcome.update(data)
                return
            if data.get("type") != "cursor-position":
                return
            if data.get("visible") is not True:
                return
            cursor_reports.append({"x": int(data.get("x") or 0),
                                   "y": int(data.get("y") or 0),
                                   "at": time.time()})

        cdp.on("Network.webSocketFrameReceived", on_frame)
        await cdp.send("Network.enable")
        await cdp.send("Page.navigate", {"url": core.ui_url})
        await wait_for(
            lambda: cdp.eval("location.href.includes('?client=') &&"
                             " document.readyState === 'complete'"),
            "page load", timeout=45)

        address = f"127.0.0.1:{core.port}"

        async def connect_step():
            value = await cdp.eval(CONNECT_JS % (json.dumps(address), json.dumps(args.code)))
            if isinstance(value, str) and value.startswith("connecting:"):
                return value
            return None

        try:
            clicked = await wait_for(connect_step, "address field", timeout=45)
        except RuntimeError:
            print("page text: " + str(await cdp.eval("document.body.innerText.slice(0,400)")))
            raise
        print(f"connecting to {address} via {clicked}")
        for _ in range(int(25 / 0.2)):
            if await cdp.eval("document.querySelector('canvas') !== null"):
                break
            allow = await cdp.eval(
                "(() => { const icon = document.querySelector('svg.lucide-shield-check');"
                "const dialog = icon && icon.closest('[data-local-input=\"true\"]');"
                "const b = dialog && dialog.querySelector('button.btn-primary');"
                "if (b) { b.click(); return true; } return false; })()")
            if allow:
                print("approved the access request in the host page")
            await asyncio.sleep(0.2)
        else:
            print("page text: " + str(await cdp.eval("document.body.innerText.slice(0,400)")))
            raise RuntimeError("the session page never appeared")

        # The page opens its session on the WebSocket and moves to
        # WebTransport once the welcome advertises it. These checks finish in
        # a couple of seconds, which on a busy runner can beat that upgrade:
        # pointerlock-windows can pass every input check and then report
        # `transport websocket` only because the probe read the log too early.
        # Wait for the carrier to settle, as the audio UI probes do, so the
        # measured inputs and the reported carrier belong to the same session.
        await wait_for_carrier(core.logs)

        instrumented = await cdp.eval(PROBE_JS)
        if instrumented != "ready":
            raise RuntimeError(f"could not instrument the page: {instrumented}")

        def rect_now():
            return cdp.eval(
                "(() => { const b = document.querySelector('canvas').getBoundingClientRect();"
                "return { x: b.x, y: b.y, w: b.width, h: b.height }; })()")

        rect = await rect_now()
        print(f"picture rect {rect}")
        # Start the measurement from inside the picture through the ordinary
        # absolute path: no edge is close enough to clamp a step, and the probe
        # never writes to the X pointer itself. The point is a quarter in from
        # the left and a fifth down, so a sweep of a few hundred pixels stays
        # on the display.
        await cdp.send("Input.dispatchMouseEvent", {
            "type": "mouseMoved", "x": rect["x"] + rect["w"] * 0.25,
            "y": rect["y"] + rect["h"] * 0.2, "button": "none", "buttons": 0})
        origin = await wait_still(cursor)
        print(f"host pointer at {origin} (a quarter into the picture)")

        button = None
        found = await cdp.eval(FIND_LOCK_JS)
        opened = None
        if not found or not found.get("found"):
            # With the control row closed the entry lives in the quick-actions
            # menu; open it with a real click so the following click on the
            # entry is a gesture too.
            trigger = await cdp.eval(OPEN_MENU_JS)
            if trigger and trigger.get("found"):
                for kind, buttons in (("mousePressed", 1), ("mouseReleased", 0)):
                    await cdp.send("Input.dispatchMouseEvent", {
                        "type": kind, "x": trigger["x"], "y": trigger["y"],
                        "button": "left", "buttons": buttons, "clickCount": 1})
                opened = trigger.get("label")
                for _ in range(12):
                    await asyncio.sleep(0.15)
                    found = await cdp.eval(FIND_LOCK_JS)
                    if found and found.get("found"):
                        break
        if not found or not found.get("found") or not found.get("visible"):
            # The entry only exists when the host's welcome says
            # `input_relative`, so its absence is the host's answer, not a
            # missing selector. Say which buttons were there.
            print("page text: " + str(await cdp.eval("document.body.innerText.slice(0,400)")))
            raise RuntimeError(
                "no visible lock button: the host did not offer relative motion "
                f"(input_relative={core.ready.get('input_relative')!r}), menu "
                f"{opened!r}, items seen: {found}")
        print(f"lock button {found['label']!r} at "
              f"({found['x']:.0f},{found['y']:.0f}) pressed={found['pressed']}"
              + (f" from the {opened!r} menu" if opened else ""))
        # A pointer lock needs a user activation: dispatch a real press and
        # release on the button, the way a hand would.
        for kind, buttons in (("mousePressed", 1), ("mouseReleased", 0)):
            await cdp.send("Input.dispatchMouseEvent", {
                "type": kind, "x": found["x"], "y": found["y"],
                "button": "left", "buttons": buttons, "clickCount": 1})
        try:
            await wait_for(
                lambda: cdp.eval("document.pointerLockElement !== null"),
                "the pointer lock", timeout=args.lock_timeout)
        except RuntimeError:
            print("page text: " + str(await cdp.eval("document.body.innerText.slice(0,400)")))
            raise
        print("pointer lock held")

        # The remote pointer must stay where it is while the lock is taken:
        # read the host pointer once the lock is in place and the browser's own
        # cursor warp has settled. On Windows Chrome physically moves the OS
        # pointer to the centre of the locked element when the lock engages;
        # comparing against a reading taken before the click would blame the
        # client for that browser-side warp. What is judged here is whether
        # the first move the renderer reports afterwards reaches the host.
        lock_from = await wait_still(cursor)

        # The sweep and the drag both move in one direction; choose the side
        # with room on the host display so the measurement is not clamped by
        # the screen edge (the pointer lands near the centre on Windows).
        dir_x = -1 if lock_from[0] > cursor.width / 2 else 1
        dir_y = -1 if lock_from[1] > cursor.height / 2 else 1
        step_x = args.step_x * dir_x
        step_y = args.step_y * dir_y
        total_x = (args.moves + args.drag_steps) * args.step_x + args.burst_moves
        total_y = (args.moves + args.drag_steps) * args.step_y + args.burst_moves
        at_x = rect["x"] + rect["w"] * 0.5 - dir_x * total_x / 2
        at_y = rect["y"] + rect["h"] * 0.5 - dir_y * total_y / 2

        # The renderer delivers its lock warp together with the first move it
        # reports after the lock (measured: one step of ~100 x 205 px on this
        # page, whatever the click position was). It is the browser's doing,
        # not the client's, so one priming move is dispatched and the warp is
        # counted there; the measurement starts after it.
        await cdp.send("Input.dispatchMouseEvent", {
            "type": "mouseMoved", "x": at_x, "y": at_y,
            "button": "none", "buttons": 0})
        # Wait for the page to report the warp, then for the host to have
        # applied every step of it: the two are milliseconds apart, and reading
        # between them is what made this measurement depend on the runner.
        for _ in range(40):
            warp = await cdp.eval("window.__lockProbe.browser") or {}
            if (warp.get("moves") or 0) > 0:
                break
            await asyncio.sleep(0.05)
        await wait_still(cursor)
        warp = await cdp.eval("window.__lockProbe.browser") or {}
        lock_to = cursor.position()
        lock_move = {
            "button": [found["x"], found["y"]],
            "warp": [float(warp.get("dx") or 0), float(warp.get("dy") or 0)],
            "before": list(lock_from),
            "after": list(lock_to),
            "moved": [lock_to[0] - lock_from[0], lock_to[1] - lock_from[1]],
        }
        print("lock warp  the renderer reported %+.0f/%+.0f px with the first "
              "move after the lock; host pointer %+d/%+d px, %s -> %s"
              % (lock_move["warp"][0], lock_move["warp"][1],
                 lock_move["moved"][0], lock_move["moved"][1],
                 tuple(lock_from), tuple(lock_to)))
        await cdp.eval("(() => { const p = window.__lockProbe;"
                       "p.rels.length = 0;"
                       "p.browser = { dx: 0, dy: 0, moves: 0, samples: [] };"
                       "return true; })()")

        rel_lock = (float(rect["w"]), float(rect["h"]))
        before = cursor.position()
        print(f"measuring from host pointer {before}")

        # One monotonic sweep, awaited: one browser event per animation frame,
        # which is the ordinary hand motion a locked session sees.
        #
        # CDP has no "move by" event, and a locked renderer derives
        # movementX/Y from the coordinate change it was given, so the
        # coordinates have to advance. They were laid out symmetrically around
        # a point inside the picture, so the whole sweep stays on the window (a
        # coordinate outside it is a different event to the renderer) even
        # though a locked page never sees a position.
        dispatched: list[tuple[int, int]] = []
        sweep_started = time.time()
        for _ in range(args.moves):
            at_x += step_x
            at_y += step_y
            await cdp.send("Input.dispatchMouseEvent", {
                "type": "mouseMoved", "x": at_x, "y": at_y,
                "button": "none", "buttons": 0})
            dispatched.append((step_x, step_y))
            await asyncio.sleep(args.interval_ms / 1000.0)
        sweep_seconds = time.time() - sweep_started
        print(f"sweep {len(dispatched)} moves in {sweep_seconds:.1f}s "
              f"({step_x:+d}/{step_y:+d} px each)")

        # A burst inside one animation frame: the queue must merge these, not
        # write one message per move. They are posted rather than awaited,
        # because Chrome acknowledges a dispatched move only after the frame
        # that consumed it -- awaiting each one would pace the burst at one
        # move per frame and leave nothing to merge.
        burst_events = 0
        burst_started = time.time()
        if args.burst_moves > 0:
            for _ in range(args.burst_moves):
                at_x += dir_x
                at_y += dir_y
                await cdp.post("Input.dispatchMouseEvent", {
                    "type": "mouseMoved", "x": at_x, "y": at_y,
                    "button": "none", "buttons": 0})
                dispatched.append((dir_x, dir_y))
                burst_events += 1
            await asyncio.sleep(0.2)
        burst_seconds = time.time() - burst_started
        # Every step has to be applied before the pointer is read: a rel
        # message in flight would be missing from the displacement and read as
        # a host that lost motion.
        after = await wait_still(cursor)

        # The lock does not stop the keyboard or the wheel. A key pressed while
        # the pointer is locked must still reach the host keyboard -- read back
        # with `XQueryKeymap`, the server's own state -- and a wheel notch must
        # arrive as a real button press. Neither may carry a position: a locked
        # page has none, and one would drag the remote pointer.
        key_code = "KeyA"
        key_keycode = cursor.keycode("a")
        key_state: dict = {"code": key_code, "keysym": "a",
                           "host_keycode": key_keycode, "held": False,
                           "released": False}
        try:
            await cdp.send("Input.dispatchKeyEvent", {
                "type": "keyDown", "code": key_code, "key": "a",
                "windowsVirtualKeyCode": 65, "nativeVirtualKeyCode": 65})
            key_state["held"] = bool(await wait_for(
                lambda: cursor.key_held(key_keycode),
                f"the host keyboard to hold keycode {key_keycode}", timeout=4))
            await cdp.send("Input.dispatchKeyEvent", {
                "type": "keyUp", "code": key_code, "key": "a",
                "windowsVirtualKeyCode": 65, "nativeVirtualKeyCode": 65})
            key_state["released"] = bool(await wait_for(
                lambda: not cursor.key_held(key_keycode),
                f"the host keyboard to release keycode {key_keycode}", timeout=4))
        except RuntimeError as exc:
            print(f"warning: the key did not complete on the host: {exc}")
        print(f"keys    {key_code} -> host keycode {key_keycode} "
              f"held={key_state['held']} released={key_state['released']}")

        # The lock does not stop the buttons either: a click while locked must
        # reach the host as a real press and a real release. The page sends the
        # button alone (a position would drag the remote pointer to the edge
        # the locked pointer is parked at), and the verdict is the server's own
        # button events on the root window -- a release the server never saw
        # leaves the button held down on the user's desktop.
        #
        # All three buttons a locked session uses are clicked here, because a
        # remote desktop needs each of them: the left button selects, the right
        # button opens the remote application's context menu, and the middle
        # button is the remote browser's "open in a new tab"/paste. Judging the
        # left one alone would pass a page that sent the other two as button 1.
        clicks: list[dict] = []
        # Both the click and the drag are dispatched where the cursor already
        # is: a locked page sends no position, so the coordinate only has to be
        # the one the renderer last saw -- anything else is a teleport it
        # reports as movement, which shows up on the host as a jump.
        click_x = at_x
        click_y = at_y
        for button, name in ((1, "left"), (2, "middle"), (3, "right")):
            wire_base = int(await cdp.eval("window.__lockProbe.buttons.length") or 0)
            cursor.watch_buttons()
            for kind, buttons in (("mousePressed", button), ("mouseReleased", 0)):
                await cdp.send("Input.dispatchMouseEvent", {
                    "type": kind, "x": click_x, "y": click_y,
                    "button": name, "buttons": buttons, "clickCount": 1})
                await asyncio.sleep(0.12)
            host = [list(event) for event in cursor.button_events(settle=0.6)]
            wire = [b for b in (await cdp.eval("window.__lockProbe.buttons") or [])[wire_base:]
                    if b.get("locked")]
            entry = {"button": button, "name": name, "host": host,
                     "wire": [{"button": b.get("button"), "down": bool(b.get("down")),
                               "position": bool(b.get("x") or b.get("y")),
                               "at": b.get("t")} for b in wire]}
            clicks.append(entry)
            print("click   %s (button %d) press+release -> wire %s, host button "
                  "events %s" % (name, button,
                                 [(w["button"], w["down"]) for w in entry["wire"]],
                                 entry["host"]))

        # One wheel event worth two notches (the client's pixel unit is 100 px
        # per notch), delivered at the middle of the picture. The page turns it
        # into one `wheel` message with no position; the host turns each notch
        # into a button 4/5 press, which the probe watches on the root window.
        notches = args.wheel_notches
        wheel_state: dict = {"notches": notches, "wire": [], "presses": [],
                             "buttons": [4, 5]}
        if notches > 0:
            cursor.watch_buttons()
            await cdp.send("Input.dispatchMouseEvent", {
                "type": "mouseWheel",
                "x": click_x,
                "y": click_y,
                "deltaX": 0, "deltaY": -100 * notches,
                "button": "none", "buttons": 0})
            wheel_state["presses"] = cursor.button_presses(settle=0.6)
            # Negative deltaY is a scroll up: X11 button 4, one press per notch.
            wheel_state["buttons"] = [4]
            print(f"wheel   {notches} notch(es) -> host button presses "
                  f"{wheel_state['presses']}")

        # Where the host says its cursor is, as it reports it to the page. The
        # report is only sent when the position changes, so the last one after
        # the sweep began *is* the landing point -- waiting for a newer one
        # would wait forever on a pointer that came to rest. The criterion is a
        # second view of the same point the X read above measured.
        #
        # The page records every `cursor-position` it handles; reading that
        # buffer covers both transports, while the CDP socket frames above
        # only see the reports that arrived before the session moved onto
        # WebTransport. Both clocks are on this machine, so only the page's
        # skew against ours is subtracted.
        page_now_ms = float(await cdp.eval("Date.now()") or 0)
        skew_s = page_now_ms / 1000.0 - time.time()
        page_reports = await cdp.eval(
            "window.__molinkCursorPositions"
            " ? window.__molinkCursorPositions.read() : null") or []
        for report in page_reports:
            if report.get("visible") is not True:
                continue
            cursor_reports.append({
                "x": int(report.get("x") or 0),
                "y": int(report.get("y") or 0),
                "at": float(report.get("atMs") or 0) / 1000.0 - skew_s,
            })
        fresh: list[dict] = [r for r in cursor_reports if r["at"] >= sweep_started]
        deadline = time.time() + 1.5
        while not fresh and time.time() < deadline:
            await asyncio.sleep(0.05)
            fresh = [r for r in cursor_reports if r["at"] >= sweep_started]
        remote_cursor = bool((welcome.get("tiles") or {}).get("remote_cursor"))
        if not remote_cursor:
            cursor_state = None
            print("cursor  this host does not send cursor-position "
                  "(welcome tiles.remote_cursor=false); landing-point check skipped")
        else:
            cursor_state: dict = {
                "report": ({"x": fresh[-1]["x"], "y": fresh[-1]["y"],
                            "age_ms": round((time.time() - fresh[-1]["at"]) * 1000.0, 1)}
                           if fresh else None),
                "tolerance": 2.0,
            }
            if fresh:
                print(f"cursor  host reported ({fresh[-1]['x']},{fresh[-1]['y']}) "
                      f"{(time.time() - fresh[-1]['at']) * 1000.0:.0f} ms ago")
            else:
                print("cursor  the host sent no cursor-position during the lock")

        # A drag is the click with motion in the middle: press, move while held,
        # release. The claim is not that the page wrote three messages but that
        # the host held the button for the whole motion -- read from the
        # server's own mask, the state an application under the pointer sees --
        # and had let go of it afterwards. Reading only the press and release
        # events would pass a session that drops the button on the first step,
        # which the desktop shows as a click that selects a rectangle of
        # nothing.
        # The renderer's own totals are closed here too: the drag's press moves
        # the cursor back to the picture centre, and a locked renderer reports
        # that jump as movement like any other, which would be counted against
        # the sweep's totals. The sweep's numbers are what the sweep is judged
        # on, so they are taken now and the counter starts again for the drag.
        drag_baseline = await cdp.eval(
            "(() => { const p = window.__lockProbe;"
            " const seen = { buttons: p.buttons.length, rels: p.rels.length,"
            " browser: { dx: p.browser.dx, dy: p.browser.dy,"
            " moves: p.browser.moves, samples: p.browser.samples } };"
            " p.browser = { dx: 0, dy: 0, moves: 0, samples: [] };"
            " return seen; })()") or {}
        drag_state: dict = {"button": 1, "steps": 0, "wire": [], "rels": [],
                            "host": [], "held_after_press": False,
                            "held_after_motion": False, "held_after_release": True,
                            "held_steps": [], "moved": [0, 0]}
        drag_from = await wait_still(cursor)
        cursor.watch_buttons()
        # The press lands where the pointer already is. A press at another
        # coordinate is a teleport the locked renderer reports as movement, and
        # the desktop would see the pointer jump at the moment of the press --
        # a hand does not do that, so neither does the probe.
        await cdp.send("Input.dispatchMouseEvent", {
            "type": "mousePressed", "x": at_x, "y": at_y,
            "button": "left", "buttons": 1, "clickCount": 1})
        drag_state["held_after_press"] = bool(await wait_for(
            lambda: cursor.button_held(1),
            "the host to hold button 1", timeout=4))
        for _ in range(args.drag_steps):
            at_x += step_x
            at_y += step_y
            await cdp.send("Input.dispatchMouseEvent", {
                "type": "mouseMoved", "x": at_x, "y": at_y,
                "button": "left", "buttons": 1})
            drag_state["steps"] += 1
            await asyncio.sleep(args.interval_ms / 1000.0)
            # The state the desktop is in *between* the steps, one read per
            # step, is what "the button stayed down" means.
            drag_state["held_steps"].append(cursor.button_held(1))
        drag_state["held_after_motion"] = bool(
            drag_state["held_steps"]) and all(drag_state["held_steps"])
        await cdp.send("Input.dispatchMouseEvent", {
            "type": "mouseReleased", "x": at_x, "y": at_y,
            "button": "left", "buttons": 0, "clickCount": 1})
        try:
            released = await wait_for(lambda: not cursor.button_held(1),
                                      "the host to release button 1", timeout=4)
            drag_state["held_after_release"] = not bool(released)
        except RuntimeError:
            drag_state["held_after_release"] = True
        drag_state["host"] = [list(event) for event in cursor.button_events(settle=0.6)]
        drag_to = cursor.position()
        drag_state["moved"] = [drag_to[0] - drag_from[0], drag_to[1] - drag_from[1]]
        print("drag   press + %d step(s) + release -> host button events %s, "
              "held %s, moved %+d/%+d px"
              % (drag_state["steps"], drag_state["host"],
                 drag_state["held_steps"], drag_state["moved"][0],
                 drag_state["moved"][1]))

        # A modifier held across a click is the last thing the lock can lose
        # without anyone noticing: the `button` message carries no flags, so a
        # Shift+click is only a range selection if the key reached the host
        # keyboard before the button and was still down when it arrived. The
        # probe holds the key, reads the server's keymap, clicks with the
        # modifier set, and reads the modifier mask off the host's own button
        # event -- the state the application under the pointer sees. A click
        # that arrives without it looks exactly like a working click inside the
        # browser, so only the host can say which happened.
        modifier_clicks: list[dict] = []
        # The drag's wire slice ends here: everything after this index belongs
        # to the modifier clicks, which are judged on their own events.
        mod_button_base = int(await cdp.eval(
            "window.__lockProbe.buttons.length") or 0)
        for code, keyname, keysym, vk, cdp_mod, x_mask in (
                ("ShiftLeft", "Shift", "Shift_L", 16, 8, 1 << 0),
                ("ControlLeft", "Control", "Control_L", 17, 2, 1 << 2)):
            entry: dict = {"code": code, "keysym": keysym, "mask": x_mask,
                           "host_keycode": 0, "held": False, "released": False,
                           "wire": [], "host": [], "press_state": None,
                           "state_known": False}
            try:
                entry["host_keycode"] = cursor.keycode(keysym)
            except RuntimeError as exc:
                print(f"warning: {keysym} is not on this host's keymap: {exc}")
                continue
            key = {"code": code, "key": keyname,
                   "windowsVirtualKeyCode": vk, "nativeVirtualKeyCode": vk}
            base_buttons = int(await cdp.eval(
                "window.__lockProbe.buttons.length") or 0)
            base_keys = int(await cdp.eval(
                "window.__lockProbe.keys.length") or 0)
            cursor.watch_buttons()
            # A modifier alone produces no text, so it is a raw key event; the
            # modifier flag on it is what the renderer reports as shiftKey.
            await cdp.send("Input.dispatchKeyEvent",
                           dict(key, type="rawKeyDown", modifiers=cdp_mod))
            entry["held"] = bool(await wait_for(
                lambda: cursor.key_held(entry["host_keycode"]),
                f"the host keyboard to hold {keysym}", timeout=4))
            # Negative control: a client that loses the modifier lifts the key
            # before the button, and the click then lands plain on the host.
            # The run has to fail on exactly that, so the knob lives here.
            if args.modifier_release_early:
                await cdp.send("Input.dispatchKeyEvent",
                               dict(key, type="keyUp", modifiers=0))
                entry["released"] = bool(await wait_for(
                    lambda: not cursor.key_held(entry["host_keycode"]),
                    f"the host keyboard to release {keysym}", timeout=4))
            for kind, buttons in (("mousePressed", 1), ("mouseReleased", 0)):
                await cdp.send("Input.dispatchMouseEvent", {
                    "type": kind, "x": at_x, "y": at_y, "button": "left",
                    "buttons": buttons, "clickCount": 1, "modifiers": cdp_mod})
                await asyncio.sleep(0.1)
            events = cursor.button_events_detail(settle=0.6)
            entry["host"] = [[event["button"], event["down"]] for event in events]
            presses = [e for e in events if e["down"] and e["button"] == 1]
            if presses:
                entry["press_state"] = int(presses[0]["state"])
                entry["state_known"] = True
            if not args.modifier_release_early:
                await cdp.send("Input.dispatchKeyEvent",
                               dict(key, type="keyUp", modifiers=0))
                entry["released"] = bool(await wait_for(
                    lambda: not cursor.key_held(entry["host_keycode"]),
                    f"the host keyboard to release {keysym}", timeout=4))
            seen_keys = (await cdp.eval("window.__lockProbe.keys") or [])[base_keys:]
            entry["wire"] = [{"down": bool(k.get("down")),
                              "position": bool(k.get("x") or k.get("y")),
                              "at": k.get("t")}
                             for k in seen_keys if k.get("code") == code]
            carried = (entry["state_known"] and
                       bool(int(entry["press_state"] or 0) & x_mask))
            print(f"mod    {code} + click -> host {keysym} held={entry['held']} "
                  f"released={entry['released']}, {len(entry['wire'])} key "
                  f"event(s) on the wire, button press state "
                  f"0x{int(entry['press_state'] or 0):x} carries the modifier: "
                  f"{'yes' if carried else 'no'}")
            modifier_clicks.append(entry)

        page_now_ms = await cdp.eval("Date.now()")
        skew_ms = float(page_now_ms) - time.time() * 1000.0
        probe = await cdp.eval("window.__lockProbe") or {}
        # Read before the exit below: after it the page reports unlocked, and
        # the verdict is about the lock the sweep ran under.
        locked_during = bool(probe.get("locked"))

        # The lock ends the way Esc ends it; the queue must be closed, so
        # motion after it cannot produce another step.
        await cdp.eval("document.exitPointerLock()")
        try:
            await wait_for(lambda: cdp.eval("document.pointerLockElement === null"),
                           "the pointer lock to end", timeout=5)
            print("pointer lock ended")
        except RuntimeError:
            print("warning: the page did not report the lock ending")
        for _ in range(6):
            await cdp.send("Input.dispatchMouseEvent", {
                "type": "mouseMoved", "x": found["x"] + 40, "y": found["y"] + 20,
                "button": "none", "buttons": 0})
            await asyncio.sleep(args.interval_ms / 1000.0)
        await asyncio.sleep(0.3)
        probe = await cdp.eval("window.__lockProbe") or probe
        # What the renderer reported during the sweep, taken before the drag
        # restarted the counter.
        browser_seen = drag_baseline.get("browser") or {}

        all_rels = [r for r in probe.get("rels") or []]
        # The drag's own steps are split off here: the sweep verdict compares
        # the page's motion with the motion it was given, and the drag moved the
        # pointer after that measurement closed. Each half is judged on its own
        # dispatched steps, so neither can hide behind the other's total.
        drag_button_base = int(drag_baseline.get("buttons") or 0)
        drag_rel_base = int(drag_baseline.get("rels") or 0)
        drag_rel_wire = all_rels[drag_rel_base:]
        rels = all_rels[:drag_rel_base]
        burst_rels = [r for r in rels
                      if (float(r.get("t") or 0) - skew_ms) / 1000.0 >= burst_started]
        burst = None
        if burst_events:
            burst = {"events": burst_events, "messages": len(burst_rels),
                     "seconds": round(burst_seconds, 2)}
        moves_while_locked = len(probe.get("moves") or [])
        key_wire = [k for k in (probe.get("keys") or []) if k.get("locked")]
        wheel_wire = [w for w in (probe.get("wheels") or []) if w.get("locked")]
        drag_wire = [b for b in (probe.get("buttons") or [])[drag_button_base:mod_button_base]
                     if b.get("locked")]
        drag = dict(drag_state,
                    wire=[{"button": b.get("button"), "down": bool(b.get("down")),
                           "position": bool(b.get("x") or b.get("y")),
                           "at": b.get("t")} for b in drag_wire],
                    rels=[{"dx": r.get("dx"), "dy": r.get("dy"), "at": r.get("t")}
                          for r in drag_rel_wire])
        inputs = {
            "key": dict(key_state,
                        wire=[{"down": bool(k.get("down")),
                               "position": bool(k.get("x") or k.get("y")),
                               "at": k.get("t")} for k in key_wire],
                        position=any(bool(k.get("x") or k.get("y"))
                                     for k in key_wire)),
            "wheel": dict(wheel_state,
                          wire=[{"dx": w.get("dx"), "dy": w.get("dy"),
                                 "position": bool(w.get("x") or w.get("y")),
                                 "at": w.get("t")} for w in wheel_wire],
                          position=any(bool(w.get("x") or w.get("y"))
                                       for w in wheel_wire)),
        }

        lines = core.diag_log().read_text(errors="replace").splitlines()
        session_id = None
        for line in reversed(lines):
            hit = re.search(r"session.open .*session_id=([A-Z0-9-]+)", line)
            if hit:
                session_id = hit.group(1)
                break
        session = parse_session(lines, session_id) if session_id else None
        transport = session_transport(lines)

        result = judge(
            dispatched=dispatched, rect=rel_lock,
            host_size=(cursor.width, cursor.height), rels=rels,
            browser=browser_seen,
            moves_while_locked=moves_while_locked,
            host_before=before, host_after=after,
            locked=locked_during,
            page_errors=list(probe.get("errors") or []),
            page_events=int(probe.get("events") or 0),
            burst=burst, session=session, inputs=inputs, cursor=cursor_state,
            clicks=clicks, drag=drag, modifier_clicks=modifier_clicks,
            lock_move=lock_move)
        for complaint in transport_complaint(transport, args.require_webtransport):
            result["problems"].append(complaint)
        if result["problems"]:
            result["verdict"] = "fail"

        print()
        print("--- pointer lock -------------------------------------------")
        for line in report_lines(result):
            print(line)
        print(f"  transport {transport}")
        claimed = result["page"]
        if claimed["claim_from"] == "browser":
            # Say it once, and only when it matters: the renderer reported more
            # or less motion than the probe dispatched (a locked pointer is
            # warped by the browser), and the verdict follows the renderer,
            # which is what the client is actually given.
            got_px = (float((browser_seen or {}).get("dx") or 0.0),
                      float((browser_seen or {}).get("dy") or 0.0))
            want_px = (float(sum(d[0] for d in dispatched)),
                       float(sum(d[1] for d in dispatched)))
            if (abs(got_px[0] - want_px[0]) > max(3.0, 0.03 * abs(want_px[0])) or
                    abs(got_px[1] - want_px[1]) > max(3.0, 0.03 * abs(want_px[1]))):
                print("  note   the renderer reported %+.0f/%+.0f px for %+.0f/%+.0f "
                      "dispatched; the run is judged on what the renderer "
                      "reported, because that is the client's input"
                      % (got_px[0], got_px[1], want_px[0], want_px[1]))
        print()
        if result["verdict"] == "pass":
            print("pointer-lock acceptance: PASS")
        else:
            print("pointer-lock acceptance: FAIL")
        if args.json:
            payload = dict(result)
            payload["core"] = {key: core.ready.get(key) for key in
                               ("version", "platform", "capture", "input",
                                "input_relative", "clipboard")}
            payload["run"] = {"moves": len(dispatched), "step": [args.step_x, args.step_y],
                              "interval_ms": args.interval_ms,
                              "drag_steps": args.drag_steps,
                              "modifiers": [c.get("code") for c in modifier_clicks],
                              "sweep_seconds": round(sweep_seconds, 2)}
            # Which reader produced the host numbers: an x11 run and a win32
            # run answer the same question over different platform calls, and
            # a report that does not say which one it was is ambiguous about
            # what a difference means.
            payload["host_input"] = cursor.backend
            payload["transport"] = transport
            # The per-message steps, so a surprising total can be read instead
            # of re-run: one warp-sized first step looks nothing like a queue
            # that scales every step.
            payload["rel_samples"] = rels[:60]
            payload["browser_samples"] = (browser_seen or {}).get("samples") or []
            path = write_summary(args.json, payload)
            print(f"report written to {path}")
        return 0 if result["verdict"] == "pass" else 1
    finally:
        if chrome_proc is not None:
            chrome_proc.terminate()
        core.stop()
        # Only the Win32 reader owns a hook thread; the X11 connection is
        # released with the process. Leaving the hook installed on a daemon
        # thread would keep the last run's callback in the system queue.
        close = getattr(cursor, "close", None)
        if close is not None:
            close()


def host_self_check() -> int:
    """Exercises the host reader alone, and says whether it answers.

    A run that fails at "the page never took the pointer lock" has two very
    different causes: the lock really was not taken, or the reader the verdict
    depends on is broken on this runner (no desktop, a hook the system refused,
    a virtual key that is not on the keymap). This mode touches nothing but the
    reader -- no core, no Chrome -- so the two can be told apart before the
    acceptance run is blamed. Every failure is the API's own message on stderr
    and a non-zero exit.
    """
    try:
        cursor = open_host_input()
        x, y = cursor.position()
        key = cursor.keycode("a")
        shift = cursor.keycode("Shift_L")
        control = cursor.keycode("Control_L")
        # Starting and stopping one recording window proves the hook installs
        # and its thread drains; an event already in flight is harmless.
        cursor.watch_buttons()
        cursor.button_events_detail(settle=0.1)
        held = cursor.button_held(1)
        print(f"host-input={cursor.backend} display={cursor.width}x{cursor.height} "
              f"position=({x},{y}) key(a)={key} shift={shift} ctrl={control} "
              f"button1_held={held}")
        close = getattr(cursor, "close", None)
        if close is not None:
            close()
        return 0
    except Exception as exc:  # noqa: BLE001 - the message is the report
        print(f"host self-check failed: {exc}", file=sys.stderr)
        return 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", help="path to molink-core")
    parser.add_argument("--web-root", help="path to the built web client")
    parser.add_argument("--chrome")
    parser.add_argument("--code", default="lockprobe0c0ffee5a5a5a5a5a5a5a5a5")
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    parser.add_argument("--lang")
    parser.add_argument("--moves", type=int, default=24)
    parser.add_argument("--step-x", type=int, default=10)
    parser.add_argument("--step-y", type=int, default=4)
    parser.add_argument("--interval-ms", type=float, default=16.0)
    parser.add_argument("--burst-moves", type=int, default=12)
    parser.add_argument("--wheel-notches", type=int, default=2)
    parser.add_argument("--drag-steps", type=int, default=6)
    parser.add_argument("--modifier-release-early", action="store_true",
                        help="negative control: lift each modifier before its "
                             "click, the way a client that loses it would")
    parser.add_argument("--lock-timeout", type=float, default=8.0)
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on WebSocket)")
    parser.add_argument("--json")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--host-self-check", action="store_true",
                        help="read the host pointer, keyboard and hook once, "
                             "with no core and no browser, and exit")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if args.host_self_check:
        return host_self_check()
    if not args.core or not args.web_root:
        parser.error("--core and --web-root are required unless --self-test "
                     "or --host-self-check")
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
