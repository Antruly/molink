#!/usr/bin/env python3
"""End-to-end check of the Telegram host-stopped alert.

The fake Bot API records what the core sends. A real core is started with
`MOLINK_TELEGRAM_EVENTS=alert`, waits until `/healthz` answers, then receives
SIGTERM. It must push one message about the service stopping before it exits:

  * exit code 0 and the startup line lists the alert subscription;
  * exactly one sendMessage to the configured chat with the stop reason;
  * the core log says the alert was sent and never contains the full token;
  * without `alert` (or without any chat bound) a shutdown sends nothing.

Usage:
    telegram_shutdown_alert_probe.py --core build/molink-core --workdir /tmp/tg-shutdown
"""

import argparse
import os
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request

from telegram_probe import (
    BOT_TOKEN,
    FAILURES,
    FakeBot,
    check,
    free_port,
    methods,
    wait_for_method,
)

CHAT_ID = "424242"


def wait_healthz(port: int, timeout: float) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with urllib.request.urlopen(
                f"http://127.0.0.1:{port}/healthz", timeout=2
            ) as response:
                if response.status == 200:
                    return True
        except (urllib.error.URLError, OSError):
            time.sleep(0.2)
    return False


def start_core(core: str, workdir: str, logs: str, port: int,
               events: str | None, chat: str | None, bot: FakeBot):
    env = dict(os.environ)
    env.update(
        {
            "MOLINK_CONFIG_DIR": workdir,
            "MOLINK_DIAG_LOG_DIR": logs,
            "MOLINK_TELEGRAM_BOT_TOKEN": BOT_TOKEN,
            "MOLINK_TELEGRAM_API_BASE": f"http://127.0.0.1:{bot.port}",
        }
    )
    if events is not None:
        env["MOLINK_TELEGRAM_EVENTS"] = events
    if chat is not None:
        env["MOLINK_TELEGRAM_CHAT_ID"] = chat
    return subprocess.Popen(
        [core, "--port", str(port), "--no-capture", "--no-input",
         "--no-clipboard"],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        errors="replace",
    )


def stop_and_collect(process: subprocess.Popen, timeout: float) -> tuple:
    process.send_signal(signal.SIGTERM)
    try:
        stdout, stderr = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        stdout, stderr = process.communicate()
        return None, stdout, stderr
    return process.returncode, stdout, stderr


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="build/molink-core")
    parser.add_argument("--workdir", default="/tmp/molink-telegram-shutdown")
    args = parser.parse_args()

    core = os.path.abspath(args.core)
    workdir = os.path.abspath(args.workdir)
    shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)
    logs = os.path.join(workdir, "diag")
    os.makedirs(logs, exist_ok=True)

    bot = FakeBot()
    bot.start()
    try:
        # Case 1: alert subscription with a bound chat.
        cfg = os.path.join(workdir, "cfg-alert")
        devs = os.path.join(workdir, "logs-alert")
        os.makedirs(cfg, exist_ok=True)
        os.makedirs(devs, exist_ok=True)
        port = free_port()
        process = start_core(core, cfg, devs, port, "alert", CHAT_ID, bot)
        ready = wait_healthz(port, 20)
        check(ready, "a host with the alert subscription starts and answers /healthz")
        code, stdout, stderr = stop_and_collect(process, 20)
        output = stdout + stderr
        check(code == 0, f"SIGTERM shuts the host down cleanly (exit {code})")
        check("(events: alert)" in stderr,
              "the startup line lists the alert event")
        check(wait_for_method(bot, "sendMessage", 1, 5),
              "the shutdown alert reached the Bot API")
        sent = methods(bot, "sendMessage")
        check(len(sent) == 1, "exactly one shutdown alert was sent")
        body = sent[0]["body"] if sent else {}
        check(str(body.get("chat_id", "")) == CHAT_ID,
              "the shutdown alert went to the configured chat")
        text = str(body.get("text", ""))
        check("服务已停止" in text, "the alert says the service stopped")
        check("收到停止信号 SIGTERM (15)" in text,
              "the alert names the stop signal")
        check("远程连接会随之断开" in text,
              "the alert warns that remote connections drop")
        check(f"telegram alert sent: shutdown ({CHAT_ID})" in stderr,
              "the core logged that the shutdown alert was sent")
        check(BOT_TOKEN not in output,
              "the log never contains the full bot token")

        # Case 2: a different subscription must not send on shutdown.
        before = len(methods(bot, "sendMessage"))
        cfg2 = os.path.join(workdir, "cfg-other")
        devs2 = os.path.join(workdir, "logs-other")
        os.makedirs(cfg2, exist_ok=True)
        os.makedirs(devs2, exist_ok=True)
        port2 = free_port()
        process2 = start_core(core, cfg2, devs2, port2, "access_request",
                              CHAT_ID, bot)
        ready2 = wait_healthz(port2, 20)
        check(ready2, "the control host starts and answers /healthz")
        code2, stdout2, stderr2 = stop_and_collect(process2, 20)
        check(code2 == 0, "the control host also exits 0 on SIGTERM")
        time.sleep(0.5)
        check(len(methods(bot, "sendMessage")) == before,
              "without the alert subscription a shutdown sends nothing")
        check("telegram alert sent: shutdown" not in stderr2,
              "the control host logs no shutdown alert line")

        # Case 3: alert subscribed but no chat bound yet; there is nowhere to
        # send, so the stop must stay silent instead of failing loudly.
        before3 = len(methods(bot, "sendMessage"))
        cfg3 = os.path.join(workdir, "cfg-unbound")
        devs3 = os.path.join(workdir, "logs-unbound")
        os.makedirs(cfg3, exist_ok=True)
        os.makedirs(devs3, exist_ok=True)
        port3 = free_port()
        process3 = start_core(core, cfg3, devs3, port3, "alert", None, bot)
        ready3 = wait_healthz(port3, 20)
        check(ready3, "a binding-mode host starts and answers /healthz")
        code3, stdout3, stderr3 = stop_and_collect(process3, 20)
        check(code3 == 0, "the unbound host exits 0 on SIGTERM")
        time.sleep(0.5)
        check(len(methods(bot, "sendMessage")) == before3,
              "an unbound host sends no shutdown alert")
        check("telegram binding:" in stderr3,
              "the unbound host still announces the binding code")
    finally:
        bot.stop()

    if FAILURES:
        print(f"telegram shutdown alert probe: {len(FAILURES)} failure(s)")
        return 1
    print("telegram shutdown alert probe: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
