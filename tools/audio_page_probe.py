#!/usr/bin/env python3
"""End-to-end proof that the web page plays host loopback audio out of the browser.

`docs/linux-audio.md` proved the host loopback reaches the wire (Opus packets),
and `tools/audio_opus_probe.py` decodes them in-process. The one step no probe
covered was the real page: welcome advertises `audio=true`, the page starts its
`AudioContext` by itself, decodes the Opus packets with WebCodecs and schedules
them on an output device. "No headless browser has an audio output device" was
the reason the last audible link stayed a manual check.

Chrome on Linux does have a PulseAudio output path. Pointing it at a private
PipeWire null sink (`PULSE_SINK=<sink>`) and recording that sink's monitor turns
"speakers actually make the sound" into a measurable claim:

  * create a temporary null sink, keep the host's default sink untouched so the
    host's loopback source still hears the tone this probe plays;
  * start the core with synthetic frames (`--no-capture`) and the real web UI,
    so no X server is needed; the welcome must report an audio backend;
  * play a 440 Hz tone into the default sink, open the client page in headless
    Chrome with `PULSE_SINK` pointing at the null sink and the autoplay policy
    relaxed (the page's own auto-audio path creates the AudioContext after the
    connect click, without a gesture);
  * connect with the long-term code, wait until `/api/stats` counts audio packets
    sent to this page's session, then record the null sink's monitor;
  * the recording must be non-silent and its dominant frequency must be 440 Hz,
    i.e. the page decoded and played back the host's loopback, not just noise
    or a local oscillator.

Two page paths share the same recording check. On `http://127.0.0.1` the page
is a secure context, so WebCodecs `AudioDecoder` exists and the page plays the
host's Opus packets. With `--lan` the host binds all interfaces and the page is
opened at its LAN IPv4 address over plain HTTP: `isSecureContext` is false,
`AudioDecoder` is undefined, the hello stops advertising `audio.opus`, the host
sends 960-byte PCM packets and the page plays them through Web Audio. That is
what a browser on the LAN actually runs, so both codec paths are pinned by the
packet size (`audio_bytes / audio_packets`) as well as by the recorded tone.

Usage:
  python3 tools/audio_page_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist [--seconds 3] [--json out.json]
  python3 tools/audio_page_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist --lan
  python3 tools/audio_page_probe.py --self-test

The loopback run opens `http://127.0.0.1` (a secure context), so the page can
upgrade its session to WebTransport when the host offers it; the `--lan` run is
plain http on a LAN address and therefore has no WebTransport API, so it covers
the compatibility WebSocket path. Either way the probe reads the host
diagnostic log for the carrier the session actually used, prints
`  transport webtransport|websocket` in the summary and writes it to the JSON
`transport` field. `--require-webtransport` fails a run that stayed on the
socket (and cannot be combined with `--lan`).

Requires PipeWire (`pw-cli`, `pw-record`, `pw-play`), the `websockets` package
and Chrome/Chromium. Exits 2 when the host has no audio loopback or the audio
tools are missing; the recording analysis runs without hardware for
`--self-test`.
"""

from __future__ import annotations

import argparse
import asyncio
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
import urllib.request
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets  # noqa: F401 - drag_probe imports it as well
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from drag_probe import (  # noqa: E402
    Cdp,
    find_chrome,
    session_transport,
    wait_for,
    wait_for_carrier,
)

NO_CODE = "audiopageprobe0c0ffee5a5a5"
TONE_HZ = 440.0
RECORD_RATE = 24000

