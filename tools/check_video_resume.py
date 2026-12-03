#!/usr/bin/env python3
"""Check that a viewer returning from `video-push off` is not replayed.

While a session is hidden the host keeps capturing. Turning the clock back on
must hand the viewer just the newest picture (or the keyframe it asks for), not
a burst of the frames captured in between: those are encoded, sent and thrown
away. The dashboard would also show the gap as `dropped` frames for a viewer
that is merely back.

The check starts a core with synthetic frames, drives one push session through
off -> on, and reads the `video.pipeline` windows the host wrote after the
resume.

Usage:
  python3 tools/check_video_resume.py [--core build/molink-core]

Requires the `websockets` package. Exit code 0 means the resume window is clean.
"""

import argparse
import asyncio
import glob
import json
import os
import subprocess
import sys
import tempfile
import time

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
# Frames the viewer would have to carry without having seen them. A resume
# legitimately drops the keyframe chain; the check is about the gap burst.
MAX_QUEUE_DEPTH = 30
MAX_DROPPED = 10


def is_frame(data: bytes) -> bool:
    return (
        len(data) >= PACKET_HEADER_BYTES
        and data[:4] == PACKET_MAGIC
        and data[5] == PACKET_TYPE_FRAME
    )


def start_core(core: str, capture_fps: int, log_dir: str):
    env = dict(os.environ)
    env["MOLINK_DIAG_LOG_DIR"] = log_dir
    proc = subprocess.Popen(
        [
            core,
            "--host", "127.0.0.1",
            "--port", "0",
            "--no-capture",
            "--no-input",
            "--no-clipboard",
            "--capture-fps", str(capture_fps),
            "--print-ready",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        env=env,
    )
    deadline = time.time() + 20
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            break
        if '"event":"ready"' in line:
            ready = json.loads(line)
            return proc, int(ready["port"]), ready["token"]
    proc.kill()
    raise RuntimeError("molink-core did not report ready")


def pipeline_lines(log_dir: str) -> list:
    files = sorted(glob.glob(os.path.join(log_dir, "molink-*.log")))
    if not files:
        return []
    with open(files[-1], "r", encoding="utf-8", errors="replace") as handle:
        return [line for line in handle if "video.pipeline" in line]


def worst(lines: list) -> dict:
    out = {"queue_depth": 0, "dropped": 0}
    for line in lines:
        for field in line.split():
            key, _, value = field.partition("=")
            if key in out:
                try:
                    out[key] = max(out[key], int(value))
                except ValueError:
                    pass
    return out


async def drain(ws, seconds: float) -> int:
    frames = 0
    end = asyncio.get_running_loop().time() + seconds
    while asyncio.get_running_loop().time() < end:
        try:
            message = await asyncio.wait_for(ws.recv(), timeout=0.2)
        except asyncio.TimeoutError:
            continue
        if isinstance(message, bytes) and is_frame(message):
            frames += 1
    return frames


async def run(core: str, capture_fps: int, hidden: float) -> int:
    log_dir = tempfile.mkdtemp(prefix="molink-video-resume-")
    proc, port, token = start_core(core, capture_fps, log_dir)
    try:
        url = f"ws://127.0.0.1:{port}/ws/session"
        async with websockets.connect(url, max_size=None) as ws:
            await ws.send(json.dumps({
                "type": "hello", "token": token, "protocol": 1,
                "client": "resume-check", "video_push": True,
                "seq_clock": True,
            }))
            await ws.send(json.dumps({"type": "video-push", "on": True}))
            await drain(ws, 2.0)
            before = await drain(ws, 2.0)
            mark = len(pipeline_lines(log_dir))

            await ws.send(json.dumps({"type": "video-push", "on": False}))
            await drain(ws, 0.5)
            away = await drain(ws, hidden)

            await ws.send(json.dumps({"type": "video-push", "on": True}))
            await ws.send(json.dumps({"type": "request-keyframe"}))
            back = await drain(ws, 2.0)
            await drain(ws, 2.5)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()

    stats = worst(pipeline_lines(log_dir)[mark:])
    print(f"watching  : {before} frames in 2.0 s")
    print(f"hidden    : {away} frames in {hidden:.1f} s")
    print(f"resumed   : {back} frames in 2.0 s")
    print(f"resume window: queue_depth={stats['queue_depth']}"
          f" dropped={stats['dropped']}")
    failures = []
    if before <= 0:
        failures.append("the clock never ran before the toggle")
    if away > 2:
        failures.append("the hidden session kept receiving frames")
    if back <= 0:
        failures.append("the session did not resume after video-push on")
    if stats["queue_depth"] > MAX_QUEUE_DEPTH:
        failures.append("the resume still reports the hidden gap as backlog")
    if stats["dropped"] > MAX_DROPPED:
        failures.append("the resume dropped the frames captured while hidden")
    for failure in failures:
        print(f"FAIL: {failure}")
    print("RESUME", "PASS" if not failures else "FAIL")
    return 0 if not failures else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--core",
        default=os.path.join(os.path.dirname(__file__), "..", "build",
                             "molink-core"),
    )
    parser.add_argument("--capture-fps", type=int, default=24)
    parser.add_argument("--hidden", type=float, default=8.0)
    args = parser.parse_args()
    return asyncio.run(run(args.core, args.capture_fps, args.hidden))


if __name__ == "__main__":
    sys.exit(main())
