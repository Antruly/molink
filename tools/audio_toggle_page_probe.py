#!/usr/bin/env python3
"""End-to-end proof that the toolbar speaker button stops and resumes the
host audio subscription.

`tools/audio_page_probe.py` proved a real page plays the host loopback out of
Chrome, and `tools/audio_quality_probe.py` / `audio_lifecycle_probe.py` proved
the host stops sending when a viewer unsubscribes. Neither covered the user
path between the two: the speaker button in the session toolbar
(`frontend/src/components/SessionView.tsx` `toggleAudio`), which sends
`{"type":"audio","action":"stop"}` and later `{"type":"audio","action":"start"}`
on the same session, and the page's player teardown/rebuild around it. A
button that only flips its own icon would leave the host sending audio to a
closed player, or a resumed subscription would stay silent if the player did
not come back.

This probe starts a real host (`--no-capture`), plays a 440 Hz tone into the
default output, opens the real web UI in headless Chrome on a private PipeWire
null sink, connects, and then clicks the speaker button twice:

  * before the click: the output monitor carries the 440 Hz tone and
    `/api/stats.audio.listeners` is 1;
  * after the first click: the button reports `aria-pressed=false` and the
    label switches to the enable wording, `/api/stats.audio.listeners` drops to
    0, the session's `audio_packets` stops growing, and the output monitor is
    silent (the player really stopped, not just muted by a gain of zero);
  * after the second click: the button reports `aria-pressed=true` again,
    `listeners` is back to 1, `audio_packets` grows again on the same session
    (no reconnect, the page's JS marker is still there) and the output monitor
    carries the 440 Hz tone again.

Exit codes: 0 pass, 2 no audio loopback or missing tools/player, 1 failure.

The probe reads the host diagnostic log for the carrier the page used and
writes it to the JSON `transport` field; `--require-webtransport` fails a run
that stayed on the WebSocket.

Usage:
  python3 tools/audio_toggle_page_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/audio_toggle_page_probe.py --core ... --json /tmp/toggle.json
  python3 tools/audio_toggle_page_probe.py --self-test
"""

from __future__ import annotations

import argparse
import asyncio
import json
import math
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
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
from audio_quality_page_probe import (  # noqa: E402
    page_session,
    record_window,
    steady_analysis,
)
from drag_probe import Cdp, find_chrome, wait_for, wait_for_carrier  # noqa: E402

# The zh-CN locale is forced on the page before connecting, so the speaker
# button's tooltip is one of these two texts (the live profile/backend hints
# follow after the " · " separator).
DISABLE_LABEL = "关闭远程声音"
ENABLE_LABEL = "开启远程声音"
WINDOW_SECONDS = 1.5
# The tone reaches the page at rms ~4600 / peak ~6700 (audio_page_probe);
# silence on the sink monitor is all zeros. These bounds leave a wide margin
# on both sides while still rejecting a merely-lowered gain.
TONE_MIN_PEAK = 500
TONE_MIN_RMS = 80
SILENT_MAX_PEAK = 300
SILENT_MAX_RMS = 30

# The toolbar starts collapsed behind a "快捷操作" opener, so locate the
# speaker button the same way audio_quality_page_probe does: look for a button
# whose tooltip names remote audio, opening the quick actions if needed.
AUDIO_BUTTON_JS = r"""
(() => {
  const labelOf = (el) =>
    ((el.getAttribute('title') || '') + ' ' +
     (el.getAttribute('aria-label') || '')).trim();
  const find = () =>
    Array.from(document.querySelectorAll('button'))
      .find((el) => labelOf(el).includes('远程声音'));
  let found = find();
  if (!found) {
    const opener = Array.from(document.querySelectorAll('button'))
      .find((el) => (el.getAttribute('title') || '') === '快捷操作');
    if (opener) opener.click();
    found = find();
  }
  if (!found) return null;
  return {pressed: found.getAttribute('aria-pressed'),
          label: (found.getAttribute('title') || '').trim()};
})()
"""

CLICK_AUDIO_JS = r"""
(() => {
  const labelOf = (el) =>
    ((el.getAttribute('title') || '') + ' ' +
     (el.getAttribute('aria-label') || '')).trim();
  const find = () =>
    Array.from(document.querySelectorAll('button'))
      .find((el) => labelOf(el).includes('远程声音'));
  let found = find();
  if (!found) {
    const opener = Array.from(document.querySelectorAll('button'))
      .find((el) => (el.getAttribute('title') || '') === '快捷操作');
    if (opener) opener.click();
    found = find();
  }
  if (!found) return 'no-audio-button';
  found.click();
  return 'clicked';
})()
"""


