#!/usr/bin/env python3
"""Audio quality survives a host restart, on the real settings file.

The live switch probe (`tools/audio_quality_probe.py`) covers `POST
/api/settings?audio_quality=...` while the session is running. What it does
not cover is what a user actually gets after closing and reopening the host:
the chosen profile is written to the settings file, read back at boot, and
the first session of the new process must already speak that rate/channels
without anyone touching the API again.

The probe runs a real host on a temporary config directory and:

  * boots once at the default `balanced` (24 kHz mono), shows an Opus viewer
    the 24000/1 welcome format, then sets `low` through the settings API and
    checks both the reply and the `audio_quality=low` line in the settings
    file (exactly one line, valid values only);
  * restarts the binary on the same config directory without seeding a new
    settings file; the ready line and `/api/settings` must both report
    `low`, and a fresh viewer's welcome format, packet sizes, decoded samples
    and `/api/stats.audio` must all be 16000/1 without a live switch;
  * sends an invalid profile (`ultra`) and expects HTTP 400 without touching
    the file;
  * sets `high`, restarts again and repeats the check at 48000/2, then sets
    `balanced` back and confirms the file records it.

Exit codes: 0 pass, 2 no audio loopback or no player on this machine, 1 any
assertion failed.

Usage:
  python3 tools/audio_quality_restart_probe.py --core backend/build/molink-core
  python3 tools/audio_quality_restart_probe.py --core backend/build/molink-core --json /tmp/restart.json
"""

from __future__ import annotations

import argparse
import asyncio
import json
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from audio_lifecycle_probe import Viewer, audio_stats, make_tone  # noqa: E402
from audio_opus_probe import Core, player_command  # noqa: E402
from audio_quality_probe import (  # noqa: E402
    get_settings, expected_format,
)

SETTLE_SECONDS = 1.5


def settings_file(core: Core) -> Path:
    return core.config / "settings"


def quality_lines(core: Core) -> list[str]:
    return [
        line for line in settings_file(core).read_text(
            encoding="utf-8").splitlines()
        if line.startswith("audio_quality=")
    ]


def post_quality(port: int, token: str, quality: str) -> tuple[int, dict]:
    """POST the profile; return (status, JSON body) including 400 replies."""
    request = urllib.request.Request(
        f"http://127.0.0.1:{port}/api/settings?"
        f"{urllib.parse.urlencode({'audio_quality': quality})}",
        data=b"",
        method="POST",
    )
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    try:
        with urllib.request.urlopen(request, timeout=5.0) as reply:
            return reply.status, json.loads(reply.read())
    except urllib.error.HTTPError as error:
        body = error.read()
        try:
            payload = json.loads(body)
        except ValueError:
            payload = {"raw": body.decode("utf-8", "replace")}
        return error.code, payload


