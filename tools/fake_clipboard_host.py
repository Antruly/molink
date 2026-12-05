#!/usr/bin/env python3
"""A fake host with a file clipboard, for the phone's clipboard panel.

The lab's real hosts rarely carry files on their clipboard and a headless
emulator cannot ask one to, so the `clipboard-pull` path (protocol 4.9) has no
end-to-end target without this stand-in. It speaks the pieces the session
needs and records every range the phone asks for:

  * `/api/device` answers like a loopback core, so the phone gets a session
    token instead of the code box;
  * `welcome` declares `clipboard: true` and `clipboard_pull: true`, plus a
    single 640x360 BGRA tile so the session page is alive in pull mode;
  * on hello it announces the clipboard the way a real host does: first the
    raw `text/uri-list` text, then the id list as `clipboard-sync.files`
    (the client must ignore the text half and keep the files);
  * `{"type":"file","action":"clipboard-pull","id","offset","length"}` is
    answered with a `0x18` packet carrying at most 256 KiB, exactly the
    layout of `docs/protocol.md`;
  * `ping` is answered with its own timestamp (the client reconnects after
    15 s of silence and clears its state otherwise).

The file bytes are deterministic and their sha256 is printed at startup, so
the copy the phone saves can be compared without guessing.

Usage:
  python3 tools/fake_clipboard_host.py --port 40861

Then connect the phone to `10.0.2.2:40861`; open the clipboard panel, and a
`clipboard-pull` line appears for every range. The saved file lives under
`/sdcard/Download/moLink/` on the phone.
"""

import argparse
import asyncio
import hashlib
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
PACKET_TYPE_CLIPBOARD_FILE = 0x18
PACKET_FLAG_KEYFRAME = 1

SCREEN_W = 640
SCREEN_H = 360
CANVAS = bytes((0x38, 0x29, 0x1E, 0xFF))  # BGRA dark blue
BAND = bytes((0xD4, 0xEA, 0x5E, 0xFF))    # BGRA teal

CHUNK = 256 * 1024


