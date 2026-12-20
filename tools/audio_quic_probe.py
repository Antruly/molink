#!/usr/bin/env python3
"""End-to-end proof that the audio channel rides the direct QUIC session.

`docs/linux-audio.md` and `tools/audio_opus_probe.py` measured the audio channel
on a WebSocket session, and `tools/audio_page_probe.py` followed it into the
browser. The native shells connect over the direct QUIC listener instead, and
there the audio packets share one stream with video, files and terminal; the
only audio checks on that carrier were in-process unit tests of the datagram
and data-channel framing. Nothing drove a real host over QUIC with audio
subscribed, so "welcome advertises audio and packets arrive on the QUIC
stream" was an assumption.

The probe:

  * starts a TLS-enabled core (a build without OpenSSL has no QUIC; it exits
    77 / SKIP like `tools/quic_probe.py`), synthetic frames, real audio
    loopback, independent config directory;
  * plays a 440 Hz tone into the default output so the loopback has sound;
  * connects over the QUIC session listener, hello `intent=desktop` with the
    `audio` channel and `audio.opus=true`;
  * sends `{"type":"audio","action":"start"}`, takes the `0x13` packets off the
    stream for a few seconds, decodes them with libopus and requires non-silent
    output;
  * requires the host console to log the session as `transport=quic` and
    `/api/stats` (read while the session is still open) to count at least the
    packets and bytes the viewer received — the stats panel would otherwise
    show an audio channel that never carried sound.

The probe prints `  transport quic`, read from the host log of this run, and
records it as `transport_carrier` in `--json`; a log without any
`session transport=` line, or one that names another carrier (a WebSocket
fallback, a relayed session), fails instead of passing on the packets alone.
`--self-test` checks the carrier and tone readings on synthetic input without
a host or QUIC dependency.

Usage:
  python3 tools/audio_quic_probe.py --core build-quic/molink-core
  python3 tools/audio_quic_probe.py --core build-quic/molink-core --seconds 4
  python3 tools/audio_quic_probe.py --self-test

Requires PipeWire tools (`pw-play`), libopus (the host encodes with it) and
`aioquic`. Exits 2 when the host has no audio loopback, 77 when the build has
no QUIC, 1 when the audio did not arrive or did not decode to sound.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from audio_opus_probe import OpusDecoder, player_command  # noqa: E402
import quic_probe  # noqa: E402
from quic_probe import Host, ProbeSkip, run_quic_session  # noqa: E402

PACKET_AUDIO = 0x13
MOLK_HEADER = 32
TONE_HZ = 440.0


def make_tone(path: Path, seconds: float) -> None:
    """A 440 Hz stereo 48 kHz wav long enough for the whole capture."""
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
    """`/api/stats` sits behind the bearer session token, loopback or not."""
    request = urllib.request.Request(f"http://127.0.0.1:{port}/api/stats")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


def pcm_rms(payload: bytes) -> float:
    count = len(payload) // 2
    if count == 0:
        return 0.0
    samples = struct.unpack_from(f"<{count}h", payload, 0)
    power = sum(float(value) * float(value) for value in samples) / count
    return math.sqrt(power)


def session_carrier(lines: list[str]) -> str | None:
    """The transport label of the first `session transport=` line, if any."""
    for line in lines:
        if "session transport=" not in line:
            continue
        tail = line.split("session transport=", 1)[1].strip()
        if not tail:
            continue
        label = tail.split()[0]
        if label:
            return label
    return None


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was direct QUIC."""
    if carrier == "quic":
        return None
    if carrier is None:
        return ("no transport carrier was recorded (the host log has no "
                "`session transport=` line; expected quic)")
    return (f"the session ran on transport={carrier}, expected quic "
            "(the probe drives the direct QUIC listener)")


