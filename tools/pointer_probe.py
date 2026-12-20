#!/usr/bin/env python3
"""Drive one pointer gesture against a moLink host and time what comes back.

The browser hides a gesture's real shape: a drag that "stops" could be a lost
button on the host, a capture gap on the client, or simply no frames while the
encoder restarts. This probe takes the browser out of the picture: it opens a
desktop session over the same WebSocket protocol, sends exactly one gesture,
and reports the frames received while the gesture runs plus the ready/release
timeline. What is left is the host side, which the test matrix can then blame
or clear.

Examples (token is the session token from /api/device or the host's
`sessions` file; a one-shot code works too and is spent once):

    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --action drag --from 0.05,0.05 --to 0.95,0.95 --duration 4
    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --action click --at 0.5,0.42
    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --action type --text "hello"
    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --script steps.json      # click/type/key/chord/drag/wheel/clipboard steps

Clipboard steps: `{"clipboard": {"set": "text"}}` writes the host clipboard,
`{"clipboard": "get"}` asks for it, and `{"clipboard_wait": 3}` idles while the
host's `clipboard`/`clipboard-sync` messages are printed with timestamps.

File steps: `{"file_browse": {"path": ""}}` lists the host's home directory,
`{"download": {"path": "<host path>", "save": "<local path>"}}` pulls a file
chunk by chunk (printing progress and the sha256 it computed) and
`{"upload": {"local": "<local path>", "name": "<host name>"}}` pushes one with
a four-chunk ack window. Every `file` JSON message is printed as it arrives, so
a missing ack or a refusal is visible in the same log as the bytes.

The probe sends the viewer paint report every second, the way a real viewer
does: without it the host's push clock has nothing to pace against and a
static desktop looks like a dead connection.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It reads the host diagnostic log when `--logs DIR` is given,
and otherwise takes the session's `transport` field from the welcome message;
either way it prints `  transport websocket|webtransport` and fails when no
carrier was recorded -- a report that does not say which path it exercised
cannot be read as coverage of either. `--self-test` checks the carrier reading
on synthetic input without a host.
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import os
import struct
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import websockets

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above

FRAME_TYPES = {"frame", "stream"}
CLIP_TYPES = {"clipboard", "clipboard-sync"}
PACKET_HEADER_BYTES = 32
FILE_DATA = 0x12


CODEC_NAMES = {
    1: "bgra",
    2: "png",
    3: "h264",
    4: "av1",
    5: "deflate_bgra",
    6: "rgb24",
    7: "rgb565",
    8: "deflate_rgb24",
    9: "deflate_rgb565",
    10: "gray8",
    11: "deflate_gray8",
    12: "av1_stream",
    13: "jpeg",
    14: "h264_stream",
    15: "vp8_stream",
    16: "vp9_stream",
}

PACKET_FRAME = 0x02
PACKET_FLAG_KEYFRAME = 1 << 0


class FrameLog:
    """Arrival times of picture messages, bucketed by second."""

    def __init__(self) -> None:
        self.stamps: list[float] = []
        self.bytes = 0
        self.kinds: dict[str, int] = {}
        # Stream frames are binary MOLK packets: count them per codec so a
        # dual-client test can prove which encoder each viewer was served.
        self.codecs: dict[str, int] = {}
        self.keyframes = 0

    def note_stream(self, codec: int, keyframe: bool, size: int) -> None:
        name = CODEC_NAMES.get(codec, f"codec{codec}")
        self.codecs[name] = self.codecs.get(name, 0) + 1
        if keyframe:
            self.keyframes += 1
        self.note(name, size)

    def note(self, kind: str, size: int) -> None:
        self.stamps.append(time.monotonic())
        self.bytes += size
        self.kinds[kind] = self.kinds.get(kind, 0) + 1

    def in_window(self, start: float, end: float) -> int:
        return sum(1 for stamp in self.stamps if start <= stamp <= end)

    def buckets(self, start: float, end: float, width: float) -> list[int]:
        out: list[int] = []
        edge = start
        while edge < end:
            out.append(self.in_window(edge, min(edge + width, end)))
            edge += width
        return out

    def gaps(self, start: float, end: float) -> tuple[float, float]:
        window = sorted(s for s in self.stamps if start <= s <= end)
        if len(window) < 2:
            return 0.0, 0.0
        deltas = [b - a for a, b in zip(window, window[1:])]
        return min(deltas), max(deltas)


class Probe:
    def __init__(self, ws, log: FrameLog, dump_dir: str = "") -> None:
        self.ws = ws
        self.log = log
        self.dump_dir = dump_dir
        self.dumped: set[str] = set()
        self.file_events: asyncio.Queue = asyncio.Queue()
        self.session_id = 0
        self.last_upload_path = ""
        self._reader = asyncio.create_task(self._read())
        self.last: dict = {}

    def _dump(self, codec: int, raw: bytes, payload_len: int) -> None:
        """Save the first keyframe of each stream codec as a one-frame IVF.

        The packet is 32-byte MOLK header + 16-byte frame header + one 16-byte
        tile entry + the access unit, so the picture starts at byte 64.
        """
        import os
        name = CODEC_NAMES.get(codec, "codec%d" % codec)
        if name in self.dumped:
            return
        fourcc = {"vp9_stream": b"VP90", "vp8_stream": b"VP80",
                  "h264_stream": b"H264", "av1_stream": b"AV01"}.get(name)
        unit = raw[64:32 + payload_len]
        if fourcc is None or len(unit) < 8:
            return
        os.makedirs(self.dump_dir, exist_ok=True)
        width, height = 1280, 800
        header = (b"DKIF" + struct.pack("<HH", 0, 32) + fourcc +
                  struct.pack("<HH", width, height) + struct.pack("<II", 25, 1) +
                  struct.pack("<I", 1) + struct.pack("<I", 0))
        frame = struct.pack("<I", len(unit)) + struct.pack("<Q", 0) + unit
        path = os.path.join(self.dump_dir, name + ".ivf")
        with open(path, "wb") as handle:
            handle.write(header + frame)
        self.dumped.add(name)
        print(f"dumped keyframe {name} {len(unit)}B -> {path}", flush=True)

    def _file_chunk(self, raw: bytes) -> None:
        """A 0x12 packet: id, reserved, offset, then the file bytes."""
        payload_len = struct.unpack_from("<I", raw, 24)[0]
        payload = raw[PACKET_HEADER_BYTES:PACKET_HEADER_BYTES + payload_len]
        if len(payload) < 16:
            return
        transfer, _, offset = struct.unpack_from("<IIQ", payload, 0)
        self.file_events.put_nowait(
            ("chunk", {"id": transfer, "offset": offset, "data": payload[16:]}))

    async def _read(self) -> None:
        try:
            async for raw in self.ws:
                if isinstance(raw, bytes):
                    self.log.note("binary", len(raw))
                    if len(raw) >= PACKET_HEADER_BYTES and raw[:4] == b"MOLK":
                        if raw[5] == FILE_DATA:
                            self._file_chunk(raw)
                            continue
                        if raw[5] == PACKET_FRAME and len(raw) > 38:
                            payload_len = struct.unpack_from("<I", raw, 24)[0]
                            flags = struct.unpack_from("<H", raw, 6)[0]
                            codec = raw[38]
                            keyframe = bool(flags & PACKET_FLAG_KEYFRAME)
                            self.log.note_stream(codec, keyframe, payload_len)
                            if self.dump_dir and keyframe:
                                self._dump(codec, raw, payload_len)
                            continue
                    continue
                try:
                    msg = json.loads(raw)
                except ValueError:
                    continue
                kind = str(msg.get("type", ""))
                self.seen[kind] = self.seen.get(kind, 0) + 1
                if kind in FRAME_TYPES:
                    self.log.note(kind, len(raw))
                elif kind == "fatal":
                    print(f"host fatal: {msg}", flush=True)
                elif kind in CLIP_TYPES:
                    self.clip.append((time.monotonic(), msg))
                    print(f"clipboard {time.strftime('%H:%M:%S')} {json.dumps(msg, ensure_ascii=False)}",
                          flush=True)
                elif kind == "file":
                    self.file_events.put_nowait(("msg", msg))
                    print(f"file {time.strftime('%H:%M:%S')} {json.dumps(msg, ensure_ascii=False)}",
                          flush=True)
        except Exception:  # noqa: BLE001 - the runner reports the cause
            return

    seen: dict[str, int] = {}
    clip: list = []

    async def send(self, events) -> None:
        await self.ws.send(json.dumps({"type": "input", "events": events}))

    async def move(self, x: float, y: float) -> None:
        await self.send([{"k": "move", "x": round(x, 5), "y": round(y, 5)}])

    async def button(self, number: int, down: bool) -> None:
        await self.send([{"k": "button", "button": number, "down": down}])

    async def clipboard_set(self, text: str) -> None:
        await self.ws.send(json.dumps(
            {"type": "clipboard", "action": "set", "text": text},
            ensure_ascii=False))

    async def clipboard_get(self) -> None:
        await self.ws.send(json.dumps({"type": "clipboard", "action": "get"}))


async def wait_welcome(ws, timeout: float) -> dict:
    deadline = time.monotonic() + timeout
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("no welcome before the deadline")
        raw = await asyncio.wait_for(ws.recv(), timeout=left)
        if isinstance(raw, str):
            msg = json.loads(raw)
            if msg.get("type") == "welcome":
                return msg


def display_size(welcome: dict) -> tuple[int, int]:
    for display in welcome.get("displays") or []:
        width = int(display.get("width") or 0)
        height = int(display.get("height") or 0)
        if width and height:
            return width, height
    return int(welcome.get("width") or 0), int(welcome.get("height") or 0)


async def poll_frames(ws, hz: float, stop: asyncio.Event) -> None:
    """Old-style pull path: ask for a frame at a fixed rate."""
    if hz <= 0:
        return
    while not stop.is_set():
        try:
            await ws.send(json.dumps({"type": "request-frame"}))
        except Exception:  # noqa: BLE001 - the reader reports the close
            return
        try:
            await asyncio.wait_for(stop.wait(), timeout=1.0 / hz)
        except asyncio.TimeoutError:
            continue


async def report_viewer(ws, log: FrameLog, stop: asyncio.Event) -> None:
    """Send the paint report a real viewer sends: the host's push cadence reads it."""
    last_bytes = 0
    while not stop.is_set():
        try:
            await asyncio.wait_for(stop.wait(), timeout=1.0)
            return
        except asyncio.TimeoutError:
            pass
        try:
            await ws.send(json.dumps({
                "type": "viewer",
                "fps": 15,
                "dropped": 0,
                "rx": max(0, int((log.bytes - last_bytes) / 1.0)),
                "rtt": 3,
            }))
        except Exception:  # noqa: BLE001 - the reader reports the close
            return
        last_bytes = log.bytes


