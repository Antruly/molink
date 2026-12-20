#!/usr/bin/env python3
"""End-to-end check that the real web page decodes a VP9 stream beside a VP8 viewer.

`docs/multi-encoder.md` shows two protocol clients on different rungs and
explicitly leaves one thing unverified: a page (WebCodecs) and another viewer
decoding at the same time, with the page's own decoder actually doing the
work. This probe closes the page half of that gap:

  * start a host on a real X11 capture (Xvfb in CI) with
    `video_mode=stream` and `stream_codec=auto`, serving `frontend/dist`;
  * open the real web client in headless Chrome, pass the gate with the
    long-term code and connect to this host;
  * wait until the page's own hello is live and the host picked VP9 for it
    (`/api/stats` row with `stream_codec=vp9`), then let the page decode:
    its `window.__molinkFrameAges` ring must grow with sane ages and its
    diagnostic ring must hold `video.codec result=ok codec=vp9` with no
    `stream.decode` errors;
  * connect a second, protocol-level viewer that advertises VP8 only and
    check both rungs run at once: the page's VP9 frame counter keeps growing
    while the VP8 viewer receives its own keyframe and stream frames, and
    `/api/stats` lists the two sessions on different rungs.

Usage:
  xvfb-run -a python3 tools/page_viewer_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist

Requires the `websockets` package, Chrome/Chromium, an X display (`$DISPLAY`
or `--display`) and a core built with MOLINK_ENABLE_VPX=ON and X11 capture;
without libvpx the probe prints why it cannot run and exits 3.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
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
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from drag_probe import (  # noqa: E402 - sys.path above
    Cdp,
    find_chrome,
    session_transport,
    wait_for,
    wait_for_carrier,
)
from multi_viewer_probe import (  # noqa: E402 - reuse the sibling probe
    CODEC_VP8_STREAM,
    CODEC_VP9_STREAM,
    NO_CODE,
    Viewer,
    free_port,
    http_json,
    wait_for_host,
)

CONNECT_JS = r"""
(() => {
  if (window.__pageProbeConnectLabel) return 'connecting:' + window.__pageProbeConnectLabel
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
  const code = form.querySelector('input[type=password]')
  if (code) {
    setter.call(code, %s)
    code.dispatchEvent(new Event('input', { bubbles: true }))
  }
  const button = form.querySelector('button.btn-primary')
    || form.querySelector('button[type=submit]')
  if (!button) return 'no-connect-button'
  const label = (button.innerText || '').trim() || button.type
  window.__pageProbeConnectLabel = label
  button.click()
  return 'connecting:' + label
})()
"""

FRAME_AGES_JS = r"""
(() => {
  const probe = window.__molinkFrameAges;
  if (!probe) return null;
  const snap = probe.read();
  const samples = snap.samples || [];
  return {
    count: samples.length,
    ignored: snap.ignored || 0,
    lastAtMs: samples.length ? samples[samples.length - 1].atMs : 0,
    lastAgeMs: samples.length ? samples[samples.length - 1].ageMs : 0,
  };
})()
"""

DIAG_JS = r"""
(() => {
  let entries = [];
  try {
    entries = JSON.parse(localStorage.getItem('molink.diag.v1') || '[]');
  } catch (error) {
    return { error: String(error) };
  }
  return entries.map((e) => ({
    lvl: e.lvl || '',
    ev: e.ev || '',
    msg: e.msg || '',
    data: e.data || null,
  }));
})()
"""


def write_settings(directory: Path) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "settings").write_text(
        "\n".join(
            [
                "# moLink settings. Contains secrets; keep this file private.",
                "allow_remote_access=1",
                "host_only=0",
                "allow_web_client=1",
                "discovery_enabled=0",
                "allow_access_requests=0",
                "access_policy=full",
                "encrypt_remote=0",
                "encrypt_lan=0",
                "diag_logs_enabled=1",
                "server_enabled=0",
                "video_mode=stream",
                "stream_codec=auto",
                "long_term_code=" + NO_CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Host:
    def __init__(self, binary: str, web_root: str, workdir: Path,
                 capture_fps: int, display: str) -> None:
        self.binary = binary
        self.web_root = web_root
        self.workdir = workdir
        self.capture_fps = capture_fps
        self.display = display
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
                "MOLINK_DIAG_DEBUG": "1",
                "DISPLAY": self.display,
                "XDG_SESSION_TYPE": "x11",
            }
        )
        env.pop("WAYLAND_DISPLAY", None)
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host", "127.0.0.1",
                "--port", str(self.port),
                "--quic-port", str(self.port + 1),
                "--tcp-data-port", str(self.port + 2),
                "--udp-port", str(self.port + 3),
                "--http3-port", str(self.port + 4),
                # A fixed default would collide with any other core running
                # on the machine and silently send the page back to the
                # socket, so this host takes its own WebTransport port.
                "--webtransport-port", str(free_port()),
                "--no-input",
                "--no-clipboard",
                "--capture-fps", str(self.capture_fps),
                "--web-root", str(Path(self.web_root).resolve()),
                "--print-ready",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdout is not None
        deadline = time.time() + timeout
        for line in self.proc.stdout:
            if time.time() > deadline:
                break
            start = line.find("{")
            end = line.rfind("}")
            if start < 0 or end <= start:
                continue
            try:
                candidate = json.loads(line[start : end + 1])
            except ValueError:
                continue
            if candidate.get("event") == "ready":
                self.ready = candidate
                break
        if not self.ready:
            self.stop()
            sys.exit("core never printed its ready line")
        decoders = self.ready.get("video_decoders") or []
        for codec in ("vp9", "vp8"):
            if codec not in decoders:
                self.stop()
                print(
                    f"this core cannot encode {codec.upper()} (no libvpx); "
                    "rebuild with -DMOLINK_ENABLE_VPX=ON",
                    file=sys.stderr,
                )
                sys.exit(3)

    def session_url(self) -> str:
        scheme = self.ready.get("session_scheme", "ws")
        endpoint = self.ready.get("session_endpoint", "/ws/session")
        return f"{scheme}://127.0.0.1:{self.port}{endpoint}"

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


def transport_complaint(transport: str, required: bool) -> list[str]:
    """The failure a run owes when the page never took the WebTransport leg.

    The decoding and second-rung checks would pass just as well over the
    compatibility WebSocket. When a job requires the modern carrier, a host
    log without a WebTransport session.connect has to fail instead of quietly
    covering only the fallback path.
    """
    if required and transport != "webtransport":
        return ["the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"]
    return []


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-page-viewer-"))
    print(f"workdir: {workdir}", flush=True)
    display = args.display or os.environ.get("DISPLAY") or ":99"
    host = Host(args.core, args.web_root, workdir, args.capture_fps, display)
    failures: list[str] = []

    def check(condition: bool, title: str) -> bool:
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures.append(title)
            print(f"FAIL: {title}", file=sys.stderr, flush=True)
        return condition

    chrome_proc = None
    viewer: Viewer | None = None
    try:
        host.start()
        if not wait_for_host(host.port, time.time() + 30):
            print("FAIL: host did not answer /healthz", file=sys.stderr)
            return 1
        capture = host.ready.get("capture", "")
        print(f"host capture: {capture} (DISPLAY={display})", flush=True)
        if not capture.startswith("x11"):
            print(f"FAIL: X11 capture was not used ({capture})", file=sys.stderr)
            return 1
        device = http_json(host.port, "/api/device")
        api_token = device.get("token", "")

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
        env = dict(os.environ)
        env["DISPLAY"] = display
        chrome_args = [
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
        ]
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
            try:
                return int(port_file.read_text().splitlines()[0])
            except (ValueError, IndexError):
                return None

        devtools = await wait_for(devtools_port, "Chrome DevTools port")

        def page_target():
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{devtools}/json/list", timeout=3
                ) as response:
                    targets = json.load(response)
            except Exception:
                return None
            for target in targets:
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl"):
                    return target
            return None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        # `?client=<token>` is the client-only page the core advertises in its
        # ready line. It runs on 127.0.0.1, a secure context, so the page's
        # WebCodecs decoders are actually available (plain http on a LAN
        # address is not a secure context and gets tiles only).
        origin = host.ready.get("ui_url") or f"http://127.0.0.1:{host.port}/"
        print(f"viewer url: http://127.0.0.1:{host.port}/?client=<token>", flush=True)
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval(
                "location.href.includes('?client=') &&"
                " document.readyState === 'complete'"
            ),
            "first page load", timeout=45,
        )
        await cdp.eval(
            "(() => { try { localStorage.setItem('molink.lang', 'zh-CN'); }"
            " catch (error) { return false; } return true; })()"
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

        clicked = await wait_for(connect_step, "address field", timeout=45)
        print(f"page: submitted connect ({clicked})", flush=True)
        await wait_for(
            lambda: cdp.eval("document.querySelector('canvas') !== null"),
            "the session view", timeout=45,
        )
        print("page: connected to the host", flush=True)

        # The page probes its own WebCodecs decoders asynchronously; the
        # session row appears once hello is live, and VP9 is the rung the
        # host picks once the page says it can decode it.
        page_row: dict = {}
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            stats = http_json(host.port, "/api/stats", token=api_token)
            rows = stats.get("sessions") or []
            if len(rows) == 1 and rows[0].get("stream_codec"):
                page_row = rows[0]
                if page_row.get("stream_codec") == "vp9":
                    break
            await asyncio.sleep(0.3)
        print(
            "page session: stream_codec=%s stream_frames=%s" % (
                page_row.get("stream_codec"), page_row.get("stream_frames")),
            flush=True,
        )
        check(page_row.get("stream_codec") == "vp9",
              "the host routes the page on the VP9 rung")

        # Wait until the page reports decoded-and-applied frames.
        def page_ages():
            return cdp.eval(FRAME_AGES_JS)

        samples_before = 0
        ages = None
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            ages = await page_ages()
            if ages and ages.get("count", 0) >= 8:
                samples_before = ages["count"]
                break
            await asyncio.sleep(0.25)
        if ages:
            print(
                "page frame ages: count=%d ignored=%d last=%.1f ms" % (
                    ages.get("count", 0), ages.get("ignored", 0),
                    ages.get("lastAgeMs", 0.0)),
                flush=True,
            )
        check(bool(ages) and ages.get("count", 0) >= 8,
              "the page decoded and applied VP9 frames")
        check(bool(ages) and abs(ages.get("lastAgeMs", 1e9)) < 2000,
              "the page's applied-frame age is sane")

        # Second viewer: protocol client that advertises VP8 only. Both
        # rungs now have a subscriber, so the host must keep VP9 for the page
        # and send VP8 to this viewer.
        viewer = await Viewer(host, NO_CODE, "page-probe-vp8", {"vp8"}).start()
        if not await viewer.wait_welcome(10):
            print(f"FAIL: viewer did not authenticate: {viewer.errors}",
                  file=sys.stderr)
            return 1
        offered = viewer.welcome.get("stream_codecs") or []
        print(f"second viewer welcome stream_codecs: {offered}", flush=True)
        check("vp8" in offered and "vp9" not in offered,
              "the second viewer is offered only VP8")

        first_b = await viewer.wait_frame(
            lambda f: f["codec"] == CODEC_VP8_STREAM, args.timeout)
        check(first_b is not None and first_b["keyframe"],
              "the second viewer's first VP8 stream frame is a keyframe")

        await asyncio.sleep(args.seconds)

        # Page must still be decoding while the VP8 viewer runs.
        ages_after = await page_ages()
        if ages_after:
            print(
                "page frame ages after second viewer: count=%d ignored=%d "
                "last=%.1f ms" % (
                    ages_after.get("count", 0), ages_after.get("ignored", 0),
                    ages_after.get("lastAgeMs", 0.0)),
                flush=True,
            )
        check(bool(ages_after) and ages_after.get("count", 0) > samples_before,
              "the page keeps decoding VP9 beside the VP8 viewer")

        # The page's own diagnostic ring: VP9 probe ok, no decode errors.
        diag = await cdp.eval(DIAG_JS) or []
        codec_ok = any(
            e.get("ev") == "video.codec"
            and (e.get("data") or {}).get("result") == "ok"
            and (e.get("data") or {}).get("codec") == "vp9"
            for e in diag
        )
        decode_errors = [
            e for e in diag
            if e.get("ev") == "stream.decode" or e.get("ev") == "frame.decode"
        ]
        print(f"page diag entries: {len(diag)}; decode errors: {len(decode_errors)}",
              flush=True)
        for entry in decode_errors[:5]:
            print(f"  {entry.get('ev')}: {entry.get('msg')}", flush=True)
        check(codec_ok, "the page diag records the VP9 decoder probe as ok")
        check(not decode_errors, "the page diag has no decode errors")

        stats = http_json(host.port, "/api/stats", token=api_token)
        rows = stats.get("sessions") or []
        by_codec = {s.get("stream_codec"): s for s in rows if s.get("stream_codec")}
        print("stats while both connected: " + ", ".join(
            f"{s.get('stream_codec')} frames={s.get('stream_frames')} "
            f"bytes={s.get('stream_bytes')}" for s in rows), flush=True)
        check(set(by_codec) == {"vp9", "vp8"},
              f"/api/stats lists two sessions on different rungs ({sorted(by_codec)})")
        check(all(int(s.get("stream_frames") or 0) > 0 and
                  int(s.get("stream_bytes") or 0) > 0 for s in by_codec.values()),
              "each session counts its own stream frames and bytes")

        # Second viewer only got VP8 while streaming; the page held VP9.
        b_frames = [f for f in viewer.frames if f["codec"] == CODEC_VP8_STREAM]
        first_index = next(
            (i for i, f in enumerate(viewer.frames)
             if f["codec"] == CODEC_VP8_STREAM), None)
        b_ok = first_index is not None and all(
            f["codec"] == CODEC_VP8_STREAM for f in viewer.frames[first_index:])
        print(f"second viewer frames: {len(viewer.frames)} "
              f"(vp8_stream={len(b_frames)})", flush=True)
        check(b_ok and len(b_frames) >= 1,
              "the second viewer receives VP8 only after its first stream frame")

        text = host.diag_log().read_text(errors="replace")
        encoder_lines = [line for line in text.splitlines()
                         if "video.encoder" in line]
        print(f"diag video.encoder lines: {len(encoder_lines)}", flush=True)
        for line in encoder_lines:
            print(f"  {line}", flush=True)
        check(any(":: built secondary" in line and "vp8" in line
                  for line in encoder_lines),
              "the host built the VP8 secondary encoder beside VP9")

        # --- the carrier the page's session actually used ---
        # The page upgrades onto WebTransport a moment after its first
        # WebSocket session; wait for that to settle before reading the log.
        await wait_for_carrier(host.logs)
        lines = host.diag_log().read_text(
            errors="replace").splitlines()
        transport = session_transport(lines)
        print(f"  transport {transport}", flush=True)
        complaints = transport_complaint(transport, args.require_webtransport)
        for complaint in complaints:
            check(False, complaint)
        if not complaints:
            print(f"ok: the page session ran over {transport}", flush=True)

        await viewer.close()
        viewer = None
    finally:
        if viewer is not None:
            await viewer.close()
        if chrome_proc is not None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        host.stop()
        if not os.environ.get("MOLINK_PROBE_KEEP"):
            shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"PAGE VIEWER PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("PAGE VIEWER PROBE: PASS")
    return 0


def selftest() -> int:
    """Pure checks: the carrier is read from the host log, not assumed."""
    checks = 0
    failures = 0

    def check(condition: bool, title: str) -> None:
        nonlocal checks, failures
        checks += 1
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures += 1
            print(f"FAIL: {title}", file=sys.stderr, flush=True)

    ws_only = [
        "2026-12-20T04:20:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "proto=websocket",
        "2026-12-20T04:20:00.100+08:00 INFO session.open peer=127.0.0.1 "
        "session_id=AAA",
    ]
    with_wt = ws_only + [
        "2026-12-20T04:20:00.200+08:00 INFO session.connect peer=webtransport "
        "proto=webtransport",
        "2026-12-20T04:20:00.300+08:00 INFO session.open peer=webtransport "
        "session_id=BBB",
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
    if failures:
        print(f"page viewer probe self-test: FAIL ({checks} checks, "
              f"{failures} failed)", file=sys.stderr)
        return 1
    print(f"page viewer probe self-test: PASS ({checks} checks)")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--capture-fps", type=int, default=30)
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--timeout", type=float, default=15.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--display", default="",
                        help="X display for the X11 capture (default: $DISPLAY, then :99)")
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on WebSocket)")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        sys.exit(selftest())
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
