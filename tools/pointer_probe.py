#!/usr/bin/env python3
"""Drive one pointer gesture against a moLink host and time what comes back.

The browser hides a gesture's real shape: a drag that "stops" could be a lost
button on the host, a capture gap on the client, or simply no frames while the
encoder restarts. This probe takes the browser out of the picture: it opens a
desktop session over the same WebSocket protocol, sends exactly one gesture,
and reports the frames received while the gesture runs plus the ready/release
timeline. What is left is the host side, which the test matrix can then blame
or clear.

Examples (token is the session token from /api/device or the host's
`sessions` file; a one-shot code works too and is spent once):

    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --action drag --from 0.05,0.05 --to 0.95,0.95 --duration 4
    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --action click --at 0.5,0.42
    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --action type --text "hello"
    pointer_probe.py --url ws://127.0.0.1:40711 --session <token> \
        --script steps.json      # click/type/key/chord/drag/wheel/clipboard steps

Clipboard steps: `{"clipboard": {"set": "text"}}` writes the host clipboard,
`{"clipboard": "get"}` asks for it, and `{"clipboard_wait": 3}` idles while the
host's `clipboard`/`clipboard-sync` messages are printed with timestamps.

The probe sends the viewer paint report every second, the way a real viewer
does: without it the host's push clock has nothing to pace against and a
static desktop looks like a dead connection.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import sys
import time

import websockets

FRAME_TYPES = {"frame", "stream"}
CLIP_TYPES = {"clipboard", "clipboard-sync"}


class FrameLog:
    """Arrival times of picture messages, bucketed by second."""

    def __init__(self) -> None:
        self.stamps: list[float] = []
        self.bytes = 0
        self.kinds: dict[str, int] = {}

    def note(self, kind: str, size: int) -> None:
        self.stamps.append(time.monotonic())
        self.bytes += size
        self.kinds[kind] = self.kinds.get(kind, 0) + 1

    def in_window(self, start: float, end: float) -> int:
        return sum(1 for stamp in self.stamps if start <= stamp <= end)

    def buckets(self, start: float, end: float, width: float) -> list[int]:
        out: list[int] = []
        edge = start
        while edge < end:
            out.append(self.in_window(edge, min(edge + width, end)))
            edge += width
        return out

    def gaps(self, start: float, end: float) -> tuple[float, float]:
        window = sorted(s for s in self.stamps if start <= s <= end)
        if len(window) < 2:
            return 0.0, 0.0
        deltas = [b - a for a, b in zip(window, window[1:])]
        return min(deltas), max(deltas)


class Probe:
    def __init__(self, ws, log: FrameLog) -> None:
        self.ws = ws
        self.log = log
        self._reader = asyncio.create_task(self._read())
        self.last: dict = {}

    async def _read(self) -> None:
        try:
            async for raw in self.ws:
                if isinstance(raw, bytes):
                    self.log.note("binary", len(raw))
                    continue
                try:
                    msg = json.loads(raw)
                except ValueError:
                    continue
                kind = str(msg.get("type", ""))
                self.seen[kind] = self.seen.get(kind, 0) + 1
                if kind in FRAME_TYPES:
                    self.log.note(kind, len(raw))
                elif kind == "fatal":
                    print(f"host fatal: {msg}", flush=True)
                elif kind in CLIP_TYPES:
                    self.clip.append((time.monotonic(), msg))
                    print(f"clipboard {time.strftime('%H:%M:%S')} {json.dumps(msg, ensure_ascii=False)}",
                          flush=True)
        except Exception:  # noqa: BLE001 - the runner reports the cause
            return

    seen: dict[str, int] = {}
    clip: list = []

    async def send(self, events) -> None:
        await self.ws.send(json.dumps({"type": "input", "events": events}))

    async def move(self, x: float, y: float) -> None:
        await self.send([{"k": "move", "x": round(x, 5), "y": round(y, 5)}])

    async def button(self, number: int, down: bool) -> None:
        await self.send([{"k": "button", "button": number, "down": down}])

    async def clipboard_set(self, text: str) -> None:
        await self.ws.send(json.dumps(
            {"type": "clipboard", "action": "set", "text": text},
            ensure_ascii=False))

    async def clipboard_get(self) -> None:
        await self.ws.send(json.dumps({"type": "clipboard", "action": "get"}))


async def wait_welcome(ws, timeout: float) -> dict:
    deadline = time.monotonic() + timeout
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("no welcome before the deadline")
        raw = await asyncio.wait_for(ws.recv(), timeout=left)
        if isinstance(raw, str):
            msg = json.loads(raw)
            if msg.get("type") == "welcome":
                return msg


def display_size(welcome: dict) -> tuple[int, int]:
    for display in welcome.get("displays") or []:
        width = int(display.get("width") or 0)
        height = int(display.get("height") or 0)
        if width and height:
            return width, height
    return int(welcome.get("width") or 0), int(welcome.get("height") or 0)


async def poll_frames(ws, hz: float, stop: asyncio.Event) -> None:
    """Old-style pull path: ask for a frame at a fixed rate."""
    if hz <= 0:
        return
    while not stop.is_set():
        try:
            await ws.send(json.dumps({"type": "request-frame"}))
        except Exception:  # noqa: BLE001 - the reader reports the close
            return
        try:
            await asyncio.wait_for(stop.wait(), timeout=1.0 / hz)
        except asyncio.TimeoutError:
            continue


async def report_viewer(ws, log: FrameLog, stop: asyncio.Event) -> None:
    """Send the paint report a real viewer sends: the host's push cadence reads it."""
    last_bytes = 0
    while not stop.is_set():
        try:
            await asyncio.wait_for(stop.wait(), timeout=1.0)
            return
        except asyncio.TimeoutError:
            pass
        try:
            await ws.send(json.dumps({
                "type": "viewer",
                "fps": 15,
                "dropped": 0,
                "rx": max(0, int((log.bytes - last_bytes) / 1.0)),
                "rtt": 3,
            }))
        except Exception:  # noqa: BLE001 - the reader reports the close
            return
        last_bytes = log.bytes


