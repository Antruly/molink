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

That is the regression the owner could not reproduce by hand: a drag that
silently ends, or a picture that freezes because the client stopped sending
moves while the button was still down.

Requirements: the host must be able to inject pointer events. On a headless
Linux runner that means `xvfb-run -a python3 tools/drag_probe.py ...`.

Usage:
  python3 tools/drag_probe.py --core backend/build/molink-core \
      --web-root frontend/dist --seconds 30
  python3 tools/drag_probe.py --core ... --chrome /path/to/chrome
"""

from __future__ import annotations

import argparse
import asyncio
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


def write_settings(directory: Path, code: str) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "settings").write_text(
        "\n".join(
            [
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
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(self, binary: str, web_root: str, workdir: Path,
                 code: str = DEFAULT_CODE) -> None:
        self.binary = binary
        self.web_root = web_root
        self.workdir = workdir
        self.code = code
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.lines: queue.Queue[str] = queue.Queue()
        # Last lines seen from the core, so a failed start can say why instead
        # of only "never printed its ready line".
        self.recent: deque[str] = deque(maxlen=40)
        self.config = workdir / "config"
        self.logs = workdir / "logs"

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config, self.code)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
                "MOLINK_DIAG_DEBUG": "1",
            }
        )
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
            "--print-ready",
        ]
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
        if not self.ready.get("input"):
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
        except Exception:
            pass

    async def send(self, method: str, params: dict | None = None) -> dict:
        assert self.ws is not None
        message_id = self.next_id
        self.next_id += 1
        future = asyncio.get_running_loop().create_future()
        self.pending[message_id] = future
        await self.ws.send(json.dumps({"id": message_id, "method": method,
                                       "params": params or {}}))
        return await asyncio.wait_for(future, timeout=30)

    async def eval(self, expression: str):
        result = await self.send(
            "Runtime.evaluate",
            {"expression": expression, "returnByValue": True, "awaitPromise": True},
        )
        return result.get("result", {}).get("value")

    async def mouse(self, kind: str, x: float, y: float, buttons: int = 0) -> None:
        # The `button` field names the button that changed state (left on
        # press and release); `buttons` is the mask still held. Sending
        # button:"none" on the release makes Chrome emit no pointerup at all.
        await self.send(
            "Input.dispatchMouseEvent",
            {
                "type": kind,
                "x": x,
                "y": y,
                "button": "left" if kind in ("mousePressed", "mouseReleased") else "none",
                "buttons": buttons,
                "clickCount": 1 if kind in ("mousePressed", "mouseReleased") else 0,
            },
        )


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
                         ends: [], started: performance.now() }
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
    """Extracts the drag timeline the host recorded for one session."""
    starts, ends, moves = [], [], []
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
    return {"starts": starts, "ends": ends, "moves": moves,
            "opens": opens, "closes": closes}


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
            for line in reversed(lines):
                found = re.search(r"session.open .*session_id=([A-Z0-9-]+)", line)
                if found:
                    session_id = found.group(1)
                    break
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
        await cdp.mouse("mouseMoved", x0, y0, 0)
        await cdp.mouse("mousePressed", x0, y0, 1)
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
            await cdp.mouse("mouseMoved", x, y, 1)
            steps += 1
            await asyncio.sleep(args.interval_ms / 1000.0)
        await cdp.mouse("mouseMoved", x1, y1, 1)
        await cdp.mouse("mouseReleased", x1, y1, 0)
        held = time.time() - started
        print(f"released after {held:.1f}s, {steps} moves dispatched")
        await asyncio.sleep(1.0)

        probe = await cdp.eval("window.__dragProbe")
        lines = core.diag_log().read_text(errors="replace").splitlines()
        drag = parse_drag(lines, session_id)
        starts, ends, moves = drag["starts"], drag["ends"], drag["moves"]

        problems: list[str] = []
        worst_gap = 0.0
        if len(moves) > 1:
            worst_gap = max(b[0] - a[0] for a, b in zip(moves, moves[1:]))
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
            gaps = [b[0] - a[0] for a, b in zip(moves, moves[1:])]
            first_gap = moves[0][0] - starts[0][0] if moves else 0.0
            if first_gap > args.max_gap_ms / 1000.0:
                problems.append(
                    f"the first move arrived {first_gap * 1000:.0f}ms after the press"
                )
            if gaps:
                worst = max(gaps)
                if worst > args.max_gap_ms / 1000.0:
                    problems.append(
                        f"longest gap between host moves was {worst * 1000:.0f}ms"
                    )
            if moves:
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

        print()
        print("--- host timeline -------------------------------------------")
        if starts:
            print("  start  %s" % (starts[0][1],))
        if ends:
            print("  end    %s" % (ends[0][1],))
        print(f"  moves  {len(moves)}   worst gap {worst_gap * 1000:.0f}ms")
        if moves:
            print("  first  %s   last %s" % (moves[0][1], moves[-1][1]))
        print(f"  press  {args.start_x:.3f},{args.start_y:.3f}"
              f"   release {args.end_x:.3f},{args.end_y:.3f}")
        print(f"  page   down={probe['down']} move={probe['move']} up={probe['up']} "
              f"cancel={probe['cancel']} lost={probe['lost']}")
        print(f"  log    {core.diag_log()}")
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


def main() -> None:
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
    parser.add_argument("--max-gap-ms", type=float, default=500.0)
    parser.add_argument("--start-x", type=float, default=0.06)
    parser.add_argument("--start-y", type=float, default=0.06)
    parser.add_argument("--end-x", type=float, default=0.94)
    parser.add_argument("--end-y", type=float, default=0.94)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=900)
    args = parser.parse_args()
    if not Path(args.web_root).is_dir():
        sys.exit(f"web root {args.web_root} is missing; build the frontend first")
    raise SystemExit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
