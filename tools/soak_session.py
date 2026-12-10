#!/usr/bin/env python3
"""Hold one desktop session open for a soak period and report its traffic.

Unlike tools/soak_test.py, which cycles connect/work/disconnect, this keeps a
single session alive and measures whether the wire stays busy: frame count,
frame bytes, frame-sequence drops, and every stretch of ten seconds without a
frame. It pings every 30 s and asks for a frame every second, so a static
desktop still produces traffic and a real stall is distinguishable from a
screen that simply did not change.

    # Self-check: no network, synthetic frames for one minute.
    python3 tools/soak_session.py --minutes 1 --dry-run

    # The real thing against the local core.
    python3 tools/soak_session.py --minutes 30

The token comes from http://<host>:<port>/api/device on loopback (that is
where the core exposes its local session token, which never leaves the
machine). Away from the machine pass the verification code or a session token
with --token, or a file with --token-file. If neither is available the script
falls back to ~/.config/molink/client_token, the file the shell uses to open
the local UI. It exits 0 when the run stayed under --max-gaps and 1 when the
gap count is over --max-gaps. A credential or connection error exits 2.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import struct
import sys
import time
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path

try:
    import websockets
except ImportError:  # pragma: no cover - operator hint
    sys.exit("websockets is required: pip install websockets")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_OFFSET = 5
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16
DEFAULT_TOKEN_FILE = Path.home() / ".config" / "molink" / "client_token"
LOOPBACK_NAMES = {"127.0.0.1", "::1", "localhost"}


class FatalSoak(RuntimeError):
    """A failure that reconnecting cannot fix (bad credentials, limit, ...)."""


@dataclass
class FrameStats:
    frames: int = 0
    bytes: int = 0
    drops: int = 0
    last_seq: int | None = None

    def observe_packet(self, seq: int) -> None:
        """Track the per-session packet sequence of FRAME packets.

        A jump forward is a packet the host numbered but this client never
        received -- a drop. A jump backward means a new session (reconnect)
        started its counter at zero, so it is adopted without counting.
        """
        if self.last_seq is not None and seq > self.last_seq:
            self.drops += seq - self.last_seq - 1
        self.last_seq = seq

    def add_frame(self, size: int) -> None:
        self.frames += 1
        self.bytes += size


@dataclass
class GapStats:
    threshold: float
    gaps: int = 0
    max_gap: float = 0.0
    last_frame_at: float = 0.0
    gap_open: bool = False

    def start(self, now: float) -> None:
        self.last_frame_at = now

    def tick(self, now: float) -> None:
        """Count a gap as soon as it crosses the threshold.

        Waiting for the next frame would miss a stall that never ends before
        the deadline, which is exactly the failure a soak is looking for.
        """
        if not self.gap_open and now - self.last_frame_at > self.threshold:
            self.gaps += 1
            self.gap_open = True

    def frame(self, now: float) -> None:
        interval = now - self.last_frame_at
        if interval > self.threshold and not self.gap_open:
            self.gaps += 1
        self.max_gap = max(self.max_gap, interval)
        self.gap_open = False
        self.last_frame_at = now

    def finish(self, now: float) -> None:
        interval = now - self.last_frame_at
        if interval > self.threshold and not self.gap_open:
            self.gaps += 1
        self.max_gap = max(self.max_gap, interval)
        self.gap_open = False


@dataclass
class Soak:
    host: str
    port: int
    seconds: float
    dry_run: bool
    token: str
    token_source: str
    intent: str = "desktop"
    ping_interval: float = 30.0
    request_interval: float = 1.0
    gap_threshold: float = 10.0
    max_gaps: int = 3
    dry_fps: float = 10.0
    reconnect: bool = True
    progress_interval: float = 60.0

    frames: FrameStats = field(default_factory=FrameStats)
    gaps: GapStats = field(default_factory=lambda: GapStats(10.0))
    pings: int = 0
    pongs: int = 0
    server_pings: int = 0
    reconnects: int = 0
    credential_refreshes: int = 0
    errors: int = 0
    video_frames: int = 0
    rtts: list[float] = field(default_factory=list)
    started_at: float = 0.0
    last_progress: float = 0.0
    fatal: str = ""
    session_token: str = ""

    # ---- credentials -------------------------------------------------
    @staticmethod
    def loopback(host: str) -> bool:
        return host in LOOPBACK_NAMES

    def resolve_token(self) -> tuple[str, str]:
        if self.token:
            return self.token, "--token"
        if self.token_source and self.token_source != "auto":
            path = Path(self.token_source).expanduser()
            try:
                return path.read_text(encoding="ascii").strip(), str(path)
            except OSError as exc:
                raise FatalSoak(f"cannot read token file {path}: {exc}") from exc
        if self.loopback(self.host):
            try:
                return self.fetch_device_token(), (
                    f"http://{self.host}:{self.port}/api/device")
            except Exception as exc:  # noqa: BLE001 - fall back to the file
                print(f"[soak] /api/device unavailable ({exc}); trying "
                      f"{DEFAULT_TOKEN_FILE}", file=sys.stderr, flush=True)
        try:
            token = DEFAULT_TOKEN_FILE.read_text(encoding="ascii").strip()
            return token, str(DEFAULT_TOKEN_FILE)
        except OSError:
            pass
        raise FatalSoak(
            "no credential: pass --token (verification code or session token) "
            "or --token-file; /api/device is loopback-only")

    def fetch_device_token(self) -> str:
        url = f"http://{self.host}:{self.port}/api/device"
        request = urllib.request.Request(url)
        with urllib.request.urlopen(request, timeout=5) as reply:
            body = json.loads(reply.read())
        token = body.get("token")
        if not isinstance(token, str) or not token:
            raise FatalSoak("/api/device did not return a token")
        return token

    # ---- statistics --------------------------------------------------
    def tick_gap(self, now: float) -> None:
        self.gaps.tick(now)

    def observe_frame(self, now: float, size: int, seq: int,
                      visible: bool) -> None:
        """Count one FRAME packet and reset the gap clock.

        The host answers every `request-frame`, including with a zero-tile
        "nothing changed" packet. Both kinds prove the session is alive, so
        both reset the gap clock: a static desktop must not look like a stall.
        `visible` only feeds the secondary video-frame counter.
        """
        self.frames.observe_packet(seq)
        self.frames.add_frame(size)
        if visible:
            self.video_frames += 1
        self.gaps.frame(now)

    def progress(self, now: float, force: bool = False) -> None:
        if not force and now - self.last_progress < self.progress_interval:
            return
        self.last_progress = now
        elapsed = now - self.started_at
        print(
            f"[soak] {elapsed:6.0f}s frames={self.frames.frames} "
            f"bytes={self.frames.bytes} drops={self.frames.drops} "
            f"gaps={self.gaps.gaps}",
            file=sys.stderr, flush=True)

    def finalize(self) -> None:
        now = time.monotonic()
        self.gaps.finish(now)

    def exit_code(self) -> int:
        if self.fatal:
            return 2
        return 1 if self.gaps.gaps > self.max_gaps else 0

    def report(self) -> None:
        self.finalize()
        elapsed = max(0.0, time.monotonic() - self.started_at)
        print(f"frames={self.frames.frames} bytes={self.frames.bytes} "
              f"drops={self.frames.drops}")
        print(f"gaps={self.gaps.gaps} max_gap_s={self.gaps.max_gap:.1f}")
        if self.pongs < self.pings:
            missing = self.pings - self.pongs
            print(f"[soak] warnings: {missing} of {self.pings} ping(s) went "
                  f"unanswered", file=sys.stderr, flush=True)
        rtt = ""
        if self.rtts:
            rtt = (f" rtt_ms_avg={sum(self.rtts) / len(self.rtts):.1f}"
                   f" rtt_ms_max={max(self.rtts):.1f}")
        print(f"duration_s={elapsed:.1f} pings={self.pings} "
              f"pongs={self.pongs} server_pings={self.server_pings} "
              f"reconnects={self.reconnects} "
              f"credential_refreshes={self.credential_refreshes} "
              f"errors={self.errors} video_frames={self.video_frames}{rtt}")
        print(f"token_source={self.token_source} dry_run={int(self.dry_run)}")
        if self.fatal:
            print(f"FAIL: {self.fatal}")
        elif self.gaps.gaps > self.max_gaps:
            print(f"FAIL: gaps={self.gaps.gaps} exceeds "
                  f"--max-gaps {self.max_gaps}")

    # ---- dry run -----------------------------------------------------
    async def run_dry(self) -> None:
        now = time.monotonic()
        deadline = now + self.seconds
        next_frame = now
        next_ping = now + self.ping_interval
        interval = 1.0 / max(0.1, self.dry_fps)
        print(f"[soak] dry-run: {self.dry_fps:.0f} synthetic fps for "
              f"{self.seconds:.0f}s, no network", file=sys.stderr, flush=True)
        index = 0
        while now < deadline:
            if now >= next_frame:
                # Sizes wander a little so the byte count is not degenerate.
                size = PACKET_HEADER_BYTES + FRAME_HEADER_BYTES + (
                    8_000 + (index * 7_919) % 40_000)
                self.observe_frame(now, size, index, visible=True)
                index += 1
                next_frame += interval
            if now >= next_ping:
                self.pings += 1
                self.pongs += 1
                self.rtts.append(0.4)
                next_ping += self.ping_interval
            self.tick_gap(now)
            self.progress(now)
            await asyncio.sleep(min(0.02, max(0.0, deadline - now)))
            now = time.monotonic()
        self.progress(now, force=True)

    # ---- real session ------------------------------------------------
    def url(self) -> str:
        token = self.session_token or self.token
        return f"ws://{self.host}:{self.port}/ws/session?token={token}"

    def hello(self) -> str:
        return json.dumps({
            "type": "hello",
            "name": "soak-session",
            "device_id": "soak-session",
            "intent": self.intent,
            "video_push": True,
            "clipboard_pull": False,
            "h264_stream": False,
            "vp9_stream": False,
            "vp8_stream": False,
        })

    def handle_text(self, text: str, now: float) -> dict | None:
        """Consume a control message; returns a reply to send, if any."""
        try:
            message = json.loads(text)
        except json.JSONDecodeError:
            return None
        if not isinstance(message, dict):
            return None
        kind = message.get("type")
        if kind == "welcome":
            token = message.get("session_token")
            if isinstance(token, str) and token:
                self.session_token = token
            print(f"[soak] welcome transport={message.get('transport')} "
                  f"intent={message.get('intent')}", file=sys.stderr,
                  flush=True)
        elif kind == "pong":
            self.pongs += 1
            sent = message.get("t")
            if isinstance(sent, (int, float)):
                self.rtts.append(max(0.0, now * 1000.0 - float(sent)))
        elif kind == "ping":
            self.server_pings += 1
            return {"type": "pong", "t": message.get("t")}
        elif kind == "error":
            self.errors += 1
            code = str(message.get("code", "error"))
            text = str(message.get("message", ""))
            print(f"[soak] host error code={code} {text}", file=sys.stderr,
                  flush=True)
            if code in {"unauthorized", "invalid_token", "host_locked",
                        "session_limit", "too_many_attempts", "ip_banned",
                        "totp_required"}:
                raise FatalSoak(f"host rejected the session: {code} {text}")
        return None

    def handle_binary(self, data: bytes, now: float) -> None:
        if len(data) < PACKET_HEADER_BYTES + FRAME_HEADER_BYTES:
            return
        if data[:4] != PACKET_MAGIC or data[PACKET_TYPE_OFFSET] != PACKET_TYPE_FRAME:
            return
        seq = struct.unpack_from("<I", data, 12)[0]
        tile_count = struct.unpack_from("<H", data, 36)[0]
        self.observe_frame(now, len(data), seq, visible=tile_count > 0)

    async def run_session(self, deadline: float) -> None:
        async with websockets.connect(
            self.url(), max_size=None, open_timeout=10, close_timeout=2
        ) as ws:
            await ws.send(self.hello())
            last_ping = last_request = time.monotonic()
            while time.monotonic() < deadline:
                now = time.monotonic()
                self.tick_gap(now)
                self.progress(now)
                if now - last_ping >= self.ping_interval:
                    self.pings += 1
                    last_ping = now
                    await ws.send(json.dumps(
                        {"type": "ping", "t": now * 1000.0}))
                if now - last_request >= self.request_interval > 0:
                    last_request = now
                    await ws.send(json.dumps({"type": "request-frame"}))
                try:
                    message = await asyncio.wait_for(
                        ws.recv(), timeout=min(0.25, max(0.01, deadline - now)))
                except asyncio.TimeoutError:
                    continue
                now = time.monotonic()
                if isinstance(message, str):
                    reply = self.handle_text(message, now)
                    if reply is not None:
                        await ws.send(json.dumps(reply))
                else:
                    self.handle_binary(message, now)

    async def run_real(self) -> None:
        now = time.monotonic()
        deadline = now + self.seconds
        token, self.token_source = self.resolve_token()
        self.token = token
        print(f"[soak] connecting ws://{self.host}:{self.port}/ws/session "
              f"(token from {self.token_source}, {self.seconds:.0f}s)",
              file=sys.stderr, flush=True)
        backoff = 1.0
        while True:
            try:
                await self.run_session(deadline)
                return
            except FatalSoak as exc:
                # A restarted core mints a new local token; reloading it turns
                # "host restarted" into a recorded gap instead of a dead run.
                # An explicitly given --token cannot be refreshed.
                refreshable = (self.token_source != "--token"
                               and self.credential_refreshes < 3)
                if not (refreshable and self.reconnect):
                    raise
                self.credential_refreshes += 1
                self.session_token = ""
                print(f"[soak] {exc}; reloading credential "
                      f"(#{self.credential_refreshes})", file=sys.stderr,
                      flush=True)
                self.token, self.token_source = self.resolve_token()
                await asyncio.sleep(min(backoff, 2.0))
                backoff = min(backoff * 2.0, 10.0)
                continue
            except Exception as exc:  # noqa: BLE001 - any loss is soak data
                now = time.monotonic()
                if now >= deadline:
                    return
                if not self.reconnect:
                    raise FatalSoak(
                        f"connection lost: {type(exc).__name__}: {exc}") from exc
                self.reconnects += 1
                print(f"[soak] connection lost ({type(exc).__name__}: {exc}); "
                      f"reconnect #{self.reconnects} in {backoff:.0f}s",
                      file=sys.stderr, flush=True)
                await asyncio.sleep(min(backoff, max(0.0, deadline - now)))
                backoff = min(backoff * 2.0, 10.0)

    async def run(self) -> None:
        self.started_at = time.monotonic()
        self.gaps = GapStats(self.gap_threshold)
        self.gaps.start(self.started_at)
        self.last_progress = self.started_at
        if self.dry_run:
            self.token_source = "dry-run"
            await self.run_dry()
            return
        try:
            await self.run_real()
        except FatalSoak as exc:
            self.fatal = str(exc)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Keep one desktop session open and report frames, bytes, "
                    "drops and gaps.")
    parser.add_argument("--minutes", type=float, default=30.0,
                        help="how long to hold the session (default 30)")
    parser.add_argument("--dry-run", action="store_true",
                        help="synthesize frames locally; no network")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=40701)
    parser.add_argument("--token", default="",
                        help="verification code or session token")
    parser.add_argument("--token-file", default="",
                        help="file holding the token (default: ask "
                             "/api/device on loopback, else "
                             f"{DEFAULT_TOKEN_FILE})")
    parser.add_argument("--ping-interval", type=float, default=30.0)
    parser.add_argument("--request-interval", type=float, default=1.0,
                        help="request a frame this often (0 disables)")
    parser.add_argument("--gap-threshold", type=float, default=10.0,
                        help="seconds without a frame that count as a gap")
    parser.add_argument("--max-gaps", type=int, default=3,
                        help="exit non-zero above this many gaps")
    parser.add_argument("--dry-fps", type=float, default=10.0,
                        help="synthetic frame rate for --dry-run")
    parser.add_argument("--no-reconnect", action="store_true",
                        help="fail instead of reconnecting after a drop")
    parser.add_argument("--progress-interval", type=float, default=60.0)
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.minutes <= 0:
        print("--minutes must be greater than zero", file=sys.stderr)
        return 2
    soak = Soak(
        host=args.host,
        port=args.port,
        seconds=args.minutes * 60.0,
        dry_run=args.dry_run,
        token=args.token,
        token_source=args.token_file or "auto",
        ping_interval=args.ping_interval,
        request_interval=args.request_interval,
        gap_threshold=args.gap_threshold,
        max_gaps=args.max_gaps,
        dry_fps=args.dry_fps,
        reconnect=not args.no_reconnect,
        progress_interval=args.progress_interval,
    )
    try:
        asyncio.run(soak.run())
    except KeyboardInterrupt:
        soak.fatal = "interrupted"
    except Exception as exc:  # noqa: BLE001 - report, never traceback
        soak.fatal = f"{type(exc).__name__}: {exc}"
    soak.report()
    return soak.exit_code()


if __name__ == "__main__":
    sys.exit(main())