CONNECT_JS = r"""
(() => {
  if (window.__pageProbeConnectLabel) return 'connecting:' + window.__pageProbeConnectLabel
  // The connect form is the one with the (optional) verification-code field;
  // the address field is its text input. Selecting by placeholder text breaks
  // on any UI language but Chinese.
  const form = [...document.querySelectorAll('form')]
    .find((f) => f.querySelector('input[type=password]'))
  if (!form) return 'no-connect-form'
  // `input[type=text]` does not match: React omits the default type
  // attribute, so select by the live property instead.
  const input = [...form.querySelectorAll('input')]
    .find((i) => i.type === 'text')
  if (!input) return 'no-address-field'
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set
  setter.call(input, %s)
  input.dispatchEvent(new Event('input', { bubbles: true }))
  const code = form.querySelector('input[type=password]')
  if (code) {
    setter.call(code, %s)
    code.dispatchEvent(new Event('input', { bubbles: true }))
  }
  const button = form.querySelector('button.btn-primary')
    || form.querySelector('button[type=submit]')
  if (!button) return 'no-connect-button'
  const label = (button.innerText || '').trim() || button.type
  window.__pageProbeConnectLabel = label
  button.click()
  return 'connecting:' + label
})()
"""

# A page opened on the LAN address is not the local machine, so it stops at
# the access gate before showing the connect form. Same selectors as
# tools/download_probe.py: React omits type=text, the gate is the form with
# the password field.
GATE_JS = r"""
(() => {
  const code = document.querySelector('input[type=password]');
  if (!code) return 'no-gate';
  const setter = Object.getOwnPropertyDescriptor(
    HTMLInputElement.prototype, 'value').set;
  setter.call(code, %s);
  code.dispatchEvent(new Event('input', { bubbles: true }));
  const form = code.closest('form') || document;
  const button = form.querySelector('button[type=submit]')
    || form.querySelector('button.btn-primary');
  if (!button || button.disabled) return 'no-gate-button';
  button.click();
  return 'submitted';
})()
"""


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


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


def write_tone(path: Path, seconds: float = 12.0) -> None:
    rate = 48000
    step = 2.0 * math.pi * TONE_HZ / rate
    frames = bytearray()
    for index in range(int(rate * seconds)):
        sample = int(0.25 * 32767 * math.sin(step * index))
        frames += struct.pack("<hh", sample, sample)
    with wave.open(str(path), "wb") as sink:
        sink.setnchannels(2)
        sink.setsampwidth(2)
        sink.setframerate(rate)
        sink.writeframes(bytes(frames))


def player_command() -> str | None:
    for name in ("pw-play", "paplay", "aplay"):
        path = shutil.which(name)
        if path:
            return path
    return None


def missing_tools() -> list[str]:
    return [name for name in ("pw-cli", "pw-dump", "pw-record")
            if shutil.which(name) is None]