async def keep_video_push(ws, stop: asyncio.Event) -> None:
    """Hold the per-viewer push lease the host expires after 15 s.

    `hello.video_push` only advertises the capability; the host stops the push
    clock for a viewer that does not renew. A passive probe would look idle
    after 15 s without this, which is exactly the window a dual-client test
    needs to observe.
    """
    while not stop.is_set():
        try:
            await ws.send(json.dumps({"type": "video-push", "on": True}))
        except Exception:  # noqa: BLE001 - the reader reports the close
            return
        try:
            await asyncio.wait_for(stop.wait(), timeout=10.0)
            return
        except asyncio.TimeoutError:
            pass


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect and the welcome named no "
        "transport; expected websocket or webtransport)"
    )


def self_test() -> int:
    """The carrier reading, on synthetic input (no host)."""
    failures = 0

    def expect(condition: bool, name: str) -> None:
        nonlocal failures
        if condition:
            print(f"  ok: {name}")
        else:
            failures += 1
            print(f"SELF-TEST FAILED: {name}")

    ws_only = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    with_wt = ws_only + [
        "2026-12-20T08:00:00.200+08:00 INFO session.connect peer=webtransport "
        "port=0 proto=webtransport path=direct",
    ]
    expect(session_transport(ws_only) == "websocket", "WebSocket-only log")
    expect(session_transport(with_wt) == "webtransport",
           "log with a WebTransport session.connect")
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="pointer-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text("\n".join(ws_only) + "\n")
        expect(not host_session_seen(empty),
               "a log without session lines has no carrier")
        expect(host_session_seen(seen),
               "a log with a session.connect has a carrier")
    expect(display_size({"displays": [{"width": 1280, "height": 720}]})
           == (1280, 720),
           "a welcome with a display reports its size")
    expect(display_size({"width": 800, "height": 600}) == (800, 600),
           "a welcome without displays falls back to its top-level size")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


