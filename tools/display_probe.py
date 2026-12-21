#!/usr/bin/env python3
"""End-to-end check of monitor enumeration and the `display` switch (M4).

The host has a single capture target, and every viewer on that host shares it.
That makes a manual switch a host-wide event: the viewer that asked must get an
acknowledgement and a keyframe of the new monitor, and every other viewer must
hear about the new index so its selector and canvas do not go stale.

The probe drives exactly that, over the real session protocol:

  * start a host that publishes several monitors,
  * connect two desktop viewers and compare `welcome.displays` and
    `welcome.display_index` on both,
  * assert the first pushed frame matches the monitor being captured,
  * send `{"type":"display","index":N}` from viewer A and require:
      - an ack with the new index,
      - a `display` broadcast with the same index on viewer B,
      - a frame whose reported screen size is the new monitor's, and whose
        first picture after the switch is a keyframe,
  * switch back and require the same for the original monitor, so the test
    cannot pass on a one-way implementation.

Two sources are supported:

  `--source synthetic` (default) starts the core with `--no-capture
  --synthetic-displays N`; the synthetic source publishes N differently sized
  monitors, so the whole path runs anywhere, including a headless runner. That
  source also accepts a count in `$MOLINK_SYNTHETIC_HOTPLUG_FILE`, which the
  probe rewrites to unplug the captured monitor and check the hotplug
  broadcast and fallback to the primary monitor.

  `--source x11` uses the real X11 backend and splits the running X server's
  framebuffer into N monitors with `xrandr --setmonitor`. The monitors it
  creates are deleted on the way out, whether the run passed or not. This is
  the acceptance run on a real machine.

Usage:
    python3 tools/display_probe.py --core build/molink-core --workdir /tmp/display
    python3 tools/display_probe.py --core build/molink-core --workdir /tmp/display \
        --source x11 --display :0
    python3 tools/display_probe.py --self-test

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It still reads the host diagnostic log for the carrier the
session actually used, prints `  transport websocket|webtransport` in the
summary and fails when the log recorded no session at all -- a report that
does not say which path it exercised cannot be read as coverage of either.

Exit code is non-zero as soon as an assertion fails; every step prints one
`ok:` line with the observed value.
"""

from __future__ import annotations

import argparse
import asyncio
from contextlib import AsyncExitStack
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

import websockets

sys.path.insert(0, str(Path(__file__).resolve().parent))

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above

FAILURES: list[str] = []

# MOLK packet header (frame_packet.h): magic, version, type, flags, session,
# seq, ts_us, payload_len, reserved.
PACKET_HEADER_SIZE = 32
PACKET_TYPE_FRAME = 0x02
PACKET_FLAG_KEYFRAME = 1 << 0
FRAME_FLAG_KEYFRAME = 1 << 0


def check(condition: bool, message: str) -> bool:
    if condition:
        print(f"ok: {message}", flush=True)
    else:
        print(f"FAIL: {message}", file=sys.stderr, flush=True)
        FAILURES.append(message)
    return condition


def core_state(core: subprocess.Popen) -> str:
    """Whether the host process is still alive, for a failure line."""
    code = core.poll()
    return "still running" if code is None else f"exited with code {code}"


def print_core_tail(workdir: str, lines: int = 20) -> None:
    """Copy the end of the host log into the failure output.

    The CI log is the only thing a later read sees: the work directory lives on
    the runner, so a timeout with no host context leaves the cause unknown.
    """
    try:
        with open(os.path.join(workdir, "core.log"), "r", encoding="utf-8",
                  errors="replace") as log:
            tail = log.readlines()[-lines:]
    except OSError:
        return
    for line in tail:
        print(f"  | {line.rstrip()}", flush=True)


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def http_json(port: int, path: str, timeout: float = 5.0, token: str = ""):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_for_host(port: int, deadline: float) -> bool:
    while time.time() < deadline:
        try:
            http_json(port, "/healthz", timeout=1.0)
            return True
        except Exception:
            time.sleep(0.2)
    return False


