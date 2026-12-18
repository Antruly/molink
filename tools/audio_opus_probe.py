#!/usr/bin/env python3
"""Measure what the audio channel actually carries on the wire.

The balanced audio profile used to send raw 24 kHz mono PCM, ~384 kbps for a
desktop loopback. A viewer that advertises Opus now gets 20 ms Opus packets
instead, and this probe measures both halves of that claim on one host:

  * start a real core and play a tone on the default output;
  * connect as a viewer that advertises `audio.opus`, subscribe, and count the
    binary packets the host sends;
  * decode those packets with libopus (through ctypes, the same runtime library
    the host encodes with) and report the samples and RMS that come back;
  * reconnect without the capability and report the PCM packet size, so the
    saving is the difference between the two runs of the same host.

    python3 tools/audio_opus_probe.py --core backend/build/molink-core

Exit codes: 0 measured both codecs, 2 the host has no audio capture (nothing to
measure), 1 the Opus leg did not arrive or did not decode.
"""

from __future__ import annotations

import argparse
import asyncio
import ctypes
import ctypes.util
import json
import math
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

NO_CODE = "audioprobe0c0ffee5a5a5a5a5"
TONE_SECONDS = 8.0
OPUS_HEADER = 32


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def write_settings(directory: Path) -> None:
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
                "long_term_code=" + NO_CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(self, binary: str, workdir: Path,
                 preserve_settings: bool = False) -> None:
        self.binary = binary
        self.workdir = workdir
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"
        # A restart probe starts the host on the settings file the previous
        # run left behind instead of seeding a fresh one.
        self.preserve_settings = preserve_settings

    def start(self, timeout: float = 60.0) -> None:
        if not self.preserve_settings or not (self.config / "settings").exists():
            write_settings(self.config)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
            }
        )
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host",
                "127.0.0.1",
                "--port",
                str(self.port),
                "--no-input",
                "--no-clipboard",
                "--capture-fps",
                "5",
                "--print-ready",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdout is not None
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            line = self.proc.stdout.readline()
            if not line:
                break
            start = line.find("{")
            if start < 0:
                continue
            end = line.rfind("}")
            if end <= start:
                continue
            try:
                candidate = json.loads(line[start : end + 1])
            except ValueError:
                continue
            if candidate.get("event") == "ready":
                self.ready = candidate
                break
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


def write_tone(path: Path) -> None:
    rate = 48000
    step = 2.0 * math.pi * 440.0 / rate
    frames = bytearray()
    for i in range(int(rate * TONE_SECONDS)):
        sample = int(0.25 * 32767 * math.sin(step * i))
        frames += struct.pack("<hh", sample, sample)
    with wave.open(str(path), "wb") as sink:
        sink.setnchannels(2)
        sink.setsampwidth(2)
        sink.setframerate(rate)
        sink.writeframes(bytes(frames))


def player_command() -> list | None:
    for name in ("pw-play", "paplay", "aplay"):
        path = shutil.which(name)
        if path:
            return [path]
    return None


class OpusDecoder:
    """libopus decode entry points; the host encodes with the same library."""

    def __init__(self, rate: int, channels: int) -> None:
        name = ctypes.util.find_library("opus")
        if name is None:
            sys.exit("libopus is not installed; the host cannot encode Opus either")
        self.lib = ctypes.CDLL(name)
        self.lib.opus_decoder_create.argtypes = [
            ctypes.c_int32,
            ctypes.c_int,
            ctypes.POINTER(ctypes.c_int),
        ]
        self.lib.opus_decoder_create.restype = ctypes.c_void_p
        self.lib.opus_decode.argtypes = [
            ctypes.c_void_p,
            ctypes.c_char_p,
            ctypes.c_int32,
            ctypes.POINTER(ctypes.c_int16),
            ctypes.c_int,
            ctypes.c_int,
        ]
        self.lib.opus_decode.restype = ctypes.c_int
        self.lib.opus_decoder_destroy.argtypes = [ctypes.c_void_p]
        error = ctypes.c_int(0)
        self.state = self.lib.opus_decoder_create(rate, channels, ctypes.byref(error))
        if not self.state:
            sys.exit(f"opus_decoder_create failed: {error.value}")
        self.rate = rate
        self.channels = channels
        self.frame = rate // 50

    def decode(self, payload: bytes) -> tuple[int, float]:
        pcm = (ctypes.c_int16 * (self.frame * 2))()
        got = self.lib.opus_decode(
            self.state, payload, len(payload), pcm, self.frame, 0
        )
        if got <= 0:
            return 0, 0.0
        samples = pcm[: got * self.channels]
        power = sum(float(value) * float(value) for value in samples) / len(samples)
        return got, math.sqrt(power)

    def close(self) -> None:
        if self.state:
            self.lib.opus_decoder_destroy(self.state)
            self.state = None


