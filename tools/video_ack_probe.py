#!/usr/bin/env python3
"""End-to-end check of painted-frame acknowledgements (`frame_ack`).

A viewer that acknowledges every painted frame lets the host hold its push
clock to what is really on screen instead of a one-second paint-rate sample.
This probe drives that path over a real WebSocket against a real molink-core
with synthetic frames:

  * a viewer that paints and acknowledges every frame is not throttled: it
    receives the capture rate and `/api/stats` reports a small `inflight_frames`
    with no `video.ack` line in the log;
  * a viewer that paints four times a second leaves a full window unpainted, so
    the log says `video.ack`, `/api/stats` reports `inflight_frames` at or above
    the window, and the host sends fewer frames per second than before.

Usage:
  python3 tools/video_ack_probe.py [--core backend/build/molink-core]
                                   [--capture-fps 24] [--seconds 4]

Requires the `websockets` package. Exit code 0 means both viewers behaved.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
NO_CODE = "ackprobe0c0ffee5a5a5a5a5a5a5a5a5"


def is_frame(data: bytes) -> bool:
    return (
        len(data) >= PACKET_HEADER_BYTES + FRAME_HEADER_BYTES
        and data[:4] == PACKET_MAGIC
        and data[5] == PACKET_TYPE_FRAME
    )


def frame_seq(data: bytes) -> int:
    return struct.unpack_from("<I", data, PACKET_HEADER_BYTES)[0]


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
                "video_mode=auto",
                "stream_codec=auto",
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
                "--http3-port",
                str(free_port()),
                "--quic-port",
                str(free_port()),
                "--tcp-data-port",
                str(free_port()),
                "--udp-port",
                str(free_port()),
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
        deadline = timeout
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
            deadline -= 1
            if deadline <= 0:
                break
        if not self.ready:
            self.stop()
            sys.exit("core never printed its ready line")

    def session_url(self) -> str:
        ready = self.ready
        scheme = ready.get("session_scheme", "ws")
        host = ready.get("host", "127.0.0.1")
        if host in ("", "0.0.0.0", "::", "[::]"):
            host = "127.0.0.1"
        endpoint = ready.get("session_endpoint", "/ws/session")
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


def hello_fields() -> dict:
    """The hello a page with painted-frame acknowledgements sends."""
    return {
        "type": "hello",
        "token": "",
        "protocol": 1,
        "client": "ack-probe",
        "intent": "desktop",
        "seq_clock": True,
        "video_push": True,
        "frame_ack": True,
        "capabilities": {
            "video": {
                "video_push": True,
                "frame_ack": True,
                "seq_clock": True,
            },
        },
    }


async def viewer_stats(port: int, token: str, viewer_token: str) -> dict:
    """The `viewer` block of the acknowledging session, or {} while absent."""
    stats = http_json(port, "/api/stats", token=token)
    sessions = stats.get("sessions", [])
    for session in sessions:
        viewer = session.get("viewer", {})
        if viewer.get("frame_ack"):
            return viewer
    if len(sessions) == 1:
        return sessions[0].get("viewer", {})
    return {}


async def run_fast(core: Core, token: str, api_token: str, seconds: float) -> dict:
    """A viewer that paints and acknowledges every frame must not be capped."""
    acknowledged = 0
    received = 0
    worst_inflight = 0
    ack_seq = -1
    saw_ack_log = False
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        hello = hello_fields()
        hello["token"] = token
        await ws.send(json.dumps(hello))
        end = asyncio.get_running_loop().time() + seconds
        next_sample = asyncio.get_running_loop().time() + 1.0
        while asyncio.get_running_loop().time() < end:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.2)
            except asyncio.TimeoutError:
                message = None
            if isinstance(message, bytes) and is_frame(message):
                received += 1
                await ws.send(
                    json.dumps({"type": "viewer-frames", "acked": frame_seq(message)})
                )
                acknowledged += 1
            now = asyncio.get_running_loop().time()
            if now >= next_sample and received > 0:
                next_sample = now + 0.25
                viewer = await viewer_stats(core.port, api_token, token)
                worst_inflight = max(
                    worst_inflight, int(viewer.get("inflight_frames", 0))
                )
                if "ack_seq" in viewer:
                    ack_seq = max(ack_seq, int(viewer["ack_seq"]))
    text = core.diag_log().read_text(errors="replace")
    saw_ack_log = re.search(r"video\.ack\s+inflight=", text) is not None
    return {
        "received": received,
        "acknowledged": acknowledged,
        "fps": received / seconds,
        "worst_inflight": worst_inflight,
        "ack_seq": ack_seq,
        "ack_log": saw_ack_log,
    }


async def run_slow(core: Core, token: str, api_token: str, seconds: float) -> dict:
    """Paint four times a second: the host must notice the unpainted window."""
    received = 0
    worst_inflight = 0
    acked_seq = -1
    newest = -1
    last_ack = 0.0
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        hello = hello_fields()
        hello["token"] = token
        await ws.send(json.dumps(hello))
        started = asyncio.get_running_loop().time()
        end = started + seconds
        # The first two seconds acknowledge every frame, exactly like a viewer
        # that has just opened its window. Without that warm-up a session can
        # sit on empty frames until the synthetic source republishes a
        # keyframe, and "the host never sent a picture" is not the queue this
        # probe is measuring.
        warmup = started + 2.0
        next_sample = started + 1.0
        while asyncio.get_running_loop().time() < end:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.05)
            except asyncio.TimeoutError:
                message = None
            now = asyncio.get_running_loop().time()
            if isinstance(message, bytes) and is_frame(message):
                received += 1
                newest = frame_seq(message)
                if now < warmup:
                    await ws.send(
                        json.dumps({"type": "viewer-frames", "acked": newest})
                    )
            # Four paints a second afterwards: acknowledge only what "reached
            # the screen".
            if newest >= 0 and now >= warmup and now - last_ack >= 0.25:
                last_ack = now
                await ws.send(json.dumps({"type": "viewer-frames", "acked": newest}))
            if now >= next_sample:
                next_sample = now + 0.25
                viewer = await viewer_stats(core.port, api_token, token)
                worst_inflight = max(
                    worst_inflight, int(viewer.get("inflight_frames", 0))
                )
                if "ack_seq" in viewer:
                    acked_seq = max(acked_seq, int(viewer["ack_seq"]))
    text = core.diag_log().read_text(errors="replace")
    lines = [
        line for line in text.splitlines()
        if re.search(r"video\.ack\s+inflight=", line)
    ]
    log_inflight = 0
    for line in lines:
        match = re.search(r"inflight=(\d+)", line)
        if match:
            log_inflight = max(log_inflight, int(match.group(1)))
    return {
        "received": received,
        "fps": received / seconds,
        "worst_inflight": max(worst_inflight, log_inflight),
        "ack_seq": acked_seq,
        "newest": newest,
        "ack_logs": len(lines),
        "ack_log_line": lines[-1] if lines else "",
    }


def start_core(binary: str, capture_fps: int, label: str) -> tuple[Core, str, str]:
    """Starts one core and returns it with its session and API tokens.

    Each phase gets its own process: a session that joins after another one
    closed can sit on empty frames until the synthetic source republishes a
    keyframe, and that startup state is not what this probe is about.
    """
    workdir = Path(tempfile.mkdtemp(prefix=f"molink-ack-{label}-"))
    core = Core(binary, workdir, capture_fps)
    core.start()
    print(
        f"core ready  port={core.port}  capture=synthetic  phase={label}"
        f"  dir={workdir}"
    )
    api_token = http_json(core.port, "/api/device").get("token", "")
    token = core.ready.get("token", "")
    if not token:
        core.stop()
        raise RuntimeError("the ready line carried no session token")
    return core, token, api_token


async def run(args: argparse.Namespace) -> int:
    cores: list[Core] = []
    try:
        core, token, api_token = start_core(args.core, args.capture_fps, "fast")
        cores.append(core)
        fast = await run_fast(core, token, api_token, args.seconds)
        core.stop()
        print(
            "fast viewer: "
            f"{fast['received']} frames, {fast['acknowledged']} acks, "
            f"{fast['fps']:.1f} fps, stats ack_seq {fast['ack_seq']}, "
            f"worst inflight {fast['worst_inflight']}"
        )
        core, token, api_token = start_core(args.core, args.capture_fps, "slow")
        cores.append(core)
        slow = await run_slow(core, token, api_token, args.seconds + 2.0)
        print(
            "slow viewer: "
            f"{slow['received']} frames, newest seq {slow['newest']}, "
            f"stats ack_seq {slow['ack_seq']}, {slow['fps']:.1f} fps, "
            f"worst inflight {slow['worst_inflight']}, "
            f"{slow['ack_logs']} video.ack lines"
        )
        if slow["ack_log_line"]:
            print("  " + re.sub(r"\s+", " ", slow["ack_log_line"])[:200])

        problems: list[str] = []
        if fast["ack_seq"] < 0:
            problems.append(
                "the acknowledging viewer's sequence never reached "
                "/api/stats: the acknowledgement is not being recorded"
            )
        if fast["worst_inflight"] > 3:
            problems.append(
                f"inflight reached {fast['worst_inflight']} for a viewer that "
                "acknowledges every frame"
            )
        if fast["ack_log"]:
            problems.append("a viewer that acknowledges every frame still logged video.ack")
        if slow["ack_logs"] == 0:
            problems.append("the slow viewer never produced a video.ack line")
        if slow["worst_inflight"] < 3:
            problems.append(
                f"inflight stayed at {slow['worst_inflight']} for a viewer "
                "painting four times a second"
            )
        if slow["fps"] >= fast["fps"]:
            problems.append(
                f"the host kept sending {slow['fps']:.1f} fps to a viewer "
                "painting 4 fps (no throttle)"
            )
        print()
        if problems:
            print("ACK PROBE: FAIL")
            for problem in problems:
                print("  - " + problem)
            return 1
        print("ACK PROBE: PASS")
        return 0
    finally:
        for running in cores:
            running.stop()
            if not args.keep:
                shutil.rmtree(running.workdir, ignore_errors=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--core", default=str(Path(__file__).resolve().parent.parent / "backend/build/molink-core")
    )
    parser.add_argument("--capture-fps", type=int, default=24)
    parser.add_argument("--seconds", type=float, default=4.0)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    raise SystemExit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