def self_test() -> int:
    """The carrier and tone readings, on synthetic input (no host, no QUIC)."""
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
    expect(session_carrier(["INFO session transport="]) is None,
           "a truncated transport line has no label")
    expect(transport_problem(None) is not None,
           "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")

    expect(pcm_rms(b"") == 0.0, "an empty PCM payload has no power")
    expect(pcm_rms(struct.pack("<4h", 0, 0, 0, 0)) == 0.0,
           "digital silence reads rms 0")
    expect(abs(pcm_rms(struct.pack("<4h", 1000, -1000, 1000, -1000))
               - 1000.0) < 1e-6,
           "a full-scale square wave reads its amplitude")

    with tempfile.TemporaryDirectory(prefix="audio-quic-selftest-") as tmp:
        tone = Path(tmp) / "tone.wav"
        make_tone(tone, 0.06)
        data = tone.read_bytes()
        expect(data[:4] == b"RIFF" and data[8:12] == b"WAVE",
               "make_tone writes a RIFF/WAVE file")
        expect(tone.stat().st_size > 44, "the tone carries samples past the header")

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
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-quic-"))
    host = Host(args.core, str(workdir))
    result: dict = {
        "welcome": {},
        "started": {},
        "packets": 0,
        "wire_bytes": 0,
        "frames": 0,
        "rms": 0.0,
        "stats": {},
        "transport_lines": [],
    }
    core_log: list[str] = []
    play = None
    decoder = None
    api_token = ""

    async def body(session, welcome: dict) -> None:
        nonlocal decoder
        result["welcome"] = welcome
        session.send_json({"type": "audio", "action": "start"})
        result["started"] = await session.recv_json(
            "audio", timeout=10.0,
            where=lambda message: message.get("action") == "started")
        codec = (welcome.get("audio_format") or {}).get("codec")
        if codec == "opus":
            fmt = welcome.get("audio_format") or {}
            decoder = OpusDecoder(
                int(fmt.get("rate") or fmt.get("sample_rate") or 24000),
                int(fmt.get("channels") or 1),
            )
        end = time.monotonic() + args.seconds
        while True:
            remaining = end - time.monotonic()
            if remaining <= 0:
                break
            try:
                kind, payload = await asyncio.wait_for(
                    session._pending.get(), remaining)
            except asyncio.TimeoutError:
                break
            if kind != "binary":
                continue
            ptype, data, _flags = payload
            if ptype != PACKET_AUDIO:
                continue
            result["packets"] += 1
            result["wire_bytes"] += MOLK_HEADER + len(data)
            if decoder is not None:
                frames, rms = decoder.decode(data)
                result["frames"] += frames
                result["rms"] = max(result["rms"], rms)
            else:
                result["rms"] = max(result["rms"], pcm_rms(data))
        # Read the counters while the session is still open: once it closes the
        # row is gone and the panel has nothing left to show.
        stats = await asyncio.to_thread(stats_json, host.port, api_token)
        rows = [row for row in (stats.get("sessions") or [])
                if int(row.get("audio_packets") or 0) > 0]
        result["stats"] = rows[0] if rows else {}

    try:
        host.start()
        print("probe: waiting for the host to advertise QUIC", flush=True)
        device = host.wait_ready(args.timeout)
        health = quic_probe.http_json(host.port, "/healthz")
        audio_backend = ((health.get("services") or {}).get("audio")
                         or health.get("audio"))
        print(f"host audio backend: {audio_backend}", flush=True)
        if not audio_backend or audio_backend == "none":
            note = (health.get("services") or {}).get("audio_note") or ""
            print(f"this host has no audio loopback ({note}); nothing to measure",
                  file=sys.stderr)
            return 2
        token = device["code"]["value"]
        api_token = device.get("token", "")
        player = player_command()
        if player is None:
            print("no audio player on this machine; the loopback cannot be fed",
                  file=sys.stderr)
            return 2
        tone = workdir / "tone.wav"
        make_tone(tone, args.seconds + 8.0)
        play = subprocess.Popen(
            [*player, str(tone)], stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)
        # Let the sink pick up the tone so the silence gate has opened before
        # the viewer subscribes.
        await asyncio.sleep(0.8)
        hello = {
            "type": "hello",
            "token": token,
            "name": "audio-quic-probe",
            "intent": "desktop",
            "capabilities": {
                "channels": ["video", "audio"],
                "audio": {"opus": True},
            },
            "audio_opus": True,
        }
        await run_quic_session(host.quic_port, hello, body, host.quic_host)
    except ProbeSkip as skip:
        print(f"audio quic probe: SKIP ({skip})", flush=True)
        return 77
    except Exception as error:  # noqa: BLE001 - report, then judge below
        print(f"FAIL: {type(error).__name__}: {error}", file=sys.stderr)
        if not result["packets"]:
            return 1
    finally:
        if decoder is not None:
            decoder.close()
        if play is not None and play.poll() is None:
            play.terminate()
        core_log = host.log_text().splitlines()
        host.stop()

    welcome = result["welcome"]
    fmt = welcome.get("audio_format") or {}
    codec = fmt.get("codec")
    started = result["started"]
    stats = result["stats"]
    result["transport_lines"] = [
        line for line in core_log if "session transport=" in line]
    carrier = session_carrier(result["transport_lines"])
    print(f"  transport {carrier or 'unknown'}", flush=True)
    if args.json:
        Path(args.json).write_text(
            json.dumps({
                "version": welcome.get("version"),
                "codec": codec,
                "packets": result["packets"],
                "wire_bytes": result["wire_bytes"],
                "decoded_frames": result["frames"],
                "rms": round(result["rms"], 1),
                "stats_packets": stats.get("audio_packets"),
                "stats_bytes": stats.get("audio_bytes"),
                "transport": result["transport_lines"],
                "transport_carrier": carrier or "unknown",
            }, indent=2, sort_keys=True) + "\n")

    print(f"welcome audio={welcome.get('audio')} codec={codec} "
          f"bitrate={fmt.get('bitrate')} rate={fmt.get('rate')} "
          f"channels={fmt.get('channels')}", flush=True)
    print(f"audio started: codec={started.get('codec')} "
          f"rate={started.get('rate')} channels={started.get('channels')}",
          flush=True)

    failures: list[str] = []
    if welcome.get("audio") is not True:
        failures.append("welcome does not advertise audio to a QUIC viewer")
    if codec != "opus":
        failures.append(f"welcome chose codec={codec!r}, not 'opus'")
    if result["packets"] < 20:
        failures.append(f"only {result['packets']} audio packets off the "
                        "QUIC stream")
    else:
        average = result["wire_bytes"] / result["packets"]
        print(f"quic audio: {result['packets']} packets, "
              f"{result['wire_bytes']} bytes (avg {average:.0f} B/packet), "
              f"{result['frames']} decoded samples @24 kHz, "
              f"peak rms {result['rms']:.0f}", flush=True)
        if result["frames"] <= 0 or result["rms"] < 50:
            failures.append(
                f"decoded audio is silent (rms {result['rms']:.0f})")
        if average > 500:
            failures.append(
                f"packets average {average:.0f} B, too large for 20 ms Opus")
    problem = transport_problem(carrier)
    if problem is not None:
        failures.append(f"{problem} (saw: {result['transport_lines'][:3]})")
    else:
        print("  ok: the host log names the session carrier quic", flush=True)
    if not stats:
        failures.append("/api/stats showed no session with audio packets")
    else:
        print(f"/api/stats audio: packets={stats.get('audio_packets')} "
              f"bytes={stats.get('audio_bytes')} kbps={stats.get('audio_kbps')}",
              flush=True)
        if int(stats.get("audio_packets") or 0) < result["packets"]:
            failures.append(
                f"/api/stats counted {stats.get('audio_packets')} audio "
                f"packets, fewer than the {result['packets']} the viewer got")
        if int(stats.get("audio_bytes") or 0) < result["wire_bytes"]:
            failures.append(
                f"/api/stats counted {stats.get('audio_bytes')} audio bytes, "
                f"fewer than the {result['wire_bytes']} the viewer got")
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        print("audio quic probe: FAIL", file=sys.stderr)
        return 1
    print("AUDIO QUIC PROBE: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core",
                        help="path to a TLS-enabled molink-core (with QUIC)")
    parser.add_argument("--seconds", type=float, default=4.0)
    parser.add_argument("--timeout", type=float, default=30.0)
    parser.add_argument("--json", default="", help="write the numbers here")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier and tone readings on "
                             "synthetic input, no host or QUIC needed")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not os.environ.get("MOLINK_PROBE_BOOTSTRAPPED"):
        quic_probe.ensure_dependencies("", allow=True)
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