async def segment(core: Core, quality: str, label: str, result: dict,
                  ok, fail) -> None:
    """Open one fresh Opus viewer and check the format it was welcomed with."""
    want_rate, want_channels = expected_format(quality)
    code = core.ready.get("token", "")
    viewer = Viewer(f"restart-{label}", opus=True)
    try:
        await viewer.connect(core.session_url(), code)
        viewer.welcome = await viewer.wait_event("welcome")
        if viewer.welcome.get("audio") is not True:
            note = viewer.welcome.get("audio_note") or ""
            fail(f"{label}: welcome did not offer audio ({note})")
            return
        fmt = viewer.welcome.get("audio_format") or {}
        got_rate = int(fmt.get("rate") or 0)
        got_channels = int(fmt.get("channels") or 0)
        got_quality = viewer.welcome.get("audio_quality")
        if got_quality != quality:
            fail(f"{label}: welcome audio_quality said {got_quality!r}, "
                 f"expected {quality!r}")
        else:
            ok(f"{label}: welcome names the audio quality profile {quality}")
        started = await viewer.start()
        if got_rate != want_rate or got_channels != want_channels:
            fail(f"{label}: welcome audio_format said {got_rate}/{got_channels}, "
                 f"expected {want_rate}/{want_channels} for {quality}")
        else:
            ok(f"{label}: fresh session is welcomed at {got_rate}/{got_channels} "
               f"({quality}) before any switch")

        viewer.reset_counters()
        viewer.frames = 0
        viewer.rms = 0.0
        await asyncio.sleep(SETTLE_SECONDS)
        packets = viewer.packets
        avg = viewer.bytes / max(packets, 1)
        record = {
            "label": label, "quality": quality,
            "welcome_format": {"rate": got_rate, "channels": got_channels},
            "welcome_quality": got_quality,
            "codec": started.get("codec"),
            "packets": packets, "avg_bytes": round(avg, 1),
            "frames": viewer.frames, "rms": round(viewer.rms, 1),
        }
        result["segments"].append(record)
        if started.get("codec") != "opus":
            fail(f"{label}: audio started as {started.get('codec')!r}, not opus")
        if packets < 15:
            fail(f"{label}: only {packets} packets in {SETTLE_SECONDS:.1f} s")
        elif avg > 500:
            fail(f"{label}: packets average {avg:.0f} B, not Opus")
        else:
            ok(f"{label}: {packets} Opus packets @{avg:.0f} B")
        if viewer.rms < 50:
            fail(f"{label}: audio decoded silent (rms {viewer.rms:.0f})")
        else:
            ok(f"{label}: decoded non-silent (rms {viewer.rms:.0f}, "
               f"{viewer.frames} frames)")

        block = audio_stats(core.port, code)["audio"]
        record["stats"] = {
            "quality": block.get("quality"),
            "sample_rate": block.get("sample_rate"),
            "channels": block.get("channels"),
            "listeners": block.get("listeners"),
        }
        if block.get("quality") != quality or \
                int(block.get("sample_rate") or 0) != want_rate or \
                int(block.get("channels") or 0) != want_channels:
            fail(f"{label}: /api/stats.audio reported "
                 f"{block.get('quality')!r} "
                 f"{block.get('sample_rate')}/{block.get('channels')}, "
                 f"expected {quality!r} {want_rate}/{want_channels}")
        else:
            ok(f"{label}: /api/stats.audio agrees "
               f"({quality}, {want_rate} Hz, {want_channels} ch, "
               f"listeners={block.get('listeners')})")
    finally:
        await viewer.close()


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-restart-"))
    tone = workdir / "tone.wav"
    make_tone(tone, 90.0)
    player = player_command()
    if player is None:
        print("no audio player on this machine; the loopback cannot be fed",
              file=sys.stderr)
        return 2

    result: dict = {"version": None, "segments": [], "restarts": [],
                    "steps": [], "failures": []}

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    play: subprocess.Popen | None = None
    core: Core | None = None
    try:
        # Run 1: default balanced, then switch to low and confirm the file.
        core = Core(args.core, workdir)
        core.start()
        result["version"] = core.ready.get("version")
        note = str(core.ready.get("audio_note") or "")
        if "quality balanced" in note:
            ok(f"first boot ready line reports the default: {note}")
        else:
            fail(f"first boot audio_note={note!r}, expected quality balanced")
        token = core.ready.get("token", "")
        if get_settings(core.port, token).get("audio_quality") != "balanced":
            fail("first boot /api/settings is not balanced")
        if quality_lines(core) != ["audio_quality=balanced"]:
            fail(f"settings file before any change: {quality_lines(core)!r}")
        else:
            ok("settings file seeds audio_quality=balanced once")
        if not note:
            print("this host has no audio loopback; nothing to measure",
                  file=sys.stderr)
            return 2

        play = subprocess.Popen(
            [*player, str(tone)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        await asyncio.sleep(0.8)

        await segment(core, "balanced", "run 1 default", result, ok, fail)

        status, reply = post_quality(core.port, token, "low")
        if status != 200 or reply.get("audio_quality") != "low":
            fail(f"POST low answered {status} {reply!r}")
        elif quality_lines(core) != ["audio_quality=low"]:
            fail(f"after POST low the settings file has {quality_lines(core)!r}")
        else:
            ok("POST low replies low and writes audio_quality=low once")
        core.stop()
        core = None

        # Run 2: same config directory, no reseeding; must boot as low.
        core = Core(args.core, workdir, preserve_settings=True)
        core.start()
        note = str(core.ready.get("audio_note") or "")
        restart_low: dict = {"expect": "low", "audio_note": note}
        result["restarts"].append(restart_low)
        if "quality low" in note:
            ok(f"restart ready line reports the persisted profile: {note}")
        else:
            fail(f"after restart audio_note={note!r}, expected quality low")
        token = core.ready.get("token", "")
        settings = get_settings(core.port, token)
        restart_low["settings_quality"] = settings.get("audio_quality")
        if settings.get("audio_quality") != "low":
            fail(f"after restart /api/settings reports "
                 f"{settings.get('audio_quality')!r}, expected low")
        elif quality_lines(core) != ["audio_quality=low"]:
            fail(f"restart rewrote the file to {quality_lines(core)!r}")
        else:
            ok("restart keeps /api/settings and the file at low")

        await segment(core, "low", "run 2 persisted low", result, ok, fail)

        # Invalid profile: rejected, file untouched.
        status, reply = post_quality(core.port, token, "ultra")
        result["invalid"] = {"status": status, "reply": reply}
        if status == 400 and reply.get("code") == "invalid_audio_quality" and \
                quality_lines(core) == ["audio_quality=low"]:
            ok("invalid profile ultra is rejected with 400 and does not "
               "touch the settings file")
        else:
            fail(f"POST ultra answered {status} {reply!r}, file "
                 f"{quality_lines(core)!r}")
        if get_settings(core.port, token).get("audio_quality") != "low":
            fail("the rejected profile changed /api/settings")

        status, reply = post_quality(core.port, token, "high")
        if status != 200 or reply.get("audio_quality") != "high":
            fail(f"POST high answered {status} {reply!r}")
        elif quality_lines(core) != ["audio_quality=high"]:
            fail(f"after POST high the settings file has {quality_lines(core)!r}")
        else:
            ok("POST high replies high and writes audio_quality=high once")
        core.stop()
        core = None

        # Run 3: restart again, this time at high (48 kHz stereo).
        core = Core(args.core, workdir, preserve_settings=True)
        core.start()
        note = str(core.ready.get("audio_note") or "")
        restart_high: dict = {"expect": "high", "audio_note": note}
        result["restarts"].append(restart_high)
        if "quality high" in note:
            ok(f"second restart ready line reports the persisted profile: {note}")
        else:
            fail(f"second restart audio_note={note!r}, expected quality high")
        token = core.ready.get("token", "")
        settings = get_settings(core.port, token)
        restart_high["settings_quality"] = settings.get("audio_quality")
        if settings.get("audio_quality") != "high":
            fail(f"second restart /api/settings reports "
                 f"{settings.get('audio_quality')!r}, expected high")
        elif quality_lines(core) != ["audio_quality=high"]:
            fail(f"second restart file has {quality_lines(core)!r}")
        else:
            ok("second restart keeps /api/settings and the file at high")

        await segment(core, "high", "run 3 persisted high", result, ok, fail)

        status, reply = post_quality(core.port, token, "balanced")
        if status == 200 and reply.get("audio_quality") == "balanced" and \
                quality_lines(core) == ["audio_quality=balanced"]:
            ok("POST balanced restores the default in the settings file")
        else:
            fail(f"POST balanced answered {status} {reply!r}, file "
                 f"{quality_lines(core)!r}")
        result["settings_file"] = quality_lines(core)
    except Exception as error:  # noqa: BLE001 - report, then judge below
        fail(f"{type(error).__name__}: {error}")
    finally:
        if core is not None:
            core.stop()
        if play is not None and play.poll() is None:
            play.terminate()
            try:
                play.wait(timeout=3)
            except subprocess.TimeoutExpired:
                play.kill()

    if args.json:
        Path(args.json).write_text(
            json.dumps(result, indent=2, sort_keys=True) + "\n")
    if result["failures"]:
        print("AUDIO QUALITY RESTART PROBE: FAIL", file=sys.stderr)
        return 1
    if not result["steps"]:
        print("no audio channel on this host (nothing to measure)",
              file=sys.stderr)
        return 2
    print("AUDIO QUALITY RESTART PROBE: PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--json", default="", help="write the result here")
    return asyncio.run(run(parser.parse_args(argv)))


if __name__ == "__main__":
    sys.exit(main())