def parse_frame(packet: bytes) -> dict | None:
    """Screen size and keyframe flag of one pushed frame packet."""
    if len(packet) < PACKET_HEADER_SIZE + 16:
        return None
    if packet[:4] != b"MOLK" or packet[5] != PACKET_TYPE_FRAME:
        return None
    flags = struct.unpack_from("<H", packet, 6)[0]
    payload_len = struct.unpack_from("<I", packet, 24)[0]
    if payload_len < 16 or len(packet) < PACKET_HEADER_SIZE + payload_len:
        return None
    frame_flags = packet[PACKET_HEADER_SIZE + 7]
    screen_w, screen_h = struct.unpack_from("<HH", packet, PACKET_HEADER_SIZE + 8)
    return {
        "width": screen_w,
        "height": screen_h,
        "keyframe": bool(flags & PACKET_FLAG_KEYFRAME)
        or bool(frame_flags & FRAME_FLAG_KEYFRAME),
    }


class Viewer:
    """One desktop viewer that records welcomes, display messages and frames."""

    def __init__(self, port: int, code: str, name: str) -> None:
        self.port = port
        self.code = code
        self.name = name
        self.ws = None
        self.welcome: dict = {}
        self.displays: list[dict] = []
        self.display_messages: list[dict] = []
        self.frames: list[dict] = []
        self.errors: list[str] = []
        self._task = None
        self._wake = asyncio.Event()

    async def __aenter__(self) -> "Viewer":
        url = f"ws://127.0.0.1:{self.port}/ws/session?token={self.code}"
        self.ws = await websockets.connect(url, max_size=None, open_timeout=10)
        await self.ws.send(json.dumps({
            "type": "hello",
            "name": self.name,
            "intent": "desktop",
            "video_push": True,
            "channels": ["video"],
        }))
        self._task = asyncio.create_task(self._read())
        return self

    async def __aexit__(self, *exc) -> None:
        if self._task:
            self._task.cancel()
            try:
                await self._task
            except (asyncio.CancelledError, Exception):
                pass
        if self.ws:
            await self.ws.close()

    async def _read(self) -> None:
        async for message in self.ws:
            if isinstance(message, (bytes, bytearray)):
                frame = parse_frame(bytes(message))
                if frame:
                    self.frames.append(frame)
                    self._wake.set()
                continue
            try:
                data = json.loads(message)
            except Exception:
                continue
            kind = data.get("type")
            if kind == "welcome":
                self.welcome = data
                self.displays = list(data.get("displays") or [])
            elif kind == "display":
                self.display_messages.append(data)
            elif kind == "error":
                self.errors.append(f"{data.get('code')}: {data.get('message')}")
            self._wake.set()

    async def send(self, message: dict) -> None:
        await self.ws.send(json.dumps(message))

    async def wait_welcome(self, timeout: float) -> bool:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.welcome or self.errors:
                return bool(self.welcome)
            try:
                await asyncio.wait_for(self._wake.wait(), timeout=0.2)
            except asyncio.TimeoutError:
                pass
            self._wake.clear()
        return bool(self.welcome)

    async def wait_frame(self, width: int, timeout: float,
                         start: int = 0) -> dict | None:
        """First frame at @p width seen after index @p start.

        The list is append-only, so @p start is a snapshot taken before the
        action under test: matching an older frame would let a switch that
        never happened pass on a leftover picture from the same monitor.
        """
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for frame in self.frames[start:]:
                if frame["width"] == width:
                    return frame
            try:
                await asyncio.wait_for(self._wake.wait(), timeout=0.2)
            except asyncio.TimeoutError:
                pass
            self._wake.clear()
        return None

    async def wait_display(self, index: int, timeout: float,
                           start: int = 0, width: int | None = None,
                           height: int | None = None) -> dict | None:
        """First display message at @p index seen after index @p start.

        The layout poll runs on its own tick, so the broadcast for the
        previous change can still be in flight when @p start is taken. When
        the caller knows the geometry it is waiting for, passing @p width /
        @p height skips those stale messages instead of matching the first
        message with the right index.
        """
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for message in self.display_messages[start:]:
                if message.get("index") != index:
                    continue
                if width is not None and message.get("width") != width:
                    continue
                if height is not None and message.get("height") != height:
                    continue
                return message
            try:
                await asyncio.wait_for(self._wake.wait(), timeout=0.2)
            except asyncio.TimeoutError:
                pass
            self._wake.clear()
        return None


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect; expected websocket or "
        "webtransport)"
    )


