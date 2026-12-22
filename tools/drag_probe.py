#!/usr/bin/env python3
"""End-to-end drag acceptance (issue #170 / roadmap P0-1).

Starts a real molink-core, opens the real web client in headless Chrome and
holds the left button down while sweeping the pointer across the picture for a
configurable time (default 30 s). The pass/fail decision is made from the
*host's* own `input.drag` timeline, not from the page:

  * exactly one "drag started" and one "drag ended" for the session;
  * the drag ends where the pointer was released, not somewhere mid-screen;
  * moves keep arriving for the whole hold (no gap longer than --max-gap);
  * the session never reconnects or closes during the drag;
  * the page reports one pointerdown/pointerup pair and no pointercancel.

A gap that does exceed --max-gap is attributed, not just counted: the page
records when it actually received each move and the probe records each CDP
dispatch, so the report says whether the browser never delivered the motion,
the probe itself stalled, the moves reached the host only after the gap
(`delay`, with the milliseconds), or the client sent moves the host never
applied (`client`). Each window is also measured in move ticks, because a
75 ms gap is a defect at 60 Hz and one late tick at 30 Hz. Inside `delay` the
report separates the page's own coalescing queue (`hold`, how long a move sat
in the client before it left), the time before the host had the move at all
(`wire`), and the time the host itself held it before injecting (`host`, from
the host's own `recv`/`lag` stamps), so "the client is slow", "the wire is
slow" and "the host was busy" stop being the same verdict. A host that does
not write those stamps simply leaves that part unsaid.

Every CDP dispatch is timed too: the `chrome` line gives median / p95 / max of
how long the page took to accept a move, plus a fixed histogram (`<1`, `1-4`,
`4-16`, `16-64`, `64-256`, `>=256` ms), so "the host injected in 0-1 ms and the
rest was the browser" is one line of measurement instead of an inference. A
dispatch that waits at least three move ticks (and 50 ms) also gets its own
`note` line, so a stall cannot hide in a green summary.

The last leg is the picture itself. Every frame packet carries the host's
capture time, and the page records when it had each frame ready to show, so
the `picture` line reports capture->picture as a median / p95 / max with a
fixed histogram -- the encode, transport and decode half of the latency that
the move-level numbers stop short of. It is reported, never a verdict: a slow
picture is an encoder or link question, not a drag fault.

`--json <path>` writes every one of those numbers into a single object: the
client hold, the host queue, the browser turnaround and the picture age as
samples / median / p95 / max plus their histograms (a list of `bin`/`count`
pairs, fast bin first), the page counters, the widest gap attributions, and
the verdict with its problem list. Blocked dispatches carry their offset from
the drag start, not a clock reading. Latencies are rounded to 0.1 ms and keys
are sorted, so files from two builds diff cleanly: `jq -S .` on both says
whether a change moved the chain, without a human reading four histogram
lines per run. The file is written on failure too -- that is when the numbers
matter most.

The 16 ms pacing of the main sweep puts one move in each animation frame, so
the queue never actually merges anything. After the sweep the probe adds a
short 4 ms pass (`--burst-seconds`, `--burst-interval-ms`): moves are posted
without waiting for the dispatcher's acknowledgement -- an awaited dispatch is
only acknowledged after the frame that consumed it, which caps any pass at one
move per frame -- so several moves land inside a frame and the client should
still write about one message per frame. Its report line gives that pass its
own hold distribution and replaced count, plus the rate the host applied, and
the run fails if the client starts writing one message per move instead of
coalescing.

That is the regression the owner could not reproduce by hand: a drag that
silently ends, or a picture that freezes because the client stopped sending
moves while the button was still down.

Requirements: the host must be able to inject pointer events. On a headless
Linux runner that means `xvfb-run -a python3 tools/drag_probe.py ...`.

`--self-test` checks the attribution on synthetic timelines (no host, no
browser); the functional job runs it before the real drag.

Usage:
  python3 tools/drag_probe.py --core backend/build/molink-core \
      --web-root frontend/dist --seconds 30
  python3 tools/drag_probe.py --core ... --chrome /path/to/chrome
  python3 tools/drag_probe.py --core ... --json /tmp/drag-0.12.292.json
  python3 tools/drag_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import bisect
from collections import deque
import inspect
import json
import math
import os
import queue
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path

try:
    import websockets
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("drag_probe needs the 'websockets' package (pip install websockets)")


REPO = Path(__file__).resolve().parent.parent
ISO_RE = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d+)")
# The probe core's long-term code. A code (rather than an access request) is
# what makes the host grant pointer input without a human clicking approve.
DEFAULT_CODE = "dragprobe0c0ffee5a5a5a5a5a5a5a5"


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def find_chrome(explicit: str | None) -> str:
    for candidate in (
        explicit,
        os.environ.get("CHROME"),
        os.environ.get("CHROME_PATH"),
        shutil.which("google-chrome"),
        shutil.which("chromium"),
        shutil.which("chromium-browser"),
    ):
        if candidate and Path(candidate).is_file():
            return candidate
    sys.exit("no Chrome/Chromium found; pass --chrome or set CHROME")


def write_settings(directory: Path, code: str,
                   extra: dict[str, str] | None = None) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    lines = [
        "# moLink settings. Contains secrets; keep this file private.",
        "allow_remote_access=1",
        "host_only=0",
        "allow_web_client=1",
        "discovery_enabled=0",
        "allow_access_requests=1",
        "access_policy=full",
        "encrypt_remote=0",
        "encrypt_lan=0",
        "diag_logs_enabled=1",
        "server_enabled=0",
        "video_mode=auto",
        "stream_codec=auto",
        "long_term_code=" + code,
    ]
    # Probes that need a non-default setting (the cursor report, for one) pass
    # it here instead of every probe inheriting it.
    for key, value in (extra or {}).items():
        lines.append(f"{key}={value}")
    lines.append("")
    (directory / "settings").write_text("\n".join(lines), encoding="utf-8")


class Core:
    def __init__(self, binary: str, web_root: str, workdir: Path,
                 code: str = DEFAULT_CODE,
                 extra_args: list[str] | None = None,
                 extra_settings: dict[str, str] | None = None,
                 extra_env: dict[str, str] | None = None) -> None:
        self.binary = binary
        self.web_root = web_root
        self.workdir = workdir
        self.code = code
        self.extra_settings = dict(extra_settings or {})
        self.extra_env = dict(extra_env or {})
        # Endpoints a probe wants on a fixed port (the WebTransport listener),
        # appended after the ports this class already picks.
        self.extra_args = list(extra_args or [])
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.lines: queue.Queue[str] = queue.Queue()
        # Last lines seen from the core, so a failed start can say why instead
        # of only "never printed its ready line".
        self.recent: deque[str] = deque(maxlen=40)
        self.config = workdir / "config"
        self.logs = workdir / "logs"

    def start(self, timeout: float = 60.0, require_input: bool = True) -> None:
        write_settings(self.config, self.code, self.extra_settings)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
                "MOLINK_DIAG_DEBUG": "1",
            }
        )
        env.update(self.extra_env)
        cmd = [
            self.binary,
            "--port",
            str(self.port),
            "--http3-port",
            str(free_port()),
            "--quic-port",
            str(free_port()),
            "--tcp-data-port",
            str(free_port()),
            "--udp-port",
            str(free_port()),
            "--web-root",
            self.web_root,
            # A fixed default would collide with any other core running on
            # the machine and silently send the page back to the socket, so
            # the probe always takes its own port.
            "--webtransport-port",
            str(free_port()),
            "--print-ready",
        ]
        cmd.extend(self.extra_args)
        self.proc = subprocess.Popen(
            cmd,
            cwd=str(REPO),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            # The core prints UTF-8 whatever the console code page is; on a
            # Windows runner Python would otherwise decode the pipe as cp1252
            # and the reader thread dies before the ready line is seen.
            encoding="utf-8",
            errors="replace",
            bufsize=1,
        )
        assert self.proc.stdout is not None

        def pump() -> None:
            try:
                for line in self.proc.stdout:  # type: ignore[union-attr]
                    text = line.rstrip("\n")
                    self.recent.append(text)
                    self.lines.put(text)
            except Exception as exc:  # noqa: BLE001 - reported by start()
                self.recent.append(f"<reader stopped: {exc!r}>")

        threading.Thread(target=pump, daemon=True).start()
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                line = self.lines.get(timeout=0.2)
            except queue.Empty:
                continue
            # The ready line is a JSON object, but its key order is not part
            # of the contract (it is dumped sorted, so a new diagnostic field
            # can move "capture" away from the front). Match the object, then
            # decide from its contents.
            start = line.find("{")
            end = line.rfind("}")
            if start < 0 or end <= start:
                continue
            try:
                candidate = json.loads(line[start:end + 1])
            except ValueError:
                continue
            if candidate.get("event") == "ready" and candidate.get("capture"):
                self.ready = candidate
                break
        if not self.ready:
            tail = "\n".join(self.recent) or "(no output)"
            self.stop()
            sys.exit(f"core never printed its ready line; last output:\n{tail}")
        if require_input and not self.ready.get("input"):
            self.stop()
            sys.exit(
                "the host has no pointer injector; run this under Xvfb "
                "(xvfb-run -a ...) or on a desktop session"
            )

    @property
    def ui_url(self) -> str:
        return self.ready["ui_url"]

    def diag_log(self) -> Path:
        files = sorted(self.logs.glob("molink-*.log"), key=lambda p: p.stat().st_mtime)
        if not files:
            sys.exit("the core wrote no diagnostic log")
        return files[-1]

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


class Cdp:
    def __init__(self, url: str) -> None:
        self.url = url
        self.ws = None
        self.next_id = 1
        self.pending: dict[int, asyncio.Future] = {}
        # Protocol events (anything without an `id`) are handed to whoever
        # registered for that method: probes that need to see what the page
        # received use this instead of hooking JavaScript, which only works if
        # the page is instrumented before it opens its socket.
        self.handlers: dict[str, list] = {}
        self.event_counts: dict[str, int] = {}
        self.last_error: dict | None = None

    def on(self, method: str, handler) -> None:
        """Registers @p handler for every `method` event, in arrival order."""
        self.handlers.setdefault(method, []).append(handler)

    async def open(self) -> None:
        self.ws = await websockets.connect(self.url, max_size=32 * 1024 * 1024)
        asyncio.create_task(self._reader())

    async def _reader(self) -> None:
        assert self.ws is not None
        try:
            async for raw in self.ws:
                message = json.loads(raw)
                if "id" in message and message["id"] in self.pending:
                    future = self.pending.pop(message["id"])
                    if "error" in message:
                        future.set_exception(RuntimeError(str(message["error"])))
                    else:
                        future.set_result(message.get("result", {}))
                    continue
                method = message.get("method")
                if not method:
                    continue
                self.event_counts[method] = self.event_counts.get(method, 0) + 1
                for handler in self.handlers.get(method, ()):
                    try:
                        handler(message.get("params") or {})
                    except Exception as exc:  # noqa: BLE001 - never kill the reader
                        self.last_error = {"handler": method, "error": str(exc)}
        except Exception:
            pass
        finally:
            # A socket that closed without a reply must fail the calls waiting
            # on it now, not leave each `wait_for` to run into its timeout.
            for future in list(self.pending.values()):
                if not future.done():
                    future.set_exception(
                        ConnectionError("devtools connection closed"))
            self.pending.clear()

    async def send(self, method: str, params: dict | None = None) -> dict:
        assert self.ws is not None
        message_id = self.next_id
        self.next_id += 1
        future = asyncio.get_running_loop().create_future()
        self.pending[message_id] = future
        try:
            await self.ws.send(json.dumps({"id": message_id, "method": method,
                                           "params": params or {}}))
        except Exception:
            # Nothing will answer a call the socket refused to carry; drop it
            # here so the reader's close handler does not fail an orphan.
            orphan = self.pending.pop(message_id, None)
            for dropped in (orphan, future):
                if dropped is not None and dropped.done() \
                        and not dropped.cancelled():
                    dropped.exception()  # retrieved: the send error is what counts
            raise
        return await asyncio.wait_for(future, timeout=30)

    async def eval(self, expression: str):
        result = await self.send(
            "Runtime.evaluate",
            {"expression": expression, "returnByValue": True, "awaitPromise": True},
        )
        return result.get("result", {}).get("value")

    async def post(self, method: str, params: dict | None = None) -> None:
        """Sends a command without waiting for its reply.

        Chrome acknowledges a dispatched mouse event only after the frame that
        consumed it (measured: ~16.7 ms in headless), so awaiting every move
        paces any sweep at one move per frame no matter what interval is asked
        for. The high-frequency pass needs several moves inside one frame, so
        it posts them and lets the page report how many it actually saw.
        """
        assert self.ws is not None
        message_id = self.next_id
        self.next_id += 1
        await self.ws.send(json.dumps({"id": message_id, "method": method,
                                       "params": params or {}}))

    @staticmethod
    def mouse_params(kind: str, x: float, y: float, buttons: int = 0) -> dict:
        # The `button` field names the button that changed state (left on
        # press and release); `buttons` is the mask still held. Sending
        # button:"none" on the release makes Chrome emit no pointerup at all.
        return {
            "type": kind,
            "x": x,
            "y": y,
            "button": "left" if kind in ("mousePressed", "mouseReleased") else "none",
            "buttons": buttons,
            "clickCount": 1 if kind in ("mousePressed", "mouseReleased") else 0,
        }

    async def mouse(self, kind: str, x: float, y: float, buttons: int = 0) -> None:
        await self.send("Input.dispatchMouseEvent",
                        self.mouse_params(kind, x, y, buttons))

    async def mouse_post(self, kind: str, x: float, y: float,
                         buttons: int = 0) -> None:
        await self.post("Input.dispatchMouseEvent",
                        self.mouse_params(kind, x, y, buttons))


async def wait_for(check, what: str, timeout: float = 20.0, interval: float = 0.15):
    """Polls @p check (sync or async) until it returns something truthy.

    Exceptions from the check are treated as "not ready yet": a page that is
    still loading answers with a missing field or a rejected evaluate, and
    those are exactly the states this helper exists to wait through.
    """
    deadline = time.time() + timeout
    last_error: Exception | None = None
    while time.time() < deadline:
        try:
            value = check()
            if inspect.isawaitable(value):
                value = await value
        except Exception as exc:  # noqa: BLE001 - polling swallows retryable errors
            value = None
            last_error = exc
        if value:
            return value
        await asyncio.sleep(interval)
    detail = f" (last error: {last_error})" if last_error else ""
    raise RuntimeError(f"timed out waiting for {what}{detail}")


CONNECT_JS = """
(() => {
  if (window.__dragConnectLabel) return 'connecting:' + window.__dragConnectLabel
  // The connect form is the one with the (optional) verification-code field;
  // the address field is its text input. Selecting by placeholder text breaks
  // on any UI language but Chinese.
  const form = [...document.querySelectorAll('form')]
    .find((f) => f.querySelector('input[type=password]'))
  if (!form) return 'no-connect-form'
  // `input[type=text]` does not match: React omits the default type
  // attribute, so select by the live property instead.
  const input = [...form.querySelectorAll('input')]
    .find((i) => i.type === 'text')
  if (!input) return 'no-address-field'
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set
  setter.call(input, %s)
  input.dispatchEvent(new Event('input', { bubbles: true }))
  // A code skips the access-request path entirely and the host then grants
  // input, which is what the drag needs.
  const code = form.querySelector('input[type=password]')
  if (code) {
    setter.call(code, %s)
    code.dispatchEvent(new Event('input', { bubbles: true }))
  }
  // The primary (accent) button is the one that connects.
  const button = form.querySelector('button.btn-primary')
    || form.querySelector('button[type=submit]')
  if (!button) return 'no-connect-button'
  const label = (button.innerText || '').trim() || button.type
  window.__dragConnectLabel = label
  button.click()
  return 'connecting:' + label
})()
"""

PROBE_JS = """
(() => {
  window.__dragProbe = { down: 0, move: 0, up: 0, cancel: 0, lost: 0,
                         ends: [], moves: [], sends: [],
                         started: performance.now() }
  // Where the client's own queue sits: a move the page received may wait one
  // frame in the coalescing queue before it leaves. Every transport the
  // client can use is wrapped (JSON text on the socket and the data channel,
  // a MOLK control packet on the WebTransport stream), so the second stamp
  // is the moment the move actually left the page.
  const noteSend = (data) => {
    let text = null
    if (typeof data === 'string') {
      text = data
    } else if (data instanceof Uint8Array && data.length < 4096) {
      try { text = new TextDecoder().decode(data) } catch (e) { return }
    }
    if (text === null || text.indexOf('"input"') === -1) return
    let message = null
    try { message = JSON.parse(text.slice(text.indexOf('{'))) } catch (e) { return }
    if (!message || message.type !== 'input') return
    const events = message.events || [message]
    let moves = 0
    for (const event of events) if (event && event.k === 'move') moves += 1
    if (moves > 0 && window.__dragProbe.sends.length < 40000) {
      window.__dragProbe.sends.push([Date.now(), moves])
    }
  }
  try {
    const socketSend = WebSocket.prototype.send
    WebSocket.prototype.send = function (data) {
      noteSend(data)
      return socketSend.call(this, data)
    }
    if (typeof RTCDataChannel !== 'undefined') {
      const channelSend = RTCDataChannel.prototype.send
      RTCDataChannel.prototype.send = function (data) {
        noteSend(data)
        return channelSend.call(this, data)
      }
    }
    if (typeof WritableStreamDefaultWriter !== 'undefined') {
      const streamWrite = WritableStreamDefaultWriter.prototype.write
      WritableStreamDefaultWriter.prototype.write = function (chunk) {
        noteSend(chunk)
        return streamWrite.call(this, chunk)
      }
    }
  } catch (error) {
    return 'hook-failed: ' + error
  }
  const canvas = document.querySelector('canvas')
  if (!canvas) return 'no-canvas'
  const surface = canvas.closest('div[tabindex]')
  if (!surface) return 'no-surface'
  window.__dragSurface = surface
  ;['pointerdown', 'pointermove', 'pointerup', 'pointercancel',
    'lostpointercapture'].forEach((type) => {
    surface.addEventListener(type, (event) => {
      const probe = window.__dragProbe
      const key = { pointerdown: 'down', pointermove: 'move',
                    pointerup: 'up', pointercancel: 'cancel',
                    lostpointercapture: 'lost' }[type]
      probe[key] += 1
      // Wall-clock arrival of every move the page actually saw. A host-side
      // gap can then be attributed: no page events in that window means the
      // browser never delivered the motion, page events without host moves
      // means the client's send path (or the transport) held them back.
      if (type === 'pointermove' && probe.moves.length < 40000) {
        probe.moves.push(Date.now())
      }
      if (type !== 'pointermove' && type !== 'pointerdown') {
        probe.ends.push(type + '@' + Math.round(performance.now()) +
                        ' buttons=' + event.buttons)
      }
    }, true)
  })
  return 'ready'
})()
"""


def parse_drag(lines: list[str], session_id: str) -> dict:
    """Extracts the drag timeline the host recorded for one session.

    `recvs` and `lags` run parallel to `moves`; both are `None` for a host that
    did not stamp the move (an older build, or a line written before 0.12.285),
    so a report never reads a missing number as zero.
    """
    starts, ends, moves, recvs, lags = [], [], [], [], []
    opens = 0
    closes = 0
    for line in lines:
        match = ISO_RE.match(line)
        if not match:
            continue
        stamp = time.mktime(time.strptime(match.group(1)[:19], "%Y-%m-%dT%H:%M:%S"))
        stamp += float("0." + match.group(1).split(".")[1])
        if "session.open" in line and f"session_id={session_id}" in line:
            opens += 1
        if "session.close" in line and f"session_id={session_id}" in line:
            closes += 1
        if "input.drag" not in line or f"session_id={session_id}" not in line:
            continue
        coords = dict(re.findall(r"\b(x|y)=([0-9.]+)", line))
        point = (float(coords.get("x", "nan")), float(coords.get("y", "nan")))
        if "phase=start" in line:
            starts.append((stamp, point))
        elif "phase=end" in line:
            ends.append((stamp, point))
        elif "phase=move" in line:
            moves.append((stamp, point))
            recv = re.search(r"\brecv=(\d+)", line)
            lag = re.search(r"\blag=(\d+)", line)
            recvs.append(float(recv.group(1)) if recv else None)
            lags.append(float(lag.group(1)) if lag else None)
    return {"starts": starts, "ends": ends, "moves": moves,
            "recvs": recvs, "lags": lags,
            "opens": opens, "closes": closes}


# How far past a gap the probe looks for a burst: moves the client held back
# during the gap arrive together, which is what a frame-rate-throttled page
# looks like, and nothing arrives after a genuine transport stall.
BURST_MS = 120.0


def _median(values) -> float:
    ordered = sorted(values)
    if not ordered:
        return 0.0
    middle = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle - 1] + ordered[middle]) / 2.0


def move_cadence(dispatch_ms: list[float], host_ms: list[float]) -> float:
    """The interval the moves were meant to arrive at, in milliseconds.

    Taken from what the probe dispatched (its own pacing) and only falling
    back to the host's spacing when the probe sent too few samples. A gap is
    only a defect relative to this number: 75 ms between moves paced at 20 ms
    is a stall, at 33 ms it is one late tick.
    """
    for source in (dispatch_ms, host_ms):
        if len(source) >= 3:
            return _median([b - a for a, b in zip(source, source[1:])])
    return 0.0


def drag_windows(starts, ends, moves) -> list[tuple[float, float]]:
    """Every stretch in which the host was holding the button but logged
    nothing, as `(start_ms, end_ms)` epoch milliseconds: press -> first move,
    move -> move, and last move -> release."""
    windows: list[tuple[float, float]] = []
    if starts and moves:
        windows.append((starts[0][0] * 1000.0, moves[0][0] * 1000.0))
    for a, b in zip(moves, moves[1:]):
        windows.append((a[0] * 1000.0, b[0] * 1000.0))
    if ends and moves:
        windows.append((moves[-1][0] * 1000.0, ends[-1][0] * 1000.0))
    return windows


def client_hold(page_ms: list[float], sends: list[tuple[float, int]]) -> dict:
    """How long a move waited in the page before it left, in milliseconds.

    The client coalesces moves per animation frame: a pointermove lands in a
    queue and only the newest position of the frame is written to the socket,
    data channel or stream. This measures that wait, one sample per input
    message, by pairing each message with the newest pointermove that arrived
    at or before it. Moves that arrived between two messages were replaced by
    the newer position (that is what coalescing is for) and counted as
    `replaced` rather than as held.

    Both inputs are page `Date.now()` values, so the number is independent of
    any clock skew against the probe.
    """
    arrivals = sorted(page_ms)
    holds: list[float] = []
    held_at: dict[float, float] = {}
    messages = 0
    replaced = 0
    used = -1
    for send_ms, _count in sorted(sends):
        upto = bisect.bisect_right(arrivals, send_ms) - 1
        if upto <= used:
            # A message whose move the page never reported: not a hold sample.
            continue
        newest = arrivals[upto]
        hold = max(0.0, send_ms - newest)
        holds.append(hold)
        held_at[newest] = hold
        replaced += upto - used - 1
        used = upto
        messages += 1
    ordered = sorted(holds)
    p95 = (ordered[min(len(ordered) - 1, max(0, math.ceil(0.95 * len(ordered)) - 1))]
           if ordered else 0.0)
    return {"samples": len(holds), "sends": len(sends), "messages": messages,
            "median_ms": _median(holds), "p95_ms": p95,
            "max_ms": max(holds) if holds else 0.0,
            "replaced": replaced, "page": len(arrivals),
            "holds": held_at}


def host_queue(lags: list) -> dict:
    """How long the host held a move between reading it and injecting it.

    Straight from the host's own `lag` field: a duration, so no clock skew and
    no matching against the page. `samples` is how many moves carried the
    stamp; a host that predates it reports none rather than a zero.
    """
    values = [float(v) for v in lags if v is not None]
    ordered = sorted(values)
    p95 = (ordered[min(len(ordered) - 1, max(0, math.ceil(0.95 * len(ordered)) - 1))]
           if ordered else 0.0)
    return {"samples": len(values), "median_ms": _median(values),
            "p95_ms": p95, "max_ms": max(values) if values else 0.0}


# Bins for the page-side dispatch wait, in milliseconds, upper bound of each
# bin but the last. One animation frame at 60 Hz is 16 ms: a dispatch answered
# inside ~16 ms was taken by the frame that was already due, anything above is
# the renderer falling behind, and above a second the page stopped taking
# events at all.
PAGE_WAIT_EDGES = (1.0, 4.0, 16.0, 64.0, 256.0)
PAGE_WAIT_LABELS = ("<1", "1-4", "4-16", "16-64", "64-256", ">=256")


def page_wait(waits_ms: list[float], dispatch_ms: list[float] | None = None,
              cadence_ms: float = 0.0) -> dict:
    """How long Chrome took to accept each dispatched move, over the run.

    One sample per CDP dispatch, timed on the probe's own clock: an awaited
    `mouse` call returns after the renderer took the event, a posted one after
    the socket write. This is the page side's own turnaround, and the number
    that explains a gap the host could not have caused -- without it "the host
    saw 0-1 ms, so the rest was the browser" was a claim, not a measurement.

    A histogram, not just a maximum: one 3 s stall and a page that takes 40 ms
    per move both push `max` up and mean different things. The bins are fixed
    so two runs compare line by line. A `stall` is a dispatch that took three
    move ticks *and* at least 50 ms -- the same bar the gap attribution uses
    to call a window `browser` rather than `delay`.
    """
    values = [max(0.0, float(v)) for v in waits_ms]
    counts = [0] * len(PAGE_WAIT_LABELS)
    for value in values:
        for index, edge in enumerate(PAGE_WAIT_EDGES):
            if value < edge:
                counts[index] += 1
                break
        else:
            counts[-1] += 1
    ordered = sorted(values)
    p95 = (ordered[min(len(ordered) - 1, max(0, math.ceil(0.95 * len(ordered)) - 1))]
           if ordered else 0.0)
    threshold = max(50.0, 3.0 * cadence_ms)
    stalls = []
    if dispatch_ms is not None:
        stalls = [{"at_ms": float(t), "wait_ms": value}
                  for t, value in zip(dispatch_ms, values) if value >= threshold]
    return {"samples": len(values), "median_ms": _median(values), "p95_ms": p95,
            "max_ms": max(values) if values else 0.0,
            "counts": counts, "labels": PAGE_WAIT_LABELS,
            "stall_ms": threshold, "stalls": stalls}


def wait_lines(waits: dict, started_s: float) -> list[str]:
    """The report lines for the page's dispatch waits.

    One `chrome` line with the percentiles and the fixed bins, then a `note`
    per dispatch that waited past the stall bar. They are printed, never
    counted as a failure: a window in which the probe could not put a move on
    offer says nothing about the drag path, but it must not disappear into a
    green summary either.
    """
    if not waits["samples"]:
        return []
    bins = "  ".join(f"{label}:{count}" for label, count
                     in zip(waits["labels"], waits["counts"]))
    lines = [f"  chrome {waits['samples']} dispatches acknowledged, wait "
             f"median {waits['median_ms']:.0f}ms "
             f"p95 {waits['p95_ms']:.0f}ms max {waits['max_ms']:.0f}ms; "
             f"bins {bins}"]
    for stall in waits["stalls"]:
        lines.append(f"  note   a dispatch waited {stall['wait_ms']:.0f}ms at "
                     f"+{(stall['at_ms'] - started_s * 1000.0) / 1000.0:.2f}s: "
                     f"the renderer had not taken the event, so the host had "
                     f"nothing on offer")
    return lines


# Bins for capture-to-picture age, in milliseconds: the page's clock minus the
# host's capture stamp for a frame it has just applied. 16 ms is one frame at
# 60 Hz, 33 two, and 66 already means the picture is four frames behind the
# screen it shows. Fixed borders so two runs compare bin by bin.
PICTURE_AGE_EDGES = (8.0, 16.0, 33.0, 66.0, 133.0, 300.0)
PICTURE_AGE_LABELS = ("<8", "8-16", "16-33", "33-66", "66-133", ">=133")


def picture_age(samples: list, since_ms: float | None = None,
                until_ms: float | None = None) -> dict:
    """How old a frame already was when the page had it ready to show.

    The host stamps every frame packet with its capture time, and the page
    records that stamp against its own clock the moment inflate/decode is
    done. That difference covers encode, transport, decode and any queue the
    page held the frame in -- the rest of the chain the move-level numbers do
    not reach. On one machine the two clocks are the same clock, so the value
    is the end-to-end latency; across two machines it carries the skew, which
    is why the line is labelled `capture->picture` rather than assumed.
    """
    values = []
    for sample in samples or []:
        try:
            at_ms = float(sample["atMs"])
            age_ms = float(sample["ageMs"])
        except (KeyError, TypeError, ValueError):
            continue
        if since_ms is not None and at_ms < since_ms:
            continue
        if until_ms is not None and at_ms > until_ms:
            continue
        if not math.isfinite(age_ms):
            continue
        values.append(age_ms)
    counts = [0] * len(PICTURE_AGE_LABELS)
    for value in values:
        for index, edge in enumerate(PICTURE_AGE_EDGES):
            if value < edge:
                counts[index] += 1
                break
        else:
            counts[-1] += 1
    ordered = sorted(values)
    p95 = (ordered[min(len(ordered) - 1, max(0, math.ceil(0.95 * len(ordered)) - 1))]
           if ordered else 0.0)
    return {"samples": len(values), "median_ms": _median(values), "p95_ms": p95,
            "max_ms": max(values) if values else 0.0, "min_ms": min(values) if values else 0.0,
            "counts": counts, "labels": PICTURE_AGE_LABELS}


def picture_lines(picture: dict) -> list[str]:
    """One `picture` line: how old the frames were when the page could show them.

    Reported, never a verdict. A slow picture is a link or encoder question,
    not a drag fault, and the run already judges the drag path on its own
    evidence; this line exists so "the move arrived instantly and the picture
    came 200 ms later" is a number in the same report instead of a guess.
    """
    if not picture["samples"]:
        return []
    bins = "  ".join(f"{label}:{count}" for label, count
                     in zip(picture["labels"], picture["counts"]))
    return [f"  picture {picture['samples']} frames applied, capture->picture "
            f"median {picture['median_ms']:.0f}ms p95 {picture['p95_ms']:.0f}ms "
            f"max {picture['max_ms']:.0f}ms; bins {bins}"]


def _num(value, digits: int = 1) -> float:
    """A duration for the JSON report: fixed decimals so two runs diff cleanly."""
    try:
        return round(float(value), digits)
    except (TypeError, ValueError):
        return 0.0


def _bins(block: dict) -> list:
    """A histogram as `[{"bin": label, "count": n}]`, keeping the bin order.

    A list of pairs, not an object: the bins are ordered from fast to slow and
    a sorted-keys object would print them as "1-4", "16-64", "4-16", which
    reads as noise in a diff.
    """
    counts = list(block.get("counts") or [])
    labels = list(block.get("labels") or [])
    return [{"bin": str(label), "count": int(count)}
            for label, count in zip(labels, counts)]


def _latency(block: dict) -> dict:
    """One timed block (hold, host queue, dispatch wait, picture) as JSON.

    Every block the report prints has the same four numbers, and the ones that
    bin their samples also carry the histogram; this keeps the JSON in that
    shape instead of one hand-written object per section.
    """
    out = {"samples": int(block.get("samples") or 0),
           "median_ms": _num(block.get("median_ms")),
           "p95_ms": _num(block.get("p95_ms")),
           "max_ms": _num(block.get("max_ms"))}
    if block.get("counts") is not None:
        out["bins"] = _bins(block)
    return out


def session_transport(lines: list[str]) -> str:
    """Which transport carried the page's session, read from the host log.

    The page starts on a WebSocket and, when the host offers WebTransport,
    opens a second session on it and closes the first with
    reason="switched to webtransport". A host log with a WebTransport
    session.connect therefore means the page changed carriers; anything else
    means it stayed on the plain WebSocket.
    """
    for line in lines:
        if "session.connect" in line and "proto=webtransport" in line:
            return "webtransport"
    return "websocket"


def host_log_lines(logs: Path) -> list[str]:
    """Every line the host wrote to its diagnostic logs, oldest file first."""
    lines: list[str] = []
    for path in sorted(logs.glob("molink-*.log"),
                       key=lambda p: p.stat().st_mtime):
        lines.extend(path.read_text(encoding="utf-8",
                                    errors="replace").splitlines())
    return lines


def host_session_seen(logs: Path) -> bool:
    """Whether the host log recorded a viewer session at all.

    `session_transport` answers "websocket" for any log without a
    WebTransport session, which would also be true for a probe that never
    connected. Callers that care about the carrier must ask this first so a
    missing session is reported as missing instead of as a socket run.
    """
    return any("session.connect" in line or "session.open " in line
               for line in host_log_lines(logs))


async def wait_for_carrier(logs: Path, timeout: float = 15.0,
                           settle: float = 2.5) -> str:
    """Wait for a session, then for its WebTransport upgrade to settle.

    Returns the carrier, or "" when no session was recorded before the
    timeout. A page starts on the socket and switches to WebTransport a
    moment later; returning on the first session.connect would call every
    WebTransport run a socket run, so a socket session gets `settle` seconds
    to be replaced before the answer is final.
    """
    deadline = time.monotonic() + timeout
    first_seen: float | None = None
    while time.monotonic() < deadline:
        if host_session_seen(logs):
            lines = host_log_lines(logs)
            if session_transport(lines) == "webtransport":
                return "webtransport"
            if first_seen is None:
                first_seen = time.monotonic()
            elif time.monotonic() - first_seen >= settle:
                return "websocket"
        await asyncio.sleep(0.2)
    return "websocket" if host_session_seen(logs) else ""


def latest_session_id(lines: list[str]) -> str | None:
    """The newest host session in @p lines, or None.

    The page connects on a WebSocket and then upgrades to WebTransport, which
    opens a second host session and closes the first with
    reason="switched to webtransport". That upgrade lands a moment after the
    first session.open, so a probe that fixes the session id right at connect
    time can keep watching the socket session while the input lands on its
    replacement. Reading the host log again when the timeline is parsed
    follows the upgrade instead of racing it.
    """
    for line in reversed(lines):
        found = re.search(r"session\.open .*session_id=([A-Z0-9-]+)", line)
        if found:
            return found.group(1)
    return None


def summary_json(*, verdict: str, problems: list, core: dict, run: dict,
                 page: dict, client: dict | None = None,
                 host: dict | None = None, chrome: dict | None = None,
                 picture: dict | None = None, gaps: list | None = None,
                 gap_limit: int = 10, burst: dict | None = None,
                 applied_per_s: float | None = None,
                 drag_start_ms: float = 0.0,
                 transport: str | None = None) -> dict:
    """The whole run as one object: every number the report prints, keyed.

    `run` carries the sweep's own settings and totals (`seconds`,
    `interval_ms`, `moves`, `worst_gap_ms`), `core` the host's ready line
    (version / platform / capture / input / clipboard). A section that has no
    samples is left out rather than written as zeros: "no arrival stamps" and
    "every stamp said 0 ms" are different facts, and the report's own lines
    make the same distinction by not printing at all.

    Gaps keep the report's order (widest first) and are capped, because every
    inter-move window is a candidate and the tail is noise -- `gap_limit`
    bounds the file, the widest windows are the ones with a conclusion in
    them. Each gap carries `side`, the machine token the report's prose is
    built from; the sentence itself stays in the terminal report so two runs
    do not diff on wording.
    """
    entry = {
        "verdict": verdict,
        "problems": list(problems),
        "core": {key: core[key] for key in
                 ("version", "platform", "capture", "input", "clipboard")
                 if core.get(key) is not None},
        "run": {"seconds": _num(run.get("seconds")),
                "interval_ms": _num(run.get("interval_ms")),
                "moves": int(run.get("moves") or 0),
                "worst_gap_ms": _num(run.get("worst_gap_ms")),
                "gaps": [{"ms": _num(gap["seconds"] * 1000.0),
                          "side": gap["side"],
                          "page": int(gap["seen"]),
                          "probe": int(gap["dispatched"])}
                         for gap in sorted(gaps or [],
                                           key=lambda g: g["seconds"],
                                           reverse=True)[:gap_limit]]},
        "page": {key: int(page.get(key) or 0) for key in
                 ("down", "move", "up", "cancel", "lost")},
    }
    if transport is not None:
        entry["transport"] = transport
    if client is not None:
        entry["client"] = _latency(client)
        entry["client"].update({"messages": int(client.get("messages") or 0),
                                "page_moves": int(client.get("page") or 0),
                                "replaced": int(client.get("replaced") or 0)})
    if host is not None:
        entry["host"] = _latency(host)
    if chrome is not None:
        entry["chrome"] = _latency(chrome)
        entry["chrome"]["stall_ms"] = _num(chrome.get("stall_ms"))
        # Offsets from the drag start, not page-clock epoch: the report prints
        # "+12.23s" and a run diff should not change because the run happened
        # at a different time of day.
        entry["chrome"]["stalls"] = [
            {"at_ms": _num(stall["at_ms"] - drag_start_ms),
             "wait_ms": _num(stall["wait_ms"])}
            for stall in chrome.get("stalls") or []]
    if picture is not None:
        entry["picture"] = _latency(picture)
        entry["picture"]["min_ms"] = _num(picture.get("min_ms"))
    if burst is not None:
        entry["burst"] = _latency(burst)
        entry["burst"].update({"dispatched": int(burst.get("dispatched") or 0),
                               "page_moves": int(burst.get("page") or 0),
                               "messages": int(burst.get("messages") or 0),
                               "replaced": int(burst.get("replaced") or 0),
                               "rate_per_s": _num(burst.get("rate"))})
        if applied_per_s is not None:
            entry["burst"]["host_per_s"] = _num(applied_per_s)
    return entry


def write_summary(path: str | Path, payload: dict) -> Path:
    """Writes the JSON report, creating its parent directory if needed."""
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(payload, ensure_ascii=False, indent=2,
                                 sort_keys=True) + "\n", encoding="utf-8")
    return target


def burst_verdict(messages: int, seconds: float, min_messages: int = 10,
                  budget_per_s: float = 90.0) -> str | None:
    """Says whether the high-frequency pass stayed at frame rate.

    The 4 ms pass posts moves as fast as that pacing allows (up to ~250/s).
    The client is supposed to merge them per animation frame: one message per
    frame is ~60/s at 60 Hz, and even a 120 Hz display stays near 120. A
    client that writes every move as it arrives lands at the dispatch rate,
    which is the flood the queue exists to prevent -- and the one a fast hand
    drag would cause.

    Delivering fewer moves to the page (a slow browser, a busy runner) is not
    a failure: the rate it does send is still measured against the budget.
    """
    if seconds <= 0:
        return None
    if messages < min_messages:
        return (f"the {seconds:.1f}s high-frequency pass produced only "
                f"{messages} input messages; the send path stopped")
    rate = messages / seconds
    if rate > budget_per_s:
        return (f"the client sent {rate:.0f} messages/s during the "
                f"high-frequency pass (budget {budget_per_s:.0f}/s): moves are "
                f"not coalesced per frame")
    return None


def attribute_gap(start_ms: float, end_ms: float, page_ms: list[float],
                  dispatch_ms: list[float], host_ms: list[float],
                  cadence_ms: float = 0.0, holds: dict | None = None,
                  recv_ms: list[float] | None = None,
                  waits_ms: list[float] | None = None) -> dict:
    """Says which side lost the moves the host did not log in a window.

    Four clocks, all in epoch milliseconds on the probe machine:

      dispatch_ms  what the probe asked Chrome to do (CDP, Python clock);
      waits_ms     how long each of those CDP calls took to come back (the
                   renderer has to accept the event before it answers);
      page_ms      pointermoves the page actually received (Date.now());
      host_ms      moves the host applied (its own diagnostic log).

    An empty dispatch means the probe itself stalled. Moves dispatched but
    never seen by the page are the browser's doing. A dispatch that took most
    of the window is the browser holding the event, not a slow host: nothing
    was on offer, so the window is reported as `browser` and neither the wire
    nor the host queue is blamed for it. Moves the page saw but the host never
    applied went into the client's send path or the transport -- and there
    they split again:

      delay  every move the page saw came out of the host just after the
             window (the last one `late_ms` past it); nothing was lost, the
             move was simply late;
      client some of them never came out at all -- sent and dropped.

    Without per-move sequence numbers the host count is an upper bound, so a
    window only counts as a loss when the host produced fewer applies than the
    page saw moves. `ticks` puts the window against the move cadence: a 75 ms
    gap at 60 Hz is a stall, at 30 Hz one tick was late. `burst` (page events
    in the BURST_MS after the window) is printed against `expected`, the
    number the cadence would produce on its own, because a raw count of 4 at
    30 Hz means nothing was held back.
    """
    window_ms = end_ms - start_ms
    dispatched = sum(1 for t in dispatch_ms if start_ms < t < end_ms)
    # A CDP call that ends inside the window carried the whole stall: Chrome
    # acknowledges Input.dispatchMouseEvent after its renderer took the event,
    # so a blocked renderer shows up here and nowhere else. Two guards keep a
    # slow-but-normal call (one cadence tick) from being called a stall.
    stall_ms = None
    if waits_ms:
        pairs = [(d, w) for d, w in zip(dispatch_ms, waits_ms)
                 if start_ms < d <= end_ms]
        if pairs:
            candidate = max(pairs, key=lambda pair: pair[1])[1]
            if (cadence_ms > 0 and candidate >= 3.0 * cadence_ms
                    and candidate >= 0.5 * window_ms):
                stall_ms = candidate
    seen_times = [t for t in page_ms if start_ms < t < end_ms]
    seen = len(seen_times)
    burst = sum(1 for t in page_ms if end_ms <= t <= end_ms + BURST_MS)
    after = [t for t in host_ms if end_ms <= t <= end_ms + BURST_MS]
    late_ms = None
    if seen_times and after:
        matched = min(seen, len(after))
        late_ms = max(0.0, after[matched - 1] - seen_times[-1])
    # Same match against the host's arrival stamps: how much of `late_ms` was
    # spent before the host had the move at all, and how much the host then
    # held it. Both come from the same log line, so a missing stamp is None,
    # never a zero that would look like a fast host.
    arrive_ms = None
    host_hold_ms = None
    if recv_ms and seen_times and stall_ms is None:
        # Arrivals are filtered from the page's last move onward, not from the
        # window's end: a move the page saw just before the end is *received*
        # by the host before the host applies it, which is the end here.
        arrived = [t for t in recv_ms
                   if seen_times[-1] <= t <= end_ms + BURST_MS]
        if arrived:
            matched = min(seen, len(arrived))
            arrive_ms = max(0.0, arrived[matched - 1] - seen_times[-1])
            if late_ms is not None:
                host_hold_ms = max(0.0, late_ms - arrive_ms)
    expected = BURST_MS / cadence_ms if cadence_ms > 0 else 0.0
    hold_ms = None
    if holds:
        seen_holds = [holds[t] for t in seen_times if t in holds]
        if seen_holds:
            hold_ms = max(seen_holds)
    if dispatched == 0:
        side = "probe"
        why = "the probe dispatched no moves in this window"
    elif stall_ms is not None:
        # The event never made it into the page's queue until the renderer was
        # free again, so the host had nothing to apply and the wire had nothing
        # to carry. Reporting this as `delay` used to put a multi-second number
        # on the transport for a browser that was busy painting.
        side = "browser"
        why = (f"Chrome took {stall_ms:.0f}ms to accept one dispatched move, "
               f"so no move was on offer for most of this window")
    elif seen == 0:
        side = "browser"
        why = (f"{dispatched} moves were dispatched but the page saw none of "
               f"them")
    elif len(after) >= seen:
        side = "delay"
        why = (f"the page saw {seen} moves in this window and the host "
               f"applied the last of them {late_ms:.0f}ms after it")
        spent = []
        if hold_ms is not None:
            spent.append(f"{hold_ms:.0f}ms in the page's own queue")
        if arrive_ms is not None:
            spent.append(f"{arrive_ms:.0f}ms before the host saw it")
        if host_hold_ms is not None:
            spent.append(f"{host_hold_ms:.0f}ms in the host's queue")
        if spent:
            why += " (" + ", ".join(spent) + ")"
    else:
        side = "client"
        why = (f"the page saw {seen} moves in this window but only "
               f"{len(after)} came out of the host")
        if hold_ms is not None:
            why += f" (the last one sat {hold_ms:.0f}ms in the page)"
    return {"side": side, "dispatched": dispatched, "seen": seen,
            "burst": burst, "expected": expected, "late_ms": late_ms,
            "hold_ms": hold_ms, "arrive_ms": arrive_ms,
            "host_hold_ms": host_hold_ms, "stall_ms": stall_ms,
            "ticks": (end_ms - start_ms) / cadence_ms if cadence_ms > 0 else 0.0,
            "seconds": (end_ms - start_ms) / 1000.0, "why": why}


def all_gap_verdicts(starts, ends, moves, page_ms: list[float],
                     dispatch_ms: list[float],
                     holds: dict | None = None,
                     cadence_ms: float | None = None,
                     recvs: list | None = None,
                     waits_ms: list[float] | None = None) -> list[dict]:
    """Every drag window with its attribution, widest first.

    The single entry point for both the report and the self-test, so a change
    to how windows are built or how the cadence is derived cannot land on one
    path and be invisible on the other. @p cadence_ms lets a run that mixes
    two dispatch rates (the sweep and the high-frequency pass) state which one
    the tick counts should be read against instead of taking a median of both.
    @p recvs is the host arrival stamp of each move (parallel to @p moves);
    without it the verdict stops at "late" and never claims to know which side
    spent the time. @p waits_ms (parallel to @p dispatch_ms) is how long each
    CDP call took, which is the only place a blocked renderer is visible.
    """
    host_ms = [t * 1000.0 for t, _ in moves]
    host_recv_ms = [t for t in recvs if t is not None] if recvs else None
    if cadence_ms is None:
        cadence = move_cadence(dispatch_ms, host_ms)
    else:
        cadence = cadence_ms
    found = []
    for start_ms, end_ms in drag_windows(starts, ends, moves):
        if end_ms <= start_ms:
            continue
        verdict = attribute_gap(start_ms, end_ms, page_ms, dispatch_ms,
                                host_ms, cadence, holds, host_recv_ms,
                                waits_ms)
        found.append(verdict)
    found.sort(key=lambda v: v["seconds"], reverse=True)
    return found


def worst_gaps(starts, ends, moves, page_ms: list[float],
               dispatch_ms: list[float], limit: int = 3,
               holds: dict | None = None, cadence_ms: float | None = None,
               recvs: list | None = None,
               waits_ms: list[float] | None = None) -> list[dict]:
    """The widest host gaps with their attribution, widest first."""
    return all_gap_verdicts(starts, ends, moves, page_ms, dispatch_ms,
                            holds, cadence_ms, recvs, waits_ms)[:limit]


def _diag_line(when_s: float, session: str, phase: str,
               recv_ms: int | None = None,
               lag_ms: int | None = None) -> str:
    """One host diagnostic line in the shape parse_drag() reads.

    `recv_ms`/`lag_ms` are the two fields a 0.12.285+ host writes on a drag
    move; leaving them out produces the line an older host wrote, which the
    self-test uses to prove a missing stamp is never read as a zero.
    """
    stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime(when_s))
    millis = int(round((when_s - int(when_s)) * 1000)) % 1000
    extra = ""
    if recv_ms is not None:
        extra += f" recv={recv_ms}"
    if lag_ms is not None:
        extra += f" lag={lag_ms}"
    return (f"{stamp}.{millis:03d}+00:00 debug input.drag drag {phase} "
            f"x=0.500 y=0.500{extra} session_id={session}")


def selftest() -> int:
    """Runs the verdicts over synthetic timelines, without a browser.

    The real probe needs a host, Chrome and an X display; this covers the
    analysis half in isolation, including the two attributions that used to
    be indistinguishable.
    """
    session = "SELFTEST0001"
    base = time.mktime((2026, 12, 12, 10, 0, 0, 0, 0, -1))

    def timeline(offset, release, session_id=session):
        lines = [_diag_line(base, session_id, "phase=start")]
        lines += [_diag_line(base + off, session_id, "phase=move")
                  for off in offset]
        lines.append(_diag_line(base + release, session_id, "phase=end"))
        drag = parse_drag(lines, session_id)
        return drag, [t * 1000.0 for t, _ in drag["moves"]]

    def verdicts_of(offset, release, page_offsets, dispatch_offsets,
                    send_offsets=None, wait_ms=None):
        drag, host_ms = timeline(offset, release)
        page = [base * 1000.0 + off * 1000.0 for off in page_offsets]
        sent = [base * 1000.0 + off * 1000.0 for off in dispatch_offsets]
        holds = None
        if send_offsets is not None:
            queue = client_hold(page, [(base * 1000.0 + off * 1000.0, 1)
                                       for off in send_offsets])
            holds = queue["holds"]
        return worst_gaps(drag["starts"], drag["ends"], drag["moves"], page,
                          sent, limit=99, holds=holds,
                          waits_ms=wait_ms), drag

    failures: list[str] = []

    def expect(name, found, side, seconds):
        worst = found[0] if found else None
        if worst is None:
            failures.append(f"{name}: no window found")
        elif worst["side"] != side or abs(worst["seconds"] - seconds) > 0.01:
            failures.append(f"{name}: got {worst['side']} {worst['seconds']:.2f}s,"
                            f" expected {side} {seconds:.2f}s")

    # The page never saw the motion the probe dispatched: the browser dropped
    # it, not the client and not the host.
    found, _ = verdicts_of([0.02, 3.0], 3.02,
                           [0.02, 3.0],
                           [0.02, 0.1, 1.0, 2.0, 2.9, 3.0])
    expect("browser", found, "browser", 2.98)
    if found and found[0]["dispatched"] != 4:
        failures.append("browser: dispatched count inside the gap is "
                        f"{found[0]['dispatched']}, expected 4")

    # The page did see them and the host still logged nothing: the client's
    # send path or the transport held the moves back. Only one of the three
    # came out, so this stays a loss.
    found, _ = verdicts_of([0.02, 3.0], 3.02,
                           [0.02, 1.0, 1.02, 1.04, 3.0, 3.05],
                           [0.02, 1.0, 1.02, 1.04, 3.0])
    expect("client", found, "client", 2.98)
    if found and "only" not in found[0]["why"]:
        failures.append("client: the why text does not say how many came out: "
                        + found[0]["why"])

    # Nothing dispatched at all: the probe itself stalled.
    found, _ = verdicts_of([0.02, 3.0], 3.02, [0.02, 3.0], [0.02, 3.0])
    expect("probe", found, "probe", 2.98)

    # A move the page saw 2 ms before the window closed and the host applied
    # at the boundary is late, not lost: 0.12.275 called this "client: the
    # host applied none of them" because the boundary move counted as lost.
    found, _ = verdicts_of([0.02, 0.108], 0.12,
                           [0.02, 0.106, 0.120, 0.153, 0.186, 0.219],
                           [0.02, 0.106, 0.120, 0.153, 0.186])
    expect("delay", found, "delay", 0.088)
    if found:
        worst = found[0]
        if worst["late_ms"] is None or abs(worst["late_ms"] - 2.0) > 0.5:
            failures.append(f"delay: late {worst['late_ms']} ms, expected 2")
        if abs(worst["ticks"] - 88.0 / 33.0) > 0.1:
            failures.append(f"delay: tick count {worst['ticks']:.2f}, expected "
                            f"{88.0 / 33.0:.2f} at a 33 ms cadence")
        # 4 page events in the 120 ms burst window is the normal 30 Hz rate,
        # not a held-back flush: 120/33 ~ 3.6 expected.
        if worst["burst"] != 4 or not 3.5 < worst["expected"] < 3.7:
            failures.append(f"delay: burst {worst['burst']} / expected "
                            f"{worst['expected']:.2f}, expected 4 / 3.64")
        rendered = gap_lines(found)[0]
        for field in ("tick=2.7x", "late=2ms", "burst=4/3.6", "-> delay:"):
            if field not in rendered:
                failures.append(f"delay: {field!r} missing from {rendered!r}")

    # The third suspect: the page's own coalescing queue. A move the page saw
    # 30 ms before the client wrote it is the client's delay, not the
    # transport's -- and a fast client must not be blamed for a host gap.
    found, _ = verdicts_of([0.02, 0.108], 0.12,
                           [0.02, 0.106],
                           [0.02, 0.106, 0.120, 0.153],
                           send_offsets=[0.05, 0.136])
    expect("hold", found, "delay", 0.088)
    if found:
        worst = found[0]
        if worst["hold_ms"] is None or abs(worst["hold_ms"] - 30.0) > 0.5:
            failures.append(f"hold: hold {worst['hold_ms']} ms, expected 30")
        rendered = gap_lines(found)[0]
        for field in ("hold=30ms", "page's own queue"):
            if field not in rendered:
                failures.append(f"hold: {field!r} missing from {rendered!r}")

    # The host's own share of a late move: it reached the host 2 ms after the
    # page saw it and was injected 58 ms later. Without the recv/lag stamps
    # this is just "late 60 ms", which reads as a slow wire.
    base_ms = base * 1000.0
    lines = [_diag_line(base + 0.020, session, "phase=start"),
             _diag_line(base + 0.020, session, "phase=move",
                        recv_ms=int(base_ms + 20), lag_ms=0),
             _diag_line(base + 0.166, session, "phase=move",
                        recv_ms=int(base_ms + 108), lag_ms=58),
             _diag_line(base + 0.200, session, "phase=end")]
    drag = parse_drag(lines, session)
    page = [base_ms + 20.0, base_ms + 106.0]
    sent = [base_ms + 20.0, base_ms + 106.0]
    split = all_gap_verdicts(drag["starts"], drag["ends"], drag["moves"],
                             page, sent, None, 33.0, drag["recvs"])[0]
    if split["late_ms"] is None or abs(split["late_ms"] - 60.0) > 0.5:
        failures.append(f"split: late {split['late_ms']} ms, expected 60")
    if split["arrive_ms"] is None or abs(split["arrive_ms"] - 2.0) > 0.5:
        failures.append(f"split: arrival {split['arrive_ms']} ms, expected 2")
    if (split["host_hold_ms"] is None
            or abs(split["host_hold_ms"] - 58.0) > 0.5):
        failures.append(f"split: host hold {split['host_hold_ms']} ms, "
                        "expected 58")
    rendered = gap_lines([split])[0]
    for field in ("wire=2ms", "host=58ms", "before the host saw it",
                  "in the host's queue"):
        if field not in rendered:
            failures.append(f"split: {field!r} missing from {rendered!r}")

    # A host that predates the stamps writes the same timeline without them:
    # the report must stay quiet about which side spent the time rather than
    # print two zeros.
    plain = [_diag_line(base + 0.020, session, "phase=start"),
             _diag_line(base + 0.020, session, "phase=move"),
             _diag_line(base + 0.166, session, "phase=move"),
             _diag_line(base + 0.200, session, "phase=end")]
    drag = parse_drag(plain, session)
    old = all_gap_verdicts(drag["starts"], drag["ends"], drag["moves"],
                           page, sent, None, 33.0, drag["recvs"])[0]
    if old["arrive_ms"] is not None or "before the host saw it" in old["why"]:
        failures.append("nostamp: a line without recv/lag produced a split: "
                        + old["why"])

    stats = host_queue([0, 1, 2, None, 10])
    if (stats["samples"], stats["max_ms"], stats["p95_ms"]) != (4, 10.0, 10.0):
        failures.append("host queue: samples/max/p95 "
                        f"{stats['samples']}/{stats['max_ms']}/{stats['p95_ms']},"
                        " expected 4/10/10")

    # One input message per frame, several moves per frame: the queue keeps the
    # newest and the earlier ones are replaced, not held.
    queue = client_hold([1000.0, 1004.0, 1008.0, 1012.0], [(1016.0, 1)])
    if (queue["messages"], queue["replaced"], queue["samples"]) != (1, 3, 1):
        failures.append("coalesce: messages/replaced/samples "
                        f"{queue['messages']}/{queue['replaced']}/"
                        f"{queue['samples']}, expected 1/3/1")
    if abs(queue["max_ms"] - 4.0) > 0.01:
        failures.append(f"coalesce: hold {queue['max_ms']} ms, expected 4")
    # A client that writes each move as it arrives holds it for nothing, and
    # a message with no pointermove behind it is not a sample.
    queue = client_hold([1000.0, 1016.0, 1032.0],
                        [(1000.0, 1), (1016.0, 1), (1032.0, 1), (1100.0, 1)])
    if queue["median_ms"] != 0.0 or queue["max_ms"] != 0.0:
        failures.append(f"prompt: median {queue['median_ms']} / max "
                        f"{queue['max_ms']} ms, expected 0/0")
    if queue["samples"] != 3:
        failures.append(f"prompt: {queue['samples']} samples, expected 3")

    # The high-frequency pass: 250 moves/s into the page, one message per
    # animation frame out. Every move either leaves in a message or is
    # replaced by the newer position of its frame, and no move waits longer
    # than the pacing itself.
    burst_page = [1000.0 + 4.0 * i for i in range(250)]
    burst_sends = [(1003.0 + 17.0 * i, 4) for i in range(58)]
    burst = client_hold(burst_page, burst_sends)
    if burst["replaced"] < 150:
        failures.append(f"burst: {burst['replaced']} moves replaced for "
                        f"{burst['page']} page moves, expected the queue to merge them")
    if burst["messages"] != len(burst_sends):
        failures.append(f"burst: {burst['messages']} messages for "
                        f"{len(burst_sends)} sends")
    if not 0.0 <= burst["median_ms"] <= 4.01 or burst["max_ms"] > 4.01:
        failures.append(f"burst: hold median {burst['median_ms']} / max "
                        f"{burst['max_ms']} ms, expected 0..4 at 4 ms pacing")
    problem = burst_verdict(burst["messages"], 1.0)
    if problem:
        failures.append("burst: coalesced pass rejected: " + problem)
    # The same moves written one message each: 250/s, over the 90/s budget.
    flood = client_hold(burst_page, [(t, 1) for t in burst_page])
    problem = burst_verdict(flood["messages"], 1.0)
    if not problem or "coalesced" not in problem:
        failures.append(f"flood: {flood['messages']} messages/s was not "
                        f"rejected (verdict {problem!r})")
    empty = burst_verdict(0, 1.0)
    if empty is None or "stopped" not in empty:
        failures.append("burst: an empty pass was not rejected")

    # A clean 20 ms sweep has no window over the 800 ms budget, and the tail
    # window (last move -> release) is part of the set.
    offsets = [0.02 + 0.02 * i for i in range(25)]
    found, drag = verdicts_of(offsets, offsets[-1] + 0.01, offsets, offsets)
    if found and found[0]["seconds"] > 0.8:
        failures.append(f"clean: worst gap {found[0]['seconds']:.2f}s is over budget")
    windows = drag_windows(drag["starts"], drag["ends"], drag["moves"])
    if len(windows) != len(offsets) + 1:
        failures.append(f"clean: {len(windows)} windows for {len(offsets)} moves,"
                        " expected one more (press->first and last->release)")
    if found and found[0]["ticks"] > 1.5:
        failures.append(f"clean: a 20 ms sweep came out as {found[0]['ticks']:.1f}"
                        " ticks per gap; the cadence is wrong")

    # A dispatch that Chrome held for the whole window: the page was offered
    # nothing, so this must not come out as a slow wire. Same timeline as a
    # plain late window, only the CDP wait differs -- without the wait the
    # tiniest difference in exposure would decide the verdict.
    stalled = [0.02, 0.05, 0.08, 2.98, 3.01]
    seen_through = [0.02, 0.05, 0.08, 0.09, 2.98, 3.01]
    dispatch = [0.02, 0.05, 0.08, 0.09, 2.979, 3.01]
    waits = [1.0, 1.0, 1.0, 2800.0, 1.0, 1.0]
    found, _ = verdicts_of(stalled, 3.02, seen_through, dispatch, wait_ms=waits)
    expect("chrome", found, "browser", 2.90)
    if found and not found[0].get("stall_ms"):
        failures.append("chrome: the blocked dispatch was not recorded")
    elif found and found[0].get("arrive_ms") is not None:
        failures.append("chrome: a blocked renderer still produced a wire number")
    found, _ = verdicts_of(stalled, 3.02, seen_through, dispatch,
                           wait_ms=[1.0] * len(dispatch))
    if not found or found[0]["side"] != "delay":
        failures.append("chrome: the same timeline without a blocked dispatch "
                        f"was {found[0]['side'] if found else 'empty'}, expected delay")

    # The page-side histogram: every dispatch lands in exactly one bin, and the
    # stall bar follows the cadence (three ticks) over a 50 ms floor, so the
    # 4 ms pass does not flag ordinary frame turns as stalls.
    dist = page_wait([0.4, 2.0, 9.0, 33.0, 100.0, 2800.0])
    if sum(dist["counts"]) != 6 or dist["counts"] != [1, 1, 1, 1, 1, 1]:
        failures.append(f"waits: bins {dist['counts']} for one sample per bin")
    if abs(dist["max_ms"] - 2800.0) > 0.01:
        failures.append(f"waits: max {dist['max_ms']} ms, expected 2800")
    stalled_waits = page_wait([1.0, 60.0, 2800.0],
                              [1000.0, 1016.0, 1032.0], cadence_ms=16.0)
    if [s["at_ms"] for s in stalled_waits["stalls"]] != [1016.0, 1032.0]:
        failures.append("waits: the stall bar did not follow the cadence: "
                        f"{stalled_waits['stalls']}")
    tight = page_wait([1.0, 20.0], [1000.0, 1004.0], cadence_ms=4.0)
    if tight["stalls"]:
        failures.append("waits: a 20 ms dispatch at 4 ms pacing was called a stall")
    # The rendered lines: one `chrome` line with the bins, one `note` per
    # blocked dispatch, and nothing at all when no dispatch was timed.
    rendered = wait_lines({"samples": 3, "median_ms": 0.0, "p95_ms": 60.0,
                           "max_ms": 2800.0, "labels": PAGE_WAIT_LABELS,
                           "counts": [2, 0, 0, 1, 0, 0], "stall_ms": 48.0,
                           "stalls": [{"at_ms": 1032.0, "wait_ms": 2800.0}]}, 1.0)
    if len(rendered) != 2 or "bins <1:2" not in rendered[0]:
        failures.append(f"waits: the report line is wrong: {rendered}")
    elif "+0.03s" not in rendered[1] or "2800ms" not in rendered[1]:
        failures.append(f"waits: the stall note is wrong: {rendered[1]}")
    if wait_lines({"samples": 0, "stalls": []}, 0.0):
        failures.append("waits: a run with no dispatch printed a chrome line")

    # The picture leg: one sample per bin, the window keeps only the drag's
    # frames, malformed samples are skipped instead of counted, and the line
    # names what it measured.
    frames = picture_age([
        {"atMs": 1_000.0, "ageMs": 4.0},
        {"atMs": 1_100.0, "ageMs": 12.0},
        {"atMs": 1_200.0, "ageMs": 20.0},
        {"atMs": 1_300.0, "ageMs": 50.0},
        {"atMs": 1_400.0, "ageMs": 100.0},
        {"atMs": 1_500.0, "ageMs": 400.0},
    ])
    if frames["counts"] != [1, 1, 1, 1, 1, 1]:
        failures.append(f"picture: bins {frames['counts']} for one sample per bin")
    if abs(frames["max_ms"] - 400.0) > 0.01 or abs(frames["median_ms"] - 35.0) > 0.01:
        failures.append(f"picture: median/max {frames['median_ms']}/{frames['max_ms']}")
    windowed = picture_age([
        {"atMs": 900.0, "ageMs": 5.0},   # before the drag: a connect keyframe
        {"atMs": 1_100.0, "ageMs": 30.0},
        {"atMs": 1_200.0, "ageMs": None},
        {"atMs": 1_300.0, "ageMs": 45.0},
    ], since_ms=1_000.0)
    if windowed["samples"] != 2 or abs(windowed["max_ms"] - 45.0) > 0.01:
        failures.append(f"picture: the drag window kept {windowed['samples']} "
                        f"samples, max {windowed['max_ms']}")
    rendered = picture_lines(frames)
    if len(rendered) != 1 or "capture->picture" not in rendered[0] or \
            "bins <8:1" not in rendered[0] or "max 400ms" not in rendered[0]:
        failures.append(f"picture: the report line is wrong: {rendered}")
    if picture_lines(picture_age([])):
        failures.append("picture: a run with no frames printed a picture line")

    # The JSON report: the same numbers as one object, sections that had no
    # samples left out instead of zeroed, histograms keyed by label, gaps
    # widest first and capped, and a file two runs can diff byte for byte.
    report = summary_json(
        verdict="pass", problems=[],
        core={"version": "0.12.292", "platform": "linux", "capture": "x11-shm",
              "input": "xtest", "clipboard": "x11"},
        run={"seconds": 30.0, "interval_ms": 16.0, "moves": 1875,
             "worst_gap_ms": 71.44},
        page={"down": 1, "move": 1875, "up": 1, "cancel": 0, "lost": 0},
        client={"samples": 1800, "page": 1875, "messages": 1800,
                "median_ms": 3.24, "p95_ms": 12.0, "max_ms": 40.0,
                "replaced": 75},
        host={"samples": 1875, "median_ms": 0.0, "p95_ms": 1.0, "max_ms": 2.0},
        chrome={"samples": 1875, "median_ms": 0.4, "p95_ms": 4.0,
                "max_ms": 28.0, "counts": [1700, 150, 20, 5, 0, 0],
                "labels": PAGE_WAIT_LABELS, "stall_ms": 50.0,
                "stalls": [{"at_ms": 1032.0, "wait_ms": 2800.0}]},
        picture={"samples": 67, "median_ms": 7.0, "p95_ms": 16.0,
                 "max_ms": 64.0, "min_ms": 2.0,
                 "counts": [41, 22, 3, 1, 0, 0], "labels": PICTURE_AGE_LABELS},
        gaps=[{"seconds": 0.0714, "side": "client", "why": "coalesced",
               "seen": 1, "dispatched": 4}],
        burst={"samples": 900, "page": 1400, "messages": 900, "replaced": 500,
               "median_ms": 4.0, "p95_ms": 8.0, "max_ms": 12.0,
               "dispatched": 1400, "rate": 150.0},
        applied_per_s=148.0, drag_start_ms=1_000.0)

    def bin_count(block: dict, label: str) -> int:
        return next((entry["count"] for entry in block["bins"]
                     if entry["bin"] == label), -1)

    if report["verdict"] != "pass" or report["run"]["worst_gap_ms"] != 71.4:
        failures.append(f"json: verdict or worst gap wrong: {report['run']}")
    if report["client"]["median_ms"] != 3.2 or report["client"]["replaced"] != 75:
        failures.append(f"json: client block wrong: {report['client']}")
    if bin_count(report["picture"], "<8") != 41 or "bins" in report["host"]:
        failures.append(f"json: histogram wrong: {report['picture']}")
    if [entry["bin"] for entry in report["chrome"]["bins"]] != list(PAGE_WAIT_LABELS):
        failures.append("json: the histogram lost the bin order")
    if report["chrome"]["stalls"][0]["wait_ms"] != 2800.0 or \
            report["chrome"]["stalls"][0]["at_ms"] != 32.0:
        failures.append(f"json: a blocked dispatch is wrong: {report['chrome']}")
    if report["burst"]["host_per_s"] != 148.0 or \
            report["burst"]["rate_per_s"] != 150.0:
        failures.append(f"json: burst block wrong: {report['burst']}")
    if report["run"]["gaps"][0]["ms"] != 71.4:
        failures.append(f"json: gap in ms wrong: {report['run']['gaps']}")
    # A section the run never measured is absent, not a row of zeros.
    lean = summary_json(verdict="fail", problems=["no moves"], core={}, run={},
                        page={})
    if lean["verdict"] != "fail" or "client" in lean or "picture" in lean:
        failures.append(f"json: an empty run invented sections: {sorted(lean)}")
    if lean["core"] or lean["run"]["gaps"]:
        failures.append("json: an empty run wrote an empty core/gap list")
    # Carrier: a plain WebSocket log has no WebTransport connect; an upgrade
    # leaves the WebTransport session.connect in the host log.
    ws_only = ["INFO session.connect peer=::ffff:127.0.0.1 port=1 proto=websocket path=direct"]
    with_wt = ws_only + ["INFO session.connect peer=webtransport port=0 proto=webtransport path=direct"]
    if session_transport(ws_only) != "websocket" or session_transport(with_wt) != "webtransport":
        failures.append("transport: the host log carrier was misread")
    carried = summary_json(verdict="pass", problems=[], core={}, run={},
                           page={}, transport="webtransport")
    if carried.get("transport") != "webtransport":
        failures.append("json: the carrier is missing from the report")
    # Carrier upgrade: the page opens a socket session, then upgrades onto
    # WebTransport, which opens a second session and closes the first. The
    # drag lands on the newer session, so the probe has to resolve it from the
    # host log instead of keeping the id it read at connect time.
    upgraded = [
        "2026-12-19T13:46:00.000+08:00 INFO session.open peer=::ffff:127.0.0.1 intent=desktop session_id=WS0000000001",
        "2026-12-19T13:46:00.200+08:00 INFO session.open peer=webtransport intent=desktop session_id=WT0000000002",
        "2026-12-19T13:46:00.205+08:00 INFO session.close peer=::ffff:127.0.0.1 session_id=WS0000000001 close_code=1000 reason=\"switched to webtransport\"",
        _diag_line(base + 0.020, "WT0000000002", "phase=start"),
        _diag_line(base + 0.200, "WT0000000002", "phase=end"),
    ]
    if latest_session_id(upgraded) != "WT0000000002":
        failures.append(f"upgrade: latest session {latest_session_id(upgraded)!r}, "
                        "expected the WebTransport one")
    moved = parse_drag(upgraded, "WT0000000002")
    if (len(moved["starts"]), len(moved["ends"]), moved["closes"]) != (1, 1, 0):
        failures.append(f"upgrade: the WebTransport session timeline was "
                        f"misread: {moved}")

    # wait_for_carrier: a socket-only log settles to websocket after the wait
    # window, an upgrade that lands during the wait is picked up, and a log
    # with no session comes back empty instead of being called a socket.
    async def carrier_wait_checks() -> list[str]:
        problems: list[str] = []
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            empty = root / "empty"
            empty.mkdir()
            (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
            socket_only = root / "socket"
            socket_only.mkdir()
            (socket_only / "molink-2026-12-20.log").write_text(
                ws_only[0] + "\n")
            late = root / "late"
            late.mkdir()
            log = late / "molink-2026-12-20.log"
            log.write_text(ws_only[0] + "\n")

            async def upgrade() -> None:
                await asyncio.sleep(0.15)
                with log.open("a", encoding="utf-8") as handle:
                    handle.write(with_wt[-1] + "\n")

            task = asyncio.create_task(upgrade())
            got_late = await wait_for_carrier(late, timeout=2.0, settle=1.0)
            await task
            got_socket = await wait_for_carrier(socket_only, timeout=2.0,
                                                settle=0.2)
            got_empty = await wait_for_carrier(empty, timeout=0.4, settle=0.1)
            if got_late != "webtransport":
                problems.append("carrier: an upgrade during the wait read "
                                f"{got_late!r}, expected webtransport")
            if got_socket != "websocket":
                problems.append("carrier: a socket-only log read "
                                f"{got_socket!r}, expected websocket")
            if got_empty:
                problems.append("carrier: a log with no session read "
                                f"{got_empty!r}, expected empty")
        return problems

    failures.extend(asyncio.run(carrier_wait_checks()))
    # Gaps keep the widest windows, in the report's order.
    many = [{"seconds": 0.01 * i, "side": "client", "seen": 1,
             "dispatched": 2} for i in range(20)]
    capped = summary_json(verdict="pass", problems=[], core={}, run={},
                          page={}, gaps=many)["run"]["gaps"]
    if len(capped) != 10 or capped[0]["ms"] != 190.0:
        failures.append(f"json: gaps are not the widest ten: {capped[:2]}")
    # The written file: round-trips, ends with a newline, creates its directory.
    with tempfile.TemporaryDirectory() as tmp:
        target = write_summary(Path(tmp) / "nested" / "drag.json", report)
        text = target.read_text(encoding="utf-8")
        if json.loads(text) != report:
            failures.append("json: the written file does not round-trip")
        if not text.endswith("}\n"):
            failures.append("json: the file does not end with a newline")

    if failures:
        print("drag probe self-test: FAIL")
        for failure in failures:
            print("  - " + failure)
        return 1
    print("drag probe self-test: PASS (browser / client / delay / probe "
          "attribution, blocked-dispatch split, page wait histogram, picture "
          "age, page queue hold, host arrival-to-injection split, cadence, "
          "clean sweep, the 4 ms coalescing pass, and the JSON report)")
    return 0


def gap_lines(verdicts) -> list[str]:
    """The report lines for the widest gaps, widest first.

    `tick` is the window against the move cadence (1.0 = one tick late),
    `late` is how far past the window the last move the page saw came out of
    the host, and `burst` is printed against the cadence's own expectation --
    4 at 30 Hz is the normal rate, not a held-back flush.
    """
    lines = []
    for verdict in verdicts[:3]:
        detail = ""
        if verdict["ticks"]:
            detail += f" tick={verdict['ticks']:.1f}x"
        if verdict["late_ms"] is not None:
            detail += f" late={verdict['late_ms']:.0f}ms"
        if verdict.get("hold_ms") is not None:
            detail += f" hold={verdict['hold_ms']:.0f}ms"
        if verdict.get("arrive_ms") is not None:
            detail += f" wire={verdict['arrive_ms']:.0f}ms"
        if verdict.get("host_hold_ms") is not None:
            detail += f" host={verdict['host_hold_ms']:.0f}ms"
        if verdict.get("stall_ms") is not None:
            detail += f" chrome={verdict['stall_ms']:.0f}ms"
        if verdict["expected"]:
            detail += f" burst={verdict['burst']}/{verdict['expected']:.1f}"
        else:
            detail += f" burst={verdict['burst']}"
        lines.append(f"  gap    {verdict['seconds'] * 1000:6.0f}ms{detail}"
                     f"  page={verdict['seen']:4d}"
                     f" probe={verdict['dispatched']:4d}"
                     f" -> {verdict['side']}: {verdict['why']}")
    return lines


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-drag-"))
    core = Core(args.core, str(Path(args.web_root).resolve()), workdir, args.code)
    chrome = find_chrome(args.chrome)
    profile = workdir / "chrome-profile"
    chrome_proc = None
    try:
        core.start()
        print(f"core ready  port={core.port}  input={core.ready.get('input')}")
        env = dict(os.environ)
        env["DISPLAY"] = env.get("DISPLAY", ":99")
        chrome_args = [
            chrome,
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
            chrome_args,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            return int(port_file.read_text().splitlines()[0])

        port = await wait_for(devtools_port, "Chrome DevTools port")

        def page_target():
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{port}/json/list", timeout=3
                ) as response:
                    targets = json.load(response)
            except Exception:
                return None
            pages = [
                target
                for target in targets
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl")
            ]
            # Chrome may still be on about:blank when the DevTools endpoint
            # answers; prefer the page that already has the UI URL.
            for target in pages:
                if f":{core.port}" in (target.get("url") or ""):
                    return target
            return pages[0] if pages else None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        # The target may still be about:blank; navigate it ourselves and wait
        # for the bundle to run before looking for the connect form.
        await cdp.send("Page.navigate", {"url": core.ui_url})
        await wait_for(
            lambda: cdp.eval(
                "location.href.includes('?client=') &&"
                " document.readyState === 'complete'"
            ),
            "page load",
            timeout=45,
        )

        address = f"127.0.0.1:{core.port}"

        async def connect_step():
            value = await cdp.eval(
                CONNECT_JS % (json.dumps(address), json.dumps(args.code))
            )
            if isinstance(value, str) and value.startswith("connecting:"):
                return value
            return None

        try:
            clicked = await wait_for(connect_step, "address field", timeout=45)
        except RuntimeError:
            print("page text: " + str(await cdp.eval("document.body.innerText.slice(0,400)")))
            raise
        print(f"connecting to {address} via {clicked}")
        approved = False
        for _ in range(int(25 / 0.2)):
            if await cdp.eval("document.querySelector('canvas') !== null"):
                break
            allow = await cdp.eval(
                "(() => { const icon = document.querySelector("
                "'svg.lucide-shield-check');"
                "const dialog = icon && icon.closest('[data-local-input=\"true\"]');"
                "const b = dialog && dialog.querySelector('button.btn-primary');"
                "if (b) { b.click(); return true; } return false; })()"
            )
            if allow and not approved:
                approved = True
                print("approved the access request in the host page")
            await asyncio.sleep(0.2)
        else:
            print("page text: " + str(await cdp.eval("document.body.innerText.slice(0,400)")))
            raise RuntimeError("the session page never appeared")
        rect = await cdp.eval(
            "(() => { const b = document.querySelector('canvas')"
            ".getBoundingClientRect();"
            "return { x: b.x, y: b.y, w: b.width, h: b.height }; })()"
        )
        print(f"picture rect {rect}")
        instrumented = await cdp.eval(PROBE_JS)
        if instrumented != "ready":
            raise RuntimeError(f"could not instrument the surface: {instrumented}")

        session_id = None
        for _ in range(50):
            lines = core.diag_log().read_text(errors="replace").splitlines()
            session_id = latest_session_id(lines)
            if session_id:
                break
            await asyncio.sleep(0.2)
        if not session_id:
            raise RuntimeError("no session.open in the host log")
        print(f"host session {session_id}")

        # A real hand drag: press near the top-left, sweep the whole picture
        # (and a little past its edges), release near the bottom-right.
        x0 = rect["x"] + rect["w"] * args.start_x
        y0 = rect["y"] + rect["h"] * args.start_y
        x1 = rect["x"] + rect["w"] * args.end_x
        y1 = rect["y"] + rect["h"] * args.end_y
        dispatch_ms: list[float] = []
        # How long each CDP call took to be acknowledged. Chrome answers a
        # dispatched mouse event only after its renderer took it, so this is
        # where a busy page shows up before anything reaches the host.
        dispatch_wait_ms: list[float] = []

        async def move_to(x: float, y: float, buttons: int) -> None:
            began = time.time()
            await cdp.mouse("mouseMoved", x, y, buttons)
            dispatch_ms.append(time.time() * 1000.0)
            dispatch_wait_ms.append((time.time() - began) * 1000.0)

        await move_to(x0, y0, 0)
        press_began = time.time()
        await cdp.mouse("mousePressed", x0, y0, 1)
        # The press counts as a dispatched event too: the gap before the first
        # move is measured from it, and an empty dispatch list there would
        # misreport the probe as the culprit.
        dispatch_ms.append(time.time() * 1000.0)
        dispatch_wait_ms.append((time.time() - press_began) * 1000.0)
        print(f"hold started at ({x0:.1f},{y0:.1f}), {args.seconds}s sweep")
        started = time.time()
        steps = 0
        while True:
            elapsed = time.time() - started
            if elapsed >= args.seconds:
                break
            phase = elapsed / max(1e-6, args.seconds)
            # One monotonic sweep from the press point to the release point,
            # with a small hand-like wobble so the drag is not a single
            # straight vector (a real mouse never is).
            wobble = 0.006 * math.sin(phase * 6.283 * 6)
            x = x0 + (x1 - x0) * phase + wobble * rect["w"]
            y = y0 + (y1 - y0) * phase - wobble * rect["h"]
            await move_to(x, y, 1)
            steps += 1
            await asyncio.sleep(args.interval_ms / 1000.0)
        # The tick unit for the gap report is the sweep's pacing; the pass
        # below runs 5x faster and would drag a shared median half way.
        cadence_ms = move_cadence(dispatch_ms, [])
        # The high-frequency pass: several moves per animation frame. A small
        # box, because at 4 ms a full-width sweep would cross the picture in
        # well under a second; the button stays down throughout, so this is
        # still one gesture.
        burst_start = None
        burst_steps = 0
        burst_seconds = 0.0
        if args.burst_seconds > 0:
            burst_start = time.time() * 1000.0
            bx0 = rect["x"] + rect["w"] * 0.42
            bx1 = rect["x"] + rect["w"] * 0.58
            by = rect["y"] + rect["h"] * 0.5
            burst_began = time.time()
            while True:
                phase = (time.time() - burst_began) / args.burst_seconds
                if phase >= 1.0:
                    break
                # Two round trips per pass, so the pointer stays in the box.
                tri = abs((phase * 4.0) % 2.0 - 1.0)
                # Posted, not awaited: an awaited dispatch is acknowledged
                # after its frame, which caps any pass at one move per frame
                # (measured 60/s with a 4 ms sleep). Posting lets several
                # moves land inside one frame, which is the whole point.
                post_began = time.time()
                await cdp.mouse_post("mouseMoved", bx0 + (bx1 - bx0) * tri, by, 1)
                dispatch_ms.append(time.time() * 1000.0)
                # A posted call is only a socket write, so a stall here is the
                # probe or the CDP socket, not the renderer -- still worth
                # measuring, because the window would otherwise blame the
                # host for moves that were never sent.
                dispatch_wait_ms.append((time.time() - post_began) * 1000.0)
                burst_steps += 1
                await asyncio.sleep(args.burst_interval_ms / 1000.0)
            burst_seconds = time.time() - burst_began
            rate = burst_steps / burst_seconds if burst_seconds else 0.0
            print(f"high-frequency pass {burst_steps} moves in {burst_seconds:.1f}s "
                  f"({rate:.0f}/s at {args.burst_interval_ms:.0f}ms)")
        await move_to(x1, y1, 1)
        await cdp.mouse("mouseReleased", x1, y1, 0)
        held = time.time() - started
        print(f"released after {held:.1f}s, {steps} moves dispatched")
        # The page stamps its own moves with Date.now(); measuring the page
        # clock against this one once at the end puts all three timelines on
        # the same epoch (a same-machine run, so the offset is a few ms).
        page_now_ms = await cdp.eval("Date.now()")
        skew_ms = float(page_now_ms) - time.time() * 1000.0
        await asyncio.sleep(1.0)

        probe = await cdp.eval("window.__dragProbe")
        # Frame ages: the page records, per applied frame, when it had it and
        # how old the host's capture stamp already was. Both are page-clock, so
        # the same skew correction puts them on the probe's clock.
        ages = await cdp.eval(
            "window.__molinkFrameAges ? window.__molinkFrameAges.read() : null")
        picture_samples = []
        for sample in (ages or {}).get("samples") or []:
            try:
                picture_samples.append({"atMs": float(sample["atMs"]) - skew_ms,
                                        "ageMs": float(sample["ageMs"]) - skew_ms})
            except (KeyError, TypeError, ValueError):
                continue
        # Page stamps -> this process's clock; the host log is already on it.
        page_moves = [float(t) - skew_ms for t in probe.get("moves") or []]
        # Hold is measured page-clock against page-clock, so the skew does not
        # touch it; both sides are moved onto the probe clock only to be
        # printed next to the host numbers.
        raw_sends = [(float(t), int(n)) for t, n in (probe.get("sends") or [])]
        hold = client_hold(page_moves, [(t - skew_ms, n) for t, n in raw_sends])
        # The high-frequency pass on its own: same measure, restricted to its
        # window, because the 20 ms sweep never puts two moves in one frame.
        burst = None
        if burst_start is not None:
            burst = client_hold(
                [t for t in page_moves if t >= burst_start],
                [(t - skew_ms, n) for t, n in raw_sends if t - skew_ms >= burst_start])
            burst["seconds"] = burst_seconds
            burst["dispatched"] = burst_steps
            burst["rate"] = (burst["messages"] / burst_seconds
                             if burst_seconds > 0 else 0.0)
        lines = core.diag_log().read_text(errors="replace").splitlines()
        # Follow a WebSocket -> WebTransport upgrade that opened its own host
        # session after the id was first read at connect time.
        latest = latest_session_id(lines)
        if latest is not None and latest != session_id:
            print(f"host session {latest} (replaces {session_id} after the transport upgrade)")
            session_id = latest
        drag = parse_drag(lines, session_id)
        starts, ends, moves = drag["starts"], drag["ends"], drag["moves"]
        recvs, lags = drag["recvs"], drag["lags"]
        host_ms = [t * 1000.0 for t, _ in moves]

        problems: list[str] = []
        # Windows the probe could not put any move on offer for (Chrome held
        # the dispatch). Printed in the report, never counted as a host fault.
        skipped: list[dict] = []
        verdicts = all_gap_verdicts(starts, ends, moves, page_moves, dispatch_ms,
                                    hold["holds"], cadence_ms, recvs,
                                    dispatch_wait_ms)
        applied_host = host_queue(lags)
        # The page side's own turnaround, over every dispatch of the run. The
        # host line above says how long a move that arrived took to inject;
        # this says how often the page did not hand a move over at all.
        waits = page_wait(dispatch_wait_ms, dispatch_ms, cadence_ms)
        # The picture leg: how old the frames were when the page could show
        # them, limited to the drag itself so the connect-time keyframe does not
        # drag the median down.
        picture = picture_age(picture_samples, since_ms=started * 1000.0)
        worst_gap = verdicts[0]["seconds"] if verdicts else 0.0
        if len(starts) != 1:
            problems.append(f"host saw {len(starts)} drag starts, expected 1")
        if len(ends) != 1:
            problems.append(f"host saw {len(ends)} drag ends, expected 1")
        if len(moves) < max(10, steps // 4):
            problems.append(
                f"host saw only {len(moves)} moves for {steps} dispatched"
            )
        if drag["opens"] != 1 or drag["closes"] != 0:
            problems.append(
                f"session opened {drag['opens']}x / closed {drag['closes']}x during the run"
            )
        if starts and ends:
            if moves:
                first = next((v for v in verdicts
                              if abs(v["seconds"] - (moves[0][0] - starts[0][0])) < 1e-3),
                             None)
                first_gap = moves[0][0] - starts[0][0]
                if first_gap > args.max_gap_ms / 1000.0:
                    detail = f" ({first['side']}: {first['why']})" if first else ""
                    problems.append(
                        f"the first move arrived {first_gap * 1000:.0f}ms after the press{detail}"
                    )
                if worst_gap > args.max_gap_ms / 1000.0:
                    worst = verdicts[0]
                    if worst["side"] == "browser" and worst.get("stall_ms"):
                        # Nothing was on offer: Chrome held the dispatched
                        # move past its own frame for longer than the whole
                        # budget, so the host could not have applied it. The
                        # window says nothing about the drag path, but it is
                        # printed so a stall cannot hide in a green run.
                        skipped.append(worst)
                    else:
                        problems.append(
                            f"longest gap between host moves was "
                            f"{worst_gap * 1000:.0f}ms ({worst['side']}: {worst['why']})"
                        )
                jump = ((moves[0][1][0] - args.start_x) ** 2 +
                        (moves[0][1][1] - args.start_y) ** 2) ** 0.5
                if jump > 0.1:
                    problems.append(
                        "the first move jumped %.3f away from the press point" % jump
                    )
            end_point = ends[-1][1]
            if abs(end_point[0] - args.end_x) > 0.04 or abs(end_point[1] - args.end_y) > 0.04:
                problems.append(
                    "host drag ended at %.3f,%.3f, not at the release point"
                    % end_point
                )
        if probe:
            if probe["down"] != 1 or probe["up"] != 1:
                problems.append(
                    f"page pointerdown/up {probe['down']}/{probe['up']}, expected 1/1"
                )
            if probe["cancel"] != 0:
                problems.append(f"page cancelled the gesture {probe['cancel']}x")
        if burst:
            complaint = burst_verdict(burst["messages"], burst_seconds,
                                      budget_per_s=args.burst_rate_budget)
            if complaint:
                problems.append(complaint)
        # The page opens its session on the WebSocket and moves to
        # WebTransport once the welcome advertises it; wait for the upgrade to
        # settle before reading the carrier so the reported transport and the
        # measured input belong to the same session.
        await wait_for_carrier(core.logs)
        transport = session_transport(
            core.diag_log().read_text(errors="replace").splitlines())
        if args.require_webtransport and transport != "webtransport":
            problems.append(
                "the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"
            )

        # The high-frequency pass' applied rate, computed once: both the report
        # line and the JSON carry it.
        applied_per_s = None
        if burst:
            host_burst = [t for t, _ in moves if t * 1000.0 >= burst_start]
            applied_per_s = (len(host_burst) / burst_seconds
                             if burst_seconds else 0.0)
        summary_path = None
        if args.json:
            summary_path = write_summary(args.json, summary_json(
                verdict="fail" if problems else "pass",
                problems=problems,
                core=core.ready,
                run={"seconds": args.seconds, "interval_ms": args.interval_ms,
                     "moves": len(moves), "worst_gap_ms": worst_gap * 1000.0},
                page=probe or {},
                client=hold if hold["samples"] else None,
                host=applied_host if applied_host["samples"] else None,
                chrome=waits if waits["samples"] else None,
                picture=picture if picture["samples"] else None,
                gaps=verdicts, burst=burst, applied_per_s=applied_per_s,
                drag_start_ms=started * 1000.0, transport=transport))

        print()
        print("--- host timeline -------------------------------------------")
        if starts:
            print("  start  %s" % (starts[0][1],))
        if ends:
            print("  end    %s" % (ends[0][1],))
        print(f"  moves  {len(moves)}   worst gap {worst_gap * 1000:.0f}ms")
        # Which side lost the widest stretches: the page's own event count and
        # the probe's dispatch count decide it, so "client didn't send" and
        # "host didn't apply" stop being guesses.
        for line in gap_lines(verdicts):
            print(line)
        for window in skipped:
            print(f"  note   skipped {window['seconds'] * 1000:.0f}ms window: "
                  f"Chrome took {window['stall_ms']:.0f}ms to accept one "
                  f"dispatched move, so the host had nothing to apply")
        if moves:
            print("  first  %s   last %s" % (moves[0][1], moves[-1][1]))
        print(f"  press  {args.start_x:.3f},{args.start_y:.3f}"
              f"   release {args.end_x:.3f},{args.end_y:.3f}")
        print(f"  page   down={probe['down']} move={probe['move']} up={probe['up']} "
              f"cancel={probe['cancel']} lost={probe['lost']}")
        if hold["samples"]:
            print(f"  client {hold['page']} page moves -> {hold['messages']} input "
                  f"messages, hold median {hold['median_ms']:.0f}ms "
                  f"p95 {hold['p95_ms']:.0f}ms max {hold['max_ms']:.0f}ms, "
                  f"{hold['replaced']} replaced by coalescing")
        if applied_host["samples"]:
            print(f"  host   {applied_host['samples']} moves stamped, "
                  f"arrival->injection median {applied_host['median_ms']:.0f}ms "
                  f"p95 {applied_host['p95_ms']:.0f}ms max "
                  f"{applied_host['max_ms']:.0f}ms")
        else:
            print("  host   no arrival stamps in the log; the host that wrote "
                  "it predates the recv/lag fields")
        if waits["samples"]:
            for line in wait_lines(waits, started):
                print(line)
        for line in picture_lines(picture):
            print(line)
        if burst:
            per_message = burst["page"] / max(1, burst["messages"])
            print(f"  burst  {burst['dispatched']} dispatched at "
                  f"{args.burst_interval_ms:.0f}ms, page saw {burst['page']}, "
                  f"{burst['messages']} input messages ({burst['rate']:.0f}/s, "
                  f"{per_message:.1f} moves each, {burst['replaced']} replaced), "
                  f"hold median {burst['median_ms']:.0f}ms "
                  f"p95 {burst['p95_ms']:.0f}ms max {burst['max_ms']:.0f}ms; "
                  f"host applied {applied_per_s or 0.0:.0f}/s")
            if burst["replaced"] == 0:
                print("  note   the high-frequency pass never merged two moves "
                      "into one frame; the queue was not exercised")
        print(f"  transport {transport}")
        print(f"  log    {core.diag_log()}")
        if summary_path:
            print(f"  json   {summary_path}")
        print("-------------------------------------------------------------")
        if problems:
            print("\nDRAG PROBE: FAIL")
            for problem in problems:
                print("  - " + problem)
            return 1
        print("\nDRAG PROBE: PASS")
        return 0
    finally:
        if chrome_proc and chrome_proc.poll() is None:
            chrome_proc.terminate()
        core.stop()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default=str(REPO / "backend/build/molink-core"))
    parser.add_argument("--web-root", default=str(REPO / "frontend/dist"))
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--code", default=DEFAULT_CODE,
                        help="long-term code the probe host accepts")
    parser.add_argument("--lang", default=None,
                        help="force the Chrome UI language (e.g. en-US)")
    parser.add_argument("--seconds", type=float, default=30.0)
    parser.add_argument("--interval-ms", type=float, default=16.0)
    parser.add_argument("--burst-seconds", type=float, default=6.0,
                        help="length of the high-frequency pass that makes the "
                             "client's per-frame coalescing queue do work "
                             "(0 disables it)")
    parser.add_argument("--burst-interval-ms", type=float, default=4.0,
                        help="pacing of the high-frequency pass")
    parser.add_argument("--burst-rate-budget", type=float, default=90.0,
                        help="input messages per second the client may write "
                             "during the high-frequency pass; above this it is "
                             "not coalescing moves per frame")
    parser.add_argument("--max-gap-ms", type=float, default=500.0)
    parser.add_argument("--json", default=None,
                        help="write the whole report as one JSON object to "
                             "this path (also on failure), so two runs or two "
                             "builds can be diffed instead of compared by eye")
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session, i.e. the page stayed on the WebSocket "
                             "instead of exercising the WebTransport path")
    parser.add_argument("--start-x", type=float, default=0.06)
    parser.add_argument("--start-y", type=float, default=0.06)
    parser.add_argument("--end-x", type=float, default=0.94)
    parser.add_argument("--end-y", type=float, default=0.94)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=900)
    parser.add_argument("--self-test", action="store_true",
                        help="check the gap attribution on synthetic timelines "
                             "and exit (no host, no browser)")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not Path(args.web_root).is_dir():
        sys.exit(f"web root {args.web_root} is missing; build the frontend first")
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
