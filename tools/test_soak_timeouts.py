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
import contextlib
import importlib.util
import io
import json
import os
import socket
import subprocess
import sys
import tempfile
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


class HangingSoak(soak_test.Soak):
    """A cycle whose await never returns, like a leaked handshake/close."""

    async def one_cycle(self, index: int) -> soak_test.CycleResult:
        await asyncio.Event().wait()
        raise AssertionError("unreachable")


class SlowCycleSoak(soak_test.Soak):
    """A cycle that takes long enough for the heartbeat thread to fire."""

    async def one_cycle(self, index: int) -> soak_test.CycleResult:
        await asyncio.sleep(0.3)
        return soak_test.CycleResult(index=index, intent=self.intent, ok=True)


async def run_capture(soak: soak_test.Soak, cycles: int) -> tuple[int, str, float]:
    out = io.StringIO()
    started = time.monotonic()
    with contextlib.redirect_stdout(out):
        rc = await soak.run(cycles, 0.0)
    return rc, out.getvalue(), time.monotonic() - started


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

    # Consecutive handshake timeouts end the run instead of cycling forever.
    host = FakeHost()
    server = await websockets.serve(host.handle, "127.0.0.1", 0)
    port = server.sockets[0].getsockname()[1]
    saved_force = os.environ.get("SOAK_TEST_FORCE_TIMEOUT")
    os.environ["SOAK_TEST_FORCE_TIMEOUT"] = "1"
    try:
        soak = soak_test.Soak("127.0.0.1", port, "code", "terminal")
        rc, text, took = await run_capture(soak, 20)
    finally:
        if saved_force is None:
            os.environ.pop("SOAK_TEST_FORCE_TIMEOUT", None)
        else:
            os.environ["SOAK_TEST_FORCE_TIMEOUT"] = saved_force
        server.close()
        await server.wait_closed()
    check(rc != 0, f"consecutive timeouts exit non-zero ({rc})")
    check(took < 5.0, f"consecutive timeouts abort promptly ({took:.1f}s)")
    check("FAIL: 3 consecutive timeouts" in text,
          f"the abort is named in a FAIL line: {text!r}")
    check("cycles=5 ok=2 failed=3" in text,
          f"the summary still counts the three timeout cycles: {text!r}")

    # One cycle that leaks an await past the hard deadline aborts the run on
    # its own, even though it never returns a result.
    saved = (soak_test.CYCLE_HARD_DEADLINE, soak_test.CANCEL_GRACE_S)
    soak_test.CYCLE_HARD_DEADLINE = 0.2
    soak_test.CANCEL_GRACE_S = 0.05
    try:
        rc, text, took = await run_capture(
            HangingSoak("127.0.0.1", 1, "code", "terminal"), 5)
    finally:
        soak_test.CYCLE_HARD_DEADLINE, soak_test.CANCEL_GRACE_S = saved
    check(rc != 0 and took < 3.0,
          f"a hung cycle is cut by the hard deadline ({rc}, {took:.1f}s)")
    check("FAIL: cycle 1 exceeded hard deadline" in text,
          f"the hard-deadline abort prints FAIL: {text!r}")
    check("cycles=1 ok=0 failed=1" in text,
          f"the hung cycle is counted before exiting: {text!r}")

    # The heartbeat is written by the monitor thread even while a cycle is
    # still in flight, so silence longer than a minute is visible in the log.
    saved = (soak_test.HEARTBEAT_INTERVAL, soak_test._MONITOR_TICK_S)
    soak_test.HEARTBEAT_INTERVAL = 0.08
    soak_test._MONITOR_TICK_S = 0.01
    try:
        rc, text, _took = await run_capture(
            SlowCycleSoak("127.0.0.1", 1, "code", "terminal"), 1)
    finally:
        soak_test.HEARTBEAT_INTERVAL, soak_test._MONITOR_TICK_S = saved
    heartbeats = [line for line in text.splitlines()
                  if line.startswith("heartbeat at=")]
    check(rc == 0 and heartbeats,
          f"the heartbeat fires while a cycle is still running: {text!r}")

    # Kernel MCE lines are parsed and written into the log so a failure can
    # say whether the machine stalled rather than the host.
    sample_mce = (
        "2026-12-20T01:45:49+0800 soakhost kernel: mce: [Hardware Error]: "
        "Machine check events logged\n"
        "2026-12-20T01:45:50+0800 soakhost kernel: unrelated line\n"
    )
    parsed = soak_test.parse_mce_events(sample_mce)
    check(len(parsed) == 1 and "mce:" in parsed[0],
          f"kernel MCE lines are parsed: {parsed!r}")
    check(soak_test.recent_mce_events(
        platform="win32", run=lambda _a: (_ for _ in ()).throw(
            AssertionError("non-Linux must not spawn journalctl"))) == [],
        "journalctl is only queried on Linux")
    seen_args: list[str] = []

    def fake_journalctl(args: list[str]) -> str:
        seen_args.extend(args)
        return sample_mce

    events = soak_test.recent_mce_events(
        "2026-12-20T01:00:00+08:00", platform="linux", run=fake_journalctl)
    check(len(events) == 1 and "journalctl" in seen_args[0]
          and any("--since=2026-12-20T01:00:00+08:00" in arg for arg in seen_args),
          f"MCE query is bounded to the run window: {seen_args} {events}")

    host = FakeHost()
    server = await websockets.serve(host.handle, "127.0.0.1", 0)
    port = server.sockets[0].getsockname()[1]
    original_mce = soak_test.recent_mce_events
    soak_test.recent_mce_events = lambda *a, **k: [
        "2026-12-20T01:45:49+0800 soakhost kernel: mce: [Hardware Error]: "
        "Machine check events logged"
    ]
    try:
        rc, text, _took = await run_capture(
            soak_test.Soak("127.0.0.1", port, "code", "terminal"), 1)
    finally:
        soak_test.recent_mce_events = original_mce
        server.close()
        await server.wait_closed()
    check(rc == 0 and "machine: 2026-12-20T01:45:49" in text,
          f"recent MCE events are recorded in the log: {text!r}")

    # Whole-process check: SOAK_TEST_FORCE_TIMEOUT=1 makes the third cycle's
    # handshake time out; the probe exits well within 10 s and the report on
    # the resulting log carries problem lines.
    with tempfile.TemporaryDirectory() as tmp:
        log_path = Path(tmp) / "forced.log"
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
            sock.bind(("127.0.0.1", 0))
            dead_port = sock.getsockname()[1]
        env = dict(os.environ, SOAK_TEST_FORCE_TIMEOUT="1")
        started = time.monotonic()
        done = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "soak_test.py"),
             "--host", "127.0.0.1", "--port", str(dead_port),
             "--code", "x", "--cycles", "20", "--pause", "0",
             "--intent", "terminal"],
            env=env, capture_output=True, text=True, timeout=15)
        took = time.monotonic() - started
        log_path.write_text(done.stdout, encoding="utf-8")
        report = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "soak_report.py"),
             str(log_path), "--min-hours", "0"],
            capture_output=True, text=True, timeout=15)
        check(done.returncode != 0 and took < 10.0,
              f"forced-timeout probe exits non-zero within 10s "
              f"({done.returncode}, {took:.1f}s)")
        check("FAIL: 3 consecutive timeouts" in done.stdout,
              f"forced-timeout log names the abort: {done.stdout!r} {done.stderr!r}")
        check("problem:" in report.stdout,
              f"the report for the aborted log carries problem lines: "
              f"{report.stdout!r}")


def main() -> int:
    asyncio.run(main_async())
    if failures:
        print(f"soak timeouts test: {len(failures)} failure(s)")
        return 1
    print("soak timeouts test: all checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
