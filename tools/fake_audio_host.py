#!/usr/bin/env python3
"""A fake host that plays a tone, for the Android client's audio path.

The lab's local core captures without an audio source (`welcome.audio` is
false), so the phone's PCM playback cannot be exercised against a real host
here. This stand-in speaks the same pieces the core's audio path does:

  * `/api/device` answers like a loopback core, so the phone gets a session
    token instead of the code box;
  * `welcome` announces `audio: true` plus `audio_format` (48 kHz, stereo,
    16 bit), the shape the core's audio hub reports;
  * `{"type":"audio","action":"start"}` is answered with `started` and then a
    440 Hz tone in 20 ms MOLK `AUDIO` packets (type 0x13), the first one
    carrying the resume flag and preceded by the `audio` / `resume` control
    marker, exactly like `session_controller::send_audio`;
  * `{"type":"audio","action":"stop"}` stops the tone and answers `stopped`.

The picture is a slow colour band so the session page has something to paint,
but this host exists for the sound: the phone's `MolinkAudio` log lines and
`dumpsys media.audio_flinger` are the evidence that PCM reached `AudioTrack`.

Usage:
  python3 tools/fake_audio_host.py --port 40811
"""

import argparse
import asyncio
import json
import math
import struct
import time

try:
    import websockets
    from websockets.asyncio.server import serve
except ImportError:  # pragma: no cover - environment, not logic
    raise SystemExit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_TYPE_AUDIO = 0x13
PACKET_FLAG_KEYFRAME = 1
PACKET_FLAG_AUDIO_RESUME = 1 << 4