async def run(args) -> int:
    pull_mode = args.pull > 0
    hello = {
        "type": "hello",
        "intent": "desktop",
        "name": "pointer-probe",
        "video_push": not pull_mode,
        "h264_stream": "h264" in args.decoders,
        "vp9_stream": "vp9" in args.decoders,
        "vp8_stream": "vp8" in args.decoders,
        "av1_stream": "av1" in args.decoders,
        "tile_deflate": True,
        "clipboard_pull": False,
    }
    if args.code:
        hello["token"] = args.code
    else:
        hello["session"] = args.session

    log = FrameLog()
    async with websockets.connect(
        args.url, max_size=None, open_timeout=8, ping_interval=2, ping_timeout=8
    ) as ws:
        await ws.send(json.dumps(hello))
        welcome = await asyncio.wait_for(wait_welcome(ws, 10), timeout=12)
        width, height = display_size(welcome)
        print(
            "welcome:"
            f" transport={welcome.get('transport')}"
            f" path={welcome.get('transport_path')}"
            f" video_mode={welcome.get('video_mode')}"
            f" codecs={welcome.get('stream_codecs')}"
            f" display={width}x{height}",
            flush=True,
        )
        probe = Probe(ws, log, args.dump)
        try:
            probe.session_id = int(welcome.get("session") or 0)
        except (TypeError, ValueError):
            probe.session_id = 0
        poll_stop = asyncio.Event()
        asyncio.create_task(report_viewer(ws, log, poll_stop))
        if not pull_mode:
            asyncio.create_task(keep_video_push(ws, poll_stop))
        if args.pull > 0:
            asyncio.create_task(poll_frames(ws, args.pull, poll_stop))

        # Let the first frames arrive so the buckets have a baseline.
        await asyncio.sleep(args.warmup)
        started = time.monotonic()
        before = log.in_window(started - args.warmup, started)
        print(f"baseline: {before} picture messages in {args.warmup:.1f}s", flush=True)

        action_start = time.monotonic()
        if args.script:
            with open(args.script, encoding="utf-8") as handle:
                await run_script(probe, json.load(handle))
        elif args.action == "drag":
            await do_drag(probe, args.start, args.end, args.steps,
                          args.duration, args.hold)
        elif args.action == "click":
            await do_click(probe, args)
        elif args.action == "type":
            await do_type(probe, args)
        elif args.action == "key":
            await run_script(probe, [{"key": args.key}])
        elif args.action == "wheel":
            await do_wheel(probe, args)
        else:
            raise SystemExit(f"unknown action {args.action}")
        action_end = time.monotonic()

        await asyncio.sleep(args.settle)
        if args.linger > 0:
            await asyncio.sleep(args.linger)
        elapsed = action_end - action_start
        frames = log.in_window(action_start, action_end)
        low, high = log.gaps(action_start, action_end)
        print(
            f"gesture: {args.action} {elapsed:.2f}s, {frames} picture messages"
            f" ({frames / max(elapsed, 1e-3):.1f}/s), gap min={low * 1000:.0f}ms"
            f" max={high * 1000:.0f}ms",
            flush=True,
        )
        print(
            f"per-second: {log.buckets(action_start, action_end, 0.5)}"
            f" (0.5s windows), kinds={log.kinds}, bytes={log.bytes},"
            f" messages={probe.seen}",
            flush=True,
        )
        if log.codecs:
            print(
                f"codecs: {log.codecs} keyframes={log.keyframes}"
                f" advertised={sorted(args.decoders)}",
                flush=True,
            )
        probe._reader.cancel()
        poll_stop.set()

    if args.logs:
        host_logs = Path(args.logs)
        carrier = (session_transport(host_log_lines(host_logs))
                   if host_session_seen(host_logs) else None)
    else:
        carrier = str(welcome.get("transport") or "") or None
    print(f"  transport {carrier or 'unknown'}", flush=True)
    problem = transport_problem(carrier)
    if problem:
        print(f"FAIL: {problem}", file=sys.stderr, flush=True)
        return 1
    return 0


