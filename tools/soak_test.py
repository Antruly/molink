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

Every cycle is bounded by a hard deadline and the run aborts after a few
consecutive timeouts, printing `FAIL:` and the summary so `soak_report.py` can
write a verdict instead of leaving a process that silently stopped logging.
While the run is in flight a monitor thread writes a timestamped `heartbeat`
line at least every minute (even if a cycle never finishes) and a watchdog
ends the process if the event loop itself stops making progress. Recent
kernel MCE events are collected from journalctl and recorded in the log so a
24 h failure can say whether the machine stalled or the host did.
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
import threading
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

# A live 24 h run hung after a machine stall and wrote no further line for
# hours: every await below has its own timeout, but the cycle as a whole did
# not, and one leaked await (or a cleanup that ignored a read timeout) was
# enough to stop the probe while leaving its process alive. Bound each cycle
# end-to-end, abort after a few consecutive timeouts, and keep the launcher's
# wait() able to see the exit.
CYCLE_HARD_DEADLINE = 60.0
MAX_CONSECUTIVE_TIMEOUTS = 3
# Grace given to a cancelled cycle task before the run records the cycle as
# timed out and moves on; a task that still will not finish is handled by the
# process watchdog below.
CANCEL_GRACE_S = 1.0

# Progress heartbeat and watchdog. The heartbeat is written by a separate
# thread, not the event loop, so a loop stuck in a synchronous socket call or
# a leaked await still emits a line each interval and the silence is visible
# from the log alone. The watchdog is the last resort: if the loop stopped
# making progress for the whole hard deadline plus grace, the thread writes a
# FAIL line and exits the process so the launcher always reaps it.
HEARTBEAT_INTERVAL = 60.0
WATCHDOG_GRACE_S = 30.0
_MONITOR_TICK_S = 0.2
_OUTPUT_LOCK = threading.Lock()

# Test hook: SOAK_TEST_FORCE_TIMEOUT=1 (or a cycle number > 1) makes every
# handshake from that cycle on (default cycle 3) time out at once. Phase
# bounds are compressed too, so the abort path is exercised end to end in
# seconds against either a live host or a dead port. SOAK_TEST_HANG_CYCLE=N
# awaits forever in that cycle so the hard-deadline path can be tested.
FORCE_TIMEOUT_ENV = "SOAK_TEST_FORCE_TIMEOUT"
FORCE_HANG_ENV = "SOAK_TEST_HANG_CYCLE"
FORCED_TIMEOUT_FROM_CYCLE = 3
FORCED_PHASE_CAP_S = 2.0

MCE_RE = re.compile(r"mce:|Machine check|Hardware Error", re.IGNORECASE)


def emit(text: str = "") -> None:
    """Print one complete line, serialized with the monitor thread's writes."""
    with _OUTPUT_LOCK:
        print(text, flush=True)


def forced_timeout_start() -> int:
    """Cycle index from which the SOAK_TEST_FORCE_TIMEOUT hook times out."""
    value = os.environ.get(FORCE_TIMEOUT_ENV, "").strip()
    if not value or value.lower() in ("0", "false", "no", "off"):
        return 0
    if value.isdigit() and int(value) > 1:
        return int(value)
    return FORCED_TIMEOUT_FROM_CYCLE


def phase_timeout(value: float) -> float:
    """Compress phase bounds only while the forced-timeout test hook is on."""
    if forced_timeout_start():
        return min(value, FORCED_PHASE_CAP_S)
    return value


def parse_mce_events(output: str, limit: int = 5) -> list[str]:
    """Kernel MCE / hardware-error lines from journalctl kernel output."""
    events: list[str] = []
    for line in (output or "").splitlines():
        stripped = line.strip()
        if stripped and MCE_RE.search(stripped):
            events.append(stripped[:400])
    return events[-limit:] if limit > 0 else events


def recent_mce_events(since=None, platform: str | None = None, run=None) -> list[str]:
    """Recent kernel MCE timestamps, best effort; [] off Linux or without journald."""
    platform = sys.platform if platform is None else platform
    if not platform.startswith("linux"):
        return []
    args = ["journalctl", "-k", "--no-pager", "-o", "short-iso"]
    if since is not None:
        stamp = (since.isoformat(timespec="seconds")
                 if isinstance(since, datetime) else str(since))
        args.append(f"--since={stamp}")
    output = (run or _run_capture)(args)
    return parse_mce_events(output)


