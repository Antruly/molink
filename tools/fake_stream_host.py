#!/usr/bin/env python3
"""A fake host that serves a real VP9 or AV1 stream, for the Android video path.

The local lab has no host that produces a VP9 stream (the dev core's capture is
a 640x360 synthetic tile source) and the Windows VMs are not always reachable,
so the client half of the stream path — `welcome` with `video_push`, MediaCodec
decoding, the surface re-attach on page return — is exercised against this
stand-in:

  * `/api/device` answers like a loopback core, so the phone gets a session
    token instead of the code box;
  * `welcome` advertises `stream_codecs: ["vp9", "tiles"]` and `video_push`;
  * MOLK frame packets wrap the frames of a pre-encoded VP9 IVF clip, one
    full-screen tile entry per packet, with the keyframe flag carried on the
    picture that really is a VP9 keyframe;
  * `video-push` on/off is honoured like a real host: while the client is not
    watching nothing is sent, and after `on` the first keyframe is delayed by
    `--keyframe-delay` seconds so the client's placeholder-before-keyframe path
    is observable in a screenshot;
  * `request-keyframe` restarts the clip at its next keyframe;
  * `session-preset` is answered like a real host: `applied` with the encoder's
    `actual` values, an encoder restart (pause + keyframe) when the plan stays
    on the stream, and a switch to BGRA tiles for the 无损 plan (`format
    bgra`); the fps of the plan becomes the push cadence;
  * `ping` is answered with `pong` so the client's silence watchdog stays quiet.

Usage:
  python3 tools/fake_stream_host.py --port 40791 [--keyframe-delay 1.2] [--prime-tile]

The clip is made with ffmpeg on first use (640x360, 24 fps, VP9, 24-frame GOP)
and cached under the scratch directory; pass `--clip file.ivf` to use another.

Requires the `websockets` package and ffmpeg with libvpx-vp9.
"""

import argparse
import asyncio
import json
import os
import struct
import subprocess
import sys
import tempfile
import time

try:
    import websockets
    from websockets.asyncio.server import serve
except ImportError:  # pragma: no cover - environment, not logic
    raise SystemExit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
TILE_ENTRY_BYTES = 16

CODEC_BGRA = 1
CODEC_AV1_STREAM = 12
CODEC_VP9_STREAM = 16
STREAM_CODES = {"vp9": CODEC_VP9_STREAM, "av1": CODEC_AV1_STREAM}
FRAME_FLAG_KEYFRAME = 1
TILE_FLAG_CHANGED = 1
TILE_FLAG_KEYFRAME = 2

WIDTH = 640
HEIGHT = 360


def default_clip(codec: str = "vp9") -> str:
    """A moving test pattern, encoded once and cached."""
    scratch = os.environ.get("BH_AGENT_WORKSPACE") or tempfile.gettempdir()
    os.makedirs(scratch, exist_ok=True)
    path = os.path.join(scratch, f"fake-stream-640x360-{codec}.ivf")
    if os.path.exists(path) and os.path.getsize(path) > 1024:
        return path
    if codec == "av1":
        encoder = ["-c:v", "libaom-av1", "-g", "24", "-b:v", "500k",
                   "-cpu-used", "8", "-row-mt", "1"]
    else:
        encoder = ["-c:v", "libvpx-vp9", "-g", "24", "-b:v", "600k"]
    subprocess.run(
        [
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
            "-f", "lavfi", "-i", f"testsrc2=size={WIDTH}x{HEIGHT}:rate=24",
            "-t", "4",
            *encoder, "-pix_fmt", "yuv420p",
            path,
        ],
        check=True,
    )
    return path


