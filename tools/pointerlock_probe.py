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

`--self-test` runs the analysis on synthetic runs (no host, no browser): a good
run passes, and a lost host displacement, an absolute move while locked, a
missing rel claim, one message per move, and a rel after unlock are each
rejected on their own line.

Requirements: an X display for the host, headless Chrome, and libX11 for the
pointer read. On CI: `xvfb-run -a python3 tools/pointerlock_probe.py ...`.

Usage:
  python3 tools/pointerlock_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/pointerlock_probe.py --core ... --chrome /path/to/chrome
  python3 tools/pointerlock_probe.py --core ... --json /tmp/pointerlock.json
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
    wait_for,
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
    rels: [], moves: [], events: 0, locked: null,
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


class HostCursor:
    """The host pointer's position, straight from the X server.

    Read with `XQueryPointer` instead of asking the host to report: the verdict
    must not be built from the same code path it is testing. On a host without
    X11 the probe says so rather than reporting an unmeasured success.
    """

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

    def position(self) -> tuple[int, int]:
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
        return int(rx.value), int(ry.value)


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


def rounded_pixels(rels: list[dict], host_size: tuple[int, int]) -> tuple[float, float]:
    """What the host pointer should travel, rounding each step like the host.

    `scale_relative` (input/display_rect.h) multiplies by the display size and
    `lround`s every message, so 25 steps of 5.57 px are 25 steps of 6 px --
    150 px of motion become 161 px of displacement. Predicting that here is
    what lets the verdict hold the host to two pixels instead of excusing half
    a pixel per message.
    """
    def lround(value: float) -> int:
        return int(math.floor(value + 0.5)) if value >= 0 else int(math.ceil(value - 0.5))

    dx = sum(lround(float(r.get("dx") or 0.0) * host_size[0]) for r in rels)
    dy = sum(lround(float(r.get("dy") or 0.0) * host_size[1]) for r in rels)
    return float(dx), float(dy)


