#!/usr/bin/env python3
"""End-to-end check of Telegram access-request alerts.

A local HTTP server impersonates the Bot API (MOLINK_TELEGRAM_API_BASE), the
real core is started against it, and an unauthenticated viewer asks for access
the way a phone or browser would. The probe then asserts what the host sent:

* one `sendMessage` per pending request, to the configured chat id, carrying
  the requester and peer address in plain text;
* no second message while the same request is still pending (the registry id
  is the exactly-once key);
* a second requester gets its own message;
* a `telegram.notify` diag line per delivery, and no full bot token in either
  the core log or the diag log;
* inbound `/approve` / `/deny`: a command from another chat is ignored, the
  bound chat's command authenticates the waiting viewer and is confirmed back,
  a stale id is answered as gone, and every command writes a `telegram.command`
  diag line;
* inline buttons: every alert carries 允许 / 拒绝 whose `callback_data` is a
  one-shot token; a press from another chat does nothing, the bound chat's
  press approves and admits the viewer, the keyboard is stripped from the
  decided message, and replaying the same button is answered as already
  handled;
* `session_event` subscription: a wrong verification code produces one failed
  sign-in message, and each authenticated viewer that disconnects produces one
  close message with its peer and duration, while a denied (never
  authenticated) connection produces none.

Usage:
    telegram_probe.py --core build/molink-core --workdir /tmp/tg-probe
"""

import argparse
import asyncio
import json
import os
import shutil
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import websockets

FAILURES = []
BOT_TOKEN = "123456:AAE-probe-secret"
BOT_NAME = "molink_probe_bot"
CHAT_ID = "424242"


def check(condition: bool, message: str) -> bool:
    if condition:
        print(f"ok: {message}")
        return True
    print(f"FAIL: {message}", file=sys.stderr)
    FAILURES.append(message)
    return False


class FakeBot:
    """Minimal Bot API: records sendMessage calls and serves queued updates."""

    def __init__(self) -> None:
        self.requests = []
        self.updates = []
        self.next_update_id = 100
        self.lock = threading.Lock()
        self.changed = threading.Condition(self.lock)
        recorder = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def _answer(self, payload: dict) -> None:
                answer = json.dumps(payload, ensure_ascii=False).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(answer)))
                self.end_headers()
                self.wfile.write(answer)

            def do_POST(self):  # noqa: N802 - http.server API
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length)
                try:
                    body = json.loads(raw)
                except ValueError:
                    body = {"_invalid": raw.decode("utf-8", "replace")}
                with recorder.lock:
                    recorder.requests.append({"path": self.path, "body": body})
                    recorder.changed.notify_all()
                self._answer(
                    {"ok": True, "result": {"message_id": len(recorder.requests)}}
                )

            def do_GET(self):  # noqa: N802 - http.server API
                # getUpdates?offset=N: everything at or after N, as the Bot API
                # does. The probe queues one update at a time.
                query = {}
                if "?" in self.path:
                    from urllib.parse import parse_qs

                    query = parse_qs(self.path.split("?", 1)[1])
                offset = int(query.get("offset", ["0"])[0])
                with recorder.lock:
                    pending = [
                        item for item in recorder.updates
                        if item["update_id"] >= offset
                    ]
                    recorder.get_updates += 1
                self._answer({"ok": True, "result": pending})

            def log_message(self, format: str, *args: object) -> None:
                # Quiet: the probe prints its own evidence.
                del format, args

        self.get_updates = 0
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def start(self) -> None:
        self.thread.start()

    def stop(self) -> None:
        self.server.shutdown()
        self.server.server_close()

    def wait_for(self, count: int, timeout: float) -> bool:
        deadline = time.time() + timeout
        with self.lock:
            while len(self.requests) < count:
                left = deadline - time.time()
                if left <= 0:
                    return False
                self.changed.wait(left)
        return True

    def push_command(self, text: str, chat: str = CHAT_ID,
                     when: float | None = None,
                     kind: str = "private") -> int:
        """Queues one text message, the way the user would type it."""
        with self.lock:
            update_id = self.next_update_id
            self.next_update_id += 1
            self.updates.append(
                {
                    "update_id": update_id,
                    "message": {
                        "message_id": update_id,
                        "date": int(when if when is not None else time.time()),
                        "chat": {"id": int(chat), "type": kind},
                        "text": text,
                    },
                }
            )
            return update_id

    def push_callback(self, query_id: str, data: str,
                      chat: str = CHAT_ID,
                      message_id: int = 900) -> int:
        """Queues one inline-keyboard press from @p chat."""
        with self.lock:
            update_id = self.next_update_id
            self.next_update_id += 1
            self.updates.append(
                {
                    "update_id": update_id,
                    "callback_query": {
                        "id": query_id,
                        "data": data,
                        "message": {
                            "message_id": message_id,
                            "date": int(time.time()),
                            "chat": {"id": int(chat)},
                        },
                    },
                }
            )
            return update_id

    def snapshot(self):
        with self.lock:
            return list(self.requests)


