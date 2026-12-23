#!/usr/bin/env python3
"""End-to-end checks for the timestamp tile-clock repair path.

Drives a real `molink-core` with the synthetic capture source and acts as a
protocol client that maintains the same per-128px-cell applied timestamps as
the browser. Every scenario asserts that tiled mode repairs lost cells through
`tile_clock` -> `request-tiles` -> next normal frame (dirty blocks), and that
the client never had to emit `request-keyframe`.

Scenarios:
  1. One cell is withheld from the wire for over a second. The host clock
     announces it stale, the client's single merged request names only that
     cell, the host blends it into the next normal frame, and the client
     recovers. A second pass withholds 10 scattered cells and checks that the
     merged request has fewer than 10 rectangles.
  2. 1080p (15x9 = 135 cells): all cells are withheld for a second. The single
     request covers all 135 cells as one merged rectangle (the old 64-rect cap
     is gone); the host answers with a whole-screen keyframe in one blob.
  3. Static screen for 10 s: no request-tiles, no keyframe requests/frames.
  4. Static screen active repair: a manual request-tiles is answered as an
     asynchronous dirty block in a normal frame within one second (no
     kPacketFlagTileRefresh reply).
  5. Adaptive pack strategy: injected build cost makes the host escalate
     rects -> full, and once removed it falls back to a finer strategy.

Usage:
  python3 tools/tile_clock_probe.py [--core build/molink-core]
                                    [--scenario all|1|2|3|4|5]
                                    [--static-seconds 10]
  python3 tools/tile_clock_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
TILE_ENTRY_BYTES = 16
PACKET_TYPE_FRAME = 0x02
PACKET_TYPE_TILE_CLOCK = 0x15
PACKET_TYPE_TILE_SEQ = 0x16
PACKET_FLAG_KEYFRAME = 1
PACKET_FLAG_TILE_REFRESH = 8
FRAME_FLAG_KEYFRAME = 1
NO_CODE = "tileclockprobe0c0ffee5a5a5a5"


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def packet_fields(data: bytes) -> dict:
    return {
        "version": data[4],
        "type": data[5],
        "flags": struct.unpack_from("<H", data, 6)[0],
        "ts_us": struct.unpack_from("<Q", data, 16)[0],
        "payload": data[PACKET_HEADER_BYTES:],
    }


def frame_fields(payload: bytes) -> dict:
    if len(payload) < FRAME_HEADER_BYTES:
        return {"error": "truncated"}
    seq, count = struct.unpack_from("<IH", payload, 0)
    codec = payload[6]
    flags = payload[7]
    width, height, tile_w, tile_h = struct.unpack_from("<HHHH", payload, 8)
    tiles = []
    offset = FRAME_HEADER_BYTES + count * TILE_ENTRY_BYTES
    for i in range(count):
        entry = FRAME_HEADER_BYTES + i * TILE_ENTRY_BYTES
        x, y, w, h = struct.unpack_from("<HHHH", payload, entry)
        tile_flags = payload[entry + 8]
        length = struct.unpack_from("<I", payload, entry + 12)[0]
        # Only geometry is asserted: skip inflating the payload (a 1080p
        # full-screen blob is megabytes and inflating it in Python slowed the
        # test client enough to push the host's write window over its limit).
        offset += length
        tiles.append({
            "x": x, "y": y, "w": w, "h": h,
            "flags": tile_flags, "size": length,
        })
    return {
        "frame_seq": seq,
        "tile_count": count,
        "codec": codec,
        "flags": flags,
        "screen_w": width,
        "screen_h": height,
        "tile_w": tile_w,
        "tile_h": tile_h,
        "tiles": tiles,
    }


def covered_cells(tiles: list[dict], cols: int, rows: int) -> set[tuple[int, int]]:
    cells: set[tuple[int, int]] = set()
    for tile in tiles:
        if tile["w"] <= 0 or tile["h"] <= 0:
            continue
        c0 = tile["x"] // 128
        c1 = min(cols - 1, (tile["x"] + tile["w"] - 1) // 128)
        r0 = tile["y"] // 128
        r1 = min(rows - 1, (tile["y"] + tile["h"] - 1) // 128)
        for row in range(r0, r1 + 1):
            for col in range(c0, c1 + 1):
                cells.add((col, row))
    return cells


def merge_cells(cols: int, rows: int, stale: set[tuple[int, int]],
                cell: int = 128) -> list[dict]:
    """Same row-run + vertical merge as frontend/src/lib/tile-refresh.ts."""
    rects: list[dict] = []
    active: list[dict] = []

    def emit(run: dict) -> None:
        rects.append({
            "x": run["c0"] * cell,
            "y": run["r0"] * cell,
            "w": (run["c1"] - run["c0"] + 1) * cell,
            "h": (run["r1"] - run["r0"] + 1) * cell,
        })

    for row in range(rows + 1):
        runs: list[tuple[int, int]] = []
        if row < rows:
            col = 0
            while col < cols:
                if (col, row) not in stale:
                    col += 1
                    continue
                start = col
                while col + 1 < cols and (col + 1, row) in stale:
                    col += 1
                runs.append((start, col))
                col += 1
        nxt: list[dict] = []
        for previous in active:
            match = next((r for r in runs if (r[0], r[1]) == (previous["c0"], previous["c1"])), None)
            if match is not None:
                grown = dict(previous)
                grown["r1"] = row
                nxt.append(grown)
            else:
                emit(previous)
        for c0, c1 in runs:
            if any(r["c0"] == c0 and r["c1"] == c1 for r in nxt):
                continue
            if any(r["c0"] == c0 and r["c1"] == c1 for r in active):
                continue
            nxt.append({"c0": c0, "c1": c1, "r0": row, "r1": row})
        active = nxt
    rects.sort(key=lambda r: (r["y"], r["x"]))
    return rects


def write_settings(directory: Path, video_mode: str = "tiles") -> None:
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "settings").write_text(
        "\n".join(
            [
                "# moLink settings. Contains secrets; keep this file private.",
                "allow_remote_access=1",
                "host_only=0",
                "allow_web_client=1",
                "discovery_enabled=0",
                "allow_access_requests=0",
                "access_policy=full",
                "encrypt_remote=0",
                "encrypt_lan=0",
                "diag_logs_enabled=1",
                "server_enabled=0",
                f"video_mode={video_mode}",
                "stream_codec=tiles",
                "long_term_code=" + NO_CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(self, binary: str, workdir: Path, fps: int,
                 env_overrides: dict[str, str] | None = None) -> None:
        self.binary = binary
        self.workdir = workdir
        self.fps = fps
        self.env_overrides = env_overrides or {}
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"
        self.output = workdir / "core.out"
        self._drain: threading.Thread | None = None

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update({
            "MOLINK_CONFIG_DIR": str(self.config),
            "MOLINK_DIAG_LOG_DIR": str(self.logs),
            "MOLINK_DIAG_DEBUG": "1",
            "MOLINK_STREAM_LOG": "1",
            "MOLINK_AV1_LOG": "1",
        })
        env.update(self.env_overrides)
        self._out_file = self.output.open("w", encoding="utf-8")
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host", "127.0.0.1",
                "--port", str(self.port),
                "--no-capture",
                "--no-input",
                "--no-clipboard",
                "--capture-fps", str(self.fps),
                "--tile-size", "128",
                "--print-ready",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdout is not None

        def drain() -> None:
            assert self.proc is not None and self.proc.stdout is not None
            for line in self.proc.stdout:
                self._out_file.write(line)
                self._out_file.flush()
                start = line.find("{")
                end = line.rfind("}")
                if start < 0 or end <= start or self.ready:
                    continue
                try:
                    candidate = json.loads(line[start:end + 1])
                except ValueError:
                    continue
                if candidate.get("event") == "ready":
                    self.ready = candidate

        self._drain = threading.Thread(target=drain, daemon=True)
        self._drain.start()
        deadline = time.monotonic() + timeout
        while not self.ready and time.monotonic() < deadline:
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
        if not self.ready:
            self.stop()
            sys.exit("core never printed its ready line")

    def session_url(self) -> str:
        scheme = self.ready.get("session_scheme", "ws")
        host = self.ready.get("host", "127.0.0.1")
        if host in ("", "0.0.0.0", "::", "[::]"):
            host = "127.0.0.1"
        endpoint = self.ready.get("session_endpoint", "/ws/session")
        return f"{scheme}://{host}:{self.port}{endpoint}"

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self._drain is not None:
            self._drain.join(timeout=2)
        if hasattr(self, "_out_file"):
            self._out_file.close()

    def text(self) -> str:
        if self.output.exists():
            return self.output.read_text(encoding="utf-8", errors="replace")
        return ""


def hello_fields(token: str) -> dict:
    return {
        "type": "hello",
        "token": token,
        "protocol": 1,
        "client": "tile-clock-probe",
        "intent": "desktop",
        "seq_clock": False,
        "tile_deflate": True,
        "video_push": True,
        "frame_ack": True,
        "capabilities": {
            "video": {
                "tile_deflate": True,
                "video_push": True,
                "frame_ack": True,
                "seq_clock": False,
            },
            "channels": ["video", "input"],
        },
    }


class Viewer:
    """Protocol client tracking applied cell timestamps like the page."""

    def __init__(self, ws, token: str) -> None:
        self.ws = ws
        self.token = token
        self.applied_at: dict[tuple[int, int], int] = {}
        self.screen_w = 0
        self.screen_h = 0
        self.cols = 0
        self.rows = 0
        self.has_image = False
        self.last_request = 0.0
        self.requests: list[dict] = []
        self.frames: list[dict] = []
        self.clock_packets: list[dict] = []
        self.last_covered: set[tuple[int, int]] = set()
        self.last_frame: dict | None = None
        self.last_frame_wall = 0.0
        self.packet_tile_refresh_frames = 0

    async def pump(self, seconds: float, on_tick=None) -> None:
        end = asyncio.get_running_loop().time() + seconds
        while True:
            now = asyncio.get_running_loop().time()
            if now >= end:
                return
            if on_tick is not None:
                on_tick()
            timeout = min(0.05, max(0.001, end - now))
            try:
                message = await asyncio.wait_for(self.ws.recv(), timeout=timeout)
            except asyncio.TimeoutError:
                continue
            if isinstance(message, bytes):
                await self.handle_packet(message)
            else:
                try:
                    parsed = json.loads(message)
                except ValueError:
                    continue
                if parsed.get("type") == "error":
                    raise RuntimeError(f"host error: {parsed}")

    async def handle_packet(self, message: bytes) -> None:
        if len(message) < PACKET_HEADER_BYTES or message[:4] != PACKET_MAGIC:
            return
        packet = packet_fields(message)
        if packet["type"] == PACKET_TYPE_FRAME:
            frame = frame_fields(packet["payload"])
            if "error" in frame:
                return
            frame["packet_flags"] = packet["flags"]
            frame["ts_us"] = packet["ts_us"]
            frame["wall"] = time.monotonic()
            frame["raw_bytes"] = len(message)
            if (packet["flags"] & PACKET_FLAG_TILE_REFRESH) != 0:
                self.packet_tile_refresh_frames += 1
            if frame["tile_count"] == 0:
                self.last_frame = frame
                self.last_frame_wall = frame["wall"]
                # Acknowledge the heartbeat too: the push clock's ack window
                # counts every sent frame, including empty ones.
                await self.ws.send(json.dumps({
                    "type": "viewer-frames", "acked": frame["frame_seq"],
                }))
                return
            self.screen_w = frame["screen_w"]
            self.screen_h = frame["screen_h"]
            self.cols = (self.screen_w + 127) // 128
            self.rows = (self.screen_h + 127) // 128
            covered = covered_cells(frame["tiles"], self.cols, self.rows)
            frame["cells"] = len(covered)
            frame["covered"] = covered
            for cell in covered:
                previous = self.applied_at.get(cell, 0)
                if packet["ts_us"] > previous:
                    self.applied_at[cell] = packet["ts_us"]
            if (frame["flags"] & FRAME_FLAG_KEYFRAME) != 0:
                self.has_image = True
            self.last_covered = covered
            self.last_frame = frame
            self.last_frame_wall = frame["wall"]
            self.frames.append(frame)
            await self.ws.send(json.dumps({
                "type": "viewer-frames", "acked": frame["frame_seq"],
            }))
            return
        if packet["type"] == PACKET_TYPE_TILE_CLOCK:
            payload = packet["payload"]
            if len(payload) < 8:
                return
            cols, rows, cell = struct.unpack_from("<HHH", payload, 0)
            if cols == 0 or rows == 0 or cell != 128:
                return
            if len(payload) < 8 + cols * rows * 8:
                return
            host_ts = [
                struct.unpack_from("<Q", payload, 8 + i * 8)[0]
                for i in range(cols * rows)
            ]
            stale: set[tuple[int, int]] = set()
            for row in range(rows):
                for col in range(cols):
                    ts = host_ts[row * cols + col]
                    applied = self.applied_at.get((col, row), 0)
                    if ts > applied + 1_000_000:
                        stale.add((col, row))
            record = {"wall": time.monotonic(), "stale": len(stale)}
            self.clock_packets.append(record)
            if not self.has_image or not stale:
                return
            now = time.monotonic()
            if now - self.last_request < 1.0:
                return
            rects = merge_cells(cols, rows, stale, cell)
            if not rects:
                return
            self.last_request = now
            request = {
                "wall": now,
                "cells": len(stale),
                "rects": rects,
                "stale": sorted(stale),
            }
            self.requests.append(request)
            await self.ws.send(json.dumps({
                "type": "request-tiles", "tiles": rects,
            }))


def write_drop(path: Path, cells: list[tuple[int, int]] | str) -> None:
    if cells == "all":
        path.write_text("all\n", encoding="utf-8")
    else:
        path.write_text(
            "\n".join(f"{col},{row}" for col, row in cells) + "\n",
            encoding="utf-8",
        )


def clear_drop(path: Path) -> None:
    try:
        path.unlink()
    except FileNotFoundError:
        pass


async def open_viewer(core: Core, warmup: float = 1.0):
    token = core.ready.get("token", "")
    if not token:
        sys.exit("the ready line carried no session token")
    ws = await websockets.connect(core.session_url(), max_size=None)
    await ws.send(json.dumps(hello_fields(token)))
    viewer = Viewer(ws, token)
    await viewer.pump(warmup)
    if not viewer.has_image:
        # Wait a little longer for the first keyframe on slower hosts.
        await viewer.pump(3.0)
    return ws, viewer


async def scenario_1(args, workdir: Path) -> tuple[bool, list[str]]:
    failures: list[str] = []
    drop_file = workdir / "drop"
    # 640x480 at 10 fps keeps every frame well under the WebSocket video
    # window (256 KiB) and leaves the Python client more time to drain between
    # frames; at 1280x720/15 fps an animated frame was ~363 KiB and any
    # pending write made the host refuse the first picture, which drops the
    # viewer's `has_image` and stops tile_clock broadcasts to it.
    core = Core(args.core, workdir, fps=10, env_overrides={
        "MOLINK_SYNTHETIC_DROP_FILE": str(drop_file),
        "MOLINK_SYNTHETIC_WIDTH": "640",
        "MOLINK_SYNTHETIC_HEIGHT": "480",
    })
    lines: list[str] = []
    try:
        core.start()
        ws, viewer = await open_viewer(core, warmup=0.8)
        if not viewer.has_image:
            failures.append("no initial picture")
        cell = (4, 2)
        write_drop(drop_file, [cell])
        start = time.monotonic()
        request = None
        recovered_at = None
        while time.monotonic() - start < 4.0:
            before = len(viewer.requests)
            before_frames = len(viewer.frames)
            await viewer.pump(0.1)
            if len(viewer.requests) > before and request is None:
                request = viewer.requests[-1]
            if request is not None:
                for candidate in viewer.frames[before_frames:]:
                    if cell in candidate.get("covered", set()):
                        recovered_at = time.monotonic()
                        break
                if recovered_at is not None:
                    break
        if request is None:
            failures.append("no request-tiles after one cell went stale")
        else:
            cells = request["cells"]
            rects = request["rects"]
            if cells != 1:
                failures.append(f"request covered {cells} cells, expected 1")
            expected = {"x": cell[0] * 128, "y": cell[1] * 128, "w": 128, "h": 128}
            if rects != [expected]:
                failures.append(f"request rects {rects} != only the stale cell {expected}")
        if recovered_at is None:
            failures.append("the withheld cell never recovered")
        elif recovered_at - start > 3.0:
            failures.append(f"recovery took {recovered_at - start:.2f}s")
        # Second pass: 10 scattered cells must merge to fewer than 10 rects.
        clear_drop(drop_file)
        await viewer.pump(0.3)
        # 5x4 = 20 cells: two 2x2 blocks and one 1x2 pair, all within the grid.
        scattered = [(1, 0), (2, 0), (1, 1), (2, 1),
                     (3, 0), (4, 0), (3, 1), (4, 1),
                     (1, 3), (2, 3)]
        write_drop(drop_file, scattered)
        start2 = time.monotonic()
        request2 = None
        recovered2 = False
        while time.monotonic() - start2 < 4.0:
            before = len(viewer.requests)
            before_frames = len(viewer.frames)
            await viewer.pump(0.1)
            if len(viewer.requests) > before and request2 is None:
                request2 = viewer.requests[-1]
            if request2 is not None:
                for candidate in viewer.frames[before_frames:]:
                    if all(c in candidate.get("covered", set()) for c in scattered):
                        recovered2 = True
                        break
                if recovered2:
                    break
        if request2 is None:
            failures.append("no request-tiles for 10 scattered cells")
        else:
            if request2["cells"] < 10:
                failures.append(f"scattered request covered only {request2['cells']} cells")
            if len(request2["rects"]) >= 10:
                failures.append(
                    f"10 scattered cells produced {len(request2['rects'])} rects; merge did not reduce it"
                )
        if not recovered2:
            failures.append("scattered cells never recovered")
        await ws.close()
    finally:
        core.stop()
    text = core.text()
    request_keyframes = text.count("host: request-keyframe")
    refresh_logs = len(re.findall(r"host: tile refresh cells=\d+ bytes=\d+", text))
    if request_keyframes:
        failures.append(f"host logged {request_keyframes} request-keyframe(s)")
    lines.append(f"scenario 1: request-keyframe={request_keyframes} tile-refresh-logs={refresh_logs} "
                 f"smoke_requests={len(viewer.requests) if 'viewer' in locals() else 0}")
    lines.append("  PASS" if not failures else "  FAIL: " + "; ".join(failures))
    return not failures, lines


async def scenario_2(args, workdir: Path) -> tuple[bool, list[str]]:
    failures: list[str] = []
    drop_file = workdir / "drop"
    core = Core(args.core, workdir, fps=6, env_overrides={
        "MOLINK_SYNTHETIC_DROP_FILE": str(drop_file),
        "MOLINK_SYNTHETIC_WIDTH": "1920",
        "MOLINK_SYNTHETIC_HEIGHT": "1080",
    })
    lines: list[str] = []
    try:
        core.start()
        ws, viewer = await open_viewer(core, warmup=1.5)
        if not viewer.has_image:
            failures.append("no initial picture at 1080p")
        write_drop(drop_file, "all")
        start = time.monotonic()
        request = None
        recovered_at = None
        response_frame = None
        while time.monotonic() - start < 6.0:
            before_frames = len(viewer.frames)
            before_requests = len(viewer.requests)
            await viewer.pump(0.1)
            if len(viewer.requests) > before_requests and request is None:
                request = viewer.requests[-1]
            if request is not None and len(viewer.frames) > before_frames:
                candidate = viewer.frames[-1]
                if candidate["cells"] == 135:
                    response_frame = candidate
                    recovered_at = time.monotonic()
                    break
        if request is None:
            failures.append("no request-tiles for a whole-screen loss")
        else:
            if request["cells"] != 135:
                failures.append(f"whole-screen request covered {request['cells']} cells, expected 135")
            if len(request["rects"]) != 1:
                failures.append(f"whole-screen request used {len(request['rects'])} rects, expected 1")
        if response_frame is None:
            failures.append("no whole-screen frame repaired the 135 cells")
        else:
            if (response_frame["flags"] & FRAME_FLAG_KEYFRAME) == 0:
                failures.append("whole-screen repair frame was not a keyframe")
            if response_frame["tile_count"] != 1:
                failures.append(
                    f"whole-screen repair used {response_frame['tile_count']} blobs, expected 1"
                )
            if (response_frame["packet_flags"] & PACKET_FLAG_TILE_REFRESH) != 0:
                failures.append("repair used an independent tile-refresh packet")
        await ws.close()
    finally:
        core.stop()
    text = core.text()
    request_keyframes = text.count("host: request-keyframe")
    request_tiles_lines = re.findall(r"host: request-tiles for (\d+) rect\(s\)", text)
    if request_keyframes:
        failures.append(f"host logged {request_keyframes} request-keyframe(s)")
    if any(int(count) > 1 for count in request_tiles_lines):
        failures.append(f"request-tiles carried too many rects: {request_tiles_lines}")
    if not any(int(count) == 1 for count in request_tiles_lines):
        failures.append(f"no request-tiles for 1 merged rect was logged: {request_tiles_lines}")
    lines.append("scenario 2: 1080p whole-screen loss: "
                 f"requests={len(viewer.requests) if 'viewer' in locals() else 0} "
                 f"host-request-tiles={request_tiles_lines} "
                 f"request-keyframe={request_keyframes} "
                 f"tile-refresh-frames={viewer.packet_tile_refresh_frames if 'viewer' in locals() else 0}")
    lines.append("  PASS" if not failures else "  FAIL: " + "; ".join(failures))
    return not failures, lines


async def scenario_3(args, workdir: Path) -> tuple[bool, list[str]]:
    failures: list[str] = []
    core = Core(args.core, workdir, fps=15, env_overrides={
        "MOLINK_SYNTHETIC_STATIC": "1",
    })
    lines: list[str] = []
    try:
        core.start()
        ws, viewer = await open_viewer(core, warmup=0.8)
        if not viewer.has_image:
            failures.append("no initial picture on the static screen")
        keyframes_before = sum(
            1 for frame in viewer.frames
            if (frame["flags"] & FRAME_FLAG_KEYFRAME) != 0
        )
        await viewer.pump(args.static_seconds)
        keyframes_after = sum(
            1 for frame in viewer.frames
            if (frame["flags"] & FRAME_FLAG_KEYFRAME) != 0
        )
        if viewer.requests:
            failures.append(f"{len(viewer.requests)} request-tiles sent on a static screen")
        if keyframes_after != keyframes_before:
            failures.append("a keyframe frame was sent during the static window")
        if len(viewer.clock_packets) < max(1, args.static_seconds - 3):
            failures.append(
                f"only {len(viewer.clock_packets)} tile_clock packets in {args.static_seconds}s"
            )
        await ws.close()
    finally:
        core.stop()
    text = core.text()
    request_keyframes = text.count("host: request-keyframe")
    request_tiles = len(re.findall(r"host: request-tiles for", text))
    if request_keyframes:
        failures.append(f"host logged {request_keyframes} request-keyframe(s)")
    if request_tiles:
        failures.append(f"host logged {request_tiles} request-tiles")
    lines.append(f"scenario 3: static {args.static_seconds}s: "
                 f"clocks={len(viewer.clock_packets) if 'viewer' in locals() else 0} "
                 f"request-tiles={request_tiles} request-keyframe={request_keyframes}")
    lines.append("  PASS" if not failures else "  FAIL: " + "; ".join(failures))
    return not failures, lines


async def scenario_4(args, workdir: Path) -> tuple[bool, list[str]]:
    failures: list[str] = []
    core = Core(args.core, workdir, fps=15, env_overrides={
        "MOLINK_SYNTHETIC_STATIC": "1",
    })
    lines: list[str] = []
    try:
        core.start()
        ws, viewer = await open_viewer(core, warmup=0.8)
        if not viewer.has_image:
            failures.append("no initial picture on the static screen")
        cell = (2, 1)
        rect = {"x": cell[0] * 128, "y": cell[1] * 128, "w": 128, "h": 128}
        start = time.monotonic()
        await ws.send(json.dumps({"type": "request-tiles", "tiles": [rect]}))
        response = None
        while time.monotonic() - start < 1.5:
            await viewer.pump(0.05)
            if cell in viewer.last_covered and viewer.last_frame is not None:
                if viewer.last_frame_wall > start:
                    response = viewer.last_frame
                    break
        if response is None:
            failures.append("static screen did not repair the dirty block within 1s")
        else:
            latency = response["wall"] - start
            if latency > 1.0:
                failures.append(f"static repair took {latency:.2f}s (>1s)")
            if (response["packet_flags"] & PACKET_FLAG_TILE_REFRESH) != 0:
                failures.append("static repair used an independent tile-refresh packet")
        if viewer.packet_tile_refresh_frames:
            failures.append("saw a packet flagged kPacketFlagTileRefresh")
        await ws.close()
        lines.append(f"scenario 4: static dirty-block repair latency="
                     f"{(response['wall'] - start) if response else -1:.3f}s")
    finally:
        core.stop()
    text = core.text()
    request_keyframes = text.count("host: request-keyframe")
    if request_keyframes:
        failures.append(f"host logged {request_keyframes} request-keyframe(s)")
    lines.append("  PASS" if not failures else "  FAIL: " + "; ".join(failures))
    return not failures, lines


async def scenario_5(args, workdir: Path) -> tuple[bool, list[str]]:
    failures: list[str] = []
    slow_file = workdir / "slow"
    drop_file = workdir / "drop"
    core = Core(args.core, workdir, fps=15, env_overrides={
        "MOLINK_SYNTHETIC_SLOW_FILE": str(slow_file),
        "MOLINK_SYNTHETIC_DROP_FILE": str(drop_file),
    })
    lines: list[str] = []
    slow_file.write_text("400\n", encoding="utf-8")
    try:
        core.start()
        ws, viewer = await open_viewer(core, warmup=0.8)
        # Wait for the cost-ratio state machine to escalate.
        start = time.monotonic()
        escalated = False
        while time.monotonic() - start < 4.0:
            await viewer.pump(0.1)
            text = core.text()
            if re.search(r"host: tile pack strategy=full\b", text):
                escalated = True
                break
        if not escalated:
            failures.append("strategy never escalated to full under slow builds")
        slow_file.unlink(missing_ok=True)
        # Also withhold one cell while recovering: repairs must still land.
        cell = (3, 1)
        write_drop(drop_file, [cell])
        start = time.monotonic()
        downgraded = False
        repaired = False
        while time.monotonic() - start < 6.0:
            await viewer.pump(0.1)
            text = core.text()
            if re.search(r"host: tile pack strategy=(rects|cells)\b", text):
                downgraded = True
            if cell in viewer.last_covered and viewer.requests:
                repaired = True
            if downgraded and repaired:
                break
        if not downgraded:
            failures.append("strategy never fell back to a finer mode after recovery")
        if not repaired:
            failures.append("a withheld cell was lost while strategy adapted")
        await ws.close()
    finally:
        core.stop()
    text = core.text()
    request_keyframes = text.count("host: request-keyframe")
    strategies = re.findall(r"host: tile pack strategy=(\w+)", text)
    if request_keyframes:
        failures.append(f"host logged {request_keyframes} request-keyframe(s)")
    lines.append(f"scenario 5: adaptive strategies={strategies[:12]} "
                 f"request-keyframe={request_keyframes}")
    lines.append("  PASS" if not failures else "  FAIL: " + "; ".join(failures))
    return not failures, lines


def selftest() -> int:
    stale = {(2, 3), (3, 3), (2, 4), (3, 4), (6, 1)}
    rects = merge_cells(10, 8, stale)
    ok = (
        len(rects) == 2
        and rects[0] == {"x": 6 * 128, "y": 128, "w": 128, "h": 128}
        and rects[1] == {"x": 2 * 128, "y": 3 * 128, "w": 256, "h": 256}
    )
    full = merge_cells(15, 9, {(c, r) for c in range(15) for r in range(9)})
    ok = ok and len(full) == 1 and full[0] == {"x": 0, "y": 0, "w": 15 * 128, "h": 9 * 128}
    print("tile clock probe self-test: " + ("PASS" if ok else f"FAIL: {rects}"))
    return 0 if ok else 1


def resolve_core(path: str | None) -> str:
    if path:
        return path
    root = Path(__file__).resolve().parent.parent
    for candidate in (root / "backend/build/molink-core", root / "build/molink-core"):
        if candidate.exists():
            return str(candidate)
    return str(root / "build/molink-core")


async def run(args: argparse.Namespace) -> int:
    selected = {
        "all": [1, 2, 3, 4, 5],
        "1": [1], "2": [2], "3": [3], "4": [4], "5": [5],
    }[args.scenario]
    runners = {1: scenario_1, 2: scenario_2, 3: scenario_3,
               4: scenario_4, 5: scenario_5}
    all_ok = True
    reports: list[str] = []
    for number in selected:
        workdir = Path(tempfile.mkdtemp(prefix=f"molink-tile-clock-{number}-"))
        ok, lines = await runners[number](args, workdir)
        reports.append("\n".join(lines))
        all_ok = all_ok and ok
    print("\n".join(reports))
    return 0 if all_ok else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default=None)
    parser.add_argument("--scenario", default="all",
                        choices=["all", "1", "2", "3", "4", "5"])
    parser.add_argument("--static-seconds", type=float, default=10.0)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    args.core = resolve_core(args.core)
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
