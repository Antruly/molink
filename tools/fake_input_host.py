#!/usr/bin/env python3
"""A fake host that records the input events a client sends.

The lab's local core captures a black Wayland desktop, so a key or pointer
injection cannot be read back from a screenshot; and a physical keyboard on
the phone (Bluetooth or OTG) has no other way to prove where its keys went.
This stand-in speaks the pieces the session needs and prints every `input`
message it receives:

  * `/api/device` answers like a loopback core, so the phone gets a session
    token instead of the code box;
  * `welcome` is a single 640x360 BGRA tile screen with `video_push: false`,
    so the client keeps pulling frames and the session page is alive;
  * every `input` message is printed verbatim (one line, JSON), which is the
    evidence for what the phone sent: key codes, modifiers and their order;
  * `ping` is answered with its own timestamp, because a client that stops
    getting pongs reconnects every 15 s and clears latched modifiers;
  * `clipboard` is declared off so no clipboard announcement steals focus.

Usage:
  python3 tools/fake_input_host.py --port 40851

Then connect the phone to `10.0.2.2:40851` (emulator alias) and press keys:
`adb shell input keyevent 29` is a hardware A, and
`adb shell input keycombination 113 29` is Ctrl+A from a physical keyboard.
Keep the log tail in view; one `input` line per batch, in order.
"""

import argparse
import asyncio
import json
import struct
import time

try:
    import websockets
    from websockets.asyncio.server import serve
except ImportError:  # pragma: no cover - environment, not logic
    raise SystemExit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_FLAG_KEYFRAME = 1

SCREEN_W = 640
SCREEN_H = 360
CANVAS = bytes((0x38, 0x29, 0x1E, 0xFF))  # BGRA dark blue
BAND = bytes((0xD4, 0xEA, 0x5E, 0xFF))    # BGRA teal


def packet(seq: int, payload: bytes) -> bytes:
    header = struct.pack(
        "<4sBBHIIQII",
        PACKET_MAGIC,
        1,                     # protocol version
        PACKET_TYPE_FRAME,
        PACKET_FLAG_KEYFRAME,
        1,                     # session id
        seq,
        int(time.time() * 1_000_000),
        len(payload),
        0,
    )
    return header + payload


def screen_frame(seq: int, phase: int) -> bytes:
    """One full-screen BGRA tile with a moving band, so the picture is alive."""
    band_w = max(8, SCREEN_W // 8)
    left = (phase * 24) % max(1, SCREEN_W - band_w)
    row = CANVAS * left + BAND * band_w + CANVAS * (SCREEN_W - left - band_w)
    tile = row * SCREEN_H

    body = struct.pack(
        "<IHBBHHHH",
        seq,
        1,                     # tile_count
        1,                     # codec: bgra
        PACKET_FLAG_KEYFRAME,  # frame flags: independent picture
        SCREEN_W,
        SCREEN_H,
        SCREEN_W,
        SCREEN_H,
    )
    body += struct.pack(
        "<HHHHB3sI",
        0, 0, SCREEN_W, SCREEN_H,
        1 | 2,                 # tile flags: changed + keyframe
        b"\0\0\0",
        len(tile),
    )
    return packet(seq, body + tile)


def describe_input(doc: dict) -> str:
    """The `input` message as one readable line, events in wire order."""
    events = doc.get("events")
    if not isinstance(events, list):
        events = [doc]
    parts = []
    for event in events:
        if not isinstance(event, dict):
            continue
        kind = event.get("k")
        if kind == "key":
            parts.append(f"{'down' if event.get('down', True) else 'up'} {event.get('code')}")
        elif kind == "text":
            parts.append(f"text {event.get('text')!r}")
        elif kind == "move":
            parts.append(f"move {event.get('x')},{event.get('y')}")
        elif kind == "button":
            parts.append(f"button {event.get('button')} {'down' if event.get('down', True) else 'up'}")
        elif kind == "wheel":
            parts.append(f"wheel {event.get('dx')},{event.get('dy')}")
        else:
            parts.append(json.dumps(event, ensure_ascii=False))
    return " | ".join(parts)


class Host:
    def __init__(self) -> None:
        self.seq = 0
        self.phase = 0
        self.inputs = 0

    def welcome(self, name: str) -> dict:
        return {
            "type": "welcome",
            "session": "fake-input-session",
            "session_id": 1,
            "protocol": 1,
            "service": "moLink fake input host",
            "version": "0.12.98-fake",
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
            "displays": [
                {"index": 0, "name": "输入测试", "x": 0, "y": 0,
                 "width": SCREEN_W, "height": SCREEN_H, "primary": True},
            ],
            "display_index": 0,
            # Pull mode: the client asks for frames, which keeps the session
            # page painting without a stream encoder.
            "video_push": False,
            "clipboard": False,
            "audio": False,
            "name": name,
        }

    def next_frame(self) -> bytes:
        self.seq += 1
        self.phase += 1
        return screen_frame(self.seq, self.phase)

    def record(self, doc: dict) -> None:
        self.inputs += 1
        print(f"input #{self.inputs}: {describe_input(doc)}", flush=True)
        print(f"  raw {json.dumps(doc, ensure_ascii=False)}", flush=True)


FRAME_INTERVAL = 0.1


async def handler(conn, host: Host) -> None:
    peer = conn.remote_address
    print(f"connect from {peer}", flush=True)
    send_lock = asyncio.Lock()
    stopped = asyncio.Event()

    async def send(payload) -> None:
        async with send_lock:
            await conn.send(payload)

    async def frame_clock() -> None:
        # Frames go out on their own task so `ping` is answered from the read
        # loop without waiting behind a tile build: a fake host that stalls its
        # own pong makes the client reconnect and clears its modifier state.
        while not stopped.is_set():
            await asyncio.sleep(FRAME_INTERVAL)
            await send(host.next_frame())

    clock = asyncio.create_task(frame_clock())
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
                    f"hello from {name!r} token={doc.get('token')!r} "
                    f"intent={doc.get('intent')!r}",
                    flush=True,
                )
                await send(json.dumps(host.welcome(name)))
            elif kind == "ping":
                await send(json.dumps({"type": "pong", "t": doc.get("t", 0)}))
            elif kind == "input":
                host.record(doc)
            elif kind == "request-keyframe":
                await send(host.next_frame())
            elif kind == "request-frame":
                # The clock already pushes at 10 fps; answering every pull
                # would double the frame rate.
                pass
            elif kind == "session-preset":
                await send(
                    json.dumps({"type": "session-preset", "applied": False,
                                "preset": doc.get("preset")})
                )
            # viewer stats, video-push leases and display messages need no
            # answer for an input test
    except websockets.exceptions.ConnectionClosed as exc:
        # A client that is force-stopped or goes to sleep drops the socket
        # without a close frame; that is a test action, not a host failure.
        print(f"connection closed: {exc}", flush=True)
    finally:
        stopped.set()
        clock.cancel()
        print(f"disconnect {peer}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40851)
    args = parser.parse_args()

    host = Host()

    def process_request(connection, request):
        if request.path.startswith("/api/device"):
            body = json.dumps(
                {
                    "token": "fake-input-token",
                    "device_name": "Fake input desk",
                    "version": "0.12.98-fake",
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
            print(
                f"fake input host on ws://{args.host}:{args.port} "
                f"({SCREEN_W}x{SCREEN_H} tiles, input recorded)",
                flush=True,
            )
            await asyncio.Future()

    asyncio.run(run())


if __name__ == "__main__":
    main()
