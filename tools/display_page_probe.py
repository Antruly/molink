#!/usr/bin/env python3
"""End-to-end proof that the session toolbar's monitor selector switches the
host display and the page follows.

`tools/display_probe.py` covers the protocol (two viewers, broadcast, keyframe
and hotplug fallback) but stops at the wire. The user path is the `<select
aria-label="显示器">` in the quick toolbar (`frontend/src/components/
SessionView.tsx`): it appears only when `welcome.displays` has more than one
monitor and sends `{"type":"display","index":N}`; the canvas then has to follow
the host's new capture size. A selector that renders the second monitor's name
but never sends the message, or a page that keeps painting the old size after
the ack, is invisible to the protocol probe.

This probe starts a real host with `--no-capture --synthetic-displays 2`
(two differently sized monitors, 640x360 and 560x320), opens the real web UI in
headless Chrome, connects, opens the quick toolbar, and drives the selector:

  * before the switch: two options, value "0", host `/api/stats.display`
    reports current 0 / 640x360 and the canvas is 640x360; the live host
    status card on the home page lists both monitors with the primary and
    captured one marked;
  * select the second monitor: the host switches to current 1 / 560x320, the
    selector reads "1" and the canvas becomes 560x320;
  * select the first monitor again: everything returns to 0 / 640x360 on the
    same page object and the host's single session;
  * switch back to the second monitor and unplug it through the synthetic
    hotplug file: the host falls back to the primary (640x360), the page
    canvas follows and the selector disappears because only one monitor is
    left; plugging it back in brings the selector back with both options;
  * a second protocol viewer switches the shared display to monitor 1 and
    back: the page's selector and canvas follow the host's `display`
    broadcast without any local input, the page keeps its own host-side
    session, and only the page session remains after the second viewer
    disconnects;
  * resize the monitors through the same hotplug file (`2 720x420`, then
    `2 700x400` and `2 680x400` on the selected second monitor): the count
    stays two, the selector keeps its selection, `/api/stats` lists the new
    geometry, the canvas follows the captured monitor and a second viewer
    sees the broadcast with `reason=resize`;
  * rotate the monitors (`2 680x400 rot=90`): a quarter turn swaps the width
    and height, the selector keeps monitor 1, the canvas follows the rotated
    mode and the broadcast says `reason=rotate` rather than `resize`.

Usage:
  python3 tools/display_page_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/display_page_probe.py --core ... --json /tmp/display-page.json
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
    free_port,
    http_json,
    wait_for_host,
    write_settings,
)
from display_probe import Viewer  # noqa: E402
from drag_probe import (  # noqa: E402
    Cdp,
    find_chrome,
    session_transport,
    wait_for,
    wait_for_carrier,
)

# zh-CN locale is forced before connecting; the selector is labelled by
# `session.display` and each option shows the host's monitor name.
SELECT_JS = r"""
(() => {
  const find = () =>
    document.querySelector('select[aria-label="显示器"]');
  let select = find();
  if (!select) {
    const opener = Array.from(document.querySelectorAll('button'))
      .find((el) => (el.getAttribute('title') || '') === '快捷操作');
    if (opener) opener.click();
    select = find();
  }
  if (!select) return null;
  return {
    value: select.value,
    options: Array.from(select.options).map((option) => ({
      value: option.value,
      text: (option.textContent || '').trim(),
    })),
  };
})()
"""

CHOOSE_JS = r"""
(() => {
  const select = document.querySelector('select[aria-label="显示器"]');
  if (!select) return 'no-select';
  const value = %s;
  const setter = Object.getOwnPropertyDescriptor(
    HTMLSelectElement.prototype, 'value').set;
  setter.call(select, value);
  select.dispatchEvent(new Event('input', { bubbles: true }));
  select.dispatchEvent(new Event('change', { bubbles: true }));
  return 'dispatched';
})()
"""

CANVAS_JS = r"""
(() => {
  const canvas = document.querySelector('canvas');
  if (!canvas) return null;
  return { width: canvas.width, height: canvas.height };
})()
"""

# The live host status card on the local home page lists the monitors the
# host exposes; it is the only place on the home page where a host with two
# screens says so and which one is being captured.
DISPLAY_CARD_JS = r"""
(() => {
  const list = document.querySelector('[data-display-list]');
  if (!list) return null;
  return {
    text: (list.textContent || '').trim(),
    items: Array.from(list.querySelectorAll('[data-display-index]')).map((el) => ({
      index: el.getAttribute('data-display-index'),
      current: el.getAttribute('data-display-current'),
      text: (el.textContent || '').trim(),
    })),
  };
})()
"""


class DisplayHost:
    """Core with two synthetic monitors and the real web root."""

    def __init__(self, binary: str, web_root: str, workdir: Path) -> None:
        self.binary = binary
        self.web_root = web_root
        self.workdir = workdir
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"
        self.hotplug_file = workdir / "hotplug"

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
                "MOLINK_SYNTHETIC_HOTPLUG_FILE": str(self.hotplug_file),
            }
        )
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host", "127.0.0.1",
                "--port", str(self.port),
                "--quic-port", str(self.port + 1),
                "--tcp-data-port", str(self.port + 2),
                "--udp-port", str(self.port + 3),
                "--http3-port", str(self.port + 4),
                # A fixed default would collide with any other core running
                # on the machine and silently send the page back to the
                # socket, so this host takes its own WebTransport port.
                "--webtransport-port", str(free_port()),
                "--no-capture",
                "--synthetic-displays", "2",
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
                candidate = json.loads(line[start:end + 1])
            except ValueError:
                continue
            if candidate.get("event") == "ready":
                self.ready = candidate
                break
        if not self.ready:
            self.stop()
            sys.exit("core never printed its ready line")

    def diag_log(self) -> Path:
        files = sorted(self.logs.glob("molink-*.log"),
                       key=lambda p: p.stat().st_mtime)
        if not files:
            sys.exit("the core wrote no diagnostic log")
        return files[-1]

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


def display_block(port: int, token: str) -> tuple[dict, dict]:
    stats = http_json(port, "/api/stats", token=token)
    return stats.get("display") or {}, stats


def as_int(value) -> int:
    try:
        return int(value)
    except (TypeError, ValueError):
        return -1


def transport_complaint(transport: str, required: bool) -> list[str]:
    """The failure a run owes when the page never took the WebTransport leg.

    The selector and canvas checks would pass just as well over the
    compatibility WebSocket. When a job requires the modern carrier, a host
    log without a WebTransport session.connect has to fail instead of quietly
    covering only the fallback path.
    """
    if required and transport != "webtransport":
        return ["the page stayed on the WebSocket; the host log has no "
                "WebTransport session.connect"]
    return []


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-display-page-"))
    print(f"workdir: {workdir}", flush=True)
    chrome_proc: subprocess.Popen | None = None
    host = DisplayHost(args.core, args.web_root, workdir)
    failures: list[str] = []
    result: dict = {"phases": {}, "failures": failures}

    def check(condition: bool, title: str) -> bool:
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures.append(title)
            print(f"FAIL: {title}", file=sys.stderr, flush=True)
        return condition

    try:
        host.start()
        if not wait_for_host(host.port, time.time() + 30):
            raise RuntimeError("host did not answer /healthz")
        device = http_json(host.port, "/api/device")
        api_token = device.get("token", "")
        origin = host.ready.get("ui_url") or f"http://127.0.0.1:{host.port}/"

        chrome = find_chrome(args.chrome)
        profile = workdir / "chrome-profile"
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

        async def wait_card(count: int, timeout: float = 15.0):
            deadline = time.monotonic() + timeout
            card = None
            while time.monotonic() < deadline:
                card = await cdp.eval(DISPLAY_CARD_JS)
                items = (card or {}).get("items") or []
                if (
                    isinstance(card, dict)
                    and len(items) == count
                    and f"显示器 {count} 块" in (card.get("text") or "")
                ):
                    return card
                await asyncio.sleep(0.2)
            return card

        card = await wait_card(2)
        print(f"summary card displays: {card}", flush=True)
        result["phases"]["card"] = {"card": card}
        items = (card or {}).get("items") or []
        check(
            isinstance(card, dict)
            and "显示器 2 块" in (card.get("text") or "")
            and [item.get("text") for item in items]
            == ["#0 640×360 · 主屏", "#1 560×320"]
            and [item.get("current") for item in items] == ["1", "0"],
            "the live status card lists both monitors and marks the primary "
            f"and current one ({card})",
        )

        clicked = await wait_for(connect_step, "address field", timeout=45)
        print(f"page: submitted connect ({clicked})", flush=True)
        await wait_for(
            lambda: cdp.eval("document.querySelector('canvas') !== null"),
            "the session view", timeout=45,
        )
        await cdp.eval("window.__probeDisplay = 1; true")
        print("page: connected to the host", flush=True)

        async def selector_state():
            return await cdp.eval(SELECT_JS)

        state = await wait_for(selector_state, "the monitor selector",
                               timeout=15)
        print(f"selector: {state}", flush=True)

        async def wait_display(current: int, width: int, height: int,
                               canvas: tuple[int, int],
                               timeout: float = 10.0):
            deadline = time.monotonic() + timeout
            block: dict = {}
            stats: dict = {}
            sel = None
            shape = None
            while time.monotonic() < deadline:
                block, stats = display_block(host.port, api_token)
                sel = await selector_state()
                shape = await cdp.eval(CANVAS_JS)
                if (
                    as_int(block.get("current")) == current
                    and int(block.get("width") or 0) == width
                    and int(block.get("height") or 0) == height
                    and isinstance(sel, dict)
                    and str(sel.get("value")) == str(current)
                    and isinstance(shape, dict)
                    and int(shape.get("width") or 0) == canvas[0]
                    and int(shape.get("height") or 0) == canvas[1]
                ):
                    return block, stats, sel, shape
                await asyncio.sleep(0.15)
            return block, stats, sel, shape

        # --- before the switch ---
        block, stats = display_block(host.port, api_token)
        shape = await cdp.eval(CANVAS_JS)
        options = (state or {}).get("options") or []
        result["phases"]["before"] = {
            "selector": state, "display": block, "canvas": shape,
        }
        check(isinstance(state, dict) and int(block.get("count") or 0) == 2,
              "the host advertises two monitors "
              f"(count={block.get('count')})")
        check(len(options) == 2
              and [o.get("text") for o in options]
              == ["Synthetic 1", "Synthetic 2"],
              "the toolbar selector lists both monitors "
              f"({[o.get('text') for o in options]})")
        check(str((state or {}).get("value")) == "0"
              and int(block.get("current") or 0) == 0
              and int(block.get("width") or 0) == 640
              and int(block.get("height") or 0) == 360,
              "before the switch the page and host are on monitor 0 "
              f"(display={block.get('current')} {block.get('width')}x"
              f"{block.get('height')}, select={(state or {}).get('value')})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 640
              and int(shape.get("height") or 0) == 360,
              "before the switch the canvas is 640x360 "
              f"({shape})")

        # --- switch to the second monitor through the toolbar ---
        chosen = await cdp.eval(CHOOSE_JS % json.dumps("1"))
        check(chosen == "dispatched",
              f"the toolbar selector could be set to monitor 1 ({chosen!r})")
        block, stats, sel, shape = await wait_display(1, 560, 320, (560, 320))
        print(
            "after choosing 1: display current=%s %sx%s, select=%s, "
            "canvas=%s" % (block.get("current"), block.get("width"),
                           block.get("height"), (sel or {}).get("value"),
                           shape),
            flush=True,
        )
        result["phases"]["second"] = {
            "selector": sel, "display": block, "canvas": shape,
        }
        check(as_int(block.get("current")) == 1,
              "the host switched to monitor 1 "
              f"(current={block.get('current')})")
        check(int(block.get("width") or 0) == 560
              and int(block.get("height") or 0) == 320,
              "the host capture follows the second monitor (560x320, got "
              f"{block.get('width')}x{block.get('height')})")
        check(isinstance(sel, dict) and str(sel.get("value")) == "1"
              and len(sel.get("options") or []) == 2,
              "the selector shows monitor 1 and keeps both options "
              f"(value={(sel or {}).get('value')})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 560
              and int(shape.get("height") or 0) == 320,
              "the page canvas resized to the second monitor (560x320, got "
              f"{shape})")

        # --- switch back ---
        chosen = await cdp.eval(CHOOSE_JS % json.dumps("0"))
        check(chosen == "dispatched",
              f"the toolbar selector could be set back to monitor 0 ({chosen!r})")
        block, stats, sel, shape = await wait_display(0, 640, 360, (640, 360))
        print(
            "after choosing 0: display current=%s %sx%s, select=%s, "
            "canvas=%s" % (block.get("current"), block.get("width"),
                           block.get("height"), (sel or {}).get("value"),
                           shape),
            flush=True,
        )
        result["phases"]["back"] = {
            "selector": sel, "display": block, "canvas": shape,
        }
        check(as_int(block.get("current")) == 0,
              "the host switched back to monitor 0 "
              f"(current={block.get('current')})")
        check(int(block.get("width") or 0) == 640
              and int(block.get("height") or 0) == 360,
              "the host capture is back to 640x360 "
              f"(got {block.get('width')}x{block.get('height')})")
        check(isinstance(sel, dict) and str(sel.get("value")) == "0",
              "the selector shows monitor 0 again "
              f"(value={(sel or {}).get('value')})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 640
              and int(shape.get("height") or 0) == 360,
              "the page canvas is back to 640x360 "
              f"(got {shape})")

        # --- hotplug: unplug the captured monitor from under the page ---
        chosen = await cdp.eval(CHOOSE_JS % json.dumps("1"))
        check(chosen == "dispatched",
              "the toolbar selector could be set to monitor 1 for the hotplug "
              f"check ({chosen!r})")
        block, stats, sel, shape = await wait_display(1, 560, 320, (560, 320))
        check(as_int(block.get("current")) == 1,
              "the host is on the second monitor before the hotplug "
              f"(current={block.get('current')})")

        async def wait_hotplug(count: int, expect_selector: bool):
            deadline = time.monotonic() + 15.0
            block: dict = {}
            stats: dict = {}
            sel = None
            shape = None
            while time.monotonic() < deadline:
                block, stats = display_block(host.port, api_token)
                sel = await selector_state()
                shape = await cdp.eval(CANVAS_JS)
                if expect_selector:
                    sel_ok = (
                        isinstance(sel, dict)
                        and str(sel.get("value")) == "0"
                        and [o.get("text") for o in sel.get("options") or []]
                        == ["Synthetic 1", "Synthetic 2"]
                    )
                else:
                    sel_ok = sel is None
                if (
                    as_int(block.get("count")) == count
                    and as_int(block.get("current")) == 0
                    and int(block.get("width") or 0) == 640
                    and int(block.get("height") or 0) == 360
                    and sel_ok
                    and isinstance(shape, dict)
                    and int(shape.get("width") or 0) == 640
                    and int(shape.get("height") or 0) == 360
                ):
                    return block, stats, sel, shape
                await asyncio.sleep(0.15)
            return block, stats, sel, shape

        hotplug_started = time.monotonic()
        host.hotplug_file.write_text("1\n", encoding="utf-8")
        block, stats, sel, shape = await wait_hotplug(1, False)
        hotplug_ms = (time.monotonic() - hotplug_started) * 1000
        print(
            "after unplugging monitor 1: display count=%s current=%s %sx%s, "
            "select=%s, canvas=%s" % (block.get("count"), block.get("current"),
                                      block.get("width"), block.get("height"),
                                      sel, shape),
            flush=True,
        )
        result["phases"]["unplug"] = {
            "selector": sel, "display": block, "canvas": shape,
        }
        check(as_int(block.get("count")) == 1,
              "the host reports one monitor after the unplug "
              f"(count={block.get('count')})")
        check(as_int(block.get("current")) == 0
              and int(block.get("width") or 0) == 640
              and int(block.get("height") or 0) == 360,
              "the host fell back to the primary monitor "
              f"(current={block.get('current')} "
              f"{block.get('width')}x{block.get('height')}, "
              f"{hotplug_ms:.0f} ms)")
        check(sel is None,
              "the toolbar selector hides when only one monitor is left "
              f"(selector={sel})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 640
              and int(shape.get("height") or 0) == 360,
              "the page canvas fell back to the primary monitor "
              f"(640x360, got {shape})")

        host.hotplug_file.write_text("2\n", encoding="utf-8")
        block, stats, sel, shape = await wait_hotplug(2, True)
        print(
            "after plugging monitor 2 back: display count=%s current=%s "
            "%sx%s, select=%s, canvas=%s"
            % (block.get("count"), block.get("current"), block.get("width"),
               block.get("height"), sel, shape),
            flush=True,
        )
        result["phases"]["replug"] = {
            "selector": sel, "display": block, "canvas": shape,
        }
        check(as_int(block.get("count")) == 2,
              "the host reports both monitors again after the replug "
              f"(count={block.get('count')})")
        check(as_int(block.get("current")) == 0
              and int(block.get("width") or 0) == 640
              and int(block.get("height") or 0) == 360,
              "the host stays on the primary monitor after the replug "
              f"(current={block.get('current')} "
              f"{block.get('width')}x{block.get('height')})")
        check(isinstance(sel, dict)
              and str(sel.get("value")) == "0"
              and [o.get("text") for o in sel.get("options") or []]
              == ["Synthetic 1", "Synthetic 2"],
              "the toolbar selector is back with both monitors "
              f"(selector={sel})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 640
              and int(shape.get("height") or 0) == 360,
              f"the page canvas stays 640x360 after the replug "
              f"(got {shape})")

        marker = await cdp.eval("typeof window.__probeDisplay !== 'undefined'")
        check(marker is True,
              "the same page object stayed connected through both switches")
        _, final_stats = display_block(host.port, api_token)
        rows = final_stats.get("sessions") or []
        check(len(rows) == 1,
              "both switches stayed on the host's one page session "
              f"(sessions={len(rows)})")

        # --- another viewer switches the display; this page follows ---
        # The toolbar selector's own change handler is covered above. A
        # second viewer switching the shared display is the path where the
        # page learns about the switch only from the host's `display`
        # broadcast; if the selector read its value from local state alone,
        # it would show monitor 0 while the host captures monitor 1.
        page_ids = {row.get("id") for row in rows}
        code_value = (
            http_json(host.port, "/api/device").get("code") or {}
        ).get("value", "")
        async with Viewer(host.port, code_value, "display-remote") as viewer:
            welcomed = await viewer.wait_welcome(args.timeout)
            check(welcomed, "the second viewer authenticated")
            if welcomed:
                first_seen = len(viewer.display_messages)
                await viewer.send({"type": "display", "index": 1})
                ack = await viewer.wait_display(1, args.timeout,
                                                start=first_seen)
                check(ack is not None,
                      f"the second viewer got the display ack ({ack})")
                block, stats, sel, shape = await wait_display(
                    1, 560, 320, (560, 320))
                print(
                    "after a second viewer chose 1: display current=%s "
                    "%sx%s, select=%s, canvas=%s"
                    % (block.get("current"), block.get("width"),
                       block.get("height"), (sel or {}).get("value"), shape),
                    flush=True,
                )
                result["phases"]["remote_second"] = {
                    "selector": sel, "display": block, "canvas": shape,
                }
                check(as_int(block.get("current")) == 1,
                      "the host switched to monitor 1 from the second viewer "
                      f"(current={block.get('current')})")
                check(isinstance(sel, dict) and str(sel.get("value")) == "1"
                      and len(sel.get("options") or []) == 2,
                      "the page selector followed the second viewer without "
                      f"local input (value={(sel or {}).get('value')})")
                check(isinstance(shape, dict)
                      and int(shape.get("width") or 0) == 560
                      and int(shape.get("height") or 0) == 320,
                      "the page canvas followed the second viewer (560x320, "
                      f"got {shape})")
                rows_now = stats.get("sessions") or []
                ids_now = {row.get("id") for row in rows_now}
                check(bool(page_ids) and page_ids <= ids_now,
                      "the page kept its own host-side session when the "
                      f"second viewer joined (before={sorted(page_ids)}, "
                      f"now={sorted(ids_now)})")
                check(len(rows_now) == 2,
                      "the host reports the page session and the second "
                      f"viewer (sessions={len(rows_now)})")

                second_seen = len(viewer.display_messages)
                await viewer.send({"type": "display", "index": 0})
                ack_back = await viewer.wait_display(0, args.timeout,
                                                     start=second_seen)
                check(ack_back is not None,
                      f"the second viewer got the ack back to monitor 0 "
                      f"({ack_back})")
                block, stats, sel, shape = await wait_display(
                    0, 640, 360, (640, 360))
                print(
                    "after the second viewer chose 0: display current=%s "
                    "%sx%s, select=%s, canvas=%s"
                    % (block.get("current"), block.get("width"),
                       block.get("height"), (sel or {}).get("value"), shape),
                    flush=True,
                )
                result["phases"]["remote_back"] = {
                    "selector": sel, "display": block, "canvas": shape,
                }
                check(isinstance(sel, dict) and str(sel.get("value")) == "0"
                      and isinstance(shape, dict)
                      and int(shape.get("width") or 0) == 640
                      and int(shape.get("height") or 0) == 360,
                      "the page selector and canvas returned to monitor 0 "
                      f"(select={(sel or {}).get('value')}, canvas={shape})")
            else:
                for error in viewer.errors:
                    print(f"  viewer error: {error}", file=sys.stderr)

        deadline = time.monotonic() + 10.0
        rows_after: list = []
        while time.monotonic() < deadline:
            _, after_stats = display_block(host.port, api_token)
            rows_after = after_stats.get("sessions") or []
            if len(rows_after) == 1:
                break
            await asyncio.sleep(0.15)
        check(len(rows_after) == 1
              and {row.get("id") for row in rows_after} == page_ids,
              "the page is the only session left after the second viewer "
              f"disconnected (sessions={len(rows_after)})")

        # --- resize: the existing monitors change mode, the count stays ---
        # A desktop mode change reaches the page through the same `display`
        # broadcast as a hotplug, but with the count unchanged and new sizes.
        # The synthetic source takes the base geometry after the count in the
        # control file (`2 720x420`), so the page learns about it only from
        # the host: the selector must stay on monitor 0, the monitor list must
        # carry the new sizes and the canvas must follow the captured one.
        host.hotplug_file.write_text("2 720x420\n", encoding="utf-8")
        block, stats, sel, shape = await wait_display(
            0, 720, 420, (720, 420), timeout=15.0)
        items = (stats.get("display") or {}).get("items") or []
        print(
            "after resizing monitor 1 to 720x420: display count=%s current=%s "
            "%sx%s, select=%s, canvas=%s, items=%s"
            % (block.get("count"), block.get("current"), block.get("width"),
               block.get("height"), sel, shape,
               [(i.get("name"), i.get("width"), i.get("height"))
                for i in items]),
            flush=True,
        )
        result["phases"]["resize"] = {
            "selector": sel, "display": block, "canvas": shape,
            "items": items,
        }
        check(as_int(block.get("count")) == 2
              and as_int(block.get("current")) == 0,
              "the host keeps both monitors and monitor 0 after the resize "
              f"(count={block.get('count')} current={block.get('current')})")
        check(int(block.get("width") or 0) == 720
              and int(block.get("height") or 0) == 420,
              "the captured monitor reports the new mode "
              f"({block.get('width')}x{block.get('height')})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 720
              and int(shape.get("height") or 0) == 420,
              f"the page canvas follows the resize (got {shape})")
        check(isinstance(sel, dict) and str(sel.get("value")) == "0"
              and [o.get("text") for o in sel.get("options") or []]
              == ["Synthetic 1", "Synthetic 2"],
              "the toolbar selector stays on monitor 0 with both monitors "
              f"after the resize (selector={sel})")
        check(len(items) == 2
              and int(items[0].get("width") or 0) == 720
              and int(items[0].get("height") or 0) == 420
              and int(items[1].get("width") or 0) == 640
              and int(items[1].get("height") or 0) == 380,
              "/api/stats lists the resized geometry of both monitors "
              f"(items={[(i.get('name'), i.get('width'), i.get('height')) for i in items]})")

        # Switch to the second monitor, then resize that one: the capture
        # target is picked by name, so a mode change on the captured monitor
        # must keep the selection and only change the canvas size.
        chosen = await cdp.eval(CHOOSE_JS % json.dumps("1"))
        check(chosen == "dispatched",
              "the toolbar selector could be set to the resized monitor 1 "
              f"({chosen!r})")
        block, stats, sel, shape = await wait_display(1, 640, 380,
                                                      (640, 380), timeout=15.0)
        check(as_int(block.get("current")) == 1
              and int(block.get("width") or 0) == 640
              and int(block.get("height") or 0) == 380,
              "the host captures the resized second monitor (640x380, got "
              f"{block.get('width')}x{block.get('height')})")
        host.hotplug_file.write_text("2 700x400\n", encoding="utf-8")
        block, stats, sel, shape = await wait_display(1, 620, 360,
                                                      (620, 360), timeout=15.0)
        print(
            "after resizing the captured monitor to 620x360: display "
            "count=%s current=%s %sx%s, select=%s, canvas=%s"
            % (block.get("count"), block.get("current"), block.get("width"),
               block.get("height"), sel, shape),
            flush=True,
        )
        result["phases"]["resize_selected"] = {
            "selector": sel, "display": block, "canvas": shape,
        }
        check(as_int(block.get("current")) == 1
              and int(block.get("width") or 0) == 620
              and int(block.get("height") or 0) == 360,
              "the captured monitor keeps its selection through the resize "
              f"(current={block.get('current')} "
              f"{block.get('width')}x{block.get('height')})")
        check(isinstance(sel, dict) and str(sel.get("value")) == "1"
              and len(sel.get("options") or []) == 2,
              "the toolbar selector stays on monitor 1 after the resize "
              f"(selector={sel})")
        check(isinstance(shape, dict)
              and int(shape.get("width") or 0) == 620
              and int(shape.get("height") or 0) == 360,
              f"the page canvas follows the resized selected monitor "
              f"(got {shape})")
        check(len(((stats.get("display") or {}).get("items")) or []) == 2,
              "the monitor list stays at two entries through the resize")

        # The reason matters: a mode change must be classified as `resize`
        # rather than `hotplug`. A second viewer watches the broadcast while
        # the page follows the same event.
        code_value = (
            http_json(host.port, "/api/device").get("code") or {}
        ).get("value", "")
        async with Viewer(host.port, code_value, "display-resize") as resize_viewer:
            welcomed = await resize_viewer.wait_welcome(args.timeout)
            check(welcomed, "the resize viewer authenticated")
            seen = len(resize_viewer.display_messages)
            host.hotplug_file.write_text("2 680x400\n", encoding="utf-8")
            block, stats, sel, shape = await wait_display(
                1, 600, 360, (600, 360), timeout=15.0)
            note = await resize_viewer.wait_display(1, args.timeout, seen,
                                                    width=600, height=360)
            print(
                "after resizing the captured monitor to 600x360: display "
                "count=%s current=%s %sx%s, select=%s, canvas=%s, reason=%s"
                % (block.get("count"), block.get("current"), block.get("width"),
                   block.get("height"), sel, shape,
                   (note or {}).get("reason")),
                flush=True,
            )
            result["phases"]["resize_reason"] = {
                "selector": sel, "display": block, "canvas": shape,
                "broadcast": note,
            }
            check(isinstance(note, dict) and note.get("reason") == "resize",
                  "the host broadcasts the mode change as reason=resize "
                  f"(reason={(note or {}).get('reason')})")
            check(isinstance(note, dict)
                  and as_int(note.get("width")) == 600
                  and as_int(note.get("height")) == 360
                  and as_int(note.get("index")) == 1,
                  "the broadcast carries the resized monitor's geometry "
                  f"({(note or {}).get('width')}x{(note or {}).get('height')})")
            check(isinstance(note, dict)
                  and len(note.get("displays") or []) == 2
                  and [int(d.get("width") or 0)
                       for d in note.get("displays") or []] == [680, 600],
                  "the broadcast lists both resized monitors "
                  f"({[d.get('width') for d in (note or {}).get('displays') or []]})")
            check(isinstance(sel, dict) and str(sel.get("value")) == "1"
                  and [o.get("text") for o in sel.get("options") or []]
                  == ["Synthetic 1", "Synthetic 2"],
                  "the page selector stays on monitor 1 through the resize "
                  f"(selector={sel})")
            check(isinstance(shape, dict)
                  and int(shape.get("width") or 0) == 600
                  and int(shape.get("height") or 0) == 360,
                  f"the page canvas is 600x360 after the resize (got {shape})")

            # --- rotate: quarter turn, same monitors and sizes swapped ---
            # A mode change and a rotation both change the reported size, so
            # the layout comparison has to prefer `rotate` over `resize`; the
            # page only learns about it from the broadcast and must follow the
            # rotated canvas while keeping monitor 1 selected.
            seen = len(resize_viewer.display_messages)
            host.hotplug_file.write_text("2 680x400 rot=90\n", encoding="utf-8")
            block, stats, sel, shape = await wait_display(
                1, 360, 600, (360, 600), timeout=15.0)
            note = await resize_viewer.wait_display(1, args.timeout, seen,
                                                    width=360, height=600)
            items = (stats.get("display") or {}).get("items") or []
            print(
                "after rotating both monitors by 90 degrees: display "
                "count=%s current=%s %sx%s, select=%s, canvas=%s, reason=%s, "
                "items=%s"
                % (block.get("count"), block.get("current"), block.get("width"),
                   block.get("height"), sel, shape,
                   (note or {}).get("reason"),
                   [(i.get("name"), i.get("width"), i.get("height"))
                    for i in items]),
                flush=True,
            )
            result["phases"]["rotate"] = {
                "selector": sel, "display": block, "canvas": shape,
                "broadcast": note, "items": items,
            }
            check(isinstance(note, dict) and note.get("reason") == "rotate",
                  "the host classifies the quarter turn as reason=rotate "
                  f"(reason={(note or {}).get('reason')})")
            check(isinstance(note, dict)
                  and as_int(note.get("index")) == 1
                  and as_int(note.get("width")) == 360
                  and as_int(note.get("height")) == 600,
                  "the rotate broadcast carries the swapped geometry of the "
                  f"captured monitor ({(note or {}).get('width')}x"
                  f"{(note or {}).get('height')})")
            check(isinstance(note, dict)
                  and len(note.get("displays") or []) == 2
                  and [int(d.get("width") or 0)
                       for d in note.get("displays") or []] == [400, 360],
                  "the rotate broadcast lists both rotated monitors "
                  f"({[d.get('width') for d in (note or {}).get('displays') or []]})")
            check(as_int(block.get("count")) == 2
                  and as_int(block.get("current")) == 1
                  and int(block.get("width") or 0) == 360
                  and int(block.get("height") or 0) == 600,
                  "the host keeps two monitors and captures monitor 1 rotated "
                  f"(count={block.get('count')} current={block.get('current')} "
                  f"{block.get('width')}x{block.get('height')})")
            check(len(items) == 2
                  and int(items[0].get("width") or 0) == 400
                  and int(items[0].get("height") or 0) == 680
                  and int(items[1].get("width") or 0) == 360
                  and int(items[1].get("height") or 0) == 600,
                  "/api/stats lists the rotated geometry of both monitors "
                  f"(items={[(i.get('name'), i.get('width'), i.get('height')) for i in items]})")
            check(isinstance(sel, dict) and str(sel.get("value")) == "1"
                  and [o.get("text") for o in sel.get("options") or []]
                  == ["Synthetic 1", "Synthetic 2"],
                  "the page selector stays on monitor 1 through the rotation "
                  f"(selector={sel})")
            check(isinstance(shape, dict)
                  and int(shape.get("width") or 0) == 360
                  and int(shape.get("height") or 0) == 600,
                  f"the page canvas follows the rotated monitor (got {shape})")

        # --- the carrier the page's session actually used ---
        # The page upgrades onto WebTransport a moment after its first
        # WebSocket session; wait for that to settle before reading the log.
        await wait_for_carrier(host.logs)
        lines = host.diag_log().read_text(
            errors="replace").splitlines()
        transport = session_transport(lines)
        print(f"  transport {transport}", flush=True)
        result["transport"] = transport
        complaints = transport_complaint(transport, args.require_webtransport)
        for complaint in complaints:
            check(False, complaint)
        if not complaints:
            print(f"ok: the page session ran over {transport}", flush=True)
    except Exception as error:  # noqa: BLE001 - reported in the verdict
        check(False, f"{type(error).__name__}: {error}")
    finally:
        if chrome_proc is not None and chrome_proc.poll() is None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        host.stop()
        if args.json:
            result["version"] = host.ready.get("version")
            Path(args.json).write_text(
                json.dumps(result, indent=2, sort_keys=True) + "\n")
        if not os.environ.get("MOLINK_PROBE_KEEP"):
            shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"DISPLAY PAGE PROBE: FAIL ({len(failures)} check(s))",
              file=sys.stderr)
        return 1
    print("DISPLAY PAGE PROBE: PASS")
    return 0


def selftest() -> int:
    """Pure checks: the carrier is read from the host log, not assumed."""
    checks = 0
    failures = 0

    def check(condition: bool, title: str) -> None:
        nonlocal checks, failures
        checks += 1
        if condition:
            print(f"ok: {title}", flush=True)
        else:
            failures += 1
            print(f"FAIL: {title}", file=sys.stderr, flush=True)

    ws_only = [
        "2026-12-19T13:46:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "proto=websocket",
        "2026-12-19T13:46:00.100+08:00 INFO session.open peer=127.0.0.1 "
        "session_id=AAA",
    ]
    with_wt = ws_only + [
        "2026-12-19T13:46:00.200+08:00 INFO session.connect peer=webtransport "
        "proto=webtransport",
        "2026-12-19T13:46:00.300+08:00 INFO session.open peer=webtransport "
        "session_id=BBB",
    ]
    check(session_transport(ws_only) == "websocket"
          and session_transport(with_wt) == "webtransport",
          "the host log carrier is read as webtransport only when it says so")
    check(not transport_complaint("websocket", False),
          "a WebSocket run passes when the job does not require WebTransport")
    check(any("stayed on the WebSocket" in p
              for p in transport_complaint("websocket", True)),
          "--require-webtransport refuses a WebSocket run")
    check(not transport_complaint("webtransport", True),
          "--require-webtransport accepts a WebTransport run")
    if failures:
        print(f"display page probe self-test: FAIL ({checks} checks, "
              f"{failures} failed)", file=sys.stderr)
        return 1
    print(f"display page probe self-test: PASS ({checks} checks)")
    return 0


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
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when the host log has no WebTransport "
                             "session.connect (the page stayed on WebSocket)")
    parser.add_argument("--json", default="",
                        help="write the measurements to this file")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return selftest()
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
