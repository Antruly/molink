#!/usr/bin/env python3
"""Open the moLink UI in a headless Chrome and screenshot a live session.

The browser is started and driven over the Chrome DevTools Protocol from this
script, so the page that is loaded, connected and captured is one target from
start to finish. (Screenshotting through a tab-switching harness loses the
target to about:blank; staying on one target avoids that.)

    python3 tools/session_shot.py --id 127.0.0.1:40701 --code 123456 \
        --out /tmp/session.png

`--id` takes the same target string the connect box accepts: a device ID
(9 characters, resolved through the ID directory configured in the core) or
`host[:port]`. The UI is forced to the simple layout and connections are
forced into tabs, so the session renders in the same page.

The script waits up to --wait seconds (default 90), polling every 2 s for a
`<canvas>` with a non-zero backing size. On success it writes the screenshot,
prints `canvas=<w>x<h>`, and exits 0. On failure it prints the first 200
characters of the page text plus `reason=not-connected` (the session never
opened: bad code, offline device, lookup failure) or
`reason=canvas-missing` (the session view is up but no frame produced a
canvas), and exits 2.

The local core's loopback-only /api/device is used to get the per-launch
client token the page needs; pass --client when the core is reached another
way.
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

try:
    from websockets.sync.client import connect as ws_connect
except ImportError:  # pragma: no cover - operator hint
    sys.exit("websockets is required: pip install websockets")

CHROME_CANDIDATES = (
    "google-chrome",
    "google-chrome-stable",
    "chromium",
    "chromium-browser",
)

# What counts as a delivered picture: the session canvas has been sized by a
# real frame. TileCanvas's canvas is labelled "Remote screen"; a never-drawn
# <canvas> keeps the HTML default 300x150, so that size does not count.
CHECK_JS = r"""
(() => {
  const all = [...document.querySelectorAll('canvas')];
  let best = null;
  for (const c of all) {
    const w = c.width || 0;
    const h = c.height || 0;
    const label = c.getAttribute('aria-label') || '';
    // A canvas that was never blitted keeps the HTML default 300x150; the
    // session canvas exists before the first frame, so size alone would let
    // the default pass as a delivered picture.
    const untouched = w === 300 && h === 150;
    if (w <= 0 || h <= 0 || untouched) continue;
    const candidate = { w, h, label };
    // Prefer the session canvas when the page has others (icons, overlays).
    if (!best || (label === 'Remote screen' && best.label !== 'Remote screen') ||
        (label === best.label && w * h > best.w * best.h) ||
        (best.label !== 'Remote screen' && label !== 'Remote screen' &&
         w * h > best.w * best.h)) {
      best = candidate;
    }
  }
  const screen = document.querySelector('canvas[aria-label="Remote screen"]');
  // The frame watermarks only exist once the session view has a frame; the
  // loading one exists while the connection is still opening, so it does not
  // count as "connected".
  const framed = document.querySelector(
    '[data-watermark="badges"], [data-watermark="stats"]') !== null;
  const error = document.querySelector('.text-danger, [role="alert"]');
  return {
    best,
    canvases: all.length,
    connected: framed || screen !== null,
    error: error ? (error.innerText || '').replace(/\s+/g, ' ').slice(0, 120) : '',
    text: (document.body.innerText || '').replace(/\s+/g, ' ').slice(0, 200),
  };
})()
"""

FILL_JS = r"""
(() => {
  // Scope to the connect form (the one with the primary action), so a stray
  // input elsewhere on the page cannot swallow the target.
  const primary = [...document.querySelectorAll('button.btn-primary')]
    .find((b) => /连接|发送连接请求|connect/i.test(b.textContent || ''));
  const form = primary ? primary.closest('form') : null;
  const inputs = [...(form || document).querySelectorAll('input')];
  const target =
    inputs.find((i) => /设备|device|IP/i.test(i.placeholder || '')) ||
    inputs.find((i) => i.type !== 'password' && i.type !== 'checkbox');
  const code =
    document.querySelector('#connect-code') ||
    inputs.find((i) => /验证码|code/i.test(i.placeholder || ''));
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set;
  const fill = (el, value) => {
    if (!el) return false;
    setter.call(el, value);
    el.dispatchEvent(new Event('input', { bubbles: true }));
    el.dispatchEvent(new Event('change', { bubbles: true }));
    return true;
  };
  const relay = (form || document).querySelector('input[type=checkbox]');
  if (RELAY && relay && !relay.checked) relay.click();
  return {
    relay: relay ? relay.checked : null,
    target: fill(target, TARGET),
    code: fill(code, CODE),
    inputs: inputs.length,
  };
})()
"""

CLICK_JS = r"""
(() => {
  const buttons = [...document.querySelectorAll('button')];
  const button =
    buttons.find((b) => b.classList.contains('btn-primary') && !b.disabled &&
      /连接|发送连接请求|connect/i.test(b.textContent || '')) || null;
  if (!button) return null;
  const r = button.getBoundingClientRect();
  return {
    x: r.x + r.width / 2,
    y: r.y + r.height / 2,
    label: (button.textContent || '').trim(),
    disabled: button.disabled,
  };
})()
"""


class Cdp:
    """Minimal CDP client: one request at a time, events skipped."""

    def __init__(self, ws):
        self.ws = ws
        self.next_id = 1

    def send(self, method: str, params: dict | None = None,
             timeout: float = 10.0) -> dict:
        request_id = self.next_id
        self.next_id += 1
        self.ws.send(json.dumps({"id": request_id, "method": method,
                                 "params": params or {}}))
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"CDP {method} timed out")
            message = json.loads(self.ws.recv(timeout=remaining))
            if message.get("id") != request_id:
                continue  # an event; nothing in this script waits on them
            if "error" in message:
                raise RuntimeError(f"CDP {method}: {message['error']}")
            return message.get("result", {})

    def eval(self, expression: str, timeout: float = 10.0):
        result = self.send(
            "Runtime.evaluate",
            {"expression": expression, "returnByValue": True,
             "awaitPromise": True},
            timeout,
        )
        if "exceptionDetails" in result:
            detail = result["exceptionDetails"]
            raise RuntimeError(f"JS error: {detail.get('text', detail)}")
        return result.get("result", {}).get("value")


def http_json(url: str, timeout: float = 5.0) -> dict:
    with urllib.request.urlopen(url, timeout=timeout) as reply:
        return json.loads(reply.read())


def find_chrome(explicit: str | None) -> str:
    if explicit:
        return explicit
    for name in CHROME_CANDIDATES:
        found = shutil.which(name)
        if found:
            return found
    raise RuntimeError("no chrome/chromium found; pass --chrome")


def ui_url(base: str, client_token: str) -> str:
    from urllib.parse import parse_qsl, urlencode, urlsplit, urlunsplit

    parts = urlsplit(base)
    query = dict(parse_qsl(parts.query))
    # `ui=simple` keeps the connect card on one screen; `advanced` needs a
    # mode switch first and adds fields the shot does not need.
    query.setdefault("ui", "simple")
    if client_token:
        query.setdefault("client", client_token)
    return urlunsplit((parts.scheme, parts.netloc, parts.path or "/",
                       urlencode(query), parts.fragment))


def wait_for_target(debug_port: int, timeout: float = 20.0) -> str:
    deadline = time.monotonic() + timeout
    last = ""
    while time.monotonic() < deadline:
        try:
            pages = http_json(f"http://127.0.0.1:{debug_port}/json/list")
            for page in pages:
                if page.get("type") == "page" and page.get("webSocketDebuggerUrl"):
                    return page["webSocketDebuggerUrl"]
        except (urllib.error.URLError, OSError, json.JSONDecodeError) as exc:
            last = str(exc)
        time.sleep(0.15)
    raise RuntimeError(f"chrome target did not appear: {last}")


def wait_for_page(cdp: Cdp, expression: str, what: str,
                  timeout: float = 20.0) -> None:
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            last = cdp.eval(expression)
            if last:
                return
        except (TimeoutError, RuntimeError) as exc:
            last = exc
        time.sleep(0.2)
    raise RuntimeError(f"timed out waiting for {what}: {last}")


def take_shot(cdp: Cdp, out: Path) -> None:
    data = cdp.send("Page.captureScreenshot", {"format": "png"})
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(base64.b64decode(data["data"]))


def click(cdp: Cdp, point: dict) -> None:
    for kind, buttons in (("mousePressed", 1), ("mouseReleased", 0)):
        cdp.send("Input.dispatchMouseEvent", {
            "type": kind,
            "x": point["x"],
            "y": point["y"],
            "button": "left",
            "buttons": buttons,
            "clickCount": 1,
        })


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Screenshot a live moLink session from headless Chrome.",
        epilog="Exit 0 when a canvas with a positive size was captured; "
               "exit 2 otherwise, with reason=not-connected or "
               "reason=canvas-missing.",
    )
    parser.add_argument("--id", required=True,
                        help="target as typed in the UI: device ID or "
                             "host[:port]")
    parser.add_argument("--code", default="",
                        help="verification code; empty sends an access request")
    parser.add_argument("--out", default="/tmp/session.png",
                        help="screenshot path (default /tmp/session.png)")
    parser.add_argument("--url", default="http://127.0.0.1:40701",
                        help="core UI base URL (default http://127.0.0.1:40701)")
    parser.add_argument("--client", default="",
                        help="per-launch client token; fetched from the "
                             "loopback /api/device when omitted")
    parser.add_argument("--wait", type=float, default=90.0,
                        help="seconds to wait after clicking connect "
                             "(default 90)")
    parser.add_argument("--chrome", default=None,
                        help="chrome binary (auto-detected by default)")
    parser.add_argument("--page-wait", type=float, default=30.0,
                        help="seconds to wait for the UI to render "
                             "(default 30)")
    parser.add_argument("--relay", action="store_true",
                        help="tick the force-relay checkbox before connecting")
    args = parser.parse_args()

    out = Path(args.out)
    client_token = args.client
    if not client_token:
        try:
            device = http_json(args.url.rstrip("/") + "/api/device")
            client_token = str(device.get("client_token") or "")
        except (urllib.error.URLError, OSError, ValueError):
            client_token = ""  # remote page: not needed there

    try:
        chrome = find_chrome(args.chrome)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        print("reason=browser-error")
        return 2

    profile = tempfile.mkdtemp(prefix="molink-shot-")
    chrome_proc = None
    ws = None
    try:
        chrome_proc = subprocess.Popen(
            [
                chrome,
                "--headless=new",
                "--disable-gpu",
                "--no-sandbox",
                "--disable-dev-shm-usage",
                "--no-first-run",
                "--no-default-browser-check",
                "--remote-debugging-port=0",
                "--remote-allow-origins=*",
                "--window-size=1280,900",
                f"--user-data-dir={profile}",
                "about:blank",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
        port_file = Path(profile) / "DevToolsActivePort"
        deadline = time.monotonic() + 20.0
        debug_port = 0
        while time.monotonic() < deadline:
            if port_file.exists():
                try:
                    debug_port = int(port_file.read_text().splitlines()[0])
                    break
                except (ValueError, IndexError):
                    pass
            time.sleep(0.1)
        if not debug_port:
            raise RuntimeError("chrome did not expose a DevTools port")

        ws_url = wait_for_target(debug_port)
        ws = ws_connect(ws_url, open_timeout=10, legacy=True)
        cdp = Cdp(ws)
        cdp.send("Page.enable")
        cdp.send("Runtime.enable")
        # The UI default sends the first connection to a separate window,
        # which would put the canvas outside the target being watched. Pin
        # connections to tabs before any app script runs: the same-page tab
        # keeps the session in the target this script drives.
        cdp.send("Page.addScriptToEvaluateOnNewDocument", {
            "source": "try { localStorage.setItem("
                      "'molink.newConnectionMode', 'tab'); } catch (e) {}",
        })
        # Chrome starts on about:blank (localStorage is not reachable there),
        # so navigate only after the pre-load script is registered.
        cdp.send("Page.navigate", {"url": ui_url(args.url, client_token)})
        try:
            wait_for_page(
                cdp,
                "document.querySelectorAll('input').length > 0 && "
                "document.body.innerText.length > 0",
                "the UI to render",
                timeout=args.page_wait,
            )
        except RuntimeError as exc:
            print(f"error: {exc}", file=sys.stderr)
            print("reason=not-connected")
            try:
                print("page: " + ((cdp.eval(CHECK_JS) or {}).get("text", "")))
            except (RuntimeError, TimeoutError):
                pass
            return 2
        # A local page behind the shell gate shows the login card instead.
        if cdp.eval("document.querySelector('#auth-code') !== null"):
            state = cdp.eval(CHECK_JS) or {}
            print("error: the page is on the login screen (client token "
                  "missing or rejected)", file=sys.stderr)
            print("reason=not-connected")
            print("page: " + state.get("text", ""))
            return 2

        filled = cdp.eval(
            FILL_JS.replace("TARGET", json.dumps(args.id))
                   .replace("CODE", json.dumps(args.code))
                   .replace("RELAY", "true" if args.relay else "false"))
        if not (filled and filled.get("target") and filled.get("code")):
            print(f"error: connect fields not found: {filled}", file=sys.stderr)
            print("reason=not-connected")
            state = cdp.eval(CHECK_JS)
            print("page: " + (state or {}).get("text", ""))
            return 2

        point = cdp.eval(CLICK_JS)
        if not point:
            print("error: connect button not found", file=sys.stderr)
            print("reason=not-connected")
            state = cdp.eval(CHECK_JS)
            print("page: " + (state or {}).get("text", ""))
            return 2
        click(cdp, point)
        print(f"clicked={point.get('label', '')}", file=sys.stderr, flush=True)

        deadline = time.monotonic() + args.wait
        state = None
        ticks = 0
        while time.monotonic() < deadline:
            state = cdp.eval(CHECK_JS) or {}
            best = state.get("best")
            if best:
                take_shot(cdp, out)
                print(f"canvas={best['w']}x{best['h']}")
                print(f"out={out}")
                print(f"label={best.get('label', '')} "
                      f"canvases={state.get('canvases', 0)}")
                return 0
            # Progress on stderr so a silent 90 s wait is distinguishable
            # from a hung browser; stdout stays the machine-readable result.
            if ticks % 5 == 0:
                print(f"waiting: canvases={state.get('canvases', 0)} "
                      f"connected={bool(state.get('connected'))} "
                      f"elapsed={ticks * 2}s", file=sys.stderr, flush=True)
            ticks += 1
            time.sleep(2.0)

        state = cdp.eval(CHECK_JS) or {}
        # Both failures exit 2; the reason tells them apart: the session view
        # exists but no frame arrived, or the connection never opened at all.
        reason = "canvas-missing" if state.get("connected") else "not-connected"
        print(f"reason={reason}")
        if state.get("error"):
            print(f"error_text={state['error']}")
        print("page: " + state.get("text", ""))
        return 2
    except (RuntimeError, OSError, TimeoutError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        print("reason=browser-error")
        return 2
    finally:
        if ws is not None:
            try:
                ws.close()
            except Exception:
                pass
        if chrome_proc is not None and chrome_proc.poll() is None:
            try:
                os.killpg(os.getpgid(chrome_proc.pid), signal.SIGTERM)
                chrome_proc.wait(timeout=5)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(os.getpgid(chrome_proc.pid), signal.SIGKILL)
                except ProcessLookupError:
                    pass
        shutil.rmtree(profile, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
