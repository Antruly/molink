#!/usr/bin/env python3
"""End-to-end proof that a live audio quality switch reaches a QUIC viewer.

Native shells connect over the direct QUIC listener, not the WebSocket page
session. `docs/linux-audio.md` §11–§17 measured the quality ladder
(`balanced -> low -> high -> balanced`) on WebSocket viewers only; the only
audio coverage on QUIC was the baseline Opus stream (§8). Whether
`audio_hub::set_quality` also rebuilds the format for a session that carries
audio as MOLK packets on the QUIC stream, puts the resume flag (`0x10`) on the
first new packet and reports the new profile in `{"type":"audio",
"action":"resume"}` was an assumption.

The probe:

  * starts a TLS-enabled core (a build without OpenSSL has no QUIC; it exits
    77 / SKIP like `tools/quic_probe.py`), synthetic frames, real audio
    loopback, independent config directory and port;
  * plays a 440 Hz tone into the default output so the loopback has sound;
  * connects one viewer over QUIC with `audio.opus=true` and takes the `0x13`
    packets off the QUIC stream, keeping each packet's header flags;
  * checks the baseline stretch (24 kHz mono, no resume flag, no marker) and
    then walks `low -> high -> balanced` through
    `POST /api/settings?audio_quality=...`; every step must see exactly one
    `audio resume` marker (codec=opus, new rate/channels/quality) parsed
    before the single flagged packet, a decoder rebuilt at the announced rate
    still decoding the tone (rms >= 50), Opus-sized packets, and
    `/api/stats.audio` + `/api/settings` agreeing with the new profile;
  * requires the host console to log the session as `session transport=quic`.

The probe prints `  transport quic`, read from the host log of this run, and
records it as `transport_carrier` in `--json`; a log without any
`session transport=` line, or one that names another carrier (a WebSocket
fallback, a relayed session), fails instead of passing on the packets alone.
`--self-test` checks the carrier, quality-format and tone readings on
synthetic input without a host or QUIC dependency.

Usage:
  python3 tools/audio_quality_quic_probe.py --core build-quic/molink-core
  python3 tools/audio_quality_quic_probe.py --core build-quic/molink-core --json /tmp/q.json
  python3 tools/audio_quality_quic_probe.py --self-test

Requires PipeWire tools (`pw-play`), libopus and `aioquic`. Exits 2 when the
host has no audio loopback, 77 when the build has no QUIC, 1 when a step
failed, 0 when every step passed.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from audio_lifecycle_probe import audio_stats, make_tone  # noqa: E402
from audio_opus_probe import OpusDecoder, player_command  # noqa: E402
from audio_quic_probe import (  # noqa: E402
    session_carrier, transport_problem,
)
from audio_quality_probe import (  # noqa: E402
    RESUME_FLAG, expected_format, get_settings, post_settings,
)
import quic_probe  # noqa: E402
from quic_probe import (  # noqa: E402
    Host, ProbeSkip, QuicSession, http_json, run_quic_session,
)

PACKET_AUDIO = 0x13
TONE_HZ = 440.0
BASELINE_SECONDS = 1.5
SETTLE_SECONDS = 1.2
RESUME_TIMEOUT = 3.0
# balanced -> low -> high -> balanced, all on the same live QUIC session.
LADDER = ("low", "high", "balanced")


class AudioQuicSession(QuicSession):
    """A QUIC viewer that records audio arrivals with their packet flags."""

    def __init__(self, protocol, stream_id: int) -> None:
        super().__init__(protocol, stream_id)
        self.welcome: dict = {}
        self.arrivals: list[dict] = []
        self.window_packets = 0
        self.window_bytes = 0
        self.decoder: OpusDecoder | None = None
        self.decoder_format: tuple[int, int] | None = None

    def reset_window(self) -> None:
        self.arrivals = []
        self.window_packets = 0
        self.window_bytes = 0

    def markers(self) -> list[dict]:
        return [m for m in self.messages
                if m.get("type") == "audio" and m.get("action") == "resume"]

    def _welcome_format(self) -> tuple[int, int] | None:
        fmt = self.welcome.get("audio_format") or {}
        if fmt.get("codec") != "opus":
            return None
        rate = int(fmt.get("rate") or fmt.get("sample_rate") or 0)
        channels = int(fmt.get("channels") or 0)
        return (rate, channels) if rate > 0 and channels > 0 else None

    def _sync_decoder(self) -> None:
        """Rebuild the Opus decoder from the newest resume marker's format."""
        fmt = self._welcome_format()
        markers = self.markers()
        if markers:
            last = markers[-1]
            rate = int(last.get("rate") or 0)
            channels = int(last.get("channels") or 0)
            if rate > 0 and channels > 0:
                fmt = (rate, channels)
        if fmt is None or (fmt == self.decoder_format and self.decoder):
            return
        if self.decoder is not None:
            self.decoder.close()
        self.decoder = OpusDecoder(fmt[0], fmt[1])
        self.decoder_format = fmt

    async def collect(self, seconds: float, stop_on_flag: bool = False) -> None:
        """Take audio packets off the stream for up to `seconds`."""
        end = time.monotonic() + seconds
        while True:
            if stop_on_flag and any(a["flags"] & RESUME_FLAG
                                    for a in self.arrivals):
                return
            remaining = end - time.monotonic()
            if remaining <= 0:
                return
            try:
                kind, item = await asyncio.wait_for(self._pending.get(),
                                                    remaining)
            except asyncio.TimeoutError:
                return
            if kind != "binary":
                continue
            ptype, payload, flags = item
            if ptype != PACKET_AUDIO:
                continue
            self._sync_decoder()
            at = time.monotonic()
            frames, rms = 0, 0.0
            if self.decoder is not None:
                frames, rms = self.decoder.decode(payload)
            self.arrivals.append({
                "at": at, "flags": flags, "size": len(payload),
                "seen": len(self.messages), "frames": frames, "rms": rms,
            })
            self.window_packets += 1
            self.window_bytes += len(payload)

    def close(self) -> None:
        if self.decoder is not None:
            self.decoder.close()
            self.decoder = None