def load_ivf(path: str) -> tuple[int, int, list[tuple[bytes, bool]]]:
    """Return (width, height, [(frame bytes, is_keyframe), ...])."""
    data = open(path, "rb").read()
    if data[:4] != b"DKIF":
        raise SystemExit(f"{path} is not an IVF file")
    width, height = struct.unpack_from("<HH", data, 12)
    pos = 32
    bodies: list[bytes] = []
    while pos + 12 <= len(data):
        size = struct.unpack_from("<I", data, pos)[0]
        pos += 12
        payload = data[pos:pos + size]
        if len(payload) != size:
            break
        pos += size
        bodies.append(payload)
    if not bodies:
        raise SystemExit(f"{path} has no frames")
    # The VP9 uncompressed header is variable-length and VP9 wraps several
    # coded frames in one IVF sample, so the frame type is read from the
    # decoder instead of guessed from a byte: ffprobe lists key_frame per
    # coded frame, which for this purpose equals the IVF frame order.
    keyframes = {0}
    try:
        out = subprocess.run(
            ["ffprobe", "-hide_banner", "-loglevel", "error", "-select_streams", "v",
             "-show_entries", "frame=key_frame", "-of", "csv=p=0", path],
            check=True, capture_output=True, text=True,
        ).stdout.split()
        if len(out) == len(bodies):
            keyframes = {i for i, flag in enumerate(out) if flag.strip() == "1"}
        else:
            print(f"warning: ffprobe listed {len(out)} frames for {len(bodies)} IVF "
                  f"samples; using the first one as the only keyframe", flush=True)
    except (OSError, subprocess.CalledProcessError) as error:
        print(f"warning: ffprobe failed ({error}); using frame 0 as the keyframe", flush=True)
    keyframes.add(0)
    return width, height, [(body, i in keyframes) for i, body in enumerate(bodies)]


def packet(seq: int, payload: bytes, keyframe: bool) -> bytes:
    header = struct.pack(
        "<4sBBHIIQII",
        PACKET_MAGIC,
        1,                     # protocol version
        PACKET_TYPE_FRAME,
        FRAME_FLAG_KEYFRAME if keyframe else 0,
        1,                     # session id
        seq,
        int(time.time() * 1_000_000),
        len(payload),
        0,
    )
    return header + payload


def stream_frame(seq: int, screen_w: int, screen_h: int, body: bytes, keyframe: bool,
                 codec: int = CODEC_VP9_STREAM) -> bytes:
    """One full-screen stream tile: the access unit is the whole picture."""
    payload = struct.pack(
        "<IHBBHHHH",
        seq,
        1,                     # tile_count
        codec,
        FRAME_FLAG_KEYFRAME if keyframe else 0,
        screen_w,
        screen_h,
        screen_w,
        screen_h,
    )
    payload += struct.pack(
        "<HHHHB3sI",
        0, 0, screen_w, screen_h,
        TILE_FLAG_CHANGED | (TILE_FLAG_KEYFRAME if keyframe else 0),
        b"\0\0\0",
        len(body),
    )
    return packet(seq, payload + body, keyframe)


def tile_frame(seq: int, screen_w: int, screen_h: int) -> bytes:
    """One BGRA tile: what a real host sends before the stream's keyframe."""
    row = bytes((0x38, 0x29, 0x1E, 0xFF)) * screen_w   # canvas colour, BGRA
    tile = row * screen_h
    payload = struct.pack(
        "<IHBBHHHH", seq, 1, CODEC_BGRA, FRAME_FLAG_KEYFRAME,
        screen_w, screen_h, screen_w, screen_h,
    )
    payload += struct.pack(
        "<HHHHB3sI", 0, 0, screen_w, screen_h,
        TILE_FLAG_CHANGED | TILE_FLAG_KEYFRAME, b"\0\0\0", len(tile),
    )
    return packet(seq, payload + tile, True)


class Host:
    def __init__(self, width: int, height: int, frames: list[tuple[bytes, bool]],
                 keyframe_delay: float, prime_tile: bool, fps: float,
                 stall_after: int = 0, stall_for: float = 0.0,
                 switch_delay: float = 0.9, codec: str = "vp9") -> None:
        self.width = width
        self.height = height
        self.frames = frames
        self.codec = codec
        self.keyframe_delay = keyframe_delay
        self.prime_tile = prime_tile
        self.interval = 1.0 / fps
        self.index = 0
        self.seq = 0
        self.pushing = True
        # The route the viewer is on. A real core serves `preset`/stream plans
        # from the encoder and `bgra` (无损) from the tile path, so a preset
        # switch can move one viewer between them without a reconnect.
        self.streaming = True
        self.switch_delay = switch_delay
        # In tile mode a real host sends a tile only when the picture changes,
        # so the fake sends the first couple and then stays quiet: that is what
        # makes the "static desktop on the tile path" state observable.
        self.tiles_sent = 0
        # A capture that goes quiet: after this many pushed frames nothing is
        # sent for a while, while the socket keeps answering pings. That is
        # what a host behind a secure desktop or a restarting encoder looks
        # like from the phone's side.
        self.stall_after = stall_after
        self.stall_for = stall_for

    def welcome(self, name: str) -> dict:
        return {
            "type": "welcome",
            "session": "fake-stream-session",
            "session_id": 1,
            "protocol": 1,
            "service": f"moLink fake {self.codec} stream host",
            "version": "0.12.116-fake",
            "transport": "websocket",
            "transport_path": "direct",
            "tiles": {
                "screen_w": self.width,
                "screen_h": self.height,
                "tile_w": self.width,
                "tile_h": self.height,
                "codec": "bgra",
                "backend": "synthetic",
                "synthetic": True,
            },
            "video_mode": "stream",
            "stream_codecs": [self.codec, "tiles"],
            "codec_preference": self.codec,
            "video_push": True,
            "clipboard": False,
            "audio": False,
            "name": name,
        }

    def first_keyframe_index(self) -> int:
        for i, (_, key) in enumerate(self.frames):
            if key:
                return i
        raise SystemExit("the clip has no keyframe")

    def restart(self) -> None:
        self.index = self.first_keyframe_index()

    def next_frame(self) -> tuple[bytes, bool]:
        body, keyframe = self.frames[self.index]
        self.seq += 1
        frame = stream_frame(self.seq, self.width, self.height, body, keyframe,
                             STREAM_CODES[self.codec])
        self.index += 1
        if self.index >= len(self.frames):
            self.index = self.first_keyframe_index()
        return frame, keyframe


