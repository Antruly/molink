#!/usr/bin/env python3
"""One long-lived desktop session soak.

Unlike tools/soak_test.py (which cycles connect/work/disconnect), this script
holds a single websocket session open for --minutes, pings every 30 s, and
accounts every FRAME packet it receives. A period of --gap-seconds without a
frame is one gap; a hole in the host's per-session packet sequence is a drop.

    python3 tools/soak_session.py --minutes 30
    python3 tools/soak_session.py --minutes 1 --dry-run

--dry-run does not touch the network: it replays a synthetic 60-second stream
through the same accounting (including one deliberate 12 s silence) so the
summary and failure threshold can be checked on a machine with no core.
"""

from __future__ import annotations

import argparse
import asyncio
import dataclasses
import json
import struct
import sys
import time
import urllib.parse
from pathlib import Path

try:
    import websockets
    from websockets.exceptions import ConnectionClosed
except ImportError:  # --dry-run still works without it
    websockets = None
    ConnectionClosed = None  # type: ignore[assignment,misc]

PACKET_HEADER_BYTES = 32
PACKET_TYPE_FRAME = 0x02
MAGIC = b"MOLK"
DEFAULT_TOKEN_FILE = Path.home() / ".config" / "molink" / "client_token"


class ProtocolError(Exception):
    """The host sent bytes that are not a valid MOLK packet."""


@dataclasses.dataclass
class Stats:
    """Frame accounting for one session.

    `last_frame` starts at the session start, so a host that never sends a
    frame also reports one (trailing) gap instead of a clean zero.
    """

    gap_seconds: float
    last_frame: float
    frames: int = 0
    bytes: int = 0
    drops: int = 0
    gaps: int = 0
    max_gap_s: float = 0.0
    last_seq: int | None = None

    def note_frame(self, now: float, size: int, seq: int) -> None:
        gap = now - self.last_frame
        if gap >= self.gap_seconds:
            self.gaps += 1
            self.max_gap_s = max(self.max_gap_s, gap)
        self.frames += 1
        self.bytes += size
        if self.last_seq is not None:
            delta = (seq - self.last_seq) & 0xFFFFFFFF
            if 1 < delta < 0x80000000:
                self.drops += delta - 1
        self.last_seq = seq
        self.last_frame = now

    def finish(self, now: float) -> None:
        gap = now - self.last_frame
        if gap >= self.gap_seconds:
            self.gaps += 1
            self.max_gap_s = max(self.max_gap_s, gap)


def parse_frame(message: bytes) -> int:
    """Validate a MOLK packet and return its sequence number.

    Only FRAME packets need decoding, but the magic and payload length are
    checked first: bytes that are not one whole MOLK packet are a protocol
    failure, not an unknown message to skip.
    """
    if len(message) < PACKET_HEADER_BYTES:
        raise ProtocolError(f"truncated packet ({len(message)} bytes)")
    if message[:4] != MAGIC:
        raise ProtocolError("bad magic (expected MOLK)")
    payload_len = struct.unpack_from("<I", message, 24)[0]
    if payload_len != len(message) - PACKET_HEADER_BYTES:
        raise ProtocolError(
            f"payload length mismatch ({payload_len} != {len(message) - PACKET_HEADER_BYTES})"
        )
    return struct.unpack_from("<I", message, 12)[0]


def print_summary(
    stats: Stats, elapsed: float, max_gaps: int, prefix: str = "", reason: str = ""
) -> int:
    print(
        f"{prefix}frames={stats.frames} bytes={stats.bytes} drops={stats.drops}"
    )
    print(f"{prefix}gaps={stats.gaps} max_gap_s={stats.max_gap_s:.1f}")
    print(f"{prefix}elapsed={elapsed:.1f}s")
    failed = bool(reason) or stats.gaps > max_gaps
    detail = reason or f"gaps={stats.gaps} {'>' if stats.gaps > max_gaps else '<='} max_gaps={max_gaps}"
    print(f"{prefix}{'FAIL' if failed else 'PASS'}: {detail}")
    return 1 if failed else 0