SCREEN_W = 640
SCREEN_H = 360
RATE = 48000
CHANNELS = 2
BITS = 16
CHUNK_SECONDS = 0.02
CHUNK_FRAMES = int(RATE * CHUNK_SECONDS)  # 960
CHUNK_BYTES = CHUNK_FRAMES * CHANNELS * (BITS // 8)  # 3840
TONE_HZ = 440.0


def packet(kind: int, flags: int, seq: int, payload: bytes) -> bytes:
    header = struct.pack(
        "<4sBBHIIQII",
        PACKET_MAGIC,
        1,
        kind,
        flags,
        1,  # session id
        seq,
        int(time.time() * 1_000_000),
        len(payload),
        0,
    )
    return header + payload


def tone_second() -> bytes:
    """One second of a 440 Hz sine at 48 kHz stereo, so chunks loop cleanly."""
    frames = bytearray()
    for i in range(RATE):
        value = int(12000 * math.sin(2 * math.pi * TONE_HZ * i / RATE))
        frames += struct.pack("<hh", value, value)
    return bytes(frames)


TONE = tone_second()


def screen_frame(seq: int, phase: int) -> bytes:
    """One full-screen BGRA tile; a band sweeps so the page is visibly alive."""
    canvas = bytes((0x2B, 0x1D, 0x15, 0xFF))  # BGRA dark blue
    band = bytes((0xD4, 0xEA, 0x5E, 0xFF))  # BGRA teal
    band_w = SCREEN_W // 8
    left = (phase * 24) % max(1, SCREEN_W - band_w)
    row = canvas * left + band * band_w + canvas * (SCREEN_W - left - band_w)
    tile = row * SCREEN_H
    body = struct.pack("<IHBBHHHH", seq, 1, 1, PACKET_FLAG_KEYFRAME, SCREEN_W, SCREEN_H, SCREEN_W, SCREEN_H)
    body += struct.pack("<HHHHB3sI", 0, 0, SCREEN_W, SCREEN_H, 1 | 2, b"\0\0\0", len(tile))
    return packet(PACKET_TYPE_FRAME, PACKET_FLAG_KEYFRAME, seq, body + tile)


class Host:
    def __init__(self) -> None:
        self.seq = 0
        self.phase = 0
        self.audio_frames = 0
        self.audio_chunks = 0

    def welcome(self, name: str) -> dict:
        return {
            "type": "welcome",
            "session": "fake-audio-session",
            "session_id": 1,
            "protocol": 1,
            "service": "moLink fake audio host",
            "version": "0.12.95-fake",
            "transport": "websocket",
            "transport_path": "direct",
            "tiles": {
                "screen_w": SCREEN_W,
                "screen_h": SCREEN_H,
                "tile_w": SCREEN_W,
                "tile_h": SCREEN_H,
                "codec": "bgra",
                "backend": "synthetic",
                "synthetic": True,
            },
            "video_mode": "tiles",
            "video_push": True,
            "clipboard": False,
            "audio": True,
            "audio_format": {
                "sample_rate": RATE,
                "rate": RATE,
                "channels": CHANNELS,
                "bits": BITS,
            },
            "name": name,
        }

    def next_frame(self) -> bytes:
        self.seq += 1
        self.phase += 1
        return screen_frame(self.seq, self.phase)

    def next_audio(self, resume: bool) -> bytes:
        start = (self.audio_frames * CHUNK_BYTES) % len(TONE)
        end = start + CHUNK_BYTES
        payload = TONE[start:end] if end <= len(TONE) else TONE[start:] + TONE[: end - len(TONE)]
        self.audio_frames += 1
        self.audio_chunks += 1
        flags = PACKET_FLAG_AUDIO_RESUME if resume else 0
        return packet(PACKET_TYPE_AUDIO, flags, self.seq, payload)


FRAME_INTERVAL = 0.1


async def handler(conn, host: Host) -> None:
    peer = conn.remote_address
    print(f"connect from {peer}", flush=True)
    send_lock = asyncio.Lock()
    stopped = asyncio.Event()
    audio_wanted = asyncio.Event()

    async def send(payload) -> None:
        async with send_lock:
            await conn.send(payload)

    async def frame_clock() -> None:
        while not stopped.is_set():
            await asyncio.sleep(FRAME_INTERVAL)
            await send(host.next_frame())

    async def audio_clock() -> None:
        # Mirrors the host's audio hub: one played second is one delivered
        # second. Deadline-based pacing, not `sleep(20ms)` per chunk: a send
        # costs a millisecond or two, and a fixed sleep would hand out less
        # audio than real time and starve the phone's track.
        resume_pending = False
        deadline = None
        while not stopped.is_set():
            await audio_wanted.wait()
            if resume_pending:
                await send(
                    json.dumps(
                        {
                            "type": "audio",
                            "action": "resume",
                            "rate": RATE,
                            "channels": CHANNELS,
                        }
                    )
                )
                resume_pending = False
            await send(host.next_audio(host.audio_chunks == 0))
            now = asyncio.get_running_loop().time()
            if deadline is None:
                deadline = now + CHUNK_SECONDS
            else:
                deadline += CHUNK_SECONDS
                if deadline < now:
                    deadline = now + CHUNK_SECONDS
            await asyncio.sleep(max(0.0, deadline - now))

    frame_task = asyncio.create_task(frame_clock())
    audio_task = asyncio.create_task(audio_clock())
    try:
        async for message in conn:
            if not isinstance(message, str):
                continue
            try:
                doc = json.loads(message)
            except json.JSONDecodeError:
                continue
            kind = doc.get("type")
            if kind == "hello":
                name = doc.get("name") or "fake client"
                print(
                    f"hello from {name!r} session={doc.get('session')!r} token={doc.get('token')!r}",
                    flush=True,
                )
                await send(json.dumps(host.welcome(name)))
                await send(host.next_frame())
                print(f"welcome: audio=true {RATE}Hz {CHANNELS}ch {BITS}bit", flush=True)
            elif kind == "ping":
                await send(json.dumps({"type": "pong", "t": doc.get("t", 0)}))
            elif kind == "request-keyframe":
                await send(host.next_frame())
            elif kind == "video-push":
                print(f"video-push on={doc.get('on')}", flush=True)
            elif kind == "audio":
                action = doc.get("action")
                if action == "start":
                    host.audio_frames = 0
                    audio_wanted.set()
                    # The reader task is already holding this loop; the first
                    # chunks follow from audio_clock.
                    print("audio start: streaming 440 Hz", flush=True)
                    await send(
                        json.dumps(
                            {
                                "type": "audio",
                                "action": "started",
                                "sample_rate": RATE,
                                "rate": RATE,
                                "channels": CHANNELS,
                                "bits": BITS,
                            }
                        )
                    )
                elif action == "stop":
                    audio_wanted.clear()
                    print(f"audio stop: sent {host.audio_chunks} chunks", flush=True)
                    await send(json.dumps({"type": "audio", "action": "stopped"}))
            elif kind == "session-preset":
                await send(
                    json.dumps({"type": "session-preset", "applied": False, "preset": doc.get("preset")})
                )
            # viewer stats and clipboard traffic need no answer
    finally:
        stopped.set()
        audio_wanted.set()
        frame_task.cancel()
        audio_task.cancel()
        print(f"disconnect {peer} after {host.audio_chunks} audio chunks", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=40811)
    args = parser.parse_args()

    host = Host()

    def process_request(connection, request):
        if request.path.startswith("/api/device"):
            body = json.dumps(
                {
                    "token": "fake-audio-token",
                    "device_name": "Fake Desk (with sound)",
                    "version": "0.12.95-fake",
                }
            )
            print(f"http {request.path} -> token", flush=True)
            return connection.respond(200, body + "\n")
        if request.path.startswith("/healthz"):
            return connection.respond(200, '{"status":"ok","sessions":1}\n')
        return None

    async def run() -> None:
        async with serve(
            lambda conn: handler(conn, host),
            args.host,
            args.port,
            max_size=None,
            process_request=process_request,
        ):
            print(f"fake audio host on ws://{args.host}:{args.port}", flush=True)
            await asyncio.Future()

    asyncio.run(run())


if __name__ == "__main__":
    main()
