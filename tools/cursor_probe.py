#!/usr/bin/env python3
"""Measure how often the host publishes the remote pointer's position.

The remote cursor is drawn by the page from `cursor` / `cursor-position`
messages, and the pointer is not part of the captured picture: the host reads
it separately. That cadence used to be tied to screen grabs, so a desktop with
nothing to redraw moved the viewer's cursor at the rate of the idle sampler
(about ten steps a second). This probe measures the number the viewer actually
sees instead of the interval written in the code:

  * start a real core on the given X display with `show_remote_cursor=1`;
  * connect as a viewer that pulls a frame at the host's frame rate, which is
    what makes the host run its per-frame cursor publish;
  * warp the pointer across the screen from a second X client, which is the
    same thing a local user's mouse does, and stamp every position message the
    viewer receives;
  * report positions per second, distinct positions per second and the widest
    gap between two positions.

The pointer can only be moved where an X server is reachable, so run it under
`xvfb-run -a` or on a spare display:

    xvfb-run -a python3 tools/cursor_probe.py --core backend/build/molink-core
    python3 tools/cursor_probe.py --self-test

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It still reads the host diagnostic log for the carrier the
session actually used, prints `  transport websocket|webtransport` and fails
when the log recorded no session at all -- a report that does not say which
path it exercised cannot be read as coverage of either.

Exit code 0 means the viewer received at least --min-rate positions per second
(default 20) while the pointer moved; 1 means the cadence is too coarse, and
the failure line carries the measured rate and the widest gap.
"""

from __future__ import annotations

import argparse
import asyncio
import ctypes
import ctypes.util
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above

NO_CODE = "cursorprobe0c0ffee5a5a5a5a5a5"
DISPLAY_SIZE = (1280, 800)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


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
                # The only reason to run this probe: the viewer asks the host
                # for the remote pointer instead of drawing its own.
                "show_remote_cursor=1",
                "long_term_code=" + NO_CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(self, binary: str, workdir: Path, capture_fps: int) -> None:
        self.binary = binary
        self.workdir = workdir
        self.capture_fps = capture_fps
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
            }
        )
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host",
                "127.0.0.1",
                "--port",
                str(self.port),
                "--no-input",
                "--no-clipboard",
                "--capture-fps",
                str(self.capture_fps),
                "--print-ready",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdout is not None
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            line = self.proc.stdout.readline()
            if not line:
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

    def session_url(self) -> str:
        scheme = self.ready.get("session_scheme", "ws")
        host = self.ready.get("host", "127.0.0.1")
        if host in ("", "0.0.0.0", "::", "[::]"):
            host = "127.0.0.1"
        endpoint = self.ready.get("session_endpoint", "/ws/session")
        return f"{scheme}://{host}:{self.port}{endpoint}"

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


class Pointer:
    """A second X client that warps the pointer, standing in for a local user."""

    def __init__(self) -> None:
        library = ctypes.util.find_library("X11")
        if library is None:
            sys.exit("libX11 is missing; this probe needs an X client library")
        self.x11 = ctypes.CDLL(library)
        self.x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        self.x11.XOpenDisplay.restype = ctypes.c_void_p
        self.x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        self.x11.XDefaultRootWindow.restype = ctypes.c_ulong
        self.x11.XWarpPointer.argtypes = [
            ctypes.c_void_p,
            ctypes.c_ulong,
            ctypes.c_ulong,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_uint,
            ctypes.c_uint,
            ctypes.c_int,
            ctypes.c_int,
        ]
        self.x11.XFlush.argtypes = [ctypes.c_void_p]
        self.x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
        self.display = self.x11.XOpenDisplay(None)
        if not self.display:
            sys.exit("cannot open the X display this probe runs on")
        self.root = self.x11.XDefaultRootWindow(self.display)

    def warp(self, x: int, y: int) -> None:
        self.x11.XWarpPointer(self.display, 0, self.root, 0, 0, 0, 0, x, y)
        self.x11.XFlush(self.display)

    def close(self) -> None:
        self.x11.XCloseDisplay(self.display)


async def sweep(pointer: Pointer, stop: asyncio.Event, hz: float,
                width: int, height: int) -> None:
    """Move the pointer along a line across the screen at a steady rate."""
    steps = max(60, int(width * 0.6))
    interval = 1.0 / hz
    index = 0
    while not stop.is_set():
        step = index % (steps * 2)
        x = 40 + (step if step < steps else steps * 2 - step)
        y = 60 + (index * 3) % max(1, height - 120)
        pointer.warp(x, y)
        index += 1
        try:
            await asyncio.wait_for(stop.wait(), timeout=interval)
            return
        except asyncio.TimeoutError:
            continue


async def pull_frames(ws, stop: asyncio.Event, hz: float) -> None:
    """Ask for a frame at a steady rate, which is what makes the host publish
    the cursor: `maybe_send_cursor` rides the same reply as the picture."""
    interval = 1.0 / hz
    while not stop.is_set():
        try:
            await ws.send(json.dumps({"type": "request-frame"}))
        except Exception:  # noqa: BLE001 - the reader reports the close
            return
        try:
            await asyncio.wait_for(stop.wait(), timeout=interval)
            return
        except asyncio.TimeoutError:
            continue