@dataclass
class RunProgress:
    """Snapshot shared between the event loop and the monitor thread."""

    started_mono: float
    cycle: int = 0
    phase: str = "starting"
    phase_since: float = 0.0
    cycles: int = 0
    ok: int = 0
    failed: int = 0
    rss_mb: float | None = None
    last_error: str = ""
    last_activity: float = 0.0
    last_heartbeat: float = 0.0
    active: bool = True
    lock: threading.Lock = field(default_factory=threading.Lock)

    def __post_init__(self) -> None:
        now = time.monotonic()
        if not self.phase_since:
            self.phase_since = now
        if not self.last_activity:
            self.last_activity = now
        if not self.last_heartbeat:
            self.last_heartbeat = now

    def set_phase(self, name: str) -> None:
        now = time.monotonic()
        with self.lock:
            self.phase = name
            self.phase_since = now
            self.last_activity = now

    def touch(self) -> None:
        with self.lock:
            self.last_activity = time.monotonic()

    def begin_cycle(self, index: int) -> None:
        now = time.monotonic()
        with self.lock:
            self.cycle = index
            self.phase = "cycle-start"
            self.phase_since = now
            self.last_activity = now

    def finish_cycle(self, ok: bool, error: str, rss_mb: float | None) -> None:
        now = time.monotonic()
        with self.lock:
            self.cycles += 1
            if ok:
                self.ok += 1
            else:
                self.failed += 1
                self.last_error = error
            if rss_mb is not None:
                self.rss_mb = rss_mb
            self.phase = "cycle-done"
            self.phase_since = now
            self.last_activity = now

    def heartbeat_line(self, now: float) -> str:
        with self.lock:
            elapsed = now - self.started_mono
            phase_age = now - self.phase_since
            rss = f" rss={self.rss_mb:.1f}MB" if self.rss_mb is not None else ""
            error = f" last_error={self.last_error}" if self.last_error else ""
            return (
                f"heartbeat at={datetime.now().astimezone().isoformat(timespec='seconds')}"
                f" elapsed={elapsed:.1f}s cycle={self.cycle} phase={self.phase}"
                f" phase_s={phase_age:.1f}s done={self.cycles} ok={self.ok}"
                f" failed={self.failed}{rss}{error}"
            )


def _consume_task(task: asyncio.Task) -> None:
    """Retrieve an abandoned cycle task's exception so asyncio does not warn."""
    try:
        if not task.cancelled():
            task.exception()
    except BaseException:  # noqa: BLE001 - best effort callback
        pass


def monitor_run(progress: RunProgress, stop: threading.Event) -> None:
    """Writes the heartbeat each interval and ends a wedged process."""
    while not stop.wait(_MONITOR_TICK_S):
        now = time.monotonic()
        with progress.lock:
            if not progress.active:
                continue
            last_heartbeat = progress.last_heartbeat
            last_activity = progress.last_activity
            phase = progress.phase
            cycle = progress.cycle
        if now - last_heartbeat >= HEARTBEAT_INTERVAL:
            emit(progress.heartbeat_line(now))
            with progress.lock:
                progress.last_heartbeat = now
        # A long explicit --pause is not a hang; every other phase must show
        # activity within the cycle deadline plus grace.
        if phase != "pause":
            limit = max(CYCLE_HARD_DEADLINE + WATCHDOG_GRACE_S, 1.0)
            if now - last_activity > limit:
                age = now - last_activity
                emit(
                    f"FAIL: probe watchdog: no progress for {age:.1f}s"
                    f" at cycle {cycle} phase={phase}; exiting"
                )
                os._exit(3)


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
    kwargs = {"capture_output": True, "text": True, "timeout": 10,
              "errors": "replace"}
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
    # A timeout (handshake, read or phase deadline) counts toward the
    # consecutive-timeout abort; hard_deadline means the whole cycle overran
    # CYCLE_HARD_DEADLINE and aborts the run on its own.
    timed_out: bool = False
    hard_deadline: bool = False


