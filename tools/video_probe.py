#!/usr/bin/env python3
"""End-to-end video playback acceptance: the picture must keep up with a film.

The third row of Phase 2 in `docs/media-transport-rebuild.md` ("窗口拖动、
滚动、视频播放"). Drag and scroll exercise the input path while the screen
changes *because of what the viewer sent*; video is the other direction: the
host screen changes on its own at a fixed cadence, and the question is whether
the picture the viewer gets stays behind by a bounded amount and keeps coming.

So the probe puts a real film on the host desktop -- a generated VP9 clip in a
kiosk Chrome window, playing full screen -- and a real web client in a second,
headless Chrome. The verdict is built from both sides:

  * the host really played the film: its own `requestVideoFrameCallback`
    counters show presented frames and the media clock advanced by about the
    wall-clock length of the window (a paused or stalled decoder cannot pass);
  * the picture kept arriving: at least --min-frames applied in the window and
    no gap between them longer than --max-frame-gap-ms;
  * the picture stayed recent: capture->picture age (the host's capture stamp
    against the page's own clock -- one machine, so it is the end-to-end
    number) p95 under --max-p95-ms and max under --max-latency-ms;
  * the session did not reconnect.

Frame *rate* is reported but not judged: a 2-vCPU CI runner encodes a
full-screen film an order of magnitude slower than a desktop, exactly as with
the scroll probe. Latency is judged, because "bounded" is the property under
test; the default ceilings (800 ms p95, 3 s max, 6 s frame gap) are budgets for
a loaded runner, not targets -- a desktop run measures 13-115 ms.

`--paused` is the negative control: the page loads the same film but leaves it
paused, so the desktop is static and the host presents no frames. The verdict
must then name the host, not the transport.

`--self-test` runs the verdict on synthetic numbers (no host, no browser); the
functional `drag` job runs it before the real playback.

The clip is generated with ffmpeg (`testsrc2`: moving shapes plus a running
timer, so every frame differs). If ffmpeg is missing the probe says so instead
of silently testing a blank desktop.

Usage:
  python3 tools/video_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist --seconds 10
  python3 tools/video_probe.py --core ... --json /tmp/video.json
  python3 tools/video_probe.py --core ... --paused      # negative control
  python3 tools/video_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import shutil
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
    sys.exit("video_probe needs the 'websockets' package (pip install websockets)")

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

# A minute of film: longer than any run, so the media clock never wraps and
# `played` is a plain subtraction.
CLIP_SECONDS = 60
CLIP_WIDTH = 960
CLIP_HEIGHT = 540
CLIP_FPS = 30


def make_clip(path: Path, ffmpeg: str) -> None:
    """One minute of moving test pattern as VP9/WebM.

    VP9 rather than H.264: Chromium builds without proprietary codecs play it,
    and so does google-chrome. `testsrc2` carries moving shapes and a running
    timer, so consecutive frames always differ and a capture pipeline that
    silently drops repeats cannot pass by showing the same picture.
    """
    command = [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "lavfi", "-i",
        f"testsrc2=size={CLIP_WIDTH}x{CLIP_HEIGHT}:rate={CLIP_FPS}",
        "-t", str(CLIP_SECONDS), "-c:v", "libvpx-vp9", "-b:v", "1200k",
        # Realtime speed: the clip is a moving target, not a quality sample,
        # and a two-core CI runner must not spend minutes encoding it.
        "-deadline", "realtime", "-cpu-used", "8", "-row-mt", "1",
        "-pix_fmt", "yuv420p", "-an", str(path),
    ]
    result = subprocess.run(command, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)
    if result.returncode != 0 or not path.exists() or path.stat().st_size < 1024:
        raise RuntimeError("ffmpeg could not build the test clip:\n"
                           + (result.stdout or "")[-800:])


def content_page(path: Path) -> None:
    path.write_text(
        "<!doctype html><meta charset=utf-8><title>video target</title>"
        "<style>html,body{margin:0;height:100%;background:#000}"
        "video{width:100vw;height:100vh;object-fit:contain;background:#000}"
        "</style><body><video id=clip src=\"clip.webm\" muted loop "
        "playsinline autoplay></video></body>",
        encoding="utf-8",
    )


# Host side: the film's own presentation timeline. `requestVideoFrameCallback`
# fires once per frame actually composited, with the media time of that frame,
# so "the host played it" is measured from the decoder rather than from a
# promise that play() was called. A 100 ms sample of currentTime/paused/
# readyState backs it up when the callback never fires at all (a decoder that
# fails to start must say so).
APP_JS = """
(() => {
  const video = document.getElementById('clip');
  const probe = window.__videoProbe = {
    presented: 0, mediaTime: [], at: [], ticks: [],
    started: Date.now(), width: 0, height: 0, error: '', stalledAt: null
  };
  const onFrame = (now, meta) => {
    probe.presented += 1;
    probe.mediaTime.push(meta ? meta.mediaTime : video.currentTime);
    probe.at.push(Date.now());
    if (meta && meta.width) {
      probe.width = meta.width;
      probe.height = meta.height;
    }
    if (video.requestVideoFrameCallback) video.requestVideoFrameCallback(onFrame);
  };
  if (video.requestVideoFrameCallback) video.requestVideoFrameCallback(onFrame);
  video.addEventListener('error', () => {
    probe.error = (video.error && video.error.message) || 'media error';
  });
  setInterval(() => {
    probe.ticks.push([Date.now(), video.currentTime, video.paused,
                      video.readyState, video.videoWidth, video.videoHeight]);
    if (probe.ticks.length > 4000) probe.ticks.shift();
  }, 100);
  window.__videoRead = () => ({
    t: video.currentTime, paused: video.paused, ready: video.readyState,
    duration: video.duration, w: video.videoWidth, h: video.videoHeight,
    error: probe.error
  });
  return 'ready';
})()
"""


# Installed before the page loads: counts what actually reaches it. A core
# log that says "sent 80 frames" plus a page that received none splits a
# frozen picture into a transport loss; a page that received them and applied
# none is the client's own filter. Both look identical from `picture 0 frames`.
RX_JS = """
(() => {
  const state = window.__molinkRx = { messages: 0, bytes: 0,
                                      big: 0, bigBytes: 0 };
  const count = (data) => {
    let n = 0;
    if (typeof data === 'string') n = data.length;
    else if (data && typeof data.byteLength === 'number') n = data.byteLength;
    state.messages += 1;
    state.bytes += n;
    if (n > 4096) { state.big += 1; state.bigBytes += n; }
  };
  const Native = window.WebSocket;
  if (!Native) return;
  const hook = (ws) => {
    if (!ws || ws.__molinkRxHooked) return ws;
    ws.__molinkRxHooked = true;
    Native.prototype.addEventListener.call(ws, 'message',
                                           (event) => count(event.data));
    return ws;
  };
  const Wrapped = function (url, protocols) {
    return hook(protocols === undefined ? new Native(url)
                                        : new Native(url, protocols));
  };
  Object.setPrototypeOf(Wrapped, Native);
  Wrapped.prototype = Native.prototype;
  window.WebSocket = Wrapped;
})()
"""


def video_verdict(*, seconds: float, played_s: float, presented: int,
                  max_present_gap_ms: float, live_frames: int,
                  max_frame_gap_ms: float, latency_p95_ms: float,
                  latency_max_ms: float, sessions: int,
                  host_sent: int | None = None,
                  min_played_ratio: float = 0.85,
                  max_present_gap: float = 2000.0, min_frames: int = 3,
                  max_frame_gap: float = 6000.0, max_p95: float = 800.0,
                  max_latency: float = 3000.0) -> list[str]:
    """Names every way a playback pass can fail, in the order they matter.

    Apart from the run so the rules can be exercised on synthetic numbers: a
    probe that only ever runs against a live host cannot show that its own
    thresholds still fire.
    """
    problems: list[str] = []
    if seconds <= 0:
        problems.append("the probe measured nothing")
        return problems
    if presented <= 0:
        problems.append("the host presented no video frames")
    if played_s < seconds * min_played_ratio:
        problems.append(
            f"the host film advanced only {played_s:.1f}s in {seconds:.1f}s "
            f"(under {min_played_ratio:.0%}): it was not really playing")
    if presented > 0 and max_present_gap_ms > max_present_gap:
        problems.append(
            f"the host film itself froze for {max_present_gap_ms:.0f}ms "
            f"(limit {max_present_gap:.0f}ms)")
    if live_frames < min_frames and host_sent == 0:
        problems.append(
            f"the host never sent a frame ({live_frames} applied): capture or "
            f"encoder produced nothing")
    elif live_frames < min_frames:
        extra = "" if host_sent is None else f", host sent {host_sent}"
        problems.append(
            f"the picture stopped arriving ({live_frames} frame(s) in the "
            f"window{extra})")
    if max_frame_gap_ms > max_frame_gap:
        problems.append(
            f"the picture stalled {max_frame_gap_ms:.0f}ms mid-playback "
            f"(limit {max_frame_gap:.0f}ms)")
    if latency_p95_ms > max_p95:
        problems.append(
            f"capture->picture p95 was {latency_p95_ms:.0f}ms "
            f"(limit {max_p95:.0f}ms)")
    if latency_max_ms > max_latency:
        problems.append(
            f"capture->picture peaked at {latency_max_ms:.0f}ms "
            f"(limit {max_latency:.0f}ms)")
    if sessions != 1:
        problems.append(f"the session opened {sessions} times during playback")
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

    Playback is judged from the picture, so the run would pass just as well
    over the compatibility WebSocket. When a job requires the modern carrier,
    a host log without a WebTransport session.connect has to fail instead of
    quietly covering only the fallback path.
    """
    if required and transport != "webtransport":
        return ["the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"]
    return []


