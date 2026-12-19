#!/usr/bin/env python3
"""Stability soak for a running moLink host.

Connects, works, disconnects, and repeats, reporting every failure with the
phase that produced it. It is deliberately black-box: it speaks the same
websocket protocol a page does, so a crash, a hang or a refusal shows up
exactly as a user would see it.

    python3 tools/soak_test.py --host 192.168.2.20 --port 28418 \
        --code 123456 --cycles 20 --intent terminal

    # Unattended run: keep cycling for 24 hours and watch the host's RSS.
    python3 tools/soak_test.py --host 127.0.0.1 --port 28418 \
        --code 123456 --duration 86400 --pid "$(pgrep -f molink-core)"

The first cycle spends the one-time code; every later cycle reconnects with the
resume token the host handed back, which is what a real client does after a
network drop.

A failed cycle also carries how long the probe's own timer ran late. A read
timeout is the host not answering or the machine both processes run on standing
still; the lag is the one piece of evidence the probe can produce for the second
case on its own, and it is printed on the cycle row and in the summary.
"""

from __future__ import annotations

import argparse
import asyncio
import csv
import io
import json
import os
import re
import struct
import subprocess
import sys
import time
from dataclasses import dataclass, field
from datetime import datetime

try:
    import websockets
except ImportError:  # pragma: no cover - operator hint
    sys.exit("websockets is required: pip install websockets")

TERM_OUTPUT = 0x01
TERM_INPUT = 0x02

# Read waits and phase deadlines, in seconds. A healthy cycle takes ~0.2 s, so
# these only bound a host that truly stops answering; they must still leave
# room for a busy machine. On 2026-12-18 both 24 h runs failed one cycle at the
# same moment: unrelated compiles saturated this host's disk, the hosts and
# probes stalled ~3.5 s, and the old 3 s output read timeout counted that as a
# failed cycle on two live hosts. Ten seconds per read and twenty per phase
# absorb such a stall while a real hang still surfaces within one cycle.
CONNECT_TIMEOUT = 10
CLOSE_TIMEOUT = 10
WELCOME_READ_TIMEOUT = 10
WELCOME_DEADLINE = 30
TERMINAL_CONNECT_TIMEOUT = 10
TERMINAL_OPEN_READ_TIMEOUT = 10
TERMINAL_OPEN_DEADLINE = 20
TERMINAL_OUTPUT_READ_TIMEOUT = 10
TERMINAL_OUTPUT_DEADLINE = 20
DESKTOP_READ_TIMEOUT = 10
DESKTOP_DEADLINE = 20

# The probe times itself with a 0.25 s timer and records how late that timer
# actually ran. A failed cycle has two very different causes that look
# identical from the socket side -- the host stopped answering, or the machine
# both processes live on stopped running for a while (disk saturation, a
# hardware error, a thrashing kernel). The probe cannot ask the host which one
# it was, but it can answer for itself: when the machine freezes, this timer
# wakes up seconds late. The lag is printed on the failed cycle and in the
# summary so the next 24 h round that loses a cycle says which side stalled.
STALL_SAMPLE_INTERVAL = 0.25
STALL_NOTE_S = 1.0


def linux_rss_kb(pid: int) -> int | None:
    """VmRSS in KiB from /proc/<pid>/status, or None."""
    try:
        with open(f"/proc/{pid}/status", "r", encoding="ascii", errors="replace") as fh:
            for line in fh:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except (FileNotFoundError, ProcessLookupError, PermissionError, ValueError):
        return None
    return None


def parse_tasklist_rss_kb(output: str, pid: int) -> int | None:
    """Memory column of `tasklist /FI "PID eq N" /FO CSV /NH` for @p pid.

    The column is the last CSV field and carries a thousands separator chosen
    by the Windows locale ("68,336 K", "68.336 K") plus the unit; strip
    everything but the digits. A protected process prints "N/A", and a pid
    with no match prints an INFO line instead of a row, so both mean None.
    """
    for row in csv.reader(io.StringIO(output or "")):
        if len(row) < 5 or row[1].strip() != str(pid):
            continue
        field = row[-1].strip()
        if field.upper() == "N/A" or "K" not in field.upper():
            return None
        digits = re.sub(r"[^0-9]", "", field)
        return int(digits) if digits else None
    return None


