#!/usr/bin/env python3
"""End-to-end check of the Telegram port-busy alert.

The fake Bot API records what the core sends. A TCP socket holds the core's
HTTP port, so the core fails to listen and exits with the usual
`{"event":"busy"}` line; with `MOLINK_TELEGRAM_EVENTS=alert` it must push one
message about the occupied port to the bound chat before exiting:

  * exit code 1 and the machine-readable busy line are unchanged;
  * exactly one sendMessage with the configured chat id and a text naming the
    port and the conflict;
  * the core log says the alert was sent and never contains the full token;
  * `access_request` alone sends nothing on a port conflict.

Usage:
    telegram_port_alert_probe.py --core build/molink-core --workdir /tmp/tg-port
"""

import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import time

from telegram_probe import (
    BOT_TOKEN,
    FAILURES,
    FakeBot,
    check,
    log_lines,
    methods,
    wait_for_method,
)

CHAT_ID = "424242"


def hold_port() -> socket.socket:
    """Binds a TCP listener and returns it, keeping the port busy."""
    sock = socket.socket()
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", 0))
    sock.listen(8)
    return sock


def run_busy(core: str, workdir: str, logs: str, events: str,
             port: int, bot: FakeBot) -> tuple:
    env = dict(os.environ)
    env.update(
        {
            "MOLINK_CONFIG_DIR": workdir,
            "MOLINK_DIAG_LOG_DIR": logs,
            "MOLINK_TELEGRAM_BOT_TOKEN": BOT_TOKEN,
            "MOLINK_TELEGRAM_CHAT_ID": CHAT_ID,
            "MOLINK_TELEGRAM_API_BASE": f"http://127.0.0.1:{bot.port}",
            "MOLINK_TELEGRAM_EVENTS": events,
        }
    )
    try:
        done = subprocess.run(
            [core, "--port", str(port), "--no-capture", "--no-input",
             "--no-clipboard"],
            env=env,
            capture_output=True,
            timeout=20,
            text=True,
            errors="replace",
        )
    except subprocess.TimeoutExpired:
        return None, "", "", False
    output = done.stdout + done.stderr
    return done.returncode, output, done.stderr, True


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="build/molink-core")
    parser.add_argument("--workdir", default="/tmp/molink-telegram-port")
    args = parser.parse_args()

    core = os.path.abspath(args.core)
    workdir = os.path.abspath(args.workdir)
    shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)
    logs = os.path.join(workdir, "diag")
    os.makedirs(logs, exist_ok=True)

    bot = FakeBot()
    bot.start()
    holder = hold_port()
    port = holder.getsockname()[1]
    try:
        code, output, stderr, finished = run_busy(
            core, workdir, logs, "alert", port, bot)
        check(finished, "a core with an occupied port exits instead of hanging")
        check(code == 1, "the port conflict exits with code 1")
        check('{"event":"busy","port":' + str(port) + "}" in output,
              "the machine-readable busy line still names the port")
        check(wait_for_method(bot, "sendMessage", 1, 5),
              "the port-busy alert reached the Bot API")
        sent = methods(bot, "sendMessage")
        check(len(sent) == 1, "exactly one alert message was sent")
        body = sent[0]["body"] if sent else {}
        check(str(body.get("chat_id", "")) == CHAT_ID,
              "the alert went to the configured chat")
        text = str(body.get("text", ""))
        check(str(port) in text, "the alert text carries the occupied port")
        check("已被占用" in text, "the alert says the port is taken")
        check("启动失败" in text, "the alert says startup failed")
        check(f"telegram alert sent: port {port} busy" in stderr,
              "the core logged that the alert was sent")
        check("telegram alerts to chat" in stderr,
              "the startup line includes the alert subscription")
        check("(events: alert)" in stderr,
              "the startup line lists the alert event")
        check(BOT_TOKEN not in output,
              "the log never contains the full bot token")

        before = len(methods(bot, "sendMessage"))
        code2, output2, _, finished2 = run_busy(
            core, workdir, logs, "access_request", port, bot)
        check(finished2 and code2 == 1, "the second conflict also exits 1")
        time.sleep(0.5)
        after = len(methods(bot, "sendMessage"))
        check(after == before,
              "without the alert subscription a port conflict sends nothing")
        check('{"event":"busy"' in output2, "the busy line is still printed")
    finally:
        holder.close()
        bot.stop()

    if FAILURES:
        print(f"telegram port alert probe: {len(FAILURES)} failure(s)")
        return 1
    print("telegram port alert probe: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
