#!/usr/bin/env python3
"""The soak probe tolerates a busy host but still fails a hung one.

On 2026-12-18 both 24 h runs (0.12.445 and 0.12.464) failed exactly one cycle
at the same moment: unrelated C++ builds saturated the host's disk, both
hosts stalled about 3.5 s, and the probe's 3 s terminal read timeout reported
``terminal TimeoutError`` on two live hosts. The probe now waits 10 s per
read and 20 s per phase, so a multi-second scheduling stall is not a product
failure; a terminal endpoint that never opens must still fail the cycle well
before a run would look healthy. Both directions are exercised against a
local fake host here.
"""

from __future__ import annotations

import asyncio
import importlib.util
import json
import sys
import time
from pathlib import Path

import websockets

ROOT = Path(__file__).resolve().parent.parent

spec = importlib.util.spec_from_file_location("soak_test", ROOT / "tools" / "soak_test.py")
soak_test = importlib.util.module_from_spec(spec)
sys.modules["soak_test"] = soak_test  # dataclasses resolves annotations via sys.modules
spec.loader.exec_module(soak_test)

TERM_OUTPUT = 0x01
TERM_INPUT = 0x02

failures: list[str] = []


def check(condition: bool, what: str) -> None:
    if condition:
        print(f"ok: {what}")
    else:
        failures.append(what)
        print(f"FAIL: {what}")


class FakeHost:
    """Just enough of the host's two websocket endpoints for one soak cycle."""

    def __init__(self, output_delay: float = 0.0, answer_open: bool = True) -> None:
        self.output_delay = output_delay
        self.answer_open = answer_open
        self.sessions = 0
        self.terminals = 0
        self.closed = 0

    async def handle(self, ws) -> None:
        path = ws.request.path
        if path.startswith("/ws/session"):
            self.sessions += 1
            await ws.recv()  # hello
            await ws.send(json.dumps({"type": "welcome", "session_token": "resume-token"}))
            async for _ in ws:
                pass
        elif path.startswith("/ws/terminal"):
            self.terminals += 1
            async for message in ws:
                if isinstance(message, str):
                    data = json.loads(message)
                    if data.get("type") == "term-open":
                        if self.answer_open:
                            await ws.send(json.dumps({"type": "term-opened", "id": 1}))
                    elif data.get("type") == "term-close":
                        self.closed += 1
                        return
                else:
                    payload = bytes(message)
                    if not payload or payload[0] != TERM_INPUT:
                        continue
                    command = payload[9:].decode("utf-8", "replace").strip()
                    marker = command.split()[-1]
                    # A real tty echoes the typed command and then its output,
                    # which is why the probe wants the marker twice.
                    await asyncio.sleep(self.output_delay)
                    echo = f"{command}\r\n{marker}\r\n".encode()
                    await ws.send(bytes([TERM_OUTPUT]) + echo)


async def one_cycle(host: FakeHost) -> tuple[soak_test.CycleResult, float]:
    server = await websockets.serve(host.handle, "127.0.0.1", 0)
    port = server.sockets[0].getsockname()[1]
    try:
        soak = soak_test.Soak("127.0.0.1", port, "code", "terminal")
        started = time.monotonic()
        result = await soak.one_cycle(1)
        return result, time.monotonic() - started
    finally:
        server.close()
        await server.wait_closed()


async def main_async() -> None:
    check(
        soak_test.TERMINAL_OUTPUT_READ_TIMEOUT >= 10
        and soak_test.TERMINAL_OUTPUT_DEADLINE >= 20,
        "terminal output waits at least 10 s per read and 20 s per phase",
    )

    # Well past the old 3 s read timeout, below the new 10 s wait.
    host = FakeHost(output_delay=4.0)
    result, took = await one_cycle(host)
    check(result.ok, f"a 4.0 s terminal stall still passes ({result.error or 'ok'}, {took:.1f}s)")
    check(host.sessions == 1 and host.terminals == 1, "one session and one terminal per cycle")
    check(host.closed == 1, "the terminal channel is closed after the cycle")

    # A genuinely dead terminal endpoint must still fail, quickly, rather than
    # let a 24 h run look healthy. Compress the phase bounds for this case.
    saved = (
        soak_test.TERMINAL_OPEN_READ_TIMEOUT,
        soak_test.TERMINAL_OPEN_DEADLINE,
    )
    soak_test.TERMINAL_OPEN_READ_TIMEOUT = 0.2
    soak_test.TERMINAL_OPEN_DEADLINE = 0.6
    try:
        hung_host = FakeHost(answer_open=False)
        hung, hung_took = await one_cycle(hung_host)
    finally:
        soak_test.TERMINAL_OPEN_READ_TIMEOUT, soak_test.TERMINAL_OPEN_DEADLINE = saved
    check(not hung.ok, "a terminal that never opens fails the cycle")
    check("terminal" in hung.error, f"the failure names the terminal phase ({hung.error})")
    check(hung_took < 3.0, f"the hung terminal fails within the phase bound ({hung_took:.1f}s)")


def main() -> int:
    asyncio.run(main_async())
    if failures:
        print(f"soak timeouts test: {len(failures)} failure(s)")
        return 1
    print("soak timeouts test: all checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