async def do_drag(probe: Probe, start, end, steps: int, duration: float,
                  hold: float) -> None:
    x0, y0 = start
    x1, y1 = end
    steps = max(1, steps)
    interval = duration / steps
    await probe.move(x0, y0)
    await asyncio.sleep(0.08)
    press = time.monotonic()
    await probe.button(1, True)
    for index in range(1, steps + 1):
        await asyncio.sleep(interval)
        t = index / steps
        await probe.move(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t)
    await asyncio.sleep(hold)
    await probe.button(1, False)
    release = time.monotonic()
    print(
        f"sent {steps} moves over {release - press:.2f}s,"
        f" press={x0:.3f},{y0:.3f} release={x1:.3f},{y1:.3f}",
        flush=True,
    )


def human_rate(chars: int, seconds: float) -> str:
    if seconds <= 0:
        return "0 B/s"
    rate = chars / seconds
    for unit in ("B/s", "KiB/s", "MiB/s"):
        if rate < 1024 or unit == "MiB/s":
            return f"{rate:.0f} {unit}"
        rate /= 1024
    return f"{rate:.0f} MiB/s"


async def next_file_event(probe: Probe, timeout: float, what: str):
    try:
        return await asyncio.wait_for(probe.file_events.get(), timeout=timeout)
    except asyncio.TimeoutError:
        raise SystemExit(f"{what}: no answer within {timeout:.0f}s") from None


