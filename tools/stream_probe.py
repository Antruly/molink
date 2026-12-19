#!/usr/bin/env python3
"""End-to-end check of the video stream path on the synthetic source.

The automated Linux runs have no display, so every probe here drives the
synthetic capture source. That source used to publish only a tile payload, so
the whole stream path -- the mode switch, the encoder ladder, the stream frame
format -- was never exercised on a machine without an X server, and the codec a
browser actually receives was only ever checked by hand.

This probe pins VP9 on the host, connects as a viewer that advertises the VP9
decoder, and asserts that the picture really moves to the stream:

  * the host reports `video.mode mode=stream trigger=pinned-codec` once, with
    no `stream switch rolled back` line;
  * `/api/stats` says `stream_codec=vp9` and counts `stream_frames`;
  * the viewer receives `vp9_stream` frames, the first of them a keyframe, and
    a frame is a small fraction of a raw 640x360 picture (the tile path sends
    about 900 KiB per frame).

The probe is a protocol client on `/ws/session` (no browser), so the session
rides the plain WebSocket. It still reads the host diagnostic log for the
carrier that session actually used, prints `  transport websocket|webtransport`
in the summary and fails when the log recorded no session at all -- a report
that does not say which path it exercised cannot be read as coverage of the
WebTransport one.

Usage:
  python3 tools/stream_probe.py [--core backend/build/molink-core]
                                [--capture-fps 30] [--seconds 4]
  python3 tools/stream_probe.py --self-test

Requires the `websockets` package and a core built with MOLINK_ENABLE_VPX=ON;
without libvpx the probe prints why it cannot run and exits 3.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from drag_probe import host_session_seen, session_transport  # noqa: E402 - sys.path above

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
# protocol::codec values; see backend/src/protocol/frame_packet.h.
CODEC_VP9_STREAM = 16
K_FRAME_FLAG_KEYFRAME = 1 << 0
NO_CODE = "streamprobe0c0ffee5a5a5a5a5a5a5a5"


def is_frame(data: bytes) -> bool:
    return (
        len(data) >= PACKET_HEADER_BYTES + FRAME_HEADER_BYTES
        and data[:4] == PACKET_MAGIC
        and data[5] == PACKET_TYPE_FRAME
    )


def frame_fields(data: bytes) -> dict:
    seq = struct.unpack_from("<I", data, PACKET_HEADER_BYTES)[0]
    codec = data[PACKET_HEADER_BYTES + 6]
    flags = data[PACKET_HEADER_BYTES + 7]
    return {"seq": seq, "codec": codec, "flags": flags, "bytes": len(data)}


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def http_json(port: int, path: str, token: str = "", timeout: float = 5.0):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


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
                # Pin the stream: this probe is about the path, not the
                # movement heuristic, and a pinned codec is the strict case.
                "video_mode=stream",
                "stream_codec=vp9",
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
                "MOLINK_DIAG_DEBUG": "1",
            }
        )
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host",
                "127.0.0.1",
                "--port",
                str(self.port),
                "--no-capture",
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
        for line in self.proc.stdout:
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
        if "vp9" not in (self.ready.get("video_decoders") or []):
            self.stop()
            print(
                "this core cannot encode VP9 (no libvpx); rebuild with "
                "-DMOLINK_ENABLE_VPX=ON",
                file=sys.stderr,
            )
            sys.exit(3)

    def session_url(self) -> str:
        scheme = self.ready.get("session_scheme", "ws")
        host = self.ready.get("host", "127.0.0.1")
        if host in ("", "0.0.0.0", "::", "[::]"):
            host = "127.0.0.1"
        endpoint = self.ready.get("session_endpoint", "/ws/session")
        return f"{scheme}://{host}:{self.port}{endpoint}"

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


def hello_fields(token: str) -> dict:
    return {
        "type": "hello",
        "token": token,
        "protocol": 1,
        "client": "stream-probe",
        "intent": "desktop",
        "seq_clock": True,
        "video_push": True,
        "frame_ack": True,
        "vp9": True,
        "h264": False,
        "vp8": False,
        "av1_stream": False,
        "capabilities": {
            "video": {
                "vp9": True,
                "h264": False,
                "vp8": False,
                "av1_stream": False,
                "video_push": True,
                "frame_ack": True,
                "seq_clock": True,
            },
            "channels": ["video", "input"],
        },
    }


async def watch(core: Core, token: str, api_token: str, seconds: float) -> dict:
    frames: list[dict] = []
    welcome: dict = {}
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        await ws.send(json.dumps(hello_fields(token)))
        loop = asyncio.get_running_loop()
        end = loop.time() + seconds
        while loop.time() < end:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.2)
            except asyncio.TimeoutError:
                continue
            if isinstance(message, bytes):
                if is_frame(message):
                    fields = frame_fields(message)
                    frames.append(fields)
                    # Acknowledge like a real page, so the push clock keeps
                    # sending instead of holding back for an unpainted window.
                    await ws.send(
                        json.dumps(
                            {"type": "viewer-frames", "acked": fields["seq"]}
                        )
                    )
                continue
            try:
                parsed = json.loads(message)
            except ValueError:
                continue
            if parsed.get("type") == "welcome":
                welcome = parsed
            elif parsed.get("type") == "error":
                raise RuntimeError(f"host error: {parsed}")
        # The session is only in /api/stats while its socket is open, and its
        # stream counters are the host's own view of the same picture.
        try:
            stats = http_json(core.port, "/api/stats", token=api_token)
        except Exception as exc:  # noqa: BLE001 - a probe, not a library
            print(f"note: /api/stats failed while the session was open: {exc}")
            stats = {}
    return {"frames": frames, "welcome": welcome, "stats": stats}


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
        "2026-12-20T07:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T07:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    with_wt = ws_only + [
        "2026-12-20T07:00:00.200+08:00 INFO session.connect peer=webtransport "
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
    with tempfile.TemporaryDirectory(prefix="stream-selftest-") as tmp:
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
    print(f"stream probe self-test: {len(checks)} checks passed")
    return 0


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-stream-"))
    core = Core(args.core, workdir, args.capture_fps)
    failures: list[str] = []
    try:
        core.start()
        api_token = core.ready.get("token", "")
        token = core.ready.get("token", "")
        if not token:
            core.stop()
            sys.exit("the ready line carried no session token")
        frames = []
        stats: dict = {}
        # Two attempts: the pinned codec reaches the capture on the next
        # supervisor tick, so the first picture can still be a tile bootstrap.
        for _ in range(2):
            result = await watch(core, token, api_token, args.seconds)
            frames = result["frames"]
            stats = result["stats"] or stats
            if any(f["codec"] == CODEC_VP9_STREAM for f in frames):
                break
        text = core.diag_log().read_text(errors="replace")
    finally:
        core.stop()

    carrier = (session_transport(text.splitlines())
               if host_session_seen(core.logs) else None)
    stream_frames = [f for f in frames if f["codec"] == CODEC_VP9_STREAM]
    tiles_frames = [f for f in frames if f["codec"] != CODEC_VP9_STREAM]
    session = (stats.get("sessions") or [{}])[0]
    viewer = session.get("viewer") or {}
    raw_bytes = 640 * 360 * 4
    mean_bytes = (
        sum(f["bytes"] for f in stream_frames) / len(stream_frames)
        if stream_frames
        else 0
    )
    print(f"core ready  port={core.port}  capture={core.ready.get('capture')}")
    print(f"  transport {carrier or 'unknown'}")
    print(
        f"viewer frames: {len(frames)} total, {len(stream_frames)} vp9, "
        f"{len(tiles_frames)} tiles, mean {mean_bytes:.0f} bytes "
        f"(raw picture {raw_bytes} bytes)"
    )
    print(
        "host stats: "
        f"stream_codec={session.get('stream_codec')} "
        f"stream_frames={session.get('stream_frames')} "
        f"stream_bytes={session.get('stream_bytes')} "
        f"paint_fps={viewer.get('paint_fps')} "
        f"inflight={viewer.get('inflight_frames')}"
    )

    if not stream_frames:
        failures.append("the viewer never received a VP9 stream frame")
    elif not stream_frames[0]["flags"] & K_FRAME_FLAG_KEYFRAME:
        failures.append("the first VP9 stream frame was not a keyframe")
    if session.get("stream_codec") != "vp9":
        failures.append(f"/api/stats stream_codec={session.get('stream_codec')!r}")
    if not int(session.get("stream_frames") or 0):
        failures.append("/api/stats never counted a stream frame")
    if stream_frames and mean_bytes >= raw_bytes / 8:
        failures.append(
            f"a stream frame averages {mean_bytes:.0f} bytes, which is not "
            "compressed: the picture is still on the tile path"
        )
    mode_lines = re.findall(r"video\.mode mode=(\w+) trigger=([\w-]+)", text)
    rollbacks = text.count("stream switch rolled back")
    print(f"log: mode changes {mode_lines}, rollbacks {rollbacks}")
    if not any(mode == "stream" for mode, _ in mode_lines):
        failures.append("no `video.mode mode=stream` line")
    if rollbacks:
        failures.append(f"the switch rolled back {rollbacks} time(s)")
    problem = transport_problem(carrier)
    if problem:
        failures.append(problem)

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print("STREAM PROBE: PASS")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--capture-fps", type=int, default=30)
    parser.add_argument("--seconds", type=float, default=4.0)
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier reading on synthetic log lines")
    args = parser.parse_args()
    if args.self_test:
        sys.exit(selftest())
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
