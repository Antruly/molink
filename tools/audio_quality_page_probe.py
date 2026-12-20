#!/usr/bin/env python3
"""End-to-end proof that a live page keeps hearing the host tone across
audio-quality switches.

`tools/audio_quality_probe.py` proved the wire format change with a plain
WebSocket viewer, and `tools/audio_page_probe.py` proved a real page plays the
loopback out of Chrome, but the two were never combined: the page's own
`audio-resume` handler (`frontend/src/lib/session-connection.ts`) has to notice
the new rate/channels/codec, stop the old `OpusPlayer` and start a rebuilt one
on the same session. If that rebuild is wrong, the settings page happily says
`low` while the browser goes silent — the failure a man-in-the-middle HTTP
check cannot see.

This probe starts a real host (`--no-capture`), plays a 440 Hz tone into the
default output, opens the real web UI in headless Chrome on a private PipeWire
null sink, connects once, and then walks `balanced -> low -> high -> balanced`
through `POST /api/settings?audio_quality=...` while recording the browser's
output sink in one window per profile:

  * each window is non-silent and its dominant frequency is the 440 Hz tone
    (the page decoded and played the stream at that profile's format, which
    only a rebuilt decoder can do);
  * `/api/settings`, `/api/stats.audio` (`quality`, `sample_rate`, `channels`)
    and the session's average payload size follow the chosen profile (low
    ~64 B, balanced ~75 B, high ~130 B: still Opus, not PCM);
  * the page keeps its JS state marker and the host still has exactly one
    session, so nothing reconnected or navigated instead of switching live.

Exit codes: 0 pass, 2 no audio loopback or missing tools/player, 1 failure.

The probe reads the host diagnostic log for the carrier the page used and
writes it to the JSON `transport` field; `--require-webtransport` fails a run
that stayed on the WebSocket.

Usage:
  python3 tools/audio_quality_page_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/audio_quality_page_probe.py --core ... --json /tmp/quality-page.json
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets  # noqa: F401 - drag_probe imports it as well
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from audio_page_probe import (  # noqa: E402
    CONNECT_JS,
    NO_CODE,
    RECORD_RATE,
    TONE_HZ,
    Host,
    create_null_sink,
    destroy_sink,
    host_transport,
    http_json,
    missing_tools,
    player_command,
    read_wav,
    transport_complaint,
    wait_for_host,
    write_tone,
)
from drag_probe import Cdp, find_chrome, wait_for, wait_for_carrier  # noqa: E402

LADDER = ("balanced", "low", "high", "balanced")
WINDOW_SECONDS = 2.0
SETTLE_SECONDS = 0.6
# Average framed packet size (32 B header + Opus payload) per profile on the
# 48 kHz stereo loopback source: low 16 kHz mono 32 kbps (~100 B), balanced
# 24 kHz mono (~107 B), high 48 kHz stereo 64 kbps (~160-180 B). PCM on the
# same 20 ms cadence would be 992 / 1922 B, so these bounds also pin the codec.
SIZE_BOUNDS = {
    "low": (80.0, 140.0),
    "balanced": (90.0, 140.0),
    "high": (150.0, 230.0),
}
EXPECTED_FORMAT = {"low": (16000, 1), "balanced": (24000, 1), "high": (48000, 2)}
QUALITY_LABEL = {"high": "高", "balanced": "均衡", "low": "低"}
# The speaker button's tooltip names backend and quality profile. The session
# toolbar starts collapsed to a floating "quick actions" button; click it (a
# no-op when the audio button is already mounted) and let the next poll read
# the title. The page is opened with the zh-CN locale so the label is fixed.
AUDIO_TOOLTIP_JS = (
    "(() => {"
    " const hasTitle = (el) =>"
    "  (el.getAttribute('title') || '').includes('音频质量：');"
    " let found = Array.from(document.querySelectorAll('button')).find(hasTitle);"
    " if (!found) {"
    "  const opener = Array.from(document.querySelectorAll('button')).find("
    "   (el) => (el.getAttribute('title') || '') === '快捷操作');"
    "  if (opener) opener.click();"
    " }"
    " found = Array.from(document.querySelectorAll('button')).find(hasTitle);"
    " return found ? (found.getAttribute('title') || '') : '';"
    "})()"
)


def steady_analysis(samples: list[int], rate: int, block_seconds: float = 0.125) -> dict:
    """Median over 125 ms blocks of the dominant frequency and RMS.

    The null sink occasionally delivers a short glitch burst (a few blocks at
    a time, energy jumps ~40%), which skews a whole-window zero-crossing
    count by tens of hertz even though the steady state is a clean 440 Hz
    tone. A median across blocks rejects those bursts.
    """
    block = max(1, int(rate * block_seconds))
    freqs: list[float] = []
    rmss: list[float] = []
    for start in range(0, len(samples) - block + 1, block):
        segment = samples[start:start + block]
        mean = sum(segment) / len(segment)
        centered = [value - mean for value in segment]
        crossings = sum(1 for index in range(1, len(centered))
                        if centered[index - 1] < 0.0 <= centered[index])
        freqs.append(crossings * rate / len(centered))
        rmss.append((sum(value * value for value in centered)
                     / len(centered)) ** 0.5)
    if not freqs:
        return {"blocks": 0, "frequency": 0.0, "rms": 0.0,
                "peak": max((abs(v) for v in samples), default=0)}
    freqs.sort()
    rmss.sort()
    middle = len(freqs) // 2
    frequency = (freqs[middle] if len(freqs) % 2 else
                 (freqs[middle - 1] + freqs[middle]) / 2)
    rms_median = (rmss[middle] if len(rmss) % 2 else
                  (rmss[middle - 1] + rmss[middle]) / 2)
    return {
        "blocks": len(freqs),
        "frequency": round(frequency, 1),
        "rms": round(rms_median, 1),
        "peak": max((abs(value) for value in samples), default=0),
        "frequencies": [round(value, 1) for value in freqs],
    }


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


def record_window(sink_name: str, path: Path, seconds: float) -> None:
    recorder = subprocess.Popen(
        [
            "pw-record", "--target", sink_name,
            "-P", "{ stream.capture.sink = true }",
            "--rate", str(RECORD_RATE), "--channels", "1",
            "--format", "s16", str(path),
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    time.sleep(seconds)
    recorder.terminate()
    try:
        recorder.wait(timeout=5)
    except subprocess.TimeoutExpired:
        recorder.kill()
    # pw-record finalises the WAV header on SIGTERM; give it a moment to land.
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        try:
            with wave.open(str(path), "rb") as source:
                if source.getnframes() > 0:
                    return
        except Exception:
            pass
        time.sleep(0.05)


def page_session(port: int, token: str) -> tuple[list[dict], dict]:
    stats = http_json(port, "/api/stats", token=token)
    rows = [r for r in (stats.get("sessions") or [])]
    return rows, stats.get("audio") or {}


async def run(args: argparse.Namespace) -> int:
    tools_missing = missing_tools()
    if tools_missing:
        print("missing PipeWire tools: " + ", ".join(tools_missing),
              file=sys.stderr)
        return 2
    player = player_command()
    if player is None:
        print("no audio player on this machine; the host loopback cannot "
              "be fed", file=sys.stderr)
        return 2

    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-quality-page-"))
    print(f"workdir: {workdir}", flush=True)
    tone = workdir / "tone.wav"
    write_tone(tone, seconds=45.0)
    sink_name = f"molink_probe_quality_{os.getpid()}"
    sink_id: int | None = None
    play: subprocess.Popen | None = None
    chrome_proc: subprocess.Popen | None = None
    host = Host(args.core, args.web_root, workdir)
    failures: list[str] = []
    result: dict = {"windows": [], "failures": failures}
    transport = ""

    def check(condition: bool, title: str) -> bool:
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures.append(title)
            print(f"FAIL: {title}", file=sys.stderr, flush=True)
        return condition

    try:
        try:
            sink_id = create_null_sink(sink_name)
        except Exception as exc:  # noqa: BLE001 - report the environment gap
            print(f"could not create a PipeWire null sink: {exc}",
                  file=sys.stderr)
            return 2
        print(f"null sink: {sink_name} (id {sink_id})", flush=True)

        host.start()
        if not wait_for_host(host.port, time.time() + 30):
            print("FAIL: host did not answer /healthz", file=sys.stderr)
            return 1
        audio_backend = host.ready.get("audio", "")
        print(f"host audio backend: {audio_backend or 'none'}", flush=True)
        if audio_backend in ("", "none"):
            print("host has no audio loopback (no audio channel to test)",
                  file=sys.stderr)
            return 2
        device = http_json(host.port, "/api/device")
        api_token = device.get("token", "")
        origin = host.ready.get("ui_url") or f"http://127.0.0.1:{host.port}/"

        play = subprocess.Popen([player, str(tone)],
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        await asyncio.sleep(0.5)

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
        env = dict(os.environ)
        env["PULSE_SINK"] = sink_name
        chrome_proc = subprocess.Popen(
            [
                chrome,
                "--headless=new",
                "--disable-gpu",
                "--no-sandbox",
                "--disable-dev-shm-usage",
                f"--window-size={args.width},{args.height}",
                "--remote-debugging-port=0",
                f"--user-data-dir={profile}",
                "--lang=zh-CN",
                "--autoplay-policy=no-user-gesture-required",
                "about:blank",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
        )
        port_file = profile / "DevToolsActivePort"

        def devtools_port():
            if not port_file.exists():
                return None
            try:
                return int(port_file.read_text().splitlines()[0])
            except (ValueError, IndexError):
                return None

        devtools = await wait_for(devtools_port, "Chrome DevTools port")

        def page_target():
            try:
                with urllib.request.urlopen(
                    f"http://127.0.0.1:{devtools}/json/list", timeout=3
                ) as response:
                    targets = json.load(response)
            except Exception:
                return None
            for target in targets:
                if target.get("type") == "page" and target.get(
                    "webSocketDebuggerUrl"
                ):
                    return target
            return None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "first page load", timeout=45,
        )
        await cdp.eval(
            "(() => { try { localStorage.setItem('molink.lang', 'zh-CN'); }"
            " catch (error) { return false; } return true; })()"
        )
        await cdp.send("Page.reload", {})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "reloaded page", timeout=45,
        )

        address = f"127.0.0.1:{host.port}"

        async def connect_step():
            value = await cdp.eval(
                CONNECT_JS % (json.dumps(address), json.dumps(NO_CODE))
            )
            if isinstance(value, str) and value.startswith("connecting:"):
                return value
            return None

        clicked = await wait_for(connect_step, "address field", timeout=45)
        print(f"page: submitted connect ({clicked})", flush=True)
        await wait_for(
            lambda: cdp.eval("document.querySelector('canvas') !== null"),
            "the session view", timeout=45,
        )
        print("page: connected to the host", flush=True)

        # A JS value on the live page object: if the page reloaded or the tab
        # navigated, it is gone. Every quality step must still find it.
        await cdp.eval("window.__probeMarker = 1; true")

        rows: list[dict] = []
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            rows, _ = page_session(host.port, api_token)
            if len(rows) == 1 and int(rows[0].get("audio_packets") or 0) > 0:
                break
            await asyncio.sleep(0.3)
        if len(rows) != 1 or int(rows[0].get("audio_packets") or 0) <= 0:
            raise RuntimeError(
                f"the page session never sent audio (sessions={len(rows)})")
        session_name = rows[0].get("session") or ""

        async def tooltip_for(want: str, timeout: float = 5.0) -> str:
            deadline = time.monotonic() + timeout
            last = ""
            while time.monotonic() < deadline:
                value = await cdp.eval(AUDIO_TOOLTIP_JS)
                if isinstance(value, str):
                    last = value
                    if f"音频质量：{want}" in value:
                        return value
                await asyncio.sleep(0.1)
            return last

        for index, quality in enumerate(LADDER):
            if index > 0:
                reply = post_settings(host.port, api_token,
                                      audio_quality=quality)
                if reply.get("audio_quality") != quality:
                    check(False, f"{quality}: POST answers "
                                 f"{reply.get('audio_quality')!r}")
                await asyncio.sleep(SETTLE_SECONDS)
            before_rows, _ = page_session(host.port, api_token)
            if len(before_rows) != 1:
                check(False, f"{quality}: expected one session, saw "
                             f"{len(before_rows)}")
            before = before_rows[0] if before_rows else {}
            before_packets = int(before.get("audio_packets") or 0)
            before_bytes = int(before.get("audio_bytes") or 0)

            recording = workdir / f"window-{index}-{quality}.wav"
            record_window(sink_name, recording, WINDOW_SECONDS)

            after_rows, audio = page_session(host.port, api_token)
            after = after_rows[0] if len(after_rows) == 1 else {}
            if after:
                delta_packets = int(after.get("audio_packets") or 0) - before_packets
                delta_bytes = int(after.get("audio_bytes") or 0) - before_bytes
                average = delta_bytes / delta_packets if delta_packets else 0.0
            else:
                delta_packets, delta_bytes, average = 0, 0, 0.0

            samples, rate = read_wav(recording)
            steady = steady_analysis(samples, rate)
            analysis = {
                "frames": len(samples),
                "peak": steady["peak"],
                "rms": steady["rms"],
                "frequency": steady["frequency"],
                "blocks": steady["blocks"],
                "frequencies": steady["frequencies"],
            }
            print(
                "quality=%s: browser %d frames @ %d Hz, peak %d, rms %.1f "
                "(median over %d blocks), tone %.1f Hz; wire %.0f B/packet "
                "over %d packets"
                % (quality, analysis["frames"], rate, analysis["peak"],
                   analysis["rms"], analysis["blocks"], analysis["frequency"],
                   average, delta_packets),
                flush=True,
            )
            result["windows"].append({
                "quality": quality,
                "browser_output": analysis,
                "avg_packet_bytes": round(average, 1),
                "delta_packets": delta_packets,
                "stats_audio": audio,
            })

            check(analysis["peak"] > 500 and analysis["rms"] > 80,
                  f"{quality}: the page played non-silent audio to the sink")
            check(abs(analysis["frequency"] - TONE_HZ) <= 15,
                  f"{quality}: the page output still carries the "
                  f"{TONE_HZ:.0f} Hz host tone")

            settings = http_json(host.port, "/api/settings", token=api_token)
            check(settings.get("audio_quality") == quality,
                  f"{quality}: /api/settings reports audio_quality={quality}")
            tooltip = await tooltip_for(QUALITY_LABEL[quality])
            check(f"音频质量：{QUALITY_LABEL[quality]}" in (tooltip or ""),
                  f"{quality}: the speaker tooltip names the profile "
                  f"({tooltip!r})")
            want_rate, want_channels = EXPECTED_FORMAT[quality]
            check(audio.get("quality") == quality
                  and int(audio.get("sample_rate") or 0) == want_rate
                  and int(audio.get("channels") or 0) == want_channels,
                  f"{quality}: /api/stats.audio follows "
                  f"({audio.get('quality')}, {audio.get('sample_rate')} Hz, "
                  f"{audio.get('channels')} ch)")
            check(int(audio.get("listeners") or 0) >= 1,
                  f"{quality}: the page is still subscribed "
                  f"(listeners={audio.get('listeners')})")
            low, high = SIZE_BOUNDS[quality]
            check(low <= average <= high,
                  f"{quality}: wire payload stays Opus at this profile "
                  f"({average:.0f} B/packet in {low:.0f}-{high:.0f})")

            marker = await cdp.eval(
                "typeof window.__probeMarker !== 'undefined'")
            check(marker is True,
                  f"{quality}: the same page object stayed connected")
            after_rows, _ = page_session(host.port, api_token)
            same_session = (
                len(after_rows) == 1
                and (not session_name
                     or (after_rows[0].get("session") or "") == session_name)
            )
            check(same_session,
                  f"{quality}: the host kept exactly one page session")
        # The page upgrades onto WebTransport a moment after its first
        # WebSocket session; wait for that to settle before reading the log.
        await wait_for_carrier(host.logs)
        transport = host_transport(host.logs)
        print(f"  transport {transport}", flush=True)
        check(transport in ("websocket", "webtransport"),
              "the host log recorded the page's transport carrier")
        for complaint in transport_complaint(transport,
                                             args.require_webtransport):
            check(False, complaint)
    except Exception as error:  # noqa: BLE001 - reported in the verdict
        check(False, f"{type(error).__name__}: {error}")
    finally:
        if chrome_proc is not None and chrome_proc.poll() is None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        if play is not None and play.poll() is None:
            play.terminate()
        host.stop()
        destroy_sink(sink_id)
        if args.json:
            result["version"] = host.ready.get("version")
            result["audio_backend"] = host.ready.get("audio", "")
            result["transport"] = transport
            Path(args.json).write_text(
                json.dumps(result, indent=2, sort_keys=True) + "\n")
        if not os.environ.get("MOLINK_PROBE_KEEP"):
            shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"AUDIO QUALITY PAGE PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("AUDIO QUALITY PAGE PROBE: PASS")
    return 0


def self_test() -> int:
    import math
    rate = RECORD_RATE
    frames = int(rate * 1.5)

    def tone(hz: float, amplitude: float = 0.3) -> list[int]:
        return [int(amplitude * 32767
                    * math.sin(2.0 * math.pi * hz * index / rate))
                for index in range(frames)]

    clean = steady_analysis(tone(TONE_HZ), rate)
    quieter = steady_analysis([0] * frames, rate)
    other = steady_analysis(tone(300.0), rate)
    # A burst that doubles the amplitude for one 125 ms block, like the null
    # sink glitch that broke the whole-window zero-crossing count.
    bursty = tone(TONE_HZ)
    block = int(rate * 0.125)
    for index in range(block * 4, block * 5):
        bursty[index] = max(-32767, min(32767, bursty[index] * 2))
    bursty_result = steady_analysis(bursty, rate)
    checks = [
        (abs(clean["frequency"] - TONE_HZ) <= 15,
         "a 440 Hz tone is measured as 440 Hz"),
        (clean["rms"] > 1000, "a 440 Hz tone is not silent"),
        (quieter["rms"] == 0 and quieter["peak"] == 0,
         "silence measures as silent"),
        (abs(other["frequency"] - 300.0) <= 15,
         "a 300 Hz tone is measured as 300 Hz"),
        (abs(bursty_result["frequency"] - TONE_HZ) <= 15,
         "a brief louder glitch block does not move the median"),
        (steady_analysis([], rate)["blocks"] == 0,
         "an empty buffer is handled"),
        (not transport_complaint("websocket", False)
         and any("WebSocket" in p
                 for p in transport_complaint("websocket", True))
         and not transport_complaint("webtransport", True),
         "transport: only --require-webtransport refuses a WebSocket run"),
    ]
    failed = 0
    for ok, title in checks:
        print(("ok: " if ok else "FAIL: ") + title)
        if not ok:
            failed += 1
    print(f"{len(checks) - failed}/{len(checks)} checks passed")
    return 0 if failed == 0 else 1


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--timeout", type=float, default=25.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    parser.add_argument("--json", default="",
                        help="write the numbers to this file")
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on the socket)")
    parser.add_argument("--self-test", action="store_true",
                        help="exercise the recording analysis without hardware")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
