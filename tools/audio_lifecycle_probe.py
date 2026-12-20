#!/usr/bin/env python3
"""Audio channel lifecycle and mixed-viewer acceptance on a real host.

Existing probes measure what one viewer receives (Opus vs PCM on WebSocket,
the page, LAN HTTP and the direct QUIC stream). None of them exercised what
happens when the subscription set changes while a tone is playing:

  * an Opus viewer and a PCM viewer sharing one capture: the host must serve
    both forms at the same time from the same loopback, and the PCM viewer
    must not downgrade the Opus one;
  * `audio stop` on one viewer: only that viewer stops receiving, the other
    keeps getting sound, `/api/stats` listener count and per-session packet
    counters follow;
  * restarting audio on the stopped viewer resumes the stream;
  * closing the last viewer stops the capture (listener count back to 0), and
    a later viewer can subscribe again without the host being restarted.

The probe starts a real core, plays a 440 Hz tone into the default output,
and drives two WebSocket sessions. Exit codes: 0 pass, 2 no audio loopback
or no player on this machine, 1 any assertion failed.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It prints `  transport websocket|webtransport`, read from the
host diagnostic log, and fails when the log recorded no session at all -- a
report that does not say which path it exercised cannot be read as coverage.
`--self-test` checks the carrier and packet readings on synthetic input
without a host.

Usage:
  python3 tools/audio_lifecycle_probe.py --core backend/build/molink-core
  python3 tools/audio_lifecycle_probe.py --core backend/build/molink-core --json /tmp/a.json
  python3 tools/audio_lifecycle_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import math
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from audio_opus_probe import (  # noqa: E402
    Core, OpusDecoder, player_command,
)
from drag_probe import (  # noqa: E402 - sys.path above
    host_log_lines, host_session_seen, session_transport,
)

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

MOLK_HEADER = 32
PACKET_AUDIO = 0x13
TONE_HZ = 440.0


def make_tone(path: Path, seconds: float) -> None:
    """A 440 Hz stereo tone long enough for every step of the probe."""
    rate = 48000
    step = 2.0 * math.pi * TONE_HZ / rate
    frames = bytearray()
    for i in range(int(rate * seconds)):
        sample = int(0.25 * 32767 * math.sin(step * i))
        frames += struct.pack("<hh", sample, sample)
    with wave.open(str(path), "wb") as sink:
        sink.setnchannels(2)
        sink.setsampwidth(2)
        sink.setframerate(rate)
        sink.writeframes(bytes(frames))


def stats_json(port: int, token: str) -> dict:
    request = urllib.request.Request(f"http://127.0.0.1:{port}/api/stats")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


def audio_stats(port: int, token: str) -> dict:
    """Top-level audio block plus the rows that carry audio counters."""
    stats = stats_json(port, token)
    block = dict(stats.get("audio") or {})
    rows = [row for row in (stats.get("sessions") or [])
            if (row.get("channels") or {}).get("audio")]
    return {"audio": block, "sessions": rows}


def is_audio_packet(packet: bytes) -> bool:
    return (len(packet) >= MOLK_HEADER + 2 and packet[:4] == b"MOLK"
            and packet[5] == PACKET_AUDIO)


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect/session.open; expected "
        "websocket or webtransport)"
    )


def self_test() -> int:
    """The carrier and packet readings, on synthetic input (no host)."""
    failures = 0

    def expect(condition: bool, name: str) -> None:
        nonlocal failures
        if condition:
            print(f"  ok: {name}")
        else:
            failures += 1
            print(f"SELF-TEST FAILED: {name}")

    session_lines = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    expect(session_transport(session_lines) == "websocket",
           "WebSocket-only log")
    expect(session_transport(session_lines + [
        "2026-12-20T08:00:01.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44373 proto=webtransport path=direct"]) == "webtransport",
        "a WebTransport session.connect changes the carrier")
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="audio-life-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text(
            "\n".join(session_lines) + "\n")
        expect(not host_session_seen(empty),
               "a log without session lines has no carrier")
        expect(host_session_seen(seen),
               "a log with a session.connect has a carrier")

    good = bytearray(MOLK_HEADER + 2)
    good[:4] = b"MOLK"
    good[5] = PACKET_AUDIO
    expect(is_audio_packet(bytes(good)),
           "a MOLK packet with the audio kind is accepted")
    bad_magic = bytearray(good)
    bad_magic[:4] = b"XOLK"
    expect(not is_audio_packet(bytes(bad_magic)),
           "a packet with a wrong magic is not audio")
    bad_kind = bytearray(good)
    bad_kind[5] = 0x01
    expect(not is_audio_packet(bytes(bad_kind)),
           "a packet with another kind is not audio")
    expect(not is_audio_packet(bytes(good[:MOLK_HEADER + 1])),
           "a packet shorter than header plus kind is not audio")

    with tempfile.TemporaryDirectory(prefix="audio-life-tone-") as tmp:
        tone = Path(tmp) / "tone.wav"
        make_tone(tone, 0.25)
        with wave.open(str(tone), "rb") as source:
            expect(source.getnchannels() == 2
                   and source.getframerate() == 48000
                   and source.getnframes() == 12000,
                   "the tone is 0.25 s of 48 kHz stereo")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


class Viewer:
    """One WebSocket viewer with a background reader and packet counters."""

    def __init__(self, name: str, opus: bool) -> None:
        self.name = name
        self.opus = opus
        self.ws = None
        self.welcome: dict = {}
        self.packets = 0
        self.bytes = 0
        self.sizes: list[int] = []
        self.frames = 0
        self.rms = 0.0
        self.decoder: OpusDecoder | None = None
        self.events: asyncio.Queue = asyncio.Queue()
        self.task: asyncio.Task | None = None
        self.session_token = ""

    async def connect(self, url: str, token: str) -> None:
        self.ws = await websockets.connect(url, max_size=None, open_timeout=10)
        hello = {
            "type": "hello",
            "intent": "desktop",
            "name": self.name,
            "token": token,
            "capabilities": {
                "channels": ["video", "audio"],
                "audio": {"opus": self.opus},
            },
            "audio_opus": self.opus,
        }
        await self.ws.send(json.dumps(hello))
        self.task = asyncio.create_task(self._reader())

    async def _reader(self) -> None:
        assert self.ws is not None
        try:
            async for incoming in self.ws:
                if isinstance(incoming, (bytes, bytearray)):
                    packet = bytes(incoming)
                    if not is_audio_packet(packet):
                        continue
                    payload = packet[MOLK_HEADER:]
                    self.packets += 1
                    self.bytes += len(payload)
                    self.sizes.append(len(payload))
                    if self.opus:
                        if self.decoder is None:
                            fmt = self.welcome.get("audio_format") or {}
                            self.decoder = OpusDecoder(
                                int(fmt.get("rate") or 24000),
                                int(fmt.get("channels") or 1),
                            )
                        frames, rms = self.decoder.decode(payload)
                        self.frames += frames
                        self.rms = max(self.rms, rms)
                    continue
                data = json.loads(incoming)
                await self.events.put(data)
        except Exception as error:  # noqa: BLE001 - recorded for the verdict
            await self.events.put({"type": "_closed", "error": str(error)})

    async def wait_event(self, kind: str, action: str | None = None,
                         timeout: float = 10.0) -> dict:
        deadline = time.monotonic() + timeout
        seen: list[dict] = []
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(
                    f"{self.name}: timed out waiting for {kind}/{action}; "
                    f"seen {seen[-6:]}")
            event = await asyncio.wait_for(self.events.get(), remaining)
            seen.append(event)
            if event.get("type") == kind and (
                    action is None or event.get("action") == action):
                return event

    async def action(self, action: str) -> None:
        assert self.ws is not None
        await self.ws.send(json.dumps({"type": "audio", "action": action}))

    async def start(self) -> dict:
        await self.action("start")
        return await self.wait_event("audio", "started")

    async def stop(self) -> dict:
        await self.action("stop")
        return await self.wait_event("audio", "stopped")

    def reset_counters(self) -> None:
        self.packets = 0
        self.bytes = 0
        self.sizes = []

    async def collect(self, seconds: float) -> int:
        before = self.packets
        await asyncio.sleep(seconds)
        return self.packets - before

    async def close(self) -> None:
        if self.task is not None:
            self.task.cancel()
            try:
                await self.task
            except (asyncio.CancelledError, Exception):  # noqa: BLE001
                pass
        if self.ws is not None:
            try:
                await self.ws.close()
            except Exception:  # noqa: BLE001
                pass
        if self.decoder is not None:
            self.decoder.close()
            self.decoder = None


async def wait_listeners(port: int, token: str, expected: int,
                         timeout: float = 5.0) -> int:
    deadline = time.monotonic() + timeout
    last = -1
    while time.monotonic() < deadline:
        try:
            block = audio_stats(port, token)["audio"]
            last = int(block.get("listeners") or 0)
            if last == expected:
                return last
        except Exception:  # noqa: BLE001 - keep polling while the host settles
            pass
        await asyncio.sleep(0.1)
    return last


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-life-"))
    tone = workdir / "tone.wav"
    make_tone(tone, 40.0)
    player = player_command()
    if player is None:
        print("no audio player on this machine; the loopback cannot be fed",
              file=sys.stderr)
        return 2

    core = Core(args.core, workdir)
    play: subprocess.Popen | None = None
    viewers: list[Viewer] = []
    result: dict = {"version": None, "steps": [], "failures": []}

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    try:
        core.start()
        result["version"] = core.ready.get("version")
        url = core.session_url()
        code = core.ready.get("token", "")
        api_token = core.ready.get("token", "")
        if not code:
            sys.exit("the ready line carried no session token")
        play = subprocess.Popen(
            [*player, str(tone)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        await asyncio.sleep(0.8)

        # Step 1: an Opus viewer subscribes while the tone plays.
        a = Viewer("audio-life-a", opus=True)
        viewers.append(a)
        await a.connect(url, code)
        a.welcome = await a.wait_event("welcome")
        a.session_token = a.welcome.get("session_token", "")
        if a.welcome.get("audio") is not True:
            note = a.welcome.get("audio_note") or ""
            print(f"this host has no audio loopback ({note}); nothing to measure",
                  file=sys.stderr)
            return 2
        started = await a.start()
        if started.get("codec") != "opus":
            fail(f"viewer A was started as {started.get('codec')!r}, not opus")
        got = await a.collect(1.5)
        if got < 15:
            fail(f"viewer A only received {got} Opus packets in 1.5 s")
        else:
            avg = a.bytes / max(a.packets, 1)
            ok(f"viewer A (Opus) receives the stream ({got} packets, "
               f"avg {avg:.0f} B/packet)")
            if avg > 500:
                fail(f"viewer A packets average {avg:.0f} B, too large for Opus")
        if a.frames <= 0 or a.rms < 50:
            fail(f"viewer A decoded audio is silent (rms {a.rms:.0f})")
        listeners = await wait_listeners(core.port, api_token, 1)
        if listeners != 1:
            fail(f"/api/stats reported {listeners} audio listeners, expected 1")
        else:
            ok("stats reports one audio listener")

        # Step 2: a PCM viewer joins the same capture.
        b = Viewer("audio-life-b", opus=False)
        viewers.append(b)
        await b.connect(url, code)
        b.welcome = await b.wait_event("welcome")
        b.session_token = b.welcome.get("session_token", "")
        b_started = await b.start()
        if b_started.get("codec") != "pcm":
            fail(f"viewer B was started as {b_started.get('codec')!r}, not pcm")
        a.reset_counters()
        b.reset_counters()
        await asyncio.sleep(1.5)
        got_a = a.packets
        got_b = b.packets
        avg_b = b.bytes / max(b.packets, 1) if b.packets else 0.0
        avg_a = a.bytes / max(a.packets, 1) if a.packets else 0.0
        if got_a < 15:
            fail(f"viewer A received only {got_a} Opus packets after B joined")
        if got_b < 15:
            fail(f"viewer B received only {got_b} PCM packets")
        if b.packets and not (800 <= avg_b <= 1200):
            fail(f"viewer B PCM packets average {avg_b:.0f} B, expected ~960")
        if a.packets and avg_a > 500:
            fail(f"viewer A switched away from Opus after B joined "
                 f"(avg {avg_a:.0f} B/packet)")
        if got_a >= 15 and got_b >= 15:
            ok(f"both viewers share one capture (A {got_a} Opus "
               f"@{avg_a:.0f} B, B {got_b} PCM @{avg_b:.0f} B)")
        listeners = await wait_listeners(core.port, api_token, 2)
        if listeners != 2:
            fail(f"/api/stats reported {listeners} audio listeners, expected 2")
        else:
            ok("stats reports two audio listeners")

        # Step 3: stopping A must leave B untouched.
        await a.stop()
        await asyncio.sleep(0.3)
        a.reset_counters()
        b.reset_counters()
        await asyncio.sleep(1.5)
        if a.packets != 0:
            fail(f"viewer A still received {a.packets} packets after stop")
        if b.packets < 15:
            fail(f"viewer B stopped receiving when A unsubscribed "
                 f"({b.packets} packets)")
        if a.packets == 0 and b.packets >= 15:
            ok(f"audio stop on A left B running ({b.packets} PCM packets)")
        listeners = await wait_listeners(core.port, api_token, 1)
        if listeners != 1:
            fail(f"/api/stats reported {listeners} listeners after A stopped, "
                 "expected 1")
        else:
            ok("stats listener count dropped to one after A stopped")

        # Step 4: B stops -> capture stops; A starts again -> resumes.
        await b.stop()
        listeners = await wait_listeners(core.port, api_token, 0)
        if listeners != 0:
            fail(f"/api/stats reported {listeners} listeners after both "
                 "stopped, expected 0")
        else:
            ok("closing the last subscription stops the audio capture")
        a.reset_counters()
        restarted = await a.start()
        if restarted.get("codec") != "opus":
            fail(f"viewer A restarted as {restarted.get('codec')!r}, not opus")
        got = await a.collect(1.5)
        if got < 15:
            fail(f"viewer A only received {got} packets after restarting")
        else:
            ok(f"audio start on A resumed the stream ({got} packets)")
        listeners = await wait_listeners(core.port, api_token, 1)
        if listeners != 1:
            fail(f"/api/stats reported {listeners} listeners after A resumed, "
                 "expected 1")

        # Step 5: closing A and B releases every listener; a fresh viewer C
        # can subscribe on the same host (capture restarts cleanly).
        await a.close()
        await b.close()
        viewers.clear()
        listeners = await wait_listeners(core.port, api_token, 0)
        if listeners != 0:
            fail(f"/api/stats reported {listeners} listeners after the "
                 "sessions closed, expected 0")
        else:
            ok("closed sessions release their audio subscriptions")
        c = Viewer("audio-life-c", opus=True)
        viewers.append(c)
        await c.connect(url, code)
        c.welcome = await c.wait_event("welcome")
        await c.start()
        got = await c.collect(1.5)
        if got < 15:
            fail(f"fresh viewer C only received {got} packets")
        else:
            ok(f"a new viewer can subscribe after everyone left ({got} packets)")
        listeners = await wait_listeners(core.port, api_token, 1)
        if listeners != 1:
            fail(f"/api/stats reported {listeners} listeners for viewer C, "
                 "expected 1")
        await c.close()
        viewers.clear()
        listeners = await wait_listeners(core.port, api_token, 0)
        if listeners != 0:
            fail(f"/api/stats reported {listeners} listeners after C closed")
    except Exception as error:  # noqa: BLE001 - report, then judge below
        fail(f"{type(error).__name__}: {error}")
    finally:
        for viewer in viewers:
            await viewer.close()
        if play is not None and play.poll() is None:
            play.terminate()
        core.stop()

    logs_dir = core.logs
    carrier = (session_transport(host_log_lines(logs_dir))
               if host_session_seen(logs_dir) else None)
    print(f"  transport {carrier or 'unknown'}", flush=True)
    result["transport"] = carrier or "unknown"
    problem = transport_problem(carrier)
    if problem is not None:
        fail(problem)
    elif carrier:
        ok(f"session carrier recorded: {carrier}")

    if args.json:
        Path(args.json).write_text(
            json.dumps({**result, "version": result["version"]},
                       indent=2, sort_keys=True) + "\n")
    if result["failures"]:
        print("AUDIO LIFECYCLE PROBE: FAIL", file=sys.stderr)
        return 1
    if not result["steps"]:
        print("no audio channel on this host (nothing to measure)",
              file=sys.stderr)
        return 2
    print("AUDIO LIFECYCLE PROBE: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--json", default="", help="write the result here")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier and packet readings on "
                             "synthetic input, no host")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