async def run(args) -> int:
    pull_mode = args.pull > 0
    hello = {
        "type": "hello",
        "intent": "desktop",
        "name": "pointer-probe",
        "video_push": not pull_mode,
        "h264_stream": True,
        "vp9_stream": True,
        "vp8_stream": True,
        "tile_deflate": True,
        "clipboard_pull": False,
    }
    if args.code:
        hello["token"] = args.code
    else:
        hello["session"] = args.session

    log = FrameLog()
    async with websockets.connect(
        args.url, max_size=None, open_timeout=8, ping_interval=2, ping_timeout=8
    ) as ws:
        await ws.send(json.dumps(hello))
        welcome = await asyncio.wait_for(wait_welcome(ws, 10), timeout=12)
        width, height = display_size(welcome)
        print(
            "welcome:"
            f" transport={welcome.get('transport')}"
            f" path={welcome.get('transport_path')}"
            f" video_mode={welcome.get('video_mode')}"
            f" codecs={welcome.get('stream_codecs')}"
            f" display={width}x{height}",
            flush=True,
        )
        probe = Probe(ws, log)
        poll_stop = asyncio.Event()
        asyncio.create_task(report_viewer(ws, log, poll_stop))
        if args.pull > 0:
            asyncio.create_task(poll_frames(ws, args.pull, poll_stop))

        # Let the first frames arrive so the buckets have a baseline.
        await asyncio.sleep(args.warmup)
        started = time.monotonic()
        before = log.in_window(started - args.warmup, started)
        print(f"baseline: {before} picture messages in {args.warmup:.1f}s", flush=True)

        action_start = time.monotonic()
        if args.script:
            with open(args.script, encoding="utf-8") as handle:
                await run_script(probe, json.load(handle))
        elif args.action == "drag":
            await do_drag(probe, args.start, args.end, args.steps,
                          args.duration, args.hold)
        elif args.action == "click":
            await do_click(probe, args)
        elif args.action == "type":
            await do_type(probe, args)
        elif args.action == "key":
            await run_script(probe, [{"key": args.key}])
        elif args.action == "wheel":
            await do_wheel(probe, args)
        else:
            raise SystemExit(f"unknown action {args.action}")
        action_end = time.monotonic()

        await asyncio.sleep(args.settle)
        if args.linger > 0:
            await asyncio.sleep(args.linger)
        elapsed = action_end - action_start
        frames = log.in_window(action_start, action_end)
        low, high = log.gaps(action_start, action_end)
        print(
            f"gesture: {args.action} {elapsed:.2f}s, {frames} picture messages"
            f" ({frames / max(elapsed, 1e-3):.1f}/s), gap min={low * 1000:.0f}ms"
            f" max={high * 1000:.0f}ms",
            flush=True,
        )
        print(
            f"per-second: {log.buckets(action_start, action_end, 0.5)}"
            f" (0.5s windows), kinds={log.kinds}, bytes={log.bytes},"
            f" messages={probe.seen}",
            flush=True,
        )
        probe._reader.cancel()
        poll_stop.set()
    return 0


async def do_drag(probe: Probe, start, end, steps: int, duration: float,
                  hold: float) -> None:
    x0, y0 = start
    x1, y1 = end
    steps = max(1, steps)
    interval = duration / steps
    await probe.move(x0, y0)
    await asyncio.sleep(0.08)
    press = time.monotonic()
    await probe.button(1, True)
    for index in range(1, steps + 1):
        await asyncio.sleep(interval)
        t = index / steps
        await probe.move(x0 + (x1 - x0) * t, y0 + (y1 - y0) * t)
    await asyncio.sleep(hold)
    await probe.button(1, False)
    release = time.monotonic()
    print(
        f"sent {steps} moves over {release - press:.2f}s,"
        f" press={x0:.3f},{y0:.3f} release={x1:.3f},{y1:.3f}",
        flush=True,
    )


