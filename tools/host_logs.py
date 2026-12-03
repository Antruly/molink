#!/usr/bin/env python3
"""Read a host's diagnostic log over the session protocol.

Opens a picture-less session (`intent: files`) so the host's capture and
encoder are untouched, then asks for the diagnostics tail:

    python3 tools/host_logs.py --url ws://127.0.0.1:40711/ws/session \
        --code <long-term code> --lines 2000 --grep stream --save out.txt

`--grep` keeps only lines containing any of the comma separated words; the
full tail is still printed when it is short. Use `--session <token>` instead of
`--code` when a session token is available so no code use is spent.
"""
import argparse
import asyncio
import json
import sys

import websockets


async def wait_message(ws, kind: str, timeout: float) -> dict:
    deadline = asyncio.get_running_loop().time() + timeout
    while True:
        left = deadline - asyncio.get_running_loop().time()
        if left <= 0:
            raise TimeoutError(f"no {kind} before the deadline")
        raw = await asyncio.wait_for(ws.recv(), timeout=left)
        if isinstance(raw, str):
            msg = json.loads(raw)
            if msg.get("type") == kind:
                return msg


async def run(args) -> int:
    hello = {
        "type": "hello",
        "intent": "files",
        "name": "host-logs",
        "video_push": False,
        "h264_stream": False,
        "vp9_stream": False,
        "tile_deflate": False,
        "clipboard_pull": False,
    }
    if args.code:
        hello["token"] = args.code
    else:
        hello["session"] = args.session

    async with websockets.connect(
        args.url, max_size=None, open_timeout=8, ping_interval=2, ping_timeout=8
    ) as ws:
        await ws.send(json.dumps(hello))
        welcome = await wait_message(ws, "welcome", 12)
        caps = welcome.get("capabilities") or {}
        if not caps.get("logs", False):
            print(f"logs capability missing: {caps}", file=sys.stderr)
            return 2
        await ws.send(
            json.dumps({"type": "logs", "action": "tail", "lines": args.lines})
        )
        while True:
            reply = await wait_message(ws, "logs", 20)
            if reply.get("action") == "tail":
                break
        text = reply.get("tail") or ""
        if args.save:
            with open(args.save, "w", encoding="utf-8") as handle:
                handle.write(text)
        words = [w for w in (args.grep or "").split(",") if w]
        lines = text.splitlines()
        if words:
            lines = [ln for ln in lines if any(w in ln for w in words)]
        print(
            f"tail: {reply.get('size')} bytes, {reply.get('lines')} lines asked,"
            f" {len(lines)} shown after filter"
        )
        for line in lines[-args.show:]:
            print(line)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", default="ws://127.0.0.1:40711/ws/session")
    parser.add_argument("--code", default="")
    parser.add_argument("--session", default="")
    parser.add_argument("--lines", type=int, default=2000)
    parser.add_argument("--grep", default="")
    parser.add_argument("--show", type=int, default=400)
    parser.add_argument("--save", default="")
    args = parser.parse_args()
    if not args.code and not args.session:
        parser.error("one of --code or --session is required")
    return asyncio.run(run(args))


if __name__ == "__main__":
    raise SystemExit(main())
