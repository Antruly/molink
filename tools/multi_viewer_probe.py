#!/usr/bin/env python3
"""End-to-end check of per-viewer codec routing with two live viewers.

`docs/multi-encoder.md` described the union plan and the encoder promotion
rule, and the unit tests (`stream_routing`, `stream_pair`) pinned the pieces.
What was never observed was the real thing: two viewers on the same host that
decode different rungs at the same time, and what the one left behind sees
when the other disconnects.

This probe starts a host on a real X11 capture (Xvfb in CI) with
`video_mode=stream` and `stream_codec=auto`, then connects two desktop viewers
over the session protocol. The X11 source is the one that builds the second
rung from the same picture; the synthetic source never constructs a secondary
encoder:

  * viewer A advertises VP9 only, viewer B advertises VP8 only;
  * each receives only the rung it advertised, first frame a keyframe;
  * `/api/stats` lists two sessions, one on `vp9` and one on `vp8`, each
    counting its own `stream_frames` / `stream_bytes`;
  * closing A leaves B on VP8: the host promotes the live secondary encoder
    instead of rebuilding one, so B keeps receiving VP8 without a keyframe
    and the diagnostic log records `video.encoder ... :: promoted` without a
    rebuild or switch.

The probe is a protocol client on `/ws/session` (no browser), so both viewers
ride the plain WebSocket. It still reads the host diagnostic log for the
carrier those sessions actually used, prints `  transport websocket|webtransport`
in the summary and fails when the log recorded no session at all -- a report
that does not say which path it exercised cannot be read as coverage of either.

Usage:
  xvfb-run -a python3 tools/multi_viewer_probe.py [--core build/molink-core]
                                                  [--seconds 3]
  python3 tools/multi_viewer_probe.py --self-test

Requires the `websockets` package, an X display (`$DISPLAY` or `--display`),
and a core built with MOLINK_ENABLE_VPX=ON and X11 capture available; without
libvpx the probe prints why it cannot run and exits 3.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import shutil
import socket
import struct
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

from drag_probe import host_session_seen, session_transport  # noqa: E402 - sys.path above

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
CODEC_VP8_STREAM = 15
CODEC_VP9_STREAM = 16
K_FRAME_FLAG_KEYFRAME = 1 << 0
# Long-term verification code: contains letters and digits, as the host
# requires, so both viewers can authenticate without rotating a one-shot code.
NO_CODE = "multiProbe0c0ffee5a5a5a5a5a5a5a5"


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
    return {
        "seq": seq,
        "codec": codec,
        "keyframe": bool(flags & K_FRAME_FLAG_KEYFRAME),
        "bytes": len(data),
    }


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


def wait_for_host(port: int, deadline: float) -> bool:
    while time.time() < deadline:
        try:
            http_json(port, "/healthz", timeout=1.0)
            return True
        except Exception:
            time.sleep(0.2)
    return False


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
                # The union plan is the subject of this probe: stream mode so
                # the synthetic desktop streams, auto codec so the host picks
                # a primary + secondary pair from the two viewers.
                "video_mode=stream",
                "stream_codec=auto",
                "long_term_code=" + NO_CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(self, binary: str, workdir: Path, capture_fps: int,
                 display: str) -> None:
        self.binary = binary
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
                # The X11 capture is the one that builds the second rung from
                # the same picture; force it instead of the Wayland portal so
                # an Xvfb display behaves like the CI linux job.
                "DISPLAY": self.display,
                "XDG_SESSION_TYPE": "x11",
            }
        )
        env.pop("WAYLAND_DISPLAY", None)
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host",
                "127.0.0.1",
                "--port",
                str(self.port),
                "--quic-port",
                str(self.port + 1),
                "--tcp-data-port",
                str(self.port + 2),
                "--udp-port",
                str(self.port + 3),
                "--http3-port",
                str(self.port + 4),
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
        decoders = self.ready.get("video_decoders") or []
        for codec in ("vp9", "vp8"):
            if codec not in decoders:
                self.stop()
                print(
                    "this core cannot encode "
                    f"{codec.upper()} (no libvpx); rebuild with "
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


class Viewer:
    """One desktop viewer that advertises exactly the given codecs."""

    def __init__(self, core: Core, code: str, name: str, codecs: set[str]) -> None:
        self.core = core
        self.code = code
        self.name = name
        self.codecs = codecs
        self.ws = None
        self.welcome: dict = {}
        self.frames: list[dict] = []
        self.errors: list[str] = []
        self._task = None
        self._wake = asyncio.Event()

    async def start(self) -> "Viewer":
        # Authenticate on the hello itself, the way a native client does: the
        # query-token path authenticates before hello is read, so the host
        # never sees this viewer's decoder list.
        self.ws = await websockets.connect(
            self.core.session_url(), max_size=None, open_timeout=10
        )
        await self.ws.send(json.dumps(self.hello()))
        self._task = asyncio.create_task(self._read())
        return self

    def hello(self) -> dict:
        video = {
            "vp9": "vp9" in self.codecs,
            "vp8": "vp8" in self.codecs,
            "h264": False,
            "av1_stream": False,
            "video_push": True,
            "frame_ack": True,
            "seq_clock": True,
        }
        return {
            "type": "hello",
            "token": self.code,
            "protocol": 1,
            "client": self.name,
            "name": self.name,
            "intent": "desktop",
            "channels": ["video"],
            "vp9": video["vp9"],
            "vp8": video["vp8"],
            "h264": False,
            "av1_stream": False,
            "video_push": True,
            "frame_ack": True,
            "seq_clock": True,
            "capabilities": {"video": video, "channels": ["video"]},
        }

    async def _read(self) -> None:
        try:
            async for message in self.ws:
                if isinstance(message, (bytes, bytearray)):
                    data = bytes(message)
                    if is_frame(data):
                        fields = frame_fields(data)
                        fields["at"] = time.monotonic()
                        self.frames.append(fields)
                        # Acknowledge like a real page, so the push clock
                        # keeps sending instead of holding back for an
                        # unpainted window.
                        await self.ws.send(
                            json.dumps({"type": "viewer-frames", "acked": fields["seq"]})
                        )
                    self._wake.set()
                    continue
                try:
                    data = json.loads(message)
                except ValueError:
                    continue
                kind = data.get("type")
                if kind == "welcome":
                    self.welcome = data
                elif kind == "error":
                    self.errors.append(f"{data.get('code')}: {data.get('message')}")
                self._wake.set()
        except asyncio.CancelledError:
            raise
        except Exception as exc:  # noqa: BLE001 - a probe, not a library
            self.errors.append(f"reader: {exc}")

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

    async def wait_frame(self, consider, timeout: float) -> dict | None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for frame in self.frames:
                if consider(frame):
                    return frame
            try:
                await asyncio.wait_for(self._wake.wait(), timeout=0.2)
            except asyncio.TimeoutError:
                pass
            self._wake.clear()
        return None

    async def close(self) -> None:
        if self._task:
            self._task.cancel()
            try:
                await self._task
            except (asyncio.CancelledError, Exception):
                pass
        if self.ws:
            try:
                await self.ws.close()
            except Exception:
                pass


CODEC_NAMES = {
    1: "bgra",
    2: "png",
    3: "h264",
    4: "av1",
    5: "deflate_bgra",
    6: "rgb24",
    7: "rgb565",
    8: "deflate_rgb24",
    9: "deflate_rgb565",
    10: "gray8",
    11: "deflate_gray8",
    12: "av1_stream",
    13: "jpeg",
    14: "h264_stream",
    CODEC_VP8_STREAM: "vp8_stream",
    CODEC_VP9_STREAM: "vp9_stream",
}


def codec_name(codec: int) -> str:
    return CODEC_NAMES.get(codec, f"codec{codec}")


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
        "2026-12-20T07:00:00.150+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44373 proto=websocket path=direct",
        "2026-12-20T07:00:00.160+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000002",
    ]
    with_wt = ws_only + [
        "2026-12-20T07:00:00.300+08:00 INFO session.connect peer=webtransport "
        "port=0 proto=webtransport path=direct",
    ]
    checks = [
        ("WebSocket-only log with two viewers",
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
    with tempfile.TemporaryDirectory(prefix="multi-viewer-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text("\n".join(ws_only) + "\n")
        checks.append(("a log without session lines has no carrier",
                       not host_session_seen(empty)))
        checks.append(("a log with session.connect has a carrier",
                       host_session_seen(seen)))
    for name, passed in checks:
        if not passed:
            failures.append(name)
    if failures:
        for failure in failures:
            print(f"SELF-TEST FAILED: {failure}")
        return 1
    print(f"multi-viewer probe self-test: {len(checks)} checks passed")
    return 0


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-multi-viewer-"))
    print(f"workdir: {workdir}", flush=True)
    display = args.display or os.environ.get("DISPLAY") or ":99"
    core = Core(args.core, workdir, args.capture_fps, display)
    failures: list[str] = []

    def check(condition: bool, title: str) -> bool:
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures.append(title)
            print(f"FAIL: {title}", file=sys.stderr, flush=True)
        return condition

    a: Viewer | None = None
    b: Viewer | None = None
    try:
        core.start()
        if not wait_for_host(core.port, time.time() + 30):
            print("FAIL: host did not answer /healthz", file=sys.stderr)
            return 1
        capture = core.ready.get("capture", "")
        print(f"host capture: {capture} (DISPLAY={display})", flush=True)
        if not capture.startswith("x11"):
            print(f"FAIL: X11 capture was not used ({capture})", file=sys.stderr)
            return 1
        device = http_json(core.port, "/api/device")
        api_token = device.get("token", "")

        a = await Viewer(core, NO_CODE, "multi-vp9", {"vp9"}).start()
        if not await a.wait_welcome(10):
            print(f"FAIL: viewer A did not authenticate: {a.errors}", file=sys.stderr)
            return 1
        b = await Viewer(core, NO_CODE, "multi-vp8", {"vp8"}).start()
        if not await b.wait_welcome(10):
            print(f"FAIL: viewer B did not authenticate: {b.errors}", file=sys.stderr)
            return 1

        a_offered = a.welcome.get("stream_codecs") or []
        b_offered = b.welcome.get("stream_codecs") or []
        print(f"welcome stream_codecs: A={a_offered} B={b_offered}", flush=True)
        check("vp9" in a_offered and "vp8" not in a_offered,
              "viewer A is offered only VP9")
        check("vp8" in b_offered and "vp9" not in b_offered,
              "viewer B is offered only VP8")

        first_a = await a.wait_frame(
            lambda f: f["codec"] == CODEC_VP9_STREAM, args.timeout)
        first_b = await b.wait_frame(
            lambda f: f["codec"] == CODEC_VP8_STREAM, args.timeout)
        check(first_a is not None and first_a["keyframe"],
              "viewer A's first VP9 stream frame is a keyframe")
        check(first_b is not None and first_b["keyframe"],
              "viewer B's first VP8 stream frame is a keyframe")

        await asyncio.sleep(args.seconds)

        def only_rung_after_first(frames: list[dict], codec: int) -> tuple[bool, int]:
            # The host may send tile frames until the stream encoder is
            # ready; once the first stream frame for this viewer arrives,
            # every later frame must be that rung.
            first = next((i for i, f in enumerate(frames)
                          if f["codec"] == codec), None)
            if first is None:
                return False, 0
            tail = frames[first:]
            return all(f["codec"] == codec for f in tail), len(tail)

        def histogram(frames: list[dict]) -> str:
            counts: dict[str, int] = {}
            for frame in frames:
                name = codec_name(frame["codec"])
                counts[name] = counts.get(name, 0) + 1
            return ", ".join(f"{k}={v}" for k, v in sorted(counts.items()))

        a_ok, a_tail = only_rung_after_first(a.frames, CODEC_VP9_STREAM)
        b_ok, b_tail = only_rung_after_first(b.frames, CODEC_VP8_STREAM)
        print(f"viewer A frames: {len(a.frames)} ({histogram(a.frames)})", flush=True)
        print(f"viewer B frames: {len(b.frames)} ({histogram(b.frames)})", flush=True)
        check(a_ok and a_tail >= 1,
              f"viewer A receives VP9 only after its first stream frame ({a_tail})")
        check(b_ok and b_tail >= 1,
              f"viewer B receives VP8 only after its first stream frame ({b_tail})")

        stats = http_json(core.port, "/api/stats", token=api_token)
        rows = [s for s in (stats.get("sessions") or []) if s.get("stream_codec")]
        by_codec = {s.get("stream_codec"): s for s in rows}
        print("stats while both connected: " + ", ".join(
            f"{s.get('stream_codec')} frames={s.get('stream_frames')} "
            f"bytes={s.get('stream_bytes')}"
            for s in rows), flush=True)
        check(set(by_codec) == {"vp9", "vp8"},
              f"/api/stats lists two sessions on different rungs ({sorted(by_codec)})")
        check(all(int(s.get("stream_frames") or 0) > 0 and
                  int(s.get("stream_bytes") or 0) > 0 for s in rows),
              "each viewer's row counts its own stream frames and bytes")
        b_row_before = int(by_codec.get("vp8", {}).get("stream_frames") or 0)

        # Viewer A leaves. The primary rung A required is gone; the live
        # secondary (VP8) already serves B, so the host must promote it
        # instead of building a new encoder -- B stays on the same bitstream.
        b_before_close = len(b.frames)
        await a.close()
        closed_at = time.monotonic()
        after_a_closed: dict | None = None
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline and after_a_closed is None:
            if len(b.frames) > b_before_close:
                after_a_closed = b.frames[b_before_close]
                break
            await asyncio.sleep(0.05)
        await asyncio.sleep(args.seconds)

        check(after_a_closed is not None,
              "viewer B keeps receiving frames after viewer A disconnects")
        if after_a_closed is not None:
            gap_ms = (after_a_closed["at"] - closed_at) * 1000
            check(gap_ms < 2000,
                  f"the next frame for B arrives in {gap_ms:.0f} ms")
        post = b.frames[b_before_close:]
        check(len(post) >= 1 and all(
            f["codec"] == CODEC_VP8_STREAM for f in post),
            f"viewer B stays on VP8 after the primary left ({len(post)} frames)")
        check(all(not f["keyframe"] for f in post),
              "no keyframe is injected on the surviving VP8 chain")

        # Give the supervisor a tick to notice the disconnect, then read the
        # host's own view of the single remaining session.
        single: list[dict] = []
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            stats = http_json(core.port, "/api/stats", token=api_token)
            rows = stats.get("sessions") or []
            if len(rows) == 1 and rows[0].get("stream_codec") == "vp8":
                single = rows
                break
            await asyncio.sleep(0.2)
        check(bool(single),
              "/api/stats ends with one remaining session on vp8")
        if single:
            after_frames = int(single[0].get("stream_frames") or 0)
            print(
                f"stats after A left: stream_codec={single[0].get('stream_codec')} "
                f"stream_frames={after_frames} (was {b_row_before} for vp8)",
                flush=True,
            )
            check(after_frames > b_row_before,
                  "the surviving viewer's stream counter keeps growing")

        await b.close()

        # The log is flushed on a short timer; wait for the promotion line.
        text = ""
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            text = core.diag_log().read_text(errors="replace")
            if ":: promoted" in text:
                break
            await asyncio.sleep(0.2)
        encoder_lines = [line for line in text.splitlines()
                         if "video.encoder" in line]
        print(f"diag video.encoder lines: {len(encoder_lines)}", flush=True)
        carrier = (session_transport(text.splitlines())
                   if host_session_seen(core.logs) else None)
        print(f"  transport {carrier or 'unknown'}", flush=True)
        for line in encoder_lines:
            print(f"  {line}", flush=True)
        check(any(":: promoted" in line and "vp8" in line
                  for line in encoder_lines),
              "the log records the VP8 encoder being promoted")
        check(any(":: built secondary" in line and "vp8" in line
                  for line in encoder_lines),
              "the VP8 secondary encoder was built beside the VP9 primary")
        check(not any("action=rebuild" in line or ":: switched" in line
                      for line in encoder_lines),
              "no primary encoder was rebuilt or switched")
        problem = transport_problem(carrier)
        check(problem is None, problem or f"carrier recorded: {carrier}")
    finally:
        if a is not None:
            await a.close()
        if b is not None:
            await b.close()
        core.stop()
        if not os.environ.get("MOLINK_PROBE_KEEP"):
            shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"MULTI VIEWER PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("MULTI VIEWER PROBE: PASS")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--capture-fps", type=int, default=30)
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--timeout", type=float, default=8.0)
    parser.add_argument("--display", default="",
                        help="X display for the X11 capture (default: $DISPLAY, then :99)")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier reading on synthetic host logs, no core")
    args = parser.parse_args()
    if args.self_test:
        sys.exit(selftest())
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
