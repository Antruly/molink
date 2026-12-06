#!/usr/bin/env python3
"""A fake host that serves one slow file download and records `file` messages.

The real core sends a download as fast as the link allows, so a transfer that
has to be cancelled mid-flight finishes before a screenshot can be read. This
stand-in answers the session, the folder listing and the download request, then
hands out 64 KiB ranges with a fixed delay, which keeps `进行中` on screen long
enough to drive 全部取消. Every `file` message the phone sends is printed, so
the cancel that reaches the host is visible with its transfer id.

Usage:
  python3 tools/fake_file_host.py --port 40871 [--size-mb 50] [--delay 0.05]

Then connect the phone to `10.0.2.2:40871`, open 文件传输, and tap the big file.
"""

import argparse
import asyncio
import json
import os
import struct
import time

try:
    import websockets
    from websockets.asyncio.server import serve
except ImportError:  # pragma: no cover - environment, not logic
    raise SystemExit("this check needs the `websockets` package")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FILE_DATA = 0x12
TRANSFER_ID = 7

SCREEN_W = 640
SCREEN_H = 360
CANVAS = bytes((0x38, 0x29, 0x1E, 0xFF))


def header(packet_type: int, payload_len: int) -> bytes:
    return struct.pack(
        "<4sBBHIIQII",
        PACKET_MAGIC,
        1,
        packet_type,
        0,
        1,
        0,
        int(time.time() * 1_000_000),
        payload_len,
        0,
    )


def frame_packet() -> bytes:
    tile = CANVAS * (SCREEN_W * SCREEN_H)
    body = struct.pack("<IHBBHHHH", 1, 1, 1, 1, SCREEN_W, SCREEN_H, SCREEN_W, SCREEN_H)
    body += struct.pack("<HHHHB3sI", 0, 0, SCREEN_W, SCREEN_H, 1 | 2, b"\0\0\0", len(tile))
    return header(0x02, len(body) + len(tile)) + body + tile


def file_chunk(file_id: int, offset: int, data: bytes) -> bytes:
    payload = struct.pack("<IIQ", file_id, 0, offset) + data
    return header(PACKET_TYPE_FILE_DATA, len(payload)) + payload


class Host:
    def __init__(self, size: int, delay: float, upload_dir: str, clipboard: bool) -> None:
        self.size = size
        self.delay = delay
        self.cancelled = False
        self.sent_bytes = 0
        self.message_no = 0
        # Uploads: one `offer` per picked file, bytes arrive as 0x12 packets,
        # `complete` closes the row and `done` hands the phone the absolute
        # path the host would have written. The clipboard pick then sends those
        # paths back in one `clipboard-set`, which this harness answers like a
        # host with a working file clipboard (--no-clipboard reproduces a core
        # built without one).
        self.upload_dir = upload_dir
        self.clipboard = clipboard
        self.uploads: dict[int, dict] = {}
        self.next_upload_id = 100
        self.clipboard_sets = 0
        os.makedirs(self.upload_dir, exist_ok=True)

    def welcome(self, name: str) -> dict:
        return {
            "type": "welcome",
            "session": "fake-file-session",
            "session_id": 1,
            "protocol": 1,
            "service": "moLink fake file host",
            "version": "0.12.103-fake",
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
                {"index": 0, "name": "文件测试", "x": 0, "y": 0,
                 "width": SCREEN_W, "height": SCREEN_H, "primary": True},
            ],
            "display_index": 0,
            "video_push": False,
            "clipboard": self.clipboard,
            "clipboard_pull": False,
            "capabilities": {
                "screen": True,
                "input": True,
                "clipboard_read": True,
                "clipboard_write": self.clipboard,
                "files_read": True,
                "files_write": True,
                "audio": False,
            },
            "audio": False,
            "name": name,
        }

    def entry(self, name: str) -> dict:
        return {"name": name, "dir": False, "size": self.size, "path": "/fake/" + name}

    def record(self, doc: dict) -> None:
        self.message_no += 1
        print(f"file #{self.message_no}: {json.dumps(doc, ensure_ascii=False)}", flush=True)