def is_tone(analysis: dict) -> bool:
    """The monitor carries the host's 440 Hz tone, not silence or another tone."""
    return (analysis["peak"] > TONE_MIN_PEAK
            and analysis["rms"] > TONE_MIN_RMS
            and abs(analysis["frequency"] - TONE_HZ) <= 15)


def is_silence(analysis: dict) -> bool:
    """The monitor is quiet: no tone and no audible residue."""
    return (analysis["peak"] <= SILENT_MAX_PEAK
            and analysis["rms"] <= SILENT_MAX_RMS)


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

    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-toggle-"))
    print(f"workdir: {workdir}", flush=True)
    tone = workdir / "tone.wav"
    write_tone(tone, seconds=45.0)
    sink_name = f"molink_probe_toggle_{os.getpid()}"
    sink_id: int | None = None
    play: subprocess.Popen | None = None
    chrome_proc: subprocess.Popen | None = None
    host = Host(args.core, args.web_root, workdir)
    failures: list[str] = []
    result: dict = {"phases": {}, "failures": failures}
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
        # navigated, it is gone and the two clicks would not be on one session.
        await cdp.eval("window.__probeToggle = 1; true")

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

        def snapshot() -> tuple[dict, dict]:
            current, audio = page_session(host.port, api_token)
            return (current[0] if len(current) == 1 else {}), audio

        def recorded(name: str, label: str) -> dict:
            path = workdir / name
            record_window(sink_name, path, WINDOW_SECONDS)
            samples, rate = read_wav(path)
            steady = steady_analysis(samples, rate)
            analysis = {
                "frames": len(samples),
                "rate": rate,
                "peak": steady["peak"],
                "rms": steady["rms"],
                "frequency": steady["frequency"],
                "blocks": steady["blocks"],
            }
            print(
                "%s: browser %d frames @ %d Hz, peak %d, rms %.1f "
                "(median over %d blocks), tone %.1f Hz"
                % (label, analysis["frames"], rate, analysis["peak"],
                   analysis["rms"], steady["blocks"], analysis["frequency"]),
                flush=True,
            )
            return analysis

        async def button_state():
            return await cdp.eval(AUDIO_BUTTON_JS)

        async def wait_button(pressed: str, timeout: float = 8.0):
            deadline = time.monotonic() + timeout
            last = None
            while time.monotonic() < deadline:
                state = await button_state()
                if isinstance(state, dict):
                    last = state
                    if state.get("pressed") == pressed:
                        return state
                await asyncio.sleep(0.1)
            return last

        async def wait_listeners(want: int, timeout: float = 8.0) -> dict:
            deadline = time.monotonic() + timeout
            audio: dict = {}
            while time.monotonic() < deadline:
                _, audio = snapshot()
                if int(audio.get("listeners") or 0) == want:
                    return audio
                await asyncio.sleep(0.1)
            return audio

        # --- before any click: the page is subscribed and playing the tone ---
        before = recorded("on-before.wav", "before toggle")
        row, audio = snapshot()
        state = await wait_button("true")
        label = (state or {}).get("label", "")
        print(
            "before click: button pressed=%s label=%r listeners=%s packets=%s"
            % ((state or {}).get("pressed"), label,
               audio.get("listeners"), row.get("audio_packets")),
            flush=True,
        )
        result["phases"]["before"] = {
            "browser_output": before, "stats_audio": audio,
            "button": state, "audio_packets": row.get("audio_packets"),
        }
        check(is_tone(before), "before the toggle the page plays the 440 Hz tone")
        check(int(audio.get("listeners") or 0) == 1,
              "before the toggle the host has one audio listener "
              f"(listeners={audio.get('listeners')})")
        check(DISABLE_LABEL in label
              and (state or {}).get("pressed") == "true",
              f"before the toggle the speaker button shows it is on ({label!r})")

        # --- first click: off ---
        clicked = await cdp.eval(CLICK_AUDIO_JS)
        check(clicked == "clicked",
              "the speaker button could be clicked to switch audio off")
        state = await wait_button("false")
        label = (state or {}).get("label", "")
        check((state or {}).get("pressed") == "false"
              and ENABLE_LABEL in label,
              f"after the first click the button reports off ({label!r})")
        audio = await wait_listeners(0)
        listeners_off = int(audio.get("listeners") or 0)
        print(
            "after click off: button pressed=%s label=%r listeners=%s"
            % ((state or {}).get("pressed"), label, listeners_off),
            flush=True,
        )
        check(listeners_off == 0,
              "the host dropped the audio subscription after the click "
              f"(listeners={listeners_off})")

        # The host must stop sending to this session, not merely lower a
        # gain: sample the counter across a window longer than several packets.
        await asyncio.sleep(0.3)
        quiet_a, _ = snapshot()
        await asyncio.sleep(1.2)
        quiet_b, _ = snapshot()
        packets_a = int(quiet_a.get("audio_packets") or 0)
        packets_b = int(quiet_b.get("audio_packets") or 0)
        check(packets_b == packets_a,
              "the host stopped sending audio packets to the page "
              f"({packets_a} -> {packets_b})")
        silent = recorded("off.wav", "while off")
        result["phases"]["off"] = {
            "browser_output": silent, "stats_audio": audio,
            "button": state, "packets_before": packets_a,
            "packets_after": packets_b,
        }
        check(is_silence(silent),
              "the output sink is silent while the toggle is off "
              f"(peak {silent['peak']}, rms {silent['rms']})")

        # --- second click: on again ---
        clicked = await cdp.eval(CLICK_AUDIO_JS)
        check(clicked == "clicked",
              "the speaker button could be clicked to switch audio back on")
        state = await wait_button("true")
        label = (state or {}).get("label", "")
        check((state or {}).get("pressed") == "true"
              and DISABLE_LABEL in label,
              f"after the second click the button reports on ({label!r})")
        audio = await wait_listeners(1)
        listeners_on = int(audio.get("listeners") or 0)
        check(listeners_on == 1,
              "the host re-subscribed the page after the second click "
              f"(listeners={listeners_on})")

        resuming, _ = snapshot()
        packets_before = int(resuming.get("audio_packets") or 0)
        deadline = time.monotonic() + 6.0
        while time.monotonic() < deadline:
            row, _ = snapshot()
            if int(row.get("audio_packets") or 0) > packets_before:
                break
            await asyncio.sleep(0.1)
        await asyncio.sleep(0.4)
        after = recorded("on-after.wav", "after toggling back on")
        row, audio = snapshot()
        packets_after = int(row.get("audio_packets") or 0)
        print(
            "after click on: button pressed=%s label=%r listeners=%s "
            "packets %s -> %s"
            % ((state or {}).get("pressed"), label,
               audio.get("listeners"), packets_before, packets_after),
            flush=True,
        )
        result["phases"]["on"] = {
            "browser_output": after, "stats_audio": audio,
            "button": state, "packets_before": packets_before,
            "packets_after": packets_after,
        }
        check(is_tone(after),
              "after toggling back on the page plays the 440 Hz tone again")
        check(packets_after > packets_before,
              "the host resumed sending audio packets to the session "
              f"(+{packets_after - packets_before})")
        check(int(audio.get("listeners") or 0) == 1,
              "the host still has exactly one audio listener after the resume "
              f"(listeners={audio.get('listeners')})")

        marker = await cdp.eval("typeof window.__probeToggle !== 'undefined'")
        check(marker is True,
              "the same page object stayed connected through both clicks")
        final_rows, _ = page_session(host.port, api_token)
        same_session = (
            len(final_rows) == 1
            and (not session_name
                 or (final_rows[0].get("session") or "") == session_name)
        )
        check(same_session,
              "both toggles stayed on the host's one page session")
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
        print(f"AUDIO TOGGLE PAGE PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("AUDIO TOGGLE PAGE PROBE: PASS")
    return 0


def self_test() -> int:
    rate = RECORD_RATE
    frames = int(rate * 1.5)

    def tone(hz: float, amplitude: float = 0.3) -> list[int]:
        return [int(amplitude * 32767
                    * math.sin(2.0 * math.pi * hz * index / rate))
                for index in range(frames)]

    def measured(samples: list[int]) -> dict:
        steady = steady_analysis(samples, rate)
        return {"peak": steady["peak"], "rms": steady["rms"],
                "frequency": steady["frequency"], "blocks": steady["blocks"]}

    loud = measured(tone(TONE_HZ))
    quiet = measured([0] * frames)
    other = measured(tone(300.0))
    checks = [
        (is_tone(loud), "a 440 Hz tone measures as the host tone"),
        (not is_silence(loud), "a 440 Hz tone is not silence"),
        (is_silence(quiet), "digital silence measures as silent"),
        (not is_tone(quiet), "digital silence is not the host tone"),
        (not is_tone(other), "a 300 Hz tone is not the 440 Hz host tone"),
        (not is_silence(other), "a 300 Hz tone is not silence"),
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
                        help="write the measurements to this file")
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on the socket)")
    parser.add_argument("--self-test", action="store_true",
                        help="exercise the silence/tone classification "
                             "without hardware")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