async def watch(core: Core, token: str, seconds: float, poll_hz: float) -> dict:
    positions: list[tuple[float, int, int, bool]] = []
    shapes = 0
    welcome: dict = {}
    hello = {
        "type": "hello",
        "intent": "desktop",
        "name": "cursor-probe",
        "token": token,
        "video_push": False,
        "tile_deflate": True,
        "clipboard_pull": False,
    }
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        await ws.send(json.dumps(hello))
        loop = asyncio.get_running_loop()
        start = loop.time()
        end = start + seconds
        pointer = Pointer()
        stop = asyncio.Event()
        mover = asyncio.create_task(
            sweep(pointer, stop, poll_hz, DISPLAY_SIZE[0], DISPLAY_SIZE[1])
        )
        puller = asyncio.create_task(pull_frames(ws, stop, min(poll_hz, 60.0)))
        try:
            while loop.time() < end:
                try:
                    message = await asyncio.wait_for(ws.recv(), timeout=0.05)
                except asyncio.TimeoutError:
                    continue
                if isinstance(message, bytes):
                    continue
                try:
                    parsed = json.loads(message)
                except ValueError:
                    continue
                kind = parsed.get("type")
                if kind == "welcome":
                    welcome = parsed
                elif kind == "cursor":
                    shapes += 1
                elif kind == "cursor-position":
                    positions.append(
                        (
                            loop.time() - start,
                            int(parsed.get("x") or 0),
                            int(parsed.get("y") or 0),
                            parsed.get("visible", True) is not False,
                        )
                    )
                elif kind == "error":
                    raise RuntimeError(f"host error: {parsed}")
        finally:
            stop.set()
            await mover
            await puller
            pointer.close()
    return {"positions": positions, "shapes": shapes, "welcome": welcome,
            "seconds": seconds}


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect; expected websocket or "
        "webtransport)"
    )


def selftest() -> int:
    """The carrier reading, on synthetic host log lines (no core)."""
    failures: list[str] = []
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
    checks = [
        ("WebSocket-only log",
         session_transport(ws_only) == "websocket"),
        ("log with a WebTransport session.connect",
         session_transport(with_wt) == "webtransport"),
        ("a recorded carrier is accepted",
         transport_problem("websocket") is None
         and transport_problem("webtransport") is None),
        ("a missing carrier is refused",
         transport_problem(None) is not None),
        ("an unknown carrier is refused",
         transport_problem("unknown") is not None),
    ]
    with tempfile.TemporaryDirectory(prefix="cursor-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text("\n".join(ws_only) + "\n")
        checks.append(("a log without session lines has no carrier",
                       not host_session_seen(empty)))
        checks.append(("a log with a session.connect has a carrier",
                       host_session_seen(seen)))
    for name, passed in checks:
        if not passed:
            failures.append(name)
    if failures:
        for failure in failures:
            print(f"SELF-TEST FAILED: {failure}")
        return 1
    print(f"cursor probe self-test: {len(checks)} checks passed")
    return 0


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-cursor-"))
    core = Core(args.core, workdir, args.fps)
    try:
        core.start()
        token = core.ready.get("token", "")
        if not token:
            sys.exit("the ready line carried no session token")
        result = await watch(core, token, args.seconds, args.poll_hz)
        capture = core.ready.get("capture")
    finally:
        core.stop()

    carrier = (session_transport(host_log_lines(core.logs))
               if host_session_seen(core.logs) else None)

    positions = result["positions"]
    seconds = result["seconds"]
    visible = [p for p in positions if p[3]]
    distinct = {(p[1], p[2]) for p in visible}
    rate = len(positions) / seconds if seconds else 0.0
    distinct_rate = len(distinct) / seconds if seconds else 0.0
    gaps = [
        positions[i + 1][0] - positions[i][0] for i in range(len(positions) - 1)
    ]
    widest = max(gaps) * 1000.0 if gaps else 0.0
    first = positions[0] if positions else None
    last = positions[-1] if positions else None

    print(f"core ready  port={core.port}  capture={capture}")
    print(f"  transport {carrier or 'unknown'}")
    print(
        f"pointer: {len(positions)} positions over {seconds:.1f}s "
        f"({rate:.1f}/s), {len(distinct)} distinct ({distinct_rate:.1f}/s), "
        f"shapes={result['shapes']}"
    )
    if first and last:
        print(
            f"span: first ({first[1]},{first[2]}) at {first[0] * 1000:.0f} ms, "
            f"last ({last[1]},{last[2]}) at {last[0] * 1000:.0f} ms, "
            f"widest gap {widest:.0f} ms"
        )

    payload = {
        "version": core.ready.get("version"),
        "capture": capture,
        "seconds": seconds,
        "positions": len(positions),
        "positions_per_second": round(rate, 2),
        "distinct_per_second": round(distinct_rate, 2),
        "shapes": result["shapes"],
        "widest_gap_ms": round(widest, 1),
    }
    if args.json:
        Path(args.json).write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n")

    problem = transport_problem(carrier)
    if problem:
        print(f"FAIL: {problem}", file=sys.stderr)
        return 1
    if rate < args.min_rate:
        print(
            f"FAIL: the viewer saw {rate:.1f} positions/s, below "
            f"{args.min_rate:.1f}/s (widest gap {widest:.0f} ms)",
            file=sys.stderr,
        )
        return 1
    print(f"ok: carrier recorded: {carrier}")
    print(f"PASS: {rate:.1f} positions/s >= {args.min_rate:.1f}/s")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--fps", type=int, default=30, help="host capture fps")
    parser.add_argument(
        "--poll-hz", type=float, default=30.0, help="viewer request-frame rate"
    )
    parser.add_argument(
        "--min-rate", type=float, default=20.0, help="positions/s the viewer must see"
    )
    parser.add_argument("--json", default="", help="write the numbers to this file")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier reading on synthetic host logs, no core")
    args = parser.parse_args(argv)
    if args.self_test:
        return selftest()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