def create_null_sink(name: str) -> int:
    """Creates a PipeWire null sink and returns its object id."""
    props = (
        "{ factory.name=support.null-audio-sink "
        f"node.name={name} node.description=\"moLink audio probe\" "
        "media.class=Audio/Sink object.linger=true "
        "audio.position=[FL,FR] }"
    )
    subprocess.run(["pw-cli", "create-node", "adapter", props],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline:
        dump = json.loads(subprocess.run(
            ["pw-dump"], check=True, capture_output=True, text=True,
            timeout=10).stdout or "[]")
        for entry in dump:
            info = entry.get("info") or {}
            properties = info.get("props") or {}
            if (properties.get("node.name") == name and
                    properties.get("media.class") == "Audio/Sink"):
                return int(entry["id"])
        time.sleep(0.1)
    raise RuntimeError(f"null sink {name} did not appear in pw-dump")


def destroy_sink(node_id: int | None) -> None:
    if node_id is None:
        return
    subprocess.run(["pw-cli", "destroy", str(node_id)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   timeout=10)


def analyze_pcm(samples: list[int], rate: int) -> dict:
    """RMS, peak and dominant frequency of a mono s16 buffer."""
    count = len(samples)
    if count == 0:
        return {"frames": 0, "peak": 0, "rms": 0.0, "frequency": 0.0}
    mean = sum(samples) / count
    centered = [value - mean for value in samples]
    peak = max(abs(value) for value in samples)
    rms = math.sqrt(sum(value * value for value in centered) / count)
    # Upward zero crossings with linear interpolation between samples: the
    # tone is a single sine, so the crossing period is its period. (A plain
    # autocorrelation picks the doubled period because a sine's correlation at
    # two periods is just as strong as at one.)
    crossings: list[float] = []
    for index in range(1, count):
        before = centered[index - 1]
        after = centered[index]
        if before < 0.0 <= after:
            crossings.append(index - 1 + (-before) / (after - before))
    if len(crossings) >= 2 and crossings[-1] > crossings[0]:
        frequency = (len(crossings) - 1) * rate / (crossings[-1] - crossings[0])
    else:
        frequency = 0.0
    return {
        "frames": count,
        "peak": peak,
        "rms": round(rms, 1),
        "frequency": round(frequency, 1),
    }


def read_wav(path: Path) -> tuple[list[int], int]:
    with wave.open(str(path), "rb") as source:
        rate = source.getframerate()
        channels = source.getnchannels()
        raw = source.readframes(source.getnframes())
    values = list(struct.unpack("<%dh" % (len(raw) // 2), raw))
    if channels > 1:
        values = values[::channels]
    return values, rate


class Host:
    def __init__(self, binary: str, web_root: str, workdir: Path,
                 bind: str = "127.0.0.1") -> None:
        self.binary = binary
        self.web_root = web_root
        self.workdir = workdir
        self.bind = bind
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
                "MOLINK_DIAG_DEBUG": "1",
            }
        )
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host", self.bind,
                "--port", str(self.port),
                "--quic-port", str(self.port + 1),
                "--tcp-data-port", str(self.port + 2),
                "--udp-port", str(self.port + 3),
                "--http3-port", str(self.port + 4),
                # A fixed default would collide with any other core running on
                # the machine and silently send the page back to the socket,
                # so each probe host takes its own WebTransport port.
                "--webtransport-port", str(free_port()),
                "--no-capture",
                "--no-input",
                "--no-clipboard",
                "--web-root", str(Path(self.web_root).resolve()),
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
            end = line.rfind("}")
            if start < 0 or end <= start:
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

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


def host_transport(logs: Path) -> str:
    """The carrier the page's session used, read from every host log.

    The page connects on a WebSocket and, when the host offers WebTransport
    and the origin is a secure context, opens a second session on it and
    closes the first. A host log with a WebTransport `session.connect` means
    the page changed carriers; anything else means it stayed on the socket.
    """
    lines: list[str] = []
    for path in sorted(logs.glob("molink-*.log"),
                       key=lambda p: p.stat().st_mtime):
        lines.extend(path.read_text(encoding="utf-8",
                                    errors="replace").splitlines())
    return session_transport(lines)


def transport_complaint(transport: str, required: bool) -> list[str]:
    """The failure a run owes when the page never took the WebTransport leg."""
    if required and transport != "webtransport":
        return ["the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"]
    return []


async def run(args: argparse.Namespace) -> int:
    if args.self_test:
        return self_test()
    if args.lan and args.require_webtransport:
        print("--require-webtransport cannot be combined with --lan: the LAN "
              "http origin is not a secure context and has no WebTransport "
              "API", file=sys.stderr)
        return 2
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

    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-page-"))
    print(f"workdir: {workdir}", flush=True)
    tone = workdir / "tone.wav"
    write_tone(tone)
    sink_name = f"molink_probe_audio_{os.getpid()}"
    recording = workdir / "browser-output.wav"
    sink_id: int | None = None
    recorder: subprocess.Popen | None = None
    play: subprocess.Popen | None = None
    chrome_proc: subprocess.Popen | None = None
    host = Host(args.core, args.web_root, workdir,
                bind="0.0.0.0" if args.lan else "127.0.0.1")
    failures: list[str] = []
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
        lan = ""
        if args.lan:
            for address in device.get("addresses") or []:
                if ":" in address or address.startswith("127."):
                    continue
                lan = address
                break
            if not lan:
                print("FAIL: the host published no LAN IPv4 address",
                      file=sys.stderr)
                return 2
            origin = f"http://{lan}:{host.port}/"
            print(f"page origin: {origin} (LAN HTTP, non-secure context)",
                  flush=True)

        play = subprocess.Popen([player, str(tone)],
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        await asyncio.sleep(0.5)

        recorder = subprocess.Popen(
            [
                "pw-record", "--target", sink_name,
                "-P", "{ stream.capture.sink = true }",
                "--rate", str(RECORD_RATE), "--channels", "1",
                "--format", "s16", str(recording),
            ],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        await asyncio.sleep(0.3)

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
        env = dict(os.environ)
        env["PULSE_SINK"] = sink_name
        chrome_args = [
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
        ]
        chrome_proc = subprocess.Popen(
            chrome_args,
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
                if target.get("type") == "page" and target.get("webSocketDebuggerUrl"):
                    return target
            return None

        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval(
                "document.readyState === 'complete'"),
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

        address = (f"{lan}:{host.port}" if args.lan
                   else f"127.0.0.1:{host.port}")

        if args.lan:
            await wait_for(
                lambda: cdp.eval(
                    "document.querySelector('input[type=password]') !== null"),
                "access gate", timeout=45,
            )
            submitted = await cdp.eval(GATE_JS % json.dumps(NO_CODE))
            if submitted != "submitted":
                raise RuntimeError(
                    f"the access gate did not accept the code: {submitted}")
            await wait_for(
                lambda: cdp.eval(
                    "document.querySelector('form') !== null &&"
                    " document.querySelector('canvas') === null"),
                "the home page after the gate", timeout=30,
            )
            print("page: passed the LAN access gate", flush=True)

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
        context = await cdp.eval(
            "(() => ({secure: window.isSecureContext,"
            " audioDecoder: typeof AudioDecoder,"
            " audioContext: typeof AudioContext}))()"
        )
        if isinstance(context, dict):
            print(
                "page context: secure=%s AudioDecoder=%s AudioContext=%s" % (
                    context.get("secure"), context.get("audioDecoder"),
                    context.get("audioContext")),
                flush=True,
            )
            if args.lan:
                check(context.get("secure") is False,
                      "the page runs in a non-secure context on LAN HTTP")
                check(context.get("audioDecoder") == "undefined",
                      "WebCodecs AudioDecoder is unavailable, so the page "
                      "falls back to PCM")
            else:
                check(context.get("secure") is True,
                      "the loopback page is a secure context")
                check(context.get("audioDecoder") == "function",
                      "WebCodecs AudioDecoder is available for Opus playback")
        else:
            check(False, "the page reported its browser context")

        row: dict = {}
        deadline = time.time() + args.timeout
        while time.time() < deadline:
            stats = http_json(host.port, "/api/stats", token=api_token)
            rows = stats.get("sessions") or []
            if len(rows) == 1 and int(rows[0].get("audio_packets") or 0) > 0:
                row = rows[0]
                break
            await asyncio.sleep(0.3)
        print(
            "page session audio: packets=%s bytes=%s kbps=%s" % (
                row.get("audio_packets"), row.get("audio_bytes"),
                row.get("audio_kbps")),
            flush=True,
        )
        packets = int(row.get("audio_packets") or 0)
        byte_count = int(row.get("audio_bytes") or 0)
        check(packets > 0,
              "the host sent audio packets to the page session")
        if packets > 0:
            average = byte_count / packets
            if args.lan:
                check(average > 500,
                      f"the host sends PCM packets to the LAN page "
                      f"(avg {average:.0f} B/packet)")
            else:
                check(average < 500,
                      f"the host sends Opus packets to the loopback page "
                      f"(avg {average:.0f} B/packet)")

        await asyncio.sleep(args.seconds)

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
    finally:
        if chrome_proc is not None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        if recorder is not None:
            recorder.terminate()
            try:
                recorder.wait(timeout=5)
            except subprocess.TimeoutExpired:
                recorder.kill()
        if play is not None and play.poll() is None:
            play.terminate()
        host.stop()
        destroy_sink(sink_id)

    try:
        if not recording.exists():
            print("FAIL: no browser output recording was written",
                  file=sys.stderr)
            return 1
        samples, rate = read_wav(recording)
        # The page connects and auto-starts audio within the first seconds;
        # the tail of the recording is the steady playback window.
        window = samples[-int(rate * 1.5):]
        analysis = analyze_pcm(window, rate)
        print(
            "browser output: %d frames @ %d Hz, peak %d, rms %.1f, tone %.1f Hz"
            % (analysis["frames"], rate, analysis["peak"], analysis["rms"],
               analysis["frequency"]),
            flush=True,
        )
        check(analysis["peak"] > 500 and analysis["rms"] > 80,
              "the browser wrote non-silent audio to the output sink")
        check(abs(analysis["frequency"] - TONE_HZ) <= 15,
              f"the browser output carries the {TONE_HZ:.0f} Hz host tone")
        if args.json:
            Path(args.json).write_text(json.dumps({
                "version": host.ready.get("version"),
                "audio_backend": audio_backend,
                "origin": origin,
                "page_context": context if isinstance(context, dict) else {},
                "session_audio_packets": row.get("audio_packets"),
                "session_audio_bytes": row.get("audio_bytes"),
                "transport": transport,
                "browser_output": analysis,
            }, indent=2, sort_keys=True) + "\n")
    finally:
        if not os.environ.get("MOLINK_PROBE_KEEP"):
            shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"AUDIO PAGE PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("AUDIO PAGE PROBE: PASS")
    return 0


def self_test() -> int:
    rate = RECORD_RATE
    frames = int(rate * 1.5)
    tone = [int(0.3 * 32767 * math.sin(2.0 * math.pi * TONE_HZ * i / rate))
            for i in range(frames)]
    quiet = [0 for _ in range(frames)]
    low_tone = [int(0.3 * 32767 * math.sin(2.0 * math.pi * 300.0 * i / rate))
                for i in range(frames)]
    ws_only = [
        "2026-12-20T05:30:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "proto=websocket",
        "2026-12-20T05:30:00.100+08:00 INFO session.open peer=127.0.0.1 "
        "session_id=AAA",
    ]
    with_wt = ws_only + [
        "2026-12-20T05:30:00.200+08:00 INFO session.connect peer=webtransport "
        "proto=webtransport",
        "2026-12-20T05:30:00.300+08:00 INFO session.open peer=webtransport "
        "session_id=BBB",
    ]
    checks = [
        (abs(analyze_pcm(tone, rate)["frequency"] - TONE_HZ) <= 15,
         "a 440 Hz tone is measured as 440 Hz"),
        (analyze_pcm(tone, rate)["rms"] > 1000,
         "a 440 Hz tone is not silent"),
        (analyze_pcm(quiet, rate)["rms"] == 0 and
         analyze_pcm(quiet, rate)["peak"] == 0,
         "silence measures as silent"),
        (abs(analyze_pcm(low_tone, rate)["frequency"] - 300.0) <= 15,
         "a 300 Hz tone is measured as 300 Hz"),
        (analyze_pcm([], rate)["frames"] == 0,
         "an empty buffer is handled"),
        (session_transport(ws_only) == "websocket",
         "a WebSocket-only host log reads as websocket"),
        (session_transport(with_wt) == "webtransport",
         "a host log with a WebTransport session.connect reads as webtransport"),
        (not transport_complaint("websocket", False),
         "a WebSocket run passes without --require-webtransport"),
        (any("WebSocket" in p
             for p in transport_complaint("websocket", True)),
         "--require-webtransport refuses a WebSocket run"),
        (not transport_complaint("webtransport", True),
         "--require-webtransport accepts a WebTransport run"),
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
    parser.add_argument("--seconds", type=float, default=3.0)
    parser.add_argument("--timeout", type=float, default=20.0)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=800)
    parser.add_argument("--json", default="",
                        help="write the numbers to this file")
    parser.add_argument("--lan", action="store_true",
                        help="open the page at the host's LAN IPv4 address "
                             "over plain HTTP, exercising the PCM fallback")
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on the socket)")
    parser.add_argument("--self-test", action="store_true",
                        help="exercise the recording analysis without hardware")
    args = parser.parse_args()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
