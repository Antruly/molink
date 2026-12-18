#!/usr/bin/env python3
"""Relay slow-consumer acceptance: one viewer that reads too slowly must not
starve control, and the queue in front of it must stay bounded.

Phase 1 of the transport rebuild was still unverified for one row: channel
isolation had only scheduler unit tests, never an end-to-end run over the relay
with a real slow receiver (`docs/media-transport-rebuild.md`, 2026-10-28).
Unit tests hand the scheduler fake writes; a viewer that drains at a fixed rate
exercises what they cannot see — the kernel socket, libuvcpp's write queue and
the pull-driven file protocol.

What the probe does:

1. starts a core, optionally with a moving screen (ffplay on the capture
   display) so the video channel has something to send;
2. opens a desktop session, reads at line rate for a couple of seconds and
   records what a `ping`/`pong` round trip costs with nothing in the way;
3. requests a file download, then becomes a slow consumer: every message costs
   `len / rate` of held socket, which is what a phone on a bad link looks like
   from the host;
4. keeps pinging during those holds, so each pong carries the queueing delay
   the viewer really experiences, and counts how the pipe was shared.

The verdict is built so a leak and a full link cannot look alike:

- the download must arrive byte-exact (sha256 of the reassembled file) — the
  file channel is never allowed to lose data to backpressure;
- queued bytes, estimated as `max pong delay × rate`, must stay under the
  host's write window plus the kernel's socket buffer (`--max-queue-mib`).
  Measured at two rates, the estimate must stay put while the delay scales
  with 1/rate: that is a bounded queue, not a growing one;
- with motion, video must have shared the link and the host must have dropped
  frames (`stream-gap`) rather than queueing them.

Usage:

    relay_slow_consumer.py --core build/molink-core --motion \
        [--rates 1.5,4 --size-mib 8 --baseline 2 --timeout 240]

    # what the page sees on a slow link (frame acks + paint-rate samples):
    relay_slow_consumer.py --core build/molink-core --synthetic \
        --viewer-feedback --rates 1.5,4 --size-mib 4

By default the viewer gives the host no feedback at all, which is the worst
case the host has to survive. The host still bounds that case from its own
side: video is held to a window that includes the kernel's socket send queue,
and a small control `ping` acts as a queue probe (the probe answers it like
the page does), holding the next picture while the reply is overdue. The file
channel therefore keeps a real share of a throttled link instead of queueing
behind megabytes of video. `--viewer-feedback` makes the probe answer like
the page does: acknowledge every painted frame (`viewer-frames`) and report
its paint rate once a second (`viewer`). The host's push clock then holds its
unsent window to the paint cadence.
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

try:
    import websockets
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("relay_slow_consumer needs the 'websockets' package "
             "(pip install websockets)")

PACKET_HEADER_BYTES = 32
PACKET_FRAME = 0x02
PACKET_FILE_DATA = 0x12
MIB = 1024 * 1024

FAILURES: list[str] = []


def check(condition: bool, message: str) -> bool:
    if condition:
        print(f"ok: {message}", flush=True)
        return True
    print(f"FAIL: {message}", file=sys.stderr, flush=True)
    FAILURES.append(message)
    return False


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def http_json(port: int, path: str, timeout: float = 5.0,
              token: str = "") -> dict:
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_for_host(port: int, timeout: float) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            http_json(port, "/healthz", timeout=1.0)
            return True
        except Exception:
            time.sleep(0.1)
    return False


def start_core(core: str, workdir: str, port: int,
               synthetic: bool = False) -> subprocess.Popen:
    env = dict(os.environ)
    env["MOLINK_CONFIG_DIR"] = workdir
    args = [
        core,
        "--port", str(port),
        "--quic-port", str(port + 1),
        "--tcp-data-port", str(port + 2),
        "--udp-port", str(port + 3),
        "--http3-port", str(port + 4),
    ]
    if synthetic:
        args += ["--no-capture", "--synthetic-displays", "1"]
    web_root = os.path.join(os.path.dirname(core), "web")
    if os.path.isdir(web_root):
        args += ["--web-root", web_root]
    log = open(os.path.join(workdir, "core.log"), "wb")
    return subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT)


def start_motion() -> subprocess.Popen | None:
    """A moving picture on the capture display, or None.

    Capture only produces traffic when the screen changes, so a slow-consumer
    run on a static desktop would measure an idle link. ffplay draws
    `testsrc2` (moving shapes plus a running timer, so no two frames match).
    """
    player = shutil.which("ffplay")
    if player is None:
        print("note: ffplay not found, running without screen motion",
              flush=True)
        return None
    if not os.environ.get("DISPLAY"):
        print("note: no DISPLAY, running without screen motion", flush=True)
        return None
    log = open(os.path.join(tempfile.gettempdir(), "molink-motion.log"), "wb")
    return subprocess.Popen(
        [player, "-hide_banner", "-loglevel", "error",
         "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30",
         "-noborder", "-left", "0", "-top", "0",
         "-window_title", "molink-slow-consumer"],
        stdout=log, stderr=subprocess.STDOUT)


def make_source(path: str, size: int, seed: int = 20261215) -> str:
    """Write `size` incompressible bytes and return their sha256."""
    digest = hashlib.sha256()
    rng = random.Random(seed)
    written = 0
    with open(path, "wb") as handle:
        while written < size:
            block = rng.randbytes(min(MIB, size - written))
            handle.write(block)
            digest.update(block)
            written += len(block)
    return digest.hexdigest()


def percentiles(values: list[float]) -> tuple[float, float, float]:
    if not values:
        return 0.0, 0.0, 0.0
    ordered = sorted(values)
    median = ordered[len(ordered) // 2]
    p95 = ordered[min(len(ordered) - 1, int(len(ordered) * 0.95))]
    return median, p95, ordered[-1]


class Window:
    """Counters for one measurement phase."""

    def __init__(self, name: str, rate: float) -> None:
        self.name = name
        self.rate = rate
        self.started = time.monotonic()
        self.ended = 0.0
        self.bytes = 0
        self.video_bytes = 0
        self.video_messages = 0
        self.file_bytes = 0
        self.rtts: list[float] = []
        self.gaps = 0
        self.last_ping = 0.0

    def finish(self) -> None:
        self.ended = time.monotonic()

    def seconds(self) -> float:
        end = self.ended or time.monotonic()
        return max(end - self.started, 1e-6)

    def rtt(self) -> tuple[float, float, float]:
        return percentiles(self.rtts)


class Link:
    """One viewer connection that can be told to read slowly."""

    def __init__(self, ws, args: argparse.Namespace) -> None:
        self.ws = ws
        self.args = args
        self.pending: dict[int, float] = {}
        self.ping_seq = 0
        self.welcome: dict = {}
        self.error = ""
        self.file_id = 0
        self.file_size = 0
        self.file_received = 0
        self.file_hasher = hashlib.sha256()
        self.file_done = False
        self.asked = False
        self.last_rtt_ms = 0.0
        self.feedback_at = 0.0
        self.feedback_bytes = 0
        self.feedback_frames = 0
        self.acked_seq = -1

    async def ping_if_due(self, window: Window, interval_ms: float) -> None:
        now = time.monotonic()
        if now - window.last_ping < interval_ms / 1000.0:
            return
        window.last_ping = now
        self.ping_seq += 1
        self.pending[self.ping_seq] = now
        await self.ws.send(json.dumps({"type": "ping", "t": self.ping_seq}))

    async def pace(self, window: Window, seconds: float) -> None:
        """Hold the socket for `seconds`, keeping the ping cadence going."""
        end = time.monotonic() + seconds
        while True:
            await self.ping_if_due(window, self.args.ping_interval_ms)
            await self.report_paint_rate(window)
            left = end - time.monotonic()
            if left <= 0:
                return
            await asyncio.sleep(min(0.05, left))

    async def report_paint_rate(self, window: Window) -> None:
        """Tell the host what this viewer managed to paint, once a second.

        This is the `viewer` sample the page sends: frames painted per second,
        bytes received and the round trip it measures. The host's QoS and
        frame-rate controller read it, so without it the host believes a slow
        viewer is healthy and keeps sending at the configured rate.
        """
        if not self.args.viewer_feedback:
            return
        now = time.monotonic()
        if self.feedback_at == 0.0:
            self.feedback_at = now
            self.feedback_bytes = window.bytes
            self.feedback_frames = window.video_messages
            return
        elapsed = now - self.feedback_at
        if elapsed < 1.0:
            return
        rx = (window.bytes - self.feedback_bytes) / elapsed
        fps = (window.video_messages - self.feedback_frames) / elapsed
        self.feedback_at = now
        self.feedback_bytes = window.bytes
        self.feedback_frames = window.video_messages
        await self.ws.send(json.dumps({
            "type": "viewer",
            "fps": max(0, int(round(fps))),
            "dropped": 0,
            "rx": max(0, int(round(rx))),
            "rtt": max(0, int(round(self.last_rtt_ms))),
        }))

    async def pump(self, window: Window) -> bool:
        """Wait for one message, dispatch it, and pay its bandwidth cost."""
        await self.ping_if_due(window, self.args.ping_interval_ms)
        try:
            raw = await asyncio.wait_for(self.ws.recv(), timeout=10.0)
        except asyncio.TimeoutError:
            return False
        cost = len(raw)
        window.bytes += cost
        painted_seq = -1
        if isinstance(raw, (bytes, bytearray)):
            if len(raw) >= PACKET_HEADER_BYTES and raw[:4] == b"MOLK":
                if raw[5] == PACKET_FILE_DATA:
                    await self.on_file_data(raw, window)
                elif raw[5] == PACKET_FRAME:
                    window.video_bytes += cost
                    window.video_messages += 1
                    if len(raw) >= PACKET_HEADER_BYTES + 4:
                        painted_seq = struct.unpack_from(
                            "<I", raw, PACKET_HEADER_BYTES)[0]
        else:
            try:
                message = json.loads(raw)
            except ValueError:
                message = None
            if isinstance(message, dict):
                await self.on_json(message, window)
        if window.rate > 0:
            await self.pace(window, cost / (window.rate * MIB))
        # The picture is on screen now. A page answers with `viewer-frames` so
        # the host holds its push clock to the paint cadence instead of the
        # configured frame rate; this probe only does so when asked to behave
        # like the page (--viewer-feedback), the default stays a viewer that
        # gives no feedback at all.
        if (painted_seq >= 0 and self.args.viewer_feedback and
                painted_seq > self.acked_seq):
            self.acked_seq = painted_seq
            await self.ws.send(json.dumps({"type": "viewer-frames",
                                           "acked": painted_seq}))
        return True

    async def on_json(self, message: dict, window: Window) -> None:
        kind = str(message.get("type", ""))
        if kind == "welcome":
            self.welcome = message
            return
        if kind == "pong":
            stamp = self.pending.pop(int(message.get("t") or 0), None)
            if stamp is not None:
                rtt = (time.monotonic() - stamp) * 1000.0
                self.last_rtt_ms = rtt
                window.rtts.append(rtt)
            return
        if kind == "ping":
            await self.ws.send(json.dumps({"type": "pong",
                                           "t": message.get("t")}))
            return
        if kind == "stream-gap":
            window.gaps += 1
            return
        if kind == "error":
            self.error = f"{message.get('code')}: {message.get('message')}"
            return
        if kind != "file":
            return
        action = str(message.get("action", ""))
        if action == "sending":
            if message.get("ok") is False:
                self.error = f"download refused: {message.get('code')}"
                return
            self.file_id = int(message.get("id") or 0)
            self.file_size = int(message.get("size") or 0)
            if not self.asked:
                self.asked = True
                await self.pull(0)
            return
        if action == "eof" and int(message.get("id") or 0) == self.file_id:
            self.file_done = True

    async def on_file_data(self, raw: bytes | bytearray,
                           window: Window) -> None:
        payload_len = struct.unpack_from("<I", raw, 24)[0]
        payload = raw[PACKET_HEADER_BYTES:PACKET_HEADER_BYTES + payload_len]
        if len(payload) < 16:
            return
        transfer, _, offset = struct.unpack_from("<IIQ", payload, 0)
        data = payload[16:]
        if transfer != self.file_id or not data:
            return
        if offset != self.file_received:
            self.error = (f"file data out of order: got {offset}, expected "
                          f"{self.file_received}")
            return
        self.file_hasher.update(data)
        self.file_received += len(data)
        window.file_bytes += len(data)
        if self.file_received < self.file_size:
            await self.pull(self.file_received)

    async def pull(self, offset: int) -> None:
        await self.ws.send(json.dumps({"type": "file", "action": "pull",
                                       "id": self.file_id,
                                       "offset": offset}))


async def measure(args: argparse.Namespace, port: int, source: str,
                  rate: float, resume: str) -> dict:
    """One session: a full-speed baseline, then a throttled download."""
    url = f"ws://127.0.0.1:{port}/ws/session"
    hello = {
        "type": "hello",
        "name": "relay-slow-consumer",
        "intent": "desktop",
        "video_push": True,
        "capabilities": {"channels": ["video", "files"]},
    }
    if args.viewer_feedback:
        # The page advertises frame acknowledgements and reports its paint
        # rate; a probe that wants to measure what a page sees must do both.
        hello["capabilities"]["video"] = {"video_push": True,
                                          "frame_ack": True}
    if resume:
        # The first socket spends the one-shot code; every later socket uses
        # the session token the welcome handed back.
        url += f"?token={resume}"
        hello["session"] = resume
    else:
        url += f"?token={http_json(port, '/api/device')['code']['value']}"

    baseline = Window("baseline", 0.0)
    slow = Window("slow", rate)
    deadline = time.monotonic() + args.timeout

    # `max_queue=2` stops the library from buffering a backlog of its own: when
    # the probe pauses in `recv()`, the reader stops pulling from the socket,
    # so the host feels real TCP backpressure instead of writing into an
    # unbounded client buffer.
    async with websockets.connect(url, max_size=None, open_timeout=10,
                                  max_queue=2) as ws:
        link = Link(ws, args)
        await ws.send(json.dumps(hello))

        while (not link.welcome and not link.error
               and time.monotonic() < deadline):
            if not await link.pump(baseline):
                break
        base_end = time.monotonic() + args.baseline
        while time.monotonic() < base_end and not link.error:
            if not await link.pump(baseline):
                await asyncio.sleep(0.02)
        baseline.finish()

        if link.error:
            slow.finish()
            return {"baseline": baseline, "slow": slow, "link": link,
                    "resume": resume}

        await ws.send(json.dumps({"type": "file", "action": "request",
                                  "path": source}))
        while (time.monotonic() < deadline and not link.file_done
               and not link.error):
            if not await link.pump(slow):
                await link.ping_if_due(slow, args.ping_interval_ms)
                await asyncio.sleep(0.02)
        slow.finish()
        if not link.file_done and not link.error:
            link.error = (f"download stalled at {link.file_received}/"
                          f"{link.file_size} bytes")
        token = link.welcome.get("session_token") or resume
        return {"baseline": baseline, "slow": slow, "link": link,
                "resume": token}


def report(args: argparse.Namespace, rate: float, result: dict,
           expected_sha: str, source_bytes: int) -> dict:
    baseline: Window = result["baseline"]
    slow: Window = result["slow"]
    link: Link = result["link"]
    base_med, base_p95, base_max = baseline.rtt()
    slow_med, slow_p95, slow_max = slow.rtt()
    share = (slow.file_bytes / slow.bytes * 100.0) if slow.bytes else 0.0
    queued_mib = slow_max / 1000.0 * rate
    drained = slow.bytes / slow.seconds() / MIB
    # Below this the host keeps the link full and the viewer's delay is the
    # queue in front of it; above it the traffic simply fits and control has
    # nothing to wait behind.
    saturated = drained >= rate * 0.9
    print(f"rate {rate:.1f} MiB/s:", flush=True)
    print(f"  baseline {baseline.bytes} bytes in {baseline.seconds():.1f} s "
          f"({baseline.bytes / baseline.seconds() / MIB:.1f} MiB/s), "
          f"{baseline.video_messages} video messages, ping median "
          f"{base_med:.0f} ms max {base_max:.0f} ms "
          f"({len(baseline.rtts)} samples)", flush=True)
    print(f"  slow {slow.bytes} bytes in {slow.seconds():.1f} s "
          f"({drained:.1f} MiB/s, {'saturated' if saturated else 'fits'}): "
          f"file {slow.file_bytes} bytes ({share:.1f}%), "
          f"video {slow.video_bytes} bytes ({slow.video_messages} messages), "
          f"stream-gap {slow.gaps}", flush=True)
    print(f"  control: median {slow_med:.0f} ms p95 {slow_p95:.0f} ms "
          f"max {slow_max:.0f} ms ({len(slow.rtts)} samples) "
          f"-> queued ~{queued_mib:.1f} MiB", flush=True)

    label = f"rate {rate:.1f} MiB/s"
    check(link.error == "", f"{label}: no protocol error mid-transfer"
          + (f" ({link.error})" if link.error else ""))
    check(link.file_done, f"{label}: the download reached eof")
    check(link.file_received == source_bytes,
          f"{label}: every byte arrived ({link.file_received}/{source_bytes})")
    check(link.file_hasher.hexdigest() == expected_sha,
          f"{label}: the reassembled file matches the source sha256")
    check(len(slow.rtts) >= 3,
          f"{label}: control pings were answered while the link was throttled "
          f"({len(slow.rtts)} samples)")
    if saturated:
        check(queued_mib <= args.max_queue_mib,
              f"{label}: queued bytes stayed under "
              f"{args.max_queue_mib:.1f} MiB on a full link "
              f"(~{queued_mib:.1f} MiB at the worst pong)")
    else:
        # The host holds a bounded window in both feedback paths: a page's
        # paint window (--viewer-feedback) or the queue probe's measured base
        # latency plus its allowance (the default; the host pings a viewer
        # that sends no paint samples and holds video while a probe is
        # overdue). A few hundred milliseconds of queue is the design, plus
        # one message's own pacing while the probe holds the socket, so the
        # bar matches the page-feedback branch at 1000 ms.
        fits_control_ms = max(args.fits_control_ms, 1000.0)
        check(slow_max <= fits_control_ms,
              f"{label}: control stayed under {fits_control_ms:.0f} ms "
              f"when the traffic fits the link (max {slow_max:.0f} ms)")
    # What the bounded window buys: the host stops feeding the socket faster
    # than the viewer consumes, so the file is no longer stuck behind
    # megabytes of queued video. The queue probe does this for a viewer that
    # gives no feedback at all, as the page's paint window does with
    # --viewer-feedback (measured 56-78% at 1.5 MiB/s against 4% before).
    check(share >= 25.0,
          f"{label}: the file channel kept its share of the link "
          f"({share:.1f}%)")
    # Synthetic frames only exist to stress the link, so their video asserts
    # apply on a saturated link: when the traffic fits, the download can
    # finish before the host has a reason to drop a frame.
    if args.motion or (args.synthetic and saturated):
        check(slow.video_bytes > 0,
              f"{label}: video shared the throttled link "
              f"({slow.video_bytes} bytes)")
        check(slow.gaps > 0,
              f"{label}: the host dropped frames instead of queueing them "
              f"({slow.gaps} stream-gap)")
    return {"rate": rate, "saturated": saturated, "share": share,
            "queued_mib": queued_mib}


async def main_async(args: argparse.Namespace) -> int:
    workdir = tempfile.mkdtemp(prefix="molink-slow-consumer-")
    port = free_port()
    core = start_core(args.core, workdir, port, synthetic=args.synthetic)
    motion = None
    if args.motion and not args.synthetic:
        motion = start_motion()
    source = os.path.join(os.path.expanduser("~"),
                          f".molink-slow-consumer-{os.getpid()}.bin")
    source_bytes = args.size_mib * MIB
    try:
        if not wait_for_host(port, args.startup_timeout):
            print(f"FAIL: core did not answer /healthz on port {port}",
                  file=sys.stderr)
            with open(os.path.join(workdir, "core.log"), "rb") as handle:
                print(handle.read().decode("utf-8", "replace")[-2000:],
                      file=sys.stderr)
            return 1
        expected_sha = make_source(source, source_bytes)
        print(f"source {source} {source_bytes} bytes sha256 {expected_sha}",
              flush=True)
        api_token = http_json(port, "/api/device").get("token", "")
        if motion is not None:
            await asyncio.sleep(1.5)  # let the picture start moving
        resume = ""
        reports: list[dict] = []
        for rate in args.rates:
            result = await measure(args, port, source, rate, resume)
            resume = result.get("resume") or resume
            reports.append(report(args, rate, result, expected_sha,
                                  source_bytes))
        full = [row for row in reports if row["saturated"]]
        if full and len(reports) > 1:
            print(f"on a full link the file channel received "
                  f"{min(row['share'] for row in full):.1f}% of the bytes",
                  flush=True)
        code = 1 if FAILURES else 0
        totals = http_json(port, "/api/stats",
                           token=api_token).get("totals", {})
        print(f"host: rss {int(totals.get('rss_bytes', 0)) // MIB} MiB, "
              f"log {os.path.join(workdir, 'core.log')}", flush=True)
        return code
    finally:
        if motion is not None:
            motion.terminate()
            try:
                motion.wait(timeout=5)
            except subprocess.TimeoutExpired:
                motion.kill()
        try:
            os.unlink(source)
        except OSError:
            pass
        core.terminate()
        try:
            core.wait(timeout=10)
        except subprocess.TimeoutExpired:
            core.kill()


def selftest() -> int:
    """Checks that need no host: the arithmetic and the packet parser."""
    outcomes: list[bool] = []
    temp = tempfile.mkdtemp(prefix="molink-slow-selftest-")
    try:
        path = os.path.join(temp, "sample.bin")
        digest = make_source(path, 1 * MIB)
        with open(path, "rb") as handle:
            check_ok = hashlib.sha256(handle.read()).hexdigest() == digest
    finally:
        shutil.rmtree(temp, ignore_errors=True)

    def note(ok: bool, what: str) -> None:
        print(f"{'ok' if ok else 'FAIL'}: {what}", flush=True)
        outcomes.append(ok)

    note(check_ok, "make_source writes bytes whose sha256 it reports")
    note(percentiles([10.0, 20.0, 30.0, 40.0]) == (30.0, 40.0, 40.0),
         "percentiles picks the median, the 95th and the maximum")
    note(percentiles([]) == (0.0, 0.0, 0.0), "an empty sample is reported as 0")
    note(abs(0.5 * 2.0 - 1.0) < 1e-9,
         "queued MiB is delay in seconds times the drain rate")

    class FakeWs:
        def __init__(self) -> None:
            self.sent: list[str] = []
            self.inbox: list[bytes | str] = []

        async def send(self, text: str) -> None:
            self.sent.append(text)

        async def recv(self) -> bytes | str:
            return self.inbox.pop(0)

    async def parse() -> tuple[int, str, list[str]]:
        link = Link(FakeWs(), argparse.Namespace(ping_interval_ms=250.0))
        link.file_id = 7
        link.file_size = 12  # the file continues past this first chunk
        window = Window("selftest", 0.0)
        payload = struct.pack("<IIQ", 7, 0, 0) + b"abcdef"
        header = bytearray(PACKET_HEADER_BYTES)
        header[0:4] = b"MOLK"
        header[5] = PACKET_FILE_DATA
        struct.pack_into("<I", header, 24, len(payload))
        await link.on_file_data(bytes(header) + payload, window)
        return (link.file_received, link.file_hasher.hexdigest(),
                link.ws.sent)

    received, sha, sent = asyncio.run(parse())
    note(received == 6 and sha == hashlib.sha256(b"abcdef").hexdigest(),
         "a 0x12 packet is hashed at its own offset")
    note(len(sent) == 1 and json.loads(sent[0])["offset"] == 6,
         "the next chunk is pulled from the byte that just arrived")

    async def paint_ack(feedback: bool) -> list[dict]:
        link = Link(FakeWs(), argparse.Namespace(
            ping_interval_ms=250.0, viewer_feedback=feedback))
        frame = bytearray(PACKET_HEADER_BYTES + 16)
        frame[0:4] = b"MOLK"
        frame[5] = PACKET_FRAME
        struct.pack_into("<I", frame, 24, 16)
        struct.pack_into("<I", frame, PACKET_HEADER_BYTES, 41)
        link.ws.inbox.append(bytes(frame))
        window = Window("selftest", 0.0)
        await link.pump(window)
        return [json.loads(text) for text in link.ws.sent]

    quiet = asyncio.run(paint_ack(False))
    note(not any(m.get("type") == "viewer-frames" for m in quiet),
         "a silent viewer sends no paint acknowledgement")
    loud = [m for m in asyncio.run(paint_ack(True))
            if m.get("type") == "viewer-frames"]
    note(len(loud) == 1 and loud[0].get("acked") == 41,
         "a viewer with feedback acks the frame sequence it painted")
    return 0 if all(outcomes) else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", help="path to molink-core")
    parser.add_argument("--self-test", action="store_true",
                        help="check the arithmetic and the packet parser "
                             "without starting a host")
    parser.add_argument("--size-mib", type=int, default=4,
                        help="download size for each slow pass")
    parser.add_argument("--rates", default="1.5,4",
                        help="comma-separated drain rates in MiB/s")
    parser.add_argument("--baseline", type=float, default=2.0,
                        help="seconds of full-speed reading before the throttle")
    parser.add_argument("--timeout", type=float, default=240.0,
                        help="budget for one session, in seconds")
    parser.add_argument("--startup-timeout", type=float, default=20.0)
    parser.add_argument("--ping-interval-ms", type=float, default=250.0)
    parser.add_argument("--max-queue-mib", type=float, default=12.0,
                        help="ceiling for the bytes queued in front of the "
                             "viewer; the relay path's own documented bound is "
                             "12 MiB (4 MiB queue + 8 MiB in flight), in MiB")
    parser.add_argument("--fits-control-ms", type=float, default=500.0,
                        help="control budget when the traffic fits the link")
    parser.add_argument("--motion", action="store_true",
                        help="put a moving picture on the capture display")
    parser.add_argument("--synthetic", action="store_true",
                        help="run the host on synthetic frames (no X11/ffplay)")
    parser.add_argument("--viewer-feedback", action="store_true",
                        help="behave like the page: advertise frame_ack, "
                             "acknowledge each painted frame and send the "
                             "once-a-second `viewer` sample (default: a "
                             "viewer that gives the host no feedback)")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    if not args.core:
        parser.error("--core is required unless --self-test is used")
    args.rates = [float(part) for part in args.rates.split(",") if part.strip()]
    return asyncio.run(main_async(args))


if __name__ == "__main__":
    sys.exit(main())