async def run_real(args: argparse.Namespace, token: str) -> int:
    query = urllib.parse.quote(token, safe="")
    url = f"ws://{args.host}:{args.port}/ws/session?token={query}"
    started = time.monotonic()
    deadline = started + args.minutes * 60.0
    next_ping = started + args.ping_seconds
    stats = Stats(args.gap_seconds, started)
    welcome: dict | None = None
    failure = ""
    print(
        f"soak: {url.split('?')[0]} intent=desktop duration={args.minutes * 60:.0f}s"
        f" ping={args.ping_seconds:.0f}s gap={args.gap_seconds:.0f}s"
    )
    hello = {
        "type": "hello",
        "name": "soak-session",
        "intent": "desktop",
        "video_push": True,
        "clipboard_pull": False,
        "h264_stream": False,
        "vp9_stream": False,
        "vp8_stream": False,
    }
    try:
        async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
            await ws.send(json.dumps(hello))
            # The query token can authenticate before hello; wait for welcome
            # (the intent is only applied once hello arrives).
            auth_deadline = min(started + 15.0, deadline)
            while welcome is None:
                remaining = auth_deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("no welcome from host")
                message = await asyncio.wait_for(ws.recv(), remaining)
                if isinstance(message, (bytes, bytearray)):
                    continue
                data = json.loads(message)
                if data.get("type") == "welcome":
                    welcome = data
                elif data.get("type") == "error":
                    failure = f"host error {data.get('code')}: {data.get('message')}"
                    break
            if failure:
                print(f"soak: {failure}", file=sys.stderr)
            else:
                print(
                    f"soak: welcome session={welcome.get('session')}"
                    f" transport={welcome.get('transport')}/{welcome.get('transport_path')}"
                    f" protocol={welcome.get('protocol')}"
                )
            while not failure:
                now = time.monotonic()
                if now >= deadline:
                    break
                if now >= next_ping:
                    await ws.send(
                        json.dumps({"type": "ping", "t": int(time.time() * 1000)})
                    )
                    next_ping += args.ping_seconds
                    while next_ping <= now:
                        next_ping += args.ping_seconds
                try:
                    message = await asyncio.wait_for(
                        ws.recv(), min(1.0, deadline - now)
                    )
                except asyncio.TimeoutError:
                    continue
                now = time.monotonic()
                if isinstance(message, (bytes, bytearray)):
                    seq = parse_frame(bytes(message))
                    if message[5] == PACKET_TYPE_FRAME:
                        stats.note_frame(now, len(message), seq)
                    continue
                data = json.loads(message)
                kind = data.get("type")
                if kind == "ping":
                    # The host's 15 s heartbeat: answer or it may idle-close us.
                    await ws.send(json.dumps({"type": "pong", "t": data.get("t")}))
                elif kind == "stream-gap":
                    # The host dropped a frame from its own queue. The FRAME
                    # seq jump counts it as a drop; the notice itself carries
                    # no count, so it is only printed when it happens.
                    print("soak: host stream-gap (backpressure)", flush=True)
                elif kind == "error":
                    failure = f"host error {data.get('code')}: {data.get('message')}"
            if not failure:
                try:
                    await ws.send(json.dumps({"type": "bye"}))
                except ConnectionClosed:
                    pass
    except ConnectionClosed as exc:
        failure = f"session closed: {exc.code} {exc.reason}".strip()
    except (TimeoutError, OSError, ProtocolError, json.JSONDecodeError) as exc:
        failure = f"{type(exc).__name__}: {exc}"
    if failure:
        print(f"soak: FAIL {failure}", file=sys.stderr)
        stats.finish(time.monotonic())
        return print_summary(
            stats,
            time.monotonic() - started,
            args.max_gaps,
            reason=failure,
        )
    stats.finish(time.monotonic())
    return print_summary(stats, time.monotonic() - started, args.max_gaps)