def parse_ps_rss_kb(output: str) -> int | None:
    """RSS in KiB from `ps -o rss= -p <pid>` (one bare number), or None."""
    text = (output or "").strip()
    if not text:
        return None
    try:
        return int(text.split()[0])
    except ValueError:
        return None


def _run_capture(args: list[str]) -> str:
    kwargs = {"capture_output": True, "text": True, "timeout": 10}
    if os.name == "nt":
        kwargs["creationflags"] = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    try:
        done = subprocess.run(args, **kwargs)
    except (OSError, subprocess.SubprocessError):
        return ""
    return done.stdout if done.returncode == 0 else ""


def host_rss_kb(
    pid: int,
    platform: str | None = None,
    run=None,
) -> int | None:
    """Resident set size of the host process, in KiB, or None.

    Linux reads /proc/<pid>/status, Windows asks `tasklist` for the pid's
    memory column and macOS asks `ps`; the probe must therefore run on the
    host whose pid it samples. None means "not measurable" and the caller
    treats it as a missing extra signal instead of failing: the soak exists
    for the protocol checks, RSS is layered on top.
    """
    platform = sys.platform if platform is None else platform
    if platform.startswith("linux"):
        return linux_rss_kb(pid)
    if platform == "win32" or os.name == "nt":
        output = (run or _run_capture)(
            ["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"]
        )
        return parse_tasklist_rss_kb(output, pid)
    if platform == "darwin":
        output = (run or _run_capture)(["ps", "-o", "rss=", "-p", str(pid)])
        return parse_ps_rss_kb(output)
    return None


def rss_problem_note(pid: int, platform: str | None = None) -> str:
    """Why a pid produced no RSS reading, worded for the platform in use."""
    platform = sys.platform if platform is None else platform
    if platform.startswith("linux"):
        return f"host pid {pid} has no readable VmRSS"
    if platform == "win32" or os.name == "nt":
        return f"host pid {pid} is not in tasklist output"
    if platform == "darwin":
        return f"host pid {pid} is not in ps output"
    return f"host pid {pid} has no readable RSS"


def rss_slope_mb_per_hour(samples: list[tuple[float, int]]) -> float:
    """Least-squares slope of RSS over time, in MiB per hour.

    Returns 0.0 with fewer than two samples. The slope is what separates a
    long-lived process that is merely large from one that keeps growing; a
    single max value cannot.
    """
    if len(samples) < 2:
        return 0.0
    n = float(len(samples))
    mean_t = sum(t for t, _ in samples) / n
    mean_r = sum(r for _, r in samples) / n
    denominator = sum((t - mean_t) ** 2 for t, _ in samples)
    if denominator <= 0:
        return 0.0
    slope_kb_per_s = sum((t - mean_t) * (r - mean_r) for t, r in samples) / denominator
    return slope_kb_per_s * 3600.0 / 1024.0


@dataclass
class LoopLag:
    """How long this process stood still between two timer ticks.

    Fed by the 0.25 s sampler while a soak runs; `observe()` takes the clock
    as an argument so the arithmetic is unit-testable without sleeping.
    """

    interval: float = STALL_SAMPLE_INTERVAL
    worst_s: float = 0.0
    _last: float = field(default_factory=time.monotonic)

    def observe(self, now: float | None = None) -> float:
        now = time.monotonic() if now is None else now
        lag = now - self._last - self.interval
        self._last = now
        if lag > self.worst_s:
            self.worst_s = lag
        return max(lag, 0.0)


async def sample_loop_lag(lag: LoopLag, stop: asyncio.Event) -> None:
    """Records how late a fixed timer runs until @p stop is set."""
    while not stop.is_set():
        try:
            await asyncio.wait_for(stop.wait(), timeout=lag.interval)
            break
        except asyncio.TimeoutError:
            lag.observe()


@dataclass
class CycleResult:
    index: int
    intent: str
    ok: bool
    connect_ms: float = 0.0
    welcome_ms: float = 0.0
    work_ms: float = 0.0
    error: str = ""
    notes: list[str] = field(default_factory=list)
    # Worst lag of the probe's own timer while this cycle ran, in seconds.
    loop_lag_s: float = 0.0


