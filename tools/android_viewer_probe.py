#!/usr/bin/env python3
"""End-to-end check that the Android shell decodes a stream beside a second viewer.

`docs/multi-encoder.md` shows two protocol viewers and a desktop page
(WebCodecs) decoding different rungs at once, and leaves one case unverified:
the Android client as the second concurrent viewer. The Android shell is a
WebView pointing at the host's own page, so the question is whether that
WebView actually has WebCodecs and decodes the rung the host sends it.

What this probe drives:

  * a host on a real X11 capture (Xvfb in CI) with `video_mode=stream` and
    `stream_codec=auto`, serving `frontend/dist`;
  * the debug APK on a running emulator, launched through its own
    `HostSetupActivity` extras and connected with a tap on the connect button;
  * `adb reverse tcp:<port> tcp:<port>` so the app reaches the host through
    `127.0.0.1`, which is a secure context — the page's WebCodecs decoders
    are unavailable on a plain http LAN origin and it would fall back to
    tiles, which would test nothing;
  * the WebView's own page over its devtools socket: `window.__molinkFrameAges`
    must grow with sane ages and `molink.diag.v1` must record the decoder
    probe for the negotiated rung with no decode errors;
  * a protocol viewer that advertises only the *other* rung: `/api/stats`
    lists both sessions with their own `stream_frames` / `stream_bytes`, and
    the WebView keeps applying frames while the second viewer runs. The page
    probes its decoders after connecting and re-sends its hello when a probe
    settles, so the host may rebuild the primary to the second viewer's rung
    and the WebView may end up on that primary too; `final_rung_verdict()`
    accepts both that outcome and the one where each session stays on its
    own rung.

A devtools socket that drops while the probe reads the page (the emulator's
WebView rebuilding its page target) is re-attached and the read is replayed,
up to two times; a failure that remains dumps the app's logcat and pid.

Usage:
  python3 tools/android_viewer_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist \\
      --apk mobile/android/app/build/outputs/apk/debug/app-debug.apk
  python3 tools/android_viewer_probe.py --self-test

Requires the `websockets` package, a running emulator (any AVD of API 34+),
`adb`, an X display (`$DISPLAY` or `--display`), and a core built with
`MOLINK_ENABLE_VPX=ON` and X11 capture.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets  # noqa: F401 - imported by the sibling probes as well
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from websockets.exceptions import (  # noqa: E402 - after the check above
    ConnectionClosed,
    ConnectionClosedError,
)

from drag_probe import Cdp  # noqa: E402 - sys.path above
from multi_viewer_probe import (  # noqa: E402
    CODEC_VP8_STREAM,
    CODEC_VP9_STREAM,
    NO_CODE,
    Viewer,
    free_port,
    http_json,
    wait_for_host,
)
from page_viewer_probe import DIAG_JS, FRAME_AGES_JS, Host  # noqa: E402

PACKAGE = "com.molink.remote"
STREAM_CODECS = {"vp9": CODEC_VP9_STREAM, "vp8": CODEC_VP8_STREAM}


def find_adb(explicit: str | None) -> str:
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    if os.environ.get("ADB"):
        candidates.append(os.environ["ADB"])
    for var in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        root = os.environ.get(var)
        if root:
            candidates.append(str(Path(root) / "platform-tools" / "adb"))
    candidates.append(str(Path.home() / ".local" / "android-sdk" / "platform-tools" / "adb"))
    which = shutil.which("adb")
    if which:
        candidates.append(which)
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return candidate
    sys.exit("adb was not found; pass --adb or set ANDROID_HOME")


def pick_serial(adb: str, explicit: str | None) -> str:
    if explicit:
        return explicit
    result = subprocess.run([adb, "devices"], capture_output=True, text=True)
    devices = []
    for line in result.stdout.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            devices.append(parts[0])
    if not devices:
        sys.exit("no adb device is attached; start an emulator first")
    for device in devices:
        if device.startswith("emulator-"):
            return device
    return devices[0]


class Android:
    """The emulator side: adb commands and the WebView's devtools socket."""

    def __init__(self, adb: str, serial: str, apk: str) -> None:
        self.adb = adb
        self.serial = serial
        self.apk = apk
        self.reversed_port = 0
        self.forwarded_port = 0
        self.devtools_port = 0
        self.devtools_socket = ""
        self.devtools_ports: list[int] = []

    def run(self, *args: str, check: bool = False) -> str:
        result = subprocess.run(
            [self.adb, "-s", self.serial, *args],
            capture_output=True,
            text=True,
        )
        if check and result.returncode != 0:
            raise RuntimeError(f"adb {' '.join(args)}: {result.stderr.strip()}")
        return result.stdout

    def shell(self, *args: str) -> str:
        return self.run("shell", *args)

    def dump(self) -> str:
        self.shell("rm", "-f", "/sdcard/ui.xml")
        result = subprocess.run(
            [self.adb, "-s", self.serial, "shell", "uiautomator", "dump", "/sdcard/ui.xml"],
            capture_output=True,
            text=True,
        )
        if "dumped to" not in result.stdout:
            return ""
        xml = self.shell("cat", "/sdcard/ui.xml")
        return xml if "<hierarchy" in xml else ""

    def connect(self, port: int, code: str) -> dict:
        """Install, launch through the app's own extras and tap connect."""
        # A device that already carries a build with a higher version code
        # (an older release, or a different version scheme) refuses -r.
        self.run("uninstall", PACKAGE)
        self.run("install", "-r", "-g", str(self.apk), check=True)
        self.run("reverse", f"tcp:{port}", f"tcp:{port}", check=True)
        self.reversed_port = port
        self.shell("am", "force-stop", PACKAGE)
        self.shell(
            "am", "start", "-n", f"{PACKAGE}/.HostSetupActivity",
            "--es", "host", "127.0.0.1",
            "--ei", "port", str(port),
            "--es", "code", code,
        )
        deadline = time.time() + 30
        bounds = None
        while time.time() < deadline and bounds is None:
            time.sleep(1.0)
            xml = self.dump()
            match = re.search(
                r'resource-id="%s:id/button_connect"[^>]*?bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"'
                % re.escape(PACKAGE), xml)
            if match:
                bounds = tuple(int(v) for v in match.groups())
        if bounds is None:
            raise RuntimeError("the connect button never appeared")
        x1, y1, x2, y2 = bounds
        self.shell("input", "tap", str((x1 + x2) // 2), str((y1 + y2) // 2))
        return {"button": bounds}

    def devtools_url(self) -> str:
        """Attach to the app's WebView page over its devtools socket.

        The forward is keyed to the process that owns the WebView, so a
        re-attach after the app restarted (a new pid) opens a forward for the
        new socket, while the same process keeps its existing forward.
        """
        pids = self.shell("pidof", PACKAGE).split()
        if not pids:
            raise RuntimeError("the client process is not running")
        socket = f"webview_devtools_remote_{pids[0]}"
        if socket != self.devtools_socket or not self.devtools_port:
            self.devtools_port = free_port()
            self.run("forward", f"tcp:{self.devtools_port}",
                     f"localabstract:{socket}", check=True)
            self.devtools_socket = socket
            self.devtools_ports.append(self.devtools_port)
        deadline = time.time() + 15
        while time.time() < deadline:
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{self.devtools_port}/json", timeout=3
                ) as response:
                    targets = json.load(response)
            except Exception:
                targets = []
            for target in targets:
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl"):
                    return target["webSocketDebuggerUrl"]
            time.sleep(0.4)
        raise RuntimeError("the WebView page never appeared on its devtools socket")

    def close(self) -> None:
        if self.reversed_port:
            self.run("reverse", "--remove", f"tcp:{self.reversed_port}")
        if self.forwarded_port:
            self.run("forward", "--remove", f"tcp:{self.forwarded_port}")
        for port in self.devtools_ports:
            self.run("forward", "--remove", f"tcp:{port}")
        self.devtools_ports = []


def draw_desktop(display: str) -> None:
    """Put two solid rectangles on the X display.

    An Xvfb root window is plain black, so a decoded frame and a blank canvas
    look the same in a screenshot. Two large blocks make the captured picture
    visually checkable and give the capture a changing damage region.
    """
    try:
        import ctypes
    except ImportError:  # pragma: no cover - stdlib
        return
    try:
        x11 = ctypes.CDLL("libX11.so.6")
    except OSError:
        return
    x11.XOpenDisplay.restype = ctypes.c_void_p
    x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
    x11.XDefaultRootWindow.restype = ctypes.c_ulong
    x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
    x11.XCreateSimpleWindow.restype = ctypes.c_ulong
    x11.XCreateSimpleWindow.argtypes = [
        ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
        ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_ulong,
    ]
    x11.XMapWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    x11.XFlush.argtypes = [ctypes.c_void_p]
    handle = x11.XOpenDisplay(display.encode())
    if not handle:
        return
    root = x11.XDefaultRootWindow(handle)
    red = x11.XCreateSimpleWindow(handle, root, 120, 100, 520, 300, 0, 0, 0xE53935)
    white = x11.XCreateSimpleWindow(handle, root, 700, 460, 420, 280, 0, 0, 0xF5F5F5)
    x11.XMapWindow(handle, red)
    x11.XMapWindow(handle, white)
    x11.XFlush(handle)
    time.sleep(0.2)


def stream_row(rows: list[dict]) -> dict:
    for row in rows:
        codec = row.get("stream_codec")
        if codec in STREAM_CODECS:
            return row
    return {}


def primary_swapped_to(
    encoder_lines: list[str], android_codec: str, other_codec: str
) -> bool:
    """True when the host rebuilt the primary to `other_codec`.

    That is order 2 below: the second viewer's rung became the primary and
    `android_codec` was demoted to a secondary encoder.
    """
    built_secondary = [
        line for line in encoder_lines if ":: built secondary" in line
    ]
    rebuilt = any("action=rebuild" in line and "reason=codec" in line
                  for line in encoder_lines)
    switched = any(":: switched" in line and
                   f"codec={other_codec}-stream" in line
                   for line in encoder_lines)
    return rebuilt and switched and any(
        f"codec={android_codec}-stream" in line for line in built_secondary)


def secondary_encoder_verdict(
    encoder_lines: list[str], android_codec: str, other_codec: str
) -> tuple[bool, str]:
    """Judge the host's secondary-encoder diag lines.

    capture_base::secondary_stream_encoder() only picks a rung below the
    primary, so both orders are valid:
      1. primary stays android_codec and other_codec is built secondary;
      2. the primary is rebuilt to other_codec for the second viewer and
         android_codec is demoted to secondary.
    """
    built_secondary = [
        line for line in encoder_lines if ":: built secondary" in line
    ]
    direct = any(f"codec={other_codec}-stream" in line
                 for line in built_secondary)
    swapped = primary_swapped_to(encoder_lines, android_codec, other_codec)
    if direct:
        return True, (f"the host built the {other_codec.upper()} secondary "
                      f"encoder beside {android_codec.upper()}")
    if swapped:
        return True, (f"the host rebuilt the primary to {other_codec.upper()} "
                      f"and kept {android_codec.upper()} as the secondary encoder")
    return False, (
        f"expected a {other_codec.upper()} secondary encoder beside "
        f"{android_codec.upper()} (':: built secondary' with "
        f"codec={other_codec}-stream), or a codec rebuild "
        f"(action=rebuild reason=codec + ':: switched' with "
        f"codec={other_codec}-stream) with {android_codec.upper()} in "
        f"':: built secondary'"
    )


def final_rung_verdict(
    rows: list[dict], android_codec: str, other_codec: str, swapped: bool
) -> tuple[bool, str]:
    """Judge the rungs `/api/stats` reports for the two sessions.

    The WebView probes its decoders after connecting and re-sends its hello
    when a probe settles, so the rung sampled before the second viewer
    joined can move. After a swap the host rebuilt the primary to
    `other_codec`; if the WebView then declares that rung too, both sessions
    legitimately move to the primary and the demoted secondary sits idle.
    Otherwise the WebView keeps `android_codec` from the secondary encoder.
    Either way every session must be on one of the two rungs, the second
    viewer's rung must be present, and (when the primary never moved) both
    rungs must be represented.
    """
    allowed = {android_codec, other_codec}
    codes = sorted({str(row.get("stream_codec")) for row in rows
                    if row.get("stream_codec")})
    if len(rows) < 2:
        return False, (f"/api/stats lists {len(rows)} session(s) on a stream "
                       f"rung, expected two")
    stray = sorted(set(codes) - allowed)
    if stray:
        return False, (f"/api/stats lists rungs outside the two viewers' set: "
                       f"{stray} (allowed {sorted(allowed)})")
    if other_codec not in codes:
        return False, (f"/api/stats has no session on the second viewer's "
                       f"{other_codec.upper()} rung ({codes})")
    if not swapped and set(codes) != allowed:
        return False, (f"the primary stayed {android_codec.upper()} but "
                       f"/api/stats lists {codes}")
    if swapped and codes == [other_codec]:
        return True, (f"/api/stats follows the swapped primary: both sessions "
                      f"on {other_codec.upper()}")
    return True, f"/api/stats lists two sessions on different rungs ({codes})"


class WebViewDevtools:
    """The Android WebView's devtools connection, with re-attach on a drop.

    The emulator's WebView can lose its renderer or rebuild its page target
    while the probe reads frame ages: the devtools socket then closes without
    a close frame (seen on main as `ConnectionClosedError: no close frame
    received or sent` on `FRAME_AGES_JS`) while the app comes back with a new
    page target. One dropped socket must not fail the job, so the connection
    is re-established from the target list and the interrupted evaluation is
    replayed, at most `retries` times.
    """

    def __init__(self, android, opener=None, retries: int = 2,
                 retry_delay: float = 0.4) -> None:
        self.android = android
        self.opener = opener or self._open
        self.retries = retries
        self.retry_delay = retry_delay
        self.cdp: Cdp | None = None
        self.attaches = 0

    @staticmethod
    async def _open(url: str) -> Cdp:
        cdp = Cdp(url)
        await cdp.open()
        await cdp.send("Runtime.enable")
        return cdp

    async def attach(self) -> None:
        url = self.android.devtools_url()
        self.cdp = await self.opener(url)
        self.attaches += 1

    async def eval(self, expression: str):
        assert self.cdp is not None, "attach() first"
        while True:
            try:
                return await self.cdp.eval(expression)
            except (ConnectionClosed, OSError, asyncio.TimeoutError) as error:
                if self.attaches > self.retries:
                    raise
                print(
                    "note: devtools connection lost (%s); re-attaching the "
                    "WebView page" % (str(error) or type(error).__name__),
                    flush=True,
                )
                await self.close()
                await asyncio.sleep(self.retry_delay)
                await self.attach()

    async def close(self) -> None:
        cdp = self.cdp
        self.cdp = None
        ws = getattr(cdp, "ws", None) if cdp is not None else None
        if ws is not None:
            try:
                await ws.close()
            except Exception:  # noqa: BLE001 - the socket may already be gone
                pass


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-android-viewer-"))
    print(f"workdir: {workdir}", flush=True)
    display = args.display or os.environ.get("DISPLAY") or ":99"
    host = Host(args.core, args.web_root, workdir, args.capture_fps, display)
    adb_path = find_adb(args.adb)
    serial = pick_serial(adb_path, args.serial)
    android = Android(adb_path, serial, args.apk)
    failures: list[str] = []

    def check(condition: bool, title: str) -> bool:
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures.append(title)
            print(f"FAIL: {title}", file=sys.stderr, flush=True)
        return condition

    viewer = None
    try:
        draw_desktop(display)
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

        print(f"adb: {adb_path} device={serial} port={host.port}", flush=True)
        android.connect(host.port, NO_CODE)

        android_row: dict = {}
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            stats = http_json(host.port, "/api/stats", token=api_token)
            rows = stats.get("sessions") or []
            candidate = stream_row(rows)
            if candidate and int(candidate.get("stream_frames") or 0) > 0:
                android_row = candidate
                break
            await asyncio.sleep(0.3)
        android_codec = android_row.get("stream_codec") or ""
        print(
            "android session: stream_codec=%s stream_frames=%s stream_bytes=%s" % (
                android_codec, android_row.get("stream_frames"),
                android_row.get("stream_bytes")),
            flush=True,
        )
        check(android_codec in STREAM_CODECS,
              f"the host routes the Android page on a stream rung ({android_codec or 'none'})")

        # The WebView's own page: frame ages and diagnostic ring, read over
        # the devtools socket the debug shell exposes.
        webview = WebViewDevtools(android)
        await webview.attach()

        ages = None
        samples_before = 0
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            attaches_before = webview.attaches
            ages = await webview.eval(FRAME_AGES_JS)
            if webview.attaches != attaches_before:
                # The page target was rebuilt (a reloaded page starts its
                # ring over); give the fresh page the full frame wait.
                deadline = time.time() + args.timeout
                continue
            if ages and ages.get("count", 0) >= 8:
                samples_before = ages["count"]
                break
            await asyncio.sleep(0.25)
        if ages:
            print(
                "android frame ages: count=%d ignored=%d last=%.1f ms" % (
                    ages.get("count", 0), ages.get("ignored", 0),
                    ages.get("lastAgeMs", 0.0)),
                flush=True,
            )
        check(bool(ages) and ages.get("count", 0) >= 8,
              "the Android WebView decoded and applied stream frames")
        check(bool(ages) and abs(ages.get("lastAgeMs", 1e9)) < 2000,
              "the Android WebView's applied-frame age is sane")

        # Second viewer: protocol client that advertises only the other rung.
        other_codec = "vp9" if android_codec == "vp8" else "vp8"
        viewer = await Viewer(host, NO_CODE, f"android-probe-{other_codec}",
                              {other_codec}).start()
        if not await viewer.wait_welcome(10):
            print(f"FAIL: second viewer did not authenticate: {viewer.errors}",
                  file=sys.stderr)
            return 1
        offered = viewer.welcome.get("stream_codecs") or []
        print(f"second viewer ({other_codec}) welcome stream_codecs: {offered}", flush=True)
        check(other_codec in offered and android_codec not in offered,
              f"the second viewer is offered only {other_codec.upper()}")

        first_other = await viewer.wait_frame(
            lambda f: f["codec"] == STREAM_CODECS[other_codec], args.timeout)
        check(first_other is not None and first_other["keyframe"],
              f"the second viewer's first {other_codec.upper()} stream frame is a keyframe")

        await asyncio.sleep(args.seconds)

        ages_after = await webview.eval(FRAME_AGES_JS)
        if ages_after:
            print(
                "android frame ages after second viewer: count=%d ignored=%d "
                "last=%.1f ms" % (
                    ages_after.get("count", 0), ages_after.get("ignored", 0),
                    ages_after.get("lastAgeMs", 0.0)),
                flush=True,
            )
        check(bool(ages_after) and ages_after.get("count", 0) > samples_before,
              f"the Android WebView keeps applying stream frames beside the {other_codec.upper()} viewer")

        diag = await webview.eval(DIAG_JS) or []
        codec_ok = any(
            e.get("ev") == "video.codec"
            and (e.get("data") or {}).get("result") == "ok"
            and (e.get("data") or {}).get("codec") == android_codec
            for e in diag
        )
        decode_errors = [
            e for e in diag
            if e.get("ev") == "stream.decode" or e.get("ev") == "frame.decode"
        ]
        print(f"android diag entries: {len(diag)}; decode errors: {len(decode_errors)}",
              flush=True)
        for entry in decode_errors[:5]:
            print(f"  {entry.get('ev')}: {entry.get('msg')}", flush=True)
        check(codec_ok,
              f"the WebView diag records the {android_codec.upper()} decoder probe as ok")
        check(not decode_errors, "the WebView diag has no decode errors")

        text = host.diag_log().read_text(errors="replace")
        encoder_lines = [line for line in text.splitlines()
                         if "video.encoder" in line]
        print(f"diag video.encoder lines: {len(encoder_lines)}", flush=True)
        for line in encoder_lines:
            print(f"  {line}", flush=True)
        secondary_ok, secondary_detail = secondary_encoder_verdict(
            encoder_lines, android_codec, other_codec)
        check(secondary_ok, secondary_detail)
        swapped = primary_swapped_to(encoder_lines, android_codec, other_codec)

        stats = http_json(host.port, "/api/stats", token=api_token)
        rows = [s for s in (stats.get("sessions") or [])
                if s.get("stream_codec")]
        print("stats while both connected: " + ", ".join(
            f"{s.get('stream_codec')} frames={s.get('stream_frames')} "
            f"bytes={s.get('stream_bytes')}" for s in rows), flush=True)
        rungs_ok, rungs_detail = final_rung_verdict(
            rows, android_codec, other_codec, swapped)
        check(rungs_ok, rungs_detail)
        check(len(rows) >= 2 and all(
            int(s.get("stream_frames") or 0) > 0 and
            int(s.get("stream_bytes") or 0) > 0 for s in rows),
            "each session counts its own stream frames and bytes")

        first_index = next(
            (i for i, f in enumerate(viewer.frames)
             if f["codec"] == STREAM_CODECS[other_codec]), None)
        other_frames = [f for f in viewer.frames
                        if f["codec"] == STREAM_CODECS[other_codec]]
        other_ok = first_index is not None and all(
            f["codec"] == STREAM_CODECS[other_codec]
            for f in viewer.frames[first_index:])
        print(f"second viewer frames: {len(viewer.frames)} "
              f"({other_codec}_stream={len(other_frames)})", flush=True)
        check(other_ok and len(other_frames) >= 1,
              f"the second viewer receives {other_codec.upper()} only after its first stream frame")

        png = subprocess.run(
            [adb_path, "-s", serial, "exec-out", "screencap", "-p"],
            capture_output=True,
        ).stdout
        is_png = png[:8] == b"\x89PNG\r\n\x1a\n"
        width = height = 0
        if is_png and len(png) >= 24:
            width, height = struct.unpack(">II", png[16:24])
        out = Path(args.out)
        out.write_bytes(png)
        print(f"screenshot: {out} ({len(png)} bytes, {width}x{height})", flush=True)
        check(is_png and width >= 100 and height >= 100 and len(png) > 2000,
              f"a screenshot was captured ({len(png)} bytes, {width}x{height})")

        logcat = android.shell("logcat", "-d", "-t", "400")
        check("FATAL EXCEPTION" not in logcat, "no crash in logcat")
        alive = android.shell("pidof", PACKAGE).strip()
        check(bool(alive), f"client process is alive ({alive})")

        await webview.close()
        await viewer.close()
        viewer = None
    except Exception:
        # A failing probe has to leave the client's state in the job log: the
        # WebView's logcat names a renderer crash, an ANR or a killed process.
        print("probe aborted before finishing; dumping the client state:",
              file=sys.stderr, flush=True)
        try:
            logcat = android.shell("logcat", "-d", "-t", "120")
            tail = [line for line in logcat.splitlines() if line.strip()][-40:]
            print(f"logcat tail ({len(tail)} lines):", file=sys.stderr, flush=True)
            for line in tail:
                print(f"  {line}", file=sys.stderr, flush=True)
            alive = android.shell("pidof", PACKAGE).strip()
            print(f"client process: {alive or 'not running'}",
                  file=sys.stderr, flush=True)
        except Exception as exc:  # noqa: BLE001 - diagnostics must not mask the failure
            print(f"could not collect the client state: {exc}",
                  file=sys.stderr, flush=True)
        raise
    finally:
        if viewer is not None:
            await viewer.close()
        android.close()
        host.stop()
        if not os.environ.get("MOLINK_PROBE_KEEP"):
            shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"ANDROID VIEWER PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("ANDROID VIEWER PROBE: PASS")
    return 0


def selftest() -> int:
    """Pure checks: which rung orders and `/api/stats` rows are accepted."""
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

    swapped_lines = [
        "INFO video.encoder codec=vp9-stream kbps=6000 backend=x11-shm :: built",
        "INFO video.encoder codec=vp8-stream kbps=6000 :: built secondary",
        "INFO video.encoder codec=vp8-stream kbps=6000 backend=x11-shm :: promoted",
        "INFO video.encoder action=rebuild reason=codec codec=vp9-stream "
        "kbps=5100 backend=x11-shm",
        "INFO video.encoder codec=vp9-stream kbps=5100 backend=x11-shm :: switched",
        "INFO video.encoder codec=vp8-stream kbps=4334 :: built secondary",
    ]
    direct_lines = [
        "INFO video.encoder codec=vp9-stream kbps=6000 backend=x11-shm :: built",
        "INFO video.encoder codec=vp8-stream kbps=6000 :: built secondary",
    ]
    check(primary_swapped_to(swapped_lines, "vp8", "vp9")
          and not primary_swapped_to(direct_lines, "vp9", "vp8"),
          "the swap is read from the rebuild + switched lines")
    check(secondary_encoder_verdict(swapped_lines, "vp8", "vp9")[0],
          "the swapped order passes the secondary encoder verdict")
    check(secondary_encoder_verdict(direct_lines, "vp9", "vp8")[0],
          "the direct order passes the secondary encoder verdict")
    check(not secondary_encoder_verdict(direct_lines, "vp8", "vp9")[0],
          "a missing secondary encoder is refused")

    def rows(*codes: str) -> list[dict]:
        return [{"stream_codec": codec, "stream_frames": 8,
                 "stream_bytes": 1024} for codec in codes]

    ok, detail = final_rung_verdict(rows("vp9", "vp8"), "vp9", "vp8", False)
    check(ok and "different rungs" in detail,
          "the direct order accepts both rungs in /api/stats")
    ok, detail = final_rung_verdict(rows("vp9", "vp9"), "vp8", "vp9", True)
    check(ok and "swapped primary" in detail,
          "the swapped order accepts both sessions on the new primary")
    ok, _ = final_rung_verdict(rows("vp8", "vp9"), "vp8", "vp9", True)
    check(ok, "the swapped order still accepts a WebView on the demoted rung")
    check(not final_rung_verdict(rows("vp9", "vp9"), "vp8", "vp9", False)[0],
          "one rung for both is refused when the primary never moved")
    check(not final_rung_verdict(rows("vp8", "vp8"), "vp8", "vp9", True)[0],
          "a missing second-viewer rung is refused even after a swap")
    check(not final_rung_verdict(rows("vp9", "h264"), "vp8", "vp9", True)[0],
          "a rung outside the two viewers' set is refused")
    check(not final_rung_verdict(rows("vp9"), "vp8", "vp9", True)[0],
          "a single session row is refused")

    # A dropped devtools socket (seen on main as ConnectionClosedError inside
    # FRAME_AGES_JS) must re-attach to the page target and replay the eval.
    class _FakeWs:
        def __init__(self) -> None:
            self.closed = 0

        async def close(self) -> None:
            self.closed += 1

    class _FakeCdp:
        def __init__(self, script: list) -> None:
            self.script = list(script)
            self.ws = _FakeWs()

        async def eval(self, expression: str):
            item = self.script.pop(0)
            if isinstance(item, BaseException):
                raise item
            return item

    class _FakeAndroid:
        def __init__(self) -> None:
            self.calls = 0

        def devtools_url(self) -> str:
            self.calls += 1
            return f"ws://devtools/page/{self.calls}"

    def dropped() -> ConnectionClosedError:
        return ConnectionClosedError(None, None)

    async def fake_reattach_case() -> None:
        android = _FakeAndroid()
        opened: list[str] = []
        sockets = [_FakeCdp([dropped()]), _FakeCdp([7])]

        async def opener(url: str):
            opened.append(url)
            return sockets.pop(0)

        view = WebViewDevtools(android, opener=opener, retry_delay=0.0)
        await view.attach()
        value = await view.eval("1 + 1")
        check(value == 7 and view.attaches == 2 and android.calls == 2
              and not sockets
              and opened == ["ws://devtools/page/1", "ws://devtools/page/2"],
              "a closed devtools socket re-attaches and replays the eval")

        android = _FakeAndroid()

        async def failing(url: str):
            return _FakeCdp([dropped()])

        view = WebViewDevtools(android, opener=failing, retry_delay=0.0)
        await view.attach()
        raised = False
        try:
            await view.eval("1 + 1")
        except ConnectionClosed:
            raised = True
        check(raised and view.attaches == 3,
              "a socket that keeps closing fails after the re-attach limit "
              "(3 attaches)")

        android = _FakeAndroid()

        async def healthy(url: str):
            return _FakeCdp([5])

        view = WebViewDevtools(android, opener=healthy, retry_delay=0.0)
        await view.attach()
        value = await view.eval("1 + 1")
        check(value == 5 and view.attaches == 1 and android.calls == 1,
              "a healthy socket is not re-attached")

    async def real_socket_case() -> None:
        connections = {"count": 0}

        async def handler(ws) -> None:
            connections["count"] += 1
            if connections["count"] == 1:
                first = json.loads(await ws.recv())
                await ws.send(json.dumps({"id": first["id"], "result": {}}))
                # The page target went away mid-eval: drop the socket.
                await ws.close()
                return
            async for raw in ws:
                message = json.loads(raw)
                if message.get("method") == "Runtime.evaluate":
                    reply = {"id": message["id"],
                             "result": {"result": {"type": "number", "value": 41}}}
                else:
                    reply = {"id": message["id"], "result": {}}
                await ws.send(json.dumps(reply))

        async with websockets.serve(handler, "127.0.0.1", 0) as server:
            port = next(iter(server.sockets)).getsockname()[1]

            class _LocalAndroid:
                def devtools_url(self) -> str:
                    return f"ws://127.0.0.1:{port}/devtools/page/1"

            view = WebViewDevtools(_LocalAndroid(), retry_delay=0.05)
            await view.attach()
            value = await view.eval("1 + 1")
            await view.close()
            check(value == 41 and view.attaches == 2
                  and connections["count"] == 2,
                  "a dropped devtools websocket is followed to a new connection")

    asyncio.run(fake_reattach_case())
    asyncio.run(real_socket_case())

    if failures:
        print(f"android viewer probe self-test: FAIL ({checks} checks, "
              f"{failures} failed)", file=sys.stderr)
        return 1
    print(f"android viewer probe self-test: PASS ({checks} checks)")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--apk",
                        default="mobile/android/app/build/outputs/apk/debug/app-debug.apk")
    parser.add_argument("--adb", default=None)
    parser.add_argument("--serial", default=None)
    parser.add_argument("--out", default="android-viewer.png")
    parser.add_argument("--capture-fps", type=int, default=30)
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--timeout", type=float, default=25.0)
    parser.add_argument("--display", default="",
                        help="X display for the X11 capture (default: $DISPLAY, then :99)")
    parser.add_argument("--self-test", action="store_true",
                        help="check the rung verdict helpers on synthetic data, no core")
    args = parser.parse_args()
    if args.self_test:
        sys.exit(selftest())
    if not Path(args.apk).exists():
        sys.exit(f"APK not found: {args.apk}")
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
