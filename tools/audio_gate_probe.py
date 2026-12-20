#!/usr/bin/env python3
"""Silence gate acceptance on a real host: mute, stay quiet, resume.

`audio_hub` only has an in-process unit test for its silence gate: after a few
silent 20 ms packets the host stops sending, and the first audible packet
afterwards is flagged as a resume so the viewer can reset its player. What a
viewer sees on the wire (no packets while the host is quiet, then a flagged
packet behind an `audio resume` marker) has never been measured on a real
host with the real PulseAudio loopback.

The probe starts a core, plays a 440 Hz tone into the default output, opens
one Opus viewer and walks two mute/resume cycles:

  * audible: packets arrive, decode non-silent, carry no resume flag;
  * mute: the player is stopped; within a bounded time packets stop and
    `/api/stats.audio` reports `muted_packets > 0`, `sent_packets == 0`,
    `kbps == 0` while `listeners` stays 1 (the subscription is still open);
  * resume: the player is started again; a packet carrying the resume flag
    arrives within a bounded time, an `{"type":"audio","action":"resume"}`
    marker with the negotiated codec came before it, only that first packet
    is flagged, and the audio decodes non-silent again;
  * the same gate transition repeats on a second cycle on the same host.

The second cycle is what separates "the gate muted once" from a state machine:
the hub must close the gate again after a resumed stretch.

Exit codes: 0 pass, 2 no audio loopback or no player on this machine, 1 any
assertion failed.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It prints `  transport websocket|webtransport`, read from the
host diagnostic log, and fails when the log recorded no session at all -- a
report that does not say which path it exercised cannot be read as coverage.
`--self-test` checks the carrier and packet flag readings on synthetic input
without a host.

Usage:
  python3 tools/audio_gate_probe.py --core backend/build/molink-core
  python3 tools/audio_gate_probe.py --core backend/build/molink-core --json /tmp/gate.json
  python3 tools/audio_gate_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from audio_lifecycle_probe import (  # noqa: E402
    MOLK_HEADER, PACKET_AUDIO, Viewer, audio_stats, is_audio_packet, make_tone,
    wait_listeners,
)
from audio_opus_probe import Core, OpusDecoder, player_command  # noqa: E402
from drag_probe import (  # noqa: E402 - sys.path above
    host_log_lines, host_session_seen, session_transport,
)

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

RESUME_FLAG = 0x10
QUIET_SECONDS = 0.5
QUIET_TIMEOUT = 3.0
SILENCE_WINDOW = 1.5
RESUME_TIMEOUT = 3.0


def packet_flags(packet: bytes) -> int:
    return struct.unpack_from("<H", packet, 6)[0]


def flagged_packets(arrivals: list[tuple[float, int, int]]
                    ) -> list[tuple[float, int, int]]:
    """The arrivals that carried the resume flag."""
    return [arrival for arrival in arrivals if arrival[1] & RESUME_FLAG]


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
    """The carrier and packet flag readings, on synthetic input (no host)."""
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
    with tempfile.TemporaryDirectory(prefix="audio-gate-selftest-") as tmp:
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

    def packet(flags: int) -> bytes:
        header = bytearray(MOLK_HEADER)
        header[:4] = b"MOLK"
        header[5] = PACKET_AUDIO
        struct.pack_into("<H", header, 6, flags)
        return bytes(header) + b"\x00\x01"

    quiet = packet(0x00)
    resumed = packet(RESUME_FLAG)
    expect(packet_flags(quiet) == 0, "a quiet audio packet has no flags")
    expect(packet_flags(resumed) & RESUME_FLAG == RESUME_FLAG,
           "the resume flag is read from the packet header's flag word")
    expect(packet_flags(packet(0x04)) == 0x04,
           "the flag word is little-endian at offset 6")
    arrivals = [(0.0, 0x00, 3), (0.02, RESUME_FLAG, 3), (0.04, 0x00, 3)]
    expect(len(flagged_packets(arrivals)) == 1
           and flagged_packets(arrivals)[0][0] == 0.02,
           "only the flagged arrival is picked as the resumed packet")
    expect(flagged_packets([(0.0, 0x00, 3)]) == [],
           "a stretch with no flagged packet has no resume")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


class GateViewer(Viewer):
    """A Viewer that also keeps the packet flags and resume markers."""

    def __init__(self, name: str, opus: bool) -> None:
        super().__init__(name, opus)
        self.arrivals: list[tuple[float, int, int]] = []
        self.markers: list[dict] = []

    async def _reader(self) -> None:
        assert self.ws is not None
        try:
            async for incoming in self.ws:
                if isinstance(incoming, (bytes, bytearray)):
                    packet = bytes(incoming)
                    if not is_audio_packet(packet):
                        continue
                    payload = packet[MOLK_HEADER:]
                    self.arrivals.append(
                        (time.monotonic(), packet_flags(packet), len(payload)))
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
                if data.get("type") == "audio" and data.get("action") == "resume":
                    self.markers.append({**data, "_at": time.monotonic()})
                await self.events.put(data)
        except Exception as error:  # noqa: BLE001 - recorded for the verdict
            await self.events.put({"type": "_closed", "error": str(error)})

    def reset_window(self, reset_decode: bool = True) -> None:
        self.arrivals = []
        self.markers = []
        self.reset_counters()
        if reset_decode:
            self.frames = 0
            self.rms = 0.0

    async def wait_quiet(self, quiet: float = QUIET_SECONDS,
                          timeout: float = QUIET_TIMEOUT) -> float | None:
        """Seconds from now until no packet arrived for @p quiet; None on timeout."""
        started = time.monotonic()
        deadline = started + timeout
        while time.monotonic() < deadline:
            await asyncio.sleep(0.05)
            last = self.arrivals[-1][0] if self.arrivals else 0.0
            if time.monotonic() - last >= quiet:
                return time.monotonic() - started
        return None

    async def wait_flagged(self, timeout: float = RESUME_TIMEOUT
                           ) -> tuple[float, int, int] | None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for arrival in self.arrivals:
                if arrival[1] & RESUME_FLAG:
                    return arrival
            await asyncio.sleep(0.02)
        return None


def start_player(player: list[str], tone: Path) -> subprocess.Popen:
    return subprocess.Popen(
        [*player, str(tone)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def stop_player(play: subprocess.Popen | None) -> float:
    """Stop the tone and return the monotonic time it was asked to stop."""
    stopped = time.monotonic()
    if play is not None and play.poll() is None:
        play.terminate()
        try:
            play.wait(timeout=3)
        except subprocess.TimeoutExpired:
            play.kill()
    return stopped


async def mute_stretch(viewer: GateViewer, core: Core, api_token: str,
                       play: subprocess.Popen | None, cycle: int,
                       result: dict, ok, fail) -> None:
    """Stop the tone, prove the gate closes, then prove it reopens."""
    stopped_at = stop_player(play)
    quiet_after = await viewer.wait_quiet()
    if quiet_after is None:
        fail(f"cycle {cycle}: packets never stopped after the tone was cut "
             f"(last flag {viewer.arrivals[-1][1] if viewer.arrivals else -1})")
        return
    last_at = viewer.arrivals[-1][0]
    close_ms = (last_at - stopped_at) * 1000.0
    if close_ms > 1500.0:
        fail(f"cycle {cycle}: gate took {close_ms:.0f} ms to stop sending, "
             f"expected the silence gate to close within 1.5 s")
    else:
        ok(f"cycle {cycle}: the gate closed {close_ms:.0f} ms after the tone "
           f"stopped (no packet for {QUIET_SECONDS * 1000:.0f} ms)")

    # Prime the stats window, then measure a window that is entirely silent.
    audio_stats(core.port, api_token)
    viewer.reset_window(reset_decode=True)
    await asyncio.sleep(SILENCE_WINDOW)
    block = audio_stats(core.port, api_token)["audio"]
    sent = int(block.get("sent_packets") or 0)
    muted = int(block.get("muted_packets") or 0)
    kbps = float(block.get("kbps") or 0.0)
    listeners = int(block.get("listeners") or 0)
    quiet_packets = len(viewer.arrivals)
    result["cycles"].append({
        "cycle": cycle, "close_ms": round(close_ms, 1),
        "quiet_window_packets": quiet_packets,
        "stats": {"sent_packets": sent, "muted_packets": muted,
                  "kbps": round(kbps, 3), "listeners": listeners},
    })
    if quiet_packets != 0:
        fail(f"cycle {cycle}: viewer received {quiet_packets} packets during "
             f"a {SILENCE_WINDOW:.1f} s silent window")
    if sent != 0:
        fail(f"cycle {cycle}: /api/stats.audio.sent_packets={sent} in the "
             f"silent window, expected 0")
    if muted <= 0:
        fail(f"cycle {cycle}: /api/stats.audio.muted_packets={muted} in the "
             f"silent window, expected the gate to count suppressed packets")
    if kbps > 0.001:
        fail(f"cycle {cycle}: /api/stats.audio.kbps={kbps:.3f} in the silent "
             f"window, expected 0")
    if listeners != 1:
        fail(f"cycle {cycle}: listeners={listeners} while the gate was closed, "
             f"expected the subscription to stay open")
    if quiet_packets == 0 and sent == 0 and muted > 0 and kbps <= 0.001 \
            and listeners == 1:
        ok(f"cycle {cycle}: silent window sent 0 packets to the viewer; "
           f"stats sent_packets=0 muted_packets={muted} kbps=0 listeners=1")


async def resume_stretch(viewer: GateViewer, player: list[str], tone: Path,
                         core: Core, api_token: str, cycle: int,
                         result: dict, ok, fail) -> subprocess.Popen | None:
    """Start the tone again and prove the resumed stretch is announced."""
    welcome_format = viewer.welcome.get("audio_format") or {}
    viewer.reset_window(reset_decode=True)
    started_at = time.monotonic()
    play = start_player(player, tone)
    arrival = await viewer.wait_flagged()
    if arrival is None:
        fail(f"cycle {cycle}: no packet with the resume flag within "
             f"{RESUME_TIMEOUT:.0f} s of restarting the tone "
             f"({len(viewer.arrivals)} packets arrived)")
        return play
    first_at, flags, _size = arrival
    latency_ms = (first_at - started_at) * 1000.0
    if latency_ms > 1500.0:
        fail(f"cycle {cycle}: the first flagged packet took "
             f"{latency_ms:.0f} ms after the tone restarted, expected <= 1500 ms")
    else:
        ok(f"cycle {cycle}: the resumed stream arrived {latency_ms:.0f} ms "
           f"after the tone restarted (flags=0x{flags:02x})")

    # Let the resumed stretch run so the flag count and decoded audio mean
    # something beyond the first packet.
    await asyncio.sleep(1.2)
    flagged = flagged_packets(viewer.arrivals)
    if len(flagged) != 1:
        fail(f"cycle {cycle}: {len(flagged)} packets carried the resume flag "
             f"in the resumed stretch, expected exactly the first one")
    markers = viewer.markers
    if len(markers) != 1:
        fail(f"cycle {cycle}: {len(markers)} audio resume markers in the "
             f"resumed stretch, expected 1")
    else:
        marker = markers[0]
        expected_rate = int(welcome_format.get("rate") or 24000)
        expected_channels = int(welcome_format.get("channels") or 1)
        if marker.get("codec") != "opus":
            fail(f"cycle {cycle}: resume marker said codec="
                 f"{marker.get('codec')!r}, expected 'opus'")
        if int(marker.get("rate") or 0) != expected_rate or \
                int(marker.get("channels") or 0) != expected_channels:
            fail(f"cycle {cycle}: resume marker said "
                 f"{marker.get('rate')}/{marker.get('channels')}, expected "
                 f"{expected_rate}/{expected_channels}")
        elif marker["_at"] > first_at:
            fail(f"cycle {cycle}: the resume marker came after the flagged "
                 f"packet ({(marker['_at'] - first_at) * 1000:.0f} ms later)")
    if viewer.packets < 15:
        fail(f"cycle {cycle}: only {viewer.packets} packets in the resumed "
             f"stretch")
    avg = viewer.bytes / max(viewer.packets, 1)
    if avg > 500:
        fail(f"cycle {cycle}: resumed packets average {avg:.0f} B, not Opus")
    if viewer.frames <= 0 or viewer.rms < 50:
        fail(f"cycle {cycle}: resumed audio decoded silent "
             f"(rms {viewer.rms:.0f}, {viewer.frames} samples)")
    if not viewer.markers or viewer.markers[0].get("codec") != "opus" or \
            len(flagged) != 1 or viewer.packets < 15 or viewer.rms < 50:
        return play
    ok(f"cycle {cycle}: one resume marker (codec=opus "
       f"{viewer.markers[0].get('rate')}/{viewer.markers[0].get('channels')}) "
       f"preceded the only flagged packet; {viewer.packets} Opus packets "
       f"@{avg:.0f} B, rms {viewer.rms:.0f}")
    block = audio_stats(core.port, api_token)["audio"]
    sent = int(block.get("sent_packets") or 0)
    listeners = int(block.get("listeners") or 0)
    if sent <= 0 or listeners != 1:
        fail(f"cycle {cycle}: /api/stats.audio after resume reported "
             f"sent_packets={sent} listeners={listeners}")
    else:
        ok(f"cycle {cycle}: /api/stats.audio follows the resumed stream "
           f"(sent_packets={sent}, listeners=1, kbps="
           f"{float(block.get('kbps') or 0.0):.0f})")
    return play


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-gate-"))
    tone = workdir / "tone.wav"
    make_tone(tone, 40.0)
    player = player_command()
    if player is None:
        print("no audio player on this machine; the loopback cannot be fed",
              file=sys.stderr)
        return 2

    core = Core(args.core, workdir)
    play: subprocess.Popen | None = None
    viewer: GateViewer | None = None
    result: dict = {"version": None, "cycles": [], "steps": [], "failures": []}

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    try:
        core.start()
        result["version"] = core.ready.get("version")
        code = core.ready.get("token", "")
        if not code:
            sys.exit("the ready line carried no session token")
        play = start_player(player, tone)
        await asyncio.sleep(0.8)

        viewer = GateViewer("audio-gate", opus=True)
        await viewer.connect(core.session_url(), code)
        viewer.welcome = await viewer.wait_event("welcome")
        if viewer.welcome.get("audio") is not True:
            note = viewer.welcome.get("audio_note") or ""
            print(f"this host has no audio loopback ({note}); nothing to measure",
                  file=sys.stderr)
            return 2
        started = await viewer.start()
        if started.get("codec") != "opus":
            fail(f"viewer started as {started.get('codec')!r}, not opus")

        # Audible baseline: the flag must stay off while the gate is open.
        viewer.reset_window(reset_decode=True)
        await asyncio.sleep(1.5)
        audible = viewer.arrivals
        if len(audible) < 15:
            fail(f"viewer only received {len(audible)} Opus packets in 1.5 s")
        else:
            avg = viewer.bytes / max(viewer.packets, 1)
            ok(f"audible baseline: {len(audible)} Opus packets "
               f"@{avg:.0f} B, rms {viewer.rms:.0f}, no resume flag")
            if avg > 500:
                fail(f"baseline packets average {avg:.0f} B, not Opus")
        if viewer.frames <= 0 or viewer.rms < 50:
            fail(f"baseline audio decoded silent (rms {viewer.rms:.0f})")
        if any(a[1] & RESUME_FLAG for a in audible):
            fail("a baseline packet carried the resume flag while the tone "
                 "had never stopped")
        listeners = await wait_listeners(core.port, code, 1)
        if listeners != 1:
            fail(f"/api/stats reported {listeners} audio listeners, expected 1")

        # Cycle 1: mute -> quiet -> resume.
        await mute_stretch(viewer, core, code, play, 1, result, ok, fail)
        play = await resume_stretch(viewer, player, tone, core, code, 1,
                                    result, ok, fail)

        # Cycle 2 on the same host and viewer: the gate must close again.
        await mute_stretch(viewer, core, code, play, 2, result, ok, fail)
        play = await resume_stretch(viewer, player, tone, core, code, 2,
                                    result, ok, fail)
    except Exception as error:  # noqa: BLE001 - report, then judge below
        fail(f"{type(error).__name__}: {error}")
    finally:
        if viewer is not None:
            await viewer.close()
        if play is not None and play.poll() is None:
            play.terminate()
            try:
                play.wait(timeout=3)
            except subprocess.TimeoutExpired:
                play.kill()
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
            json.dumps(result, indent=2, sort_keys=True) + "\n")
    if result["failures"]:
        print("AUDIO GATE PROBE: FAIL", file=sys.stderr)
        return 1
    if not result["steps"]:
        print("no audio channel on this host (nothing to measure)",
              file=sys.stderr)
        return 2
    print("AUDIO GATE PROBE: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--json", default="", help="write the result here")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier and flag readings on "
                             "synthetic input, no host")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