@dataclass
class Soak:
    host: str
    port: int
    token: str
    intent: str
    resume_token: str = ""
    progress: RunProgress | None = None

    def url(self) -> str:
        token = self.resume_token or self.token
        return f"ws://{self.host}:{self.port}/ws/session?token={token}"

    def _set_phase(self, name: str) -> None:
        if self.progress is not None:
            self.progress.set_phase(name)

    async def one_cycle(self, index: int) -> CycleResult:
        result = CycleResult(index=index, intent=self.intent, ok=False)
        started = time.monotonic()
        forced_from = forced_timeout_start()
        if forced_from and index >= forced_from:
            self._set_phase("forced-timeout")
            await asyncio.sleep(0.01)
            result.error = "timeout: timed out during opening handshake"
            result.timed_out = True
            return result
        hang = os.environ.get(FORCE_HANG_ENV, "").strip()
        if hang and (hang == "all" or hang == str(index)):
            self._set_phase("forced-hang")
            await asyncio.Event().wait()
        try:
            self._set_phase("session-connect")
            async with websockets.connect(
                self.url(),
                max_size=None,
                open_timeout=phase_timeout(CONNECT_TIMEOUT),
                close_timeout=phase_timeout(CLOSE_TIMEOUT),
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
                self._set_phase("welcome")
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
            result.timed_out = True
        except Exception as exc:  # noqa: BLE001 - the point is to record it
            result.error = f"{type(exc).__name__}: {exc}"
            if "TimeoutError" in type(exc).__name__ or "timed out" in str(exc).lower():
                result.timed_out = True
        self._set_phase("cycle-done")
        return result

    async def _await_welcome(self, ws, result: CycleResult) -> dict | None:
        deadline = time.monotonic() + phase_timeout(WELCOME_DEADLINE)
        while time.monotonic() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=phase_timeout(WELCOME_READ_TIMEOUT)
                )
            except asyncio.TimeoutError:
                result.error = "welcome timeout"
                result.timed_out = True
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
        result.timed_out = True
        return None

    async def _terminal_work(self, ws, welcome: dict, result: CycleResult) -> None:
        """Open a shell through the session's terminal endpoint and run a command."""
        token = self.resume_token or self.token
        url = f"ws://{self.host}:{self.port}/ws/terminal?token={token}"
        marker = f"soak{int(time.time() * 1000)}"
        try:
            self._set_phase("terminal-connect")
            async with websockets.connect(
                url,
                max_size=None,
                open_timeout=phase_timeout(TERMINAL_CONNECT_TIMEOUT),
                close_timeout=phase_timeout(CLOSE_TIMEOUT),
            ) as term:
                self._set_phase("terminal-open")
                await term.send(json.dumps({"type": "term-open", "cols": 80, "rows": 24}))
                term_id = None
                deadline = time.monotonic() + phase_timeout(TERMINAL_OPEN_DEADLINE)
                while term_id is None and time.monotonic() < deadline:
                    message = await asyncio.wait_for(
                        term.recv(), timeout=phase_timeout(TERMINAL_OPEN_READ_TIMEOUT)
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
                    result.timed_out = True
                    return
                self._set_phase("terminal-output")
                payload = bytes([TERM_INPUT]) + struct.pack("<Q", term_id)
                await term.send(payload + f"echo {marker}\r".encode())
                seen = b""
                deadline = time.monotonic() + phase_timeout(TERMINAL_OUTPUT_DEADLINE)
                while time.monotonic() < deadline:
                    message = await asyncio.wait_for(
                        term.recv(), timeout=phase_timeout(TERMINAL_OUTPUT_READ_TIMEOUT)
                    )
                    if isinstance(message, (bytes, bytearray)) and message[0] == TERM_OUTPUT:
                        seen += bytes(message[1:])
                        if marker.encode() in seen and seen.count(marker.encode()) >= 2:
                            break
                if seen.count(marker.encode()) < 2:
                    result.error = "terminal output missing"
                    result.timed_out = time.monotonic() >= deadline
                    result.notes.append(seen[-120:].decode("utf-8", "replace"))
                self._set_phase("terminal-close")
                await term.send(json.dumps({"type": "term-close", "id": term_id}))
        except Exception as exc:  # noqa: BLE001
            result.error = f"terminal {type(exc).__name__}: {exc}"
            if "TimeoutError" in type(exc).__name__ or "timed out" in str(exc).lower():
                result.timed_out = True

    async def _desktop_work(self, ws, result: CycleResult) -> None:
        """Ask for a keyframe and confirm at least one frame arrives."""
        self._set_phase("desktop-work")
        await ws.send(json.dumps({"type": "keyframe"}))
        deadline = time.monotonic() + phase_timeout(DESKTOP_DEADLINE)
        frames = 0
        while time.monotonic() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=phase_timeout(DESKTOP_READ_TIMEOUT)
                )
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
        result.timed_out = True

    async def _bounded_cycle(self, index: int, hard_deadline: float) -> tuple[CycleResult, bool]:
        """Run one cycle under a hard deadline that a leaked await cannot outlive.

        `asyncio.wait` (not `wait_for`) is used so a cycle task whose cleanup
        ignores cancellation cannot hold the whole run: after a short grace it
        is abandoned and the run is told the hard deadline was hit. The
        process watchdog covers the remaining case of an event loop that never
        returns to the monitor at all.
        """
        task = asyncio.create_task(self.one_cycle(index))
        try:
            done, _ = await asyncio.wait({task}, timeout=hard_deadline)
        except asyncio.CancelledError:
            task.cancel()
            raise
        if task in done:
            try:
                return task.result(), False
            except asyncio.CancelledError:
                raise
            except Exception as exc:  # noqa: BLE001 - the point is to record it
                return CycleResult(
                    index=index, intent=self.intent, ok=False,
                    error=f"{type(exc).__name__}: {exc}",
                ), False
        task.cancel()
        try:
            await asyncio.wait({task}, timeout=CANCEL_GRACE_S)
        except asyncio.CancelledError:
            pass
        if not task.done():
            task.add_done_callback(_consume_task)
        return CycleResult(
            index=index, intent=self.intent, ok=False,
            error=f"timeout: cycle hard deadline {hard_deadline:g}s exceeded",
            timed_out=True, hard_deadline=True,
        ), True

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
        run_started_wall = datetime.now().astimezone()
        # Wall clock, not the monotonic loop timer: a log read while the run is
        # still in flight needs to know when it began to say how far along the
        # 24 h it is. Cycle rows carry no timestamps of their own.
        emit(
            f"soak start at={run_started_wall.isoformat(timespec='seconds')}"
            f" duration={duration:.1f}s cycles={cycles} pause={pause:g}s"
            f" intent={self.intent}"
        )
        deadline = started + duration if duration > 0 else 0.0
        results: list[CycleResult] = []
        rss_samples: list[tuple[float, int]] = []
        rss_problem = ""
        rss_violation = False
        host_lost_at = 0
        abort_reason = ""
        consecutive_timeouts = 0
        mce_events: list[str] = []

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
        progress = RunProgress(started_mono=started)
        self.progress = progress
        monitor_stop = threading.Event()
        monitor = threading.Thread(
            target=monitor_run, args=(progress, monitor_stop),
            name="soak-monitor", daemon=True,
        )
        monitor.start()
        lag = LoopLag()
        lag_stop = asyncio.Event()
        watcher = asyncio.create_task(sample_loop_lag(lag, lag_stop))
        worst_cycle = 0
        worst_cycle_lag_s = 0.0
        index = 1
        try:
            while index <= cycles:
                if deadline and time.monotonic() >= deadline:
                    break
                progress.begin_cycle(index)
                lag_before = lag.worst_s
                result, _hard_hit = await self._bounded_cycle(
                    index, CYCLE_HARD_DEADLINE
                )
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
                    kb = None
                    rss_text = ""
                progress.finish_cycle(
                    result.ok, result.error,
                    (kb / 1024.0) if kb is not None else None,
                )
                status = "ok" if result.ok else f"FAIL ({result.error})"
                emit(
                    f"[{index:>3}] {result.intent:<8} {status:<48}"
                    f" connect={result.connect_ms:6.0f}ms welcome={result.welcome_ms:6.0f}ms"
                    f" work={result.work_ms:6.0f}ms{rss_text}"
                )
                for note in result.notes:
                    emit(f"        note: {note}")
                if not result.ok and result.loop_lag_s >= STALL_NOTE_S:
                    emit(
                        f"        stall: probe loop lag {result.loop_lag_s:.1f}s"
                        f" at={datetime.now().astimezone().isoformat(timespec='seconds')}"
                        " (this machine stood still, not the host)"
                    )
                if result.timed_out:
                    consecutive_timeouts += 1
                else:
                    consecutive_timeouts = 0
                if result.hard_deadline:
                    abort_reason = (
                        f"cycle {index} exceeded hard deadline"
                        f" {CYCLE_HARD_DEADLINE:g}s; run aborted"
                    )
                elif consecutive_timeouts >= MAX_CONSECUTIVE_TIMEOUTS:
                    abort_reason = (
                        f"{consecutive_timeouts} consecutive timeouts"
                        f" (last: {result.error}); run aborted"
                    )
                if host_lost_at:
                    emit(f"FAIL: host pid {pid} disappeared at cycle {index}; stopping")
                    break
                if abort_reason:
                    break
                index += 1
                if pause > 0:
                    progress.set_phase("pause")
                    await asyncio.sleep(pause)
            progress.set_phase("mce-scan")
            try:
                mce_events = recent_mce_events(run_started_wall)
            except Exception:  # noqa: BLE001 - evidence is best effort
                mce_events = []
        finally:
            lag_stop.set()
            try:
                await watcher
            except Exception:  # noqa: BLE001 - cleanup must not mask the result
                pass
            with progress.lock:
                progress.active = False
            monitor_stop.set()
            monitor.join(timeout=2.0)
            self.progress = None
        failed = [r for r in results if not r.ok]
        elapsed = time.monotonic() - started
        for event in mce_events:
            emit(f"machine: {event}")
        if abort_reason:
            machine_note = f"; machine: {mce_events[-1]}" if mce_events else ""
            emit(f"FAIL: {abort_reason}{machine_note}")
        emit()
        emit(
            f"cycles={len(results)} ok={len(results) - len(failed)} failed={len(failed)}"
            f" elapsed={elapsed:.1f}s"
        )
        if failed:
            kinds: dict[str, int] = {}
            for item in failed:
                kinds[item.error] = kinds.get(item.error, 0) + 1
            for error, count in sorted(kinds.items(), key=lambda kv: -kv[1]):
                emit(f"  {count:>3}x {error}")
        times = sorted(r.welcome_ms for r in results if r.ok)
        if times:
            p50 = times[len(times) // 2]
            p95 = times[min(len(times) - 1, int(len(times) * 0.95))]
            emit(f"welcome latency p50={p50:.0f}ms p95={p95:.0f}ms")
        if worst_cycle_lag_s >= STALL_NOTE_S:
            emit(
                f"probe stall: worst loop lag {worst_cycle_lag_s:.1f}s"
                f" at cycle {worst_cycle}"
                f" at={datetime.now().astimezone().isoformat(timespec='seconds')}"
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
                emit(
                    f"host rss start={first / 1024.0:.1f}MB peak={peak / 1024.0:.1f}MB"
                    f" end={last / 1024.0:.1f}MB growth={(last - first) / 1024.0:+.1f}MB"
                    f"{slope_text} samples={len(values)}"
                )
                if max_rss_mb > 0 and peak / 1024.0 > max_rss_mb:
                    emit(
                        f"FAIL: peak RSS {peak / 1024.0:.1f}MB exceeds"
                        f" --max-rss-mb {max_rss_mb:.1f}"
                    )
                    rss_violation = True
            elif rss_problem:
                emit(f"rss: {rss_problem}")
        return 1 if (failed or host_lost_at or rss_violation or abort_reason) else 0


def run_event_loop(coro):
    """Run one coroutine with a bounded shutdown for abandoned tasks.

    asyncio.run cancels pending tasks and waits for them forever; a cycle task
    whose cleanup ignores cancellation would hang process exit even after the
    run already printed its verdict. Cancel pending tasks with a grace period
    and close the loop instead.
    """
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    try:
        return loop.run_until_complete(coro)
    finally:
        pending = [task for task in asyncio.all_tasks(loop) if not task.done()]
        for task in pending:
            task.cancel()
        if pending:
            try:
                loop.run_until_complete(
                    asyncio.wait(pending, timeout=CANCEL_GRACE_S)
                )
            except BaseException:  # noqa: BLE001 - closing must not raise
                pass
        try:
            loop.run_until_complete(loop.shutdown_asyncgens())
        except BaseException:  # noqa: BLE001
            pass
        loop.close()
        asyncio.set_event_loop(None)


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
        return run_event_loop(
            soak.run(args.cycles, args.pause, args.duration, args.pid, args.max_rss_mb)
        )
    except KeyboardInterrupt:
        emit("\ninterrupted")
        return 130


if __name__ == "__main__":
    status = main()
    try:
        sys.stdout.flush()
        sys.stderr.flush()
    finally:
        # Skip interpreter shutdown: a lingering executor thread or an
        # abandoned cycle task must not keep a finished probe alive.
        os._exit(status)
