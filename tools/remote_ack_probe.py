#!/usr/bin/env python3
"""Measure a running host's push clock and painted-frame acknowledgements.

`video_ack_probe.py` starts its own core with synthetic frames. This probe is
the other half: it connects to a host that is already running -- a real Windows
or macOS machine, a relay peer, a production host -- and reports what that host
actually sends and what `/api/stats` says about the session.

It speaks the ordinary viewer protocol: hello with the video capabilities, one
binary FRAME packet at a time, and `viewer-frames{acked}` for every picture the
"screen" drew. `--paint-fps` gives that screen its own clock, so it paints at
that rate whether pictures arrive faster or slower, counts the pictures it
overwrote as drops, and reports `viewer{fps,dropped}` once a second -- exactly
what the web client sends. That is the case the ack window and the push clock
exist for, and the report is what lets the host follow the viewer's cadence.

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
    # A slow viewer paints on its own display clock, and the pictures that
    # arrived between two paints are exactly the drops it reports. Both matter
    # to the host: the paint rate is the cadence it follows, the drop count
    # says the viewer is the limit rather than the link.
    painted = 0
    dropped_total = 0
    rx_bytes = 0
    paint_times: list[float] = []
    window_painted = 0
    window_dropped = 0
    window_rx = 0

    async with websockets.connect(args.url, max_size=None) as ws:
        await ws.send(json.dumps(hello(code)))
        loop = asyncio.get_running_loop()
        end = loop.time() + args.seconds
        interval = 1.0 / args.paint_fps if args.paint_fps > 0 else 0.0
        next_paint = loop.time() + interval
        next_report = loop.time() + 1.0
        latest: int | None = None
        next_sample = loop.time() + 1.0

        while loop.time() < end:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.05)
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
                rx_bytes += len(message)
                window_rx += len(message)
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
                    # A picture still waiting for its paint is overwritten by
                    # this one: the viewer never showed it.
                    if latest is not None and latest != seq:
                        dropped_total += 1
                        window_dropped += 1
                    latest = seq
            now = loop.time()
            # Paint on the probe's own clock, not on arrival: a display that
            # runs at 4 fps redraws four times a second whether the host sent
            # four pictures or forty. The rate it reports is therefore its own
            # cadence -- the one thing the host cannot infer from arrival,
            # which is what the paint rate is supposed to tell it (issue #512).
            if args.paint_fps > 0 and now >= next_paint:
                if latest is not None:
                    painted += 1
                    window_painted += 1
                    paint_times.append(now)
                    await ws.send(json.dumps({"type": "viewer-frames",
                                              "acked": latest}))
                    acked += 1
                next_paint += interval
                if next_paint <= now:
                    # Late by a whole interval (a stall, a slow sample): restart
                    # the schedule instead of bursting to catch up.
                    next_paint = now + interval
            # Once a second, report what this viewer actually painted -- the
            # same `viewer` message the web client sends. The host's push clock
            # follows it; without it the host can only infer a cadence from
            # acknowledgements, which also carry the arrival rate.
            if args.paint_fps > 0 and now >= next_report:
                span = max(now - (next_report - 1.0), 1e-6)
                await ws.send(json.dumps({
                    "type": "viewer",
                    "fps": round(window_painted / span),
                    "dropped": window_dropped,
                    "rx": round(window_rx / span),
                    "rtt": 0,
                }))
                if not args.quiet:
                    print(f"[paint] {window_painted / span:.2f} fps "
                          f"dropped={window_dropped} rx={window_rx}")
                window_painted = 0
                window_dropped = 0
                window_rx = 0
                next_report += 1.0
                if next_report <= now:
                    next_report = now + 1.0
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
    if args.paint_fps > 0 and paint_times:
        gaps = [b - a for a, b in zip(paint_times, paint_times[1:])]
        mean_gap = sum(gaps) / len(gaps) * 1000.0 if gaps else 0.0
        print(f"painted={painted} fps={painted / elapsed:.2f} dropped={dropped_total} "
              f"ack_gap_ms={mean_gap:.0f} rx_kib={rx_bytes // 1024}")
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