async def handler(conn, host: Host) -> None:
    peer = conn.remote_address
    print(f"connect from {peer}", flush=True)
    send_lock = asyncio.Lock()

    async def send(payload) -> None:
        async with send_lock:
            await conn.send(payload)

    try:
        async for message in conn:
            if not isinstance(message, str):
                if len(message) >= 32 + 16 and message[5] == PACKET_TYPE_FILE_DATA:
                    file_id, _flags, offset = struct.unpack_from("<IIQ", message, 32)
                    data = message[48:]
                    entry = host.uploads.get(file_id)
                    if entry is not None and data:
                        entry["buf"][offset:offset + len(data)] = data
                        entry["received"] = max(entry["received"], offset + len(data))
                        if entry["received"] >= entry["next_ack"]:
                            entry["next_ack"] += 1024 * 1024
                            await send(json.dumps({
                                "type": "file", "action": "file-ack",
                                "id": file_id, "received": entry["received"],
                            }))
                continue
            try:
                doc = json.loads(message)
            except json.JSONDecodeError:
                continue
            kind = doc.get("type")
            if kind == "hello":
                print(f"hello from {doc.get('name')!r} intent={doc.get('intent')!r}", flush=True)
                await send(json.dumps(host.welcome(doc.get("name") or "fake client")))
                await send(frame_packet())
            elif kind == "ping":
                await send(json.dumps({"type": "pong", "t": doc.get("t", 0)}))
            elif kind == "request-frame":
                await send(frame_packet())
            elif kind == "file":
                host.record(doc)
                action = doc.get("action")
                if action == "browse":
                    await send(json.dumps({
                        "type": "file",
                        "action": "listing",
                        "ok": True,
                        "path": "/fake",
                        "parent": "",
                        "root": "/fake",
                        "entries": [host.entry("big.bin"), host.entry("small.bin")],
                    }))
                elif action == "request":
                    await send(json.dumps({
                        "type": "file",
                        "action": "sending",
                        "id": TRANSFER_ID,
                        "name": "big.bin",
                        "size": host.size,
                        "path": doc.get("path", "/fake/big.bin"),
                    }))
                elif action == "pull":
                    if host.cancelled:
                        print("pull after cancel ignored", flush=True)
                        continue
                    offset = int(doc.get("offset", 0))
                    remaining = host.size - offset
                    if remaining <= 0:
                        await send(json.dumps({"type": "file", "action": "eof",
                                               "id": TRANSFER_ID}))
                        continue
                    await asyncio.sleep(host.delay)
                    chunk = min(64 * 1024, remaining)
                    data = bytes((offset + i) & 0xFF for i in range(chunk))
                    await send(file_chunk(TRANSFER_ID, offset, data))
                    host.sent_bytes += chunk
                elif action == "cancel":
                    host.cancelled = True
                    print(f"CANCEL RECEIVED id={doc.get('id')} after {host.sent_bytes} bytes",
                          flush=True)
                    await send(json.dumps({"type": "file", "action": "cancelled",
                                           "id": TRANSFER_ID}))
                elif action == "offer":
                    name = str(doc.get("name") or "upload.bin")
                    size = int(doc.get("size") or 0)
                    file_id = host.next_upload_id
                    host.next_upload_id += 1
                    host.uploads[file_id] = {
                        "name": name, "size": size, "received": 0,
                        "next_ack": 1024 * 1024, "buf": bytearray(size),
                    }
                    print(f"offer id={file_id} name={name!r} size={size} dest={doc.get('dest')!r}",
                          flush=True)
                    await send(json.dumps({
                        "type": "file", "action": "accept", "id": file_id,
                        "chunk": 256 * 1024, "dir": host.upload_dir,
                    }))
                elif action == "complete":
                    file_id = int(doc.get("id") or 0)
                    entry = host.uploads.get(file_id)
                    if entry is None:
                        await send(json.dumps({"type": "file", "action": "done",
                                               "id": file_id, "ok": False}))
                        continue
                    path = os.path.join(host.upload_dir, entry["name"])
                    stem, ext = os.path.splitext(path)
                    bump = 1
                    while os.path.exists(path):
                        path = f"{stem} ({bump}){ext}"
                        bump += 1
                    with open(path, "wb") as out:
                        out.write(bytes(entry["buf"]))
                    entry["path"] = path
                    entry["done"] = True
                    print(f"complete id={file_id} name={entry['name']!r} "
                          f"received={entry['received']} path={path}", flush=True)
                    await send(json.dumps({"type": "file", "action": "done",
                                           "id": file_id, "ok": True, "path": path}))
                elif action == "clipboard-set":
                    host.clipboard_sets += 1
                    paths = [str(p) for p in (doc.get("paths") or []) if isinstance(p, str)]
                    present = [p for p in paths if os.path.isfile(p)]
                    print(f"clipboard-set #{host.clipboard_sets} paths={paths} "
                          f"present={len(present)}", flush=True)
                    if not host.clipboard:
                        await send(json.dumps({
                            "type": "file", "action": "clipboard", "ok": False,
                            "message": "the host clipboard does not support file lists",
                        }))
                    elif not present:
                        await send(json.dumps({
                            "type": "file", "action": "clipboard", "ok": False,
                            "message": "no valid files to copy",
                        }))
                    else:
                        await send(json.dumps({
                            "type": "file", "action": "clipboard", "ok": True,
                            "count": len(present),
                        }))
    except websockets.exceptions.ConnectionClosed as exc:
        print(f"connection closed: {exc}", flush=True)
    finally:
        print(f"disconnect {peer} bytes_sent={host.sent_bytes}", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40871)
    parser.add_argument("--size-mb", type=int, default=50)
    parser.add_argument("--delay", type=float, default=0.05)
    parser.add_argument("--upload-dir", default="/tmp/molink-fake-uploads")
    parser.add_argument("--no-clipboard", action="store_true",
                        help="answer clipboard-set like a core without a file clipboard")
    args = parser.parse_args()

    host = Host(args.size_mb * 1024 * 1024, args.delay, args.upload_dir,
                not args.no_clipboard)

    def process_request(connection, request):
        if request.path.startswith("/api/device"):
            body = json.dumps({"token": "fake-file-token", "device_name": "Fake file desk",
                               "version": "0.12.103-fake"})
            print(f"http {request.path} -> token", flush=True)
            return connection.respond(200, body + "\n")
        if request.path.startswith("/healthz"):
            return connection.respond(200, '{"status":"ok","sessions":1}\n')
        return None

    async def run() -> None:
        async with serve(lambda conn: handler(conn, host), args.host, args.port,
                         max_size=None, process_request=process_request):
            print(f"fake file host on ws://{args.host}:{args.port} "
                  f"size={args.size_mb}MB delay={args.delay}s", flush=True)
            await asyncio.Future()

    asyncio.run(run())


if __name__ == "__main__":
    main()