def run_dry(args: argparse.Namespace) -> int:
    """Exercise the accounting without a core or network.

    A synthetic 1 s frame cadence runs for --minutes; one 12 s silence is
    inserted so gap detection and max_gap are non-zero. The summary and exit
    code use exactly the same Stats code as a real run.
    """
    duration = args.minutes * 60.0
    stats = Stats(args.gap_seconds, 0.0)
    gap_start = duration * 0.33
    gap_end = min(gap_start + args.gap_seconds + 2.0, duration)
    seq = 0
    tick = 1.0
    while tick <= duration:
        if not (gap_start <= tick < gap_end):
            stats.note_frame(tick, 64 * 1024, seq)
            seq += 1
        tick += 1.0
    stats.finish(duration)
    print(
        f"dry-run: synthetic intent=desktop duration={duration:.0f}s"
        f" ping={args.ping_seconds:.0f}s gap={args.gap_seconds:.0f}s"
    )
    return print_summary(stats, duration, args.max_gaps, prefix="dry-run: ")


def read_token(args: argparse.Namespace) -> str:
    """Resolve the websocket credential.

    The `/ws/session` credential is the core's local session token (or a
    verification code), not the web UI's `client_token`: the latter is only
    accepted by the HTTP API. A core prints the session token through
    `/api/device` on loopback, which is also where a core running under
    MOLINK_CONFIG_DIR can be found. `--token` wins; an explicitly passed
    `--token-file` is literal; otherwise loopback tries `/api/device` first and
    falls back to the historical token file.
    """
    if args.token:
        return args.token.strip()
    if args.token_file is not None:
        try:
            explicit = args.token_file.read_text(encoding="ascii").strip()
        except OSError as exc:
            raise SystemExit(f"cannot read token file {args.token_file}: {exc}")
        if explicit:
            return explicit
        print(f"soak: token file {args.token_file} is empty; trying /api/device")
    if args.host in ("127.0.0.1", "localhost", "::1"):
        try:
            import urllib.request

            with urllib.request.urlopen(
                f"http://{args.host}:{args.port}/api/device", timeout=3
            ) as reply:
                token = json.loads(reply.read()).get("token", "")
            if token:
                return str(token)
        except (OSError, ValueError, json.JSONDecodeError) as exc:
            print(f"soak: /api/device unavailable ({exc}); trying token file")
    try:
        return DEFAULT_TOKEN_FILE.read_text(encoding="ascii").strip()
    except OSError as exc:
        raise SystemExit(
            f"cannot read token file {DEFAULT_TOKEN_FILE}: {exc}\n"
            "pass --token or --token-file; /api/device on loopback exposes the"
            " core's active session token as `token`"
        )


def main() -> int:
    parser = argparse.ArgumentParser(
        description="One long-lived moLink desktop session soak"
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40701)
    parser.add_argument("--minutes", type=float, default=30.0)
    parser.add_argument(
        "--ping-seconds", type=float, default=30.0, help="application ping cadence"
    )
    parser.add_argument(
        "--gap-seconds",
        type=float,
        default=10.0,
        help="silence that counts as one gap",
    )
    parser.add_argument(
        "--max-gaps", type=int, default=3, help="fail above this many gaps"
    )
    parser.add_argument("--token", default="", help="core session token override")
    parser.add_argument(
        "--token-file",
        type=Path,
        default=None,
        help="read the token from this file instead of /api/device; an explicit"
        f" path is always used (the fallback is {DEFAULT_TOKEN_FILE})",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="synthetic local run; no core, no network",
    )
    args = parser.parse_args()
    if args.minutes <= 0:
        parser.error("--minutes must be positive")
    if args.ping_seconds <= 0:
        parser.error("--ping-seconds must be positive")
    if args.gap_seconds <= 0:
        parser.error("--gap-seconds must be positive")
    if args.max_gaps < 0:
        parser.error("--max-gaps must not be negative")
    if args.dry_run:
        return run_dry(args)
    if websockets is None:
        raise SystemExit("websockets is required for a live run: pip install websockets")
    token = read_token(args)
    try:
        return asyncio.run(run_real(args, token))
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