def window_slice(samples: list, since_ms: float,
                 until_ms: float) -> list:
    picked = []
    for sample in samples or []:
        try:
            at = float(sample["atMs"])
        except (KeyError, TypeError, ValueError):
            continue
        if since_ms <= at <= until_ms:
            picked.append(float(sample["ageMs"]))
    return picked


def median(values: list[float]) -> float:
    ordered = sorted(values)
    if not ordered:
        return 0.0
    middle = len(ordered) // 2
    return (ordered[middle] if len(ordered) % 2
            else (ordered[middle - 1] + ordered[middle]) / 2.0)


def p95(values: list[float]) -> float:
    ordered = sorted(values)
    if not ordered:
        return 0.0
    return ordered[min(len(ordered) - 1, max(0, -(-95 * len(ordered) // 100) - 1))]


def host_send_digest(lines: list[str]) -> tuple[int, dict[str, int]]:
    """Count the frames the host actually sent, and why it held the rest.

    The core logs every frame it hands to a viewer (`video.send viewer=1
    seq=... age_ms=...`) and, once a second, why the push loop chose not to
    (`video.push ... :: <reason>`). When the page applies nothing, those two
    counts say which half is broken: a host that never sends is a capture or
    encoder problem, a host that sends while the page stays frozen is a client
    or transport problem. Without them the report only says "0 frames" and
    every reader has to guess.
    """
    sent = 0
    reasons: dict[str, int] = {}
    for line in lines:
        if "video.send " in line:
            sent += 1
        elif "video.push " in line and "::" in line:
            reason = line.split("::", 1)[1].strip()
            if reason:
                reasons[reason] = reasons.get(reason, 0) + 1
    return sent, reasons


def log_tail(lines: list[str], limit: int = 12) -> list[str]:
    """The few lines that name a stall, old first: pushes, errors, sessions."""
    picked = [line for line in lines
              if any(key in line for key in ("video.push", "ERROR", "WARN",
                                             "session.open", "session.close",
                                             "capture."))]
    return picked[-limit:]


def agent_tail(lines: list[str], limit: int = 12,
               host_died: bool = False) -> list[str]:
    """What the page and the host's own process said, not just the diag log.

    Two stalls look identical in the diagnostic file. A page that received
    the tiles and refused them says so only on its own channel (`client-log`
    forwards the page's warnings, e.g. a tile that failed to inflate), and a
    host that aborted says so only on its way out (`app.crash`, written by the
    crash handler straight to the process output). Neither reaches the diag
    log, and without them a red run reads "the picture stopped arriving" with
    no name for the reason.

    libX11 also explains an abort on stderr before the assert fires
    ("[xcb] Unknown sequence number while processing queue", then
    "molink-core: xcb_io.c:287: poll_for_event: Assertion ... failed.").
    Those lines are kept here. When the host died and nothing matched a known
    keyword, the last lines are returned as they are: the reason is by
    definition something the probe did not predict.
    """
    marks = ("client-log", "app.crash", "host: push", "host: replay",
             "[xcb]", "Assertion", "assertion failed", "Aborting")
    picked = [line for line in lines if any(key in line for key in marks)]
    if picked or not host_died:
        return picked[-limit:]
    return [line for line in lines if line.strip()][-limit:]


def libx11_abort(lines: list[str]) -> str:
    """The assertion libX11 printed just before aborting, if the host died there.

    The library writes its own diagnosis to stderr before `assert()` fires:

      [xcb] Unknown sequence number while processing queue
      [xcb] You called XInitThreads, this is not your fault
      molink-core: xcb_io.c:287: poll_for_event: Assertion
                   `!xcb_xlib_threads_sequence_lost' failed.

    The crash dump carries the stack, not those words. Without them a red run
    says "aborted inside XPending" and leaves which assertion open, and the
    three `xcb` asserts have different fixes. The assertion line wins because
    it is the exact one; the first `[xcb]` line is the fallback for an abort
    that never reached an assert.
    """
    assertion = ""
    breadcrumb = ""
    for line in lines or []:
        text = line.strip()
        if not text:
            continue
        if "Assertion" in text or "assertion" in text:
            assertion = text
        elif "[xcb]" in text and not breadcrumb:
            breadcrumb = text
    return assertion or breadcrumb


def host_death_problem(host_exit: dict, lines: list[str]) -> str:
    """One sentence naming how the host died; "" while it is still running."""
    if host_exit.get("alive"):
        return ""
    how = (f"signal {host_exit['signal']}"
           if host_exit.get("signal") is not None
           else f"exit {host_exit.get('code')}")
    abort = libx11_abort(lines)
    if abort:
        return f"the host core aborted inside libX11 ({how}): {abort}"
    return f"the host core died mid-run ({how})"


def core_exit(core) -> dict:
    """How the host process ended, if it ended on its own.

    The probe stops the core itself at the end of a run, so anything already
    exited before that is a death the picture cannot survive. `poll()` is read
    here, not after cleanup, because the cleanup would make a crash look like
    an ordinary stop.
    """
    proc = getattr(core, "proc", None)
    if proc is None:
        return {"alive": False, "code": None, "signal": None}
    code = proc.poll()
    if code is None:
        return {"alive": True, "code": None, "signal": None}
    # A process killed by a signal reports a negative return code.
    signal = -code if code < 0 else None
    return {"alive": False, "code": code, "signal": signal}


def summarize(evals: list[float]) -> dict:
    return {"samples": len(evals), "median_ms": round(median(evals), 1),
            "p95_ms": round(p95(evals), 1),
            "max_ms": round(max(evals), 1) if evals else 0.0}


def presented_window(times_ms: list[float], since_ms: float,
                     until_ms: float) -> tuple[int, float]:
    """Presented frames in the window and the widest gap between them."""
    picked = sorted(t for t in times_ms if since_ms <= t <= until_ms)
    if len(picked) < 2:
        return len(picked), 0.0
    return len(picked), max(b - a for a, b in zip(picked, picked[1:]))


def played_seconds(media: list[tuple[float, float]], since_ms: float,
                   until_ms: float) -> float:
    """How far the media clock advanced inside the window.

    `media` is `[wall_ms, mediaTime]` pairs read from the host's presentation
    callbacks. A video that loads but never starts has a flat media clock; a
    paused one is flat from the start of the window. The clock is monotonic
    because the clip is longer than any run.
    """
    inside = [(wall, mt) for wall, mt in media if since_ms <= wall <= until_ms]
    if len(inside) < 2:
        return 0.0
    return max(0.0, inside[-1][1] - inside[0][1])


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
    workdir = Path(tempfile.mkdtemp(prefix="molink-video-"))
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir, args.code)
    chrome = find_chrome(args.chrome)
    ffmpeg = args.ffmpeg or shutil.which("ffmpeg")
    if args.video:
        clip = Path(args.video)
        if not clip.exists():
            sys.exit(f"no such clip: {clip}")
    else:
        if not ffmpeg:
            sys.exit("video_probe needs ffmpeg (or --video <clip.webm>) to build "
                     "the test film")
        clip = workdir / "clip.webm"
        make_clip(clip, ffmpeg)
        print(f"clip: {clip} ({clip.stat().st_size} bytes, {CLIP_SECONDS}s "
              f"{CLIP_WIDTH}x{CLIP_HEIGHT}@{CLIP_FPS})")
    content_page(workdir / "target.html")
    content_profile = workdir / "content-profile"
    viewer_profile = workdir / "viewer-profile"
    display = os.environ.get("DISPLAY", "")
    if not display:
        sys.exit("video_probe needs an X11 DISPLAY for the host to capture")
    env = dict(os.environ)
    env["DISPLAY"] = display
    processes = []
    try:
        # The film first, so the first frame the viewer decodes is the film and
        # not an empty desktop.
        content_proc = subprocess.Popen(
            [chrome, "--ozone-platform=x11", "--no-first-run",
             "--no-default-browser-check", "--disable-gpu", "--no-sandbox",
             "--disable-dev-shm-usage", f"--user-data-dir={content_profile}",
             "--remote-debugging-port=0", "--kiosk",
             "--autoplay-policy=no-user-gesture-required",
             f"file://{workdir / 'target.html'}"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
        processes.append(content_proc)
        content_target = await devtools_target(content_profile, "target.html")
        app_cdp = Cdp(content_target["webSocketDebuggerUrl"])
        await app_cdp.open()
        await app_cdp.send("Runtime.enable")
        await wait_for(lambda: app_cdp.eval(
            "(() => { const v = document.getElementById('clip');"
            "return !!(v && v.readyState >= 2); })()"),
            "video metadata", timeout=45)
        instrumented = await app_cdp.eval(APP_JS)
        if instrumented != "ready":
            raise RuntimeError(f"could not instrument the film: {instrumented}")
        if args.paused:
            await app_cdp.eval("document.getElementById('clip').pause()")
            print("negative control: the host film is paused")
        else:
            # `autoplay` is a hint; play() makes the intent explicit and its
            # rejection is a fact worth failing on.
            started = await app_cdp.eval(
                "document.getElementById('clip').play().then(() => 'playing',"
                " (e) => 'rejected: ' + e)")
            if isinstance(started, str) and started.startswith("rejected"):
                raise RuntimeError(f"the host film would not play ({started})")
            print(f"host film playing: {started}")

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
        await cdp.send("Page.addScriptToEvaluateOnNewDocument", {"source": RX_JS})
        await cdp.send("Page.navigate", {"url": core.ui_url})
        await wait_for(
            lambda: cdp.eval("location.href.includes('?client=') &&"
                             " document.readyState === 'complete'"),
            "page load", timeout=45)

        address = f"127.0.0.1:{core.port}"

        async def connect_step():
            value = await cdp.eval(CONNECT_JS % (json.dumps(address),
                                                json.dumps(args.code)))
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
                "const dialog = icon && icon.closest('[data-local-input=\\\"true\\\"]');"
                "const b = dialog && dialog.querySelector('button.btn-primary');"
                "if (b) { b.click(); return true; } return false; })()")
            await asyncio.sleep(0.2)
        else:
            raise RuntimeError("the session page never appeared")
        if await cdp.eval(PROBE_JS) != "ready":
            raise RuntimeError("could not instrument the viewer surface")
        # Why a viewer can look connected and still apply almost nothing: a
        # page the browser considers hidden (or unfocused, which the client
        # treats the same way) drops back to its own 1 Hz pull, and a headless
        # Chrome that never got focus reports exactly that. Measure it instead
        # of inferring it from a frame count.
        await cdp.eval("window.__rafCount = 0;"
                       "(function tick(){ window.__rafCount++;"
                       " requestAnimationFrame(tick) })(); 0")
        await asyncio.sleep(1.0)
        raf = await cdp.eval("window.__rafCount")
        state = await cdp.eval(
            "({ vis: document.visibilityState, focus: document.hasFocus() })")
        print(f"page visible={state.get('vis')} focus={state.get('focus')} "
              f"raf={raf}/s")
        print("session up; waiting for the picture")

        # Frames must be flowing before the window opens, or the first keyframe
        # lands inside the measurement and reads as a slow start instead of a
        # steady state.
        await wait_for(
            lambda: cdp.eval("(() => { const a = window.__molinkFrameAges;"
                             "return !!(a && a.read && a.read().samples &&"
                             " a.read().samples.length >= 2); })()"),
            "first frames", timeout=30)

        started = time.time()
        started_ms = started * 1000.0
        await asyncio.sleep(args.seconds)
        seconds = time.time() - started
        until_ms = time.time() * 1000.0

        host = await app_cdp.eval("window.__videoProbe") or {}
        read = await app_cdp.eval("window.__videoRead()") or {}
        ages = await cdp.eval(
            "window.__molinkFrameAges ? window.__molinkFrameAges.read() : null")
        ignored = int((ages or {}).get("ignored") or 0)
        page_now_ms = float(await cdp.eval("Date.now()"))
        skew_ms = page_now_ms - time.time() * 1000.0
        samples = []
        for sample in (ages or {}).get("samples") or []:
            try:
                samples.append({"atMs": float(sample["atMs"]) - skew_ms,
                                "ageMs": float(sample["ageMs"]) - skew_ms})
            except (KeyError, TypeError, ValueError):
                continue
        media = [(float(wall), float(mt))
                 for wall, mt in zip(host.get("at") or [],
                                     host.get("mediaTime") or [])]
        presented = [float(t) for t in host.get("at") or []]
        shown, present_gap = presented_window(presented, started_ms, until_ms)
        played_s = played_seconds(media, started_ms, until_ms)
        live = window_slice(samples, started_ms, until_ms)
        times = sorted(s["atMs"] for s in samples
                       if started_ms <= s["atMs"] <= until_ms) if samples else []
        # A frame's `atMs` is when it was applied, so the widest step is the
        # widest interval without a new picture.
        frame_gap = max((b - a for a, b in zip(times, times[1:])), default=0.0)
        age_line = picture_age(samples, since_ms=started_ms, until_ms=until_ms)
        # The page upgrades onto WebTransport a moment after its first
        # WebSocket session; wait for that to settle before reading the log.
        await wait_for_carrier(core.logs)
        lines = core.diag_log().read_text(errors="replace").splitlines()
        # Read the process state before the cleanup below turns a crash into
        # an ordinary stop. A host that died took the picture with it; saying
        # "0 frames" without that fact sends the reader after the transport.
        host_exit = core_exit(core)
        # The library's own verdict on an abort lives on the process output,
        # next to the crash line; read it before cleanup discards the buffer.
        host_lines = list(core.recent)
        abort_text = libx11_abort(host_lines) if not host_exit["alive"] else ""
        # One session for this run: the core's log lives in a fresh temp dir,
        # so every `session.open` line belongs to this probe (the page opens
        # one session, an upgrade onto WebTransport supersedes the first
        # socket session, and a reconnect during playback would add another).
        sessions = session_count(lines)
        transport = session_transport(lines)
        sent, reasons = host_send_digest(lines)
        rx = await cdp.eval("window.__molinkRx || null") or {}

        problems = video_verdict(
            seconds=seconds, played_s=played_s, presented=shown,
            max_present_gap_ms=present_gap, live_frames=len(live),
            max_frame_gap_ms=frame_gap, latency_p95_ms=age_line["p95_ms"],
            latency_max_ms=age_line["max_ms"], sessions=sessions,
            host_sent=sent,
            min_played_ratio=args.min_played_ratio,
            max_present_gap=args.max_present_gap_ms,
            min_frames=args.min_frames, max_frame_gap=args.max_frame_gap_ms,
            max_p95=args.max_p95_ms, max_latency=args.max_latency_ms)
        problems.extend(transport_complaint(transport, args.require_webtransport))
        if not host_exit["alive"]:
            # A dead host is not a slow one: no transport repair brings the
            # picture back, and the count of frames sent stops at the moment
            # of death. Name it before any frame-count phrasing can be read
            # as a network symptom, and quote the assertion when the death was
            # libX11's own abort.
            problems.insert(0, host_death_problem(host_exit, host_lines))

        fps = len(live) / seconds if seconds > 0 else 0.0
        print(f"  host {shown} frames presented in {seconds:.1f}s, media clock "
              f"advanced {played_s:.1f}s, widest presentation gap "
              f"{present_gap:.0f}ms; clip {read.get('w') or 0}x{read.get('h') or 0} "
              f"paused={read.get('paused')} error={read.get('error') or '-'}")
        print(f"  picture {len(live)} frames ({fps:.1f} fps), capture->picture "
              f"median {age_line['median_ms']:.0f}ms p95 {age_line['p95_ms']:.0f}ms "
              f"max {age_line['max_ms']:.0f}ms; widest frame gap {frame_gap:.0f}ms")
        if ignored:
            print(f"  frames without a usable timestamp: {ignored}")
        print(f"  session opened {sessions} time(s)")
        print(f"  transport {transport}")
        print(f"  host sent {sent} frame(s)" +
              ("; push held it: " + ", ".join(
                  f"{reason} x{count}" for reason, count in
                  sorted(reasons.items(), key=lambda item: -item[1]))
               if reasons else ""))
        print(f"  page received {int(rx.get('messages') or 0)} message(s), "
              f"{int(rx.get('bytes') or 0)} bytes; "
              f"{int(rx.get('big') or 0)} tile-sized "
              f"({int(rx.get('bigBytes') or 0)} bytes)")
        print("  host process: " + (
            "alive" if host_exit["alive"]
            else (f"died on signal {host_exit['signal']}"
                  if host_exit["signal"] is not None
                  else f"exited with {host_exit['code']}")))

        verdict = "FAIL" if problems else "PASS"
        for problem in problems:
            print(f"  problem: {problem}")
        if problems:
            print(f"  core log: {core.diag_log()}")
            for line in log_tail(lines):
                print(f"  | {line}")
            # The page's own words and the host's last breath live on the
            # process output, not in the diagnostic file.
            for line in agent_tail(list(core.recent),
                                   host_died=not host_exit["alive"]):
                print(f"  ~ {line}")
        print(f"VIDEO PROBE: {verdict}")

        if args.json:
            payload = {
                "verdict": verdict,
                "problems": problems,
                "core": {key: core.ready[key] for key in
                         ("version", "platform", "capture", "input", "clipboard")
                         if core.ready.get(key) is not None},
                "run": {"seconds": round(seconds, 1),
                        "min_played_ratio": args.min_played_ratio,
                        "max_p95_ms": args.max_p95_ms,
                        "max_latency_ms": args.max_latency_ms},
                "host": {"presented": shown,
                         "played_s": round(played_s, 2),
                         "max_present_gap_ms": round(present_gap, 1),
                         "width": int(read.get("w") or 0),
                         "height": int(read.get("h") or 0),
                         "paused": bool(read.get("paused"))},
                "picture": {"frames": len(live), "fps": round(fps, 2),
                            "max_gap_ms": round(frame_gap, 1),
                            "ignored": ignored,
                            "age": age_line},
                "sessions": sessions,
                "transport": transport,
                "host_sent": sent,
                "push_reasons": reasons,
                "page_rx": rx,
                "host_exit": {**host_exit, "libx11_abort": abort_text or None},
                "host_output": agent_tail(list(core.recent),
                                          host_died=not host_exit["alive"]),
                "core_log": str(core.diag_log()),
            }
            target = Path(args.json)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(json.dumps(payload, ensure_ascii=False, indent=2,
                                         sort_keys=True) + "\n", encoding="utf-8")
            print(f"report: {target}")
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

    happy = video_verdict(seconds=10, played_s=9.8, presented=300,
                          max_present_gap_ms=40, live_frames=120,
                          max_frame_gap_ms=90, latency_p95_ms=45,
                          latency_max_ms=120, sessions=1)
    check(happy == [], "a clean playback pass has no problems")

    paused = video_verdict(seconds=10, played_s=0.0, presented=0,
                           max_present_gap_ms=0, live_frames=0,
                           max_frame_gap_ms=0, latency_p95_ms=0,
                           latency_max_ms=0, sessions=1)
    check(any("presented no video frames" in p for p in paused),
          "a host that presents nothing fails")
    check(any("not really playing" in p for p in paused),
          "a still media clock fails even if frames somehow arrive")

    starved = video_verdict(seconds=10, played_s=9.9, presented=300,
                            max_present_gap_ms=40, live_frames=0,
                            max_frame_gap_ms=0, latency_p95_ms=0,
                            latency_max_ms=0, sessions=1)
    check(any("picture stopped arriving" in p for p in starved),
          "a viewer that applies no frame fails")

    unsent = video_verdict(seconds=10, played_s=9.9, presented=300,
                           max_present_gap_ms=40, live_frames=0,
                           max_frame_gap_ms=0, latency_p95_ms=0,
                           latency_max_ms=0, sessions=1, host_sent=0)
    check(any("host never sent a frame" in p for p in unsent),
          "a host that sends nothing is named at the host, not the viewer")

    lost = video_verdict(seconds=10, played_s=9.9, presented=300,
                         max_present_gap_ms=40, live_frames=0,
                         max_frame_gap_ms=0, latency_p95_ms=0,
                         latency_max_ms=0, sessions=1, host_sent=48)
    check(any("host sent 48" in p for p in lost),
          "a host that sent frames but a viewer that applied none says both")

    sent, reasons = host_send_digest([
        "2026-12-13T08:11:14.745+08:00 DEBUG video.send viewer=1 seq=223 age_ms=91 bytes=18671",
        "2026-12-13T08:11:14.815+08:00 DEBUG video.send viewer=1 seq=224 age_ms=101 bytes=493",
        "2026-12-13T08:11:14.393+08:00 INFO video.push ticks=31 posted=31 ran=31 :: clock due, no picture sent",
        "2026-12-13T08:11:15.393+08:00 INFO video.push ticks=32 posted=32 ran=32 :: clock due, no picture sent",
        "2026-12-13T08:11:16.393+08:00 INFO video.push ticks=33 posted=33 ran=33 :: waiting for a stream keyframe",
        "2026-12-13T08:11:16.400+08:00 DEBUG video.frame seq=230 trigger=stream capture_us=2224 encode_us=9159 bytes=3375",
    ])
    check(sent == 2, "send digest counts video.send lines only")
    check(reasons == {"clock due, no picture sent": 2,
                      "waiting for a stream keyframe": 1},
          "send digest groups the push reasons")

    check(agent_tail([
        "INFO session.open peer=::ffff:127.0.0.1 intent=desktop",
        "host: client-log tile inflate failed codec=tiles seq=41",
        "app.crash signal=6 addr=0x3e900002289 dump=/tmp/x/crash-1.txt",
    ]) == ["host: client-log tile inflate failed codec=tiles seq=41",
           "app.crash signal=6 addr=0x3e900002289 dump=/tmp/x/crash-1.txt"],
          "the page's reports and the crash line survive the filter")
    check(agent_tail(["2026-12-13T03:12:33 DEBUG video.frame seq=48"]) == [],
          "ordinary frame lines are not repeated as evidence")

    xcb_lines = [
        "2026-12-13T09:10:17 INFO session.open peer=::ffff:127.0.0.1",
        "[xcb] Unknown sequence number while processing queue",
        "[xcb] You called XInitThreads, this is not your fault",
        "molink-core: xcb_io.c:287: poll_for_event: Assertion "
        "`!xcb_xlib_threads_sequence_lost' failed.",
    ]
    check(agent_tail(xcb_lines) == xcb_lines[1:],
          "the library's own abort lines survive the filter")
    check(agent_tail(["2026-12-13T03:12:33 DEBUG video.frame seq=48"],
                     host_died=True)
          == ["2026-12-13T03:12:33 DEBUG video.frame seq=48"],
          "a dead host with no recognised line still shows its last words")
    check(agent_tail(["2026-12-13T03:12:33 DEBUG video.frame seq=48"],
                     host_died=False) == [],
          "the raw fallback needs a death to justify it")
    check(libx11_abort(xcb_lines) == xcb_lines[3],
          "the failing assertion, not the breadcrumb, names an abort")
    check(libx11_abort(["[xcb] Aborting, sorry about that."]) ==
          "[xcb] Aborting, sorry about that.",
          "an abort without an assertion line still reports what libX11 said")
    check(libx11_abort([]) == "", "a host without abort lines has no verdict")
    check(host_death_problem({"alive": False, "code": -6, "signal": 6},
                             xcb_lines)
          .startswith("the host core aborted inside libX11 (signal 6)"),
          "an abort is named as libX11, with its assertion")
    check(host_death_problem({"alive": False, "code": 134, "signal": None}, [])
          == "the host core died mid-run (exit 134)",
          "an ordinary death keeps the plain wording")
    check(host_death_problem({"alive": True, "code": None, "signal": None},
                             xcb_lines) == "",
          "a live host has no death problem")

    class _Dead:
        def __init__(self, code):
            class _Proc:
                def poll(self):
                    return code
            self.proc = _Proc()

    class _Live(_Dead):
        def __init__(self):
            super().__init__(None)

    dead = core_exit(_Dead(-6))
    check(dead == {"alive": False, "code": -6, "signal": 6},
          "an aborted host reports its signal, not a bare frame count")
    check(core_exit(_Live())["alive"], "a running host is not called dead")

    stalled = video_verdict(seconds=10, played_s=9.9, presented=300,
                            max_present_gap_ms=40, live_frames=120,
                            max_frame_gap_ms=7000, latency_p95_ms=45,
                            latency_max_ms=120, sessions=1)
    check(any("stalled 7000ms" in p for p in stalled),
          "a picture that stops mid-playback fails")

    slow = video_verdict(seconds=10, played_s=9.9, presented=300,
                         max_present_gap_ms=40, live_frames=120,
                         max_frame_gap_ms=90, latency_p95_ms=900,
                         latency_max_ms=4000, sessions=1)
    check(any("p95 was 900ms" in p for p in slow),
          "a p95 latency past the budget fails")
    check(any("peaked at 4000ms" in p for p in slow),
          "a single frame past the ceiling fails on its own")

    frozen_host = video_verdict(seconds=10, played_s=9.9, presented=300,
                                max_present_gap_ms=3000, live_frames=120,
                                max_frame_gap_ms=90, latency_p95_ms=45,
                                latency_max_ms=120, sessions=1)
    check(any("host film itself froze for 3000ms" in p for p in frozen_host),
          "a host decode stall is named as the host's fault")

    reconnected = video_verdict(seconds=10, played_s=9.9, presented=300,
                                max_present_gap_ms=40, live_frames=120,
                                max_frame_gap_ms=90, latency_p95_ms=45,
                                latency_max_ms=120, sessions=2)
    check(any("opened 2 times" in p for p in reconnected),
          "a reconnect during playback fails")

    upgrade = [
        '2026-12-19T14:14:56.428+00:00 INFO session.open peer=::ffff:127.0.0.1 '
        'session_id=AAA-BBB-CCC',
        '2026-12-19T14:14:56.466+00:00 INFO session.open peer=webtransport '
        'session_id=DDD-EEE-FFF',
        '2026-12-19T14:14:56.473+00:00 INFO session.close peer=::ffff:127.0.0.1 '
        'session_id=AAA-BBB-CCC close_code=1000 reason="switched to webtransport"',
    ]
    check(session_count(upgrade) == 1,
          "moving the session onto WebTransport is not a second session")
    plain_reconnect = [
        'INFO session.open peer=a session_id=AAA',
        'INFO session.open peer=a session_id=BBB',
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

    empty = video_verdict(seconds=0, played_s=0, presented=0,
                          max_present_gap_ms=0, live_frames=0,
                          max_frame_gap_ms=0, latency_p95_ms=0,
                          latency_max_ms=0, sessions=1)
    check(any("measured nothing" in p for p in empty),
          "a probe that measured nothing fails instead of passing")

    check(presented_window([0, 100, 300], 0, 1000) == (3, 200.0),
          "the widest presentation gap is the largest step between frames")
    check(presented_window([0, 100], 500, 1000) == (0, 0.0),
          "frames before the window are excluded")
    check(abs(played_seconds([(0, 1.0), (1000, 2.0), (2000, 2.5)], 900, 2100)
              - 0.5) < 1e-6,
          "played seconds are the media clock inside the window")
    check(abs(played_seconds([(0, 1.0), (1000, 1.0)], 0, 1000)) < 1e-6,
          "a flat media clock is zero seconds")
    check(summarize([]) == {"samples": 0, "median_ms": 0.0, "p95_ms": 0.0,
                            "max_ms": 0.0}, "an empty block summarizes to zeros")

    failed = [what for ok, what in checks if not ok]
    for ok, what in checks:
        print(f"  {'ok  ' if ok else 'FAIL'} {what}")
    print(f"video probe self-test: {'PASS' if not failed else 'FAIL'} "
          f"({len(checks)} checks)")
    return 0 if not failed else 1


def main() -> int:
    parser = argparse.ArgumentParser(
        description="End-to-end video playback acceptance: the picture must "
                    "keep up with a playing film.")
    parser.add_argument("--core", help="molink-core binary")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--ffmpeg", default=None)
    parser.add_argument("--video", default="", help="use this clip instead of "
                        "generating one with ffmpeg")
    parser.add_argument("--seconds", type=float, default=10.0)
    parser.add_argument("--min-played-ratio", type=float, default=0.85)
    parser.add_argument("--max-present-gap-ms", type=float, default=2000.0)
    parser.add_argument("--max-frame-gap-ms", type=float, default=6000.0)
    parser.add_argument("--min-frames", type=int, default=3)
    parser.add_argument("--max-p95-ms", type=float, default=800.0)
    parser.add_argument("--max-latency-ms", type=float, default=3000.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    parser.add_argument("--paused", action="store_true",
                        help="negative control: load the film but leave it "
                             "paused; the verdict must fail")
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on WebSocket)")
    parser.add_argument("--json", default="")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--code", default="videoprobe0c0ffee5a5a5a5a5a5a5")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not args.core:
        parser.error("--core is required unless --self-test is given")
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