def packet(seq: int, payload: bytes, kind: int = PACKET_TYPE_FRAME,
           flags: int = PACKET_FLAG_KEYFRAME) -> bytes:
    header = struct.pack(
        "<4sBBHIIQII",
        PACKET_MAGIC,
        1,                     # protocol version
        kind,
        flags,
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


def clipboard_bytes(name: str, size: int) -> bytes:
    """Deterministic content: a per-file seed repeating every 4 KiB, with the
    last bytes carrying the name so two files never hash alike."""
    seed = hashlib.sha256(name.encode()).digest() * 128   # 4096 bytes
    body = (seed * (size // len(seed) + 1))[:size]
    if size >= len(name):
        body = body[: size - len(name)] + name.encode()[:size]
    return body


# A 300 KiB file needs two ranges (256 KiB + 44 KiB); the small one fits in one.
FILES = [
    {"id": 1, "name": "clip-big.bin", "data": clipboard_bytes("clip-big.bin", 300 * 1024 + 7)},
    {"id": 2, "name": "clip-note.txt", "data": clipboard_bytes("clip-note.txt", 20)},
]

# A clipboard that changes between announcement and pull: the host announces a
# file, then answers every range with status 2. `--with-gone-file` adds it, so
# the client's refusal path (no half file left behind) has an end-to-end target.
GONE_FILE = {"id": 3, "name": "clip-gone.bin", "data": b"", "size": 4096, "gone": True}


def describe_pull(doc: dict) -> str:
    return (f"clipboard-pull id={doc.get('id')} offset={doc.get('offset')} "
            f"length={doc.get('length')}")


class Host:
    def __init__(self, with_gone_file: bool = False) -> None:
        self.seq = 0
        self.phase = 0
        self.pulls = 0
        self.files = FILES + ([GONE_FILE] if with_gone_file else [])

    def welcome(self, name: str) -> dict:
        return {
            "type": "welcome",
            "session": "fake-clipboard-session",
            "session_id": 1,
            "protocol": 1,
            "service": "moLink fake clipboard host",
            "version": "0.12.100-fake",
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
                {"index": 0, "name": "剪贴板测试", "x": 0, "y": 0,
                 "width": SCREEN_W, "height": SCREEN_H, "primary": True},
            ],
            "display_index": 0,
            "video_push": False,
            "clipboard": True,
            "clipboard_pull": True,
            "audio": False,
            "name": name,
        }

    def files_message(self) -> dict:
        return {
            "type": "clipboard-sync",
            "files": [
                {"id": f["id"], "name": f["name"], "size": f.get("size", len(f["data"])),
                 "path": f"C:/fake/{f['name']}"}
                for f in self.files
            ],
        }

    def uri_list_text(self) -> dict:
        # The real host announces the same copy as text/uri-list first; a
        # client that treats it as text wipes its file list on every change.
        return {
            "type": "clipboard",
            "text": "".join(f"file:///C:/fake/{f['name']}\r\n" for f in self.files),
        }

    def pull_answer(self, doc: dict) -> bytes:
        """One `0x18` reply: u32 id, u32 status, u64 offset, bytes."""
        self.pulls += 1
        file_id = doc.get("id")
        offset = doc.get("offset", 0)
        length = doc.get("length", CHUNK)
        entry = next((f for f in self.files if f["id"] == file_id), None)
        data = b""
        status = 2                      # clipboard changed / file gone
        if entry is not None and not entry.get("gone"):
            body = entry["data"]
            if not isinstance(offset, int) or not isinstance(length, int) or offset < 0:
                status = 1              # read failure
            elif offset > len(body):
                status = 1
            else:
                take = max(0, min(length, CHUNK, len(body) - offset))
                data = body[offset:offset + take]
                status = 0
        payload = struct.pack("<IIQ", file_id if isinstance(file_id, int) else 0,
                              status, offset if isinstance(offset, int) else 0) + data
        print(f"  -> 0x18 id={file_id} status={status} offset={offset} bytes={len(data)}",
              flush=True)
        return packet(self.seq, payload, PACKET_TYPE_CLIPBOARD_FILE, 0)

    def next_frame(self) -> bytes:
        self.seq += 1
        self.phase += 1
        return screen_frame(self.seq, self.phase)


FRAME_INTERVAL = 0.2


async def handler(conn, host: Host) -> None:
    peer = conn.remote_address
    print(f"connect from {peer}", flush=True)
    send_lock = asyncio.Lock()
    stopped = asyncio.Event()

    async def send(payload) -> None:
        async with send_lock:
            await conn.send(payload)

    async def frame_clock() -> None:
        while not stopped.is_set():
            await asyncio.sleep(FRAME_INTERVAL)
            await send(host.next_frame())

    clock = asyncio.create_task(frame_clock())
    try:
        async for message in conn:
            if not isinstance(message, str):
                print(f"binary from client: {len(message)} bytes", flush=True)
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
                    f"clipboard_pull={doc.get('clipboard_pull')}",
                    flush=True,
                )
                await send(json.dumps(host.welcome(name)))
                await send(json.dumps(host.uri_list_text()))
                await send(json.dumps(host.files_message()))
            elif kind == "ping":
                await send(json.dumps({"type": "pong", "t": doc.get("t", 0)}))
            elif kind == "clipboard":
                action = doc.get("action")
                print(f"clipboard {action}", flush=True)
                await send(json.dumps(host.uri_list_text()))
                await send(json.dumps(host.files_message()))
            elif kind == "file" and doc.get("action") == "clipboard-pull":
                print(describe_pull(doc), flush=True)
                await send(host.pull_answer(doc))
            elif kind == "request-keyframe":
                await send(host.next_frame())
            elif kind == "session-preset":
                await send(json.dumps({"type": "session-preset", "applied": False,
                                       "preset": doc.get("preset")}))
            # viewer stats, video-push leases and display messages need no
            # answer for a clipboard test
    except websockets.exceptions.ConnectionClosed as exc:
        print(f"connection closed: {exc}", flush=True)
    finally:
        stopped.set()
        clock.cancel()
        print(f"disconnect {peer}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40861)
    parser.add_argument("--with-gone-file", action="store_true",
                        help="also announce a file whose ranges answer status 2")
    args = parser.parse_args()

    host = Host(with_gone_file=args.with_gone_file)
    for entry in host.files:
        print(f"file {entry['id']} {entry['name']} {len(entry['data'])} bytes "
              f"sha256={hashlib.sha256(entry['data']).hexdigest()}", flush=True)

    def process_request(connection, request):
        if request.path.startswith("/api/device"):
            body = json.dumps(
                {
                    "token": "fake-clipboard-token",
                    "device_name": "Fake clipboard desk",
                    "version": "0.12.100-fake",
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
                f"fake clipboard host on ws://{args.host}:{args.port} "
                f"({SCREEN_W}x{SCREEN_H} tiles, {len(host.files)} clipboard files)",
                flush=True,
            )
            await asyncio.Future()

    asyncio.run(run())


if __name__ == "__main__":
    main()
