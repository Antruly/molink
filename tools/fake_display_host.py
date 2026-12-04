#!/usr/bin/env python3
"""A two-screen fake host for the Android monitor picker.

A real multi-monitor host is not available in this lab (the local core captures
with x11-shm and the Windows VMs have one virtual VGA adapter), so the client
half of the `display` protocol is exercised against this stand-in:

  * `/api/device` answers like a loopback core, so the phone gets a session
    token instead of the code box;
  * `welcome` lists two displays with `display_index: 0`;
  * every `request-frame` / `request-keyframe` is answered with one full-screen
    BGRA tile whose colour and size depend on the captured screen, so a switch
    is visible in the picture and in the toolbar resolution;
  * `{"type":"display","index":N}` is acknowledged with the same message shape
    the core sends and followed by a keyframe of the new screen.

Usage:
  python3 tools/fake_display_host.py --port 40795

Requires the `websockets` package. Prints one line per state change; keep it
running while the phone connects and switch screens from the 画面 panel.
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

# Two screens with clearly different sizes and colours: the picture, the
# toolbar's "WxH" and the host's own logs all change on a switch.
DISPLAYS = [
    {
        "index": 0,
        "name": "主屏",
        "x": 0,
        "y": 0,
        "width": 640,
        "height": 360,
        "primary": True,
        # BGRA: dark blue canvas, teal band.
        "canvas": bytes((0x38, 0x29, 0x1E, 0xFF)),
        "band": bytes((0xD4, 0xEA, 0x5E, 0xFF)),
    },
    {
        "index": 1,
        "name": "副屏",
        "x": 640,
        "y": 0,
        "width": 800,
        "height": 600,
        "primary": False,
        # BGRA: dark purple canvas, amber band.
        "canvas": bytes((0x33, 0x16, 0x2B, 0xFF)),
        "band": bytes((0x6D, 0xC6, 0xFF, 0xFF)),
    },
]


def wire_displays() -> list:
    """The monitor list as the host sends it; the colour fields are local."""
    return [
        {key: display[key] for key in ("index", "name", "x", "y", "width", "height", "primary")}
        for display in DISPLAYS
    ]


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


def screen_frame(seq: int, display: dict, phase: int) -> bytes:
    """One full-screen BGRA tile with a band that moves, so the phone shows
    something alive rather than a static block."""
    w = display["width"]
    h = display["height"]
    canvas = display["canvas"]
    band = display["band"]
    band_w = max(8, w // 8)
    left = (phase * 24) % max(1, w - band_w)
    row = canvas * left + band * band_w + canvas * (w - left - band_w)
    tile = row * h

    body = struct.pack(
        "<IHBBHHHH",
        seq,
        1,                     # tile_count
        1,                     # codec: bgra
        PACKET_FLAG_KEYFRAME,  # frame flags: independent picture
        w,
        h,
        w,
        h,
    )
    body += struct.pack(
        "<HHHHB3sI",
        0, 0, w, h,
        1 | 2,                 # tile flags: changed + keyframe
        b"\0\0\0",
        len(tile),
    )
    return packet(seq, body + tile)


class Host:
    def __init__(self) -> None:
        self.current = 0
        self.seq = 0
        self.phase = 0

    def welcome(self, name: str) -> dict:
        display = DISPLAYS[self.current]
        return {
            "type": "welcome",
            "session": "fake-display-session",
            "session_id": 1,
            "protocol": 1,
            "service": "moLink fake multi-display host",
            "version": "0.12.73-fake",
            "transport": "websocket",
            "transport_path": "direct",
            "tiles": {
                "screen_w": display["width"],
                "screen_h": display["height"],
                "tile_w": display["width"],
                "tile_h": display["height"],
                "codec": "bgra",
                "backend": "synthetic",
                "synthetic": True,
            },
            "video_mode": "tiles",
            "displays": wire_displays(),
            "display_index": self.current,
            # No stream: the client stays on the tile path, which is what the
            # picker's picture test needs.
            "video_push": False,
            "clipboard": False,
            "name": name,
        }

    def next_frame(self) -> bytes:
        self.seq += 1
        self.phase += 1
        return screen_frame(self.seq, DISPLAYS[self.current], self.phase)

    def switch(self, index: int) -> dict:
        self.current = index
        return {
            "type": "display",
            "index": index,
            "displays": wire_displays(),
            "display_index": index,
        }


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
        # own pong would report a latency the client would then act on.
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
                    f"hello from {name!r} session={doc.get('session')!r} "
                    f"token={doc.get('token')!r}",
                    flush=True,
                )
                await send(json.dumps(host.welcome(name)))
                print(
                    f"welcome: display {host.current} "
                    f"{DISPLAYS[host.current]['width']}x{DISPLAYS[host.current]['height']}",
                    flush=True,
                )
            elif kind == "ping":
                await send(json.dumps({"type": "pong", "t": doc.get("t", 0)}))
            elif kind == "request-keyframe":
                # The clock would deliver one within a tick; a keyframe asked
                # for explicitly is answered at once so a re-attached surface
                # never waits for the next tick.
                await send(host.next_frame())
            elif kind == "request-frame":
                # The clock already pushes at 10 fps; answering every pull with
                # another full frame would double the rate for no gain.
                pass
            elif kind == "display":
                index = doc.get("index")
                if not isinstance(index, int) or not any(d["index"] == index for d in DISPLAYS):
                    print(f"display: rejected index {index!r}", flush=True)
                    await send(
                        json.dumps({"type": "error", "code": "bad_display", "message": "unknown display"})
                    )
                    continue
                print(f"display: switch {host.current} -> {index}", flush=True)
                await send(json.dumps(host.switch(index)))
                await send(host.next_frame())
            elif kind == "session-preset":
                await send(
                    json.dumps({"type": "session-preset", "applied": False, "preset": doc.get("preset")})
                )
            # viewer stats, video-push leases and clipboard traffic need no answer
    finally:
        stopped.set()
        clock.cancel()
        print(f"disconnect {peer}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40795)
    args = parser.parse_args()

    host = Host()

    def process_request(connection, request):
        if request.path.startswith("/api/device"):
            body = json.dumps(
                {
                    "token": "fake-display-token",
                    "device_name": "Fake Desk (two screens)",
                    "version": "0.12.73-fake",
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
                f"fake multi-display host on ws://{args.host}:{args.port} "
                f"({len(DISPLAYS)} screens)",
                flush=True,
            )
            await asyncio.Future()

    asyncio.run(run())


if __name__ == "__main__":
    main()
