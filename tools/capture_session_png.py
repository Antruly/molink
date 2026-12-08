#!/usr/bin/env python3
"""Capture the remote-screen canvas of a moLink session as a PNG.

Drives a real Chrome over CDP (Playwright is not required): open the core's
web UI, fill the connect form, wait for the session canvas, and save a
screenshot. The Chrome page target is always re-checked before the shot, so a
capture never lands on `about:blank` or on a second popup window by accident.

Requirements: Chrome/Chromium, Python `websockets`, and a running core.

Examples:
  python3 tools/capture_session_png.py --id 127.0.0.1:40701 --code 123456
  python3 tools/capture_session_png.py --id ABC-DEF-GHJ --code 123456

Exit codes: 0 on a saved PNG, 2 when no canvas appears within --timeout.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import inspect
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

try:
    import websockets
except ImportError:  # pragma: no cover - environment dependent
    sys.exit("capture_session_png needs the 'websockets' package "
             "(pip install websockets)")


CONNECT_JS = r"""
(({ target, code }) => {
  // Prefer the simple home's connect form (one address/ID box + code field).
  // Fall back to the full home view, whose form has a password field too.
  const forms = [...document.querySelectorAll('form')]
  const form = forms.find((f) => f.querySelector('input[type=password]'))
  if (!form) return null
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set
  const inputs = [...form.querySelectorAll('input')]
  const address = inputs.find((i) =>
    i.type === 'text' && i.id !== 'connect-code')
    || inputs.find((i) => i.type === 'text' && i.maxLength !== 6)
  if (!address) return null
  setter.call(address, target)
  address.dispatchEvent(new Event('input', { bubbles: true }))
  const codeInput = form.querySelector('input[type=password]')
    || inputs.find((i) => i.id === 'connect-code')
  if (!codeInput) return null
  setter.call(codeInput, code)
  codeInput.dispatchEvent(new Event('input', { bubbles: true }))
  // The primary button sends the request when the code is blank and connects
  // directly when it is filled; both end in the session view.
  const button = form.querySelector('button.btn-primary')
    || form.querySelector('button[type=submit]')
  if (!button) return null
  // React flushes the input event synchronously, but confirm the button is
  // enabled after the re-render before clicking; otherwise the click is lost
  // and the next poll retries.
  if (button.disabled) return null
  button.click()
  return { clicked: (button.innerText || button.type || '').trim() }
})($ARG)
"""

CANVAS_JS = r"""
(() => {
  const canvas = [...document.querySelectorAll('canvas')].find((c) =>
    c.getAttribute('aria-label') === 'Remote screen')
    || document.querySelector('canvas');
  if (!canvas || canvas.width === 0 || canvas.height === 0) return null;
  // A freshly mounted canvas is black until the first frame is blitted; sample
  // it so a retry loop does not save an empty surface as evidence.
  let painted = false;
  try {
    const context = canvas.getContext('2d');
    if (context) {
      const { data } = context.getImageData(0, 0, canvas.width,
                                           canvas.height);
      for (let i = 0; i < data.length; i += 4) {
        if (data[i] || data[i + 1] || data[i + 2]) { painted = true; break }
      }
    }
  } catch (e) {
    painted = true;
  }
  return { w: canvas.width, h: canvas.height, url: location.href,
           painted };
})()
"""


class Cdp:
    def __init__(self, url: str) -> None:
        self.url = url
        self.ws = None
        self.next_id = 1
        self.pending: dict[int, asyncio.Future] = {}

    async def open(self) -> None:
        self.ws = await websockets.connect(self.url, max_size=64 * 1024 * 1024)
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
        return await asyncio.wait_for(future, timeout=60)

    async def eval(self, expression: str, argument: dict | None = None):
        params: dict = {
            "expression": expression,
            "returnByValue": True,
            "awaitPromise": True,
        }
        if argument is not None:
            params["expression"] = expression.replace(
                "$ARG", json.dumps(argument))
        result = await self.send("Runtime.evaluate", params)
        return result.get("result", {}).get("value")

    async def close(self) -> None:
        if self.ws is not None:
            await self.ws.close()


async def wait_for(check, what: str, timeout: float,
                   interval: float = 0.2):
    """Poll @p check until truthy; exceptions count as 'not ready yet'."""
    deadline = time.time() + timeout
    last_error: Exception | None = None
    while time.time() < deadline:
        try:
            value = check()
            if inspect.isawaitable(value):
                value = await value
        except Exception as exc:  # noqa: BLE001 - retryable while loading
            value = None
            last_error = exc
        if value:
            return value
        await asyncio.sleep(interval)
    detail = f" (last error: {last_error})" if last_error else ""
    raise RuntimeError(f"timed out waiting for {what}{detail}")


def find_chrome(explicit: str | None) -> str:
    if explicit:
        return explicit
    for name in ("google-chrome", "google-chrome-stable", "chromium",
                 "chromium-browser", "chrome"):
        found = shutil.which(name)
        if found:
            return found
    for path in ("/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
                 "/Applications/Chromium.app/Contents/MacOS/Chromium"):
        if Path(path).exists():
            return path
    sys.exit("no Chrome/Chromium found; pass --chrome")


def list_pages(port: int) -> list[dict]:
    try:
        with urllib.request.urlopen(
                f"http://127.0.0.1:{port}/json/list", timeout=3) as response:
            targets = json.load(response)
    except Exception:
        return []
    return [t for t in targets
            if t.get("type") == "page" and t.get("webSocketDebuggerUrl")]


async def switch_to_session_target(cdp: Cdp, port: int) -> Cdp | None:
    """Follow a session popup if Chrome opened one anyway."""
    for target in list_pages(port):
        url = target.get("url") or ""
        if target["webSocketDebuggerUrl"] == cdp.url:
            continue
        if "sessions=1" in url or "session=" in url:
            new = Cdp(target["webSocketDebuggerUrl"])
            await new.open()
            await new.send("Runtime.enable")
            await new.send("Page.enable")
            return new
    return None


async def run(args: argparse.Namespace) -> int:
    chrome_bin = find_chrome(args.chrome)
    workdir = Path(tempfile.mkdtemp(prefix="molink-capture-"))
    profile = workdir / "chrome-profile"
    chrome = None
    cdp = None
    try:
        chrome = subprocess.Popen(
            [
                chrome_bin,
                "--headless=new",
                "--disable-gpu",
                "--no-sandbox",
                "--disable-dev-shm-usage",
                "--hide-scrollbars",
                "--window-size=1280,820",
                "--remote-debugging-port=0",
                f"--user-data-dir={profile}",
                "about:blank",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=dict(os.environ),
        )
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            return int(port_file.read_text().splitlines()[0])

        port = await wait_for(devtools_port, "Chrome DevTools port", 20)

        async def connect_page() -> Cdp:
            def target():
                pages = list_pages(port)
                return pages[0] if pages else None
            found = await wait_for(target, "a page target", 20)
            opened = Cdp(found["webSocketDebuggerUrl"])
            await opened.open()
            await opened.send("Runtime.enable")
            await opened.send("Page.enable")
            return opened

        cdp = await connect_page()
        await cdp.send("Page.navigate", {"url": args.url})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "page load", 30)

        # Fill the form once React has rendered it.
        async def fill():
            return await cdp.eval(CONNECT_JS, {"target": args.id,
                                               "code": args.code})

        try:
            result = await wait_for(fill, "connect form", 30)
        except RuntimeError:
            print("connect form not found", file=sys.stderr)
            print("page text: " + str(await cdp.eval(
                "document.body.innerText.slice(0, 200)")))
            return 2
        print(f"clicked: {result.get('clicked')}", flush=True)

        # Poll for the remote-screen canvas. The URL may stay on the same SPA
        # route, so the canvas is the real signal; follow a popup if Chrome
        # still opened the session in its own window.
        deadline = time.time() + args.timeout
        canvas = None
        painted = False
        while time.time() < deadline:
            found = await cdp.eval(CANVAS_JS)
            if found:
                canvas = found
                if found.get("painted"):
                    painted = True
                    # One frame is not a picture yet: let the stream paint a
                    # couple more frames so the stored PNG is representative.
                    await asyncio.sleep(1.0)
                    canvas = await cdp.eval(CANVAS_JS) or canvas
                    break
            extra = await switch_to_session_target(cdp, port)
            if extra is not None:
                await cdp.close()
                cdp = extra
                print("following session window target")
                continue
            await asyncio.sleep(0.25 if not canvas else 0.5)

        if not canvas:
            text = await cdp.eval(
                "document.body ? document.body.innerText.slice(0, 200) : ''")
            print("canvas not found: no remote screen appeared", file=sys.stderr)
            print("page text: " + str(text))
            await cdp.close()
            return 2
        if not painted:
            print("warning: the canvas stayed blank; saving what is on screen",
                  file=sys.stderr)

        # Make sure the target that owns the canvas is the one we screenshot;
        # a popup swap can race the last poll.
        current_url = await cdp.eval("location.href")
        if not current_url or "about:blank" in str(current_url):
            print("screenshot target moved to about:blank", file=sys.stderr)
            return 2

        shot = await cdp.send("Page.captureScreenshot",
                              {"format": "png", "fromSurface": True})
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_bytes(base64.b64decode(shot["data"]))
        print(f"canvas={canvas['w']}x{canvas['h']} url={canvas['url']}",
              flush=True)
        print(f"saved {out} ({out.stat().st_size} bytes)", flush=True)
        await cdp.close()
        return 0
    finally:
        if cdp is not None:
            try:
                await cdp.close()
            except Exception:
                pass
        if chrome is not None and chrome.poll() is None:
            chrome.terminate()
            try:
                chrome.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome.kill()
        shutil.rmtree(workdir, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Screenshot a live moLink session as a PNG.",
        epilog="Example: python3 tools/capture_session_png.py "
               "--id 127.0.0.1:40701 --code 123456")
    parser.add_argument("--id", required=True,
                        help="device ID (ABC-DEF-GHJ) or address host:port")
    parser.add_argument("--code", required=True,
                        help="verification code shown on the host")
    parser.add_argument("--out", default="/tmp/session.png",
                        help="output PNG path (default: /tmp/session.png)")
    parser.add_argument("--url", default="http://127.0.0.1:40701/",
                        help="core web UI URL (default: http://127.0.0.1:40701/)")
    parser.add_argument("--timeout", type=float, default=60.0,
                        help="seconds to wait for the canvas (default: 60)")
    parser.add_argument("--chrome", default=None,
                        help="path to Chrome/Chromium (auto-detected by default)")
    args = parser.parse_args()
    try:
        return asyncio.run(run(args))
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
