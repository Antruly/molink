#!/usr/bin/env python3
"""Measure a running host's push clock and painted-frame acknowledgements.

`video_ack_probe.py` starts its own core with synthetic frames. This probe is
the other half: it connects to a host that is already running -- a real Windows
or macOS machine, a relay peer, a production host -- and reports what that host
actually sends and what `/api/stats` says about the session.

It speaks the ordinary viewer protocol: hello with the video capabilities, one
binary FRAME packet at a time, and `viewer-frames{acked}` for every picture the
"screen" drew. `--paint-fps` slows that down to imitate a viewer whose display
cannot keep up, which is the case the ack window exists for.

Usage:
  python3 tools/remote_ack_probe.py ws://127.0.0.1:40711/ws/session \
      --code 123456 --api http://127.0.0.1:40711 --api-token <session token>
  python3 tools/remote_ack_probe.py ... --paint-fps 4 --seconds 15

The code may also come from MOLINK_CODE. Exit code 0 means frames arrived and,
when the host advertises `frame_ack`, its `ack_seq` advanced; exit code 1 means
the host never sent a picture (wrong code, no capture, no video intent).
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import struct
import sys
import time
import urllib.error
import urllib.request

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
# Payload layout (protocol/frame_packet.h): frame_seq u32, tile_count u16,
# codec u8, flags u8, screen_w u16, screen_h u16.
CODEC_OFFSET = PACKET_HEADER_BYTES + 6
SCREEN_OFFSET = PACKET_HEADER_BYTES + 8

CODEC_NAMES = {
    1: "bgra", 2: "png", 3: "h264", 4: "av1", 5: "deflate_bgra",
    6: "rgb24", 7: "rgb565", 8: "deflate_rgb24", 9: "deflate_rgb565",
    10: "gray8", 11: "deflate_gray8", 12: "av1_stream", 13: "jpeg",
    14: "h264_stream", 15: "vp8_stream", 16: "vp9_stream",
}


def is_frame(data: bytes) -> bool:
    return (
        len(data) >= PACKET_HEADER_BYTES + FRAME_HEADER_BYTES
        and data[:4] == PACKET_MAGIC
        and data[5] == PACKET_TYPE_FRAME
    )


def frame_seq(data: bytes) -> int:
    return struct.unpack_from("<I", data, PACKET_HEADER_BYTES)[0]


def frame_codec(data: bytes) -> int:
    return data[CODEC_OFFSET]


def frame_screen(data: bytes) -> tuple[int, int]:
    width, height = struct.unpack_from("<HH", data, SCREEN_OFFSET)
    return width, height


def http_json(base: str, path: str, token: str, timeout: float = 5.0) -> dict:
    request = urllib.request.Request(base + path)
    if token:
        request.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as reply:
            return json.loads(reply.read() or b"{}")
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", "replace")
        return {"error": f"HTTP {error.code}: {body[:200]}"}


def hello(code: str) -> dict:
    return {
        "type": "hello",
        "token": code,
        "protocol": 1,
        "protocol_min": 1,
        "protocol_max": 1,
        "client": "remote-ack-probe",
        "name": "remote ack probe",
        "intent": "desktop",
        "seq_clock": True,
        "video_push": True,
        "frame_ack": True,
        "h264_stream": True,
        "vp9_stream": True,
        "vp8_stream": True,
        "tile_deflate": True,
        "capabilities": {
            "video": {
                "video_push": True,
                "frame_ack": True,
                "seq_clock": True,
                "h264": True,
                "vp9": True,
                "vp8": True,
                "tile_deflate": True,
            },
            "channels": ["video", "control"],
        },
    }


def viewer_of(stats: dict) -> dict:
    """The viewer block of the session this probe owns."""
    for session in stats.get("sessions", []):
        viewer = session.get("viewer") or {}
        if viewer.get("frame_ack"):
            return viewer
    return {}


async def run(args: argparse.Namespace) -> int:
    code = args.code or os.environ.get("MOLINK_CODE", "")
    received = 0
    acked = 0
    seqs: list[int] = []
    codecs: dict[str, int] = {}
    screens: dict[tuple[int, int], int] = {}
    sizes: list[int] = []
    welcome: dict = {}
    samples: list[dict] = []
    started = time.time()

    async with websockets.connect(args.url, max_size=None) as ws:
        await ws.send(json.dumps(hello(code)))
        loop = asyncio.get_running_loop()
        end = loop.time() + args.seconds
        next_ack = loop.time() if args.paint_fps > 0 else 0.0
        pending: int | None = None
        next_sample = loop.time() + 1.0

        while loop.time() < end:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.15)
            except asyncio.TimeoutError:
                message = None
            if isinstance(message, str):
                try:
                    payload = json.loads(message)
                except ValueError:
                    payload = {}
                kind = payload.get("type", "")
                if kind in ("welcome", "hello-required", "denied", "error"):
                    welcome = payload
                    print(f"[host] {message[:300]}")
                elif not args.quiet and kind not in ("ping", "pong"):
                    print(f"[host] {message[:200]}")
            elif isinstance(message, bytes) and is_frame(message):
                received += 1
                seq = frame_seq(message)
                seqs.append(seq)
                sizes.append(len(message))
                name = CODEC_NAMES.get(frame_codec(message), "?")
                codecs[name] = codecs.get(name, 0) + 1
                screen = frame_screen(message)
                screens[screen] = screens.get(screen, 0) + 1
                if args.paint_fps <= 0:
                    await ws.send(json.dumps({"type": "viewer-frames", "acked": seq}))
                    acked += 1
                else:
                    pending = seq
            now = loop.time()
            if args.paint_fps > 0:
                # Fixed paint cadence: a slow display still redraws on its own
                # clock even when no new picture arrived, so the acknowledgement
                # must not wait for the next frame to be delivered.
                while now >= next_ack:
                    if pending is not None:
                        await ws.send(json.dumps({"type": "viewer-frames", "acked": pending}))
                        acked += 1
                    next_ack += 1.0 / args.paint_fps
            if args.api and now >= next_sample:
                next_sample = now + 1.5
                stats = await asyncio.get_running_loop().run_in_executor(
                    None, http_json, args.api, "/api/stats", args.api_token)
                if "error" in stats:
                    print(f"[stats] {stats['error']}")
                else:
                    viewer = viewer_of(stats)
                    if viewer:
                        samples.append(viewer)

    elapsed = time.time() - started
    print("\n=== result ===")
    print(f"seconds={elapsed:.1f} frames={received} fps={received / elapsed:.1f} "
          f"acked={acked} paint={'every-frame' if args.paint_fps <= 0 else args.paint_fps}")
    if seqs:
        print(f"seq {seqs[0]}..{seqs[-1]} unique={len(set(seqs))}")
        print(f"codecs={codecs}")
        print(f"screens={{{', '.join(f'{w}x{h}: {n}' for (w, h), n in screens.items())}}}")
        print(f"frame bytes min/max={min(sizes)}/{max(sizes)}")
    if welcome:
        keep = {k: welcome[k] for k in
                ("type", "protocol", "platform", "stream_codecs", "codecs_refused",
                 "frame_ack", "video_push", "intent")
                if k in welcome}
        print(f"welcome={json.dumps(keep, ensure_ascii=False)}")
    if samples:
        keys = ("ack_seq", "inflight_frames", "ack_interval_ms", "ack_window",
                "ack_age_ms", "paint_fps", "dropped")
        print(f"stats samples={len(samples)}")
        for key in keys:
            track = [s.get(key) for s in samples]
            if any(value is not None for value in track):
                print(f"  {key}={track}")

    problems: list[str] = []
    if received == 0:
        problems.append("the host never sent a picture: check the code, the "
                        "video intent and that capture is running")
    if welcome.get("frame_ack") and samples:
        first = samples[0].get("ack_seq")
        last = samples[-1].get("ack_seq")
        if first is not None and last is not None and last <= first:
            problems.append(f"ack_seq did not advance ({first} -> {last}): the "
                            "host is not recording the painted-frame report")
    for problem in problems:
        print(f"FAIL: {problem}")
    return 1 if problems else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("url", help="e.g. ws://127.0.0.1:40711/ws/session")
    parser.add_argument("--code", help="verification code; prefer MOLINK_CODE")
    parser.add_argument("--api", help="http base of the same host, for /api/stats")
    parser.add_argument("--api-token", default="",
                        help="session token from /api/login (Bearer)")
    parser.add_argument("--paint-fps", type=float, default=0.0,
                        help="0 acknowledges every frame as it arrives")
    parser.add_argument("--seconds", type=float, default=12.0)
    parser.add_argument("--quiet", action="store_true",
                        help="only print the session and result lines")
    args = parser.parse_args()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