async def handler(conn, host: Host) -> None:
    peer = conn.remote_address
    print(f"connect from {peer}", flush=True)
    send_lock = asyncio.Lock()
    stopped = asyncio.Event()
    pushed = 0
    resume_at = 0.0
    stall_started = False
    stall_until = 0.0

    async def send(payload) -> None:
        async with send_lock:
            await conn.send(payload)

    async def frame_clock() -> None:
        nonlocal pushed, stall_started, stall_until, resume_at
        while not stopped.is_set():
            await asyncio.sleep(host.interval)
            if not host.pushing:
                continue
            now = time.monotonic()
            if host.stall_after and not stall_started and pushed >= host.stall_after:
                stall_started = True
                stall_until = now + host.stall_for
                print(
                    f"stall: no frames for {host.stall_for:.1f}s after {pushed}",
                    flush=True,
                )
            if stall_until:
                if now < stall_until:
                    continue
                # The capture came back: a real host resumes on a keyframe.
                stall_until = 0.0
                host.restart()
                resume_at = now + host.keyframe_delay
                print("stall over: restarting at keyframe", flush=True)
                continue
            if now < resume_at:
                continue
            if not host.streaming:
                # 无损: the host serves BGRA tiles instead of a stream, and
                # only when the picture changes. Two frames establish the
                # picture; after that the desktop is static and quiet.
                if host.tiles_sent < 2:
                    await send(tile_frame(host.seq, host.width, host.height))
                    host.seq += 1
                    host.tiles_sent += 1
                continue
            frame, keyframe = host.next_frame()
            pushed += 1
            await send(frame)
            if pushed == 1 or keyframe:
                print(f"frame {pushed} keyframe={keyframe} seq={host.seq}", flush=True)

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
                print(
                    f"hello from {doc.get('name')!r} session={doc.get('session')!r} "
                    f"vp9={doc.get('vp9_stream')} av1={doc.get('av1_stream')}",
                    flush=True,
                )
                host.pushing = True
                await send(json.dumps(host.welcome(doc.get("name") or "fake client")))
                print(
                    f"welcome: stream_codecs=['{host.codec}', 'tiles'] video_push=True",
                    flush=True,
                )
                if host.prime_tile:
                    # A real host paints one tile frame on the way to the
                    # stream; the client's tile counter then reads non-zero.
                    await send(tile_frame(host.seq, host.width, host.height))
                    print("primed with one bgra tile", flush=True)
            elif kind == "ping":
                await send(json.dumps({"type": "pong", "t": doc.get("t", 0)}))
            elif kind == "video-push":
                # The watch lease is renewed every 10 s while the page is on
                # screen; only the off -> on edge restarts the encoder. A
                # renewal that re-anchored the clip would give the phone a
                # keyframe every 10 s that a real host does not send.
                was_pushing = host.pushing
                host.pushing = bool(doc.get("on"))
                if host.pushing and not was_pushing:
                    host.restart()
                    resume_at = time.monotonic() + host.keyframe_delay
                    print(
                        f"video-push on: keyframe in {host.keyframe_delay:.1f}s", flush=True
                    )
                elif not host.pushing:
                    print(f"video-push off after {pushed} frames", flush=True)
            elif kind == "request-keyframe":
                if stall_until and time.monotonic() < stall_until:
                    # A real host whose capture is gone cannot produce a keyframe
                    # either; it just queues the ask.
                    print("request-keyframe during stall (deferred)", flush=True)
                else:
                    host.restart()
                    resume_at = time.monotonic() + host.keyframe_delay
                    print(f"request-keyframe: keyframe in {host.keyframe_delay:.1f}s", flush=True)
            elif kind == "request-frame":
                pass
            elif kind == "session-preset":
                preset = doc.get("preset") or "auto"
                fmt = str(doc.get("format") or "preset")
                chroma = str(doc.get("chroma") or "420")
                fps = float(doc.get("fps") or 0)
                if fmt == "bgra":
                    # 无损 is the pixel-exact tile path: no encoder at all.
                    host.streaming = False
                    host.interval = 0.1
                    host.tiles_sent = 0
                    resume_at = 0.0
                    await send(json.dumps({
                        "type": "session-preset",
                        "applied": True,
                        "preset": preset,
                        "actual": {
                            "fps": int(fps) if fps > 0 else 18,
                            "quality": "cq",
                            "format": "bgra",
                            "chroma": chroma,
                            "codec": "tiles",
                        },
                    }))
                    print(f"preset {preset} {fmt}/{chroma}: tiles at 10 fps", flush=True)
                else:
                    # A stream plan: the encoder restarts, so the viewer keeps
                    # its last frame until the next keyframe arrives.
                    host.streaming = True
                    if fps > 0:
                        host.interval = 1.0 / fps
                    host.restart()
                    resume_at = time.monotonic() + host.switch_delay
                    await send(json.dumps({
                        "type": "session-preset",
                        "applied": True,
                        "preset": preset,
                        "actual": {
                            "fps": int(fps) if fps > 0 else 24,
                            "quality": str(doc.get("quality") or 0),
                            "format": fmt,
                            "chroma": chroma,
                            "codec": host.codec,
                        },
                    }))
                    print(
                        f"preset {preset} {fps:g}fps: encoder restart, "
                        f"keyframe in {host.switch_delay:.1f}s",
                        flush=True,
                    )
    except websockets.exceptions.ConnectionClosed:
        # A phone that leaves the session page and hangs up closes the socket
        # without a close frame now and then; that is a normal disconnect.
        pass
    finally:
        stopped.set()
        clock.cancel()
        print(f"disconnect {peer} after {pushed} frames", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=40791)
    parser.add_argument("--clip", default="")
    parser.add_argument("--fps", type=float, default=20.0)
    parser.add_argument("--keyframe-delay", type=float, default=1.2,
                        help="seconds between `video-push on` / request-keyframe "
                             "and the keyframe (a real host needs a capture round-trip)")
    parser.add_argument("--prime-tile", action="store_true",
                        help="send one BGRA tile before the first stream frame, "
                             "like a host that paints before the encoder catches up")
    parser.add_argument("--stall-after", type=int, default=0,
                        help="stop sending frames after this many pushed frames "
                             "(0 = never); pings keep being answered, like a host "
                             "whose capture went behind a secure desktop")
    parser.add_argument("--stall-for", type=float, default=8.0,
                        help="seconds the stall lasts; the stream then resumes at "
                             "a keyframe (only used with --stall-after)")
    parser.add_argument("--preset-switch-delay", type=float, default=0.9,
                        help="seconds between a `session-preset` ack and the "
                             "restarted encoder's keyframe")
    parser.add_argument("--codec", choices=("vp9", "av1"), default="vp9",
                        help="stream codec the fake host serves (default vp9)")
    args = parser.parse_args()

    clip = args.clip or default_clip(args.codec)
    width, height, frames = load_ivf(clip)
    host = Host(width, height, frames, args.keyframe_delay, args.prime_tile, args.fps,
                stall_after=args.stall_after, stall_for=args.stall_for,
                switch_delay=args.preset_switch_delay, codec=args.codec)
    print(
        f"clip {clip}: {args.codec} {width}x{height} {len(frames)} frames "
        f"({sum(1 for _, k in frames if k)} keyframes)",
        flush=True,
    )

    def process_request(connection, request):
        if request.path.startswith("/api/device"):
            body = json.dumps({
                "token": "fake-stream-token",
                "device_name": "Fake AV1 Desk" if args.codec == "av1" else "Fake VP9 Desk",
                "version": "0.12.116-fake",
            })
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
            print(f"fake stream host on ws://{args.host}:{args.port}", flush=True)
            await asyncio.Future()

    asyncio.run(run())


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(0)