@dataclass
class Soak:
    host: str
    port: int
    token: str
    intent: str
    resume_token: str = ""

    def url(self) -> str:
        token = self.resume_token or self.token
        return f"ws://{self.host}:{self.port}/ws/session?token={token}"

    async def one_cycle(self, index: int) -> CycleResult:
        result = CycleResult(index=index, intent=self.intent, ok=False)
        started = time.monotonic()
        try:
            async with websockets.connect(
                self.url(),
                max_size=None,
                open_timeout=CONNECT_TIMEOUT,
                close_timeout=CLOSE_TIMEOUT,
            ) as ws:
                result.connect_ms = (time.monotonic() - started) * 1000
                hello = {
                    "type": "hello",
                    "name": "soak",
                    "device_id": "soak",
                    "intent": self.intent,
                    "clipboard_pull": True,
                    "video_push": self.intent == "desktop",
                    "h264_stream": False,
                    "vp9_stream": False,
                    "vp8_stream": False,
                }
                await ws.send(json.dumps(hello))
                welcome = await self._await_welcome(ws, result)
                if welcome is None:
                    result.error = result.error or "no welcome"
                    return result
                if welcome.get("session_token"):
                    self.resume_token = welcome["session_token"]
                result.welcome_ms = (time.monotonic() - started) * 1000

                work_started = time.monotonic()
                if self.intent == "terminal":
                    await self._terminal_work(ws, welcome, result)
                elif self.intent == "desktop":
                    await self._desktop_work(ws, result)
                result.work_ms = (time.monotonic() - work_started) * 1000
                result.ok = not result.error
        except asyncio.TimeoutError as exc:
            result.error = f"timeout: {exc}"
        except Exception as exc:  # noqa: BLE001 - the point is to record it
            result.error = f"{type(exc).__name__}: {exc}"
        return result

    async def _await_welcome(self, ws, result: CycleResult) -> dict | None:
        deadline = time.monotonic() + WELCOME_DEADLINE
        while time.monotonic() < deadline:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=WELCOME_READ_TIMEOUT)
            except asyncio.TimeoutError:
                result.error = "welcome timeout"
                return None
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "welcome":
                return data
            if data.get("type") == "error":
                result.error = f"host error {data.get('code')}: {data.get('message')}"
                return None
        result.error = result.error or "welcome timeout"
        return None

    async def _terminal_work(self, ws, welcome: dict, result: CycleResult) -> None:
        """Open a shell through the session's terminal endpoint and run a command."""
        token = self.resume_token or self.token
        url = f"ws://{self.host}:{self.port}/ws/terminal?token={token}"
        marker = f"soak{int(time.time() * 1000)}"
        try:
            async with websockets.connect(
                url,
                max_size=None,
                open_timeout=TERMINAL_CONNECT_TIMEOUT,
                close_timeout=CLOSE_TIMEOUT,
            ) as term:
                await term.send(json.dumps({"type": "term-open", "cols": 80, "rows": 24}))
                term_id = None
                deadline = time.monotonic() + TERMINAL_OPEN_DEADLINE
                while term_id is None and time.monotonic() < deadline:
                    message = await asyncio.wait_for(
                        term.recv(), timeout=TERMINAL_OPEN_READ_TIMEOUT
                    )
                    if isinstance(message, str):
                        data = json.loads(message)
                        if data.get("type") == "term-opened":
                            term_id = data["id"]
                        elif data.get("type") == "error":
                            result.error = f"terminal error {data.get('code')}"
                            return
                if term_id is None:
                    result.error = "terminal open timeout"
                    return
                payload = bytes([TERM_INPUT]) + struct.pack("<Q", term_id)
                await term.send(payload + f"echo {marker}\r".encode())
                seen = b""
                deadline = time.monotonic() + TERMINAL_OUTPUT_DEADLINE
                while time.monotonic() < deadline:
                    message = await asyncio.wait_for(
                        term.recv(), timeout=TERMINAL_OUTPUT_READ_TIMEOUT
                    )
                    if isinstance(message, (bytes, bytearray)) and message[0] == TERM_OUTPUT:
                        seen += bytes(message[1:])
                        if marker.encode() in seen and seen.count(marker.encode()) >= 2:
                            break
                if seen.count(marker.encode()) < 2:
                    result.error = "terminal output missing"
                    result.notes.append(seen[-120:].decode("utf-8", "replace"))
                await term.send(json.dumps({"type": "term-close", "id": term_id}))
        except Exception as exc:  # noqa: BLE001
            result.error = f"terminal {type(exc).__name__}: {exc}"

    async def _desktop_work(self, ws, result: CycleResult) -> None:
        """Ask for a keyframe and confirm at least one frame arrives."""
        await ws.send(json.dumps({"type": "keyframe"}))
        deadline = time.monotonic() + DESKTOP_DEADLINE
        frames = 0
        while time.monotonic() < deadline:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=DESKTOP_READ_TIMEOUT)
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                frames += 1
                if frames >= 1:
                    return
            else:
                data = json.loads(message)
                if data.get("type") == "error":
                    result.error = f"host error {data.get('code')}"
                    return
        result.error = "no video frame"

    async def run(
        self,
        cycles: int,
        pause: float,
        duration: float = 0.0,
        pid: int = 0,
        max_rss_mb: float = 0.0,
    ) -> int:
        """Cycles until @p cycles or @p duration is reached.

        With @p duration > 0 the run is time-bounded instead of count-bounded,
        which is what a 24 h soak needs; @p cycles then acts as a safety cap
        only. @p pid enables RSS sampling: the host process disappearing, RSS
        becoming unreadable after the first successful sample, or exceeding
        @p max_rss_mb are all reported as failures.
        """
        started = time.monotonic()
        # Wall clock, not the monotonic loop timer: a log read while the run is
        # still in flight needs to know when it began to say how far along the
        # 24 h it is. Cycle rows carry no timestamps of their own.
        print(
            f"soak start at={datetime.now().astimezone().isoformat(timespec='seconds')}"
            f" duration={duration:.1f}s cycles={cycles} pause={pause:g}s"
            f" intent={self.intent}",
            flush=True,
        )
        deadline = started + duration if duration > 0 else 0.0
        results: list[CycleResult] = []
        rss_samples: list[tuple[float, int]] = []
        rss_problem = ""
        rss_violation = False
        host_lost_at = 0

        def sample_rss() -> int | None:
            nonlocal rss_problem
            if pid <= 0:
                return None
            kb = host_rss_kb(pid)
            if kb is None:
                rss_problem = rss_problem or rss_problem_note(pid)
                return None
            rss_samples.append((time.monotonic(), kb))
            return kb

        sample_rss()
        lag = LoopLag()
        lag_stop = asyncio.Event()
        watcher = asyncio.create_task(sample_loop_lag(lag, lag_stop))
        worst_cycle = 0
        worst_cycle_lag_s = 0.0
        index = 1
        while index <= cycles:
            if deadline and time.monotonic() >= deadline:
                break
            lag_before = lag.worst_s
            result = await self.one_cycle(index)
            result.loop_lag_s = lag.worst_s - lag_before
            if result.loop_lag_s > worst_cycle_lag_s:
                worst_cycle_lag_s = result.loop_lag_s
                worst_cycle = index
            results.append(result)
            if pid > 0:
                kb = sample_rss()
                # Only a process that was readable and then vanished counts as
                # lost. A pid that never had a readable RSS (wrong pid,
                # platform without a sampler) is reported once in the summary
                # instead of aborting the protocol run.
                if kb is None and rss_samples:
                    host_lost_at = index
                rss_text = f" rss={(kb / 1024.0):6.1f}MB" if kb is not None else ""
            else:
                rss_text = ""
            status = "ok" if result.ok else f"FAIL ({result.error})"
            print(
                f"[{index:>3}] {result.intent:<8} {status:<48}"
                f" connect={result.connect_ms:6.0f}ms welcome={result.welcome_ms:6.0f}ms"
                f" work={result.work_ms:6.0f}ms{rss_text}",
                flush=True,
            )
            for note in result.notes:
                print(f"        note: {note}", flush=True)
            if not result.ok and result.loop_lag_s >= STALL_NOTE_S:
                print(
                    f"        stall: probe loop lag {result.loop_lag_s:.1f}s"
                    " (this machine stood still, not the host)",
                    flush=True,
                )
            if host_lost_at:
                print(f"FAIL: host pid {pid} disappeared at cycle {index}; stopping", flush=True)
                break
            index += 1
            await asyncio.sleep(pause)
        lag_stop.set()
        await watcher
        failed = [r for r in results if not r.ok]
        elapsed = time.monotonic() - started
        print()
        print(
            f"cycles={len(results)} ok={len(results) - len(failed)} failed={len(failed)}"
            f" elapsed={elapsed:.1f}s"
        )
        if failed:
            kinds: dict[str, int] = {}
            for item in failed:
                kinds[item.error] = kinds.get(item.error, 0) + 1
            for error, count in sorted(kinds.items(), key=lambda kv: -kv[1]):
                print(f"  {count:>3}x {error}")
        times = sorted(r.welcome_ms for r in results if r.ok)
        if times:
            p50 = times[len(times) // 2]
            p95 = times[min(len(times) - 1, int(len(times) * 0.95))]
            print(f"welcome latency p50={p50:.0f}ms p95={p95:.0f}ms")
        if worst_cycle_lag_s >= STALL_NOTE_S:
            print(
                f"probe stall: worst loop lag {worst_cycle_lag_s:.1f}s"
                f" at cycle {worst_cycle}"
            )
        if pid > 0:
            if rss_samples:
                values = [kb for _, kb in rss_samples]
                first, peak, last = values[0], max(values), values[-1]
                slope = rss_slope_mb_per_hour(rss_samples)
                # A handful of seconds cannot tell a leak from startup
                # allocation; say so instead of printing a huge number.
                slope_text = (
                    f" slope={slope:+.2f}MB/h"
                    if elapsed >= 300 and len(values) >= 30
                    else " slope=n/a (window too short)"
                )
                print(
                    f"host rss start={first / 1024.0:.1f}MB peak={peak / 1024.0:.1f}MB"
                    f" end={last / 1024.0:.1f}MB growth={(last - first) / 1024.0:+.1f}MB"
                    f"{slope_text} samples={len(values)}"
                )
                if max_rss_mb > 0 and peak / 1024.0 > max_rss_mb:
                    print(
                        f"FAIL: peak RSS {peak / 1024.0:.1f}MB exceeds"
                        f" --max-rss-mb {max_rss_mb:.1f}"
                    )
                    rss_violation = True
            elif rss_problem:
                print(f"rss: {rss_problem}")
        return 1 if failed or host_lost_at or rss_violation else 0


def main() -> int:
    parser = argparse.ArgumentParser(description="moLink stability soak")
    parser.add_argument("--host", required=True)
    parser.add_argument("--port", type=int, default=28418)
    parser.add_argument("--code", required=True, help="one-time code or resume token")
    parser.add_argument(
        "--cycles",
        type=int,
        default=None,
        help="stop after N cycles (default 10; ignored as a cap when --duration is set)",
    )
    parser.add_argument(
        "--duration",
        type=float,
        default=0.0,
        help="keep cycling for this many seconds (0 = use --cycles)",
    )
    parser.add_argument(
        "--pid",
        type=int,
        default=0,
        help="host pid to sample RSS from (Linux /proc, Windows tasklist, macOS ps; 0 = no sampling)",
    )
    parser.add_argument(
        "--max-rss-mb",
        type=float,
        default=0.0,
        help="fail when the host peak RSS exceeds this (0 = no ceiling)",
    )
    parser.add_argument(
        "--intent",
        default="terminal",
        choices=["desktop", "terminal", "files", "chat"],
    )
    parser.add_argument("--pause", type=float, default=0.5)
    args = parser.parse_args()
    if args.cycles is None:
        args.cycles = 1_000_000 if args.duration > 0 else 10
    if args.cycles <= 0:
        parser.error("--cycles must be positive")
    if args.duration < 0:
        parser.error("--duration must not be negative")
    soak = Soak(args.host, args.port, args.code, args.intent)
    try:
        return asyncio.run(
            soak.run(args.cycles, args.pause, args.duration, args.pid, args.max_rss_mb)
        )
    except KeyboardInterrupt:
        print("\ninterrupted", flush=True)
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