def judge(*, dispatched: list[tuple[int, int]], rect: tuple[float, float],
          host_size: tuple[int, int], rels: list[dict],
          browser: dict | None = None,
          moves_while_locked: int,
          host_before: tuple[int, int], host_after: tuple[int, int],
          locked: bool, page_errors: list[str], page_events: int,
          burst: dict | None = None, session: dict | None = None,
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
    for error in page_errors:
        if error not in ("pointerlockerror",) or locked:
            problems.append(f"page reported {error}")

    if rels and (abs(got_dx - claim_dx) > norm_tolerance or
                 abs(got_dy - claim_dy) > norm_tolerance):
        problems.append(
            "the page sent %.5f/%.5f of the picture for the %.5f/%.5f the "
            "%s reported" % (got_dx, got_dy, claim_dx, claim_dy, reported))
    if rels:
        # Each message is rounded to whole pixels by the host, and the expected
        # displacement above already applies that rounding per message; what is
        # left is the X pointer's own pixel grid, so two pixels is the bar.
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
    if result.get("burst"):
        burst = result["burst"]
        lines.append("  burst  %d moves in one frame window -> %d messages"
                     % (burst["events"], burst["messages"]))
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

    # The page dropped motion: fewer rel steps than the browser reported to it.
    short = rel_run(rels=[{"t": 1.0, "dx": step["dx"], "dy": step["dy"]}] * 12)
    if short["verdict"] != "fail" or not any("browser reported" in p for p in short["problems"]):
        failures.append("lost page motion passed: %s" % short["problems"])

    # A stray absolute position while locked: it would yank the remote pointer.
    stray = rel_run(moves_while_locked=2)
    if stray["verdict"] != "fail" or not any("absolute moves" in p for p in stray["problems"]):
        failures.append("an absolute move while locked passed: %s" % stray["problems"])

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

    # The rendered lines name the three numbers a reader needs.
    rendered = report_lines(good)
    for needle in ("lock   held", "24 rel messages", "moved +240/+96 px"):
        if not any(needle in line for line in rendered):
            failures.append("the report line %r is missing: %s" % (needle, rendered))
    if any("FAIL" in line for line in rendered):
        failures.append("a passing run printed a failure line: %s" % rendered)

    if failures:
        print("pointer-lock probe self-test: FAIL")
        for failure in failures:
            print("  - " + failure)
        return 1
    print("pointer-lock probe self-test: PASS (lock held, page rel sum vs "
          "dispatched motion, host displacement, absolute move while locked, "
          "missing lock, per-frame coalescing, rel after unlock, refused lock, "
          "session reset, report lines)")
    return 0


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
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir, args.code)
    chrome = find_chrome(args.chrome)
    cursor = HostCursor()
    profile = workdir / "chrome-profile"
    chrome_proc = None
    try:
        core.start()
        print(f"core ready  port={core.port}  input={core.ready.get('input')}  "
              f"capture={core.ready.get('capture')}  "
              f"display={cursor.width}x{cursor.height}")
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

        # The renderer delivers its lock warp together with the first move it
        # reports after the lock (measured: one step of ~100 x 205 px on this
        # page, whatever the click position was). It is the browser's doing,
        # not the client's, so one priming move is dispatched and the warp is
        # counted there; the measurement starts after it.
        total_x = args.moves * args.step_x + args.burst_moves
        total_y = args.moves * args.step_y + args.burst_moves
        at_x = rect["x"] + rect["w"] * 0.25 - total_x / 2
        at_y = rect["y"] + rect["h"] * 0.2 - total_y / 2
        at_x += 1
        at_y += 1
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
        print("lock warp  the renderer reported %+.0f/%+.0f px with the first "
              "move after the lock (excluded)" % (float(warp.get("dx") or 0),
                                                  float(warp.get("dy") or 0)))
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
            at_x += args.step_x
            at_y += args.step_y
            await cdp.send("Input.dispatchMouseEvent", {
                "type": "mouseMoved", "x": at_x, "y": at_y,
                "button": "none", "buttons": 0})
            dispatched.append((args.step_x, args.step_y))
            await asyncio.sleep(args.interval_ms / 1000.0)
        sweep_seconds = time.time() - sweep_started
        print(f"sweep {len(dispatched)} moves in {sweep_seconds:.1f}s "
              f"(+{args.step_x}/+{args.step_y} px each)")

        # A burst inside one animation frame: the queue must merge these, not
        # write one message per move. They are posted rather than awaited,
        # because Chrome acknowledges a dispatched move only after the frame
        # that consumed it -- awaiting each one would pace the burst at one
        # move per frame and leave nothing to merge.
        burst_events = 0
        burst_started = time.time()
        if args.burst_moves > 0:
            for _ in range(args.burst_moves):
                at_x += 1
                at_y += 1
                await cdp.post("Input.dispatchMouseEvent", {
                    "type": "mouseMoved", "x": at_x, "y": at_y,
                    "button": "none", "buttons": 0})
                dispatched.append((1, 1))
                burst_events += 1
            await asyncio.sleep(0.2)
        burst_seconds = time.time() - burst_started
        # Every step has to be applied before the pointer is read: a rel
        # message in flight would be missing from the displacement and read as
        # a host that lost motion.
        after = await wait_still(cursor)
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

        rels = [r for r in probe.get("rels") or []]
        burst_rels = [r for r in rels
                      if (float(r.get("t") or 0) - skew_ms) / 1000.0 >= burst_started]
        burst = None
        if burst_events:
            burst = {"events": burst_events, "messages": len(burst_rels),
                     "seconds": round(burst_seconds, 2)}
        moves_while_locked = len(probe.get("moves") or [])

        lines = core.diag_log().read_text(errors="replace").splitlines()
        session_id = None
        for line in reversed(lines):
            hit = re.search(r"session.open .*session_id=([A-Z0-9-]+)", line)
            if hit:
                session_id = hit.group(1)
                break
        session = parse_session(lines, session_id) if session_id else None

        result = judge(
            dispatched=dispatched, rect=rel_lock,
            host_size=(cursor.width, cursor.height), rels=rels,
            browser=probe.get("browser") or {},
            moves_while_locked=moves_while_locked,
            host_before=before, host_after=after,
            locked=locked_during,
            page_errors=list(probe.get("errors") or []),
            page_events=int(probe.get("events") or 0),
            burst=burst, session=session)

        print()
        print("--- pointer lock -------------------------------------------")
        for line in report_lines(result):
            print(line)
        claimed = result["page"]
        if claimed["claim_from"] == "browser":
            # Say it once, and only when it matters: the renderer reported more
            # or less motion than the probe dispatched (a locked pointer is
            # warped by the browser), and the verdict follows the renderer,
            # which is what the client is actually given.
            got_px = (float((probe.get("browser") or {}).get("dx") or 0.0),
                      float((probe.get("browser") or {}).get("dy") or 0.0))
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
                              "sweep_seconds": round(sweep_seconds, 2)}
            # The per-message steps, so a surprising total can be read instead
            # of re-run: one warp-sized first step looks nothing like a queue
            # that scales every step.
            payload["rel_samples"] = rels[:60]
            payload["browser_samples"] = (probe.get("browser") or {}).get("samples") or []
            path = write_summary(args.json, payload)
            print(f"report written to {path}")
        return 0 if result["verdict"] == "pass" else 1
    finally:
        if chrome_proc is not None:
            chrome_proc.terminate()
        core.stop()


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
    parser.add_argument("--lock-timeout", type=float, default=8.0)
    parser.add_argument("--json")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not args.core or not args.web_root:
        parser.error("--core and --web-root are required unless --self-test")
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