async def wait_file_msg(probe: Probe, actions: set[str], timeout: float,
                        what: str) -> dict:
    """Wait for one `file` JSON message whose action is in `actions`."""
    deadline = time.monotonic() + timeout
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            raise SystemExit(f"{what}: no answer within {timeout:.0f}s")
        kind, event = await next_file_event(probe, left, what)
        if kind == "msg" and str(event.get("action")) in actions:
            return event


async def do_file_browse(probe: Probe, spec) -> None:
    path = str(spec.get("path", "")) if isinstance(spec, dict) else str(spec)
    await probe.ws.send(json.dumps({"type": "file", "action": "browse", "path": path}))
    msg = await wait_file_msg(probe, {"listing", "error"}, 20, "browse")
    if msg.get("action") != "listing":
        raise SystemExit(f"browse failed: {msg}")
    entries = msg.get("entries") or []
    print(f"listing {msg.get('path')} root={msg.get('root')} ({len(entries)} entries)",
          flush=True)
    for entry in entries:
        kind = "dir " if entry.get("dir") else "file"
        print(f"  {kind} {entry.get('size', 0):>10} {entry.get('name')}", flush=True)


async def do_download(probe: Probe, spec) -> None:
    """Pull one host file chunk by chunk and hash it while writing."""
    remote = str(spec["path"])
    if remote == "@last_upload":
        if not probe.last_upload_path:
            raise SystemExit("download @last_upload: no upload ran before it")
        remote = probe.last_upload_path
    fallback = remote.replace("\\", "/").rsplit("/", 1)[-1]
    save = str(spec.get("save") or fallback or "download.bin")
    print(f"download {remote} -> {save}", flush=True)
    await probe.ws.send(json.dumps(
        {"type": "file", "action": "request", "path": remote}))
    msg = await wait_file_msg(probe, {"sending", "error", "reject"}, 20,
                              "download request")
    if msg.get("action") != "sending" or msg.get("ok") is False:
        raise SystemExit(f"download refused: {msg}")
    transfer = int(msg["id"])
    size = int(msg["size"])
    name = msg.get("name") or fallback
    print(f"download accepted id={transfer} name={name!r} size={size} bytes",
          flush=True)

    started = time.monotonic()
    received = 0
    hasher = hashlib.sha256()
    last_report = started
    last_bytes = 0
    with open(save, "wb") as handle:
        await probe.ws.send(json.dumps(
            {"type": "file", "action": "pull", "id": transfer}))
        while received < size:
            kind, event = await next_file_event(
                probe, 60, f"download chunk at {received}/{size}")
            if kind == "msg":
                if str(event.get("action")) in ("error", "cancel", "cancelled"):
                    raise SystemExit(f"download broke: {event}")
                if str(event.get("action")) == "eof":
                    raise SystemExit(
                        f"download eof early at {received}/{size} bytes")
                continue
            if int(event["id"]) != transfer:
                continue
            if int(event["offset"]) != received:
                raise SystemExit(
                    f"download out of order: expected {received}, got {event['offset']}")
            data = event["data"]
            handle.write(data)
            hasher.update(data)
            received += len(data)
            if received < size:
                await probe.ws.send(json.dumps(
                    {"type": "file", "action": "pull", "id": transfer}))
            now = time.monotonic()
            if now - last_report >= 0.5 or received == size:
                percent = 0 if size <= 0 else received * 100 // size
                print(f"progress {received}/{size} ({percent}%) "
                      f"{human_rate(received - last_bytes, now - last_report)}",
                      flush=True)
                last_report = now
                last_bytes = received

    eof = await wait_file_msg(probe, {"eof"}, 20, "download eof")
    if eof.get("ok") is False:
        raise SystemExit(f"download failed: {eof}")
    elapsed = time.monotonic() - started
    print(f"download done {received}/{size} bytes in {elapsed:.2f}s "
          f"({human_rate(size, elapsed)}) sha256={hasher.hexdigest()} save={save}",
          flush=True)