async def change_stretch(session: AudioQuicSession, host: Host,
                         api_token: str, quality: str, index: int,
                         result: dict, ok, fail) -> None:
    """Request a live quality switch and verify the QUIC viewer follows it."""
    want_rate, want_channels = expected_format(quality)
    # Open a fresh kbps window so the reading covers the new stretch.
    audio_stats(host.port, api_token)
    markers_before = len(session.markers())
    session.reset_window()
    started_at = time.monotonic()
    try:
        reply = await asyncio.to_thread(post_settings, host.port, api_token,
                                        audio_quality=quality)
    except Exception as error:  # noqa: BLE001
        fail(f"{quality}: POST /api/settings failed: {error}")
        return
    if reply.get("audio_quality") != quality:
        fail(f"{quality}: POST /api/settings answered "
             f"audio_quality={reply.get('audio_quality')!r}")

    await session.collect(RESUME_TIMEOUT, stop_on_flag=True)
    flagged = [a for a in session.arrivals if a["flags"] & RESUME_FLAG]
    if not flagged:
        fail(f"{quality}: no QUIC audio packet carried the resume flag "
             f"within {RESUME_TIMEOUT:.0f} s of the quality change "
             f"({session.window_packets} packets arrived)")
        return
    first = flagged[0]
    latency_ms = (first["at"] - started_at) * 1000.0
    if latency_ms > 1500.0:
        fail(f"{quality}: the first flagged packet took {latency_ms:.0f} ms "
             "after the switch, expected <= 1500 ms")
    else:
        ok(f"{quality}: switched live; the resume flag arrived "
           f"{latency_ms:.0f} ms after the request "
           f"(flags=0x{first['flags']:02x})")

    # Let the new format run so packet sizes and decoded samples mean
    # something beyond the first packet.
    await session.collect(SETTLE_SECONDS)
    flagged = [a for a in session.arrivals if a["flags"] & RESUME_FLAG]
    markers = session.markers()[markers_before:]
    post = [a for a in session.arrivals if a["at"] >= first["at"]]
    packet_count = len(post)
    avg = sum(a["size"] for a in post) / max(packet_count, 1)
    frames = sum(a["frames"] for a in post)
    rms = max((a["rms"] for a in post), default=0.0)
    marker_rank = None
    if len(markers) == 1 and markers[0] in session.messages:
        marker_rank = session.messages.index(markers[0])
    record = {
        "quality": quality, "expected_rate": want_rate,
        "expected_channels": want_channels,
        "latency_ms": round(latency_ms, 1),
        "flagged_packets": len(flagged),
        "markers": [
            {k: m.get(k) for k in ("codec", "rate", "channels", "quality")}
            for m in markers
        ],
        "marker_rank": marker_rank, "messages_before_flagged": first["seen"],
        "packets": packet_count, "avg_bytes": round(avg, 1),
        "frames": frames, "rms": round(rms, 1),
    }
    result["changes"].append(record)

    if len(flagged) != 1:
        fail(f"{quality}: {len(flagged)} QUIC audio packets carried the "
             "resume flag in the stretch after the switch, expected exactly "
             "the first one")
    if len(markers) != 1:
        fail(f"{quality}: {len(markers)} audio resume markers after the "
             "switch, expected 1")
    else:
        marker = markers[0]
        if marker.get("codec") != "opus":
            fail(f"{quality}: resume marker said "
                 f"codec={marker.get('codec')!r}, expected 'opus'")
        if int(marker.get("rate") or 0) != want_rate or \
                int(marker.get("channels") or 0) != want_channels:
            fail(f"{quality}: resume marker said "
                 f"{marker.get('rate')}/{marker.get('channels')}, expected "
                 f"{want_rate}/{want_channels}")
        elif marker.get("quality") != quality:
            fail(f"{quality}: resume marker said "
                 f"quality={marker.get('quality')!r}, expected {quality!r}")
        elif marker_rank is None or marker_rank >= first["seen"]:
            fail(f"{quality}: the resume marker was not parsed before the "
                 f"flagged packet (marker rank {marker_rank}, "
                 f"{first['seen']} messages seen at the packet)")
    if packet_count < 15:
        fail(f"{quality}: only {packet_count} packets in the new stretch")
    if avg > 500:
        fail(f"{quality}: packets average {avg:.0f} B, not Opus")
    packet_frames = want_rate // 50
    if frames < 0.5 * packet_count * packet_frames:
        fail(f"{quality}: decoded {frames} frames from {packet_count} "
             f"packets, expected whole {packet_frames}-frame packets at "
             f"{want_rate} Hz (the decoder was not rebuilt from the marker)")
    if rms < 50:
        fail(f"{quality}: audio decoded silent after the switch "
             f"(rms {rms:.0f}, {frames} frames)")
    if len(flagged) == 1 and len(markers) == 1 and \
            markers[0].get("codec") == "opus" and \
            int(markers[0].get("rate") or 0) == want_rate and \
            int(markers[0].get("channels") or 0) == want_channels and \
            markers[0].get("quality") == quality and \
            packet_count >= 15 and avg <= 500 and rms >= 50:
        ok(f"{quality}: one resume marker (codec=opus {want_rate}/"
           f"{want_channels}, quality={quality}) preceded the only flagged "
           f"packet on the QUIC stream; {packet_count} Opus packets @"
           f"{avg:.0f} B, {frames} decoded samples, rms {rms:.0f}")

    block = (await asyncio.to_thread(audio_stats, host.port,
                                     api_token))["audio"]
    stats_rate = int(block.get("sample_rate") or 0)
    stats_channels = int(block.get("channels") or 0)
    stats_kbps = float(block.get("kbps") or 0.0)
    stats_quality = block.get("quality")
    listeners = int(block.get("listeners") or 0)
    settings_quality = (await asyncio.to_thread(
        get_settings, host.port, api_token)).get("audio_quality")
    record["stats"] = {
        "quality": stats_quality, "sample_rate": stats_rate,
        "channels": stats_channels, "kbps": round(stats_kbps, 1),
        "listeners": listeners,
    }
    record["settings_quality"] = settings_quality
    if stats_quality != quality or stats_rate != want_rate or \
            stats_channels != want_channels or listeners != 1:
        fail(f"{quality}: /api/stats.audio reported quality="
             f"{stats_quality!r} {stats_rate} Hz {stats_channels} ch "
             f"listeners={listeners}, expected {quality!r} {want_rate} Hz "
             f"{want_channels} ch listeners=1")
    if stats_kbps <= 5.0:
        fail(f"{quality}: /api/stats.audio.kbps={stats_kbps:.1f} after the "
             "switch, expected the new stream to carry bits")
    if settings_quality != quality:
        fail(f"{quality}: /api/settings reports audio_quality="
             f"{settings_quality!r}")
    if stats_quality == quality and stats_rate == want_rate and \
            stats_channels == want_channels and listeners == 1 and \
            stats_kbps > 5.0:
        ok(f"{quality}: /api/stats.audio and /api/settings follow the switch "
           f"(quality={quality}, {stats_rate} Hz, {stats_channels} ch, "
           f"kbps={stats_kbps:.0f}, listeners=1)")


