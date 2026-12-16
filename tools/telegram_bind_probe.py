#!/usr/bin/env python3
"""End-to-end probe for the Telegram `/bind` flow.

Starts a real core with a bot token but no chat id, reads the six-digit code
the core printed, and drives the flow against a fake Bot API:

  * wrong code, correct code typed into a group, correct code from a private
    chat that binds and persists;
  * restart: the saved chat is used without a code.

The fake Bot API records every call, so the assertions are on what the core
actually sent, not on what it meant to send.

    python3 tools/telegram_bind_probe.py --core build/molink-core \
        --workdir /tmp/molink-telegram-bind
"""

import argparse
import json
import os
import stat
import subprocess
import sys
import time

from telegram_probe import (
    BOT_TOKEN,
    FAILURES,
    FakeBot,
    check,
    free_port,
    http_json,
    log_lines,
    wait_healthz,
    wait_for_method,
)

CHAT = "777"
GROUP = "-100777"


def start_core(core: str, port: int, workdir: str, logs: str,
               log_name: str):
    env = dict(os.environ)
    env.update(
        {
            "MOLINK_CONFIG_DIR": workdir,
            "MOLINK_DIAG_LOG_DIR": logs,
            "MOLINK_TELEGRAM_BOT_TOKEN": BOT_TOKEN,
            "MOLINK_TELEGRAM_API_BASE": os.environ["MOLINK_TELEGRAM_API_BASE"],
            "MOLINK_TELEGRAM_EVENTS": "access_request",
        }
    )
    # No MOLINK_TELEGRAM_CHAT_ID: this is exactly the unbound case.
    handle = open(os.path.join(workdir, log_name), "wb")
    process = subprocess.Popen(
        [core, "--port", str(port), "--no-capture", "--no-input",
         "--no-clipboard"],
        env=env,
        stdout=handle,
        stderr=subprocess.STDOUT,
    )
    return process, handle


def stop(process, handle) -> None:
    process.terminate()
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()
    handle.close()


def read(path: str) -> str:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return ""


def bind_route(port: int) -> dict:
    return http_json(f"http://127.0.0.1:{port}/api/telegram/bind")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="build/molink-core")
    parser.add_argument("--workdir", default="/tmp/molink-telegram-bind")
    parser.add_argument("--timeout", type=float, default=15.0)
    args = parser.parse_args()

    core = os.path.abspath(args.core)
    workdir = os.path.abspath(args.workdir)
    import shutil

    shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)
    logs = os.path.join(workdir, "diag")
    os.makedirs(logs, exist_ok=True)

    bot = FakeBot()
    bot.start()
    os.environ["MOLINK_TELEGRAM_API_BASE"] = f"http://127.0.0.1:{bot.port}"
    port = free_port()

    process = handle = None
    try:
        process, handle = start_core(core, port, workdir, logs, "core.log")
        health = wait_healthz(port, args.timeout)
        check(health.get("ok") is not False, "/healthz answers")

        state = bind_route(port)
        code = state.get("code", "")
        check(state.get("enabled") is True,
              "the notifier started without a chat id")
        check(state.get("bound") is False, "nothing is bound yet")
        check(state.get("chat_id") == "", "no chat id is reported yet")
        check(len(code) == 6 and code.isdigit(),
              f"the bind code is six digits ({code})")
        check(state.get("access_requests") is True,
              "the bind status names the access_request subscription")
        check(state.get("session_events") is False and state.get("alerts") is False,
              "unsubscribed events are reported off")
        print("bind state: " + json.dumps(state, ensure_ascii=False))

        startup = read(os.path.join(workdir, "core.log"))
        check(f"send /bind {code}" in startup,
              "the startup line prints the code to send")
        check(f"to bot 123456:***" in startup,
              "the startup line masks the bot id")
        check(BOT_TOKEN not in startup,
              "the full bot token never reaches the core log")

        # A wrong code from a private chat must not bind, and must be audited.
        wrong = "000000" if code != "000000" else "111111"
        bot.push_command(f"/bind {wrong}", chat=CHAT)
        time.sleep(4.5)
        state = bind_route(port)
        check(state.get("bound") is False, "a wrong code does not bind")

        # The right code typed into a group must not bind either.
        bot.push_command(f"/bind {code}", chat=GROUP, kind="group")
        time.sleep(4.5)
        state = bind_route(port)
        check(state.get("bound") is False, "a group cannot bind the alerts")

        # The right code from a private chat binds and persists.
        before = len(bot.snapshot())
        bot.push_command(f"/bind {code}", chat=CHAT)
        check(bot.wait_for(before + 1, args.timeout),
              "the bound chat received a confirmation")
        confirmation = bot.snapshot()[-1]
        check(confirmation["body"].get("chat_id") in (CHAT, int(CHAT)),
              "the confirmation went to the bidding chat")
        check("已绑定" in confirmation["body"].get("text", ""),
              "the confirmation says the chat is bound")
        state = bind_route(port)
        check(state.get("bound") is True, "the chat is bound")
        check(state.get("chat_id") == CHAT, "the bound chat id is reported")
        check(state.get("code") == "", "the code is gone once bound")

        saved = os.path.join(workdir, "telegram_chat")
        content = read(saved)
        check(content.strip() == CHAT, "the chat id was saved for next start")
        if os.name != "nt":
            mode = stat.S_IMODE(os.stat(saved).st_mode)
            check(mode == 0o600, f"the saved file is owner-only (mode {mode:o})")

        # Restart without the environment chat id: the saved one is used.
        stop(process, handle)
        process = handle = None
        port = free_port()
        process, handle = start_core(core, port, workdir, logs, "core2.log")
        health = wait_healthz(port, args.timeout)
        check(health.get("ok") is not False, "/healthz answers after restart")
        state = bind_route(port)
        check(state.get("bound") is True, "the restart starts bound")
        check(state.get("chat_id") == CHAT, "the restart uses the saved chat")
        check(state.get("code") == "", "a bound restart hands out no code")
        startup = read(os.path.join(workdir, "core2.log"))
        check(f"alerts to chat {CHAT}" in startup,
              "the restart line names the saved chat")
        check("bound from the saved chat" in startup,
              "the restart line says where the chat came from")

        diag = "\n".join(log_lines(logs))
        check("telegram.bind" in diag and ":: bound" in diag,
              "the bind is audited")
        check(":: wrong code" in diag, "the wrong code is audited")
        check(BOT_TOKEN not in diag, "the full bot token never reaches diag")
    except Exception as error:  # noqa: BLE001 - the probe reports, not raises
        print(f"FAIL: {error}", file=sys.stderr)
        FAILURES.append(str(error))
    finally:
        if process is not None:
            stop(process, handle)
        bot.stop()

    if FAILURES:
        print(f"\n{len(FAILURES)} failure(s)")
        return 1
    print("\ntelegram bind probe: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
