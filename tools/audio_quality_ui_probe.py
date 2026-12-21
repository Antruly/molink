#!/usr/bin/env python3
"""End-to-end proof that the settings page can change host audio quality.

`POST /api/settings?audio_quality=...` and the restart path were already
covered by `tools/audio_quality_probe.py` and
`tools/audio_quality_restart_probe.py`, but the settings page itself had no
control for it: the profile was reachable only by hand-crafted HTTP calls.
This probe drives the real web UI in headless Chrome against a real core:

  * open the local UI, open 偏好设置 -> 安全, find the 主机音频质量 select;
  * its initial choice matches the core default (`balanced`);
  * pick `low`; the page posts the setting, `/api/settings` answers `low`,
    the settings file carries exactly one `audio_quality=low` line and the
    select keeps showing `low` after the component refreshes from the reply;
  * reload the page and reopen the same tab: the select still shows `low`
    (it reads the saved value, not a local state copy);
  * pick `high` and back to `balanced`; each step is confirmed through
    `/api/settings` and the settings file, ending at the default;
  * when the host has loopback audio, the home page stats card shows the
    matching audio quality row (高 / 均衡 / 低), including after the reload.
    A host without audio prints a note and skips that check.

Usage:
  python3 tools/audio_quality_ui_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/audio_quality_ui_probe.py --core ... --json /tmp/quality-ui.json
  python3 tools/audio_quality_ui_probe.py --self-test

The probe opens `http://127.0.0.1` (a secure context) against a host that has
its own WebTransport port. After the settings checks it connects a real viewer
session from the same page, reads the carrier from the host diagnostic log,
prints it as `  transport webtransport|websocket` in the summary and writes it
to the JSON `transport` field. `--require-webtransport` fails a run that stayed
on the plain WebSocket.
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
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("audio_quality_ui_probe needs the 'websockets' package")


from audio_page_probe import (  # noqa: E402 - sys.path above
    CONNECT_JS,
    transport_complaint,
)
from drag_probe import (  # noqa: E402 - sys.path above
    Cdp,
    Core,
    find_chrome,
    session_transport,
    wait_for,
    wait_for_carrier,
)

OPEN_SETTINGS_JS = r"""
(() => {
  const button = document.querySelector('button[aria-label="偏好设置"]');
  if (!button) return 'no-settings-button';
  button.click();
  return 'opened';
})()
"""

SELECT_STATE_JS = r"""
(() => {
  const select = document.querySelector('select[aria-label="主机音频质量"]');
  if (!select) return null;
  return {
    value: select.value,
    options: [...select.options].map((o) => o.value),
  };
})()
"""

CHANGE_SELECT_JS = r"""
(() => {
  const select = document.querySelector('select[aria-label="主机音频质量"]');
  if (!select) return 'no-select';
  const setter = Object.getOwnPropertyDescriptor(
    HTMLSelectElement.prototype, 'value').set;
  setter.call(select, %s);
  select.dispatchEvent(new Event('change', { bubbles: true }));
  return select.value;
})()
"""


def get_json(port: int, path: str, token: str = "") -> dict:
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


def quality_lines(core: Core) -> list[str]:
    settings = core.config / "settings"
    return [
        line
        for line in settings.read_text(encoding="utf-8").splitlines()
        if line.startswith("audio_quality=")
    ]


async def open_settings(cdp: Cdp) -> None:
    await wait_for(
        lambda: cdp.eval(
            "document.querySelector('button[aria-label=\"偏好设置\"]') !== null"
        ),
        "the home header settings button", timeout=30,
    )
    state = await cdp.eval(OPEN_SETTINGS_JS)
    if state != "opened":
        raise RuntimeError(f"could not open settings: {state}")
    clicked = await wait_for(
        lambda: cdp.eval(
            "(() => { const b = [...document.querySelectorAll('nav button')]"
            ".find((n) => (n.textContent || '').trim() === '安全');"
            " if (!b) return null; b.click(); return true; })()"
        ),
        "the security settings tab", timeout=15,
    )
    await wait_for(
        lambda: cdp.eval(
            "document.querySelector("
            "'select[aria-label=\"主机音频质量\"]') !== null"
        ),
        "the host audio quality select", timeout=15,
    )


STATS_QUALITY_JS = r"""
(() => {
  const row = document.querySelector('[data-metric="音频质量"]');
  if (!row) return null;
  const value = row.children[1];
  return value ? (value.textContent || '').trim() : null;
})()
"""


async def select_quality(cdp: Cdp, quality: str) -> str:
    return await cdp.eval(CHANGE_SELECT_JS % json.dumps(quality))


def self_test() -> int:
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


async def run(args: argparse.Namespace) -> int:
    if args.self_test:
        return self_test()
    workdir = Path(tempfile.mkdtemp(prefix="molink-audio-quality-ui-"))
    print(f"workdir: {workdir}", flush=True)
    core = Core(
        args.core,
        str(Path(args.web_root).resolve()),
        workdir,
        args.code,
        extra_args=["--no-capture", "--no-input", "--no-clipboard"],
    )
    result: dict = {"steps": [], "failures": [], "transport": ""}

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    chrome_proc = None
    try:
        core.start(require_input=False)
        token = core.ready.get("token", "")
        if not token:
            sys.exit("the ready line carried no session token")
        origin = core.ui_url
        print(f"viewer url: {origin}", flush=True)
        stats_audio = get_json(core.port, "/api/stats", token).get("audio") or {}
        audio_available = stats_audio.get("available") is True
        if not audio_available:
            print("note: stats card audio quality row not exercised "
                  "(host audio is unavailable on this machine)", flush=True)

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
        env = dict(os.environ)
        env["DISPLAY"] = env.get("DISPLAY", ":99")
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
            lambda: cdp.eval(
                "document.readyState === 'complete' &&"
                " document.querySelector('button[aria-label=\\\"偏好设置\\\"]')"
                " !== null"
            ),
            "the local home page", timeout=45,
        )

        # The live host status card must be mounted on the local home page
        # whether or not this machine has a sound server. Without this check
        # the probe only notices a missing card on hosts with audio; CI has
        # none, so a page redesign that stopped mounting the card (0.12.540
        # dropped the old per-session one) would pass here on a skip.
        async def stats_panel_ready() -> bool:
            labels = await cdp.eval(
                "(() => [...document.querySelectorAll('[data-metric]')]"
                ".map((el) => el.getAttribute('data-metric')))()"
            ) or []
            return "采集帧率" in labels and "会话（认证/全部）" in labels

        try:
            await wait_for(stats_panel_ready,
                           "the live host status card", timeout=15)
            ok("the live host status card is mounted with its metrics")
        except Exception as error:  # noqa: BLE001 - reported as failure
            fail(f"the live host status card is missing: {error}")

        await open_settings(cdp)
        state = await cdp.eval(SELECT_STATE_JS)
        if not state:
            raise RuntimeError("the audio quality select vanished")
        if state.get("options") != ["high", "balanced", "low"]:
            fail(f"select offers {state.get('options')!r} instead of "
                 "high/balanced/low")
        if state.get("value") != "balanced":
            fail(f"initial select shows {state.get('value')!r}, not balanced")
        ok("the settings page shows the host audio quality select "
           "(default balanced)")

        async def expect_stats_quality(quality: str, title: str) -> None:
            if not audio_available:
                return
            label = {"high": "高", "balanced": "均衡", "low": "低"}[quality]

            async def stats_matches() -> bool:
                return await cdp.eval(STATS_QUALITY_JS) == label

            try:
                await wait_for(
                    stats_matches,
                    f"{title}: the stats card shows audio quality {label}",
                    timeout=10,
                )
            except Exception as error:  # noqa: BLE001 - reported as failure
                fail(f"{title}: the stats card audio quality did not settle "
                     f"on {label} ({error})")
                return
            ok(f"{title}: the stats card shows audio quality {label}")

        async def expect_quality(quality: str, title: str) -> None:
            chosen = await select_quality(cdp, quality)
            if chosen != quality:
                fail(f"{title}: the select did not take {quality} ({chosen})")
                return
            deadline = time.time() + 8
            last = None
            while time.time() < deadline:
                last = get_json(core.port, "/api/settings", token).get(
                    "audio_quality")
                if last == quality and quality_lines(core) == [
                    f"audio_quality={quality}"
                ]:
                    break
                await asyncio.sleep(0.15)
            if last != quality:
                fail(f"{title}: /api/settings reports audio_quality="
                     f"{last!r}, not {quality!r}")
            elif quality_lines(core) != [f"audio_quality={quality}"]:
                fail(f"{title}: settings file has {quality_lines(core)!r}")
            else:
                ok(f"{title}: /api/settings and the settings file both "
                   f"carry audio_quality={quality}")
            await wait_for(
                lambda: cdp.eval(
                    "(() => { const s = document.querySelector("
                    "'select[aria-label=\"主机音频质量\"]');"
                    " return s !== null && s.value === %s; })()"
                    % json.dumps(quality)
                ),
                f"{title}: the select settles on {quality}", timeout=8,
            )
            await expect_stats_quality(quality, title)

        await expect_quality("low", "low")
        await expect_quality("high", "high")

        # Reload: the page must read the stored value from the core rather
        # than keeping a local state choice.
        await cdp.send("Page.reload", {})
        await wait_for(
            lambda: cdp.eval(
                "document.readyState === 'complete' &&"
                " document.querySelector('button[aria-label=\"偏好设置\"]')"
                " !== null"
            ),
            "the reloaded home page", timeout=45,
        )
        await open_settings(cdp)
        reloaded = await cdp.eval(SELECT_STATE_JS)
        if reloaded and reloaded.get("value") == "high":
            ok("after a page reload the select still shows the saved high")
        else:
            fail(f"after a page reload the select shows "
                 f"{(reloaded or {}).get('value')!r}, not high")
        await expect_stats_quality("high", "after reload")

        await expect_quality("balanced", "restore balanced")

        check = await cdp.eval(
            "(() => { const s = document.querySelector("
            "'select[aria-label=\"主机音频质量\"]');"
            " return s ? s.value : null; })()"
        )
        if check == "balanced":
            ok("the settings page leaves the host back on balanced")
        else:
            fail(f"final select value {check!r}, not balanced")

        # The settings page alone has no viewer session, so bring one up from
        # the same page: only then does the host log carry a session.connect
        # whose carrier the probe can judge.
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval(
                "document.readyState === 'complete' &&"
                " document.querySelector('button[aria-label=\"偏好设置\"]')"
                " !== null"
            ),
            "the home page before connecting", timeout=45,
        )

        async def connect_step():
            value = await cdp.eval(
                CONNECT_JS % (
                    json.dumps(f"127.0.0.1:{core.port}"),
                    json.dumps(args.code),
                )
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

        transport = await wait_for_carrier(core.logs)
        result["transport"] = transport
        print(f"  transport {transport}", flush=True)
        if transport not in ("websocket", "webtransport"):
            fail("the host log recorded no viewer session")
        for complaint in transport_complaint(transport,
                                             args.require_webtransport):
            fail(complaint)
    except Exception as error:  # noqa: BLE001 - reported in the verdict
        fail(f"{type(error).__name__}: {error}")
    finally:
        if chrome_proc is not None and chrome_proc.poll() is None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        core.stop()

    if args.json:
        Path(args.json).write_text(
            json.dumps(result, indent=2, sort_keys=True) + "\n")
    if result["failures"]:
        print("AUDIO QUALITY UI PROBE: FAIL", file=sys.stderr)
        return 1
    print("AUDIO QUALITY UI PROBE: PASS")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--code", default="uiqualityprobe0000000000000000")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=900)
    parser.add_argument("--json", default=None)
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on the socket)")
    parser.add_argument("--self-test", action="store_true",
                        help="exercise the transport verdict without a browser")
    args = parser.parse_args()
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
