#!/usr/bin/env python3
"""`tools/soak_report.py` must accept only a genuinely clean 24 h soak log.

The report is what turns the raw run into the M4 acceptance answer, so each
rule gets its own fixture: a full pass, one failed cycle, a short run, a peak
over the cap, a leaking slope, a missing slope (window too short), an
unsampled host and a still-running log. A rule that stops firing would let a
bad run be quoted as a pass, which is the one mistake this tool exists to
prevent.
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timedelta

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPT = os.path.join(ROOT, "tools", "soak_report.py")


def cycle(index: int, status: str = "ok") -> str:
    tail = "connect=     1ms welcome=     1ms work=   150ms rss=  89.4MB"
    return f"[{index:>3}] terminal {status:<48} {tail}"


def clean_log(cycles: int = 40, elapsed: float = 86400.4) -> str:
    rows = [cycle(i) for i in range(1, cycles + 1)]
    return "\n".join(rows + [
        "",
        f"cycles={cycles} ok={cycles} failed=0 elapsed={elapsed:.1f}s",
        "welcome latency p50=9ms p95=24ms",
        "host rss start=38.4MB peak=52.1MB end=44.7MB growth=+6.3MB "
        "slope=+0.09MB/h samples=41",
        "",
    ])


def run(log_text: str, *args: str,
        host_log: str | None = None,
        age_s: float | None = None,
        stop_note: str | None = None,
        stop_note_age_s: float | None = None) -> subprocess.CompletedProcess:
    with tempfile.NamedTemporaryFile(
        "w", suffix=".log", delete=False, encoding="utf-8"
    ) as handle:
        handle.write(log_text)
        path = handle.name
    if age_s is not None:
        stamp = time.time() - age_s
        os.utime(path, (stamp, stamp))
    host_path = path + ".host"
    if host_log is not None:
        with open(host_path, "w", encoding="utf-8") as handle:
            handle.write(host_log)
    stop_path = path + ".stopped"
    if stop_note is not None:
        with open(stop_path, "w", encoding="utf-8") as handle:
            handle.write(stop_note)
        if stop_note_age_s is not None:
            stamp = time.time() - stop_note_age_s
            os.utime(stop_path, (stamp, stamp))
    try:
        return subprocess.run(
            [sys.executable, SCRIPT, path, *args],
            capture_output=True,
            text=True,
            timeout=30,
        )
    finally:
        os.unlink(path)
        if host_log is not None:
            os.unlink(host_path)
        if stop_note is not None:
            os.unlink(stop_path)


def check(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> int:
    # 1. A full clean run passes, and the markdown form carries the summary.
    good = run(clean_log())
    check(good.returncode == 0, f"clean 24h log passes: {good.stdout}")
    check("soak report: PASS" in good.stdout, "pass verdict is printed")
    check("cycles=40 ok=40 failed=0 elapsed=86400.4s" in good.stdout,
          "summary line is echoed")
    check("peak 52.1MB" in good.stdout and "slope +0.09MB/h" in good.stdout,
          "RSS line is echoed")
    marked = run(clean_log(), "--markdown")
    check(marked.returncode == 0 and "## " not in marked.stdout, "markdown passes")
    check("cycles=40 ok=40 failed=0 elapsed=86400.4s" in marked.stdout,
          "markdown includes the cycle summary")
    check("welcome latency p50=9ms p95=24ms" in marked.stdout,
          "markdown includes the latency line")
    check("host rss start=38.4MB peak=52.1MB end=44.7MB growth=+6.3MB "
          "slope=+0.09MB/h samples=41" in marked.stdout,
          "markdown includes the RSS line")

    # 2. One failed cycle fails the verdict even with a well-formed summary.
    text = clean_log().replace("cycles=40 ok=40 failed=0", "cycles=40 ok=39 failed=1")
    text = text.replace(cycle(7), cycle(7, "FAIL (terminal_disabled)"))
    bad = run(text)
    check(bad.returncode == 1, "one failed cycle is rejected")
    check("failed=1 cycles did not succeed" in bad.stdout, "names the failure count")
    check("ok=39 does not match cycles=40" in bad.stdout,
          "summary ok/cycles mismatch is named")

    # 3. A run shorter than 24 h is not the M4 acceptance.
    short = run(clean_log(elapsed=6 * 3600.0))
    check(short.returncode == 1, "6h log is rejected")
    check("short of 24h" in short.stdout, "names the elapsed shortfall")

    # 4. --min-hours lets a shorter acceptance be checked (e.g. a 2 h precheck).
    two_h = run(clean_log(elapsed=7200.2), "--min-hours", "2")
    check(two_h.returncode == 0, "--min-hours 2 accepts a 2h run")

    # 5. Peak RSS over the cap fails.
    over = clean_log().replace("peak=52.1MB", "peak=612.0MB")
    bad = run(over)
    check(bad.returncode == 1, "peak over 600MB is rejected")
    check("peak RSS 612.0MB exceeds 600.0MB" in bad.stdout, "names the peak")

    # 6. A rising slope fails; a falling one is also outside ±1 MB/h only when large.
    leak = clean_log().replace("slope=+0.09MB/h", "slope=+1.60MB/h")
    bad = run(leak)
    check(bad.returncode == 1, "slope above 1MB/h is rejected")
    check("RSS slope +1.60MB/h exceeds" in bad.stdout, "names the slope")
    falling = clean_log().replace("slope=+0.09MB/h", "slope=-1.50MB/h")
    check(run(falling).returncode == 1, "a large negative slope is rejected too")

    # 7. `slope=n/a (window too short)` cannot rule out a leak.
    na = clean_log().replace(
        "slope=+0.09MB/h samples=41", "slope=n/a (window too short) samples=41"
    )
    bad = run(na)
    check(bad.returncode == 1, "n/a slope is rejected")
    check("RSS slope is n/a" in bad.stdout, "explains why n/a fails")

    # 8. A host whose RSS could never be read has no memory evidence.
    unsampled = "\n".join(line for line in clean_log().splitlines()
                          if not line.startswith("host rss ")) + "\n"
    unsampled += "rss: host pid 999999 has no readable VmRSS\n"
    bad = run(unsampled)
    check(bad.returncode == 1, "missing RSS sampling is rejected")
    check("host RSS was not sampled" in bad.stdout, "names the RSS gap")

    # 9. A still-running soak has cycle rows but no summary yet.
    running = "\n".join(cycle(i) for i in range(1, 24)) + "\n"
    bad = run(running)
    check(bad.returncode == 1, "in-progress log is not a pass")
    check("run has not finished" in bad.stdout, "says the run is still going")
    check("last #23 ok" in bad.stdout, "reports the last cycle seen")

    # 10. An explicit FAIL line from the probe (host disappeared) fails even
    #     when the counters happen to match.
    lost = clean_log().replace(
        "cycles=40 ok=40 failed=0 elapsed=86400.4s",
        "cycles=40 ok=40 failed=0 elapsed=86400.4s\n"
        "FAIL: host pid 1234 disappeared at cycle 41; stopping",
    )
    bad = run(lost)
    check(bad.returncode == 1, "explicit FAIL line is rejected")
    check("host pid 1234 disappeared" in bad.stdout, "echoes the FAIL line")

    # 11. A summary that claims cycles the rows do not show is inconsistent.
    truncated = "\n".join(cycle(i) for i in range(1, 31)) + "\n" + "\n".join(
        clean_log().splitlines()[40:]
    )
    bad = run(truncated)
    check(bad.returncode == 1, "row/summary mismatch is rejected")
    check("summary says cycles=40 but the log has 30 cycle lines" in bad.stdout,
          "names the row mismatch")

    # 12. A missing file reports cleanly instead of raising.
    missing = subprocess.run(
        [sys.executable, SCRIPT, "/nonexistent/molink-soak.log"],
        capture_output=True, text=True, timeout=30,
    )
    check(missing.returncode == 1 and "cannot read log" in missing.stdout,
          "missing log reports a readable failure")

    # 13. --progress reads a running log without giving a verdict: counters and
    #     the host RSS range seen so far, exit 0 because rows are present.
    live = [cycle(i).replace("rss=  89.4MB", f"rss=  {60.0 + i * 0.5:4.1f}MB")
            for i in range(1, 6)]
    live.append(cycle(6, "FAIL (terminal_disabled)")
                .replace("rss=  89.4MB", "rss=  63.0MB"))
    running_log = "\n".join(live) + "\n"
    progress = run(running_log, "--progress")
    check(progress.returncode == 0, f"progress on running log exits 0: {progress.stdout}")
    check("soak progress: running" in progress.stdout, "progress names the state")
    check("6 rows, 5 ok, 1 failed (last #6 FAIL)" in progress.stdout,
          "progress counts rows and failures")
    check("start=60.5MB current=63.0MB min=60.5MB peak=63.0MB samples=6"
          in progress.stdout, "progress reports the RSS range")
    check("failure: cycle 6: terminal_disabled" in progress.stdout,
          "progress names the last failure")
    check("soak report:" not in progress.stdout,
          "progress does not print a verdict")

    # 14. Progress on a finished log says finished and includes the summary;
    #     an explicit FAIL line is carried along.
    finished = run(clean_log(), "--progress")
    check(finished.returncode == 0 and "soak progress: finished" in finished.stdout,
          "progress on a finished log says finished")
    check("cycles=40 ok=40 failed=0 elapsed=86400.4s" in finished.stdout,
          "progress on a finished log includes the summary")
    lost_text = clean_log() + "FAIL: host pid 9 disappeared at cycle 41; stopping\n"
    lost = run(lost_text, "--progress")
    check(lost.returncode == 0 and "FAIL: host pid 9 disappeared" in lost.stdout,
          "progress echoes a FAIL line from the log")

    # 15. Progress on a log with no cycle rows exits 1 and says so.
    empty = run("\n", "--progress")
    check(empty.returncode == 1 and "no cycle rows yet" in empty.stdout,
          "progress on an empty log exits 1")

    # 16. The launcher's host header travels through the report so a verdict
    #     names the build it is about; a log without the header (older runs)
    #     gets no invented version.
    header = ("host: version=0.12.999 platform=linux "
              "core=/home/zwy/dev/molink/build/molink-core\n")
    with_header = header + clean_log()
    ok = run(with_header)
    check(ok.returncode == 0, f"log with host header still passes: {ok.stdout}")
    check("host: version=0.12.999 platform=linux "
          "core=/home/zwy/dev/molink/build/molink-core" in ok.stdout,
          "plain report echoes the host header")
    marked_host = run(with_header, "--markdown")
    check(marked_host.returncode == 0
          and "host: version=0.12.999 platform=linux" in marked_host.stdout,
          "markdown report carries the host header")
    check("host: version=" not in marked.stdout,
          "a log without the header does not invent a host version")
    live_host = header + "".join(cycle(i) + "\n" for i in range(1, 4))
    progress_host = run(live_host, "--progress")
    check(progress_host.returncode == 0
          and "host: version=0.12.999" in progress_host.stdout,
          "progress echoes the host header")

    # 17. A header with the launcher's binary digest keeps it through every
    #     form of the report; a header without one (older runs) stays readable.
    digest = "0123456789abcdef" * 4
    header_sha = (header.rstrip("\n") + f" sha256={digest}\n")
    with_sha = header_sha + clean_log()
    sha_ok = run(with_sha)
    check(sha_ok.returncode == 0 and f"sha256={digest}" in sha_ok.stdout,
          f"plain report echoes the binary digest: {sha_ok.stdout}")
    sha_md = run(with_sha, "--markdown")
    check(sha_md.returncode == 0 and f"sha256={digest}" in sha_md.stdout,
          "markdown report carries the binary digest")
    sha_live = run(header_sha + "".join(cycle(i) + "\n" for i in range(1, 4)),
                   "--progress")
    check(sha_live.returncode == 0 and f"sha256={digest}" in sha_live.stdout,
          "progress echoes the binary digest")
    legacy = run(with_header)
    check(legacy.returncode == 0 and "sha256=" not in legacy.stdout,
          "a header without a digest invents none")

    # 18. A log started before the launcher header existed still names its
    #     build through the host's own startup line in the sibling `.host`
    #     capture; a launcher header wins over it and neither invents one.
    host_capture = (
        "molink display: Wayland session uses xdg-desktop-portal\n"
        "moLink Core 0.12.404 listening on [::]:28518\n"
    )
    fallback = run(clean_log(), host_log=host_capture)
    check(fallback.returncode == 0, f"fallback version still passes: {fallback.stdout}")
    check("host: version=0.12.404 (read from " in fallback.stdout
          and ".log.host)" in fallback.stdout,
          "host version is read from the sibling .host capture")
    fallback_md = run(clean_log(), "--markdown", host_log=host_capture)
    check(fallback_md.returncode == 0
          and "host: version=0.12.404 (read from " in fallback_md.stdout,
          "markdown carries the fallback host version")
    fallback_live = run("".join(cycle(i) + "\n" for i in range(1, 4)),
                        "--progress", host_log=host_capture)
    check(fallback_live.returncode == 0
          and "host: version=0.12.404 (read from " in fallback_live.stdout,
          "progress carries the fallback host version")
    headed = run(header + clean_log(), host_log="moLink Core 0.12.111 listening on [::]:1\n")
    check(headed.returncode == 0 and "version=0.12.999 platform=linux" in headed.stdout
          and "read from" not in headed.stdout,
          "the launcher header wins over the sibling .host capture")
    silent_host = run(clean_log(), host_log="no startup line here\n")
    check(silent_host.returncode == 0 and "host: version=" not in silent_host.stdout,
          "a .host capture without a startup line invents no version")
    no_host = run(clean_log())
    check(no_host.returncode == 0 and "host: version=" not in no_host.stdout,
          "a log with neither header nor .host capture stays unattributed")

    # 19. --progress says how far into the run an in-flight log is: the
    #     probe's `soak start` line carries the wall-clock start the cycle rows
    #     lack. Without it (older logs) no elapsed line is invented.
    started = (datetime.now().astimezone() - timedelta(hours=6)).replace(microsecond=0)
    marker = (f"soak start at={started.isoformat()} duration=86400.0s "
              f"cycles=1000000 pause=0.5s intent=terminal\n")
    live_rows = "".join(cycle(i) + "\n" for i in range(1, 4))
    timed = run(header_sha + marker + live_rows, "--progress")
    check(timed.returncode == 0, f"progress with start line exits 0: {timed.stdout}")
    check("elapsed: 6.0h of 24.0h (25%)" in timed.stdout,
          f"progress shows elapsed share of the target: {timed.stdout}")
    eta = (started + timedelta(seconds=86400)).strftime("%Y-%m-%d %H:%M")
    check(f"eta {eta}" in timed.stdout,
          f"progress shows the wall-clock finish: {timed.stdout}")
    check("soak report:" not in timed.stdout,
          "elapsed line does not turn progress into a verdict")
    short = run(marker.replace("duration=86400.0s", "duration=0.0s") + live_rows,
                "--progress")
    check(short.returncode == 0 and "h since " in short.stdout
          and "eta " not in short.stdout,
          f"a cycles-bounded run shows only time since start: {short.stdout}")
    old_rows = run(live_rows, "--progress")
    check("elapsed:" not in old_rows.stdout,
          "a log without a start line invents no elapsed time")
    finished = run(marker + clean_log(), "--progress")
    check(finished.returncode == 0 and "elapsed:" not in finished.stdout,
          f"a finished log reports its summary, not an eta: {finished.stdout}")
    plain = run(marker + clean_log())
    check(plain.returncode == 0 and "elapsed: 6" not in plain.stdout,
          "the start line does not alter the verdict")

    # 20. A running log that stopped growing is called out by --progress and
    #     exits 3, while a fresh one stays at 0; a finished log is never
    #     called stalled and 0 disables the check.
    fresh = run(live_rows, "--progress")
    check(fresh.returncode == 0 and "last write:" in fresh.stdout
          and "stalled:" not in fresh.stdout,
          f"a fresh running log shows its last write without a stall: {fresh.stdout}")
    old = run(live_rows, "--progress", age_s=300)
    check(old.returncode == 3, f"a stale running log exits 3: {old.stdout}")
    check("stalled: no new output for 5.0m (threshold 2.0m)" in old.stdout,
          f"stale log names the age and threshold: {old.stdout}")
    check("soak progress: running" in old.stdout and "soak report:" not in old.stdout,
          "a stalled log is still progress, not a verdict")
    within = run(live_rows, "--progress", "--stale-after", "600", age_s=300)
    check(within.returncode == 0 and "stalled:" not in within.stdout,
          f"--stale-after moves the threshold: {within.stdout}")
    off = run(live_rows, "--progress", "--stale-after", "0", age_s=300)
    check(off.returncode == 0 and "stalled:" not in off.stdout,
          "0 disables the stall check")
    done = run(clean_log(), "--progress", age_s=300)
    check(done.returncode == 0 and "stalled:" not in done.stdout
          and "last write:" not in done.stdout,
          f"a finished log is not stalled: {done.stdout}")

    # 21. A log started before the probe's `soak start` line (older build) gets
    #     its elapsed time from the timestamped startup lines of the sibling
    #     `.host` capture; the probe line wins when both exist, and a capture
    #     with no timestamp invents nothing.
    began = (datetime.now() - timedelta(hours=5)).replace(microsecond=0)
    stamped_host = (
        "molink display: Wayland session uses xdg-desktop-portal\n"
        "moLink Core 0.12.404 listening on [::]:28518\n"
        f"{began.strftime('%Y-%m-%d %H:%M:%S')}.273 [WARN ] first line\n"
        f"{began.strftime('%Y-%m-%d %H:%M:%S')}.500 [INFO ] second line\n"
    )
    legacy_live = run(live_rows, "--progress", host_log=stamped_host)
    check(legacy_live.returncode == 0,
          f"legacy in-flight log with .host timing exits 0: {legacy_live.stdout}")
    check("elapsed: 5.0h since " in legacy_live.stdout
          and " (from host log)" in legacy_live.stdout,
          f"elapsed comes from the .host capture: {legacy_live.stdout}")
    check("eta " not in legacy_live.stdout,
          "host-log timing does not invent a duration")
    probe_wins = run(marker + live_rows, "--progress", host_log=stamped_host)
    check("elapsed: 6.0h of 24.0h" in probe_wins.stdout
          and "from host log" not in probe_wins.stdout,
          f"the probe's start line wins over the .host capture: {probe_wins.stdout}")
    unstamped = run(live_rows, "--progress", host_log=host_capture)
    check("elapsed:" not in unstamped.stdout,
          f"a .host capture without timestamps invents no elapsed time: {unstamped.stdout}")
    with_finish = run(clean_log(), "--progress", host_log=stamped_host)
    check("elapsed:" not in with_finish.stdout
          and "soak progress: finished" in with_finish.stdout,
          "host-log timing does not add an elapsed line to a finished log")

    # 22. --progress reports the welcome latency spread of the ok cycles so an
    #     in-flight run can be read before its summary exists: p50/p95 use the
    #     probe's percentile rule, failed cycles with welcome=0ms are left out,
    #     and rows without a welcome field add no invented numbers.
    lat_rows = "".join([
        f"[{1:>3}] terminal {'ok':<48} connect=     1ms welcome=     5ms work=   150ms rss=  80.0MB\n",
        f"[{2:>3}] terminal {'ok':<48} connect=     1ms welcome=    20ms work=   150ms rss=  80.5MB\n",
        f"[{3:>3}] terminal {'FAIL (boom)':<48} connect=     0ms welcome=     0ms work=     0ms rss=  81.0MB\n",
        f"[{4:>3}] terminal {'ok':<48} connect=     1ms welcome=    10ms work=   150ms rss=  81.5MB\n",
        f"[{5:>3}] terminal {'ok':<48} connect=     1ms welcome=   200ms work=   150ms rss=  82.0MB\n",
    ])
    lat = run(lat_rows, "--progress")
    check(lat.returncode == 0, f"progress with latency rows exits 0: {lat.stdout}")
    check("welcome latency: p50=20ms p95=200ms ok=4" in lat.stdout,
          f"progress shows live welcome latency over ok rows: {lat.stdout}")
    no_welcome = run(
        f"[{1:>3}] terminal {'ok':<48} connect=     1ms work=   150ms rss=  80.0MB\n",
        "--progress",
    )
    check(no_welcome.returncode == 0
          and "welcome latency:" not in no_welcome.stdout,
          f"rows without welcome values add no latency line: {no_welcome.stdout}")
    lat_done = run(lat_rows + "cycles=4 ok=4 failed=1 elapsed=86400.0s\n"
                   + "welcome latency p50=7ms p95=60ms\n"
                   + "host rss start=80.0MB peak=82.0MB end=82.0MB growth=+2.0MB "
                     "slope=+0.00MB/h samples=5\n", "--progress")
    check(lat_done.returncode == 0
          and lat_done.stdout.count("welcome latency") == 1
          and "p50=7ms p95=60ms" in lat_done.stdout,
          f"a finished log keeps its probe summary only: {lat_done.stdout}")

    # 23. --artifact hashes a preserved copy of the core binary so a log
    #     started before the launcher recorded a digest still names the bytes
    #     it ran; with a header digest the two must agree, and an unreadable
    #     path fails the report instead of being ignored.
    payload = b"molink-core-bytes-" * 1024
    with tempfile.NamedTemporaryFile("wb", suffix=".bin", delete=False) as handle:
        handle.write(payload)
        artifact_path = handle.name
    artifact_sha = hashlib.sha256(payload).hexdigest()
    artifact_size = len(payload)
    expected_line = f"binary: sha256={artifact_sha} size={artifact_size} ({artifact_path})"
    try:
        plain_art = run(clean_log(), "--artifact", artifact_path)
        check(plain_art.returncode == 0, f"artifact report passes: {plain_art.stdout}")
        check(expected_line in plain_art.stdout,
              f"plain report names the preserved binary: {plain_art.stdout}")
        md_art = run(clean_log(), "--markdown", "--artifact", artifact_path)
        check(md_art.returncode == 0 and expected_line in md_art.stdout,
              f"markdown report names the preserved binary: {md_art.stdout}")
        agree_header = (
            f"host: version=0.12.999 platform=linux core=/x sha256={artifact_sha}\n"
        )
        agree = run(agree_header + clean_log(), "--artifact", artifact_path)
        check(agree.returncode == 0, f"matching header digest passes: {agree.stdout}")
        check(f"binary: sha256={artifact_sha} size={artifact_size}" in agree.stdout
              and "does not match" not in agree.stdout,
              "artifact digest and header digest agree")
        wrong_header = (
            f"host: version=0.12.999 platform=linux core=/x sha256={'f' * 64}\n"
        )
        disagree = run(wrong_header + clean_log(), "--artifact", artifact_path)
        check(disagree.returncode == 1
              and "does not match the log header" in disagree.stdout,
              f"mismatched artifact fails the verdict: {disagree.stdout}")
        missing_art = run(clean_log(), "--artifact", "/nonexistent/molink-core-copy")
        check(missing_art.returncode == 1
              and "binary artifact cannot be read" in missing_art.stdout,
              f"unreadable artifact fails the report: {missing_art.stdout}")
        art_live = run(live_rows, "--progress", "--artifact", artifact_path)
        check(art_live.returncode == 0 and expected_line in art_live.stdout
              and "soak report:" not in art_live.stdout,
              f"progress names the preserved binary: {art_live.stdout}")
        art_live_missing = run(live_rows, "--progress", "--artifact", "/nonexistent/x")
        check(art_live_missing.returncode == 0
              and "binary artifact cannot be read" in art_live_missing.stdout,
              f"progress reports an unreadable artifact without a verdict: "
              f"{art_live_missing.stdout}")
        art_live_disagree = run(wrong_header + live_rows, "--progress",
                                "--artifact", artifact_path)
        check(art_live_disagree.returncode == 0
              and "binary artifact sha256=" in art_live_disagree.stdout
              and "does not match the log header" in art_live_disagree.stdout
              and "soak report:" not in art_live_disagree.stdout,
              f"progress reports a mismatched artifact without a verdict: "
              f"{art_live_disagree.stdout}")
    finally:
        os.unlink(artifact_path)

    # 23b. --progress finds the launcher's preserved copy next to the log by
    #      the header digest, so a live run shows its binary without
    #      --artifact. The verdict still needs it explicitly, and a tampered
    #      or ambiguous copy is reported rather than silently trusted.
    with tempfile.TemporaryDirectory() as soak_dir:
        live_path = os.path.join(soak_dir, "soak-2026-12-17.log")
        live_digest = hashlib.sha256(payload).hexdigest()
        live_header = header.rstrip("\n") + f" sha256={live_digest}\n"
        with open(live_path, "w", encoding="utf-8") as handle:
            handle.write(live_header + live_rows)
        copy_path = os.path.join(
            soak_dir, f"molink-core-0.12.999-{live_digest[:8]}"
        )
        with open(copy_path, "wb") as handle:
            handle.write(payload)
        expected_auto = (
            f"binary: sha256={live_digest} "
            f"size={len(payload)} ({copy_path})"
        )
        auto = subprocess.run(
            [sys.executable, SCRIPT, live_path, "--progress"],
            capture_output=True, text=True, timeout=30,
        )
        check(auto.returncode == 0 and expected_auto in auto.stdout
              and "does not match" not in auto.stdout
              and "soak report:" not in auto.stdout,
              f"progress picks up the preserved copy by digest: {auto.stdout}")
        auto_verdict = subprocess.run(
            [sys.executable, SCRIPT, live_path],
            capture_output=True, text=True, timeout=30,
        )
        check(auto_verdict.returncode == 1
              and "binary:" not in auto_verdict.stdout,
              f"the verdict does not auto-discover a binary: "
              f"{auto_verdict.stdout}")
        with open(copy_path, "wb") as handle:
            handle.write(b"other bytes")
        tampered = subprocess.run(
            [sys.executable, SCRIPT, live_path, "--progress"],
            capture_output=True, text=True, timeout=30,
        )
        check(tampered.returncode == 0
              and "binary: sha256=" in tampered.stdout
              and "does not match the log header" in tampered.stdout
              and "soak report:" not in tampered.stdout,
              f"a tampered copy is flagged during progress: {tampered.stdout}")
        os.unlink(copy_path)
        absent = subprocess.run(
            [sys.executable, SCRIPT, live_path, "--progress"],
            capture_output=True, text=True, timeout=30,
        )
        check(absent.returncode == 0 and "binary:" not in absent.stdout,
              f"no preserved copy adds no binary line: {absent.stdout}")
        for version in ("0.12.998", "0.12.999"):
            with open(os.path.join(soak_dir, f"molink-core-{version}-{live_digest[:8]}"),
                      "wb") as handle:
                handle.write(payload)
        ambiguous = subprocess.run(
            [sys.executable, SCRIPT, live_path, "--progress"],
            capture_output=True, text=True, timeout=30,
        )
        check(ambiguous.returncode == 0 and "binary:" not in ambiguous.stdout,
              f"two candidate copies are not guessed between: "
              f"{ambiguous.stdout}")

    # 24. --progress compares the peak RSS seen so far against the same cap the
    #     verdict uses: a live run that already blew it is visible at hour N
    #     instead of only in a summary that arrives at hour 24, and it exits 4
    #     (3 still wins, a stalled log is the more urgent reading).
    live_budget = run(live_rows, "--progress")
    check(live_budget.returncode == 0, f"live run under the cap exits 0: {live_budget.stdout}")
    check("budget: peak 89.4MB of 600.0MB, 510.6MB headroom" in live_budget.stdout,
          f"progress shows the remaining memory budget: {live_budget.stdout}")
    over_rows = "".join(
        f"[{i:>3}] terminal {'ok':<48} connect=     1ms welcome=     1ms "
        f"work=   150ms rss= {rss}MB\n"
        for i, rss in ((1, "  89.4"), (2, " 720.0"), (3, " 700.0"))
    )
    live_over = run(over_rows, "--progress")
    check(live_over.returncode == 4,
          f"a live run over the cap exits 4: {live_over.stdout}")
    check("budget: peak 720.0MB of 600.0MB exceeds by 120.0MB" in live_over.stdout,
          f"progress names the overrun: {live_over.stdout}")
    check("soak report:" not in live_over.stdout,
          "an over-budget live run is still progress, not a verdict")
    tight = run(live_rows, "--progress", "--max-rss-mb", "50")
    check(tight.returncode == 4 and "of 50.0MB exceeds by 39.4MB" in tight.stdout,
          f"--max-rss-mb moves the live cap: {tight.stdout}")
    stalled_over = run(over_rows, "--progress", age_s=300)
    check(stalled_over.returncode == 3,
          f"a stalled log keeps exit 3 even when over the cap: {stalled_over.stdout}")
    done_over = run(clean_log().replace("peak=52.1MB", "peak=612.0MB"),
                    "--progress", "--max-rss-mb", "600")
    check(done_over.returncode == 0
          and "budget:" not in done_over.stdout,
          f"a finished log stays with its summary: {done_over.stdout}")

    # 25. --progress projects the RSS trend an in-flight run is on: the verdict
    #     reads the slope of the whole run, so the window so far is shown
    #     together with what it would be at the target if RSS held at its
    #     latest value (early settling can push a partial window past the limit
    #     while the full run stays inside). Both are estimates and a reading
    #     only -- the exit code stays with stalled/budget, nothing is printed
    #     without a start, and the probe's 300 s / 30 sample floor applies.
    def rss_rows(count: int, first: float, step: float) -> str:
        return "".join(
            cycle(i).replace("rss=  89.4MB",
                             f"rss={first + step * (i - 1):6.1f}MB") + "\n"
            for i in range(1, count + 1)
        )

    ramp = run(marker + rss_rows(40, 60.0, 0.1), "--progress")
    check(ramp.returncode == 0, f"ramp log exits 0: {ramp.stdout}")
    check("trend: rss +0.65MB/h over 6.0h, +0.10MB/h projected at 24.0h "
          "(limit ±1.00MB/h, from 40 cycle rows)" in ramp.stdout,
          f"progress shows the trend and its projection: {ramp.stdout}")
    steep = run(marker + rss_rows(40, 60.0, 1.0), "--progress")
    check(steep.returncode == 0
          and "trend: rss +6.50MB/h over 6.0h, +1.02MB/h projected at 24.0h "
              "exceeds ±1.00MB/h (from 40 cycle rows)" in steep.stdout,
          f"a projected leak is named as over the limit: {steep.stdout}")
    check("soak report:" not in steep.stdout,
          "a projected leak is still progress, not a verdict")
    settled = run(marker + rss_rows(200, 60.0, 0.05), "--progress")
    check(settled.returncode == 0
          and "trend: rss +1.66MB/h over 6.0h, +0.26MB/h projected at 24.0h "
              "(limit ±1.00MB/h, from 200 cycle rows)" in settled.stdout
          and "exceeds" not in settled.stdout,
          f"an early rise that settles is not called a leak: {settled.stdout}")
    tight_slope = run(marker + rss_rows(40, 60.0, 0.1), "--progress",
                      "--max-slope-mb-h", "0.05")
    check(tight_slope.returncode == 0
          and "exceeds ±0.05MB/h" in tight_slope.stdout,
          f"--max-slope-mb-h moves the trend limit: {tight_slope.stdout}")
    short_live = run(marker + rss_rows(3, 60.0, 0.1), "--progress")
    check(short_live.returncode == 0
          and "trend: n/a (window too short)" in short_live.stdout,
          f"a small window reports no trend: {short_live.stdout}")
    no_start = run(rss_rows(40, 60.0, 0.1), "--progress")
    check(no_start.returncode == 0 and "trend:" not in no_start.stdout,
          f"no start line means no trend: {no_start.stdout}")
    old_started = started.strftime("%Y-%m-%d %H:%M:%S")
    host_trend = run(
        rss_rows(40, 60.0, 0.1), "--progress",
        host_log=f"{old_started}.000 [info] moLink Core 0.12.404 listening on [::]:1\n",
    )
    check(host_trend.returncode == 0
          and "from host log" in host_trend.stdout
          and "projected at 24.0h" in host_trend.stdout,
          f"a start from the .host capture still projects the trend: "
          f"{host_trend.stdout}")
    done_trend = run(marker + clean_log(), "--progress")
    check(done_trend.returncode == 0 and "trend:" not in done_trend.stdout,
          f"a finished log keeps its summary slope only: {done_trend.stdout}")

    # 26. A running log with no duration of its own still says how far it is
    #     toward the verdict's time bar (--min-hours): legacy logs whose start
    #     came from the .host capture and cycles-bounded runs get a `bar:` line
    #     with the share, the time left and the wall clock the bar is reached
    #     at, labelled as the bar, never as the probe's own end. Runs that
    #     recorded a positive --duration keep their elapsed target/eta, and a
    #     finished log, an unknown start or --min-hours 0 prints no bar. It is
    #     a reading only: the exit code stays with stalled/budget.
    bar_legacy = run(live_rows, "--progress", host_log=stamped_host)
    check(bar_legacy.returncode == 0
          and "bar: 5.0h of 24.0h (21%), 19.0h to go" in bar_legacy.stdout,
          f"a legacy log shows progress toward the bar: {bar_legacy.stdout}")
    reached = (began + timedelta(hours=24)).strftime("%Y-%m-%d %H:%M")
    check(f"(bar reached at {reached})" in bar_legacy.stdout,
          f"the bar line names when the bar is reached: {bar_legacy.stdout}")
    check("eta " not in bar_legacy.stdout,
          "the bar line is not presented as the probe's own eta")
    bar_cycles = run(marker.replace("duration=86400.0s", "duration=0.0s") + live_rows,
                     "--progress")
    check(bar_cycles.returncode == 0
          and "bar: 6.0h of 24.0h (25%), 18.0h to go" in bar_cycles.stdout,
          f"a cycles-bounded run shows progress toward the bar: {bar_cycles.stdout}")
    bar_timed = run(marker + live_rows, "--progress")
    check("bar:" not in bar_timed.stdout
          and "elapsed: 6.0h of 24.0h (25%), eta " in bar_timed.stdout,
          f"a run with its own duration keeps its elapsed target/eta: "
          f"{bar_timed.stdout}")
    bar_wide = run(live_rows, "--progress", "--min-hours", "40",
                   host_log=stamped_host)
    check(bar_wide.returncode == 0
          and "bar: 5.0h of 40.0h (13%)" in bar_wide.stdout,
          f"--min-hours moves the bar: {bar_wide.stdout}")
    old_began = (datetime.now() - timedelta(hours=30)).replace(microsecond=0)
    past_host = (
        f"moLink Core 0.12.404 listening on [::]:28518\n"
        f"{old_began.strftime('%Y-%m-%d %H:%M:%S')}.100 [INFO ] start\n"
    )
    bar_past = run(live_rows, "--progress", host_log=past_host)
    check(bar_past.returncode == 0
          and "bar: 30.0h of 24.0h (125%), past by 6.0h" in bar_past.stdout
          and "to go" not in bar_past.stdout,
          f"a run past the bar says by how much: {bar_past.stdout}")
    check("bar:" not in old_rows.stdout
          and "bar:" not in no_start.stdout,
          "an unknown start prints no bar line")
    bar_done = run(marker.replace("duration=86400.0s", "duration=0.0s") + clean_log(),
                   "--progress")
    check("bar:" not in bar_done.stdout,
          f"a finished log prints no bar line: {bar_done.stdout}")
    bar_zero = run(live_rows, "--progress", "--min-hours", "0",
                   host_log=stamped_host)
    check(bar_zero.returncode == 0 and "bar:" not in bar_zero.stdout,
          f"--min-hours 0 disables the bar line: {bar_zero.stdout}")
    bar_over = run(
        rss_rows(3, 60.0, 0.1).replace("rss=  60.0MB", "rss= 720.0MB") + "",
        "--progress", host_log=stamped_host,
    )
    check(bar_over.returncode == 4 and "bar: 5.0h of 24.0h" in bar_over.stdout,
          f"the bar line does not change the exit code: {bar_over.stdout}")

    # A run ended from outside has no summary, and the probe log alone cannot
    # tell it from one still in flight. `<log>.stopped` names the signal, how
    # long it ran and the last cycle reached; both the verdict and --progress
    # say so instead of only "run has not finished" / "running".
    stopped_rows = "\n".join(cycle(i) for i in range(1, 24)) + "\n"
    stopped_note = ("signal=SIGTERM signum=15 elapsed=46819.0s "
                    "last_cycle=23 at=2026-12-17T06:43:45+00:00\n")
    stopped = run(stopped_rows, stop_note=stopped_note)
    check(stopped.returncode == 1,
          f"a stopped log is not a pass: {stopped.stdout}")
    check("run was stopped by SIGTERM after 13.0h at cycle 23, not finished"
          in stopped.stdout,
          f"the verdict names the signal and last cycle: {stopped.stdout}")
    check("run has not finished" in stopped.stdout,
          f"the unfinished log is still called unfinished: {stopped.stdout}")
    stopped_md = run(stopped_rows, "--markdown", stop_note=stopped_note)
    check(stopped_md.returncode == 1
          and "- run was stopped by SIGTERM after 13.0h at cycle 23, not finished"
          in stopped_md.stdout,
          f"markdown carries the stop reason: {stopped_md.stdout}")
    stopped_progress = run(stopped_rows, "--progress", stop_note=stopped_note)
    check("soak progress: stopped" in stopped_progress.stdout,
          f"progress says stopped, not running: {stopped_progress.stdout}")
    check("  stopped: SIGTERM after 13.0h at cycle 23" in stopped_progress.stdout,
          f"progress echoes signal and cycle: {stopped_progress.stdout}")
    # A stopped run is over, not merely quiet: an old mtime must not turn it
    # into "stalled" (exit 3), and elapsed must freeze at the stop note's
    # wall clock instead of growing while the run sits there.
    stopped_started = (
        "soak start at=2026-12-17T00:00:00+08:00 duration=86400.0s "
        "cycles=1000000 pause=0.5s intent=terminal\n"
        + stopped_rows
    )
    stopped_at = ("signal=SIGTERM signum=15 elapsed=46819.0s "
                  "last_cycle=23 at=2026-12-17T13:00:25+08:00\n")
    old_stopped = run(stopped_started, "--progress", stop_note=stopped_at,
                      age_s=300)
    check(old_stopped.returncode == 6,
          f"progress on an old stopped log exits 6: {old_stopped.stdout}")
    check("stalled:" not in old_stopped.stdout,
          f"a stopped log is not called stalled: {old_stopped.stdout}")
    check("  elapsed: 13.0h of 24.0h (54%), stopped before the end"
          in old_stopped.stdout,
          f"elapsed freezes at the stop note time: {old_stopped.stdout}")
    check("eta " not in old_stopped.stdout,
          f"a stopped log has no eta: {old_stopped.stdout}")
    check("  trend:" not in old_stopped.stdout,
          f"a stopped log projects no trend: {old_stopped.stdout}")
    no_note = run(stopped_rows, "--progress")
    check("soak progress: running" in no_note.stdout
          and "stopped:" not in no_note.stdout,
          f"without the note the log is still running: {no_note.stdout}")
    bad_note = run(stopped_rows, stop_note="garbage\n")
    check(bad_note.returncode == 1
          and "run was stopped" not in bad_note.stdout,
          f"an unreadable stop note is ignored: {bad_note.stdout}")
    # A finished run that was also signalled keeps its verdict: the note only
    # explains a missing summary, it does not veto a complete run.
    done_with_note = run(clean_log(), stop_note=stopped_note)
    check(done_with_note.returncode == 0
          and "soak report: PASS" in done_with_note.stdout,
          f"a complete run passes even with a stale note: {done_with_note.stdout}")

    # A stop note from an earlier run that sits at the same path is older than
    # the log now written there (hand-started runs have no launcher to clear
    # it). Ignore it rather than calling the fresh run stopped and frozen.
    stale_note_progress = run(stopped_started, "--progress",
                              stop_note=stopped_at, stop_note_age_s=3600)
    check(stale_note_progress.returncode == 0
          and "soak progress: running" in stale_note_progress.stdout
          and "stopped:" not in stale_note_progress.stdout,
          f"an older stop note does not mark a fresh log stopped: "
          f"{stale_note_progress.stdout}")
    check("stopped before the end" not in stale_note_progress.stdout
          and "  elapsed: " in stale_note_progress.stdout,
          f"fresh log keeps its own clock: {stale_note_progress.stdout}")
    stale_note_verdict = run(stopped_rows, stop_note=stopped_note,
                             stop_note_age_s=3600)
    check(stale_note_verdict.returncode == 1
          and "run was stopped by" not in stale_note_verdict.stdout
          and "run has not finished" in stale_note_verdict.stdout,
          f"an older stop note does not shape the verdict: "
          f"{stale_note_verdict.stdout}")

    # The note names the cycle the probe had reached, so it carries the run's
    # identity in its content: a note that names a different cycle was filed
    # for another run at this path. Even when the note is the newer file (a
    # copied log keeps its older timestamp), the mismatch must win, or the
    # log is frozen at a cycle it never reached.
    wrong_cycle_note = (stopped_note.replace("last_cycle=23", "last_cycle=17"))
    wrong_cycle_progress = run(stopped_rows, "--progress",
                               stop_note=wrong_cycle_note)
    check(wrong_cycle_progress.returncode == 0
          and "soak progress: running" in wrong_cycle_progress.stdout
          and "stopped:" not in wrong_cycle_progress.stdout,
          f"a note for another cycle does not stop this log: "
          f"{wrong_cycle_progress.stdout}")
    check("stopped before the end" not in wrong_cycle_progress.stdout,
          f"clock is not frozen by a foreign note: "
          f"{wrong_cycle_progress.stdout}")
    wrong_cycle_verdict = run(stopped_rows, stop_note=wrong_cycle_note)
    check(wrong_cycle_verdict.returncode == 1
          and "run was stopped by" not in wrong_cycle_verdict.stdout
          and "run has not finished" in wrong_cycle_verdict.stdout,
          f"a note for another cycle does not shape the verdict: "
          f"{wrong_cycle_verdict.stdout}")
    no_cycle_note = stopped_note.replace("last_cycle=23", "last_cycle=none")
    no_cycle_verdict = run(stopped_rows, stop_note=no_cycle_note)
    check(no_cycle_verdict.returncode == 1
          and "run was stopped by" not in no_cycle_verdict.stdout,
          f"a note that saw no cycle does not stop a log with rows: "
          f"{no_cycle_verdict.stdout}")
    picked_no_cycle = run("", "--progress", stop_note=stopped_note)
    check(picked_no_cycle.returncode == 1
          and "no cycle rows yet" in picked_no_cycle.stdout
          and "soak progress: stopped" not in picked_no_cycle.stdout,
          f"a note naming a cycle does not stop an empty log: "
          f"{picked_no_cycle.stdout}")

    # A crashed run has no summary either, but the probe's `FAIL:` line says
    # the run ended in failure rather than still being in flight: --progress
    # names it failed and exits 5 ahead of stall (3) and budget (4), and the
    # verdict carries the FAIL reason instead of only "has not finished".
    crashed_rows = "\n".join(cycle(i) for i in range(1, 24)) + "\n"
    crash = "FAIL: host pid 1234 disappeared at cycle 24; stopping\n"
    crashed_progress = run(crashed_rows + crash, "--progress")
    check(crashed_progress.returncode == 5,
          f"progress on a crashed log exits 5: {crashed_progress.stdout}")
    check("soak progress: failed" in crashed_progress.stdout,
          f"progress says failed, not running: {crashed_progress.stdout}")
    check("  FAIL: host pid 1234 disappeared at cycle 24; stopping"
          in crashed_progress.stdout,
          f"progress echoes the FAIL line: {crashed_progress.stdout}")
    check("soak progress: running" not in crashed_progress.stdout
          and "soak progress: stopped" not in crashed_progress.stdout,
          f"a crashed run is not reported as running or stopped: "
          f"{crashed_progress.stdout}")
    stale_crash = run(crashed_rows + crash, "--progress", age_s=300)
    check(stale_crash.returncode == 5,
          f"a crashed log stays failed when old: {stale_crash.stdout}")
    over_crash = run(
        rss_rows(3, 60.0, 0.1).replace("rss=  60.0MB", "rss= 720.0MB") + crash,
        "--progress",
    )
    check(over_crash.returncode == 5,
          f"a crashed log with a high peak still exits 5: {over_crash.stdout}")
    crashed_verdict = run(crashed_rows + crash)
    check(crashed_verdict.returncode == 1,
          f"a crashed log is not a pass: {crashed_verdict.stdout}")
    check("log reports: FAIL: host pid 1234 disappeared at cycle 24; stopping"
          in crashed_verdict.stdout,
          f"the verdict names the FAIL reason: {crashed_verdict.stdout}")
    with_note = run(crashed_rows + crash, "--progress", stop_note=stopped_note)
    check(with_note.returncode == 5
          and "soak progress: failed" in with_note.stdout,
          f"a crash outranks a stop note: {with_note.stdout}")
    # A FAIL line in a finished log keeps the finished verdict path; the
    # crash state is only for a log that never reached its summary.
    done_crash = run(clean_log() + crash, "--progress")
    check(done_crash.returncode == 0
          and "soak progress: finished" in done_crash.stdout,
          f"a finished log with a FAIL line is still finished: "
          f"{done_crash.stdout}")

    print("PASS: soak report")
    return 0


if __name__ == "__main__":
    sys.exit(main())