def self_test() -> int:
    """The carrier, quality ladder and tone readings on synthetic input."""
    failures = 0

    def expect(condition: bool, name: str) -> None:
        nonlocal failures
        if condition:
            print(f"  ok: {name}")
        else:
            failures += 1
            print(f"SELF-TEST FAILED: {name}")

    direct = ["2026-12-20T08:00:00.000+08:00 INFO session transport=quic "
              "path=direct protocol=quic"]
    expect(session_carrier(direct) == "quic", "a direct QUIC line reads back")
    expect(transport_problem("quic") is None, "quic is accepted")
    expect(session_carrier([
        "INFO noise line mentioning transport=quic but not a session",
        *direct,
    ]) == "quic", "only `session transport=` lines are read")
    expect(session_carrier([
        "INFO session transport=quic-relay path=relay protocol=quic",
    ]) == "quic-relay", "a relayed label is kept verbatim")
    expect(transport_problem("quic-relay") is not None,
           "a relayed session is not a direct QUIC run")
    expect(session_carrier([
        "INFO session transport=websocket path=direct protocol=websocket",
    ]) == "websocket", "a WebSocket fallback line reads as websocket")
    expect(transport_problem("websocket") is not None,
           "a WebSocket fallback is refused")
    expect(session_carrier([]) is None, "an empty log has no carrier")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")

    expect(expected_format("low") == (16000, 1),
           "low is 16 kHz mono")
    expect(expected_format("balanced") == (24000, 1),
           "balanced is 24 kHz mono")
    expect(expected_format("high") == (48000, 2),
           "high is 48 kHz stereo")
    expect(LADDER == ("low", "high", "balanced")
           and LADDER[-1] == "balanced",
           "the ladder walks low -> high and returns to balanced")
    expect(RESUME_FLAG == 0x10, "the resume flag is 0x10")

    with tempfile.TemporaryDirectory(prefix="audio-quality-quic-selftest-") as tmp:
        tone = Path(tmp) / "tone.wav"
        make_tone(tone, 0.06)
        data = tone.read_bytes()
        expect(data[:4] == b"RIFF" and data[8:12] == b"WAVE",
               "make_tone writes a RIFF/WAVE file")
        expect(tone.stat().st_size > 44,
               "the tone carries samples past the header")

    expect(quic_probe.entry_script() == os.path.abspath(__file__),
           "bootstrap re-execs this probe, not quic_probe.py")
    expect(quic_probe.entry_script("-c") ==
           os.path.abspath(quic_probe.__file__),
           "a non-script argv0 falls back to quic_probe.py")
    expect(quic_probe.entry_script("/no/such/probe.py") ==
           os.path.abspath(quic_probe.__file__),
           "a missing script path falls back to quic_probe.py")
    with tempfile.TemporaryDirectory(prefix="probe-entry-selftest-") as tmp:
        other = Path(tmp) / "other_probe.py"
        other.write_text("# entry\n")
        expect(quic_probe.entry_script(str(other)) == str(other),
               "another probe script resolves to itself")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} "
          f"({failures} failed)")
    return 0 if failures == 0 else 1


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-quality-quic-"))
    host = Host(args.core, str(workdir))
    result: dict = {"version": None, "welcome": {}, "baseline": {},
                    "changes": [], "steps": [], "failures": [],
                    "transport_lines": [], "transport_carrier": "unknown"}
    core_log: list[str] = []
    play: subprocess.Popen | None = None
    session: AudioQuicSession | None = None
    api_token = ""

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    async def body(active: QuicSession, welcome: dict) -> None:
        nonlocal session
        assert isinstance(active, AudioQuicSession)
        session = active
        session.welcome = welcome
        result["welcome"] = {
            "audio": welcome.get("audio"),
            "audio_quality": welcome.get("audio_quality"),
            "audio_format": welcome.get("audio_format"),
            "version": welcome.get("version"),
        }
        result["version"] = welcome.get("version")
        if welcome.get("audio") is not True:
            fail("welcome does not advertise audio to a QUIC viewer")
            return
        welcome_quality = welcome.get("audio_quality")
        if welcome_quality != "balanced":
            fail(f"welcome audio_quality said {welcome_quality!r}, "
                 "expected 'balanced' at the default profile")
        else:
            ok("the welcome names the audio quality profile (balanced)")
        fmt = welcome.get("audio_format") or {}
        base_rate, base_channels = expected_format("balanced")
        if fmt.get("codec") != "opus" or \
                int(fmt.get("rate") or 0) != base_rate or \
                int(fmt.get("channels") or 0) != base_channels:
            fail(f"welcome audio_format said codec={fmt.get('codec')!r} "
                 f"{fmt.get('rate')}/{fmt.get('channels')}, expected opus "
                 f"{base_rate}/{base_channels}")
        session.send_json({"type": "audio", "action": "start"})
        started = await session.recv_json(
            "audio", timeout=10.0,
            where=lambda message: message.get("action") == "started")
        result["started"] = started
        if started.get("codec") != "opus":
            fail(f"audio started as {started.get('codec')!r}, not opus")
        else:
            ok(f"audio started over QUIC as opus "
               f"(rate={started.get('rate')} channels={started.get('channels')})")

        # Baseline: balanced = 24 kHz mono, gate open, no resume flag.
        session.reset_window()
        await session.collect(BASELINE_SECONDS)
        baseline = list(session.arrivals)
        packets = len(baseline)
        avg = session.window_bytes / max(session.window_packets, 1)
        frames = sum(a["frames"] for a in baseline)
        rms = max((a["rms"] for a in baseline), default=0.0)
        block = (await asyncio.to_thread(audio_stats, host.port,
                                         api_token))["audio"]
        result["baseline"] = {
            "packets": packets, "avg_bytes": round(avg, 1),
            "frames": frames, "rms": round(rms, 1),
            "stats": {
                "quality": block.get("quality"),
                "sample_rate": block.get("sample_rate"),
                "channels": block.get("channels"),
                "listeners": block.get("listeners"),
                "kbps": block.get("kbps"),
            },
        }
        if packets < 15:
            fail(f"only {packets} audio packets off the QUIC stream in "
                 f"{BASELINE_SECONDS:.1f} s")
        else:
            ok(f"baseline: {packets} QUIC audio packets @{avg:.0f} B, "
               f"{frames} decoded samples, rms {rms:.0f}, no resume flag")
        if avg > 500:
            fail(f"baseline packets average {avg:.0f} B, not Opus")
        if frames <= 0 or rms < 50:
            fail(f"baseline audio decoded silent (rms {rms:.0f})")
        if any(a["flags"] & RESUME_FLAG for a in baseline):
            fail("a baseline packet carried the resume flag while the "
                 "quality had not changed")
        if session.markers():
            fail("a baseline audio resume marker arrived before any change")
        if int(block.get("sample_rate") or 0) != base_rate or \
                int(block.get("channels") or 0) != base_channels or \
                block.get("quality") != "balanced":
            fail(f"/api/stats.audio baseline reported "
                 f"{block.get('quality')!r} {block.get('sample_rate')}/"
                 f"{block.get('channels')}, expected balanced "
                 f"{base_rate}/{base_channels}")
        if int(block.get("listeners") or 0) != 1:
            fail(f"/api/stats.audio baseline reported "
                 f"{block.get('listeners')} listeners, expected 1")
        else:
            ok("stats reports the QUIC listener (1)")

        for index, quality in enumerate(LADDER, start=1):
            await change_stretch(session, host, api_token, quality, index,
                                 result, ok, fail)
            if result["failures"]:
                break

    try:
        host.start()
        print("probe: waiting for the host to advertise QUIC", flush=True)
        device = host.wait_ready(args.timeout)
        health = http_json(host.port, "/healthz")
        audio_backend = ((health.get("services") or {}).get("audio")
                         or health.get("audio"))
        print(f"host audio backend: {audio_backend}", flush=True)
        if not audio_backend or audio_backend == "none":
            note = (health.get("services") or {}).get("audio_note") or ""
            print(f"this host has no audio loopback ({note}); nothing to "
                  "measure", file=sys.stderr)
            return 2
        token = device["code"]["value"]
        api_token = device.get("token", "")
        player = player_command()
        if player is None:
            print("no audio player on this machine; the loopback cannot be "
                  "fed", file=sys.stderr)
            return 2
        tone = workdir / "tone.wav"
        make_tone(tone, 30.0)
        play = subprocess.Popen(
            [*player, str(tone)], stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)
        # Let the sink pick up the tone so the silence gate has opened before
        # the viewer subscribes.
        await asyncio.sleep(0.8)
        hello = {
            "type": "hello",
            "token": token,
            "name": "audio-quality-quic-probe",
            "intent": "desktop",
            "capabilities": {
                "channels": ["video", "audio"],
                "audio": {"opus": True},
            },
            "audio_opus": True,
        }
        await run_quic_session(host.quic_port, hello, body, host.quic_host,
                               session_class=AudioQuicSession)
    except ProbeSkip as skip:
        print(f"audio quality quic probe: SKIP ({skip})", flush=True)
        return 77
    except Exception as error:  # noqa: BLE001 - report, then judge below
        fail(f"{type(error).__name__}: {error}")
    finally:
        if session is not None:
            session.close()
        if play is not None and play.poll() is None:
            play.terminate()
            try:
                play.wait(timeout=3)
            except subprocess.TimeoutExpired:
                play.kill()
        core_log = host.log_text().splitlines()
        host.stop()

    result["transport_lines"] = [
        line for line in core_log if "session transport=" in line]
    carrier = session_carrier(result["transport_lines"])
    print(f"  transport {carrier or 'unknown'}", flush=True)
    result["transport_carrier"] = carrier or "unknown"
    problem = transport_problem(carrier)
    if problem is not None:
        fail(f"{problem} (saw: {result['transport_lines'][:3]})")
    else:
        ok("the host console logs the session as transport=quic")

    if args.json:
        Path(args.json).write_text(
            json.dumps(result, indent=2, sort_keys=True) + "\n")
    if result["failures"]:
        print("AUDIO QUALITY QUIC PROBE: FAIL", file=sys.stderr)
        return 1
    if not result["steps"]:
        print("no audio channel on this host (nothing to measure)",
              file=sys.stderr)
        return 2
    print("AUDIO QUALITY QUIC PROBE: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core",
                        help="path to a TLS-enabled molink-core (with QUIC)")
    parser.add_argument("--timeout", type=float, default=30.0)
    parser.add_argument("--json", default="", help="write the result here")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier, quality-format and tone "
                             "readings on synthetic input, no host or QUIC "
                             "needed")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not os.environ.get("MOLINK_PROBE_BOOTSTRAPPED"):
        quic_probe.ensure_dependencies("", allow=True)
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