def self_test() -> int:
    """The carrier reading and frame parsing, on synthetic input (no core)."""
    failures = 0

    def expect(condition: bool, name: str) -> None:
        nonlocal failures
        if condition:
            print(f"  ok: {name}")
        else:
            failures += 1
            print(f"SELF-TEST FAILED: {name}")

    ws_only = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    with_wt = ws_only + [
        "2026-12-20T08:00:00.200+08:00 INFO session.connect peer=webtransport "
        "port=0 proto=webtransport path=direct",
    ]
    expect(session_transport(ws_only) == "websocket", "WebSocket-only log")
    expect(session_transport(with_wt) == "webtransport",
           "log with a WebTransport session.connect")
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="display-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text("\n".join(ws_only) + "\n")
        expect(not host_session_seen(empty),
               "a log without session lines has no carrier")
        expect(host_session_seen(seen),
               "a log with a session.connect has a carrier")

    header = bytearray(PACKET_HEADER_SIZE)
    header[0:4] = b"MOLK"
    header[4] = 1
    header[5] = PACKET_TYPE_FRAME
    struct.pack_into("<H", header, 6, PACKET_FLAG_KEYFRAME)
    struct.pack_into("<I", header, 24, 16)
    payload = bytearray(16)
    payload[7] = FRAME_FLAG_KEYFRAME
    struct.pack_into("<HH", payload, 8, 1280, 720)
    frame = parse_frame(bytes(header + payload))
    expect(frame is not None and frame["width"] == 1280
           and frame["height"] == 720 and frame["keyframe"],
           "a 1280x720 keyframe packet parses to its screen size")
    expect(parse_frame(b"NOPE" + bytes(header[4:] + payload)) is None,
           "a packet without the MOLK magic is ignored")

    # The X11 source splits the real screen with `xrandr --setmonitor`; the
    # default splitter used to hand common 1920 px / 2560 px screens two
    # equal-width monitors, which the probe then rejected as indistinguishable.
    for total, count in ((1920, 2), (2560, 2), (1280, 2), (1366, 2),
                         (1920, 3), (3840, 2), (400, 2)):
        widths = split_monitor_widths(total, count)
        expect(len(widths) == count and sum(widths) == total
               and len(set(widths)) == count and min(widths) > 0,
               f"{total}px splits into {count} distinct monitors "
               f"({widths})")
    expect(split_monitor_widths(1920, 2) == [952, 968],
           "the 1920px split is [952, 968], not the old [960, 960]")

    class FakeMonitors(X11Monitors):
        """Xvfb-shaped xrandr: one 1920x1080 automatic monitor."""

        def __init__(self) -> None:
            super().__init__(":0", 2)
            self.setmonitor: list[tuple[str, ...]] = []

        def _run(self, *args: str) -> str:
            if args[0] == "--listmonitors":
                return ("Monitors: 1\n"
                        " 0: +*screen 1920/508x1080/286+0+0  screen\n")
            if args[0] == "--setmonitor":
                self.setmonitor.append(args[1:])
                return ""
            return ""

    fake = FakeMonitors()
    monitors = fake.create()
    expect([m["width"] for m in monitors] == [952, 968],
           "xrandr create() publishes distinct 952 / 968 widths for 1920px")
    expect([m["x"] for m in monitors] == [0, 952],
           "the second virtual monitor starts where the first ends")
    expect(len(fake.setmonitor) == 2
           and fake.setmonitor[0][1].startswith("952/300x1080/340+0+0")
           and fake.setmonitor[1][1].startswith("968/300x1080/340+952+0"),
           "the setmonitor commands carry the distinct geometry and offsets")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


