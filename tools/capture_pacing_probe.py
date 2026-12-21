#!/usr/bin/env python3
"""Capture sampling -> encoding waterline regression probe (synthetic source).

Drives a real `molink-core --no-capture` (synthetic capture) with one stream
viewer and checks the host's `host: capture mode ...` pacing diagnostics:

  1. sample 25 fps, encode 25 fps: depth stays in 0..5, picked_age_ms <= 300,
     no empty frames, no steady keyframe requests;
  2. sample 25 fps, encode 10 fps (`MOLINK_SYNTHETIC_ENCODE_MS=100`): depth
     walks down to 0, picked_age_ms <= 200, encoded fps follows the encoder
     (old samples dropped, newest never skipped), no empty/stall;
  3. sample 10 fps, encode fast: no duplicate encode, encoded ~10 fps, depth
     stays in 3..5;
  4. encoder stalls 1.5 s once then recovers: first recovered frame is the
     newest sample, no empty-frame gap, keyframe requests <= 1 per second.

Usage:
  python3 tools/capture_pacing_probe.py --core build/molink-core
  python3 tools/capture_pacing_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import math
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
STREAM_CODECS = {12, 14, 15, 16}
NO_CODE = "capturepacingprobe0c0ffee"

CAPTURE_MODE_RE = re.compile(
    r"host: capture mode .*?"
    r"depth=(\d+) queue=(\d+) picked_age_ms=(\d+) encode_ms=(\d+) "
    r"sampled_fps=([0-9.]+) encoded_fps=([0-9.]+)"
)
KF_REQUESTS_RE = re.compile(r"kf_requests=(\d+)")
REPLAY_RE = re.compile(
    r"host: replay action=(\d+) name=(\w+) missing=(\d+) .*?"
    r"selected=(\d+) selected_age_ms=(-?\d+)"
)
FORCED_RE = re.compile(
    r"host: capture pacing forced_latest picked_age_ms=(\d+) queue=(\d+)"
)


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
        "at": time.monotonic(),
    }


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
                "video_mode=stream",
                "stream_codec=auto",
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
        extra_env: dict[str, str] | None = None,
    ) -> None:
        self.binary = binary
        self.workdir = workdir
        self.capture_fps = capture_fps
        self.extra_env = extra_env or {}
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"
        self.output = workdir / "core.out"
        self._drain: threading.Thread | None = None
        self._out_file = None

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config)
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
        env.update(self.extra_env)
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
                assert self._out_file is not None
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

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self._drain is not None:
            self._drain.join(timeout=2)
        if self._out_file is not None:
            self._out_file.close()
            self._out_file = None

    def text(self) -> str:
        if self.output.exists():
            return self.output.read_text(encoding="utf-8", errors="replace")
        return ""


def hello_fields(token: str) -> dict:
    return {
        "type": "hello",
        "token": token,
        "protocol": 1,
        "client": "capture-pacing-probe",
        "intent": "desktop",
        "seq_clock": True,
        "video_push": True,
        "frame_ack": True,
        "vp9": True,
        "h264": False,
        "vp8": True,
        "av1_stream": False,
        "capabilities": {
            "video": {
                "vp9": True,
                "h264": False,
                "vp8": True,
                "av1_stream": False,
                "video_push": True,
                "frame_ack": True,
                "seq_clock": True,
            },
            "channels": ["video", "input"],
        },
    }


async def watch(core: Core, token: str, seconds: float) -> list[dict]:
    frames: list[dict] = []
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        await ws.send(json.dumps(hello_fields(token)))
        start = asyncio.get_running_loop().time()
        end = start + seconds
        while asyncio.get_running_loop().time() < end:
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
            if parsed.get("type") == "error":
                raise RuntimeError(f"host error: {parsed}")
        try:
            request = urllib.request.Request(
                f"http://127.0.0.1:{core.port}/api/stats"
            )
            request.add_header("Authorization", f"Bearer {token}")
            with urllib.request.urlopen(request, timeout=5.0):
                pass
        except Exception:  # noqa: BLE001 - a probe, not a library
            pass
    return frames


def parse_capture_modes(text: str) -> list[dict]:
    rows: list[dict] = []
    for match in CAPTURE_MODE_RE.finditer(text):
        rows.append(
            {
                "depth": int(match.group(1)),
                "queue": int(match.group(2)),
                "picked_age_ms": int(match.group(3)),
                "encode_ms": int(match.group(4)),
                "sampled_fps": float(match.group(5)),
                "encoded_fps": float(match.group(6)),
            }
        )
    return rows


def parse_kf_requests(text: str) -> list[int]:
    return [int(value) for value in KF_REQUESTS_RE.findall(text)]


def parse_forced_latest(text: str) -> list[dict]:
    return [
        {"picked_age_ms": int(m.group(1)), "queue": int(m.group(2))}
        for m in FORCED_RE.finditer(text)
    ]


def parse_replays(text: str) -> list[dict]:
    rows = []
    for match in REPLAY_RE.finditer(text):
        rows.append(
            {
                "action": int(match.group(1)),
                "name": match.group(2),
                "missing": int(match.group(3)),
                "selected": int(match.group(4)),
                "selected_age_ms": int(match.group(5)),
            }
        )
    return rows


def count_empty_and_gaps(frames: list[dict]) -> tuple[int, float]:
    empty = len(
        [f for f in frames if f["codec"] not in STREAM_CODECS and f["tiles"] == 0]
    )
    max_gap = 0.0
    for prev, cur in zip(frames, frames[1:]):
        max_gap = max(max_gap, cur["at"] - prev["at"])
    return empty, max_gap


async def scenario(args: argparse.Namespace, number: int) -> tuple[bool, str]:
    configs = {
        1: {
            "fps": 25,
            "env": {},
            "seconds": 5.0,
        },
        2: {
            "fps": 25,
            "env": {"MOLINK_SYNTHETIC_ENCODE_MS": "100"},
            "seconds": 6.0,
        },
        3: {
            "fps": 10,
            "env": {},
            "seconds": 6.0,
        },
        4: {
            "fps": 25,
            "env": {
                "MOLINK_SYNTHETIC_STALL_MS": "1500",
                "MOLINK_SYNTHETIC_STALL_AFTER_MS": "1500",
            },
            "seconds": 8.0,
        },
    }
    cfg = configs[number]
    if getattr(args, "seconds", 0) > 0:
        cfg = dict(cfg)
        cfg["seconds"] = float(args.seconds)
    workdir = Path(tempfile.mkdtemp(prefix=f"molink-pacing-{number}-"))
    core = Core(args.core, workdir, cfg["fps"], cfg["env"])
    failures: list[str] = []
    lines: list[str] = []
    try:
        core.start()
        token = core.ready.get("token", "")
        if not token:
            core.stop()
            sys.exit("the ready line carried no session token")
        await asyncio.sleep(1.0)
        frames = await watch(core, token, cfg["seconds"])
    finally:
        core.stop()
    text = core.text()
    modes = parse_capture_modes(text)
    kf_values = parse_kf_requests(text)
    replays = parse_replays(text)
    forced = parse_forced_latest(text)
    empty, max_gap = count_empty_and_gaps(frames)
    steady = modes[len(modes) // 3 :] if len(modes) >= 3 else modes
    lines.append(
        f"scenario {number}: fps={cfg['fps']} env={cfg['env']} "
        f"frames={len(frames)} empty={empty} max_gap_ms={max_gap * 1000:.0f} "
        f"mode_lines={len(modes)}"
    )
    if modes:
        lines.append(
            f"  pacing steady: depth={[m['depth'] for m in steady]} "
            f"queue={[m['queue'] for m in steady]} "
            f"picked_age_ms={[m['picked_age_ms'] for m in steady]} "
            f"encode_ms={[m['encode_ms'] for m in steady]} "
            f"sampled_fps={[round(m['sampled_fps'], 1) for m in steady]} "
            f"encoded_fps={[round(m['encoded_fps'], 1) for m in steady]}"
        )
    if kf_values:
        lines.append(f"  kf_requests: {kf_values[0]}..{kf_values[-1]}")

    if not frames:
        failures.append("viewer received no frames")
    if empty:
        failures.append(f"{empty} empty frame(s) were sent during active capture")
    if not modes:
        failures.append("no `host: capture mode ... depth=...` lines were logged")

    if number == 1:
        if not steady:
            failures.append("not enough pacing lines for steady analysis")
        else:
            if any(m["depth"] < 0 or m["depth"] > 5 for m in steady):
                failures.append("depth left the 0..5 capacitor range")
            if max(m["picked_age_ms"] for m in steady) > 300:
                failures.append("picked_age_ms exceeded 300 ms in steady state")
        rate = len(frames) / cfg["seconds"]
        if not (15 <= rate <= 32):
            failures.append(f"received frame rate {rate:.1f} not near 25 fps")
        if kf_values and kf_values[-1] - kf_values[0] > 1:
            failures.append(
                f"keyframe requests grew {kf_values[0]}->{kf_values[-1]}"
            )
        if len(kf_values) >= 2 and kf_values[-1] != kf_values[-2]:
            failures.append("keyframe requests kept growing in steady state")
    elif number == 2:
        if not steady:
            failures.append("not enough pacing lines for steady analysis")
        else:
            late = steady[-2:]
            if any(m["depth"] != 0 for m in late):
                failures.append(f"slow encoder did not settle depth at 0: {late}")
            if max(m["picked_age_ms"] for m in late) > 200:
                failures.append(f"picked_age_ms exceeded 200 ms at depth 0: {late}")
            encoded = max(m["encoded_fps"] for m in late)
            sampled = max(m["sampled_fps"] for m in late)
            if not (6 <= encoded <= 12):
                failures.append(f"encoded fps {encoded:.1f} not near 10 fps")
            if sampled <= 15:
                failures.append(f"sampled fps collapsed to {sampled:.1f}")
        if max_gap > 1.0:
            failures.append(f"frame gap {max_gap:.2f}s with slow encoder")
        if kf_values and kf_values[-1] - kf_values[0] > 1:
            failures.append(
                f"keyframe requests grew {kf_values[0]}->{kf_values[-1]}"
            )
        if len(kf_values) >= 2 and kf_values[-1] != kf_values[-2]:
            failures.append("keyframe requests kept growing in steady state")
    elif number == 3:
        if not steady:
            failures.append("not enough pacing lines for steady analysis")
        else:
            depths = [m["depth"] for m in steady]
            if not all(3 <= d <= 5 for d in depths):
                failures.append(f"fast encoder depth left 3..5: {depths}")
            encoded = max(m["encoded_fps"] for m in steady)
            if not (7 <= encoded <= 13):
                failures.append(
                    f"fast encoder did not follow the 10 fps sampling: {encoded}"
                )
        seqs = [f["seq"] for f in frames]
        if any(b <= a for a, b in zip(seqs, seqs[1:])):
            failures.append("duplicate/non-increasing frame sequence encoded")
        rate = len(frames) / cfg["seconds"]
        if rate > 14:
            failures.append(f"encoded frame rate {rate:.1f} above sampling rate")
    elif number == 4:
        if not kf_values:
            failures.append("no keyframe request counters logged")
        else:
            total = kf_values[-1] - kf_values[0]
            allowed = math.ceil(cfg["seconds"]) + 1
            if total > allowed:
                failures.append(
                    f"keyframe storm: {total} requests in {cfg['seconds']:.0f}s"
                )
        if replays:
            keyframe_actions = [r for r in replays if r["name"] == "keyframe"]
            if len(keyframe_actions) > math.ceil(cfg["seconds"]) + 1:
                failures.append(
                    f"replay keyframe actions repeated {len(keyframe_actions)}x"
                )
        if max_gap > 2.2:
            failures.append(f"frame gap {max_gap:.2f}s after stall recovery")
        # After the 1.5 s stall, frames must resume at the normal cadence.
        if len(frames) >= 10:
            tail = frames[-8:]
            tail_gap = max(b["at"] - a["at"] for a, b in zip(tail, tail[1:]))
            if tail_gap > 0.3:
                failures.append(f"post-recovery frame gap {tail_gap:.2f}s")
        if not forced:
            failures.append("recovery did not force the newest sample")
        elif max(f["picked_age_ms"] for f in forced) > 300:
            failures.append(f"recovery frame was stale: {forced}")
        if not steady:
            failures.append("no pacing lines around stall")
        else:
            tail_modes = steady[-2:]
            if max(m["picked_age_ms"] for m in tail_modes) > 300:
                failures.append(
                    f"recovery did not take the newest frame: {tail_modes}"
                )

    lines.append(f"  core output log: {core.output}")
    ok = not failures
    if failures:
        for failure in failures:
            lines.append(f"  FAIL: {failure}")
    else:
        lines.append("  PASS")
    return ok, "\n".join(lines)


def selftest() -> int:
    sample = "\n".join(
        [
            "host: capture mode streaming=1 epoch=1 avg=20.0% dragging=0 "
            "congested=0 blocked=0 secure=0 ladder=2 encoder=1 backend=synthetic "
            "kf_requests=3 kf_starts=2 depth=4 queue=5 picked_age_ms=160 "
            "encode_ms=2 sampled_fps=25.0 encoded_fps=25.0",
            "host: replay action=1 name=skip_latest missing=80 "
            "oldest_age_us=1200000 last=100 latest=180 selected=180 "
            "selected_age_ms=4",
            "host: capture pacing forced_latest picked_age_ms=12 queue=2",
        ]
    )
    modes = parse_capture_modes(sample)
    replays = parse_replays(sample)
    kf = parse_kf_requests(sample)
    forced = parse_forced_latest(sample)
    ok = (
        len(modes) == 1
        and modes[0]["depth"] == 4
        and modes[0]["queue"] == 5
        and modes[0]["picked_age_ms"] == 160
        and modes[0]["sampled_fps"] == 25.0
        and len(replays) == 1
        and replays[0]["name"] == "skip_latest"
        and replays[0]["selected_age_ms"] == 4
        and kf == [3]
        and forced == [{"picked_age_ms": 12, "queue": 2}]
    )
    print("capture pacing probe self-test: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


async def run(args: argparse.Namespace) -> int:
    numbers = [1, 2, 3, 4] if args.scenario == "all" else [int(args.scenario)]
    all_ok = True
    reports: list[str] = []
    for number in numbers:
        ok, report = await scenario(args, number)
        all_ok = all_ok and ok
        reports.append(report)
    print("\n".join(reports))
    print("CAPTURE PACING PROBE: " + ("PASS" if all_ok else "FAIL"))
    return 0 if all_ok else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--scenario", default="all", choices=["all", "1", "2", "3", "4"])
    parser.add_argument("--seconds", type=float, default=0.0)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
