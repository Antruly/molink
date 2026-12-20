#!/usr/bin/env python3
"""End-to-end check of the host's session kick (M4 Telegram disconnect reason).

The host page's session list can disconnect one viewer. The probe starts a
real core against a fake Bot API, authenticates one desktop viewer, waits until
the visit is long enough to notify, then calls `POST /api/sessions/kick`:

  * the call answers `{ok:true,id}` only on loopback;
  * the viewer's socket closes with policy code 1008 and reason
    `kicked by host` (not a normal 1000, so the page can say it was kicked);
  * the session disappears from `/api/stats` and the diag log has one
    `session.kick` line plus `session.close` with the same reason and code;
  * the `session_event` Telegram message carries the kick reason, so the phone
    says why the session ended instead of looking like a network drop;
  * a missing or unknown id is rejected (400 / 404), not silently ignored.

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It prints `  transport websocket|webtransport`, read from the
host diagnostic log, and fails when the log recorded no session at all -- a
report that does not say which path it exercised cannot be read as coverage.
`--self-test` checks the carrier and kick-log readings on synthetic input
without a host.

Usage:
    python3 tools/session_kick_probe.py --core backend/build/molink-core \
        --workdir /tmp/molink-session-kick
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
import urllib.error
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import websockets
from websockets.exceptions import ConnectionClosed

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above
from telegram_probe import (
    BOT_TOKEN,
    FakeBot,
    FAILURES,
    check,
    free_port,
    http_json,
    log_lines,
    wait_healthz,
)

CODE = "kickprobe0c0ffee5a5a5a5a5"
CHAT_ID = "424242"
HELLO = {"type": "hello", "name": "kick-probe", "intent": "desktop"}


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect/session.open; expected "
        "websocket or webtransport)"
    )


def kick_close_line(lines: list[str]) -> str | None:
    """The session.close line that names the kick, if the host logged one."""
    for line in lines:
        if ("session.close" in line and "close_code=1008" in line
                and "kicked by host" in line):
            return line
    return None


def telegram_kick_message(text: str) -> bool:
    """Whether a Telegram session_event text says it was kicked and why."""
    return "会话已断开" in text and "kicked by host" in text


def self_test() -> int:
    """The carrier and kick-log readings, on synthetic input (no host)."""
    failures = 0

    def expect(condition: bool, name: str) -> None:
        nonlocal failures
        if condition:
            print(f"  ok: {name}")
        else:
            failures += 1
            print(f"SELF-TEST FAILED: {name}")

    session_lines = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    expect(session_transport(session_lines) == "websocket",
           "WebSocket-only log")
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="kick-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text(
            "\n".join(session_lines) + "\n")
        expect(not host_session_seen(empty),
               "a log without session lines has no carrier")
        expect(host_session_seen(seen),
               "a log with a session.connect has a carrier")
    kick_line = (
        "2026-12-20T08:00:06.000+08:00 INFO session.close peer=127.0.0.1 "
        "session_id=WS0000000001 close_code=1008 reason=kicked by host"
    )
    expect(kick_close_line([kick_line]) == kick_line,
           "a session.close line with code 1008 and the kick reason is found")
    expect(kick_close_line([
        "INFO session.close close_code=1000 reason=client closed"]) is None,
          "an ordinary close is not read as a kick")
    good_text = "「host」会话已断开 | 原因：kicked by host (1008)"
    expect(telegram_kick_message(good_text),
           "telegram text with the kick reason is accepted")
    expect(not telegram_kick_message("「host」会话已断开 | 原因：客户端主动断开"),
           "telegram text without the kick reason is refused")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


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
                "long_term_code=" + CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


def api_post(url: str, token: str) -> tuple[int, dict]:
    request = urllib.request.Request(
        url,
        method="POST",
        headers={"Authorization": f"Bearer {token}"},
    )
    try:
        with urllib.request.urlopen(request, timeout=5) as response:
            return response.status, json.loads(response.read().decode())
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", "replace")
        try:
            body = json.loads(detail)
        except ValueError:
            body = {"raw": detail}
        return error.code, body


def wait_logs_for(directory: str, needle: str, timeout: float = 5.0) -> list[str]:
    """Diag lines are flushed in batches; poll until the expected line lands."""
    deadline = time.time() + timeout
    lines: list[str] = []
    while time.time() < deadline:
        lines = log_lines(directory)
        if any(needle in line for line in lines):
            return lines
        time.sleep(0.1)
    return lines


def wait_sessions(port: int, token: str, deadline: float) -> list[dict]:
    last: list[dict] = []
    while time.time() < deadline:
        try:
            stats = http_json(
                f"http://127.0.0.1:{port}/api/stats",
                headers={"Authorization": f"Bearer {token}"},
            )
            last = stats.get("sessions") or []
            if any(s.get("authenticated") for s in last):
                return last
        except Exception:  # noqa: BLE001 - retried until the deadline
            pass
        time.sleep(0.2)
    return last


async def run(core: str, workdir: Path, bot: FakeBot, port: int) -> None:
    deadline = time.time() + 30
    wait_healthz(port, 15)
    device = http_json(f"http://127.0.0.1:{port}/api/device")
    token = device.get("token", "")
    check(bool(token), "device token is available for the loopback API")

    url = f"ws://127.0.0.1:{port}/ws/session?token={CODE}"
    async with websockets.connect(url, max_size=None, open_timeout=5) as ws:
        await ws.send(json.dumps(HELLO))
        welcome = None
        connected_at = time.time()
        while time.time() < deadline:
            message = await asyncio.wait_for(ws.recv(), timeout=5)
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "welcome":
                welcome = data
                break
        check(welcome is not None, "viewer authenticated and received welcome")

        sessions = wait_sessions(port, token, time.time() + 5)
        authed = [s for s in sessions if s.get("authenticated")]
        check(len(authed) == 1, f"one authenticated session visible (got {len(authed)})")
        if not authed:
            return
        session_id = int(authed[0]["id"])
        print(f"probe: kicking session id={session_id}", flush=True)

        # session_event_gate drops visits shorter than 5 s as probes, so wait
        # past the threshold before kicking to exercise the Telegram notice.
        elapsed = time.time() - connected_at
        if elapsed < 5.6:
            await asyncio.sleep(5.6 - elapsed)

        status, body = api_post(
            f"http://127.0.0.1:{port}/api/sessions/kick?id={session_id}", token
        )
        check(status == 200 and body.get("ok") is True,
              f"kick answers 200 ok for id {session_id} (got {status} {body})")

        closed = None
        close_deadline = time.time() + 5
        try:
            while time.time() < close_deadline:
                await asyncio.wait_for(ws.recv(), timeout=3)
        except ConnectionClosed as error:
            closed = error
        except asyncio.TimeoutError:
            pass
        check(closed is not None, "viewer socket was closed by the host")
        if closed is not None:
            check(ws.close_code == 1008,
                  f"close code is 1008 policy (got {ws.close_code})")
            check(ws.close_reason == "kicked by host",
                  f"close reason names the kick (got {ws.close_reason!r})")
            print(f"probe: close code={ws.close_code} reason={ws.close_reason}")

    # The session is gone from the next stats poll, and a second kick is 404.
    gone = False
    gone_deadline = time.time() + 5
    while time.time() < gone_deadline:
        stats = http_json(
            f"http://127.0.0.1:{port}/api/stats",
            headers={"Authorization": f"Bearer {token}"},
        )
        if not any(int(s.get("id", 0)) == session_id
                   for s in stats.get("sessions") or []):
            gone = True
            break
        await asyncio.sleep(0.1)
    check(gone, "kicked session is removed from /api/stats")
    status, body = api_post(
        f"http://127.0.0.1:{port}/api/sessions/kick?id={session_id}", token
    )
    check(status == 404 and body.get("code") == "no_such_session",
          f"kicking the same id again is 404 (got {status} {body})")
    status, body = api_post(f"http://127.0.0.1:{port}/api/sessions/kick", token)
    check(status == 400 and body.get("code") == "invalid_session_id",
          f"missing id is 400 invalid_session_id (got {status} {body})")
    status, body = api_post(
        f"http://127.0.0.1:{port}/api/sessions/kick?id=99999", token
    )
    check(status == 404 and body.get("code") == "no_such_session",
          f"unknown id is 404 no_such_session (got {status} {body})")

    # Telegram: one closed event whose text carries the kick reason.
    got = bot.wait_for(1, timeout=10.0)
    check(got, f"fake Bot API received a sendMessage (requests={len(bot.requests)})")
    if got:
        with bot.lock:
            body_sent = bot.requests[-1]["body"]
        text = str(body_sent.get("text", ""))
        print("probe: telegram text =", text.replace("\n", " | "))
        check(telegram_kick_message(text),
              "telegram message says the session disconnected and carries the kick reason")
        check(str(body_sent.get("chat_id")) == CHAT_ID,
              "telegram message goes to the bound chat")

    lines = wait_logs_for(str(workdir / "diag"), "telegram.event", timeout=5.0)
    joined = "\n".join(lines)
    check("session.kick" in joined, "diag log has a session.kick line")
    check(kick_close_line(lines) is not None,
          "session.close line has code 1008 and kicked by host")
    check("telegram.event" in joined, "diag log has a telegram.event line")
    check(BOT_TOKEN not in joined, "diag log does not contain the full bot token")

    logs_dir = workdir / "diag"
    carrier = (session_transport(host_log_lines(logs_dir))
               if host_session_seen(logs_dir) else None)
    print(f"  transport {carrier or 'unknown'}", flush=True)
    problem = transport_problem(carrier)
    check(problem is None,
          problem or f"session carrier recorded: {carrier}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="backend/build/molink-core")
    parser.add_argument("--workdir", default="/tmp/molink-session-kick")
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier and kick-log readings on "
                             "synthetic input, no host")
    args = parser.parse_args()
    if args.self_test:
        return self_test()

    core = os.path.abspath(args.core)
    workdir = Path(os.path.abspath(args.workdir))
    shutil.rmtree(workdir, ignore_errors=True)
    workdir.mkdir(parents=True, exist_ok=True)
    logs = workdir / "diag"
    logs.mkdir(parents=True, exist_ok=True)
    write_settings(workdir)

    bot = FakeBot()
    bot.start()
    port = free_port()
    env = dict(os.environ)
    env.update(
        {
            "MOLINK_CONFIG_DIR": str(workdir),
            "MOLINK_DIAG_LOG_DIR": str(logs),
            "MOLINK_TELEGRAM_BOT_TOKEN": BOT_TOKEN,
            "MOLINK_TELEGRAM_CHAT_ID": CHAT_ID,
            "MOLINK_TELEGRAM_API_BASE": f"http://127.0.0.1:{bot.port}",
            "MOLINK_TELEGRAM_EVENTS": "session_event",
        }
    )
    log_path = workdir / "core.log"
    handle = open(log_path, "wb")
    process = subprocess.Popen(
        [core, "--host", "127.0.0.1", "--port", str(port),
         "--no-capture", "--no-input", "--no-clipboard"],
        env=env,
        stdout=handle,
        stderr=subprocess.STDOUT,
    )
    try:
        asyncio.run(run(core, workdir, bot, port))
    finally:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
        handle.close()
        bot.stop()

    if FAILURES:
        print(f"FAILED: {len(FAILURES)} check(s)", file=sys.stderr)
        return 1
    print("PASS: session kick")
    return 0


if __name__ == "__main__":
    sys.exit(main())
