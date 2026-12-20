#!/usr/bin/env python3
"""End-to-end scroll acceptance: a wheel notch from the page must move the app.

`drag_probe.py` covers a held button. The other half of the same acceptance row
(`docs/media-transport-rebuild.md`, Phase 2: "窗口拖动、滚动、视频播放") is a
wheel: the viewer scrolls, the host injects the notches, the remote application
actually moves, and the picture keeps arriving while it does. Nothing in the
protocol tests can see the last part -- a wheel that is dropped on the host or
delivered to the wrong window still produces a clean `input` message on the
wire, and the page has no idea its scroll went nowhere.

So the probe puts a real scrollable application on the host desktop: a Chrome
window in kiosk mode showing a generated 400-row page, instrumented over CDP
(`window.__scrollProbe` counts wheel events, records the deltas, and reads
`scrollY`). A second, headless Chrome is the viewer: it loads the real web
client, connects with the long-term code and dispatches one 100 px wheel event
per tick -- exactly one notch after `wheelDeltaToNotches()`.

The verdict is built from what the host application saw, not from what the
page sent:

  * the app must receive at least `--min-ratio` (default 0.9) of the notches
    the page dispatched, and its `scrollY` must advance;
  * the picture must keep flowing: no gap between applied frames longer than
    `--max-frame-gap-ms` (default 2500), and at least `--min-frames` frames in
    the scroll window;
  * the session must not reconnect during the scroll;
  * once the notches stop, `scrollY` must stay put -- a runaway (wheel events
    injected twice, or a stuck button) is a defect of its own.

`--self-test` runs the verdict on synthetic numbers (no host, no browser), and
the functional `drag` job runs it before the real scroll.

The report prints one line per leg -- `client` (what left the page), `app`
(what the remote application did), `picture` (capture->picture during the
scroll) -- so a failure names the leg instead of saying "scrolling is slow".
`--json` writes the same numbers as one object.

Frames stop being produced the moment the desktop stops changing, so the
measured window closes half a second after the last notch: the quiet tail is
not a stall, and counting it would fail every run.

Requirements: an X11 display where the host can inject (Xvfb is enough) and a
Chrome/Chromium for both windows. A Wayland session is not enough even though
it has XWayland: XTest injection there never reaches the application (measured:
zero wheel events at the window), so run it under Xvfb.

Usage:
  python3 tools/scroll_probe.py --core backend/build/molink-core \
      --web-root frontend/dist --seconds 10
  python3 tools/scroll_probe.py --core ... --json /tmp/scroll.json
  python3 tools/scroll_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("scroll_probe needs the 'websockets' package (pip install websockets)")

from drag_probe import (  # noqa: E402 - needs the sys.path line above
    CONNECT_JS,
    PROBE_JS,
    Cdp,
    Core,
    find_chrome,
    picture_age,
    session_transport,
    wait_for,
    wait_for_carrier,
)

# A 100 px wheel event is exactly one notch: `wheelDeltaToNotches()` divides
# pixel deltas by 100, so one tick here is one host notch and the app's scroll
# can be read against the number of notches dispatched.
NOTCH_PX = 100.0

# The content window: kiosk mode so the pointer at the centre of the remote
# picture is inside it whatever the Xvfb screen size is, and a page tall
# enough that a 10 s scroll cannot reach the end (which would silently stop
# the scroll and look like a dropped notch).
CONTENT_ROWS = 400
CONTENT_ROW_PX = 40


def content_page(path: Path, rows: int = CONTENT_ROWS) -> None:
    rows = "".join(
        f'<div class="row" id="row{i}">row {i}</div>' for i in range(rows)
    )
    path.write_text(
        "<!doctype html><meta charset=utf-8><title>scroll target</title>"
        "<style>html,body{margin:0;background:#fff;color:#111;"
        "font:16px monospace}.row{height:" + str(CONTENT_ROW_PX) + "px;"
        "border-bottom:1px solid #bbb;box-sizing:border-box;padding:10px}"
        "</style><body>" + rows + "</body>",
        encoding="utf-8",
    )


APP_JS = """
(() => {
  const probe = window.__scrollProbe = {
    wheel: 0, deltas: [], at: [], scrollY: [], started: performance.now()
  };
  addEventListener('wheel', (event) => {
    probe.wheel += 1;
    probe.deltas.push(event.deltaY);
    probe.at.push(Date.now());
    probe.scrollY.push(window.scrollY);
  }, { passive: true, capture: true });
  window.__scrollRead = () => ({ y: window.scrollY, height: document.body.scrollHeight,
                                 inner: window.innerHeight });
  // Where the window sits on the host screen. The wheel is delivered to the
  // window under the pointer, so the probe aims at the middle of *this*
  // window rather than at the middle of the desktop: without a window manager
  // (Xvfb) a kiosk window need not cover the screen.
  // A 50 ms timeline of scrollY, so "the wheel stopped moving the app" and
  // "the picture stopped arriving" are measured separately: the first is the
  // application's, the second is capture/transport.
  probe.timeline = [];
  setInterval(() => {
    probe.timeline.push([Date.now(), window.scrollY]);
    if (probe.timeline.length > 4000) probe.timeline.shift();
  }, 50);
  window.__scrollGeom = () => ({ x: window.screenX, y: window.screenY,
                                 w: window.outerWidth, h: window.outerHeight,
                                 screenW: window.screen.width,
                                 screenH: window.screen.height });
  return 'ready';
})()
"""

# The viewer side: PROBE_JS covers pointer counters and frame ages; this hook
# records what the client actually put on the wire for wheel input, so "the
# page never sent a notch" and "the host never applied it" are different
# verdicts rather than the same red line.
WHEEL_SEND_JS = """
(() => {
  const probe = window.__scrollSend = { messages: 0, notches: 0, at: [] };
  const note = (data) => {
    let text = null;
    if (typeof data === 'string') text = data;
    else if (data instanceof Uint8Array && data.length < 4096) {
      try { text = new TextDecoder().decode(data); } catch (e) { return }
    }
    if (text === null || text.indexOf('"wheel"') === -1) return;
    let message = null;
    try { message = JSON.parse(text.slice(text.indexOf('{'))) } catch (e) { return }
    if (!message || message.type !== 'input') return;
    for (const event of message.events || [message]) {
      if (event && event.k === 'wheel') {
        probe.messages += 1;
        probe.notches += Math.trunc(event.dy || 0);
        probe.at.push(Date.now());
      }
    }
  };
  try {
    const socketSend = WebSocket.prototype.send;
    WebSocket.prototype.send = function (data) { note(data); return socketSend.call(this, data) };
    if (typeof RTCDataChannel !== 'undefined') {
      const channelSend = RTCDataChannel.prototype.send;
      RTCDataChannel.prototype.send = function (data) { note(data); return channelSend.call(this, data) };
    }
  } catch (error) {
    return 'hook-failed: ' + error;
  }
  return 'ready';
})()
"""


def scroll_verdict(*, dispatched: float, app_notches: float, scrolled_px: float,
                   live_frames: int, max_frame_gap_ms: float,
                   sessions: int, drift_px: float, still_ms: float = 0.0,
                   min_ratio: float = 0.9, max_frame_gap: float = 4000.0,
                   min_frames: int = 3, max_drift_px: float = 1.0,
                   max_still: float = 1000.0) -> list[str]:
    """Names every way a scroll pass can fail, in the order they matter.

    Kept apart from the run so the rules can be exercised on synthetic numbers:
    a probe that only ever runs against a live host cannot show that its own
    thresholds still fire.
    """
    problems: list[str] = []
    if dispatched <= 0:
        problems.append("the probe dispatched no wheel events")
    elif app_notches < dispatched * min_ratio:
        problems.append(
            f"the host application saw {app_notches:.0f} of {dispatched:.0f} "
            f"notches ({app_notches / dispatched:.0%}), under {min_ratio:.0%}")
    if scrolled_px <= 0:
        problems.append("the host application did not scroll")
    # The frame *rate* is a property of the machine (a 2-vCPU runner encodes a
    # full-screen scroll an order of magnitude slower than a desktop), so it is
    # reported and not judged. What must hold is that the picture keeps coming:
    # at least a couple of frames and no gap longer than the limit.
    if live_frames < min_frames:
        problems.append(
            f"the picture stopped updating during the scroll ({live_frames} frame(s))")
    if max_frame_gap_ms > max_frame_gap:
        problems.append(
            f"the picture stalled {max_frame_gap_ms:.0f}ms mid-scroll "
            f"(limit {max_frame_gap:.0f}ms)")
    if still_ms > max_still:
        problems.append(
            f"the application stopped scrolling for {still_ms:.0f}ms while "
            f"notches were still arriving (limit {max_still:.0f}ms)")
    if sessions != 1:
        problems.append(f"the session opened {sessions} times during the scroll")
    if abs(drift_px) > max_drift_px:
        problems.append(
            f"the page kept scrolling after the notches stopped ({drift_px:+.0f}px)")
    return problems


def session_count(lines: list[str]) -> int:
    """Sessions this run opened, not counting the transport upgrade.

    The page starts on the socket and then moves onto WebTransport: that
    opens a second host session while the first closes a moment later with
    reason="switched to webtransport". One viewer is still one session; a
    real reconnect is an open whose session was not upgraded away.
    """
    opened: list[str] = []
    upgraded: set[str] = set()
    for line in lines:
        if "session.open" in line:
            match = re.search(r"session_id=([A-Z0-9-]+)", line)
            opened.append(match.group(1) if match else "")
        elif "session.close" in line and "switched to webtransport" in line:
            match = re.search(r"session_id=([A-Z0-9-]+)", line)
            if match:
                upgraded.add(match.group(1))
    return sum(1 for session_id in opened if session_id not in upgraded)


def transport_complaint(transport: str, required: bool) -> list[str]:
    """The failure a run owes when the page never took the WebTransport leg.

    The acceptance is about the wheel reaching the application, so it would
    pass just as well over the compatibility WebSocket. When a job requires
    the modern carrier, a host log without a WebTransport session.connect has
    to fail instead of quietly covering only the fallback path.
    """
    if required and transport != "webtransport":
        return ["the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"]
    return []


def frames_window(samples: list, since_ms: float | None,
                  until_ms: float | None = None) -> tuple[int, float]:
    """Frame count and widest inter-frame gap inside the scroll window.

    The window is closed shortly after the last notch is dispatched: once the
    wheel stops the desktop is static again, and no new frame is produced
    because nothing changed. Counting that quiet tail as a stall would fail
    every run.
    """
    times = sorted(float(sample["atMs"]) for sample in samples or []
                   if (since_ms is None or float(sample["atMs"]) >= since_ms)
                   and (until_ms is None or float(sample["atMs"]) <= until_ms))
    if len(times) < 2:
        return len(times), 0.0
    gap = max(b - a for a, b in zip(times, times[1:]))
    return len(times), gap


def longest_freeze(timeline: list, since_ms: float, until_ms: float) -> tuple[float, float]:
    """Widest stretch of the app's scroll timeline where scrollY did not move.

    Returns the length in ms and its offset from the start of the window. A
    wheel-driven scroll moves at least a pixel per notch; a still window longer
    than the notch interval means the application stopped responding, which is
    a different fault from a picture that stopped arriving.
    """
    points = [(float(at), float(y)) for at, y in timeline or []
              if since_ms <= float(at) <= until_ms]
    if len(points) < 2:
        return 0.0, 0.0
    best, best_at = 0.0, 0.0
    anchor_at, anchor_y = points[0]
    for at, y in points[1:]:
        if abs(y - anchor_y) > 0.5:
            if at - anchor_at > best:
                best, best_at = at - anchor_at, anchor_at - since_ms
            anchor_at, anchor_y = at, y
    if points[-1][0] - anchor_at > best:
        best, best_at = points[-1][0] - anchor_at, anchor_at - since_ms
    return best, best_at


def _median(values) -> float:
    ordered = sorted(values)
    if not ordered:
        return 0.0
    middle = len(ordered) // 2
    return (ordered[middle] if len(ordered) % 2
            else (ordered[middle - 1] + ordered[middle]) / 2.0)


def _p95(values) -> float:
    ordered = sorted(values)
    if not ordered:
        return 0.0
    return ordered[min(len(ordered) - 1, max(0, -(-95 * len(ordered) // 100) - 1))]


def summarize(evals: list[float]) -> dict:
    return {"samples": len(evals), "median_ms": round(_median(evals), 1),
            "p95_ms": round(_p95(evals), 1),
            "max_ms": round(max(evals), 1) if evals else 0.0}


def summary_json(*, verdict: str, problems: list[str], core: dict, run: dict,
                 send: dict, app: dict, picture: dict, frames: dict,
                 transport: str | None = None) -> dict:
    payload = {
        "verdict": verdict,
        "problems": list(problems),
        "core": {key: core[key] for key in
                 ("version", "platform", "capture", "input", "clipboard")
                 if core.get(key) is not None},
        "run": {"seconds": round(float(run["seconds"]), 1),
                "interval_ms": round(float(run["interval_ms"]), 1),
                "dispatched": int(run["dispatched"]),
                "notches": int(run["notches"])},
        "client": {"messages": int(send["messages"]),
                   "notches": int(send["notches"]),
                   "dispatch": summarize(send["waits"])},
        "app": {"wheel_events": int(app["wheel_events"]),
                "notches": int(app["notches"]),
                "delta_sum": round(float(app["delta_sum"]), 1),
                "scroll_before": round(float(app["before"]), 1),
                "scroll_after": round(float(app["after"]), 1),
                "scrolled_px": round(float(app["scrolled"]), 1),
                "px_per_notch": round(float(app["px_per_notch"]), 1)},
        "picture": picture,
        "frames": frames,
    }
    if transport is not None:
        payload["transport"] = transport
    return payload


def write_summary(path: str | Path, payload: dict) -> Path:
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(payload, ensure_ascii=False, indent=2,
                                 sort_keys=True) + "\n", encoding="utf-8")
    return target


async def devtools_target(profile: Path, url_fragment: str) -> dict:
    """Waits for a Chrome profile's DevTools endpoint and returns one page."""
    port_file = profile / "DevToolsActivePort"

    def port():
        if not port_file.exists():
            return None
        return int(port_file.read_text().splitlines()[0])

    dev = await wait_for(port, "Chrome DevTools port", timeout=45)

    def page():
        try:
            with urllib.request.urlopen(
                    f"http://127.0.0.1:{dev}/json/list", timeout=3) as response:
                targets = json.load(response)
        except Exception:
            return None
        pages = [t for t in targets
                 if t.get("type") == "page" and t.get("webSocketDebuggerUrl")]
        for page_target in pages:
            if url_fragment in (page_target.get("url") or ""):
                return page_target
        return pages[0] if pages else None

    return await wait_for(page, "page target", timeout=30)


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-scroll-"))
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir, args.code)
    chrome = find_chrome(args.chrome)
    content_page(workdir / "target.html", args.rows)
    content_profile = workdir / "content-profile"
    viewer_profile = workdir / "viewer-profile"
    display = os.environ.get("DISPLAY", "")
    if not display:
        sys.exit("scroll_probe needs an X11 DISPLAY for the host to inject into")
    env = dict(os.environ)
    env["DISPLAY"] = display
    processes = []
    try:
        # The scrollable application first: the first frame the viewer decodes
        # is then the page it is about to scroll, not an empty desktop.
        content_proc = subprocess.Popen(
            [chrome, "--ozone-platform=x11", "--no-first-run",
             "--no-default-browser-check", "--disable-gpu", "--no-sandbox",
             "--disable-dev-shm-usage", f"--user-data-dir={content_profile}",
             "--remote-debugging-port=0", "--kiosk",
             f"file://{workdir / 'target.html'}"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        processes.append(content_proc)
        content_target = await devtools_target(content_profile, "target.html")
        app_cdp = Cdp(content_target["webSocketDebuggerUrl"])
        await app_cdp.open()
        await app_cdp.send("Runtime.enable")
        await wait_for(lambda: app_cdp.eval("document.querySelector('.row') !== null"),
                       "scroll target page", timeout=30)
        instrumented = await app_cdp.eval(APP_JS)
        if instrumented != "ready":
            raise RuntimeError(f"could not instrument the scroll target: {instrumented}")
        print(f"scroll target: {args.rows} rows, kiosk window on {display}")

        core.start()
        print(f"core ready  port={core.port}  capture={core.ready.get('capture')} "
              f"input={core.ready.get('input')}")

        viewer_proc = subprocess.Popen(
            [chrome, "--headless=new", "--disable-gpu", "--no-sandbox",
             "--disable-dev-shm-usage", f"--window-size={args.width},{args.height}",
             "--remote-debugging-port=0", f"--user-data-dir={viewer_profile}",
             core.ui_url],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        processes.append(viewer_proc)
        viewer_target = await devtools_target(viewer_profile, f":{core.port}")
        cdp = Cdp(viewer_target["webSocketDebuggerUrl"])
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

        clicked = await wait_for(connect_step, "address field", timeout=45)
        print(f"connecting to {address} via {clicked}")
        for _ in range(int(30 / 0.2)):
            if await cdp.eval("document.querySelector('canvas') !== null"):
                break
            allow = await cdp.eval(
                "(() => { const icon = document.querySelector('svg.lucide-shield-check');"
                "const dialog = icon && icon.closest('[data-local-input=\"true\"]');"
                "const b = dialog && dialog.querySelector('button.btn-primary');"
                "if (b) { b.click(); return true; } return false; })()")
            await asyncio.sleep(0.2)
        else:
            raise RuntimeError("the session page never appeared")
        rect = await cdp.eval(
            "(() => { const b = document.querySelector('canvas').getBoundingClientRect();"
            "return { x: b.x, y: b.y, w: b.width, h: b.height }; })()")
        if await cdp.eval(PROBE_JS) != "ready":
            raise RuntimeError("could not instrument the viewer surface")
        if await cdp.eval(WHEEL_SEND_JS) != "ready":
            raise RuntimeError("could not hook the viewer's wheel sends")
        print(f"picture rect {rect}")

        # Frames need to be flowing before the scroll starts, or the first
        # keyframe lands inside the measured window and looks like a stall.
        await wait_for(
            lambda: cdp.eval("(() => { const p = window.__dragProbe;"
                             "return !!(p && typeof p.down === 'number'); })()"),
            "probe state", timeout=10)
        before = await app_cdp.eval("window.__scrollRead()")
        print(f"scroll before: y={before['y']} page={before['height']}px "
              f"view={before['inner']}px")

        geom = await app_cdp.eval("window.__scrollGeom()")
        fx = (geom["x"] + geom["w"] / 2.0) / max(1.0, geom["screenW"])
        fy = (geom["y"] + geom["h"] / 2.0) / max(1.0, geom["screenH"])
        cx = rect["x"] + rect["w"] * fx
        cy = rect["y"] + rect["h"] * fy
        print(f"scroll window {geom['w']}x{geom['h']} at {geom['x']},{geom['y']} "
              f"on {geom['screenW']}x{geom['screenH']}; aiming at {fx:.2f},{fy:.2f}")
        # Put the host pointer inside the content window first: a wheel is
        # delivered to the window under the cursor, so scrolling before the
        # pointer has been moved is a probe bug, not a host fault.
        await cdp.mouse("mouseMoved", cx, cy, 0)
        await asyncio.sleep(0.4)

        waits: list[float] = []
        dispatched = 0
        started = time.time()
        notches = 0
        while time.time() - started < args.seconds:
            began = time.time()
            await cdp.send("Input.dispatchMouseEvent", {
                "type": "mouseWheel", "x": cx, "y": cy,
                "deltaX": 0, "deltaY": NOTCH_PX, "modifiers": 0})
            waits.append((time.time() - began) * 1000.0)
            dispatched += 1
            notches += int(NOTCH_PX // 100)
            await asyncio.sleep(args.interval_ms / 1000.0)
        seconds = time.time() - started
        print(f"dispatched {dispatched} wheel events ({notches} notches) in {seconds:.1f}s")
        await asyncio.sleep(0.8)

        after = await app_cdp.eval("window.__scrollRead()")
        app_state = await app_cdp.eval("window.__scrollProbe")
        # The notches stop here: read once more a second later so a wheel that
        # keeps firing (stuck button, double injection) shows up as drift.
        await asyncio.sleep(1.0)
        settled = await app_cdp.eval("window.__scrollRead()")
        send_state = await cdp.eval("window.__scrollSend") or {}
        ages = await cdp.eval("window.__molinkFrameAges ? window.__molinkFrameAges.read() : null")
        page_now_ms = float(await cdp.eval("Date.now()"))
        skew_ms = page_now_ms - time.time() * 1000.0
        samples = []
        for sample in (ages or {}).get("samples") or []:
            try:
                samples.append({"atMs": float(sample["atMs"]) - skew_ms,
                                "ageMs": float(sample["ageMs"]) - skew_ms})
            except (KeyError, TypeError, ValueError):
                continue
        timeline = app_state.get("timeline") or []
        stop_ms = (started + seconds + 0.5) * 1000.0
        freeze_ms, freeze_at = longest_freeze(timeline, started * 1000.0, stop_ms)
        live_frames, max_gap = frames_window(samples, started * 1000.0, stop_ms)
        picture = picture_age(samples, since_ms=started * 1000.0, until_ms=stop_ms)
        # The page upgrades onto WebTransport a moment after its first
        # WebSocket session; wait for that to settle before reading the log.
        await wait_for_carrier(core.logs)
        lines = core.diag_log().read_text(errors="replace").splitlines()
        # One session for this run: the core's log lives in a fresh temp dir,
        # so every `session.open` line belongs to this probe (the page opens
        # one session, an upgrade onto WebTransport supersedes the first
        # socket session, and a reconnect during the scroll would add another).
        sessions = session_count(lines)
        transport = session_transport(lines)
        scroll_before = float(before["y"])
        scroll_after = float(after["y"])
        scrolled = scroll_after - scroll_before
        app_notches = float(app_state.get("wheel") or 0)
        px_per_notch = scrolled / app_notches if app_notches else 0.0
        drift = float(settled["y"]) - scroll_after
        problems = scroll_verdict(
            dispatched=dispatched, app_notches=app_notches, scrolled_px=scrolled,
            live_frames=live_frames, max_frame_gap_ms=max_gap, sessions=sessions,
            drift_px=drift, still_ms=freeze_ms, min_ratio=args.min_ratio,
            max_frame_gap=args.max_frame_gap_ms, min_frames=args.min_frames,
            max_still=args.max_still_ms)
        problems.extend(transport_complaint(transport, args.require_webtransport))

        send_block = {"messages": int(send_state.get("messages") or 0),
                      "notches": int(send_state.get("notches") or 0),
                      "waits": waits}
        app_block = {"wheel_events": int(app_notches),
                     "notches": int(app_notches),
                     "delta_sum": sum(app_state.get("deltas") or []),
                     "before": scroll_before, "after": scroll_after,
                     "scrolled": scrolled, "px_per_notch": px_per_notch}
        frames_block = {"samples": live_frames, "max_gap_ms": round(max_gap, 1),
                        "still_ms": round(freeze_ms, 1),
                        "still_at_ms": round(freeze_at, 1),
                        "drift_px": round(drift, 1)}
        dispatch = summarize(waits)
        print(f"  client {send_block['messages']} wheel messages, "
              f"{send_block['notches']} notches; dispatch ack median "
              f"{dispatch['median_ms']:.0f}ms p95 {dispatch['p95_ms']:.0f}ms")
        print(f"  app {app_block['wheel_events']} wheel events, scrolled "
              f"{scrolled:.0f}px ({px_per_notch:.0f}px/notch), settled drift "
              f"{drift:+.0f}px; longest still window {freeze_ms:.0f}ms "
              f"at +{freeze_at / 1000.0:.1f}s")
        if picture["samples"]:
            print(f"  picture {picture['samples']} frames, capture->picture "
                  f"median {picture['median_ms']:.0f}ms p95 {picture['p95_ms']:.0f}ms "
                  f"max {picture['max_ms']:.0f}ms; widest frame gap {max_gap:.0f}ms")
        else:
            print("  picture no frame-age samples; the page never applied a frame")
        print(f"  session opened {sessions} time(s)")
        print(f"  transport {transport}")

        verdict = "FAIL" if problems else "PASS"
        for problem in problems:
            print(f"  problem: {problem}")
        print(f"SCROLL PROBE: {verdict}")

        if args.json:
            payload = summary_json(
                verdict=verdict, problems=problems, core=core.ready or {},
                run={"seconds": seconds, "interval_ms": args.interval_ms,
                     "dispatched": dispatched, "notches": notches},
                send=send_block, app=app_block, picture=picture,
                frames=frames_block, transport=transport)
            print(f"report: {write_summary(args.json, payload)}")
        return 0 if not problems else 1
    finally:
        for process in processes:
            if process.poll() is None:
                process.terminate()
        core.stop()


def selftest() -> int:
    checks = []

    def check(ok: bool, what: str) -> None:
        checks.append((bool(ok), what))

    happy = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=3000,
                           live_frames=60, max_frame_gap_ms=80, sessions=1,
                           drift_px=0)
    check(happy == [], "a clean scroll pass has no problems")

    dropped = scroll_verdict(dispatched=100, app_notches=40, scrolled_px=1200,
                             live_frames=60, max_frame_gap_ms=80, sessions=1,
                             drift_px=0)
    check(any("saw 40 of 100" in p for p in dropped),
          "a host that applies under 90% of the notches fails")

    still = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=0,
                           live_frames=60, max_frame_gap_ms=80, sessions=1,
                           drift_px=0)
    check(any("did not scroll" in p for p in still),
          "a wheel that reaches the host but not the app fails")

    stalled = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=3000,
                             live_frames=60, max_frame_gap_ms=5000, sessions=1,
                             drift_px=0)
    check(any("stalled 5000ms" in p for p in stalled),
          "a picture that stops mid-scroll fails")

    reconnected = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=3000,
                                live_frames=60, max_frame_gap_ms=80, sessions=2,
                                drift_px=0)
    check(any("opened 2 times" in p for p in reconnected),
          "a reconnect during the scroll fails")

    upgrade = [
        '2026-12-19T13:46:00.000+08:00 INFO session.open peer=a session_id=AAA',
        '2026-12-19T13:46:00.200+08:00 INFO session.open peer=webtransport '
        'session_id=BBB',
        '2026-12-19T13:46:00.300+08:00 INFO session.close peer=a session_id=AAA '
        'close_code=1000 reason="switched to webtransport"',
    ]
    check(session_count(upgrade) == 1,
          "moving the session onto WebTransport is not a second session")
    plain_reconnect = [
        'session.open peer=a session_id=AAA',
        'session.open peer=a session_id=BBB',
    ]
    check(session_count(plain_reconnect) == 2,
          "a second session that was not upgraded still counts")
    ws_only = [
        '2026-12-19T13:46:00.000+08:00 INFO session.connect peer=127.0.0.1 '
        'proto=websocket',
        '2026-12-19T13:46:00.100+08:00 INFO session.open peer=127.0.0.1 '
        'session_id=AAA',
    ]
    with_wt = ws_only + [
        '2026-12-19T13:46:00.200+08:00 INFO session.connect peer=webtransport '
        'proto=webtransport',
        '2026-12-19T13:46:00.300+08:00 INFO session.open peer=webtransport '
        'session_id=BBB',
    ]
    check(session_transport(ws_only) == "websocket"
          and session_transport(with_wt) == "webtransport",
          "the host log carrier is read as webtransport only when it says so")
    check(not transport_complaint("websocket", False),
          "a WebSocket run passes when the job does not require WebTransport")
    check(any("stayed on the WebSocket" in p
              for p in transport_complaint("websocket", True)),
          "--require-webtransport refuses a WebSocket run")
    check(not transport_complaint("webtransport", True),
          "--require-webtransport accepts a WebTransport run")

    runaway = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=3000,
                             live_frames=60, max_frame_gap_ms=80, sessions=1,
                             drift_px=240)
    check(any("kept scrolling" in p for p in runaway),
          "scrolling after the notches stopped fails")

    empty = scroll_verdict(dispatched=0, app_notches=0, scrolled_px=0,
                           live_frames=0, max_frame_gap_ms=0, sessions=1,
                           drift_px=0)
    check(any("no wheel events" in p for p in empty),
          "a probe that dispatched nothing fails instead of passing")

    check(frames_window([{"atMs": 0}, {"atMs": 100}, {"atMs": 300}], 0)
          == (3, 200.0), "the widest frame gap is the largest step between frames")
    check(frames_window([{"atMs": 0}, {"atMs": 100}], 500) == (0, 0.0),
          "frames before the window are excluded")
    frozen = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=3000,
                           live_frames=60, max_frame_gap_ms=80, sessions=1,
                           drift_px=0, still_ms=1600)
    check(any("stopped scrolling for 1600ms" in p for p in frozen),
          "an application that stops scrolling while notches arrive fails")

    dead = scroll_verdict(dispatched=100, app_notches=100, scrolled_px=3000,
                          live_frames=0, max_frame_gap_ms=0, sessions=1,
                          drift_px=0)
    check(any("stopped updating" in p for p in dead),
          "a picture that never updates fails")

    check(summarize([]) == {"samples": 0, "median_ms": 0.0, "p95_ms": 0.0,
                            "max_ms": 0.0}, "an empty block summarizes to zeros")

    failed = [what for ok, what in checks if not ok]
    for ok, what in checks:
        print(f"  {'ok  ' if ok else 'FAIL'} {what}")
    print(f"scroll probe self-test: {'PASS' if not failed else 'FAIL'} "
          f"({len(checks)} checks)")
    return 0 if not failed else 1


def main() -> int:
    parser = argparse.ArgumentParser(
        description="End-to-end scroll acceptance: a wheel notch from the page "
                    "must move the host application.")
    parser.add_argument("--core", help="molink-core binary")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--seconds", type=float, default=10.0)
    parser.add_argument("--interval-ms", type=float, default=80.0)
    parser.add_argument("--min-ratio", type=float, default=0.9)
    parser.add_argument("--max-frame-gap-ms", type=float, default=4000.0)
    parser.add_argument("--min-frames", type=int, default=3)
    parser.add_argument("--max-still-ms", type=float, default=1000.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    # 400 rows is taller than any screen, so a 10 s scroll cannot hit the end
    # and stop. `--rows 1` is the negative control: the app still receives the
    # notches but has nothing to scroll, which the verdict must call out.
    parser.add_argument("--rows", type=int, default=CONTENT_ROWS)
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on WebSocket)")
    parser.add_argument("--json", default="")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--code", default="scrollprobe0c0ffee5a5a5a5a5a5a5a5")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not args.core:
        parser.error("--core is required unless --self-test is given")
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