async def measure(core: Core, token: str, advertise_opus: bool,
                  seconds: float) -> dict:
    result: dict = {
        "advertise_opus": advertise_opus,
        "welcome": {},
        "started": {},
        "packets": 0,
        "bytes": 0,
        "frames": 0,
        "rms": 0.0,
        "error": None,
    }
    hello = {
        "type": "hello",
        "intent": "desktop",
        "name": "audio-opus-probe",
        "token": token,
        "capabilities": {
            "channels": ["video", "audio"],
            "audio": {"opus": advertise_opus},
        },
        "audio_opus": advertise_opus,
    }
    async with websockets.connect(core.session_url(), max_size=None) as ws:
        await ws.send(json.dumps(hello))
        await ws.send(json.dumps({"type": "audio", "action": "start"}))
        decoder: OpusDecoder | None = None
        deadline = time.monotonic() + seconds
        try:
            while time.monotonic() < deadline:
                try:
                    incoming = await asyncio.wait_for(
                        ws.recv(), timeout=max(0.2, deadline - time.monotonic())
                    )
                except asyncio.TimeoutError:
                    break
                if isinstance(incoming, (bytes, bytearray)):
                    packet = bytes(incoming)
                    if len(packet) < OPUS_HEADER + 2 or packet[:4] != b"MOLK":
                        continue
                    result["packets"] += 1
                    payload = packet[OPUS_HEADER:]
                    result["bytes"] += len(payload)
                    if advertise_opus:
                        if decoder is None:
                            fmt = result["welcome"].get("audio_format", {})
                            decoder = OpusDecoder(
                                int(fmt.get("rate") or fmt.get("sample_rate") or 24000),
                                int(fmt.get("channels") or 1),
                            )
                        frames, rms = decoder.decode(payload)
                        result["frames"] += frames
                        result["rms"] = max(result["rms"], rms)
                    continue
                data = json.loads(incoming)
                kind = data.get("type")
                if kind == "welcome":
                    result["welcome"] = data
                elif kind == "audio" and data.get("action") == "started":
                    result["started"] = data
                elif kind == "error":
                    result["error"] = f"{data.get('code')}: {data.get('message')}"
                    break
        finally:
            if decoder is not None:
                decoder.close()
            try:
                await ws.send(json.dumps({"type": "audio", "action": "stop"}))
            except Exception:  # noqa: BLE001 - the socket may already be closed
                pass
    return result


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-"))
    tone = workdir / "tone.wav"
    write_tone(tone)
    player = player_command()
    if player is None:
        print("no audio player on this machine; the loopback cannot be fed",
              file=sys.stderr)
        return 2

    core = Core(args.core, workdir)
    play: subprocess.Popen | None = None
    try:
        core.start()
        token = core.ready.get("token", "")
        if not token:
            sys.exit("the ready line carried no session token")
        play = subprocess.Popen(
            [*player, str(tone)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        # Give the sink a moment to pick up the tone before subscribing.
        await asyncio.sleep(0.6)
        opus = await measure(core, token, True, args.seconds)
        pcm = await measure(core, token, False, args.seconds)
    finally:
        if play is not None and play.poll() is None:
            play.terminate()
        core.stop()

    if opus["error"] or pcm["error"]:
        print(f"host error: {opus['error'] or pcm['error']}", file=sys.stderr)
        return 2
    if not opus["started"]:
        print("no audio channel on this host (audio start never answered)",
              file=sys.stderr)
        return 2

    def kbps(run: dict) -> float:
        return run["bytes"] * 8.0 / 1000.0 / args.seconds

    codec = opus["welcome"].get("audio_format", {}).get("codec")
    bitrate = opus["welcome"].get("audio_format", {}).get("bitrate")
    print(f"welcome codec={codec} bitrate={bitrate} "
          f"rate={opus['welcome'].get('audio_format', {}).get('rate')} "
          f"channels={opus['welcome'].get('audio_format', {}).get('channels')}")
    print(f"opus: {opus['packets']} packets, {opus['bytes']} bytes "
          f"({kbps(opus):.1f} kbps), {opus['frames']} decoded samples @24 kHz, "
          f"peak rms {opus['rms']:.0f}")
    print(f"pcm : {pcm['packets']} packets, {pcm['bytes']} bytes "
          f"({kbps(pcm):.1f} kbps)")

    payload = {
        "version": core.ready.get("version"),
        "codec": codec,
        "bitrate": bitrate,
        "opus": {
            "packets": opus["packets"],
            "kbps": round(kbps(opus), 1),
            "decoded_frames": opus["frames"],
            "rms": round(opus["rms"], 1),
        },
        "pcm": {"packets": pcm["packets"], "kbps": round(kbps(pcm), 1)},
        "seconds": args.seconds,
    }
    if args.json:
        Path(args.json).write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n")

    problems = []
    if codec != "opus":
        problems.append(f"welcome said codec={codec!r}, not 'opus'")
    if opus["packets"] < 20:
        problems.append(f"only {opus['packets']} opus packets")
    if opus["frames"] <= 0 or opus["rms"] < 50:
        problems.append(f"decoded audio is silent (rms {opus['rms']:.0f})")
    if kbps(opus) >= kbps(pcm) / 2:
        problems.append(f"opus {kbps(opus):.0f} kbps is not clearly below "
                        f"pcm {kbps(pcm):.0f} kbps")
    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        return 1
    print(f"PASS: opus {kbps(opus):.0f} kbps vs pcm {kbps(pcm):.0f} kbps, "
          f"{opus['frames']} samples decoded")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--seconds", type=float, default=4.0)
    parser.add_argument("--json", default="", help="write the numbers to this file")
    return asyncio.run(run(parser.parse_args(argv)))


if __name__ == "__main__":
    sys.exit(main())