async def run_script(probe: Probe, steps) -> None:
    """Execute a gesture script: the steps build the screen state a drag needs."""
    for step in steps:
        if "wait" in step:
            await asyncio.sleep(float(step["wait"]))
        elif "move" in step:
            x, y = step["move"]
            await probe.move(x, y)
            print(f"move {x:.3f},{y:.3f}", flush=True)
        elif "click" in step:
            x, y = step["click"]
            await probe.move(x, y)
            await asyncio.sleep(0.08)
            await probe.button(1, True)
            await asyncio.sleep(0.06)
            await probe.button(1, False)
            print(f"click {x:.3f},{y:.3f}", flush=True)
        elif "type" in step:
            await probe.send([{"k": "text", "text": step["type"]}])
            print(f"type {len(step['type'])} chars", flush=True)
        elif "key" in step:
            code = step["key"]
            await probe.send([{"k": "key", "code": code, "down": True}])
            await probe.send([{"k": "key", "code": code, "down": False}])
            print(f"key {code}", flush=True)
        elif "chord" in step:
            keys = list(step["chord"])
            events = [{"k": "key", "code": code, "down": True} for code in keys]
            events += [{"k": "key", "code": keys[-1], "down": False}]
            events += [
                {"k": "key", "code": code, "down": False}
                for code in reversed(keys[:-1])
            ]
            await probe.send(events)
            print(f"chord {'+'.join(keys)}", flush=True)
        elif "wheel" in step:
            await probe.send([{"k": "wheel", "dx": 0, "dy": step["wheel"]}])
            print(f"wheel {step['wheel']}", flush=True)
        elif "clipboard" in step:
            spec = step["clipboard"]
            if isinstance(spec, dict) and "set" in spec:
                await probe.clipboard_set(str(spec["set"]))
                print(f"clipboard set {len(str(spec['set']))} chars", flush=True)
            elif spec in ("get", "request"):
                await probe.clipboard_get()
                print("clipboard get", flush=True)
            else:
                raise SystemExit(f"unknown clipboard step: {step}")
        elif "clipboard_wait" in step:
            deadline = time.monotonic() + float(step["clipboard_wait"])
            while time.monotonic() < deadline:
                await asyncio.sleep(0.1)
        elif "drag" in step:
            spec = step["drag"]
            print(f"drag {spec['from']} -> {spec['to']}", flush=True)
            await do_drag(
                probe,
                tuple(spec["from"]),
                tuple(spec["to"]),
                int(spec.get("steps", 40)),
                float(spec.get("duration", 4.0)),
                float(spec.get("hold", 0.3)),
            )
        else:
            raise SystemExit(f"unknown script step: {step}")


async def do_click(probe: Probe, args) -> None:
    x, y = args.at
    await probe.move(x, y)
    await asyncio.sleep(0.08)
    await probe.button(1, True)
    await asyncio.sleep(0.06)
    await probe.button(1, False)
    print(f"clicked at {x:.3f},{y:.3f}", flush=True)


async def do_type(probe: Probe, args) -> None:
    await probe.send([{"k": "text", "text": args.text}])
    print(f"typed {len(args.text)} characters", flush=True)


async def do_wheel(probe: Probe, args) -> None:
    for _ in range(args.repeat):
        await probe.send([{"k": "wheel", "dx": 0, "dy": args.dy}])
        await asyncio.sleep(0.05)
    print(f"wheel dy={args.dy} x{args.repeat}", flush=True)


def parse_point(raw: str) -> tuple[float, float]:
    left, right = raw.split(",", 1)
    return float(left), float(right)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", required=True)
    parser.add_argument("--code", default="")
    parser.add_argument("--session", default="")
    parser.add_argument("--action", default="drag",
                        choices=["drag", "click", "type", "key", "wheel"])
    parser.add_argument("--script", default="", help="JSON list of gesture steps")
    parser.add_argument("--key", default="Enter")
    parser.add_argument("--from", dest="start", type=parse_point,
                        default=(0.05, 0.05))
    parser.add_argument("--to", dest="end", type=parse_point,
                        default=(0.95, 0.95))
    parser.add_argument("--at", type=parse_point, default=(0.5, 0.5))
    parser.add_argument("--steps", type=int, default=40)
    parser.add_argument("--duration", type=float, default=4.0)
    parser.add_argument("--hold", type=float, default=0.3)
    parser.add_argument("--text", default="")
    parser.add_argument("--dy", type=float, default=3)
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--warmup", type=float, default=2.0)
    parser.add_argument("--settle", type=float, default=1.5)
    parser.add_argument("--linger", type=float, default=0.0,
                        help="keep the session open this long after the action")
    parser.add_argument("--pull", type=float, default=0.0,
                        help="poll request-frame at this rate instead of push")
    args = parser.parse_args()
    if not args.code and not args.session:
        parser.error("one of --code or --session is required")
    try:
        return asyncio.run(run(args))
    except (TimeoutError, OSError, websockets.WebSocketException) as error:
        print(f"probe failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
