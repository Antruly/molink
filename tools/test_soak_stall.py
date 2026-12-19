#!/usr/bin/env python3
"""A failed soak cycle says whether the probe's own machine stalled under it.

The 24 h soak has lost cycles two ways that look identical on the socket: the
host process stopped answering, or the machine both processes run on stopped
running for a while (a saturated disk, a hardware error, a board that rebooted
minutes later). A read timeout cannot tell them apart. The probe's own timer
can: a 0.25 s tick that wakes up seconds late proves this process was not
running.

These checks pin the arithmetic of the timer, the sampler against a loop that
really blocks, and the two printed lines: none on a healthy run, a
`probe stall: ...` line when the probe's loop stood still during a cycle.
"""

from __future__ import annotations

import asyncio
import contextlib
import importlib.util
import io
import sys
import time
from pathlib import Path

import websockets

ROOT = Path(__file__).resolve().parent.parent

spec = importlib.util.spec_from_file_location("soak_test", ROOT / "tools" / "soak_test.py")
soak_test = importlib.util.module_from_spec(spec)
sys.modules["soak_test"] = soak_test  # dataclasses resolves annotations via sys.modules
spec.loader.exec_module(soak_test)

sys.path.insert(0, str(ROOT / "tools"))
from test_soak_timeouts import FakeHost  # noqa: E402 - reuse the fake host

failures: list[str] = []


def check(condition: bool, what: str) -> None:
    if condition:
        print(f"ok: {what}")
    else:
        failures.append(what)
        print(f"FAIL: {what}")


def lag_arithmetic() -> None:
    lag = soak_test.LoopLag(interval=0.25)
    lag._last = 100.0
    check(lag.observe(100.25) == 0.0 and lag.worst_s == 0.0,
          "an on-time tick records no lag")
    check(abs(lag.observe(102.5) - 2.0) < 1e-9, "a 2 s jump records the overdue time")
    check(abs(lag.worst_s - 2.0) < 1e-9, "the worst lag is kept")
    lag.observe(102.75)
    check(abs(lag.worst_s - 2.0) < 1e-9, "later on-time ticks do not lower the worst lag")
    early = soak_test.LoopLag(interval=0.25)
    early._last = 50.0
    check(early.observe(50.1) == 0.0 and early.worst_s == 0.0,
          "a tick that ran early is not a stall")


async def sampler_under_blocking(block_s: float) -> float:
    """Worst lag a sampler sees while this loop is blocked for @p block_s."""
    lag = soak_test.LoopLag()
    stop = asyncio.Event()
    task = asyncio.create_task(soak_test.sample_loop_lag(lag, stop))
    await asyncio.sleep(0.3)
    if block_s > 0:
        time.sleep(block_s)  # blocks the event loop like a frozen machine would
    await asyncio.sleep(0.3)
    stop.set()
    await task
    return lag.worst_s


class StallingSoak(soak_test.Soak):
    """A soak whose cycle blocks the event loop once, as a frozen machine does."""

    async def _terminal_work(self, ws, welcome, result) -> None:
        time.sleep(1.4)
        await super()._terminal_work(ws, welcome, result)


class FailedStallSoak(soak_test.Soak):
    """A cycle that both times out and carries the freeze that caused it."""

    async def _terminal_work(self, ws, welcome, result) -> None:
        time.sleep(1.4)
        result.error = "terminal TimeoutError: "


async def run_soak(soak_cls) -> str:
    host = FakeHost()
    server = await websockets.serve(host.handle, "127.0.0.1", 0)
    port = server.sockets[0].getsockname()[1]
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out):
            soak = soak_cls("127.0.0.1", port, "code", "terminal")
            await soak.run(2, 0.0)
    finally:
        server.close()
        await server.wait_closed()
    return out.getvalue()


async def main_async() -> None:
    lag_arithmetic()

    quiet = await sampler_under_blocking(0.0)
    check(quiet < 0.2, f"a responsive loop records almost no lag ({quiet:.2f}s)")
    frozen = await sampler_under_blocking(0.8)
    check(frozen >= 0.4, f"a blocked loop records the freeze ({frozen:.2f}s)")

    healthy = await run_soak(soak_test.Soak)
    check("probe stall" not in healthy, "a healthy run prints no probe stall line")
    check("cycles=2 ok=2 failed=0" in healthy, "a healthy run still prints its summary")

    stalled = await run_soak(StallingSoak)
    check("cycles=2 ok=2 failed=0" in stalled,
          "a cycle that survives a stall still counts as ok")
    check("probe stall: worst loop lag" in stalled and "at cycle 1" in stalled,
          "a stalled run names the worst loop lag and the cycle it hit")

    failed = await run_soak(FailedStallSoak)
    check("cycles=2 ok=0 failed=2" in failed, "a failing run still counts its cycles")
    check("stall: probe loop lag" in failed and "this machine stood still" in failed,
          "a failed cycle prints the lag under its own row")


def main() -> int:
    asyncio.run(main_async())
    if failures:
        print(f"soak stall test: {len(failures)} failure(s)")
        return 1
    print("soak stall test: all checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
