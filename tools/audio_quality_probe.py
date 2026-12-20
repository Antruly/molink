#!/usr/bin/env python3
"""Live audio-quality switching acceptance on a real host.

`audio_hub::set_quality` is applied without a restart: a live viewer must be
told the wire format changed, rebuild its decoder, and keep hearing the host
tone at the new rate/channels. Until now that path only had an in-process unit
test (`backend/tests/audio_test.cpp`) which calls `set_quality` on a fake
source; the HTTP route (`POST /api/settings?audio_quality=...`) that a user
actually hits and what an Opus viewer sees on the wire were never measured on
a real host with the real PulseAudio loopback.

The probe starts a core (default `balanced` = 24 kHz mono), plays a 440 Hz tone
into the default output, opens an Opus viewer and a plain PCM viewer on the
same capture, and then walks the quality ladder through the settings API while
the stream is running. Both viewers must follow every switch: a quality change
is a hub-wide format change, not an Opus-only one, and an older PCM viewer that
shares the capture must not be left on the old rate:

  * baseline `balanced`: Opus packets arrive, decode non-silent at 24000/1 and
    carry no resume flag; `/api/stats.audio` agrees (`quality=balanced`,
    `sample_rate=24000`, `channels=1`);
  * switch to `low`: the next audible packet carries the resume flag, an
    `{"type":"audio","action":"resume"}` marker with `codec=opus 16000/1`
    arrives before it, the viewer's rebuilt decoder hears the tone at 16 kHz
    and `/api/stats.audio` + `/api/settings` follow;
  * switch to `high`: same, with `48000/2` and 64 kbps stereo packets;
  * switch back to `balanced`: same again at `24000/1`, proving the encoder is
    rebuilt down as well as up and the state machine is not one-way.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It prints `  transport websocket|webtransport`, read from the
host diagnostic log, and fails when the log recorded no session at all -- a
report that does not say which path it exercised cannot be read as coverage.
`--self-test` checks the carrier and quality-format readings on synthetic
input without a host.

Exit codes: 0 pass, 2 no audio loopback or no player on this machine, 1 any
assertion failed.

Usage:
  python3 tools/audio_quality_probe.py --core backend/build/molink-core
  python3 tools/audio_quality_probe.py --core backend/build/molink-core --json /tmp/quality.json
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
import urllib.parse
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from audio_lifecycle_probe import (  # noqa: E402
    MOLK_HEADER, Viewer, audio_stats, is_audio_packet, make_tone,
)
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

RESUME_FLAG = 0x10
BASELINE_SECONDS = 1.5
SETTLE_SECONDS = 1.2
RESUME_TIMEOUT = 3.0
# The 440 Hz tone is generated as 48 kHz stereo, matching the default output
# device the loopback captures (`source format: 48000 Hz, 2 ch, 16 bit`).
SOURCE_RATE = 48000
SOURCE_CHANNELS = 2


def packet_flags(packet: bytes) -> int:
    return int.from_bytes(packet[6:8], "little")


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
    """The carrier and quality-format readings, on synthetic input (no host)."""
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
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="audio-quality-selftest-") as tmp:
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

    expect(expected_format("low") == (16000, 1),
           "low downmixes the 48 kHz stereo source to 16 kHz mono")
    expect(expected_format("balanced") == (24000, 1),
           "balanced downmixes to 24 kHz mono")
    expect(expected_format("high") == (48000, 2),
           "high keeps 48 kHz stereo")
    expect(expected_pcm_bytes("balanced") == 960
           and expected_pcm_bytes("high") == 3840,
           "one 20 ms PCM packet is 960 B at 24 kHz mono and 3840 B at "
           "48 kHz stereo")
    packet = bytearray(MOLK_HEADER + 2)
    packet[:4] = b"MOLK"
    packet[6:8] = struct.pack("<H", RESUME_FLAG)
    expect(packet_flags(bytes(packet)) == RESUME_FLAG,
           "packet_flags reads the resume flag at bytes 6..8")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


class QualityViewer(Viewer):
    """A Viewer that keeps packet flags, markers and rebuilds its decoder."""

    def __init__(self, name: str, opus: bool) -> None:
        super().__init__(name, opus)
        self.arrivals: list[tuple[float, int, int]] = []
        self.markers: list[dict] = []
        self.decoder_format: tuple[int, int] | None = None
        self.pcm_samples: list[int] = []

    async def _reader(self) -> None:
        assert self.ws is not None
        try:
            async for incoming in self.ws:
                if isinstance(incoming, (bytes, bytearray)):
                    packet = bytes(incoming)
                    if not is_audio_packet(packet):
                        continue
                    payload = packet[MOLK_HEADER:]
                    flags = packet_flags(packet)
                    self.arrivals.append(
                        (time.monotonic(), flags, len(payload)))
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
                            self.decoder_format = (
                                self.decoder.rate, self.decoder.channels)
                        frames, rms = self.decoder.decode(payload)
                        self.frames += frames
                        self.rms = max(self.rms, rms)
                    elif len(payload) >= 2:
                        usable = len(payload) - (len(payload) % 2)
                        self.pcm_samples.extend(
                            struct.unpack(
                                f"<{usable // 2}h", payload[:usable]))
                    continue
                data = json.loads(incoming)
                if data.get("type") == "audio" and \
                        data.get("action") == "resume":
                    self.markers.append({**data, "_at": time.monotonic()})
                    if not self.opus:
                        # Drop any pre-switch samples so the tone analysis
                        # sees only the format the marker announces.
                        self.pcm_samples = []
                    # A viewer rebuilds its player from the marker: the next
                    # packets belong to the announced format, not the welcome.
                    rate = int(data.get("rate") or 0)
                    channels = int(data.get("channels") or 0)
                    if self.opus and rate > 0 and channels > 0 and \
                            (rate, channels) != self.decoder_format:
                        if self.decoder is not None:
                            self.decoder.close()
                        self.decoder = OpusDecoder(rate, channels)
                        self.decoder_format = (rate, channels)
                await self.events.put(data)
        except Exception as error:  # noqa: BLE001 - recorded for the verdict
            await self.events.put({"type": "_closed", "error": str(error)})

    def reset_window(self) -> None:
        self.arrivals = []
        self.markers = []
        self.reset_counters()
        self.frames = 0
        self.rms = 0.0
        self.pcm_samples = []

    def analyze_pcm(self, rate: int, channels: int = 1) -> tuple[float, float]:
        """RMS and zero-crossing frequency of the first channel's PCM."""
        channels = max(1, channels)
        samples = self.pcm_samples[::channels]
        count = len(samples)
        if count < 2:
            return 0.0, 0.0
        sum_squares = 0.0
        crossings = 0
        previous = samples[0]
        for sample in samples:
            sum_squares += sample * sample
            if (previous < 0) != (sample < 0):
                crossings += 1
            previous = sample
        rms = math.sqrt(sum_squares / count)
        hz = crossings * rate / (2.0 * count)
        return rms, hz

    async def wait_flagged(self, timeout: float = RESUME_TIMEOUT
                           ) -> tuple[float, int, int] | None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            for arrival in self.arrivals:
                if arrival[1] & RESUME_FLAG:
                    return arrival
            await asyncio.sleep(0.02)
        return None


