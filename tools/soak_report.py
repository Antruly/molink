#!/usr/bin/env python3
"""Read a `tools/soak_test.py` log and say whether it satisfies the M4 soak bar.

The soak itself prints a lot of per-cycle lines and four summary lines at the
very end. Deciding whether a run counts as the 24 h acceptance is a fixed
reading of those lines -- `failed=0`, a full day of elapsed time, peak RSS
under the cap and a flat slope -- so it belongs in a script rather than in a
pair of eyes at the end of a long unattended run.

    python3 tools/soak_report.py /home/zwy/molink-soak/soak-2026-12-16.log

Exit code 0 only for a run that meets every rule; 1 otherwise (including a
log whose summary has not been written yet, which is how a still-running soak
is reported without pretending it passed). `--markdown` prints the three
summary lines ready to paste into docs/soak.md. `--progress` reads a log that
is still being written and prints the counters and host RSS seen so far
without giving a verdict; it exits 3 when the log file has not grown for
--stale-after seconds (default 120), so a hung probe is visible instead of
looking like a run that is merely quiet, and 4 when the peak RSS it has seen
already exceeds --max-rss-mb (default 600), so a run that can no longer pass
is called out at hour N rather than in a summary at hour 24. The same progress
view prints the RSS trend of the window so far next to what it projects to at
the target if the host holds its latest value, since the verdict's slope is
read over the whole run. For a run that records no duration of its own it
also says how far elapsed is toward the --min-hours bar (`bar:`), as a
reading only.
`--artifact <core-binary>` hashes a preserved copy of the host binary and
prints it with the report, so a log
started before the launcher recorded a digest still names the bytes it ran;
when the log header carries a digest the two must agree or the verdict fails.
With `--progress` and no explicit `--artifact`, the copy `soak_launch.py` left
next to the log (its name ends in the header digest's first 8 hex digits) is
picked up automatically; zero or several candidates name none rather than
guess, and the verdict still takes only the explicit `--artifact`.
A log whose probe wrote a `FAIL:` line and exited before any summary (the host
process disappeared, for example) is not a run still in flight: `--progress`
names it `soak progress: failed` and exits 5, before the stall and budget
checks, and the verdict lists the `FAIL:` line instead of only saying the run
has not finished.
A log stopped from outside (`<log>.stopped`) is likewise not still in flight:
`--progress` names it `soak progress: stopped` and exits 6, freezes elapsed at
the stop note's wall clock instead of letting it keep growing, and never calls
the stopped file stalled. A note older than the log itself belongs to an
earlier run that used the same path and is ignored; so is a note whose
`last_cycle` disagrees with the last cycle row in the log, even when the
message times cannot tell the two runs apart.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import sys
import time
from dataclasses import dataclass, field
from datetime import datetime, timedelta

CYCLE_RE = re.compile(r"^\[\s*(\d+)\]\s+(\S+)\s+(ok|FAIL)\b(.*)$")
FAIL_DETAIL_RE = re.compile(r"FAIL\s*\(([^)]*)\)")
CYCLE_RSS_RE = re.compile(r"\brss=\s*([0-9.]+)MB\b")
CYCLE_WELCOME_RE = re.compile(r"\bwelcome=\s*([0-9]+)ms\b")
SUMMARY_RE = re.compile(
    r"^cycles=(\d+) ok=(\d+) failed=(\d+) elapsed=([0-9.]+)s[ \t]*$", re.M
)
LATENCY_RE = re.compile(
    r"^welcome latency p50=([0-9.]+)ms p95=([0-9.]+)ms[ \t]*$", re.M
)
RSS_RE = re.compile(
    r"^host rss start=([0-9.]+)MB peak=([0-9.]+)MB end=([0-9.]+)MB "
    r"growth=([+-][0-9.]+)MB "
    r"(?:slope=([+-][0-9.]+)MB/h|slope=n/a \(window too short\)) "
    r"samples=(\d+)[ \t]*$",
    re.M,
)
FAIL_RE = re.compile(r"^FAIL: (.+)$", re.M)
RSS_PROBLEM_RE = re.compile(r"^rss: (.+)$", re.M)
HOST_RE = re.compile(
    r"^host: version=(\S+) platform=(\S+) core=(.+?)(?: sha256=([0-9a-f]{64}))?[ \t]*$",
    re.M,
)
# The host prints this line once at startup; it is the only build marker an
# older soak log (started before the launcher recorded a header) carries.
HOST_LISTEN_RE = re.compile(r"^moLink Core (\S+) listening\b", re.M)
# Wall-clock start written by the probe before the first cycle. Rows below it
# have no timestamps, so this is the only way to tell how far into the run a
# log read in flight is.
START_RE = re.compile(r"^soak start at=(\S+) duration=([0-9.]+)s\b", re.M)
# `<log>.stopped`, written by tools/soak_launch.py when a stop signal ends the
# run: the log itself has no summary then, so only this file says it was ended
# from outside rather than still running.
STOP_NOTE_RE = re.compile(
    r"^signal=(\S+) signum=(\d+) elapsed=([0-9.]+)s last_cycle=(\S+) at=(\S+)$",
    re.M,
)


@dataclass
class SoakLog:
    """Everything the verdict reads from one soak log.

    The fields are the summary lines plus the cycle rows; `None` means the
    corresponding summary line was not in the log (run still going, or a
    later failure prevented it from being printed).
    """

    path: str
    rows: int = 0
    ok_rows: int = 0
    fail_rows: int = 0
    last_index: int = 0
    last_status: str = ""
    last_row: str = ""
    errors: list[str] = field(default_factory=list)
    cycles: int | None = None
    ok: int | None = None
    failed: int | None = None
    elapsed_s: float | None = None
    p50_ms: int | None = None
    p95_ms: int | None = None
    rss_start: float | None = None
    rss_peak: float | None = None
    rss_end: float | None = None
    rss_growth: float | None = None
    rss_slope: float | None = None
    rss_samples: int | None = None
    rss_slope_reported: bool = False
    rss_problem: str = ""
    host_version: str | None = None
    host_platform: str | None = None
    host_core: str | None = None
    host_sha256: str | None = None
    host_version_source: str = ""
    start_iso: str | None = None
    start_at: datetime | None = None
    start_source: str = ""
    duration_s: float | None = None
    fail_lines: list[str] = field(default_factory=list)
    rss_values: list[float] = field(default_factory=list)
    # Welcome latency of the ok cycles, so an in-flight run can show its
    # latency spread the same way it already shows its RSS range.
    welcome_values: list[int] = field(default_factory=list)
    # Seconds since the log file was last written; None when unknown. An
    # in-flight soak that stopped growing looks identical to a healthy one in
    # every counter, so the file's mtime is the only sign it has stalled.
    age_s: float | None = None
    # Filled from `<log>.stopped` when the launcher ended the run on a signal.
    stop_signal: str = ""
    stop_elapsed_s: float | None = None
    stop_cycle: int | None = None
    stop_at: str = ""
    stop_at_dt: datetime | None = None


def parse_log(text: str, path: str = "<log>") -> SoakLog:
    log = SoakLog(path=path)
    lines = text.splitlines()
    for line in lines:
        match = CYCLE_RE.match(line)
        if not match:
            continue
        log.rows += 1
        index = int(match.group(1))
        status = match.group(3)
        if index >= log.last_index:
            log.last_index = index
            log.last_status = status
            log.last_row = line.strip()
        if status == "ok":
            log.ok_rows += 1
        else:
            log.fail_rows += 1
            detail = FAIL_DETAIL_RE.search(line)
            error = detail.group(1).strip() if detail else ""
            log.errors.append(
                f"cycle {index}: {error}" if error else f"cycle {index}: FAIL"
            )
        rss = CYCLE_RSS_RE.search(match.group(4))
        if rss:
            log.rss_values.append(float(rss.group(1)))
        if status == "ok":
            welcome = CYCLE_WELCOME_RE.search(match.group(4))
            if welcome:
                log.welcome_values.append(int(welcome.group(1)))

    summary = SUMMARY_RE.search(text)
    if summary:
        log.cycles = int(summary.group(1))
        log.ok = int(summary.group(2))
        log.failed = int(summary.group(3))
        log.elapsed_s = float(summary.group(4))

    latency = LATENCY_RE.search(text)
    if latency:
        log.p50_ms = int(float(latency.group(1)))
        log.p95_ms = int(float(latency.group(2)))

    rss = RSS_RE.search(text)
    if rss:
        log.rss_start = float(rss.group(1))
        log.rss_peak = float(rss.group(2))
        log.rss_end = float(rss.group(3))
        log.rss_growth = float(rss.group(4))
        log.rss_samples = int(rss.group(6))
        if rss.group(5) is not None:
            log.rss_slope = float(rss.group(5))
            log.rss_slope_reported = True

    problem = RSS_PROBLEM_RE.search(text)
    if problem:
        log.rss_problem = problem.group(1).strip()

    host = HOST_RE.search(text)
    if host:
        log.host_version = host.group(1)
        log.host_platform = host.group(2)
        log.host_core = host.group(3).strip()
        log.host_sha256 = host.group(4)

    start = START_RE.search(text)
    if start:
        iso = start.group(1)
        log.start_iso = iso
        log.start_source = "probe"
        log.duration_s = float(start.group(2))
        try:
            log.start_at = datetime.fromisoformat(iso)
        except ValueError:
            log.start_at = None

    log.fail_lines = [match.group(1).strip() for match in FAIL_RE.finditer(text)]
    return log


def apply_stop_note(log: SoakLog) -> None:
    """Pick up `<log>.stopped` when the launcher ended this run on a signal.

    Stopping the transient unit leaves the probe log without a summary line,
    which on its own reads like a run still being written. The note records
    the signal, how long it ran and the last cycle reached, so the verdict
    can say the run was stopped instead of only "has not finished".
    """
    if not log.path or log.path.startswith("<"):
        return
    stop_path = log.path + ".stopped"
    try:
        with open(stop_path, "r", encoding="utf-8",
                  errors="replace") as fh:
            text = fh.read()
        note_mtime = os.stat(stop_path).st_mtime
    except OSError:
        return
    try:
        log_mtime = os.stat(log.path).st_mtime
    except OSError:
        log_mtime = note_mtime
    if log_mtime > note_mtime:
        # The log was written after the note was filed, so the note belongs to
        # an earlier run that used the same path. A launcher clears stale
        # sidecars before reusing a path; a hand-started log has no launcher,
        # and without this check its --progress would report `stopped` (exit 6)
        # from the first cycle on with the old run's frozen clock.
        return
    match = STOP_NOTE_RE.search(text)
    if not match:
        return
    note_cycle = int(match.group(4)) if match.group(4).isdigit() else None
    # The note names the last cycle the probe had reached. A log that is on a
    # different cycle (or has rows while the note says none) belongs to another
    # run, even when the mtimes are too close to tell -- files copied around
    # keep their ordering but not their run. Cross-check the content so a
    # stale note cannot freeze a fresh log at somebody else's cycle.
    if log.rows:
        if note_cycle is None or note_cycle != log.last_index:
            return
    elif note_cycle is not None:
        return
    log.stop_signal = match.group(1)
    log.stop_elapsed_s = float(match.group(3))
    log.stop_cycle = note_cycle
    log.stop_at = match.group(5)
    iso = log.stop_at
    if iso.endswith("Z"):
        iso = iso[:-1] + "+00:00"
    try:
        log.stop_at_dt = datetime.fromisoformat(iso)
    except ValueError:
        log.stop_at_dt = None


def host_log_version(log_path: str) -> str | None:
    """The host build named by the sibling `.host` capture, if there is one.

    A launcher-written header is the primary answer; a log started before the
    header existed only has the host's own `moLink Core <ver> listening` line
    in `<log>.host`. That line is tied to this exact run, so the report can
    name the build instead of leaving the verdict unattributed.
    """
    if not log_path or log_path.startswith("<"):
        return None
    try:
        with open(log_path + ".host", "r", encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError:
        return None
    match = HOST_LISTEN_RE.search(text)
    return match.group(1) if match else None


HOST_STAMP_RE = re.compile(
    r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})(?:\.(\d+))?\s"
)


def host_log_start(log_path: str) -> datetime | None:
    """Start wall clock of runs that predate the probe's `soak start` line.

    The host's own capture (`<log>.host`) stamps its first log lines with the
    moment the host came up, a second or so before the probe's first cycle.
    That ties the clock to this exact run, so an in-flight log started by an
    older build can still say how long it has been going. Only the head of the
    file is read: a 24 h capture is tens of megabytes and the startup lines
    are at the top. A capture with no timestamp yields None.
    """
    if not log_path or log_path.startswith("<"):
        return None
    try:
        with open(log_path + ".host", "r", encoding="utf-8",
                  errors="replace") as fh:
            head = fh.read(64 * 1024)
    except OSError:
        return None
    for line in head.splitlines():
        match = HOST_STAMP_RE.match(line)
        if not match:
            continue
        try:
            stamp = datetime.strptime(match.group(1), "%Y-%m-%d %H:%M:%S")
        except ValueError:
            continue
        if match.group(2):
            stamp = stamp.replace(
                microsecond=int((match.group(2) + "000000")[:6])
            )
        return stamp
    return None


def host_line(log: SoakLog) -> str | None:
    """The launcher's `host: version=... platform=... core=...` header.

    Logs started before the launcher recorded it fall back to the version in
    the sibling `.host` file and say where the version came from; with neither
    source nothing is printed rather than inventing a build for the verdict.
    """
    if log.host_version_source == "host-log":
        return f"host: version={log.host_version} (read from {log.path}.host)"
    if log.host_version is None or log.host_platform is None:
        return None
    core = f" core={log.host_core}" if log.host_core else ""
    sha256 = f" sha256={log.host_sha256}" if log.host_sha256 else ""
    return (f"host: version={log.host_version} "
            f"platform={log.host_platform}{core}{sha256}")


@dataclass
class Artifact:
    """A preserved copy of the core binary a soak ran against."""

    path: str
    sha256: str
    size: int


def digest_file(path: str) -> Artifact:
    """Hash `path` in fixed blocks so a multi-hundred-MB core stays cheap."""
    digest = hashlib.sha256()
    size = 0
    with open(path, "rb") as handle:
        while True:
            block = handle.read(1024 * 1024)
            if not block:
                break
            digest.update(block)
            size += len(block)
    return Artifact(path=path, sha256=digest.hexdigest(), size=size)


def artifact_line(artifact: Artifact) -> str:
    return f"binary: sha256={artifact.sha256} size={artifact.size} ({artifact.path})"


def preserved_artifact_path(
    log_path: str,
    core: str | None,
    sha256: str | None,
) -> str | None:
    """Find the launcher's copy of the soaked binary next to the log.

    tools/soak_launch.py keeps `<core name>-<version>-<sha256[:8]>` in the log
    directory, so --progress on a running log need not be told the path by
    hand: the digest in the log header says which copy belongs to the run.
    Only a single match counts -- no match (an older run) or several
    (ambiguous) leave the artifact unnamed rather than guessing.
    """
    if not core or not sha256 or len(sha256) != 64:
        return None
    directory = os.path.dirname(os.path.abspath(log_path))
    base = os.path.basename(core)
    suffix = f"-{sha256[:8]}"
    try:
        names = os.listdir(directory)
    except OSError:
        return None
    matches = [
        os.path.join(directory, name)
        for name in names
        if name.startswith(base + "-") and name.endswith(suffix)
        and os.path.isfile(os.path.join(directory, name))
    ]
    return matches[0] if len(matches) == 1 else None


def artifact_problems(log: SoakLog, artifact: Artifact) -> list[str]:
    """The preserved binary has to be the one the log header recorded."""
    if log.host_sha256 and artifact.sha256 != log.host_sha256:
        return [
            f"binary artifact sha256={artifact.sha256} does not match the log "
            f"header sha256={log.host_sha256}"
        ]
    return []


def verdict(
    log: SoakLog,
    min_hours: float = 24.0,
    max_rss_mb: float = 600.0,
    max_slope_mb_h: float = 1.0,
    max_p95_ms: float = 0.0,
) -> list[str]:
    """Reasons this log does not satisfy the acceptance; empty means pass."""
    problems: list[str] = []
    if log.cycles is None:
        if log.rows:
            problems.append(
                f"no summary line: run has not finished "
                f"({log.rows} cycles so far, last #{log.last_index} {log.last_status})"
            )
        else:
            problems.append("no summary line and no cycle rows: empty or unrelated log")
        for line in log.fail_lines:
            problems.append(f"log reports: FAIL: {line}")
        if log.stop_signal:
            elapsed = (f" after {log.stop_elapsed_s / 3600.0:.1f}h"
                       if log.stop_elapsed_s is not None else "")
            cycle = (f" at cycle {log.stop_cycle}"
                     if log.stop_cycle is not None else "")
            problems.append(
                f"run was stopped by {log.stop_signal}{elapsed}{cycle}, "
                "not finished"
            )
        return problems

    # The summary is printed only after the loop exits, so a `FAIL:` line
    # before it (host disappeared, peak RSS over the cap) means the run is
    # not a pass even when the counters look symmetric.
    for line in log.fail_lines:
        problems.append(f"log reports: FAIL: {line}")

    if log.failed != 0:
        problems.append(f"failed={log.failed} cycles did not succeed")
    if log.ok != log.cycles:
        problems.append(f"ok={log.ok} does not match cycles={log.cycles}")
    if log.rows and log.rows != log.cycles:
        problems.append(
            f"summary says cycles={log.cycles} but the log has {log.rows} cycle lines"
        )
    if log.rows and log.ok_rows != log.ok:
        problems.append(
            f"summary says ok={log.ok} but {log.ok_rows} cycle lines are ok"
        )
    if log.rows and log.fail_rows != log.failed:
        problems.append(
            f"summary says failed={log.failed} but {log.fail_rows} cycle lines failed"
        )

    if log.elapsed_s is None:
        problems.append("summary has no elapsed time")
    else:
        # The loop checks the deadline before starting a cycle, so a
        # --duration 86400 run ends at 86400 s or slightly after.
        required_s = min_hours * 3600.0
        if log.elapsed_s + 1.0 < required_s:
            problems.append(
                f"elapsed={log.elapsed_s:.1f}s is short of {min_hours:g}h "
                f"({required_s:.0f}s) by {required_s - log.elapsed_s:.0f}s"
            )

    if log.p95_ms is not None and max_p95_ms > 0 and log.p95_ms > max_p95_ms:
        problems.append(f"welcome latency p95={log.p95_ms}ms exceeds {max_p95_ms:.0f}ms")

    if log.rss_peak is None:
        detail = f" ({log.rss_problem})" if log.rss_problem else ""
        problems.append(f"host RSS was not sampled{detail}")
    else:
        if log.rss_peak > max_rss_mb:
            problems.append(
                f"peak RSS {log.rss_peak:.1f}MB exceeds {max_rss_mb:.1f}MB"
            )
        if not log.rss_slope_reported:
            problems.append("RSS slope is n/a (window too short to rule out a leak)")
        elif log.rss_slope is not None and abs(log.rss_slope) > max_slope_mb_h:
            problems.append(
                f"RSS slope {log.rss_slope:+.2f}MB/h exceeds ±{max_slope_mb_h:.2f}MB/h"
            )
    return problems


def summary_lines(log: SoakLog) -> list[str]:
    """The three summary lines exactly as soak_test.py prints them."""
    out = [
        f"cycles={log.cycles} ok={log.ok} failed={log.failed} "
        f"elapsed={log.elapsed_s:.1f}s"
    ]
    if log.p50_ms is not None and log.p95_ms is not None:
        out.append(f"welcome latency p50={log.p50_ms}ms p95={log.p95_ms}ms")
    if log.rss_peak is not None:
        slope = (
            f"{log.rss_slope:+.2f}MB/h" if log.rss_slope_reported else "n/a (window too short)"
        )
        out.append(
            f"host rss start={log.rss_start:.1f}MB peak={log.rss_peak:.1f}MB "
            f"end={log.rss_end:.1f}MB growth={log.rss_growth:+.1f}MB "
            f"slope={slope} samples={log.rss_samples}"
        )
    return out


def elapsed_span(
    log: SoakLog, now: datetime | None = None
) -> tuple[float, datetime] | None:
    """Hours since the run began and that start time, None when unknown."""
    started = log.start_at
    if started is None:
        return None
    ref = now
    if ref is None:
        ref = datetime.now(started.tzinfo) if started.tzinfo else datetime.now()
    elif started.tzinfo and ref.tzinfo is None:
        ref = ref.replace(tzinfo=started.tzinfo)
    return max(0.0, (ref - started).total_seconds() / 3600.0), started


def elapsed_line(
    log: SoakLog,
    now: datetime | None = None,
    stopped: bool = False,
) -> str | None:
    """How far into the run an in-flight log is, by wall clock.

    The probe's cycle rows carry no timestamps; only the `soak start` line it
    prints before the first cycle says when the run began. Logs from older
    builds lack that line, so their start comes from the timestamped startup
    lines in the sibling `.host` capture; when neither exists there is nothing
    honest to print.
    """
    span = elapsed_span(log, now)
    if span is None:
        return None
    hours, started = span
    if log.duration_s and log.duration_s > 0:
        target_h = log.duration_s / 3600.0
        pct = hours / target_h * 100.0 if target_h else 0.0
        if stopped:
            return (f"  elapsed: {hours:.1f}h of {target_h:.1f}h ({pct:.0f}%), "
                    "stopped before the end")
        eta = (started + timedelta(seconds=log.duration_s)).strftime("%Y-%m-%d %H:%M")
        return (f"  elapsed: {hours:.1f}h of {target_h:.1f}h ({pct:.0f}%), "
                f"eta {eta}")
    if log.start_source == "host-log":
        return f"  elapsed: {hours:.1f}h since {log.start_iso} (from host log)"
    return f"  elapsed: {hours:.1f}h since {log.start_iso}"


def bar_line(
    log: SoakLog,
    target_hours: float = 24.0,
    now: datetime | None = None,
) -> str | None:
    """How much of the verdict's time bar an in-flight run has covered.

    `elapsed` can only give a share and an end time when the probe recorded
    its own --duration; logs from older probes (start read from the `.host`
    capture) and cycles-bounded runs have no target of their own, yet the
    verdict still measures elapsed against --min-hours. Say how far the run
    is toward that bar, labelled as the bar rather than a run duration: a run
    launched to stop earlier is simply judged short, and the line never
    claims when the probe will exit.
    """
    if log.duration_s and log.duration_s > 0:
        return None
    if target_hours <= 0:
        return None
    span = elapsed_span(log, now)
    if span is None:
        return None
    hours, started = span
    pct = hours / target_hours * 100.0
    if hours < target_hours:
        left = target_hours - hours
        reached = started + timedelta(hours=target_hours)
        return (
            f"  bar: {hours:.1f}h of {target_hours:.1f}h ({pct:.0f}%), "
            f"{left:.1f}h to go (bar reached at {reached:%Y-%m-%d %H:%M})"
        )
    return (
        f"  bar: {hours:.1f}h of {target_hours:.1f}h ({pct:.0f}%), "
        f"past by {hours - target_hours:.1f}h"
    )


def format_age(seconds: float) -> str:
    if seconds < 90:
        return f"{seconds:.0f}s"
    if seconds < 5400:
        return f"{seconds / 60.0:.1f}m"
    return f"{seconds / 3600.0:.1f}h"


def is_stalled(log: SoakLog, stale_after_s: float) -> bool:
    return (
        log.cycles is None
        and not log.stop_signal
        and log.age_s is not None
        and stale_after_s > 0
        and log.age_s > stale_after_s
    )


def least_squares_slope(
    times: list[float], values: list[float]
) -> float | None:
    """Slope of values over times (hours -> MB/h), None when undefined."""
    if len(times) < 2:
        return None
    n = float(len(times))
    mean_t = sum(times) / n
    mean_v = sum(values) / n
    denominator = sum((t - mean_t) ** 2 for t in times)
    if denominator <= 0:
        return None
    return sum((t - mean_t) * (v - mean_v)
               for t, v in zip(times, values)) / denominator


def rss_trend_mb_per_hour(
    log: SoakLog,
    now: datetime | None = None,
    target_hours: float = 24.0,
) -> tuple[float, float, float, float, int] | None:
    """RSS trend now and where it lands if the host stays where it is.

    Cycle rows carry no timestamps, so each row is placed at uniform spacing
    between the run start and now, the same assumption the elapsed line makes.
    The verdict reads the slope of the finished run, and an early window is
    dominated by startup settling that later averages out, so the second
    number extends the series at the latest RSS until the target duration and
    asks what the verdict's slope would be then. Both are estimates, so the
    caller prints them as readings and leaves the exit code alone.

    Returns (slope_now, span_hours, projected, target_hours, samples), or None
    when the start is unknown or before the probe's own 300 s / 30 sample
    floor.
    """
    started = log.start_at
    values = log.rss_values
    if started is None or len(values) < 2:
        return None
    ref = now
    if ref is None:
        ref = datetime.now(started.tzinfo) if started.tzinfo else datetime.now()
    elif started.tzinfo and ref.tzinfo is None:
        ref = ref.replace(tzinfo=started.tzinfo)
    span_s = max(0.0, (ref - started).total_seconds())
    if span_s < 300.0 or len(values) < 30:
        return None
    span_h = span_s / 3600.0
    times = [span_h * i / (len(values) - 1) for i in range(len(values))]
    slope_now = least_squares_slope(times, values)
    if slope_now is None:
        return None
    if log.duration_s and log.duration_s > 0:
        target = log.duration_s / 3600.0
    else:
        target = target_hours
    target = max(target, span_h)
    if target - span_h < 1e-9:
        return slope_now, span_h, slope_now, span_h, len(values)
    # Hold the latest reading for the rest of the run; the synthetic rows keep
    # the same cadence as the real ones so the least-squares fit weighs both
    # stretches by their duration.
    extra = max(1, int(round(len(values) * (target - span_h) / span_h)))
    ext_times = times + [
        span_h + (target - span_h) * (i + 1) / extra for i in range(extra)
    ]
    ext_values = list(values) + [values[-1]] * extra
    projected = least_squares_slope(ext_times, ext_values)
    return slope_now, span_h, projected if projected is not None else slope_now, target, len(values)


def progress_lines(
    log: SoakLog,
    stale_after_s: float = 120.0,
    artifact: Artifact | None = None,
    max_rss_mb: float = 600.0,
    max_slope_mb_h: float = 1.0,
    target_hours: float = 24.0,
) -> list[str]:
    """What an in-flight log has shown so far; no verdict is implied."""
    out = [f"log: {log.path}"]
    host = host_line(log)
    if host:
        out.append(f"  {host}")
    if artifact is not None:
        out.append(f"  {artifact_line(artifact)}")
        for problem in artifact_problems(log, artifact):
            out.append(f"  problem: {problem}")
    if not log.rows:
        out.append("soak progress: no cycle rows yet")
        return out
    state = ("finished" if log.cycles is not None
             else "failed" if log.fail_lines
             else "stopped" if log.stop_signal else "running")
    stopped = state == "stopped"
    stop_ref = None
    if stopped:
        stop_ref = log.stop_at_dt
        if (stop_ref is None and log.start_at is not None
                and log.stop_elapsed_s is not None):
            stop_ref = log.start_at + timedelta(seconds=log.stop_elapsed_s)
    out.append(f"soak progress: {state}")
    if log.cycles is None and not log.fail_lines:
        if log.stop_signal:
            elapsed = (f" after {format_age(log.stop_elapsed_s)}"
                       if log.stop_elapsed_s is not None else "")
            cycle = (f" at cycle {log.stop_cycle}"
                     if log.stop_cycle is not None else "")
            out.append(f"  stopped: {log.stop_signal}{elapsed}{cycle}")
        if not stopped or stop_ref is not None:
            elapsed = elapsed_line(log, now=stop_ref, stopped=stopped)
            if elapsed:
                out.append(elapsed)
            bar = bar_line(log, target_hours, now=stop_ref)
            if bar:
                out.append(bar)
        if log.age_s is not None:
            age = log.age_s
            out.append(f"  last write: {format_age(age)} ago")
            if is_stalled(log, stale_after_s):
                out.append(
                    f"  stalled: no new output for {format_age(age)} "
                    f"(threshold {format_age(stale_after_s)})"
                )
    out.append(
        f"  cycles: {log.rows} rows, {log.ok_rows} ok, {log.fail_rows} failed "
        f"(last #{log.last_index} {log.last_status})"
    )
    if log.rss_values:
        peak = max(log.rss_values)
        out.append(
            f"  rss: start={log.rss_values[0]:.1f}MB "
            f"current={log.rss_values[-1]:.1f}MB "
            f"min={min(log.rss_values):.1f}MB peak={peak:.1f}MB "
            f"samples={len(log.rss_values)}"
        )
        if log.cycles is None and not log.fail_lines:
            # A run that blows the memory cap at hour 20 is known to fail the
            # 24 h bar, so say it while it is still running instead of waiting
            # for a summary line that will only repeat the peak.
            if peak > max_rss_mb:
                out.append(
                    f"  budget: peak {peak:.1f}MB of {max_rss_mb:.1f}MB "
                    f"exceeds by {peak - max_rss_mb:.1f}MB"
                )
            else:
                out.append(
                    f"  budget: peak {peak:.1f}MB of {max_rss_mb:.1f}MB, "
                    f"{max_rss_mb - peak:.1f}MB headroom"
                )
            # Peak says how big it got, not whether it is still climbing, and
            # the verdict's slope is read over the whole run, not over the
            # window so far (startup settling alone can push an early window
            # past the limit). So show the trend now next to what it projects
            # to at the target if RSS holds; both are estimates, hence no
            # exit code.
            if log.start_at is not None and not stopped:
                trend = rss_trend_mb_per_hour(log, target_hours=target_hours)
                if trend is None:
                    out.append("  trend: n/a (window too short)")
                else:
                    slope, span_h, projected, target_h, samples = trend
                    if target_h - span_h < 1e-9:
                        head = (
                            f"  trend: rss {slope:+.2f}MB/h over {span_h:.1f}h"
                        )
                    else:
                        head = (
                            f"  trend: rss {slope:+.2f}MB/h over {span_h:.1f}h, "
                            f"{projected:+.2f}MB/h projected at {target_h:.1f}h"
                        )
                    if abs(projected) > max_slope_mb_h:
                        out.append(
                            f"{head} exceeds ±{max_slope_mb_h:.2f}MB/h "
                            f"(from {samples} cycle rows)"
                        )
                    else:
                        out.append(
                            f"{head} (limit ±{max_slope_mb_h:.2f}MB/h, "
                            f"from {samples} cycle rows)"
                        )
    if log.welcome_values and log.cycles is None:
        # Same percentile rule the probe uses for its end-of-run summary, over
        # the ok cycles only: failed cycles carry welcome=0ms and would drag
        # the numbers down on a run that is already unhealthy. A finished log
        # already prints the probe's own summary line below.
        times = sorted(log.welcome_values)
        p50 = times[len(times) // 2]
        p95 = times[min(len(times) - 1, int(len(times) * 0.95))]
        out.append(
            f"  welcome latency: p50={p50}ms p95={p95}ms "
            f"ok={len(times)}"
        )
    if log.cycles is not None:
        out.extend(f"  {line}" for line in summary_lines(log))
    for line in log.fail_lines:
        out.append(f"  FAIL: {line}")
    for error in log.errors[-3:]:
        out.append(f"  failure: {error}")
    return out


def report_lines(
    log: SoakLog,
    problems: list[str],
    markdown: bool,
    artifact: Artifact | None = None,
) -> list[str]:
    passed = not problems
    out = [f"soak report: {'PASS' if passed else 'FAIL'}", f"log: {log.path}"]
    host = host_line(log)
    if markdown:
        lines = summary_lines(log) if log.cycles is not None else []
        if host or lines or artifact is not None:
            out.append("")
            if host:
                out.append(host)
            if artifact is not None:
                out.append(artifact_line(artifact))
            out.extend(lines)
        if problems:
            out.append("")
            for problem in problems:
                out.append(f"- {problem}")
        return out

    if host:
        out.append(f"  {host}")
    if artifact is not None:
        out.append(f"  {artifact_line(artifact)}")
    if log.cycles is not None:
        out.extend(f"  {line}" for line in summary_lines(log))
    for problem in problems:
        out.append(f"  problem: {problem}")
    if (passed and log.elapsed_s is not None and log.rss_peak is not None
            and log.rss_slope is not None):
        out.append(
            f"  checks: failed=0, {log.elapsed_s / 3600.0:.2f}h elapsed, "
            f"peak {log.rss_peak:.1f}MB, slope {log.rss_slope:+.2f}MB/h"
        )
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="verdict for a soak_test.py log")
    parser.add_argument("log", help="soak log path")
    parser.add_argument(
        "--min-hours",
        type=float,
        default=24.0,
        help="elapsed time a passing run needs (default 24 h)",
    )
    parser.add_argument(
        "--max-rss-mb",
        type=float,
        default=600.0,
        help="peak host RSS cap (default 600 MB, matching docs/soak.md)",
    )
    parser.add_argument(
        "--max-slope-mb-h",
        type=float,
        default=1.0,
        help="largest allowed |RSS slope| in MB/h (default 1.0)",
    )
    parser.add_argument(
        "--max-p95-ms",
        type=float,
        default=0.0,
        help="optional welcome p95 cap in ms (0 = report only)",
    )
    parser.add_argument(
        "--markdown",
        action="store_true",
        help="print the summary lines and problems as markdown for docs/soak.md",
    )
    parser.add_argument(
        "--progress",
        action="store_true",
        help="print counters, host RSS range and its trend from a log still "
             "being written (no verdict; exit 0 when the log has cycle rows, "
             "3 when it stalled, 5 when it carries a FAIL line without a "
             "summary, 6 when it was stopped from outside, 4 when its peak "
             "RSS already exceeds --max-rss-mb)",
    )
    parser.add_argument(
        "--stale-after",
        type=float,
        default=120.0,
        help="seconds without new log output before --progress calls a "
             "running soak stalled (default 120; 0 disables the check)",
    )
    parser.add_argument(
        "--artifact",
        metavar="PATH",
        help="preserved copy of the core binary the soak ran; its sha256 and "
             "size are printed with the report and must match the log header "
             "digest when the log has one (--progress with no --artifact "
             "uses the single copy next to the log that matches the header)",
    )
    args = parser.parse_args(argv)

    try:
        with open(args.log, "r", encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError as error:
        print(f"soak report: FAIL\nlog: {args.log}\n  problem: cannot read log: {error}")
        return 1

    log = parse_log(text, args.log)
    apply_stop_note(log)
    try:
        log.age_s = max(0.0, time.time() - os.stat(args.log).st_mtime)
    except OSError:
        log.age_s = None
    if log.host_version is None:
        version = host_log_version(args.log)
        if version:
            log.host_version = version
            log.host_version_source = "host-log"
    if log.start_at is None:
        host_start = host_log_start(args.log)
        if host_start is not None:
            log.start_at = host_start
            log.start_iso = host_start.strftime("%Y-%m-%d %H:%M:%S")
            log.start_source = "host-log"
    artifact = None
    artifact_error = None
    artifact_path = args.artifact
    if artifact_path is None and args.progress:
        # A live log is read by hand while the run is still going; the copy
        # the launcher left next to it is the one the header digest names.
        # The verdict below stays explicit: a final PASS/FAIL quotes the
        # --artifact it was given, not one found by name.
        artifact_path = preserved_artifact_path(
            args.log, log.host_core, log.host_sha256
        )
    if artifact_path:
        try:
            artifact = digest_file(artifact_path)
        except OSError as error:
            artifact_error = (
                f"binary artifact cannot be read: {artifact_path}: {error}"
            )
    if args.progress:
        for line in progress_lines(
            log,
            stale_after_s=args.stale_after,
            artifact=artifact,
            max_rss_mb=args.max_rss_mb,
            max_slope_mb_h=args.max_slope_mb_h,
            target_hours=args.min_hours,
        ):
            print(line)
        if artifact_error is not None:
            print(f"  problem: {artifact_error}")
        if not log.rows:
            return 1
        if log.cycles is None and log.fail_lines:
            return 5
        if log.cycles is None and log.stop_signal:
            return 6
        if is_stalled(log, args.stale_after):
            return 3
        if log.cycles is None and log.rss_values and max(log.rss_values) > args.max_rss_mb:
            return 4
        return 0

    problems = verdict(
        log,
        min_hours=args.min_hours,
        max_rss_mb=args.max_rss_mb,
        max_slope_mb_h=args.max_slope_mb_h,
        max_p95_ms=args.max_p95_ms,
    )
    if artifact_error is not None:
        problems.append(artifact_error)
    if artifact is not None:
        problems.extend(artifact_problems(log, artifact))
    for line in report_lines(log, problems, args.markdown, artifact=artifact):
        print(line)
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