def start_core(core: str, workdir: str, port: int, extra: list[str],
               env_overrides: dict) -> subprocess.Popen:
    env = dict(os.environ)
    env["MOLINK_CONFIG_DIR"] = workdir
    env.update(env_overrides)
    args = [
        core,
        "--port", str(port),
        "--quic-port", str(port + 1),
        "--tcp-data-port", str(port + 2),
        "--udp-port", str(port + 3),
        "--http3-port", str(port + 4),
        "--no-input",
        "--no-clipboard",
        "--print-ready",
    ] + extra
    web_root = os.path.join(os.path.dirname(core), "web")
    if os.path.isdir(web_root):
        args += ["--web-root", web_root]
    log = open(os.path.join(workdir, "core.log"), "wb")
    return subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT)


def split_monitor_widths(width: int, count: int) -> list[int]:
    """Split a framebuffer @p width into @p count strips of distinct widths.

    The strips have to differ, otherwise a switch between monitors is
    invisible in the frame size and the probe's own distinct-width check
    cannot tell the monitors apart. The previous splitter rounded each share
    down to a multiple of 8 and handed the rest to the last strip, so a
    1920 px screen produced two 960 px monitors (and a 2560 px screen two
    1280 px ones). Stepping every strip but the last down by one 8 px cell
    keeps them on the same grid and still lands the remainder on the last.
    """
    if count <= 0:
        raise ValueError("monitor count must be positive")
    share = (width // count) // 8 * 8
    if share <= 8 * count:
        raise ValueError(f"screen {width}px is too small for {count} monitors")
    widths = [share - 8 * (count - 1 - index) for index in range(count - 1)]
    widths.append(width - sum(widths))
    return widths


class X11Monitors:
    """Split the running X screen into N monitors, then take them away again."""

    def __init__(self, display: str, count: int) -> None:
        self.display = display
        self.count = count
        self.names: list[str] = []

    def _run(self, *args: str) -> str:
        env = dict(os.environ)
        env["DISPLAY"] = self.display
        result = subprocess.run(["xrandr", *args], env=env, text=True,
                                capture_output=True, timeout=10)
        if result.returncode != 0:
            raise RuntimeError(f"xrandr {' '.join(args)}: {result.stderr.strip()}")
        return result.stdout

    def geometry(self) -> tuple[int, int]:
        for line in self._run("--listmonitors").splitlines():
            match = re.search(r"(\d+)/\d+x(\d+)/\d+\+\d+\+\d+", line)
            if match:
                return int(match.group(1)), int(match.group(2))
        raise RuntimeError("xrandr reported no monitors")

    def create(self) -> list[dict]:
        """Publish N monitors of different widths; returns their geometry."""
        width, height = self.geometry()
        if width < self.count * 200:
            raise RuntimeError(f"screen {width}x{height} is too small for "
                               f"{self.count} monitors")
        # The first strip keeps the server's output; the rest are bare monitor
        # objects on the same framebuffer. The widths deliberately differ, so a
        # switch is visible in the frame size alone.
        widths = split_monitor_widths(width, self.count)

        output = ""
        for line in self._run("--listmonitors").splitlines():
            match = re.search(r"\+\S+\s+(\S+)$", line.strip())
            if match:
                output = match.group(1)
                break

        monitors = []
        x = 0
        for index, strip in enumerate(widths):
            name = f"molink-probe-{index}"
            self.names.append(name)
            outputs = output if index == 0 and output else "none"
            self._run("--setmonitor", name,
                      f"{strip}/300x{height}/340+{x}+0", outputs)
            monitors.append({"name": name, "x": x, "width": strip,
                             "height": height})
            x += strip
        return monitors

    def remove(self) -> None:
        for name in self.names:
            try:
                self._run("--delmonitor", name)
            except Exception:
                pass
        self.names.clear()


async def run(args) -> int:
    workdir = os.path.abspath(args.workdir)
    if os.path.isdir(workdir) and not args.keep:
        shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)

    port = free_port()
    monitors: list[dict] = []
    x11: X11Monitors | None = None
    extra: list[str] = []
    env_overrides: dict[str, str] = {}
    if args.source == "x11":
        display = args.display or os.environ.get("DISPLAY", ":0")
        x11 = X11Monitors(display, args.monitors)
        monitors = x11.create()
        print(f"x11: split {display} into {len(monitors)} monitors: " +
              ", ".join(f"{m['name']} {m['width']}x{m['height']}+{m['x']}+0"
                        for m in monitors), flush=True)
        env_overrides["DISPLAY"] = display
        env_overrides["XDG_SESSION_TYPE"] = "x11"
        env_overrides.pop("WAYLAND_DISPLAY", None)
    else:
        extra = ["--no-capture", "--synthetic-displays", str(args.monitors)]
        hotplug_file = os.path.join(workdir, "hotplug")
        env_overrides["MOLINK_SYNTHETIC_HOTPLUG_FILE"] = hotplug_file

    logs_dir = os.path.join(workdir, "logs")
    os.makedirs(logs_dir, exist_ok=True)
    env_overrides["MOLINK_DIAG_LOG_DIR"] = logs_dir

    core = None
    try:
        core = start_core(args.core, workdir, port, extra, env_overrides)
        deadline = time.time() + args.timeout
        if not wait_for_host(port, deadline):
            print(f"FAIL: host did not answer /healthz (log: "
                  f"{os.path.join(workdir, 'core.log')})", file=sys.stderr)
            return 1
        device = http_json(port, "/api/device")
        code = device["code"]["value"]
        # The device token reads loopback-only host endpoints such as
        # /api/stats; it is not a session credential.
        api_token = device.get("token", "")
        # /healthz is unauthenticated and names services.capture, so it answers
        # without reading the host's stdout: the ready line can still be in
        # the core's stdio buffer right after /healthz first answers, which
        # made this check fail on CI runners even though X11 was in use.
        backend = ""
        health = http_json(port, "/healthz")
        services = health.get("services") if isinstance(health, dict) else None
        if isinstance(services, dict):
            backend = services.get("capture", "") or ""
        if not backend:
            # Older cores without services: fall back to the --print-ready
            # JSON line, which avoids the authenticated /api/state on a host
            # nobody has logged into.
            with open(os.path.join(workdir, "core.log"), errors="replace") as log:
                for line in log:
                    line = line.strip()
                    if line.startswith("{") and '"capture"' in line:
                        try:
                            backend = json.loads(line).get("capture", "") or ""
                        except Exception:
                            pass
        print(f"host: capture backend {backend or 'unknown'}", flush=True)
        if args.source == "x11":
            check(backend.startswith("x11"), f"X11 capture backend in use ({backend})")

        async with AsyncExitStack() as stack:
            a = await stack.enter_async_context(Viewer(port, code, "display-a"))
            # The verification code is single-use: the host rotates it after the
            # first successful hello, so the second viewer needs the current one.
            code_b = http_json(port, "/api/device")["code"]["value"]
            b = await stack.enter_async_context(Viewer(port, code_b, "display-b"))
            if not check(await a.wait_welcome(args.timeout),
                         "viewer A authenticated") or \
               not check(await b.wait_welcome(args.timeout),
                         "viewer B authenticated"):
                for viewer in (a, b):
                    for error in viewer.errors:
                        print(f"  {error}", file=sys.stderr)
                return 1

            displays_a = a.displays
            displays_b = b.displays
            check(len(displays_a) >= 2,
                  f"welcome.displays lists {len(displays_a)} monitors")
            check(len(displays_b) == len(displays_a),
                  f"both viewers see the same monitor count ({len(displays_b)})")
            check([d.get("name") for d in displays_a]
                  == [d.get("name") for d in displays_b],
                  "both viewers see the same monitor names")
            widths = [int(d.get("width") or 0) for d in displays_a]
            check(len(set(widths)) == len(widths),
                  f"monitors have distinct widths {widths}")
            check(a.welcome.get("display_index") == 0,
                  f"viewer A starts on index {a.welcome.get('display_index')}")
            check(b.welcome.get("display_index") == 0,
                  f"viewer B starts on index {b.welcome.get('display_index')}")

            first = displays_a[0]
            second = displays_a[1]
            frame = await a.wait_frame(int(first["width"]), args.timeout)
            check(frame is not None,
                  f"viewer A receives {first['width']}x{first['height']} frames")
            check((frame or {}).get("keyframe", False),
                  "the first frame of the session is a keyframe")

            # Switch to the second monitor. The ack, the broadcast to the other
            # viewer and the keyframe all have to agree, and all of them are
            # matched only against records that arrive after the request: a
            # leftover frame from the first monitor would otherwise make a
            # switch that never happened look successful.
            started = time.monotonic()
            a_frames, a_msg = len(a.frames), len(a.display_messages)
            b_frames, b_msg = len(b.frames), len(b.display_messages)
            await a.send({"type": "display", "index": 1})
            ack = await a.wait_display(1, args.timeout, a_msg)
            check(ack is not None, "viewer A receives the display ack (index 1)")
            broadcast = await b.wait_display(1, args.timeout, b_msg)
            notified_ms = (time.monotonic() - started) * 1000
            check(broadcast is not None,
                  f"viewer B is told the host switched to index 1 "
                  f"({notified_ms:.0f} ms)"
                  + ("" if broadcast else
                     f" (B saw {b.display_messages})"))
            switched = await a.wait_frame(int(second["width"]), args.timeout,
                                          a_frames)
            elapsed = (time.monotonic() - started) * 1000
            check(switched is not None,
                  f"viewer A gets {second['width']}x{second['height']} after "
                  f"the switch ({elapsed:.0f} ms)")
            check((switched or {}).get("keyframe", False),
                  "the first frame on the new monitor is a keyframe")
            frame_b = await b.wait_frame(int(second["width"]), args.timeout,
                                         b_frames)
            check(frame_b is not None,
                  "viewer B's picture also moves to the new monitor")

            # The statistics panel reads the same host-wide target. A switch
            # that moves the viewers but leaves /api/stats on the old index
            # would make the panel lie about what is being captured.
            stats_display = (http_json(port, "/api/stats", token=api_token)
                             .get("display") or {})
            check(stats_display.get("current") == 1,
                  f"/api/stats follows the switch (current "
                  f"{stats_display.get('current')})")
            check(stats_display.get("width") == int(second["width"]),
                  f"/api/stats reports the new monitor width "
                  f"({stats_display.get('width')})")
            check(len(stats_display.get("items") or []) == len(displays_a),
                  f"/api/stats lists the same monitors "
                  f"({len(stats_display.get('items') or [])})")

            # Back to the first monitor: a one-way switch must not pass.
            a_frames, b_msg = len(a.frames), len(b.display_messages)
            back_started = time.monotonic()
            await a.send({"type": "display", "index": 0})
            back = await b.wait_display(0, args.timeout, b_msg)
            back_ms = (time.monotonic() - back_started) * 1000
            check(back is not None,
                  f"viewer B is told the host switched back to index 0 "
                  f"({back_ms:.0f} ms)"
                  + ("" if back else f" (B saw {b.display_messages})"))
            check(await a.wait_frame(int(first["width"]), args.timeout,
                                     a_frames) is not None,
                  f"viewer A gets {first['width']}x{first['height']} again")
            stats_display = (http_json(port, "/api/stats", token=api_token)
                             .get("display") or {})
            check(stats_display.get("current") == 0,
                  f"/api/stats follows the switch back (current "
                  f"{stats_display.get('current')})")
            # Each switch is one host-wide event: a repeated message would
            # ping-pong the selector twice for the same change.
            seen = [m.get("index") for m in b.display_messages]
            check(seen == [1, 0],
                  f"viewer B saw each switch exactly once ({seen})")

            if args.source == "synthetic":
                # Unplug the captured monitor: the selector must move back to
                # the primary panel, both viewers must be told why, the first
                # frame must be a keyframe of the surviving monitor, and the
                # statistics panel must follow the fallback.
                a_frames, a_msg = len(a.frames), len(a.display_messages)
                b_msg = len(b.display_messages)
                await a.send({"type": "display", "index": 1})
                check(await b.wait_display(1, args.timeout, b_msg) is not None,
                      "viewer B sees the monitor selected before the hotplug")
                check(await a.wait_frame(int(second["width"]), args.timeout,
                                         a_frames) is not None,
                      "viewer A captures the second monitor before the hotplug")
                a_frames, a_msg = len(a.frames), len(a.display_messages)
                b_msg = len(b.display_messages)
                hotplug_started = time.monotonic()
                with open(hotplug_file, "w", encoding="utf-8") as control:
                    control.write("1\n")
                hotplug = None
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    for message in b.display_messages[b_msg:]:
                        if (message.get("reason") == "hotplug"
                                and message.get("index") == 0):
                            hotplug = message
                            break
                    if hotplug is not None:
                        break
                    await asyncio.sleep(0.05)
                hotplug_ms = (time.monotonic() - hotplug_started) * 1000
                check(hotplug is not None,
                      f"viewer B is told the captured monitor was unplugged "
                      f"and the host fell back to index 0 ({hotplug_ms:.0f} ms)"
                      + ("" if hotplug else
                         f" (B saw {b.display_messages[b_msg:]})"))
                check(len((hotplug or {}).get("displays") or []) == 1,
                      "the hotplug broadcast carries the remaining monitor")
                check((hotplug or {}).get("width") == int(first["width"]),
                      f"the fallback monitor is the primary "
                      f"({(hotplug or {}).get('width')} px)")
                ack_hotplug = await a.wait_display(0, args.timeout, a_msg)
                check(ack_hotplug is not None
                      and ack_hotplug.get("reason") == "hotplug",
                      "viewer A is told about the hotplug fallback")
                fallback = await a.wait_frame(int(first["width"]), args.timeout,
                                              a_frames)
                check(fallback is not None,
                      f"viewer A gets {first['width']}x{first['height']} from "
                      f"the surviving monitor")
                check((fallback or {}).get("keyframe", False),
                      "the first frame after the hotplug is a keyframe")
                stats_display = (http_json(port, "/api/stats", token=api_token)
                                 .get("display") or {})
                check(stats_display.get("current") == 0,
                      f"/api/stats follows the hotplug fallback (current "
                      f"{stats_display.get('current')})")
                check(len(stats_display.get("items") or []) == 1,
                      f"/api/stats lists the remaining monitor "
                      f"({len(stats_display.get('items') or [])})")

            # An out-of-range index must be rejected, not silently accepted.
            await a.send({"type": "display", "index": 99})
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline and not a.errors:
                await asyncio.sleep(0.05)
            check(any("bad_display" in error for error in a.errors),
                  "an unknown monitor index is rejected with bad_display")

        host_logs = Path(logs_dir)
        carrier = (session_transport(host_log_lines(host_logs))
                   if host_session_seen(host_logs) else None)
        print(f"  transport {carrier or 'unknown'}", flush=True)
        problem = transport_problem(carrier)
        if problem:
            print(f"FAIL: {problem}", file=sys.stderr, flush=True)
            FAILURES.append(problem)
        elif not FAILURES:
            print(f"ok: carrier recorded: {carrier}", flush=True)

        print(f"core log: {os.path.join(workdir, 'core.log')}", flush=True)
        return 1 if FAILURES else 0
    finally:
        if FAILURES and core is not None:
            # "the viewer never saw the message" has two very different causes:
            # a host that stopped talking and a host that stopped running. Say
            # which one, and copy the log tail so the CI output alone is enough
            # to tell them apart.
            print(f"core: {core_state(core)}", flush=True)
            print_core_tail(workdir)
        if core is not None:
            core.send_signal(signal.SIGTERM)
            try:
                core.wait(timeout=10)
            except subprocess.TimeoutExpired:
                core.kill()
        if x11 is not None:
            x11.remove()
        if not args.keep and not FAILURES:
            shutil.rmtree(workdir, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", help="path to molink-core")
    parser.add_argument("--workdir")
    parser.add_argument("--source", choices=("synthetic", "x11"),
                        default="synthetic")
    parser.add_argument("--monitors", type=int, default=2,
                        help="number of monitors to publish (default 2)")
    parser.add_argument("--display", default="",
                        help="X display for --source x11 (default $DISPLAY)")
    parser.add_argument("--timeout", type=float, default=20.0)
    parser.add_argument("--keep", action="store_true",
                        help="keep the work directory and the core log")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier reading and frame parsing on "
                             "synthetic input, no core")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.core or not args.workdir:
        parser.error("--core and --workdir are required unless --self-test is given")
    if args.monitors < 2:
        parser.error("--monitors must be at least 2 for a switch to exist")
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
