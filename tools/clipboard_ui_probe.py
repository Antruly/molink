#!/usr/bin/env python3
"""End-to-end proof that the live status card on the home page reports clipboard health.

`tools/clipboard_image_text_probe.py` and the functional suite check the
clipboard counters at `/api/stats`; the full stats card used to print them as
three rows (copies that landed here and kept their formatting, copies made here
and offered to viewers, pictures over the pull channel). The simplified home
page (0.12.540) mounts `components/simple/HostStatsSummary.tsx` instead, and
those rows were dropped in the redesign, so a lost format or a copy nobody
received was invisible on the host page until someone opened the API.

This probe starts real cores and drives the real web UI in headless Chrome:

  * an enabled host shows 剪贴板 / 剪贴板下发 / 剪贴板图片 rows that match the
    zero totals of `/api/stats.clipboard` (and the plain / rich wording of the
    host's own backend);
  * a protocol viewer sends a rich `clipboard-sync`; the host counts applied=1
    and applied_rich=1 (rich-capable backend), and all three page rows follow
    the new `/api/stats.clipboard` totals without a reload;
  * a host started with `--no-clipboard` shows 未启用 with the host's own note
    and hides the outgoing and picture rows instead of printing zeros.

Usage:
  python3 tools/clipboard_ui_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/clipboard_ui_probe.py --self-test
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
from typing import Awaitable, Callable

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - dependency hint
    sys.exit("clipboard_ui_probe needs the 'websockets' package")

from drag_probe import Cdp, Core, find_chrome, wait_for  # noqa: E402

LIVE_CODE = "clipui1ive0c0ffee5a5a5a5a"
OFF_CODE = "clipuioff0c0ffee5a5a5a5a"
HELLO = {
    "type": "hello",
    "name": "clipboard-ui-probe",
    "intent": "desktop",
    "capabilities": {
        "channels": ["video", "clipboard"],
        "clipboard": {"stream": True, "pull": True, "ack": True},
    },
}

LABEL_IN = "剪贴板"
LABEL_OUT = "剪贴板下发"
LABEL_IMAGE = "剪贴板图片"
LABELS = (LABEL_IN, LABEL_OUT, LABEL_IMAGE)

# Mirrors the zh-CN strings in frontend/src/locales/zh-CN.json (stats.*).
OFF_DEFAULT_HINT = "宿主没有剪贴板后端，或本机已关闭剪贴板同步"
HEADER_READY_JS = (
    "document.readyState === 'complete' &&"
    " document.querySelector('button[aria-label=\"偏好设置\"]') !== null"
)
ROWS_JS = r"""(() => {
  const out = {};
  for (const el of document.querySelectorAll('[data-metric]')) {
    const label = el.getAttribute('data-metric');
    if (!%s.includes(label)) continue;
    const value = el.querySelector('span:last-child');
    out[label] = {
      value: value ? (value.textContent || '').trim() : '',
      title: value ? (value.getAttribute('title') || '') : '',
    };
  }
  return out;
})()""" % json.dumps(list(LABELS), ensure_ascii=False)


def count(value) -> int:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return 0
    return int(value) if value > 0 else 0


def fmt_clipboard_rows(block: dict | None) -> dict[str, dict[str, str]]:
    """What the status card should render for a `/api/stats.clipboard` block.

    Empty dict when the block is absent (older core) or, for an off host, only
    the incoming row (the other two need live counters).
    """
    if not block:
        return {}
    off = block.get("available") is False or block.get("disabled") is True
    note = block.get("note")
    note = note.strip() if isinstance(note, str) else ""
    rich_capable = block.get("rich_text") is True
    applied = count(block.get("applied"))
    rich = count(block.get("applied_rich"))
    large = count(block.get("html_dropped_too_large"))
    plain = count(block.get("html_dropped_no_rich_text"))
    if off:
        return {
            LABEL_IN: {
                "value": "未启用",
                "title": note or OFF_DEFAULT_HINT,
            }
        }
    rows = {
        LABEL_IN: {
            "value": (
                f"{applied} 份 · {rich} 份带格式"
                if rich_capable
                else f"{applied} 份"
            ),
            "title": (
                f"格式丢弃：超限 {large} 份 · 无富文本 {plain} 份"
                + ("" if rich_capable else " · 本机后端不发布富文本")
            ),
        }
    }
    if isinstance(block.get("announced"), (int, float)) and not isinstance(
        block.get("announced"), bool
    ):
        announced = count(block.get("announced"))
        announced_rich = count(block.get("announced_rich"))
        unrouted = count(block.get("announced_unrouted"))
        rows[LABEL_OUT] = {
            "value": (
                f"{announced} 份 · {announced_rich} 份带格式"
                if rich_capable
                else f"{announced} 份"
            ),
            "title": (
                f"其中 {unrouted} 份没有投给任何活跃观看端"
                "（没人连着、通道关闭，或对方一直没有操作）"
            ),
        }
    if isinstance(block.get("images_announced"), (int, float)) and not isinstance(
        block.get("images_announced"), bool
    ):
        images = count(block.get("images_announced"))
        with_text = count(block.get("images_with_text"))
        images_unrouted = count(block.get("images_unrouted"))
        too_large = count(block.get("images_dropped_too_large"))
        rows[LABEL_IMAGE] = {
            "value": f"{images} 张 · {with_text} 张带文本",
            "title": (
                f"剪贴板图片走拉取通道：{images_unrouted} 张没有任何能拉取的观看端，"
                f"{too_large} 张超过上限未发送"
            ),
        }
    return rows


def diff_rows(
    actual: dict[str, dict[str, str]], expected: dict[str, dict[str, str]]
) -> list[str]:
    """Human-readable differences between the page and the expectation."""
    problems: list[str] = []
    for label in sorted(set(actual) | set(expected)):
        if label not in actual:
            problems.append(f"row {label} is missing")
            continue
        if label not in expected:
            problems.append(f"row {label} is unexpected ({actual[label]!r})")
            continue
        want = expected[label]
        got = actual[label]
        if got.get("value") != want["value"]:
            problems.append(
                f"row {label} value is {got.get('value')!r}, "
                f"expected {want['value']!r}"
            )
        if got.get("title") != want["title"]:
            problems.append(
                f"row {label} title is {got.get('title')!r}, "
                f"expected {want['title']!r}"
            )
    return problems


def self_test() -> int:
    disabled = fmt_clipboard_rows({"available": False, "disabled": True,
                                   "note": ""})
    noted = fmt_clipboard_rows({"available": False, "disabled": True,
                                "note": "clipboard disabled by option"})
    zero = fmt_clipboard_rows({
        "available": True, "rich_text": True, "applied": 0,
        "applied_rich": 0, "html_dropped_too_large": 0,
        "html_dropped_no_rich_text": 0, "announced": 0, "announced_rich": 0,
        "announced_unrouted": 0, "images_announced": 0,
        "images_with_text": 0, "images_unrouted": 0,
        "images_dropped_too_large": 0,
    })
    after = fmt_clipboard_rows({
        "available": True, "rich_text": True, "applied": 1,
        "applied_rich": 1, "html_dropped_too_large": 0,
        "html_dropped_no_rich_text": 1, "announced": 1, "announced_rich": 1,
        "announced_unrouted": 1, "images_announced": 0,
        "images_with_text": 0, "images_unrouted": 0,
        "images_dropped_too_large": 0,
    })
    plain_backend = fmt_clipboard_rows({
        "available": True, "rich_text": False, "applied": 2,
        "applied_rich": 0,
    })
    old_core = fmt_clipboard_rows({"available": True, "rich_text": True})
    page_rows = {
        LABEL_IN: {"value": "1 份 · 1 份带格式",
                   "title": "格式丢弃：超限 0 份 · 无富文本 1 份"},
    }
    checks = [
        (fmt_clipboard_rows(None) == {},
         "an absent clipboard block hides every row"),
        (disabled == {LABEL_IN: {"value": "未启用",
                                 "title": OFF_DEFAULT_HINT}},
         "an off host renders only 未启用 with the default hint"),
        (noted[LABEL_IN]["title"] == "clipboard disabled by option",
         "an off host prefers the host's own note over the default hint"),
        (diff_rows(zero, zero) == [] and
         zero[LABEL_IN]["value"] == "0 份 · 0 份带格式" and
         len(zero) == 3,
         "an enabled rich host renders all three zero rows"),
        (after[LABEL_IN]["value"] == "1 份 · 1 份带格式" and
         after[LABEL_IN]["title"] == "格式丢弃：超限 0 份 · 无富文本 1 份" and
         after[LABEL_OUT]["value"] == "1 份 · 1 份带格式" and
         "其中 1 份没有投给任何活跃观看端" in after[LABEL_OUT]["title"],
         "counters and dropped-format numbers land in the row text and title"),
        (plain_backend[LABEL_IN]["value"] == "2 份" and
         plain_backend[LABEL_IN]["title"].endswith("本机后端不发布富文本") and
         list(plain_backend) == [LABEL_IN],
         "a backend without rich text uses the plain wording and says so"),
        (list(old_core) == [LABEL_IN],
         "an older core without direction counters hides the extra rows"),
        (diff_rows(page_rows, zero) != [] and
         any("value is" in p for p in diff_rows(page_rows, zero)),
         "a page row with stale or wrong text is reported"),
        (diff_rows({}, zero) != [] and
         any("missing" in p for p in diff_rows({}, zero)),
         "a missing row is reported"),
        (diff_rows({LABEL_IN: {"value": "x", "title": "y"}, LABEL_OUT: {
            "value": "0 份", "title": "z"}}, {LABEL_IN: {"value": "x",
                                                        "title": "y"}}) != [],
         "an extra row the host did not render is reported"),
    ]
    failed = 0
    for ok, title in checks:
        print(("ok: " if ok else "FAIL: ") + title)
        if not ok:
            failed += 1
    print(f"{len(checks) - failed}/{len(checks)} checks passed")
    return 0 if failed == 0 else 1


def get_json(port: int, path: str, token: str) -> dict:
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=5.0) as reply:
        return json.loads(reply.read())


def start_chrome(
    args: argparse.Namespace, workdir: Path
) -> tuple[Callable[[], Awaitable[Cdp]], subprocess.Popen]:
    chrome = find_chrome(args.chrome)
    profile = workdir / "chrome-profile"
    env = dict(os.environ)
    env["DISPLAY"] = env.get("DISPLAY", ":99")
    proc = subprocess.Popen(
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

    devtools = None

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

    async def open_cdp() -> Cdp:
        nonlocal devtools
        devtools = await wait_for(devtools_port, "Chrome DevTools port")
        target = await wait_for(page_target, "page target")
        cdp = Cdp(target["webSocketDebuggerUrl"])
        await cdp.open()
        await cdp.send("Runtime.enable")
        await cdp.send("Page.enable")
        return cdp

    return open_cdp, proc


async def load_home(cdp: Cdp, origin: str) -> None:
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
    await wait_for(lambda: cdp.eval(HEADER_READY_JS), "the local home page",
                   timeout=45)


async def page_rows(cdp: Cdp) -> dict[str, dict[str, str]]:
    raw = await cdp.eval(ROWS_JS)
    rows: dict[str, dict[str, str]] = {}
    for label, entry in (raw or {}).items():
        if label in LABELS and isinstance(entry, dict):
            rows[label] = {
                "value": str(entry.get("value") or ""),
                "title": str(entry.get("title") or ""),
            }
    return rows


async def run(args: argparse.Namespace) -> int:
    workdir = Path(tempfile.mkdtemp(prefix="molink-clipboard-ui-"))
    print(f"workdir: {workdir}", flush=True)
    states: dict[str, list[str]] = {"steps": [], "failures": []}

    def ok(message: str) -> None:
        states["steps"].append(message)
        print(f"ok: {message}", flush=True)

    def fail(message: str) -> None:
        states["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    core = Core(
        args.core, str(Path(args.web_root).resolve()), workdir, LIVE_CODE,
        extra_args=["--no-capture", "--no-input"],
    )
    chrome_proc = None
    cdp: Cdp | None = None
    try:
        core.start(require_input=False)
        token = core.ready.get("token", "")
        if not token:
            sys.exit("the ready line carried no session token")
        origin = core.ui_url
        print(f"viewer url: {origin}", flush=True)

        block = get_json(core.port, "/api/stats", token).get("clipboard") or {}
        print("clipboard (initial):", json.dumps(block, ensure_ascii=False),
              flush=True)
        if block.get("available") is not True:
            print("note: host clipboard backend unavailable on this machine, "
                  "skipping the live counters half", flush=True)
            live = False
        else:
            live = True

        open_cdp, chrome_proc = start_chrome(args, workdir)
        cdp = await open_cdp()
        await load_home(cdp, origin)

        async def settled(expected: dict[str, dict[str, str]]) -> bool:
            return not diff_rows(await page_rows(cdp), expected)

        if live:
            expected = fmt_clipboard_rows(block)
            try:
                await wait_for(
                    lambda: settled(expected),
                    "the clipboard rows to match /api/stats", timeout=15,
                )
                ok("the live status card reports the host's clipboard totals "
                   "(" + ", ".join(
                       f"{k}={v['value']}" for k, v in expected.items()
                   ) + ")")
            except Exception as error:  # noqa: BLE001 - reported as failure
                fail("the clipboard rows did not match /api/stats: "
                     + "; ".join(diff_rows(await page_rows(cdp), expected)
                                 or [str(error)]))
            ok("the live status card carries all three clipboard rows")

            ws = await websockets.connect(
                f"ws://127.0.0.1:{core.port}/ws/session?token={LIVE_CODE}",
                max_size=None, open_timeout=10,
            )
            try:
                await ws.send(json.dumps(HELLO))
                welcome = None
                deadline = time.time() + 10
                while time.time() < deadline and welcome is None:
                    message = await asyncio.wait_for(ws.recv(), timeout=5)
                    if isinstance(message, (bytes, bytearray)):
                        continue
                    data = json.loads(message)
                    if data.get("type") == "welcome":
                        welcome = data
                if welcome is None:
                    raise RuntimeError("the viewer never received a welcome")
                ok("a protocol viewer is authenticated with the clipboard "
                   "channel")

                await ws.send(json.dumps({
                    "type": "clipboard-sync",
                    "text": "clipboard-ui-probe rich text",
                    "html": "<b>clipboard-ui-probe rich text</b>",
                    "hash": "",
                    "chain": "",
                }))
                rich_capable = block.get("rich_text") is True

                def synced():
                    fresh = get_json(core.port, "/api/stats", token).get(
                        "clipboard") or {}
                    if count(fresh.get("applied")) < 1:
                        return None
                    if rich_capable and count(fresh.get("applied_rich")) < 1:
                        return None
                    return fresh

                try:
                    fresh = await wait_for(synced, "the host clipboard counters",
                                           timeout=15)
                except Exception as error:  # noqa: BLE001 - reported as failure
                    fresh = get_json(core.port, "/api/stats", token).get(
                        "clipboard") or {}
                    fail(f"a viewer rich copy was not counted by the host "
                         f"({error}; applied={fresh.get('applied')} "
                         f"applied_rich={fresh.get('applied_rich')})")
                else:
                    print("clipboard (after sync):",
                          json.dumps(fresh, ensure_ascii=False), flush=True)
                    ok("a viewer rich copy landed on the host clipboard "
                       f"(applied={fresh.get('applied')} "
                       f"applied_rich={fresh.get('applied_rich')} "
                       f"announced={fresh.get('announced')})")
                    expected_after = fmt_clipboard_rows(fresh)
                    try:
                        await wait_for(
                            lambda: settled(expected_after),
                            "the clipboard rows to follow the copy",
                            timeout=12,
                        )
                        ok("all clipboard rows followed the new totals without "
                           "a reload (" + ", ".join(
                               f"{k}={v['value']}"
                               for k, v in expected_after.items()
                           ) + ")")
                    except Exception as error:  # noqa: BLE001 - failure
                        fail("the clipboard rows did not follow the copy: "
                             + "; ".join(
                                 diff_rows(await page_rows(cdp),
                                           expected_after)
                                 or [str(error)]))
            finally:
                await ws.close()
        else:
            await wait_for(
                lambda: cdp.eval(
                    f"document.querySelector('[data-metric=\"{LABEL_IN}\"]')"
                    " !== null"
                ),
                "the clipboard row", timeout=15,
            )
            ok("the live status card still lists the 剪贴板 row")

        core.stop()
        off = Core(
            args.core, str(Path(args.web_root).resolve()), workdir / "off",
            OFF_CODE, extra_args=["--no-capture", "--no-input",
                                  "--no-clipboard"],
        )
        try:
            off.start(require_input=False)
            off_token = off.ready.get("token", "")
            off_block = get_json(off.port, "/api/stats", off_token).get(
                "clipboard") or {}
            print("clipboard (off host):",
                  json.dumps(off_block, ensure_ascii=False), flush=True)
            await load_home(cdp, off.ui_url)
            expected_off = fmt_clipboard_rows(off_block)
            if LABEL_IN not in expected_off or expected_off[LABEL_IN][
                "value"
            ] != "未启用":
                fail("the off host's /api/stats did not report a disabled "
                     f"clipboard ({off_block!r})")
            else:
                try:
                    await wait_for(
                        lambda: settled(expected_off),
                        "the off host's clipboard rows", timeout=15,
                    )
                    ok("a host started with --no-clipboard shows 未启用 and "
                       "hides the outgoing and picture rows ("
                       + (off_block.get("note") or OFF_DEFAULT_HINT) + ")")
                except Exception as error:  # noqa: BLE001 - failure
                    fail("the off host's clipboard rows were wrong: "
                         + "; ".join(
                             diff_rows(await page_rows(cdp), expected_off)
                             or [str(error)]))
        finally:
            off.stop()
    except Exception as error:  # noqa: BLE001 - reported in the verdict
        fail(f"{type(error).__name__}: {error}")
    finally:
        if core.proc is not None:
            core.stop()
        if chrome_proc is not None and chrome_proc.poll() is None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()

    verdict = "CLIPBOARD UI PROBE: PASS" if not states["failures"] else (
        "CLIPBOARD UI PROBE: FAIL")
    print(verdict, flush=True)
    return 0 if not states["failures"] else 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--chrome")
    parser.add_argument("--width", type=int, default=1400)
    parser.add_argument("--height", type=int, default=900)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    return asyncio.run(run(args))


if __name__ == "__main__":
    sys.exit(main())
