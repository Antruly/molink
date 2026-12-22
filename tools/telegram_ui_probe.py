#!/usr/bin/env python3
"""End-to-end proof that the settings page shows every Telegram bind state.

The host side of the Telegram flow is covered by `telegram_probe.py` and
`telegram_bind_probe.py`, and the nav-dot logic has pure unit tests in
`frontend/src/lib/telegram-status.test.mjs`. What was not covered is the page
between them: the settings page's Telegram tab (`TelegramPanel`) and the nav
dot in `SettingsPanel` must follow the real `/api/telegram/bind` answer in all
three states, without stale state after a refresh.

Two real cores are started against a fake Bot API and the real web UI is
driven in headless Chrome:

  * a core without a bot token: `/api/telegram/bind` says `enabled=false`, the
    settings nav dot is `disabled` (tooltip 未启用), the panel heading says
    未启用 with the disabled hint and no bind code; pressing 刷新 keeps it
    disabled;
  * a core with a token but no chat id: the panel shows 等待绑定, the same
    six-digit code `/api/telegram/bind` returns, the waiting hint naming that
    code, the console hint and the subscribed events (访问请求 · 会话事件); the
    nav dot is `waiting` (tooltip 等待绑定);
  * the user sends `/bind <code>` to the bot: after the core accepts it and
    the page's 刷新 button is pressed, the panel shows 已绑定 / 私聊 <chat>/
    the bound hint, the code block is gone, and the nav dot turns `bound`
    with the 私聊 <chat> tooltip.

Usage:
  python3 tools/telegram_ui_probe.py --core backend/build/molink-core \\
      --web-root frontend/dist
  python3 tools/telegram_ui_probe.py --core ... --json /tmp/telegram-ui.json
  python3 tools/telegram_ui_probe.py --self-test

Both real cores get their own WebTransport port and the page opens a secure
`http://127.0.0.1` origin. After each core's bind-state checks the probe
connects a real viewer session from the same page, reads the carrier from that
core's diagnostic log, prints it as
`  transport disabled|waiting webtransport|websocket` and writes it to the JSON
`transport` object (`disabled` / `waiting`). `--require-webtransport` fails a
run where either session stayed on the plain WebSocket.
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
    import websockets  # noqa: F401 - drag_probe imports it as well
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("telegram_ui_probe needs the 'websockets' package")

from audio_page_probe import (  # noqa: E402 - sys.path above
    CONNECT_JS,
    transport_complaint,
)
from drag_probe import (  # noqa: E402
    Cdp,
    Core,
    find_chrome,
    session_transport,
    wait_for,
    wait_for_carrier,
)
from telegram_probe import BOT_TOKEN, FakeBot, free_port  # noqa: E402

OPEN_SETTINGS_JS = r"""
(() => {
  const button = document.querySelector('button[aria-label="偏好设置"]');
  if (!button) return 'no-settings-button';
  button.click();
  return 'opened';
})()
"""

OPEN_TELEGRAM_TAB_JS = r"""
(() => {
  const button = [...document.querySelectorAll('nav button')]
    .find((n) => (n.textContent || '').trim() === 'Telegram');
  if (!button) return null;
  button.click();
  return true;
})()
"""

TELEGRAM_STATE_JS = r"""
(() => {
  const nav = [...document.querySelectorAll('nav button')]
    .find((n) => (n.textContent || '').trim() === 'Telegram');
  const dot = nav ? nav.querySelector('[data-telegram-state]') : null;
  const heading = [...document.querySelectorAll('h3')]
    .find((el) => (el.textContent || '').trim() === 'Telegram 通知');
  const root = heading ? heading.closest('.space-y-4') : null;
  const code = root ? root.querySelector('code') : null;
  return {
    navTitle: nav ? (nav.getAttribute('title') || '') : null,
    navState: dot ? dot.getAttribute('data-telegram-state') : null,
    panel: root ? (root.textContent || '') : null,
    code: code ? (code.textContent || '').trim() : null,
  };
})()
"""

TELEGRAM_CARD_JS = r"""
(() => {
  const row = [...document.querySelectorAll('[data-metric]')]
    .find((el) => el.getAttribute('data-metric') === 'Telegram 通知');
  if (!row) return { present: false, value: '', title: '' };
  const value = row.querySelector('span:last-child');
  return {
    present: true,
    value: value ? (value.textContent || '').trim() : '',
    title: value ? (value.getAttribute('title') || '') : '',
  };
})()
"""

TELEGRAM_APPROVAL_JS = r"""
(() => {
  const row = [...document.querySelectorAll('[data-metric]')]
    .find((el) => el.getAttribute('data-metric') === 'Telegram 审批');
  if (!row) return { present: false, value: '', title: '' };
  const value = row.querySelector('span:last-child');
  return {
    present: true,
    value: value ? (value.textContent || '').trim() : '',
    title: value ? (value.getAttribute('title') || '') : '',
  };
})()
"""

TELEGRAM_APPROVAL_HINT = (
    "来自 Telegram 的 /approve、/deny 命令与按钮点击统计；"
    "「过期按钮」指请求已处理或失效之后才点的按钮。"
)

REFRESH_JS = r"""
(() => {
  const heading = [...document.querySelectorAll('h3')]
    .find((el) => (el.textContent || '').trim() === 'Telegram 通知');
  const root = heading ? heading.closest('.space-y-4') : null;
  if (!root) return 'no-panel';
  const button = [...root.querySelectorAll('button')]
    .find((b) => (b.textContent || '').includes('刷新'));
  if (!button) return 'no-refresh';
  button.click();
  return 'clicked';
})()
"""


def bind_state(port: int) -> dict:
    with urllib.request.urlopen(
        f"http://127.0.0.1:{port}/api/telegram/bind", timeout=5
    ) as reply:
        return json.loads(reply.read())


def start_chrome(chrome: str, profile: Path, width: int, height: int):
    env = dict(os.environ)
    env["DISPLAY"] = env.get("DISPLAY", ":99")
    return subprocess.Popen(
        [
            chrome,
            "--headless=new",
            "--disable-gpu",
            "--no-sandbox",
            "--disable-dev-shm-usage",
            f"--window-size={width},{height}",
            "--remote-debugging-port=0",
            f"--user-data-dir={profile}",
            "--lang=zh-CN",
            "about:blank",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        env=env,
    )


async def open_page(cdp: Cdp, origin: str) -> None:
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
            " document.querySelector('button[aria-label=\"偏好设置\"]') !== null"
        ),
        "the local home page", timeout=45,
    )


async def wait_telegram_card(cdp: Cdp) -> dict:
    async def read():
        card = await cdp.eval(TELEGRAM_CARD_JS)
        if not isinstance(card, dict):
            return None
        if not card.get("present") or not card.get("value"):
            return None
        return card

    return await wait_for(read, "the Telegram row on the live status card",
                          timeout=16)


async def open_telegram_tab(cdp: Cdp) -> None:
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
        lambda: cdp.eval(OPEN_TELEGRAM_TAB_JS),
        "the Telegram settings tab", timeout=15,
    )
    if not clicked:
        raise RuntimeError("the Telegram settings tab did not open")
    await wait_for(
        lambda: cdp.eval(
            "(() => { const h = [...document.querySelectorAll('h3')]"
            ".find((el) => (el.textContent || '').trim() === 'Telegram 通知');"
            " return h !== undefined; })()"
        ),
        "the Telegram panel heading", timeout=15,
    )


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
    workdir = Path(tempfile.mkdtemp(prefix="molink-telegram-ui-"))
    print(f"workdir: {workdir}", flush=True)
    result: dict = {"steps": [], "failures": [],
                    "transport": {"disabled": "", "waiting": ""}}

    def ok(message: str) -> None:
        result["steps"].append(message)
        print(f"ok: {message}", flush=True)

    def fail(message: str) -> None:
        result["failures"].append(message)
        print(f"FAIL: {message}", file=sys.stderr, flush=True)

    async def connect_page(cdp: Cdp, origin: str, port: int) -> None:
        # The settings page alone has no viewer session; connect one from
        # the same page so the host log carries a session.connect to judge.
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
                    json.dumps(f"127.0.0.1:{port}"),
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

    web_root = str(Path(args.web_root).resolve())
    chrome = find_chrome(args.chrome)
    chrome_proc = None
    bot: FakeBot | None = None
    core: Core | None = None
    bot_env = {}
    try:
        # ---- State 1: no bot token -> disabled ---------------------------
        saved_env = {
            key: os.environ.get(key)
            for key in (
                "MOLINK_TELEGRAM_BOT_TOKEN",
                "MOLINK_TELEGRAM_CHAT_ID",
                "MOLINK_TELEGRAM_API_BASE",
                "MOLINK_TELEGRAM_EVENTS",
            )
        }
        for key in saved_env:
            os.environ.pop(key, None)

        disabled_dir = workdir / "disabled"
        core = Core(
            args.core, web_root, disabled_dir, args.code,
            extra_args=["--no-capture", "--no-input", "--no-clipboard"],
        )
        core.start(require_input=False)
        disabled = bind_state(core.port)
        if disabled.get("enabled") is not False:
            fail(f"/api/telegram/bind reports {disabled!r} without a token")
        else:
            ok("/api/telegram/bind says telegram is disabled without a token")
        if disabled.get("code"):
            fail(f"a disabled core hands out a bind code ({disabled.get('code')!r})")
        origin = core.ui_url
        print(f"disabled viewer url: {origin}", flush=True)

        profile = workdir / "chrome-profile"
        chrome_proc = start_chrome(chrome, profile, args.width, args.height)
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
        await open_page(cdp, origin)
        await wait_for(
            lambda: cdp.eval("document.querySelector('[data-metric]') !== null"),
            "the live status card on the disabled home page", timeout=16,
        )
        disabled_card = await cdp.eval(TELEGRAM_CARD_JS)
        if disabled_card.get("present") is False:
            ok("the live status card hides the Telegram row while disabled")
        else:
            fail(f"the Telegram row is visible while disabled: {disabled_card!r}")
        await open_telegram_tab(cdp)

        async def settled_state(nav_states: tuple[str, ...]):
            current = await cdp.eval(TELEGRAM_STATE_JS)
            if not current or current.get("navState") not in nav_states:
                return None
            panel_text = current.get("panel") or ""
            if "正在读取绑定状态" in panel_text:
                return None
            return current

        state = await wait_for(
            lambda: settled_state(("disabled",)),
            "the Telegram disabled state", timeout=16,
        )
        panel = state.get("panel") or ""
        if state.get("navState") != "disabled":
            fail(f"disabled nav dot is {state.get('navState')!r}, not disabled")
        elif state.get("navTitle") != "未启用":
            fail(f"disabled nav tooltip is {state.get('navTitle')!r}, not 未启用")
        else:
            ok("the settings nav dot is disabled with the 未启用 tooltip")
        if "未启用" in panel and "MOLINK_TELEGRAM_BOT_TOKEN" in panel:
            ok("the panel says 未启用 and names the missing environment variable")
        else:
            fail(f"the disabled panel is missing its heading/hint: {panel!r}")
        if state.get("code") is None and "一次性绑定码" not in panel:
            ok("no bind code is shown while telegram is disabled")
        else:
            fail(f"a disabled panel still shows a bind code: {panel!r}")

        clicked = await cdp.eval(REFRESH_JS)
        if clicked != "clicked":
            fail(f"could not press the panel refresh button ({clicked})")
        else:
            await asyncio.sleep(0.6)
            refreshed = await cdp.eval(TELEGRAM_STATE_JS)
            if refreshed.get("navState") == "disabled" and "未启用" in (
                refreshed.get("panel") or ""
            ):
                ok("refreshing keeps the panel and nav dot disabled")
            else:
                fail(f"after refresh the state is {refreshed!r}")

        await connect_page(cdp, origin, core.port)
        transport = await wait_for_carrier(core.logs)
        result["transport"]["disabled"] = transport
        print(f"  transport disabled {transport}", flush=True)
        if transport not in ("websocket", "webtransport"):
            fail("the disabled core log recorded no viewer session")
        for complaint in transport_complaint(transport,
                                             args.require_webtransport):
            fail(f"disabled session: {complaint}")
        core.stop()
        core = None

        # ---- State 2: token but no chat id -> waiting -> bound -----------
        for key, value in saved_env.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value
        bot = FakeBot()
        bot.start()
        os.environ["MOLINK_TELEGRAM_BOT_TOKEN"] = BOT_TOKEN
        os.environ.pop("MOLINK_TELEGRAM_CHAT_ID", None)
        os.environ["MOLINK_TELEGRAM_API_BASE"] = f"http://127.0.0.1:{bot.port}"
        os.environ["MOLINK_TELEGRAM_EVENTS"] = "access_request,session_event"

        waiting_dir = workdir / "waiting"
        core = Core(
            args.core, web_root, waiting_dir, args.code,
            extra_args=["--no-capture", "--no-input", "--no-clipboard"],
        )
        core.start(require_input=False)
        waiting = bind_state(core.port)
        code = waiting.get("code", "")
        if waiting.get("enabled") is True and waiting.get("bound") is False:
            ok("/api/telegram/bind says a token-only core is waiting to bind")
        else:
            fail(f"/api/telegram/bind reports {waiting!r} with only a token")
        if len(code) == 6 and code.isdigit():
            ok(f"the core hands out a six-digit bind code ({code})")
        else:
            fail(f"the bind code is {code!r}, not six digits")

        origin = core.ui_url
        print(f"waiting viewer url: {origin}", flush=True)
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "waiting page load", timeout=45,
        )
        # The second core listens on a new port, so this is a fresh origin
        # with an empty localStorage. Pin the UI language again before looking
        # for the Chinese settings label; otherwise a runner whose browser
        # locale is not zh shows 偏好设置 as Preferences.
        await cdp.eval(
            "(() => { try { localStorage.setItem('molink.lang', 'zh-CN'); }"
            " catch (error) { return false; } return true; })()"
        )
        await cdp.send("Page.reload", {})
        await wait_for(
            lambda: cdp.eval(
                "document.readyState === 'complete' &&"
                " document.querySelector('button[aria-label=\"偏好设置\"]') !== null"
            ),
            "the waiting local home page", timeout=45,
        )
        card = await wait_telegram_card(cdp)
        if card.get("value") == "等待绑定":
            ok("the live status card shows 等待绑定 for the Telegram row")
        else:
            fail(f"the waiting Telegram row reads {card.get('value')!r},"
                 " not 等待绑定")
        if "已订阅：访问请求 · 会话事件" in (card.get("title") or ""):
            ok("the Telegram row tooltip lists the subscribed events")
        else:
            fail(f"the Telegram row tooltip is missing its subscriptions:"
                 f" {card.get('title')!r}")
        await open_telegram_tab(cdp)
        state = await wait_for(
            lambda: settled_state(("waiting",)),
            "the Telegram waiting state", timeout=16,
        )
        panel = state.get("panel") or ""
        if state.get("navState") == "waiting":
            ok("the settings nav dot turns waiting")
        else:
            fail(f"waiting nav dot is {state.get('navState')!r}, not waiting")
        if state.get("navTitle") == "等待绑定":
            ok("the waiting nav tooltip says 等待绑定")
        else:
            fail(f"waiting nav tooltip is {state.get('navTitle')!r}")
        if state.get("code") == code:
            ok(f"the panel shows the host's bind code {code}")
        else:
            fail(f"the panel shows code {state.get('code')!r}, not {code!r}")
        if f"/bind {code}" in panel:
            ok("the waiting hint names the command to send")
        else:
            fail(f"the waiting hint is missing /bind {code}: {panel!r}")
        if "控制台日志" in panel:
            ok("the panel mentions the console copy of the code")
        else:
            fail(f"the console hint is missing: {panel!r}")
        if "已订阅事件：访问请求 · 会话事件" in panel:
            ok("the panel lists the subscribed access_request and session_event")
        else:
            fail(f"the subscribed events line is incomplete: {panel!r}")

        # Bind from the bot's private chat; the core picks it up on its next
        # getUpdates poll. Wait for the host before pressing 刷新.
        chat = "777"
        before = len(bot.snapshot())
        bot.push_command(f"/bind {code}", chat=chat)
        if bot.wait_for(before + 1, args.timeout):
            ok("the core confirmed the bind in Telegram")
        else:
            fail("the core never confirmed the /bind command")

        deadline = time.time() + args.timeout
        bound = None
        while time.time() < deadline:
            bound = bind_state(core.port)
            if bound.get("bound") is True and bound.get("chat_id") == chat:
                break
            await asyncio.sleep(0.25)
        if bound and bound.get("bound") is True and bound.get("chat_id") == chat:
            ok(f"/api/telegram/bind reports bound to chat {chat}")
        else:
            fail(f"the host did not report chat {chat} bound: {bound!r}")

        clicked = await cdp.eval(REFRESH_JS)
        if clicked != "clicked":
            fail(f"could not press the panel refresh button ({clicked})")
        else:
            state = await wait_for(
                lambda: settled_state(("bound",)),
                "the Telegram bound panel", timeout=16,
            )
            panel = state.get("panel") or ""
            if "Telegram 通知已开启" in panel:
                ok("after 刷新 the panel heading says Telegram 通知已开启")
            else:
                fail(f"the bound heading is missing: {panel!r}")
            if f"私聊 {chat}" in panel:
                ok(f"the panel shows the bound chat (私聊 {chat})")
            else:
                fail(f"the bound chat id is missing from the panel: {panel!r}")
            if "访问请求会推送到这个私聊" in panel:
                ok("the panel shows the bound hint")
            else:
                fail(f"the bound hint is missing: {panel!r}")
            if "一次性绑定码" not in panel and state.get("code") is None:
                ok("the bind code block is gone once bound")
            else:
                fail(f"the bind code is still visible after binding: {panel!r}")
            if "已订阅事件：访问请求 · 会话事件" in panel:
                ok("the bound panel still lists the subscribed events")
            else:
                fail(f"the bound subscribed events line is incomplete: {panel!r}")
            if state.get("navState") == "bound":
                ok("the settings nav dot turns bound")
            else:
                fail(f"bound nav dot is {state.get('navState')!r}, not bound")
            if state.get("navTitle") == f"私聊 {chat}":
                ok(f"the bound nav tooltip says 私聊 {chat}")
            else:
                fail(f"bound nav tooltip is {state.get('navTitle')!r}")

        # Back on the home page: the live status card now shows the bound
        # row with the access-request counters and the same subscription
        # tooltip.
        await cdp.send("Page.navigate", {"url": origin})
        await wait_for(
            lambda: cdp.eval("document.readyState === 'complete'"),
            "bound home page load", timeout=45,
        )
        card = await wait_telegram_card(cdp)
        if card.get("value") == "已发送 0 · 失败 0":
            ok("the live status card shows the bound Telegram counters")
        else:
            fail(f"the bound Telegram row reads {card.get('value')!r},"
                 " not 已发送 0 · 失败 0")
        if "已订阅：访问请求 · 会话事件" in (card.get("title") or ""):
            ok("the bound Telegram row tooltip lists the subscribed events")
        else:
            fail(f"the bound Telegram row tooltip is missing its subscriptions:"
                 f" {card.get('title')!r}")
        approval = await cdp.eval(TELEGRAM_APPROVAL_JS)
        if approval.get("present") and approval.get("value") == (
            "命令 0 · 批准 0 · 拒绝 0"
        ):
            ok("the live status card shows the Telegram approval counters")
        else:
            fail(f"the bound Telegram approval row reads {approval!r},"
                 " not 命令 0 · 批准 0 · 拒绝 0")
        if approval.get("title") == TELEGRAM_APPROVAL_HINT:
            ok("the Telegram approval row tooltip explains the counters")
        else:
            fail(f"the Telegram approval tooltip is {approval.get('title')!r},"
                 f" not {TELEGRAM_APPROVAL_HINT!r}")
        # A chat command that names no pending request still counts as a
        # command: the row must move off zero once the host parses it.
        before = len(bot.snapshot())
        bot.push_command("/approve 999", chat=chat)
        if bot.wait_for(before + 1, args.timeout):
            ok("the core answered the /approve command")
        else:
            fail("the core never answered the /approve command")

        async def approval_updated():
            row = await cdp.eval(TELEGRAM_APPROVAL_JS)
            if row.get("value") == "命令 1 · 批准 0 · 拒绝 0":
                return row
            return None

        approval = await wait_for(
            approval_updated,
            "the Telegram approval row after /approve 999", timeout=16,
        )
        if approval.get("value") == "命令 1 · 批准 0 · 拒绝 0":
            ok("the approval row counts the /approve command")
        else:
            fail(f"after /approve 999 the approval row reads {approval!r}")
        await connect_page(cdp, origin, core.port)
        transport = await wait_for_carrier(core.logs)
        result["transport"]["waiting"] = transport
        print(f"  transport waiting {transport}", flush=True)
        if transport not in ("websocket", "webtransport"):
            fail("the waiting core log recorded no viewer session")
        for complaint in transport_complaint(transport,
                                             args.require_webtransport):
            fail(f"waiting session: {complaint}")
    except Exception as error:  # noqa: BLE001 - reported in the verdict
        fail(f"{type(error).__name__}: {error}")
    finally:
        if chrome_proc is not None and chrome_proc.poll() is None:
            chrome_proc.terminate()
            try:
                chrome_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                chrome_proc.kill()
        if core is not None:
            core.stop()
        if bot is not None:
            bot.stop()

    if args.json:
        Path(args.json).write_text(
            json.dumps(result, indent=2, sort_keys=True) + "\n"
        )
    if result["failures"]:
        print("TELEGRAM UI PROBE: FAIL", file=sys.stderr)
        return 1
    print("TELEGRAM UI PROBE: PASS")
    return 0


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--web-root", default="frontend/dist")
    parser.add_argument("--code", default="telegramuiprobe000000000000")
    parser.add_argument("--chrome", default=None)
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=900)
    parser.add_argument("--timeout", type=float, default=15.0)
    parser.add_argument("--json", default=None)
    parser.add_argument("--require-webtransport", action="store_true",
                        help="fail when either host log has no WebTransport "
                             "session.connect (the page stayed on the socket)")
    parser.add_argument("--self-test", action="store_true",
                        help="exercise the transport verdict without a browser")
    args = parser.parse_args()
    sys.exit(asyncio.run(run(args)))


if __name__ == "__main__":
    main()
