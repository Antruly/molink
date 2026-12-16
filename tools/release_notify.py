#!/usr/bin/env python3
"""Push a "release built" message to Telegram after a release is published.

`Release Desktop` publishes every asset under one tag and then calls this
script with the tag and the artifact directory. The message links the release
page and each asset so the phone can open the build without a computer.

The bot token and chat id come from the repository's CI secrets/variables
(`MOLINK_TELEGRAM_BOT_TOKEN`, `MOLINK_TELEGRAM_CHAT_ID`), never from the
repository tree. When either is missing the script prints one skip line and
exits 0: a release without Telegram configured is still a valid release.

Usage:
    python3 tools/release_notify.py --tag v0.12.389 --artifacts artifacts \\
        --repo Antruly/molink --channel prerelease
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

DEFAULT_API_BASE = "https://api.telegram.org"
MAX_MESSAGE_CHARS = 4096


def mask_token(token: str) -> str:
    """Only the numeric bot id is safe to print; the secret half never is."""
    bot_id = token.split(":", 1)[0]
    return f"{bot_id}:***" if bot_id else "***"


def collect_assets(directory: str | None) -> list[str]:
    if not directory:
        return []
    root = Path(directory)
    if not root.is_dir():
        return []
    names = []
    for entry in sorted(root.iterdir()):
        if entry.is_file() and not entry.name.startswith("."):
            names.append(entry.name)
    return names


def download_base(release_url: str, tag: str) -> str:
    """GitHub serves assets at /releases/download/<tag>/<name>."""
    if "/releases/tag/" in release_url:
        prefix = release_url.split("/releases/tag/", 1)[0]
        return f"{prefix}/releases/download/{urllib.parse.quote(tag)}"
    return f"{release_url.rstrip('/')}/download/{urllib.parse.quote(tag)}"


def asset_url(release_url: str, tag: str, name: str) -> str:
    return f"{download_base(release_url, tag)}/{urllib.parse.quote(name)}"


def build_message(tag: str, release_url: str, assets: list[str],
                  channel: str) -> str:
    header = [
        f"moLink {tag} 发布完成（开发测试构建）"
        if channel == "prerelease"
        else f"moLink {tag} 发布完成（正式版本）",
        "",
        f"发布页：{release_url}",
    ]
    if not assets:
        return "\n".join(header)

    shown = list(assets)
    omitted = 0
    while True:
        lines = header + ["", f"资产（{len(assets)} 个）："]
        for name in shown:
            lines.append(f"• {name}")
            lines.append(asset_url(release_url, tag, name))
        if omitted:
            lines.append(f"…另有 {omitted} 个资产，见发布页")
        message = "\n".join(lines)
        if len(message) <= MAX_MESSAGE_CHARS or not shown:
            return message
        # Drop from the tail until the message fits; the release page link
        # above still lists every asset.
        shown.pop()
        omitted += 1


def skip_reason(env: dict[str, str]) -> str | None:
    if not env.get("MOLINK_TELEGRAM_BOT_TOKEN", "").strip():
        return "MOLINK_TELEGRAM_BOT_TOKEN is not set"
    if not env.get("MOLINK_TELEGRAM_CHAT_ID", "").strip():
        return "MOLINK_TELEGRAM_CHAT_ID is not set"
    return None


def send_message(api_base: str, token: str, chat_id: str, text: str,
                 timeout: float = 15.0) -> tuple[int, str]:
    """POST sendMessage. Returns (status, response body); status 0 on error."""
    url = f"{api_base.rstrip('/')}/bot{token}/sendMessage"
    payload = json.dumps({
        "chat_id": chat_id,
        "text": text,
        "disable_web_page_preview": True,
    }).encode("utf-8")
    request = urllib.request.Request(
        url, data=payload, method="POST",
        headers={"Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status, response.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode("utf-8", "replace")
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        return 0, str(exc)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True, help="release tag, e.g. v0.12.389")
    parser.add_argument("--artifacts", default="",
                        help="directory holding the published assets")
    parser.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY",
                                                         "Antruly/molink"))
    parser.add_argument("--release-url", default="")
    parser.add_argument("--channel", choices=("prerelease", "release"),
                        default="prerelease")
    args = parser.parse_args(argv)

    env = dict(os.environ)
    reason = skip_reason(env)
    if reason:
        print(f"release.notify skipped: {reason}")
        return 0

    token = env["MOLINK_TELEGRAM_BOT_TOKEN"].strip()
    chat_id = env["MOLINK_TELEGRAM_CHAT_ID"].strip()
    api_base = env.get("MOLINK_TELEGRAM_API_BASE", "").strip() or DEFAULT_API_BASE
    tag = args.tag
    release_url = args.release_url.strip() or (
        f"https://github.com/{args.repo}/releases/tag/{urllib.parse.quote(tag)}"
    )
    assets = collect_assets(args.artifacts)
    text = build_message(tag, release_url, assets, args.channel)

    started = time.monotonic()
    status, body = send_message(api_base, token, chat_id, text)
    elapsed_ms = int((time.monotonic() - started) * 1000)
    bot = mask_token(token)
    if status == 200 and '"ok":true' in body.replace(" ", ""):
        print(f"release.notify tag={tag} chat={chat_id} bot={bot} "
              f"assets={len(assets)} channel={args.channel} "
              f"status={status} ms={elapsed_ms}")
        return 0
    safe_body = body.replace(token, "***")[:200]
    print(f"release.notify failed tag={tag} chat={chat_id} bot={bot} "
          f"status={status} ms={elapsed_ms} body={safe_body}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