async def do_upload(probe: Probe, spec) -> None:
    """Offer one local file and push it with a small ack window."""
    local = str(spec["local"])
    name = str(spec.get("name") or os.path.basename(local))
    with open(local, "rb") as handle:
        data = handle.read()
    size = len(data)
    print(f"upload {local} -> {name!r} ({size} bytes, "
          f"sha256={hashlib.sha256(data).hexdigest()})", flush=True)
    await probe.ws.send(json.dumps(
        {"type": "file", "action": "offer", "name": name, "size": size}))
    msg = await wait_file_msg(probe, {"accept", "reject", "error"}, 20,
                              "upload offer")
    if msg.get("action") != "accept":
        raise SystemExit(f"upload refused: {msg}")
    transfer = int(msg["id"])
    chunk = int(msg.get("chunk") or 262144)
    confirmed = int(msg.get("offset") or 0)
    offset = confirmed
    print(f"upload accepted id={transfer} chunk={chunk} resume={confirmed} "
          f"dir={msg.get('dir')}", flush=True)
    started = time.monotonic()
    seq = 0
    last_report = started
    while offset < size:
        end = min(size, offset + chunk)
        body = struct.pack("<IIQ", transfer, 0, offset) + data[offset:end]
        header = struct.pack(
            "<4sBBHIIQII", b"MOLK", 1, FILE_DATA, 0, probe.session_id, seq,
            int(time.time() * 1_000_000), len(body), 0)
        await probe.ws.send(header + body)
        seq += 1
        offset = end
        if offset - confirmed >= 4 * chunk:
            try:
                ack = await wait_file_msg(probe, {"file-ack", "file-nack"}, 10,
                                          "upload ack")
            except SystemExit:
                print(f"ack timeout at {offset}; rewinding to {confirmed}",
                      flush=True)
                offset = confirmed
                continue
            if ack.get("action") == "file-nack":
                offset = int(ack.get("received") or 0)
                confirmed = offset
                print(f"nack: resend from {offset}", flush=True)
            else:
                confirmed = int(ack.get("received") or confirmed)
        now = time.monotonic()
        if now - last_report >= 0.5 or offset == size:
            percent = 0 if size <= 0 else offset * 100 // size
            print(f"progress {offset}/{size} ({percent}%) "
                  f"{human_rate(offset, now - started)}", flush=True)
            last_report = now
    await probe.ws.send(json.dumps(
        {"type": "file", "action": "complete", "id": transfer}))
    done = await wait_file_msg(probe, {"done", "error", "cancel"}, 30,
                               "upload complete")
    elapsed = time.monotonic() - started
    if done.get("action") != "done" or done.get("ok") is False:
        raise SystemExit(f"upload failed: {done}")
    probe.last_upload_path = str(done.get("path") or "")
    print(f"upload done path={done.get('path')} in {elapsed:.2f}s "
          f"({human_rate(size, elapsed)})", flush=True)