def wait_for_method(bot: FakeBot, method: str, count: int,
                    timeout: float) -> bool:
    """Waits until at least @p count calls to @p method were recorded."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        if sum(1 for item in bot.snapshot()
               if item["path"].endswith("/" + method)) >= count:
            return True
        time.sleep(0.1)
    return False


def methods(bot: FakeBot, method: str):
    return [item for item in bot.snapshot()
            if item["path"].endswith("/" + method)]


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def http_json(url: str, method: str = "GET", headers=None):
    request = urllib.request.Request(url, method=method, headers=headers or {})
    try:
        with urllib.request.urlopen(request, timeout=5) as response:
            return json.loads(response.read().decode())
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", "replace")
        raise RuntimeError(f"{method} {url} -> {error.code}: {detail}") from None


def wait_healthz(port: int, timeout: float) -> dict:
    deadline = time.time() + timeout
    last_error = None
    while time.time() < deadline:
        try:
            return http_json(f"http://127.0.0.1:{port}/healthz")
        except Exception as error:  # noqa: BLE001 - retried until the deadline
            last_error = error
            time.sleep(0.2)
    raise RuntimeError(f"core did not answer /healthz: {last_error}")


class Requester:
    """A viewer that asks for access and keeps waiting for the answer.

    The connection stays open on purpose: a viewer that hangs up also cancels
    its pending request, and a cancelled request is not announced.
    """

    def __init__(self, ws, name: str, client: str) -> None:
        self.ws = ws
        self.name = name
        self.client = client
        self.id = 0

    @classmethod
    async def open(cls, port: int, name: str, client: str) -> "Requester":
        ws = await websockets.connect(
            f"ws://127.0.0.1:{port}/ws/session", max_size=None, open_timeout=10
        )
        deadline = time.time() + 10
        while time.time() < deadline:
            raw = await asyncio.wait_for(ws.recv(), timeout=10)
            if isinstance(raw, (bytes, bytearray)):
                continue
            if json.loads(raw).get("type") == "hello_required":
                break
        else:
            raise RuntimeError("the host never sent hello_required")
        requester = cls(ws, name, client)
        await requester._send_request()
        return requester

    async def _send_request(self) -> None:
        await self.ws.send(
            json.dumps(
                {
                    "type": "request-access",
                    "name": self.name,
                    "client": self.client,
                    "intent": "files",
                }
            )
        )
        deadline = time.time() + 10
        while time.time() < deadline:
            raw = await asyncio.wait_for(self.ws.recv(), timeout=10)
            if isinstance(raw, (bytes, bytearray)):
                continue
            message = json.loads(raw)
            if message.get("type") == "error":
                raise RuntimeError(f"request-access refused: {message}")
            if message.get("type") == "access-requested":
                self.id = int(message["id"])
                return
        raise RuntimeError("no access-requested answer")

    async def repeat(self) -> int:
        """Send the same request again; the host must keep the same id."""
        await self._send_request()
        return self.id

    async def wait_for_type(self, wanted: str, timeout: float) -> bool:
        """Waits for one JSON message of @p wanted, skipping binary frames."""
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                return False
            try:
                raw = await asyncio.wait_for(self.ws.recv(), timeout=left)
            except asyncio.TimeoutError:
                return False
            if isinstance(raw, (bytes, bytearray)):
                continue
            if json.loads(raw).get("type") == wanted:
                return True

    async def close(self) -> None:
        await self.ws.close()


async def bad_hello(port: int, wrong_code: str, name: str) -> None:
    """Sends one hello with a wrong credential and waits for the refusal."""
    ws = await websockets.connect(
        f"ws://127.0.0.1:{port}/ws/session", max_size=None, open_timeout=10
    )
    try:
        deadline = time.time() + 10
        while time.time() < deadline:
            raw = await asyncio.wait_for(ws.recv(), timeout=10)
            if isinstance(raw, (bytes, bytearray)):
                continue
            if json.loads(raw).get("type") == "hello_required":
                break
        else:
            raise RuntimeError("the host never sent hello_required")
        await ws.send(
            json.dumps(
                {
                    "type": "hello",
                    "token": wrong_code,
                    "name": name,
                    "client": "probe-x",
                }
            )
        )
        while time.time() < deadline:
            raw = await asyncio.wait_for(ws.recv(), timeout=10)
            if isinstance(raw, (bytes, bytearray)):
                continue
            if json.loads(raw).get("type") == "error":
                return
        raise RuntimeError("the wrong hello was not refused")
    finally:
        try:
            await ws.close()
        except Exception:  # noqa: BLE001 - the host may have closed first
            pass


async def scenario(port: int, bot: FakeBot, timeout: float,
                   session_token: str, wrong_code: str) -> None:
    first = await Requester.open(port, "探针手机", "probe-client")
    print(f"request-access id={first.id}")
    check(first.id > 0, "the host assigned a pending request id")

    check(bot.wait_for(1, timeout), "one sendMessage reached the bot")
    if not bot.snapshot():
        return
    first_message = bot.snapshot()[0]
    check(first_message["path"] == f"/bot{BOT_TOKEN}/sendMessage",
          "the request went to /bot<token>/sendMessage")
    body = first_message["body"]
    check(body.get("chat_id") == CHAT_ID, "the configured chat id is used")
    text = body.get("text", "")
    check("探针手机" in text, "the requester name is in the message")
    check("127.0.0.1" in text, "the peer address is in the message")
    check("probe-client" in text, "the client name is in the message")
    print("sendMessage body: " + json.dumps(body, ensure_ascii=False))

    # The same pending request must not be announced twice.
    same_id = await first.repeat()
    check(same_id == first.id, "a repeated request keeps its pending id")
    await asyncio.sleep(3.5)
    check(len(bot.snapshot()) == 1,
          "a pending request is announced once, not on every tick")

    # Answer the first request before a second viewer asks: the registry keeps
    # one pending entry per peer, so a second request from 127.0.0.1 would
    # replace the first instead of queuing beside it.
    answer = http_json(
        f"http://127.0.0.1:{port}/api/access/approve?id={first.id}",
        method="POST",
        headers={"Authorization": f"Bearer {session_token}"},
    )
    check(answer.get("ok") is True, "the first request is approved")

    second = await Requester.open(port, "第二台设备", "probe-b")
    check(second.id != first.id, "a second requester gets a new id")
    check(bot.wait_for(2, timeout), "the second requester is announced")
    if len(bot.snapshot()) >= 2:
        second_text = bot.snapshot()[1]["body"].get("text", "")
        check("第二台设备" in second_text,
              "the second message names the second requester")

    answer = http_json(
        f"http://127.0.0.1:{port}/api/access/approve?id={second.id}",
        method="POST",
        headers={"Authorization": f"Bearer {session_token}"},
    )
    check(answer.get("ok") is True, "the second request is approved")
    await asyncio.sleep(1.5)
    check(len(bot.snapshot()) == 2,
          "answering each request produced no extra message")

    # Inbound approval: a command from another chat must change nothing, the
    # bound chat's /approve must authenticate that viewer, and a stale id must
    # be answered as gone.
    third = await Requester.open(port, "第三台设备", "probe-c")
    check(bot.wait_for(3, timeout), "the third requester is announced")
    await asyncio.sleep(3.5)
    check(len(bot.snapshot()) == 3,
          "the third alert is not duplicated by getUpdates polling")

    bot.push_command(f"/approve {third.id}", chat="999999")
    await asyncio.sleep(4.5)
    check(len(bot.snapshot()) == 3,
          "a command from another chat changes nothing and gets no reply")
    check(not await third.wait_for_type("welcome", 1.0),
          "a command from another chat does not authenticate the viewer")

    bot.push_command(f"/approve@{BOT_NAME} {third.id}")
    check(bot.wait_for(4, timeout + 5),
          "the bound chat's /approve is confirmed back to the chat")
    confirmation = bot.snapshot()[3]["body"].get("text", "")
    check("已允许" in confirmation and f"#{third.id}" in confirmation,
          "the confirmation names the approved request")
    print("confirmation: " + confirmation)
    check(await third.wait_for_type("welcome", 5.0),
          "the viewer receives welcome after the chat approval")

    bot.push_command("/approve 9999")
    check(bot.wait_for(5, timeout + 5),
          "a stale request id is still answered")
    stale = bot.snapshot()[4]["body"].get("text", "")
    check("已不存在" in stale, "a stale id is reported as gone")

    fourth = await Requester.open(port, "第四台设备", "probe-d")
    check(bot.wait_for(6, timeout), "the fourth requester is announced")
    bot.push_command(f"/deny {fourth.id}")
    check(bot.wait_for(7, timeout + 5), "the deny command is confirmed")
    denied = bot.snapshot()[6]["body"].get("text", "")
    check("已拒绝" in denied and f"#{fourth.id}" in denied,
          "the deny confirmation names the request")
    print("deny confirmation: " + denied)

    # Session events: one wrong credential, then the authenticated viewers
    # disconnect. The denied fourth viewer never authenticated, so it must not
    # produce a close message.
    await bad_hello(port, wrong_code, "探针失败")
    check(bot.wait_for(8, timeout), "a failed sign-in is announced")
    if len(bot.snapshot()) >= 8:
        failed = bot.snapshot()[7]["body"].get("text", "")
        check("登录尝试失败" in failed and "探针失败" in failed,
              "the failed sign-in names the viewer")
        check("127.0.0.1" in failed and "方式：验证码" in failed,
              "the failed sign-in carries the peer and method")
        print("failed sign-in: " + failed.replace("\n", " | "))

    await first.close()
    await second.close()
    await third.close()
    await fourth.close()
    check(bot.wait_for(11, timeout + 5),
          "disconnecting authenticated viewers is announced")
    await asyncio.sleep(1.5)
    texts = [item["body"].get("text", "") for item in bot.snapshot()]
    closed = [text for text in texts if "会话已断开" in text]
    check(len(closed) == 3,
          "each authenticated session produces one close message")
    check(all("127.0.0.1" in text and "时长：" in text for text in closed),
          "every close message carries the peer and duration")
    check(not any("第四台设备" in text for text in closed),
          "a denied connection that never authenticated is not reported")
    for text in closed:
        print("session close: " + text.replace("\n", " | "))

    # Inline buttons: every alert carries an allow/deny keyboard whose data is
    # a one-shot token. A press from another chat must be ignored, the bound
    # chat's press must approve and admit the viewer, the keyboard must be
    # stripped from the decided message, and a replay of the same button must
    # be answered as already handled instead of approving again.
    fifth = await Requester.open(port, "第五台设备", "probe-e")
    check(wait_for_method(bot, "sendMessage", 12, timeout + 5),
          "the fifth requester is announced with a keyboard")
    alerts = methods(bot, "sendMessage")
    check(len(alerts) == 12, "the fifth alert is the twelfth message")
    keyboard = alerts[11]["body"].get("reply_markup", {}).get(
        "inline_keyboard", [])
    check(len(keyboard) == 1 and len(keyboard[0]) == 2,
          "the alert offers one row with allow and deny")
    if len(keyboard) == 1 and len(keyboard[0]) == 2:
        allow_data = keyboard[0][0].get("callback_data", "")
        deny_data = keyboard[0][1].get("callback_data", "")
        check(keyboard[0][0].get("text") == "允许" and
              keyboard[0][1].get("text") == "拒绝",
              "the buttons are labelled 允许 / 拒绝")
        check(allow_data.startswith(f"ap|{fifth.id}|") and
              len(allow_data) <= 64,
              "the allow button carries the request id and a token")
        check(deny_data.startswith(f"dn|{fifth.id}|"),
              "the deny button carries the request id and a token")
        print("keyboard: " + json.dumps(keyboard, ensure_ascii=False))

        bot.push_callback("cb-other", allow_data, chat="999999")
        await asyncio.sleep(4.5)
        check(not methods(bot, "answerCallbackQuery"),
              "a press from another chat is never answered")
        check(not await fifth.wait_for_type("welcome", 1.0),
              "a press from another chat does not authenticate the viewer")

        bot.push_callback("cb-allow", allow_data)
        check(wait_for_method(bot, "answerCallbackQuery", 1, timeout + 5),
              "the bound chat's press is answered")
        answered = methods(bot, "answerCallbackQuery")[0]["body"]
        check(answered.get("callback_query_id") == "cb-allow",
              "the answer names the press it answers")
        check("已允许" in answered.get("text", "") and
              f"#{fifth.id}" in answered.get("text", ""),
              "the press is acknowledged with its decision")
        check(answered.get("show_alert") is False,
              "an accepted press is a quiet answer")
        print("callback answer: " + json.dumps(answered, ensure_ascii=False))
        check(await fifth.wait_for_type("welcome", 5.0),
              "the viewer is admitted after the button press")

        check(wait_for_method(bot, "editMessageReplyMarkup", 1, timeout + 5),
              "the decided alert loses its keyboard")
        cleared = methods(bot, "editMessageReplyMarkup")[0]["body"]
        check(cleared.get("reply_markup", {}).get("inline_keyboard") == [],
              "the keyboard is cleared, not replaced")
        check(cleared.get("message_id") == 12,
              "the cleared message is the alert that carried the buttons")

        bot.push_callback("cb-again", allow_data)
        check(wait_for_method(bot, "answerCallbackQuery", 2, timeout + 5),
              "a replayed press is still answered")
        replay = methods(bot, "answerCallbackQuery")[1]["body"]
        check("已不存在" in replay.get("text", ""),
              "a replayed press is reported as already handled")
        check(replay.get("show_alert") is True,
              "a replayed press is shown as a modal")
        print("replay answer: " + json.dumps(replay, ensure_ascii=False))
    else:
        print("FAIL: the fifth alert carried no keyboard", file=sys.stderr)
        FAILURES.append("the fifth alert carried no keyboard")
    await fifth.close()
    # Give the notifier one tick to flush its last audit line.
    await asyncio.sleep(1.5)


def log_lines(directory: str):
    lines = []
    for name in sorted(os.listdir(directory)):
        if name.startswith("molink-") and name.endswith(".log"):
            with open(os.path.join(directory, name), "r", encoding="utf-8",
                      errors="replace") as handle:
                lines.extend(handle.read().splitlines())
    return lines


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default="build/molink-core")
    parser.add_argument("--workdir", default="/tmp/molink-telegram-probe")
    parser.add_argument("--timeout", type=float, default=15.0)
    args = parser.parse_args()

    core = os.path.abspath(args.core)
    workdir = os.path.abspath(args.workdir)
    shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)
    logs = os.path.join(workdir, "diag")
    os.makedirs(logs, exist_ok=True)

    bot = FakeBot()
    bot.start()
    port = free_port()
    env = dict(os.environ)
    env.update(
        {
            "MOLINK_CONFIG_DIR": workdir,
            "MOLINK_DIAG_LOG_DIR": logs,
            "MOLINK_TELEGRAM_BOT_TOKEN": BOT_TOKEN,
            "MOLINK_TELEGRAM_CHAT_ID": CHAT_ID,
            "MOLINK_TELEGRAM_API_BASE": f"http://127.0.0.1:{bot.port}",
            "MOLINK_TELEGRAM_EVENTS": "access_request,session_event,alert",
        }
    )
    log_path = os.path.join(workdir, "core.log")
    log_handle = open(log_path, "wb")
    process = subprocess.Popen(
        [core, "--port", str(port), "--no-capture", "--no-input",
         "--no-clipboard"],
        env=env,
        stdout=log_handle,
        stderr=subprocess.STDOUT,
    )
    exit_code = 0
    try:
        health = wait_healthz(port, args.timeout)
        check(health.get("ok") is not False, "/healthz answers")
        print(f"healthz: {json.dumps(health, ensure_ascii=False)[:200]}")

        # Approving through the API needs a session token; /api/device and
        # /api/login are the loopback doors a local page uses.
        device = http_json(f"http://127.0.0.1:{port}/api/device")
        code = device.get("code", {}).get("value", "")
        check(bool(code), "/api/device exposes the current verification code")
        # /api/login is also behind the shell gate: the local page presents the
        # per-launch client token in a header and the code as the bearer.
        with open(os.path.join(workdir, "client_token"), "r",
                  encoding="utf-8") as handle:
            client_token = handle.read().strip()
        login = http_json(
            f"http://127.0.0.1:{port}/api/login",
            method="POST",
            headers={
                "Authorization": f"Bearer {code}",
                "X-MoLink-Client": client_token,
            },
        )
        session_token = login.get("session_token", "")
        check(bool(session_token), "/api/login returned a session token")
        # A hello must be refused for a code that is not the current one.
        wrong_code = "000000" if code != "000000" else "111111"
        asyncio.run(
            scenario(port, bot, args.timeout, session_token, wrong_code)
        )

        # The stats panel reads the notifier through /api/stats. Its counters
        # must be the same ones the log lines are built from, and the token
        # must never travel in that payload.
        stats_doc = http_json(
            f"http://127.0.0.1:{port}/api/stats",
            headers={"Authorization": f"Bearer {session_token}"},
        )
        telegram = stats_doc.get("telegram") or {}
        check(telegram.get("enabled") is True,
              "/api/stats reports telegram alerts enabled")
        check(telegram.get("chat_id") == CHAT_ID,
              "/api/stats reports the bound chat id")
        check(telegram.get("access_requests") is True,
              "/api/stats reports the access_request subscription")
        check(telegram.get("session_events") is True,
              "/api/stats reports the session_event subscription")
        check(telegram.get("alerts") is True,
              "/api/stats reports the alert subscription")
        check((telegram.get("sent") or 0) >= 3,
              "/api/stats counts the announced requests")
        check((telegram.get("commands") or 0) >= 3,
              "/api/stats counts the chat commands")
        check(BOT_TOKEN not in json.dumps(stats_doc),
              "the full bot token never reaches /api/stats")
        print("stats.telegram: "
              + json.dumps(telegram, ensure_ascii=False, sort_keys=True))

        with open(log_path, "r", encoding="utf-8", errors="replace") as handle:
            core_log = handle.read()
        check(f"via bot 123456:***" in core_log,
              "the startup line prints only the masked bot id")
        check(BOT_TOKEN not in core_log,
              "the full bot token never reaches the core log")

        lines = log_lines(logs)
        notify = [line for line in lines if "telegram.notify" in line]
        sent = [line for line in notify if "alert sent" in line]
        check(len(sent) >= 2, "each delivery wrote a telegram.notify line")
        commands = [line for line in lines if "telegram.command" in line]
        check(any("approve" in line and "result=ok" in line
                  for line in commands),
              "the approved command is audited")
        check(any("deny" in line and "result=ok" in line for line in commands),
              "the denied command is audited")
        check(any("result=missing" in line for line in commands),
              "a stale id is audited as missing")
        check(any("via=button" in line and "result=ok" in line
                  for line in commands),
              "the button approval is audited")
        check(any("result=missing" in line and ":: button" in line
                  for line in commands),
              "a replayed button is audited as missing")
        check(any("ignored messages" in line for line in lines),
              "messages from other chats are counted")
        events = [line for line in lines if "telegram.event" in line]
        check(sum(1 for line in events if " closed" in line) >= 3,
              "each close message is audited as telegram.event closed")
        check(any("auth_failed" in line for line in events),
              "the failed sign-in is audited as telegram.event auth_failed")
        for line in notify + commands + events:
            print("diag: " + line)
        diag_text = "\n".join(lines)
        check(BOT_TOKEN not in diag_text,
              "the full bot token never reaches the diag log")
    except Exception as error:  # noqa: BLE001 - the probe reports, not raises
        print(f"FAIL: {error}", file=sys.stderr)
        FAILURES.append(str(error))
    finally:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
        log_handle.close()
        bot.stop()

    if FAILURES:
        print(f"\n{len(FAILURES)} failure(s)")
        exit_code = 1
    else:
        print("\ntelegram probe: all checks passed")
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