def post_settings(port: int, token: str, **params: str) -> dict:
    query = urllib.parse.urlencode(params)
    request = urllib.request.Request(
        f"http://127.0.0.1:{port}/api/settings?{query}",
        data=b"",
        method="POST",
    )
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


def get_settings(port: int, token: str) -> dict:
    request = urllib.request.Request(f"http://127.0.0.1:{port}/api/settings")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


def expected_format(quality: str) -> tuple[int, int]:
    """The hub's downmix rule for the 48 kHz stereo source (audio.cpp)."""
    if quality == "high":
        return SOURCE_RATE, SOURCE_CHANNELS
    wanted = 16000 if quality == "low" else 24000
    ratio = max(1, (SOURCE_RATE + wanted // 2) // wanted)
    return SOURCE_RATE // ratio, 1


def expected_pcm_bytes(quality: str) -> int:
    """One 20 ms 16-bit PCM payload at the profile's output format."""
    rate, channels = expected_format(quality)
    return (rate // 50) * channels * 2


async def change_stretch(viewer: QualityViewer, pcm: QualityViewer,
                         core: Core, api_token: str,
                         quality: str, index: int, result: dict,
                         ok, fail) -> None:
    """Request a live quality switch and verify both viewers follow it."""
    want_rate, want_channels = expected_format(quality)
    want_pcm = expected_pcm_bytes(quality)
    # Open a fresh peek window so the kbps reading covers the new stretch.
    audio_stats(core.port, api_token)
    viewer.reset_window()
    pcm.reset_window()
    started_at = time.monotonic()
    try:
        reply = post_settings(core.port, api_token, audio_quality=quality)
    except Exception as error:  # noqa: BLE001
        fail(f"{quality}: POST /api/settings failed: {error}")
        return
    if reply.get("audio_quality") != quality:
        fail(f"{quality}: POST /api/settings answered "
             f"audio_quality={reply.get('audio_quality')!r}")

    arrival, pcm_arrival = await asyncio.gather(
        viewer.wait_flagged(), pcm.wait_flagged())
    if arrival is None:
        fail(f"{quality}: no Opus packet with the resume flag within "
             f"{RESUME_TIMEOUT:.0f} s of the quality change "
             f"({len(viewer.arrivals)} packets arrived)")
    if pcm_arrival is None:
        fail(f"{quality}: no PCM packet with the resume flag within "
             f"{RESUME_TIMEOUT:.0f} s of the quality change "
             f"({len(pcm.arrivals)} packets arrived)")
    if arrival is None or pcm_arrival is None:
        return
    first_at, flags, _size = arrival
    pcm_first_at = pcm_arrival[0]
    latency_ms = (first_at - started_at) * 1000.0
    pcm_latency_ms = (pcm_first_at - started_at) * 1000.0
    if latency_ms > 1500.0:
        fail(f"{quality}: the first flagged Opus packet took {latency_ms:.0f}"
             f" ms after the switch, expected <= 1500 ms")
    else:
        ok(f"{quality}: switched live; the resume flag arrived {latency_ms:.0f}"
           f" ms after the request (flags=0x{flags:02x})")
    if pcm_latency_ms > 1500.0:
        fail(f"{quality}: the first flagged PCM packet took "
             f"{pcm_latency_ms:.0f} ms after the switch, expected <= 1500 ms")

    # Let the new format run so packet sizes and decoded samples mean something
    # beyond the first packet.
    await asyncio.sleep(SETTLE_SECONDS)
    flagged = [a for a in viewer.arrivals if a[1] & RESUME_FLAG]
    markers = viewer.markers
    packet_count = viewer.packets
    avg = viewer.bytes / max(packet_count, 1)
    record = {
        "quality": quality, "expected_rate": want_rate,
        "expected_channels": want_channels, "latency_ms": round(latency_ms, 1),
        "flagged_packets": len(flagged), "markers": [
            {k: m.get(k) for k in ("codec", "rate", "channels", "quality")}
            for m in markers
        ],
        "packets": packet_count, "avg_bytes": round(avg, 1),
        "frames": viewer.frames, "rms": round(viewer.rms, 1),
    }
    result["changes"].append(record)

    if len(flagged) != 1:
        fail(f"{quality}: {len(flagged)} Opus packets carried the resume flag"
             " in the stretch after the switch, expected exactly the first one")
    if len(markers) != 1:
        fail(f"{quality}: {len(markers)} audio resume markers after the "
             f"switch, expected 1")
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
        elif marker["_at"] > first_at:
            fail(f"{quality}: the resume marker came after the flagged packet "
                 f"({(marker['_at'] - first_at) * 1000:.0f} ms later)")
    if packet_count < 15:
        fail(f"{quality}: only {packet_count} packets in the new stretch")
    if avg > 500:
        fail(f"{quality}: packets average {avg:.0f} B, not Opus")
    packet_frames = want_rate // 50
    if viewer.frames < 0.5 * packet_count * packet_frames:
        fail(f"{quality}: decoded {viewer.frames} frames from {packet_count} "
             f"packets, expected whole {packet_frames}-frame packets at "
             f"{want_rate} Hz")
    if viewer.rms < 50:
        fail(f"{quality}: audio decoded silent after the switch "
             f"(rms {viewer.rms:.0f}, {viewer.frames} frames)")

    # The PCM viewer shares the same capture and must follow the same switch.
    pcm_flagged = [a for a in pcm.arrivals if a[1] & RESUME_FLAG]
    pcm_markers = pcm.markers
    # Packets that arrived between reset_window() and the POST are still the
    # old profile; measure only from the flagged packet onward.
    pcm_post = [a for a in pcm.arrivals if a[0] >= pcm_first_at]
    pcm_packets = len(pcm_post)
    pcm_avg = sum(a[2] for a in pcm_post) / max(pcm_packets, 1)
    pcm_rms, pcm_hz = pcm.analyze_pcm(want_rate, want_channels)
    record["pcm"] = {
        "flagged_packets": len(pcm_flagged), "markers": [
            {k: m.get(k) for k in ("codec", "rate", "channels", "quality")}
            for m in pcm_markers
        ],
        "packets": pcm_packets, "avg_bytes": round(pcm_avg, 1),
        "expected_bytes": want_pcm, "rms": round(pcm_rms, 0),
        "hz": round(pcm_hz, 1), "latency_ms": round(pcm_latency_ms, 1),
    }
    pcm_ok = True
    if len(pcm_flagged) != 1:
        fail(f"{quality}: {len(pcm_flagged)} PCM packets carried the resume "
             "flag in the stretch after the switch, expected exactly the "
             "first one")
        pcm_ok = False
    if len(pcm_markers) != 1:
        fail(f"{quality}: {len(pcm_markers)} PCM resume markers after the "
             f"switch, expected 1")
        pcm_ok = False
    else:
        marker = pcm_markers[0]
        if marker.get("codec") != "pcm":
            fail(f"{quality}: PCM resume marker said "
                 f"codec={marker.get('codec')!r}, expected 'pcm'")
            pcm_ok = False
        if int(marker.get("rate") or 0) != want_rate or \
                int(marker.get("channels") or 0) != want_channels:
            fail(f"{quality}: PCM resume marker said "
                 f"{marker.get('rate')}/{marker.get('channels')}, expected "
                 f"{want_rate}/{want_channels}")
            pcm_ok = False
        elif marker.get("quality") != quality:
            fail(f"{quality}: PCM resume marker said "
                 f"quality={marker.get('quality')!r}, expected {quality!r}")
            pcm_ok = False
        elif marker["_at"] > pcm_first_at:
            fail(f"{quality}: the PCM resume marker came after the flagged "
                 f"packet ({(marker['_at'] - pcm_first_at) * 1000:.0f} ms later)")
            pcm_ok = False
    if pcm_packets < 15:
        fail(f"{quality}: PCM viewer got only {pcm_packets} packets in the "
             "new stretch")
        pcm_ok = False
    tolerance = max(8.0, 0.05 * want_pcm)
    if abs(pcm_avg - want_pcm) > tolerance:
        fail(f"{quality}: PCM packets average {pcm_avg:.0f} B, expected "
             f"{want_pcm} B at {want_rate}/{want_channels}")
        pcm_ok = False
    if pcm_rms < 50:
        fail(f"{quality}: PCM audio is silent after the switch "
             f"(rms {pcm_rms:.0f})")
        pcm_ok = False
    elif not (400.0 <= pcm_hz <= 480.0):
        fail(f"{quality}: PCM audio decodes as {pcm_hz:.0f} Hz, expected the "
             "440 Hz tone at the announced rate")
        pcm_ok = False
    if pcm_ok:
        ok(f"{quality}: the PCM viewer on the same capture also switched "
           f"(one resume marker codec=pcm {want_rate}/{want_channels}, "
           f"quality={quality}; {pcm_packets} packets @{pcm_avg:.0f} B, "
           f"rms {pcm_rms:.0f}, tone {pcm_hz:.0f} Hz)")

    block = audio_stats(core.port, api_token)["audio"]
    stats_rate = int(block.get("sample_rate") or 0)
    stats_channels = int(block.get("channels") or 0)
    stats_kbps = float(block.get("kbps") or 0.0)
    stats_quality = block.get("quality")
    listeners = int(block.get("listeners") or 0)
    record["stats"] = {
        "quality": stats_quality, "sample_rate": stats_rate,
        "channels": stats_channels, "kbps": round(stats_kbps, 1),
        "listeners": listeners,
    }
    record["settings_quality"] = get_settings(
        core.port, api_token).get("audio_quality")
    if stats_quality != quality or stats_rate != want_rate or \
            stats_channels != want_channels or listeners != 2:
        fail(f"{quality}: /api/stats.audio reported quality="
             f"{stats_quality!r} {stats_rate} Hz {stats_channels} ch "
             f"listeners={listeners}, expected {quality!r} {want_rate} Hz "
             f"{want_channels} ch listeners=2")
    if stats_kbps <= 5.0:
        fail(f"{quality}: /api/stats.audio.kbps={stats_kbps:.1f} after the "
             f"switch, expected the new stream to carry bits")
    if record["settings_quality"] != quality:
        fail(f"{quality}: /api/settings reports audio_quality="
             f"{record['settings_quality']!r}")

    if len(flagged) == 1 and len(markers) == 1 and \
            markers[0].get("codec") == "opus" and \
            int(markers[0].get("rate") or 0) == want_rate and \
            int(markers[0].get("channels") or 0) == want_channels and \
            packet_count >= 15 and avg <= 500 and viewer.rms >= 50:
        ok(f"{quality}: one resume marker (codec=opus {want_rate}/"
           f"{want_channels}, quality={quality}) preceded the only flagged "
           f"packet; {packet_count} Opus packets @{avg:.0f} B, "
           f"rms {viewer.rms:.0f}")
    if stats_quality == quality and stats_rate == want_rate and \
            stats_channels == want_channels and listeners == 2 and \
            stats_kbps > 5.0:
        ok(f"{quality}: /api/stats.audio and /api/settings follow the switch "
           f"(quality={quality}, {stats_rate} Hz, {stats_channels} ch, "
           f"kbps={stats_kbps:.0f}, listeners=2)")


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-quality-"))
    tone = workdir / "tone.wav"
    make_tone(tone, 40.0)
    player = player_command()
    if player is None:
        print("no audio player on this machine; the loopback cannot be fed",
              file=sys.stderr)
        return 2

    core = Core(args.core, workdir)
    play: subprocess.Popen | None = None
    viewer: QualityViewer | None = None
    pcm: QualityViewer | None = None
    result: dict = {"version": None, "changes": [], "steps": [],
                    "failures": []}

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
        play = subprocess.Popen(
            [*player, str(tone)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        await asyncio.sleep(0.8)

        viewer = QualityViewer("audio-quality", opus=True)
        await viewer.connect(core.session_url(), code)
        viewer.welcome = await viewer.wait_event("welcome")
        if viewer.welcome.get("audio") is not True:
            note = viewer.welcome.get("audio_note") or ""
            print(f"this host has no audio loopback ({note}); nothing to "
                  "measure", file=sys.stderr)
            return 2
        welcome_quality = viewer.welcome.get("audio_quality")
        if welcome_quality != "balanced":
            fail(f"welcome audio_quality said {welcome_quality!r}, "
                 "expected 'balanced' at the default profile")
        else:
            ok("the welcome names the audio quality profile (balanced)")
        started = await viewer.start()
        if started.get("codec") != "opus":
            fail(f"viewer started as {started.get('codec')!r}, not opus")

        # A second viewer that does not decode Opus shares the same capture:
        # the switch must rebuild both wire formats, not only the Opus one.
        pcm = QualityViewer("audio-quality-pcm", opus=False)
        await pcm.connect(core.session_url(), code)
        pcm.welcome = await pcm.wait_event("welcome")
        base_rate, base_channels = expected_format("balanced")
        if pcm.welcome.get("audio_quality") != "balanced":
            fail(f"PCM welcome audio_quality said "
                 f"{pcm.welcome.get('audio_quality')!r}, expected 'balanced'")
        pcm_format = pcm.welcome.get("audio_format") or {}
        if pcm_format.get("codec") != "pcm" or \
                int(pcm_format.get("rate") or 0) != base_rate or \
                int(pcm_format.get("channels") or 0) != base_channels:
            fail(f"PCM welcome audio_format said codec="
                 f"{pcm_format.get('codec')!r} "
                 f"{pcm_format.get('rate')}/{pcm_format.get('channels')}, "
                 f"expected pcm {base_rate}/{base_channels}")
        else:
            ok("the PCM viewer is welcomed with codec=pcm 24000/1 and "
               "quality=balanced")
        pcm_started = await pcm.start()
        if pcm_started.get("codec") != "pcm":
            fail(f"PCM viewer started as {pcm_started.get('codec')!r}, not pcm")

        # Baseline: balanced = 24 kHz mono, gate open, no resume flag.
        viewer.reset_window()
        pcm.reset_window()
        await asyncio.sleep(BASELINE_SECONDS)
        baseline = viewer.arrivals
        pcm_baseline = pcm.arrivals
        block = audio_stats(core.port, code)["audio"]
        if len(baseline) < 15:
            fail(f"viewer only received {len(baseline)} Opus packets in "
                 f"{BASELINE_SECONDS:.1f} s")
        else:
            avg = viewer.bytes / max(viewer.packets, 1)
            ok(f"audible baseline: {len(baseline)} Opus packets @{avg:.0f} B, "
               f"rms {viewer.rms:.0f}, no resume flag")
            if avg > 500:
                fail(f"baseline packets average {avg:.0f} B, not Opus")
        if viewer.frames <= 0 or viewer.rms < 50:
            fail(f"baseline audio decoded silent (rms {viewer.rms:.0f})")
        if any(a[1] & RESUME_FLAG for a in baseline):
            fail("a baseline packet carried the resume flag while the quality "
                 "had not changed")
        if any(m.get("action") == "resume" for m in viewer.markers):
            fail("a baseline audio resume marker arrived before any change")
        pcm_avg = pcm.bytes / max(pcm.packets, 1)
        pcm_rms, pcm_hz = pcm.analyze_pcm(base_rate, base_channels)
        want_pcm = expected_pcm_bytes("balanced")
        if len(pcm_baseline) < 15:
            fail(f"PCM viewer only received {len(pcm_baseline)} packets in "
                 f"{BASELINE_SECONDS:.1f} s")
        else:
            ok(f"PCM baseline: {len(pcm_baseline)} packets @{pcm_avg:.0f} B, "
               f"rms {pcm_rms:.0f}, tone {pcm_hz:.0f} Hz, no resume flag")
        if abs(pcm_avg - want_pcm) > 8.0:
            fail(f"PCM baseline packets average {pcm_avg:.0f} B, expected "
                 f"{want_pcm} B")
        if pcm_rms < 50:
            fail(f"PCM baseline audio is silent (rms {pcm_rms:.0f})")
        elif not (400.0 <= pcm_hz <= 480.0):
            fail(f"PCM baseline decodes as {pcm_hz:.0f} Hz, expected 440 Hz")
        if any(a[1] & RESUME_FLAG for a in pcm_baseline):
            fail("a baseline PCM packet carried the resume flag")
        if any(m.get("action") == "resume" for m in pcm.markers):
            fail("a baseline PCM resume marker arrived before any change")
        if int(block.get("sample_rate") or 0) != base_rate or \
                int(block.get("channels") or 0) != base_channels or \
                block.get("quality") != "balanced":
            fail(f"/api/stats.audio baseline reported {block.get('quality')!r} "
                 f"{block.get('sample_rate')}/{block.get('channels')}, "
                 f"expected balanced {base_rate}/{base_channels}")
        if int(block.get("listeners") or 0) != 2:
            fail(f"/api/stats.audio baseline reported "
                 f"{block.get('listeners')} listeners, expected 2")
        else:
            ok("stats reports both listeners sharing one capture (2)")
        result["baseline"] = {
            "packets": len(baseline),
            "rms": round(viewer.rms, 1),
            "pcm": {
                "packets": len(pcm_baseline),
                "avg_bytes": round(pcm_avg, 1),
                "rms": round(pcm_rms, 0),
                "hz": round(pcm_hz, 1),
            },
            "stats": {
                "quality": block.get("quality"),
                "sample_rate": block.get("sample_rate"),
                "channels": block.get("channels"),
                "listeners": block.get("listeners"),
            },
        }

        # balanced -> low -> high -> balanced, all on the same live sessions.
        for index, quality in enumerate(("low", "high", "balanced"), start=1):
            await change_stretch(viewer, pcm, core, code, quality, index,
                                 result, ok, fail)
            if result["failures"]:
                break
    except Exception as error:  # noqa: BLE001 - report, then judge below
        fail(f"{type(error).__name__}: {error}")
    finally:
        if viewer is not None:
            await viewer.close()
        if pcm is not None:
            await pcm.close()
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
        print("AUDIO QUALITY PROBE: FAIL", file=sys.stderr)
        return 1
    if not result["steps"]:
        print("no audio channel on this host (nothing to measure)",
              file=sys.stderr)
        return 2
    print("AUDIO QUALITY PROBE: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--json", default="", help="write the result here")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier and format readings on "
                             "synthetic input, no host")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