async def run_script(probe: Probe, steps) -> None:
    """Execute a gesture script: the steps build the screen state a drag needs."""
    for step in steps:
        if "wait" in step:
            await asyncio.sleep(float(step["wait"]))
        elif "move" in step:
            x, y = step["move"]
            await probe.move(x, y)
            print(f"move {x:.3f},{y:.3f}", flush=True)
        elif "click" in step:
            x, y = step["click"]
            await probe.move(x, y)
            await asyncio.sleep(0.08)
            await probe.button(1, True)
            await asyncio.sleep(0.06)
            await probe.button(1, False)
            print(f"click {x:.3f},{y:.3f}", flush=True)
        elif "type" in step:
            await probe.send([{"k": "text", "text": step["type"]}])
            print(f"type {len(step['type'])} chars", flush=True)
        elif "key" in step:
            code = step["key"]
            await probe.send([{"k": "key", "code": code, "down": True}])
            await probe.send([{"k": "key", "code": code, "down": False}])
            print(f"key {code}", flush=True)
        elif "chord" in step:
            keys = list(step["chord"])
            events = [{"k": "key", "code": code, "down": True} for code in keys]
            events += [{"k": "key", "code": keys[-1], "down": False}]
            events += [
                {"k": "key", "code": code, "down": False}
                for code in reversed(keys[:-1])
            ]
            await probe.send(events)
            print(f"chord {'+'.join(keys)}", flush=True)
        elif "wheel" in step:
            await probe.send([{"k": "wheel", "dx": 0, "dy": step["wheel"]}])
            print(f"wheel {step['wheel']}", flush=True)
        elif "clipboard" in step:
            spec = step["clipboard"]
            if isinstance(spec, dict) and "set" in spec:
                await probe.clipboard_set(str(spec["set"]))
                print(f"clipboard set {len(str(spec['set']))} chars", flush=True)
            elif spec in ("get", "request"):
                await probe.clipboard_get()
                print("clipboard get", flush=True)
            else:
                raise SystemExit(f"unknown clipboard step: {step}")
        elif "clipboard_wait" in step:
            deadline = time.monotonic() + float(step["clipboard_wait"])
            while time.monotonic() < deadline:
                await asyncio.sleep(0.1)
        elif "file_browse" in step:
            await do_file_browse(probe, step["file_browse"])
        elif "download" in step:
            await do_download(probe, step["download"])
        elif "upload" in step:
            await do_upload(probe, step["upload"])
        elif "drag" in step:
            spec = step["drag"]
            print(f"drag {spec['from']} -> {spec['to']}", flush=True)
            await do_drag(
                probe,
                tuple(spec["from"]),
                tuple(spec["to"]),
                int(spec.get("steps", 40)),
                float(spec.get("duration", 4.0)),
                float(spec.get("hold", 0.3)),
            )
        else:
            raise SystemExit(f"unknown script step: {step}")


