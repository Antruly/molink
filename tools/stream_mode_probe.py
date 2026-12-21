#!/usr/bin/env python3
"""Verifies `video_mode=stream` never drops back to tiles on its own.

Three scenarios are driven against a real `molink-core` using the synthetic
capture source (no display needed):

  1. `video_mode=stream`, `stream_codec=auto`; the viewer's hello declares no
     stream codec flags at all (an old client, or the decoder-probe race).
     The host must still send stream frames (`av1_only=true` on the host),
     must never send a `stream-epoch mode=tiles`, and must not log
     `rollback (no decodable codec)`.
  2. Same as 1, with a repeat hello 2 s later that adds vp9/vp8. The stream
     keeps running; no rollback and no further epoch change.
  3. `video_mode=stream` with `stream_codec=tiles`: the manual "平铺" choice
     still wins and the picture stays on tiles.

The probe also counts the `host: stream on/off` lines and the original
`stream switch rollback` lines from the capture log, so a 60 s soak can assert
`off=0` and `rollback=0`.

Usage:
  python3 tools/stream_mode_probe.py [--core backend/build/molink-core]
                                     [--seconds 4] [--scenario all|1|2|3]
                                     [--log-file /tmp/stream-mode.log]
  python3 tools/stream_mode_probe.py --self-test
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
import threading
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
# protocol::codec values; see backend/src/protocol/frame_packet.h.
STREAM_CODECS = {
    12: "av1_stream",
    14: "h264_stream",
    15: "vp8_stream",
    16: "vp9_stream",
}
NO_CODE = "streammodeprobe0c0ffee5a5a5a5a5"


def is_frame(data: bytes) -> bool:
    return (
        len(data) >= PACKET_HEADER_BYTES + FRAME_HEADER_BYTES
        and data[:4] == PACKET_MAGIC
        and data[5] == PACKET_TYPE_FRAME
    )


def frame_fields(data: bytes) -> dict:
    seq = struct.unpack_from("<I", data, PACKET_HEADER_BYTES)[0]
    tiles = struct.unpack_from("<H", data, PACKET_HEADER_BYTES + 4)[0]
    codec = data[PACKET_HEADER_BYTES + 6]
    flags = data[PACKET_HEADER_BYTES + 7]
    return {
        "seq": seq,
        "tiles": tiles,
        "codec": codec,
        "flags": flags,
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


def write_settings(directory: Path, video_mode: str, stream_codec: str) -> None:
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
                f"video_mode={video_mode}",
                f"stream_codec={stream_codec}",
                "long_term_code=" + NO_CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(
        self,
        binary: str,
        workdir: Path,
        capture_fps: int,
        video_mode: str,
        stream_codec: str,
    ) -> None:
        self.binary = binary
        self.workdir = workdir
        self.capture_fps = capture_fps
        self.video_mode = video_mode
        self.stream_codec = stream_codec
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"
        self.output = workdir / "core.out"
        self._drain: threading.Thread | None = None

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config, self.video_mode, self.stream_codec)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
                "MOLINK_DIAG_DEBUG": "1",
                "MOLINK_STREAM_LOG": "1",
            }
        )
        self._out_file = self.output.open("w", encoding="utf-8")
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

        def drain() -> None:
            assert self.proc is not None and self.proc.stdout is not None
            for line in self.proc.stdout:
                self._out_file.write(line)
                self._out_file.flush()
                start = line.find("{")
                end = line.rfind("}")
                if start < 0 or end <= start or self.ready:
                    continue
                try:
                    candidate = json.loads(line[start : end + 1])
                except ValueError:
                    continue
                if candidate.get("event") == "ready":
                    self.ready = candidate

        self._drain = threading.Thread(target=drain, daemon=True)
        self._drain.start()
        deadline = time.monotonic() + timeout
        while not self.ready and time.monotonic() < deadline:
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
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
        if self._drain is not None:
            self._drain.join(timeout=2)
        if hasattr(self, "_out_file"):
            self._out_file.close()

    def text(self) -> str:
        if self.output.exists():
            return self.output.read_text(encoding="utf-8", errors="replace")
        return ""


def hello_fields(token: str, stream_codecs: dict | None = None) -> dict:
    """Viewer hello; omits codec flags unless the scenario declares them."""
    codecs = stream_codecs or {}
    vp9 = bool(codecs.get("vp9", False))
    vp8 = bool(codecs.get("vp8", False))
    h264 = bool(codecs.get("h264", False))
    av1_stream = bool(codecs.get("av1_stream", False))
    return {
        "type": "hello",
        "token": token,
        "protocol": 1,
        "client": "stream-mode-probe",
        "intent": "desktop",
        "seq_clock": True,
        "video_push": True,
        "frame_ack": True,
        "vp9": vp9,
        "h264": h264,
        "vp8": vp8,
        "av1_stream": av1_stream,
        "capabilities": {
            "video": {
                "vp9": vp9,
                "h264": h264,
                "vp8": vp8,
                "av1_stream": av1_stream,
                "video_push": True,
                "frame_ack": True,
                "seq_clock": True,
            },
            "channels": ["video", "input"],
        },
    }


async def watch(
    core: Core,
    token: str,
    api_token: str,
    seconds: float,
    late_hello_after: float | None,
    late_codecs: dict | None,
) -> dict:
    frames: list[dict] = []
    epochs: list[dict] = []
    welcome: dict = {}
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        await ws.send(json.dumps(hello_fields(token)))
        start = asyncio.get_running_loop().time()
        end = start + seconds
        late_sent = False
        while asyncio.get_running_loop().time() < end:
            now = asyncio.get_running_loop().time()
            if (
                late_hello_after is not None
                and not late_sent
                and now - start >= late_hello_after
            ):
                await ws.send(json.dumps(hello_fields(token, late_codecs)))
                late_sent = True
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.2)
            except asyncio.TimeoutError:
                continue
            if isinstance(message, bytes):
                if is_frame(message):
                    fields = frame_fields(message)
                    frames.append(fields)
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
            kind = parsed.get("type")
            if kind == "welcome":
                welcome = parsed
            elif kind == "stream-epoch":
                epochs.append(parsed)
            elif kind == "error":
                raise RuntimeError(f"host error: {parsed}")
        try:
            stats = http_json(core.port, "/api/stats", token=api_token)
        except Exception:  # noqa: BLE001 - a probe, not a library
            stats = {}
    return {
        "frames": frames,
        "welcome": welcome,
        "stats": stats,
        "epochs": epochs,
    }


def count_capture_log(text: str) -> dict:
    stream_off = len(re.findall(r"host: stream off\b", text))
    stream_on = len(re.findall(r"host: stream on\b", text))
    rollbacks = text.count("stream switch rollback")
    no_codec = text.count("rollback (no decodable codec)")
    return {
        "stream_on": stream_on,
        "stream_off": stream_off,
        "rollbacks": rollbacks,
        "no_codec_rollbacks": no_codec,
    }


async def scenario(
    args: argparse.Namespace,
    number: int,
    video_mode: str,
    stream_codec: str,
    late_hello_after: float | None = None,
    late_codecs: dict | None = None,
) -> tuple[bool, str]:
    workdir = Path(tempfile.mkdtemp(prefix=f"molink-stream-mode-{number}-"))
    core = Core(
        args.core, workdir, args.capture_fps, video_mode, stream_codec
    )
    failures: list[str] = []
    try:
        core.start()
        token = core.ready.get("token", "")
        if not token:
            core.stop()
            sys.exit("the ready line carried no session token")
        # Warm up past the supervisor's 1 Hz tick before watching the frames.
        await asyncio.sleep(min(1.2, max(0.2, args.seconds / 4)))
        idle_diag = ""
        try:
            idle_diag = core.diag_log().read_text(errors="replace")
        except SystemExit:
            pass
        result = await watch(
            core, token, token, args.seconds, late_hello_after, late_codecs
        )
    finally:
        core.stop()

    text = core.text()
    counts = count_capture_log(text)
    frames = result["frames"]
    stream_frames = [f for f in frames if f["codec"] in STREAM_CODECS]
    # An empty frame (tile_count == 0) is a "nothing changed" keepalive, not a
    # tile picture; it still carries codec bgra in its header.
    tile_frames = [
        f
        for f in frames
        if f["codec"] not in STREAM_CODECS and f["tiles"] > 0
    ]
    empty_frames = [
        f for f in frames if f["codec"] not in STREAM_CODECS and f["tiles"] == 0
    ]
    epoch_tiles = [e for e in result["epochs"] if e.get("mode") == "tiles"]
    epoch_values = [e.get("epoch") for e in result["epochs"]]
    diag = ""
    try:
        diag = core.diag_log().read_text(errors="replace")
    except SystemExit:
        pass

    lines = [
        f"scenario {number}: video_mode={video_mode} stream_codec={stream_codec}",
        f"  frames: {len(frames)} total, {len(stream_frames)} stream, "
        f"{len(tile_frames)} tile pictures, {len(empty_frames)} empty; codecs="
        + str(sorted({STREAM_CODECS.get(f['codec'], f['codec']) for f in stream_frames} or {f['codec'] for f in tile_frames})),
        f"  stream-epoch messages: {result['epochs']}",
        f"  capture log: on={counts['stream_on']} off={counts['stream_off']} "
        f"rollbacks={counts['rollbacks']} no_codec={counts['no_codec_rollbacks']} "
        f"idle_encoder={'yes' if 'video.encoder' in idle_diag else 'no'}",
    ]

    if video_mode == "stream" and stream_codec != "tiles":
        if "video.encoder" in idle_diag:
            failures.append(
                "the warm-up frame before any viewer connected built a stream "
                "encoder (video.encoder in the idle diag log)"
            )
        if "video.encoder" not in diag:
            failures.append("no stream encoder was built after the viewer joined")
        if not stream_frames:
            failures.append("the viewer never received a stream frame")
        if tile_frames:
            failures.append(
                f"{len(tile_frames)} tile frame(s) arrived in video_mode=stream"
            )
        if epoch_tiles:
            failures.append(
                f"stream-epoch announced mode=tiles: {epoch_tiles}"
            )
        if counts["rollbacks"] or counts["no_codec_rollbacks"]:
            failures.append(
                "capture rolled the stream switch back: "
                f"rollbacks={counts['rollbacks']} "
                f"no_codec={counts['no_codec_rollbacks']}"
            )
        if counts["stream_off"]:
            failures.append(
                f"capture logged `host: stream off` {counts['stream_off']} time(s)"
            )
        # "epoch 全程不增长": after the first stream frame the epoch must stay
        # stable. The first epoch message may announce the initial entry.
        if len(set(epoch_values)) > 1:
            failures.append(f"stream-epoch changed during the session: {epoch_values}")
        if "rollback (no decodable codec)" in diag:
            failures.append("diag log recorded a no-decodable-codec rollback")
    else:
        # stream_codec=tiles: the manual tile choice wins.
        if not tile_frames:
            failures.append("the viewer never received a tile frame")
        if stream_frames:
            failures.append(
                f"{len(stream_frames)} stream frame(s) arrived with "
                "stream_codec=tiles"
            )
        if counts["stream_on"]:
            failures.append("capture entered the stream with stream_codec=tiles")

    lines.append(f"  core output log: {core.output}")
    ok = not failures
    if failures:
        for failure in failures:
            lines.append(f"  FAIL: {failure}")
    else:
        lines.append("  PASS")
    return ok, "\n".join(lines)


def selftest() -> int:
    """Capture-log counters on synthetic lines (no core)."""
    text = "\n".join(
        [
            "host: stream on t=+1200ms epoch=1 reason=video-mode",
            "host: stream off t=+2200ms epoch=2 reason=movement_below_exit",
            "host: stream switch rollback (no decodable codec) epoch=3",
        ]
    )
    counts = count_capture_log(text)
    ok = (
        counts["stream_on"] == 1
        and counts["stream_off"] == 1
        and counts["rollbacks"] == 1
        and counts["no_codec_rollbacks"] == 1
    )
    print(
        "stream mode probe self-test: "
        + ("PASS" if ok else f"FAIL: {counts}")
    )
    return 0 if ok else 1


async def run(args: argparse.Namespace) -> int:
    selected = {
        "all": [1, 2, 3],
        "1": [1],
        "2": [2],
        "3": [3],
    }[args.scenario]
    all_ok = True
    reports: list[str] = []
    for number in selected:
        if number == 1:
            ok, report = await scenario(
                args, 1, "stream", "auto"
            )
        elif number == 2:
            ok, report = await scenario(
                args,
                2,
                "stream",
                "auto",
                late_hello_after=2.0,
                late_codecs={"vp9": True, "vp8": True},
            )
        else:
            ok, report = await scenario(args, 3, "stream", "tiles")
        all_ok = all_ok and ok
        reports.append(report)
    print("\n".join(reports))
    if args.log_file:
        Path(args.log_file).write_text("\n".join(reports) + "\n", encoding="utf-8")
    print("STREAM MODE PROBE: " + ("PASS" if all_ok else "FAIL"))
    return 0 if all_ok else 1


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--capture-fps", type=int, default=30)
    parser.add_argument("--seconds", type=float, default=4.0)
    parser.add_argument("--scenario", choices=["all", "1", "2", "3"], default="all")
    parser.add_argument("--log-file", default="")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        sys.exit(selftest())
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
