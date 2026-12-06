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
  the core log or the diag log.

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
CHAT_ID = "424242"


def check(condition: bool, message: str) -> bool:
    if condition:
        print(f"ok: {message}")
        return True
    print(f"FAIL: {message}", file=sys.stderr)
    FAILURES.append(message)
    return False


class FakeBot:
    """Minimal Bot API: records every sendMessage and answers ok:true."""

    def __init__(self) -> None:
        self.requests = []
        self.lock = threading.Lock()
        self.changed = threading.Condition(self.lock)
        recorder = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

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
                answer = json.dumps(
                    {"ok": True, "result": {"message_id": len(recorder.requests)}}
                ).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(answer)))
                self.end_headers()
                self.wfile.write(answer)

            def log_message(self, format: str, *args: object) -> None:
                # Quiet: the probe prints its own evidence.
                del format, args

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

    def snapshot(self):
        with self.lock:
            return list(self.requests)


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

    async def close(self) -> None:
        await self.ws.close()


async def scenario(port: int, bot: FakeBot, timeout: float,
                   session_token: str) -> None:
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

    await first.close()
    await second.close()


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
        asyncio.run(scenario(port, bot, args.timeout, session_token))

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
        for line in notify:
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
