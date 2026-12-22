#!/usr/bin/env python3
"""End-to-end proof of the viewer's waiting / watermark / disconnect cleanup.

Starts a real core with the synthetic capture source and an encoder stall
(`MOLINK_SYNTHETIC_STALL_*`), opens the real web UI in headless Chrome, and
checks that a quiet host is not treated as a broken connection:

  * while the host stops producing pictures for 15 s the page keeps the last
    picture on its canvas, stays in `live`/`waiting`, shows no error banner and
    opens no new socket (no reconnect loop);
  * 3 s after the last real frame there is no slow-frame watermark;
  * 6 s after the last real frame the exact copy
    `对方采样性能过低，建议降低画质或帧率` appears;
  * when frames resume the watermark disappears immediately;
  * killing the host transport turns the page to `disconnected` with reason
    `closed` and the reason label `传输关闭`;
  * clicking `停止重连` returns to the home page, and the page diagnostic ring
    records `viewer.cleanup` with `decoder=released`, `pendingTimers=0` and
    `state=idle`.

Usage:
  python3 tools/client_wait_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/client_wait_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets  # noqa: F401 - drag_probe imports it too
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("client_wait_probe needs the 'websockets' package")

from drag_probe import Cdp, Core, find_chrome, wait_for  # noqa: E402

NO_CODE = "clientwaitprobe0c0ffee5a5a5"
WATERMARK = "对方采样性能过低，建议降低画质或帧率"
STALL_MS = 15000
STALL_AFTER_MS = 15000

CONNECT_JS = r"""
(() => {
  if (window.__pageProbeConnectLabel) return 'connecting:' + window.__pageProbeConnectLabel
  const form = [...document.querySelectorAll('form')]
    .find((f) => f.querySelector('input[type=password]'))
  if (!form) return 'no-connect-form'
  const input = [...form.querySelectorAll('input')]
    .find((i) => i.type === 'text')
  if (!input) return 'no-address-field'
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set
  setter.call(input, %s)
  input.dispatchEvent(new Event('input', { bubbles: true }))
  const code = form.querySelector('input[type=password]')
  if (code) {
    setter.call(code, %s)
    code.dispatchEvent(new Event('input', { bubbles: true }))
  }
  const button = form.querySelector('button.btn-primary')
    || form.querySelector('button[type=submit]')
  if (!button) return 'no-connect-button'
  window.__pageProbeConnectLabel = (button.innerText || '').trim() || button.type
  button.click()
  return 'connecting:' + window.__pageProbeConnectLabel
})()
"""

STATE_JS = r"""
(() => {
  const root = document.querySelector('[data-viewer-phase]')
  const probe = window.__molinkFrameAges
  let ages = null
  try { ages = probe ? probe.read() : null } catch (e) { ages = null }
  const samples = (ages && ages.samples) || []
  const last = samples.length ? samples[samples.length - 1] : null
  const canvas = document.querySelector('canvas')
  let canvasImage = null
  try {
    canvasImage = canvas ? canvas.toDataURL() : null
  } catch (e) {
    canvasImage = 'error:' + String(e)
  }
  let diag = []
  try { diag = JSON.parse(localStorage.getItem('molink.diag.v1') || '[]') }
  catch (e) { diag = [] }
  const watermark = document.querySelector('[data-slow-frame-watermark]')
  const reason = document.querySelector('[data-disconnect-reason]')
  const homeReady = document.querySelector('button[aria-label="偏好设置"]') !== null
  return {
    now: Date.now(),
    phase: root ? root.getAttribute('data-viewer-phase') : null,
    activity: root ? root.getAttribute('data-viewer-activity') : null,
    frames: samples.length,
    lastFrameAt: last ? last.atMs : 0,
    canvas: canvasImage,
    watermark: watermark ? (watermark.textContent || '').trim() : null,
    waitingHint: document.querySelector('[data-viewer-waiting]') !== null,
    disconnectReason: reason ? reason.getAttribute('data-disconnect-reason') : null,
    disconnectText: reason ? (reason.textContent || '').trim() : '',
    errorBanner: [...document.querySelectorAll('div')].some((node) => {
      const cls = typeof node.className === 'string' ? node.className : ''
      return cls.includes('bg-danger/10') && cls.includes('text-danger') &&
        (node.textContent || '').trim().length > 0
    }),
    wsOpens: diag.filter((e) => e.ev === 'ws.open').length,
    viewerStates: diag.filter((e) => e.ev === 'viewer.state').map((e) => e.msg || ''),
    cleanups: diag.filter((e) => e.ev === 'viewer.cleanup').map((e) => ({
      msg: e.msg || '', data: e.data || {},
    })),
    homeReady,
  }
})()
"""

CLICK_STOP_JS = r"""
(() => {
  const overlay = document.querySelector('[data-disconnect-reason]')
  if (!overlay) return 'no-overlay'
  const buttons = [...overlay.querySelectorAll('button')]
  const button = buttons.find((b) => (b.textContent || '').includes('停止重连'))
    || buttons.find((b) => (b.textContent || '').includes('停止'))
  if (!button) return 'no-stop-button'
  button.click()
  return 'clicked'
})()
"""


def http_json(port: int, path: str, token: str = "", timeout: float = 5.0):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_for_host(port: int, timeout: float) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            http_json(port, "/healthz", timeout=1.0)
            return True
        except Exception:
            time.sleep(0.1)
    return False


def check_watermark_timing(elapsed_ms: int, present: bool) -> str | None:
    """Pure timing rule mirrored from viewer-state.ts (for --self-test)."""
    should = elapsed_ms >= 5000
    if present != should:
        return f"watermark={present} at {elapsed_ms}ms, expected {should}"
    return None


def selftest() -> int:
    failures = 0
    cases = [
        (0, False), (2999, False), (3000, False), (4999, False),
        (5000, True), (6000, True), (12000, True),
    ]
    for elapsed_ms, present in cases:
        problem = check_watermark_timing(elapsed_ms, present)
        if problem:
            failures += 1
            print(f"  FAIL: {problem}")
        else:
            print(f"  ok: watermark present={present} at {elapsed_ms}ms")
    if failures:
        print(f"client wait probe self-test: FAIL ({failures})")
        return 1
    print("client wait probe self-test: PASS")
    return 0


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-client-wait-"))
    print(f"workdir: {workdir}", flush=True)
    host = Core(
        args.core,
        str(Path(args.web_root).resolve()),
        workdir,
        code=NO_CODE,
        extra_args=[
            "--no-capture",
            "--no-input",
            "--no-clipboard",
            "--capture-fps",
            "15",
        ],
        extra_settings={"video_mode": "auto", "stream_codec": "auto"},
        extra_env={
            "MOLINK_SYNTHETIC_STALL_MS": str(STALL_MS),
            "MOLINK_SYNTHETIC_STALL_AFTER_MS": str(STALL_AFTER_MS),
        },
    )
    failures: list[str] = []

    def check(condition: bool, title: str) -> bool:
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures.append(title)
            print(f"FAIL: {title}", file=sys.stderr, flush=True)
        return condition

    chrome_proc = None
    try:
        host.start(require_input=False)
        if not wait_for_host(host.port, time.time() + 30):
            print("FAIL: host did not answer /healthz", file=sys.stderr)
            return 1
        device = http_json(host.port, "/api/device")
        api_token = device.get("token", "")

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
        chrome_proc = subprocess.Popen(
            [
                chrome,
                "--headless=new",
                "--disable-gpu",
                "--no-sandbox",
                "--disable-dev-shm-usage",
                f"--window-size={args.width},{args.height}",
                "--remote-debugging-port=0",
                f"--user-data-dir={profile}",
                "--lang=zh-CN",
                "about:blank",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            try:
                return int(port_file.read_text().splitlines()[0])
            except (ValueError, IndexError):
                return None

        devtools = await wait_for(devtools_port, "Chrome DevTools port")
        deadline = time.time() + 15
        target = None
        while time.time() < deadline and target is None:
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{devtools}/json/list", timeout=3
                ) as response:
                    targets = json.load(response)
                target = next(
                    (t for t in targets
                     if t.get("type") == "page"
                     and t.get("webSocketDebuggerUrl")),
                    None,
                )
            except Exception:
                target = None
            if target is None:
                await asyncio.sleep(0.2)
        if target is None:
            print("FAIL: no page target", file=sys.stderr)
            return 1
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        await cdp.send("Page.navigate", {"url": host.ready["ui_url"]})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "page load",
            timeout=45,
        )
        await cdp.eval(
            "(() => { try { localStorage.setItem('molink.lang', 'zh-CN'); }"
            " catch (e) {} })()"
        )
        await cdp.send("Page.reload", {})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "reloaded page", timeout=45,
        )
        address = f"127.0.0.1:{host.port}"

        async def connect_step():
            value = await cdp.eval(
                CONNECT_JS % (json.dumps(address), json.dumps(NO_CODE))
            )
            if isinstance(value, str) and value.startswith("connecting:"):
                return value
            return None

        await wait_for(connect_step, "connect form", timeout=45)
        await wait_for(
            lambda: cdp.eval("document.querySelector('canvas') !== null"),
            "session canvas", timeout=45,
        )

        async def state():
            value = await cdp.eval(STATE_JS)
            return value if isinstance(value, dict) else {}

        # Wait until real pictures are flowing.
        deadline = time.time() + 45
        initial = {}
        while time.time() < deadline:
            initial = await state()
            if initial.get("frames", 0) >= 5 and initial.get("phase") == "live":
                break
            await asyncio.sleep(0.15)
        check(initial.get("phase") == "live", "the page is live before the pause")
        check(initial.get("frames", 0) >= 5, "the page decoded several frames")
        pre_canvas = initial.get("canvas")
        pre_ws_opens = initial.get("wsOpens", 0)
        print(
            f"initial: frames={initial.get('frames')} phase={initial.get('phase')} "
            f"activity={initial.get('activity')} wsOpens={pre_ws_opens}",
            flush=True,
        )

        # Wait for the encoder stall to actually stop new pictures: require
        # the last real frame to be >1.5 s old twice in a row so a one-off
        # renderer hiccup cannot be mistaken for the pause.
        paused = None
        deadline = time.time() + 50
        while time.time() < deadline:
            snap = await state()
            last = snap.get("lastFrameAt", 0)
            elapsed = snap.get("now", 0) - last if last > 0 else 0
            if elapsed >= 1500:
                await asyncio.sleep(0.3)
                again = await state()
                if again.get("lastFrameAt") == last:
                    paused = again
                    break
            await asyncio.sleep(0.15)
        if paused is None:
            print("FAIL: frames never paused", file=sys.stderr)
            return 1
        print(
            f"paused: last frame {paused.get('now') - paused.get('lastFrameAt')} ms ago "
            f"(frames={paused.get('frames')})",
            flush=True,
        )
        paused_canvas = paused.get("canvas")
        check(
            isinstance(paused_canvas, str) and len(paused_canvas) > 100,
            "the canvas holds a painted picture when the pause starts",
        )

        async def wait_pause_elapsed(ms: int):
            deadline = time.time() + 30
            while time.time() < deadline:
                snap = await state()
                elapsed = snap.get("now", 0) - snap.get("lastFrameAt", 0)
                if elapsed >= ms:
                    return snap, elapsed
                await asyncio.sleep(0.1)
            snap = await state()
            return snap, snap.get("now", 0) - snap.get("lastFrameAt", 0)

        # 3 s after the last frame: still no watermark.
        snap3, elapsed3 = await wait_pause_elapsed(3000)
        check(
            snap3.get("watermark") is None,
            f"no watermark 3 s into the pause (elapsed={elapsed3}ms)",
        )
        check(
            snap3.get("phase") == "live" and snap3.get("activity") == "waiting",
            "3 s without frames stays live/waiting",
        )

        # 6 s after the last frame: the exact watermark text appears.
        snap6, elapsed6 = await wait_pause_elapsed(6000)
        check(
            snap6.get("watermark") == WATERMARK,
            f"6 s into the pause shows the slow-sampling watermark "
            f"(elapsed={elapsed6}ms, got={snap6.get('watermark')!r})",
        )
        check(snap6.get("errorBanner") is False, "no error banner during the pause")
        check(
            snap6.get("wsOpens", 0) == pre_ws_opens,
            "no reconnect attempt during the pause",
        )
        check(
            snap6.get("canvas") == paused_canvas,
            "the last picture is kept on the canvas",
        )

        # 12 s without frames: still waiting, still no reconnect, picture held.
        snap12, elapsed12 = await wait_pause_elapsed(12000)
        check(
            snap12.get("watermark") == WATERMARK,
            f"watermark stays visible 12 s into the pause (elapsed={elapsed12}ms)",
        )
        check(
            snap12.get("phase") == "live" and snap12.get("errorBanner") is False,
            "12 s without frames is still connected with no error",
        )
        check(
            snap12.get("wsOpens", 0) == pre_ws_opens,
            "still no reconnect after 12 s without frames",
        )
        check(
            snap12.get("canvas") == paused_canvas,
            "the same last picture is still shown after 12 s",
        )
        stats = http_json(host.port, "/api/stats", token=api_token)
        sessions = stats.get("sessions") or []
        check(len(sessions) == 1, "the host still has the one viewer connected")
        print(f"  host sessions during pause: {len(sessions)}", flush=True)

        # Wait for the synthetic encoder to resume; watermark must vanish.
        paused_count = snap12.get("frames", 0)
        resumed = None
        deadline = time.time() + 25
        while time.time() < deadline:
            snap = await state()
            if snap.get("frames", 0) > paused_count and snap.get("watermark") is None:
                resumed = snap
                break
            await asyncio.sleep(0.15)
        if resumed is None:
            print("FAIL: frames did not resume or watermark did not clear",
                  file=sys.stderr)
            return 1
        check(resumed.get("watermark") is None,
              "the watermark disappears when new frames arrive")
        check(
            resumed.get("activity") == "playing",
            "the page returns to connected/playing after frames resume",
        )
        check(
            resumed.get("wsOpens", 0) == pre_ws_opens,
            "no reconnect happened across the whole pause",
        )

        # Close the transport: killing the host closes every session socket.
        host.stop()
        disconnected = None
        deadline = time.time() + 12
        while time.time() < deadline:
            snap = await state()
            if snap.get("phase") == "disconnected":
                disconnected = snap
                break
            await asyncio.sleep(0.15)
        if disconnected is None:
            print("FAIL: closing the transport did not show disconnected",
                  file=sys.stderr)
            return 1
        check(
            disconnected.get("disconnectReason") == "closed",
            "transport close shows disconnected reason=closed",
        )
        check(
            "传输关闭" in (disconnected.get("disconnectText") or ""),
            "the disconnected overlay names the transport-closed reason",
        )

        # Click stop-retry: back to home and cleanup diag shows decoder released.
        before = await state()
        cleanups_before = len(before.get("cleanups") or [])
        clicked = await cdp.eval(CLICK_STOP_JS)
        check(clicked == "clicked", "clicked 停止重连")
        await wait_for(
            lambda: cdp.eval(
                "document.querySelector('[data-viewer-phase]') === null &&"
                " document.querySelector('form') !== null"
            ),
            "back to home", timeout=10,
        )
        cleanup = None
        deadline = time.time() + 5
        while time.time() < deadline:
            snap = await state()
            entries = snap.get("cleanups") or []
            if len(entries) > cleanups_before:
                cleanup = entries[-1]
                break
            await asyncio.sleep(0.2)
        if cleanup is None:
            print("FAIL: no viewer.cleanup diag entry", file=sys.stderr)
            return 1
        data = cleanup.get("data") or {}
        print(
            f"cleanup diag: msg={cleanup.get('msg')!r} "
            f"decoder={data.get('decoder')!r} decoders={data.get('decoders')!r} "
            f"timers={data.get('timers')!r} pendingTimers={data.get('pendingTimers')!r} "
            f"state={data.get('state')!r}",
            flush=True,
        )
        check(cleanup.get("msg") == "user", "cleanup ran on the user's stop action")
        check(data.get("decoder") == "released", "cleanup released the decoder")
        check(data.get("pendingTimers") == 0, "cleanup left zero timers pending")
        check(data.get("state") == "idle", "cleanup returned the viewer to idle")
        home = await state()
        check(home.get("homeReady") is True, "the page returned to the home screen")
    finally:
        if chrome_proc is not None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        host.stop()

    if failures:
        print(f"client wait probe: FAIL ({len(failures)} checks failed)")
        for item in failures:
            print(f"  - {item}")
        return 1
    print("client wait probe: PASS")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