async def do_click(probe: Probe, args) -> None:
    x, y = args.at
    await probe.move(x, y)
    await asyncio.sleep(0.08)
    await probe.button(1, True)
    await asyncio.sleep(0.06)
    await probe.button(1, False)
    print(f"clicked at {x:.3f},{y:.3f}", flush=True)


async def do_type(probe: Probe, args) -> None:
    await probe.send([{"k": "text", "text": args.text}])
    print(f"typed {len(args.text)} characters", flush=True)


async def do_wheel(probe: Probe, args) -> None:
    for _ in range(args.repeat):
        await probe.send([{"k": "wheel", "dx": 0, "dy": args.dy}])
        await asyncio.sleep(0.05)
    print(f"wheel dy={args.dy} x{args.repeat}", flush=True)


def parse_point(raw: str) -> tuple[float, float]:
    left, right = raw.split(",", 1)
    return float(left), float(right)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--url")
    parser.add_argument("--logs", default="",
                        help="the host's diagnostic log directory; carrier is "
                             "read from it instead of the welcome message")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier reading and welcome parsing on "
                             "synthetic input, no host")
    parser.add_argument("--code", default="")
    parser.add_argument("--session", default="")
    parser.add_argument("--action", default="drag",
                        choices=["drag", "click", "type", "key", "wheel"])
    parser.add_argument("--script", default="", help="JSON list of gesture steps")
    parser.add_argument("--key", default="Enter")
    parser.add_argument("--from", dest="start", type=parse_point,
                        default=(0.05, 0.05))
    parser.add_argument("--to", dest="end", type=parse_point,
                        default=(0.95, 0.95))
    parser.add_argument("--at", type=parse_point, default=(0.5, 0.5))
    parser.add_argument("--steps", type=int, default=40)
    parser.add_argument("--duration", type=float, default=4.0)
    parser.add_argument("--hold", type=float, default=0.3)
    parser.add_argument("--text", default="")
    parser.add_argument("--dy", type=float, default=3)
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--warmup", type=float, default=2.0)
    parser.add_argument("--settle", type=float, default=1.5)
    parser.add_argument("--linger", type=float, default=0.0,
                        help="keep the session open this long after the action")
    parser.add_argument("--pull", type=float, default=0.0,
                        help="poll request-frame at this rate instead of push")
    parser.add_argument("--decoders", default="av1,vp8,vp9,h264",
                        help="comma list of stream decoders to advertise in "
                             "hello (default: all)")
    parser.add_argument("--dump", default="",
                        help="directory for the first keyframe of each codec "
                             "as a one-frame IVF file")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.url:
        parser.error("--url is required unless --self-test is given")
    args.decoders = {c.strip() for c in args.decoders.split(",") if c.strip()}
    if not args.code and not args.session:
        parser.error("one of --code or --session is required")
    try:
        return asyncio.run(run(args))
    except (TimeoutError, OSError, websockets.WebSocketException) as error:
        print(f"probe failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
