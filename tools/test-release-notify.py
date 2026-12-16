#!/usr/bin/env python3
"""`tools/release_notify.py` must skip cleanly and link every asset.

CI runs this release notification after publishing a tag, so a regression here
silently drops the phone notification. A local fake Bot API records the real
request: the path carries the token (and the log must not), the body carries
the release page and a download link per asset, and the 4096-character limit
trims the tail instead of sending a message Telegram rejects.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(ROOT, "tools", "release_notify.py")
TOKEN = "123456:AAE-release-notify-secret"
CHAT = "424242"


class FakeApi:
    def __init__(self, status: int = 200) -> None:
        self.status = status
        self.requests: list[dict] = []
        self.lock = threading.Lock()
        recorder = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, format, *args):
                pass

            def do_POST(self):  # noqa: N802
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length)
                try:
                    body = json.loads(raw)
                except ValueError:
                    body = {"_raw": raw.decode("utf-8", "replace")}
                with recorder.lock:
                    recorder.requests.append({"path": self.path, "body": body})
                if recorder.status == 200:
                    payload = {"ok": True,
                               "result": {"message_id": len(recorder.requests)}}
                else:
                    payload = {"ok": False, "description": "boom"}
                answer = json.dumps(payload).encode()
                self.send_response(recorder.status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(answer)))
                self.end_headers()
                self.wfile.write(answer)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever,
                                       daemon=True)
        self.thread.start()

    @property
    def base(self) -> str:
        return f"http://127.0.0.1:{self.server.server_address[1]}"

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()


def run(args: list[str], env_extra: dict[str, str]) -> subprocess.CompletedProcess:
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("MOLINK_TELEGRAM_")}
    env.update(env_extra)
    return subprocess.run([sys.executable, SCRIPT] + args, env=env,
                          capture_output=True, text=True, check=False)


def check(condition: bool, label: str) -> None:
    if not condition:
        raise AssertionError(label)
    print(f"ok   {label}")


def main() -> int:
    with tempfile.TemporaryDirectory() as work:
        assets_dir = os.path.join(work, "artifacts")
        os.makedirs(assets_dir)
        names = ["molink_0.12.390_amd64.deb", "molink-0.12.390.AppImage",
                 "molink setup 0.12.390.exe", "molink-0.12.390.dmg"]
        for name in names:
            with open(os.path.join(assets_dir, name), "w", encoding="utf-8") as f:
                f.write("x")
        os.makedirs(os.path.join(assets_dir, "nested"))
        with open(os.path.join(assets_dir, ".hidden"), "w", encoding="utf-8") as f:
            f.write("x")

        # 1. No token: skip, zero requests, log names the missing variable.
        api = FakeApi()
        try:
            result = run(
                ["--tag", "v0.12.390", "--artifacts", assets_dir],
                {"MOLINK_TELEGRAM_API_BASE": api.base},
            )
            check(result.returncode == 0, "no token exits success")
            check(not api.requests, "no token sends nothing")
            check("release.notify skipped: MOLINK_TELEGRAM_BOT_TOKEN is not set"
                  in result.stdout, "skip log names the missing token")
        finally:
            api.close()

        # 2. Token without chat id: also a clean skip.
        api = FakeApi()
        try:
            result = run(
                ["--tag", "v0.12.390", "--artifacts", assets_dir],
                {"MOLINK_TELEGRAM_API_BASE": api.base,
                 "MOLINK_TELEGRAM_BOT_TOKEN": TOKEN},
            )
            check(result.returncode == 0, "no chat exits success")
            check(not api.requests, "no chat sends nothing")
            check("MOLINK_TELEGRAM_CHAT_ID is not set" in result.stdout,
                  "skip log names the missing chat id")
        finally:
            api.close()

        # 3. Full path: links the release page and each regular asset, and
        #    keeps the token out of stdout/stderr.
        api = FakeApi()
        try:
            result = run(
                ["--tag", "v0.12.390", "--artifacts", assets_dir,
                 "--repo", "Antruly/molink", "--channel", "prerelease"],
                {"MOLINK_TELEGRAM_API_BASE": api.base,
                 "MOLINK_TELEGRAM_BOT_TOKEN": TOKEN,
                 "MOLINK_TELEGRAM_CHAT_ID": CHAT},
            )
            check(result.returncode == 0, "send exits success")
            check(len(api.requests) == 1, "one sendMessage")
            req = api.requests[0]
            check(req["path"] == f"/bot{TOKEN}/sendMessage",
                  "post goes to /bot<token>/sendMessage")
            check(req["body"]["chat_id"] == CHAT, "chat id is passed")
            check(req["body"].get("disable_web_page_preview") is True,
                  "preview is disabled")
            text = req["body"]["text"]
            check("https://github.com/Antruly/molink/releases/tag/v0.12.390"
                  in text, "message links the release page")
            check("开发测试构建" in text, "pre-release channel is labelled")
            for name in names:
                encoded = name.replace(" ", "%20")
                check(name in text, f"message names asset {name}")
                check("https://github.com/Antruly/molink/releases/download/"
                      f"v0.12.390/{encoded}" in text,
                      f"message links asset {name}")
            check(".hidden" not in text and "nested" not in text,
                  "hidden files and directories are not listed")
            check("release.notify tag=v0.12.390" in result.stdout,
                  "success log line")
            check("assets=4" in result.stdout, "success log counts assets")
            check("status=200" in result.stdout, "success log has status")
            check(TOKEN not in result.stdout and TOKEN not in result.stderr,
                  "token does not appear in logs")
            check("123456:***" in result.stdout, "bot id is masked in the log")
        finally:
            api.close()

        # 4. Formal release wording differs from a pre-release.
        api = FakeApi()
        try:
            result = run(
                ["--tag", "v0.13.0", "--artifacts", assets_dir,
                 "--channel", "release"],
                {"MOLINK_TELEGRAM_API_BASE": api.base,
                 "MOLINK_TELEGRAM_BOT_TOKEN": TOKEN,
                 "MOLINK_TELEGRAM_CHAT_ID": CHAT},
            )
            check(result.returncode == 0, "formal send exits success")
            check("正式版本" in api.requests[0]["body"]["text"],
                  "formal release is labelled")
        finally:
            api.close()

        # 5. A Bot API error is reported, not swallowed, and still masks the
        #    token.
        api = FakeApi(status=500)
        try:
            result = run(
                ["--tag", "v0.12.390", "--artifacts", assets_dir],
                {"MOLINK_TELEGRAM_API_BASE": api.base,
                 "MOLINK_TELEGRAM_BOT_TOKEN": TOKEN,
                 "MOLINK_TELEGRAM_CHAT_ID": CHAT},
            )
            check(result.returncode != 0, "failed send exits non-zero")
            check("status=500" in result.stderr, "failure log has status")
            check(TOKEN not in result.stderr, "failure log hides the token")
        finally:
            api.close()

        # 6. Too many assets: the message must stay under Telegram's limit and
        #    say how many were left out.
        api = FakeApi()
        try:
            many = os.path.join(work, "many")
            os.makedirs(many)
            for index in range(120):
                with open(os.path.join(many, f"molink-package-{index:03d}-"
                                       f"long-name-0.12.390.bin"), "w") as f:
                    f.write("x")
            result = run(
                ["--tag", "v0.12.390", "--artifacts", many],
                {"MOLINK_TELEGRAM_API_BASE": api.base,
                 "MOLINK_TELEGRAM_BOT_TOKEN": TOKEN,
                 "MOLINK_TELEGRAM_CHAT_ID": CHAT},
            )
            check(result.returncode == 0, "long message exits success")
            text = api.requests[0]["body"]["text"]
            check(len(text) <= 4096, "message stays within 4096 characters")
            check("另有" in text, "message says some assets were omitted")
            check("资产（120 个）" in text, "total asset count is preserved")
        finally:
            api.close()

    print("PASS: release notify")
    return 0


if __name__ == "__main__":
    sys.exit(main())
