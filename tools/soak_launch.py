#!/usr/bin/env python3
"""Start a moLink host for a long soak and drive `tools/soak_test.py` at it.

The 24 h acceptance run must not share anything with the desktop app the
machine is being used for: a host that reads the user's `~/.config/molink`
inherits their `terminal_enabled` state and their device id (so it competes
with the real host for the directory server), and an app restart takes the
soak host down with it -- a 6 h old run then ends with
`FAIL: host pid N disappeared`, which says nothing about moLink stability.

This launcher therefore owns one throwaway config directory (`settings` with
`terminal_enabled=1`, `diag_logs_enabled=0` and no directory registration),
binds a dedicated port, reads the one-time code from `/api/device` itself and
hands the host pid to the probe for RSS sampling. When the probe exits the
log goes through `tools/soak_report.py`, so one command answers the M4 item.

    python3 tools/soak_launch.py --core build/molink-core \\
        --port 28518 --workdir /home/zwy/molink-soak/cfg-28518 \\
        --log /home/zwy/molink-soak/soak-$(date +%F).log --minutes 1440

For an unattended run start it in a transient unit so it survives the shell
that launched it:

    systemd-run --user --unit molink-soak-$(date +%Y%m%d) \\
        /usr/bin/python3 tools/soak_launch.py --core build/molink-core ...
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CORE = ROOT / "build" / "molink-core"
DEFAULT_WEB_ROOT = ROOT / "frontend" / "dist"
DEFAULT_PROBE = ROOT / "tools" / "soak_test.py"
DEFAULT_REPORT = ROOT / "tools" / "soak_report.py"

# What makes a throwaway host suitable for the soak: no terminal refusal,
# no per-connection diagnostic file growth, and no directory registration
# from a host that is about to be replaced by the real one.
SOAK_SETTINGS: dict[str, str] = {
    "terminal_enabled": "1",
    "diag_logs_enabled": "0",
    "server_enabled": "0",
    "discovery_enabled": "0",
    "allow_remote_access": "0",
}


class LaunchError(RuntimeError):
    """A setup problem the launcher can name before the long wait starts."""


def merge_settings(path: Path, overrides: dict[str, str]) -> None:
    """Write `key=value` lines, keeping unrelated keys already in the file."""
    existing: list[str] = []
    seen: set[str] = set()
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            stripped = line.strip()
            if not stripped or stripped.startswith("#") or "=" not in stripped:
                existing.append(line)
                continue
            key = stripped.split("=", 1)[0].strip()
            if key in overrides:
                seen.add(key)
                existing.append(f"{key}={overrides[key]}")
            else:
                existing.append(line)
    for key, value in overrides.items():
        if key not in seen:
            existing.append(f"{key}={value}")
    path.write_text("\n".join(existing) + "\n", encoding="utf-8")


def core_command(core: Path, port: int, web_root: Path | None,
                 capture: str = "synthetic") -> list[str]:
    """Build the host argv.

    The side ports are derived from --port so two hosts on one machine never
    fight over the default 28419..28422 range, and `--webtransport-port` too:
    it defaults to UDP 28424, which the desktop host already owns, and the
    soak host would log `could not listen on 127.0.0.1:28424` on every start.
    `--no-capture` keeps the soak
    off the screen: a fresh config dir has no Wayland portal restore token, so
    a real capture would sit in the share dialog and never print /healthz.
    `--host 127.0.0.1` binds local-only: the core's default `::` keeps the
    listener wildcard so the settings toggle can take effect without a
    restart, and `allow_remote_access=0` only rejects remote clients in the
    connection hook. A throwaway soak host has no reason to accept those
    connections at all.
    """
    command = [
        str(core),
        "--host", "127.0.0.1",
        "--port", str(port),
        "--http3-port", str(port + 1),
        "--quic-port", str(port + 2),
        "--tcp-data-port", str(port + 3),
        "--udp-port", str(port + 4),
        "--webtransport-port", str(port + 5),
    ]
    if capture == "synthetic":
        command.append("--no-capture")
    if web_root is not None and web_root.is_dir():
        command += ["--web-root", str(web_root)]
    return command


def probe_command(probe: Path, python: str, port: int, code: str, pid: int,
                  duration: float, max_rss_mb: float, pause: float) -> list[str]:
    return [
        python, str(probe),
        "--host", "127.0.0.1",
        "--port", str(port),
        "--code", code,
        "--intent", "terminal",
        "--duration", f"{duration:g}",
        "--pid", str(pid),
        "--max-rss-mb", f"{max_rss_mb:g}",
        "--pause", f"{pause:g}",
    ]


def lock_workdir(workdir: Path):
    """Hold an exclusive flock on `soak.lock` for the launcher's lifetime.

    Two launchers sharing one config directory would have two hosts read and
    write the same settings/session files; the lock file itself is harmless to
    leave behind, flock is released by the kernel when the process exits.
    """
    handle = open(workdir / "soak.lock", "a+")
    try:
        fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        handle.close()
        return None
    return handle


def log_has_data(log_path: Path) -> bool:
    """True when the log (or its `.host` sibling) already holds a previous run."""
    host_log = log_path.with_suffix(log_path.suffix + ".host")
    for path in (log_path, host_log):
        try:
            if path.stat().st_size > 0:
                return True
        except OSError:
            continue
    return False


def port_in_use(port: int) -> bool:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            sock.bind(("0.0.0.0", port))
        except OSError:
            return True
    return False


def get_json(port: int, path: str, timeout: float = 2.0) -> dict:
    url = f"http://127.0.0.1:{port}{path}"
    with urllib.request.urlopen(url, timeout=timeout) as reply:
        return json.loads(reply.read())


def device_code(body: dict) -> str:
    code = body.get("code")
    if isinstance(code, dict):
        value = code.get("value")
    else:
        value = code
    if not isinstance(value, str) or not value:
        raise LaunchError("/api/device did not return a verification code")
    return value


def wait_ready(port: int, host: subprocess.Popen, timeout: float) -> dict:
    """Wait for `/healthz` and return its body (the host's own identity)."""
    deadline = time.monotonic() + timeout
    last = ""
    while time.monotonic() < deadline:
        if host.poll() is not None:
            raise LaunchError(f"host exited with code {host.returncode} "
                              "before /healthz answered")
        try:
            return get_json(port, "/healthz", timeout=1.0)
        except (urllib.error.URLError, OSError, ValueError) as exc:
            last = f"{type(exc).__name__}: {exc}"
            time.sleep(0.2)
    raise LaunchError(f"/healthz did not answer within {timeout:g}s ({last})")


def _identity_token(value: object) -> str:
    """One whitespace-free token for the log header, `unknown` when missing."""
    if not isinstance(value, (str, int, float)):
        return "unknown"
    token = "".join(
        ch for ch in str(value) if ch.isprintable() and not ch.isspace()
    )
    return token or "unknown"


def file_sha256(path: Path) -> str:
    """SHA-256 of the core binary that is about to be launched.

    Version and path are not enough to pin a build: a dev rebuild rewrites the
    same path, and two builds can share a version. Hashing the file before
    exec makes the log name the exact bytes the 24 h verdict is about.
    """
    digest = hashlib.sha256()
    try:
        with open(path, "rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
    except OSError:
        return "unknown"
    return digest.hexdigest()


def preserved_core_path(core: Path, log_path: Path, version: str,
                        sha256: str) -> Path:
    """Where the launcher keeps a copy of the soaked binary.

    The log header pins the SHA-256, but a dev rebuild rewrites the same
    `build/molink-core` path, so 24 hours later the bytes named in the header
    can be gone. Keeping a copy next to the log (same naming as the manual
    `~/molink-soak/moLink-core-0.12.404-527d84fc`) gives `soak_report.py
    --artifact` something permanent to hash.
    """
    short = sha256[:8] if len(sha256) == 64 else "unknown"
    return log_path.parent / f"{core.name}-{_identity_token(version)}-{short}"


def preserve_core(core: Path, destination: Path, expected_sha256: str) -> bool:
    """Copy `core` to `destination`, verifying the bytes that were launched.

    A rebuild between computing the digest and starting the host would make
    the header name bytes the copy no longer holds; hashing the copy before
    renaming it into place turns that into a loud failure before a 24 h wait
    instead of a verdict that cannot be traced back to a binary.
    """
    if expected_sha256 == "unknown":
        return False
    try:
        if destination.is_file() and file_sha256(destination) == expected_sha256:
            return True
    except OSError:
        pass
    tmp = destination.with_name(destination.name + f".tmp-{os.getpid()}")
    try:
        shutil.copy2(core, tmp)
        if file_sha256(tmp) != expected_sha256:
            try:
                tmp.unlink()
            except OSError:
                pass
            return False
        os.replace(tmp, destination)
        return True
    except OSError:
        try:
            tmp.unlink()
        except OSError:
            pass
        return False


def host_identity(health: dict, core: Path, sha256: str = "") -> str:
    """First line of a soak log: which build a 24 h verdict actually ran.

    The probe log otherwise carries only cycle rows and the RSS summary, so a
    day later nothing in it says which host binary was soaked -- and main
    moves while a run is in flight. Record what `/healthz` reports (version,
    platform), the resolved core path and the binary's SHA-256. Each field is
    one token: values come from the host, and a stray newline in one would
    forge a log line.
    """
    line = (
        f"host: version={_identity_token(health.get('version'))} "
        f"platform={_identity_token(health.get('platform'))} "
        f"core={_identity_token(str(core))}"
    )
    if sha256:
        line += f" sha256={_identity_token(sha256)}"
    return line


def install_stop_handlers():
    """Turn SIGTERM/SIGINT/SIGHUP into SystemExit so `finally` cleans up.

    Without a handler Python dies on SIGTERM without unwinding, leaving the
    host and probe running and holding the port -- the next run then refuses
    to start with `port ... is already in use`. Later signals are ignored so
    a second stop request cannot interrupt the cleanup itself.
    """
    signals = (signal.SIGTERM, signal.SIGINT, signal.SIGHUP)
    previous = {}
    STOP_SIGNAL.clear()

    def stop(signum, _frame):
        STOP_SIGNAL.append(signum)
        for sig in signals:
            signal.signal(sig, signal.SIG_IGN)
        raise SystemExit(128 + signum)

    for sig in signals:
        previous[sig] = signal.signal(sig, stop)
    return previous


def restore_handlers(previous: dict) -> None:
    for sig, handler in previous.items():
        signal.signal(sig, handler)


# Signal that ended the run, recorded by the handler above so the unwind path
# can say why a log stops mid-cycle instead of leaving a summary-less file.
STOP_SIGNAL: list[int] = []


def stop_signal() -> int | None:
    return STOP_SIGNAL[-1] if STOP_SIGNAL else None


def stop_note_path(log_path: Path) -> Path:
    return log_path.with_name(log_path.name + ".stopped")


def last_cycle_index(log_path: Path) -> int | None:
    """Highest cycle number in the tail of the log, None before any cycle."""
    try:
        with open(log_path, "rb") as fh:
            fh.seek(0, os.SEEK_END)
            fh.seek(max(0, fh.tell() - 65536))
            tail = fh.read().decode("utf-8", "replace")
    except OSError:
        return None
    last: int | None = None
    for line in tail.splitlines():
        match = re.match(r"^\[\s*(\d+)\]", line)
        if match:
            last = int(match.group(1))
    return last


def write_stop_note(log_path: Path, signum: int, elapsed_s: float) -> Path | None:
    """Record beside an interrupted log who stopped it and how far it got.

    Stopping the transient unit (or a reboot) ends the probe mid-cycle: the
    log then has no summary and no `FAIL:` row, which reads exactly like a run
    that is still being written. Without the note a 13 h run stopped from
    outside is indistinguishable from one still in flight, and the verdict
    only says "run has not finished".
    """
    try:
        name = signal.Signals(signum).name
    except ValueError:
        name = f"signal-{signum}"
    cycle = last_cycle_index(log_path)
    note = (
        f"signal={name} signum={signum} elapsed={elapsed_s:.1f}s "
        f"last_cycle={cycle if cycle is not None else 'none'} "
        f"at={datetime.now(timezone.utc).isoformat(timespec='seconds')}\n"
    )
    path = stop_note_path(log_path)
    tmp = path.with_name(f"{path.name}.tmp-{os.getpid()}")
    try:
        tmp.write_text(note, encoding="utf-8")
        os.replace(tmp, path)
    except OSError as exc:
        print(f"launch: could not write stop note {path}: {exc}",
              file=sys.stderr, flush=True)
        try:
            tmp.unlink()
        except OSError:
            pass
        return None
    print(f"launch: stopped by {name} after {elapsed_s:.0f}s; note={path}",
          flush=True)
    return path


def report_paths(log_path: Path) -> tuple[Path, Path]:
    """Where the post-run verdict lands beside the log.

    Unattended runs start as a transient unit: its stdout goes to the journal,
    which is not where the M4 closeout is written from and may be rotated by
    the time a 24 h run finishes. Keeping the report in files next to the log
    (and the paste-ready markdown next to it) means the verdict survives the
    unit going inactive.
    """
    text = log_path.with_name(log_path.name + ".report")
    markdown = log_path.with_name(log_path.name + ".report.md")
    return text, markdown


def sidecar_paths(log_path: Path) -> list[Path]:
    """Files kept beside a soak log: the stop note and the two verdicts."""
    text, markdown = report_paths(log_path)
    return [stop_note_path(log_path), text, markdown]


def clear_stale_sidecars(log_path: Path) -> list[Path]:
    """Remove verdict files a previous run left at the same log path.

    The log itself is truncated (only with --force when it already holds a
    run), but `.stopped`, `.report` and `.report.md` are separate files. A
    leftover `.stopped` makes `soak_report.py --progress` call the fresh run
    stopped (exit 6) from its first cycle on, and a leftover `.report` reads
    as this run's verdict before it has one. A new run must start with no
    verdict files beside it.
    """
    removed: list[Path] = []
    for path in sidecar_paths(log_path):
        try:
            if path.is_file():
                path.unlink()
                removed.append(path)
        except OSError as exc:
            print(f"launch: could not remove stale {path}: {exc}",
                  file=sys.stderr, flush=True)
    return removed


def write_report(report: Path, log_path: Path, preserved: Path | None,
                 out: Path, markdown: bool) -> tuple[int, bool]:
    """Run `soak_report.py` once, echo it, and save what it printed.

    Returns (report exit code, whether `out` was written). A report that fails
    its checks still prints the reasons, and those belong in the file too --
    otherwise a failed 24 h run leaves an empty file that looks like no run.
    """
    argv = [sys.executable or "/usr/bin/python3", str(report), str(log_path)]
    if markdown:
        argv.append("--markdown")
    if preserved is not None:
        argv += ["--artifact", str(preserved)]
    done = subprocess.run(argv, capture_output=True, text=True)
    body = done.stdout or done.stderr
    if done.stdout and done.stderr:
        body = done.stdout + ("\n" if not done.stdout.endswith("\n") else "")
        body += done.stderr
    if not markdown:
        sys.stdout.write(body)
        sys.stdout.flush()
    tmp = out.with_name(f"{out.name}.tmp-{os.getpid()}")
    try:
        tmp.write_text(body, encoding="utf-8")
        os.replace(tmp, out)
        return done.returncode, True
    except OSError as exc:
        print(f"launch: could not write report file {out}: {exc}",
              file=sys.stderr, flush=True)
        try:
            tmp.unlink()
        except OSError:
            pass
        return done.returncode, False


def reports_enabled(args: argparse.Namespace) -> bool:
    """Whether this run writes its verdict beside the log."""
    return not args.no_report and DEFAULT_REPORT.is_file()


def save_reports(log_path: Path, preserved: Path | None) -> int:
    """Write the text and markdown verdicts beside the log.

    Returns the text report's exit code. Both files are written even when the
    verdict fails: the reasons are what a reader needs later.
    """
    report_file, report_md = report_paths(log_path)
    report_rc, written = write_report(DEFAULT_REPORT, log_path, preserved,
                                      report_file, markdown=False)
    if written:
        md_rc, _ = write_report(DEFAULT_REPORT, log_path, preserved,
                                report_md, markdown=True)
        if md_rc != report_rc:
            print(f"launch: markdown report exit={md_rc} differs from "
                  f"text report exit={report_rc}", file=sys.stderr,
                  flush=True)
    print(f"launch: report={report_file} markdown={report_md}", flush=True)
    return report_rc


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Run a moLink host in a throwaway config dir and soak it.")
    parser.add_argument("--core", default=str(DEFAULT_CORE))
    parser.add_argument("--web-root", default=str(DEFAULT_WEB_ROOT))
    parser.add_argument("--probe", default=str(DEFAULT_PROBE),
                        help="probe script (default tools/soak_test.py)")
    parser.add_argument("--port", type=int, default=28518,
                        help="dedicated port, not the desktop default 28418")
    parser.add_argument("--capture", choices=["synthetic", "screen"],
                        default="synthetic",
                        help="synthetic keeps the soak off the screen and "
                             "away from the portal dialog (default)")
    parser.add_argument("--workdir", default="",
                        help="config dir for the soak host "
                             "(default /tmp/molink-soak-cfg-<port>)")
    parser.add_argument("--log", default="",
                        help="probe log path "
                             "(default <workdir>/soak-<date>.log)")
    parser.add_argument("--minutes", type=float, default=1440.0,
                        help="soak duration in minutes (default 1440 = 24h)")
    parser.add_argument("--max-rss-mb", type=float, default=600.0)
    parser.add_argument("--pause", type=float, default=0.5)
    parser.add_argument("--ready-timeout", type=float, default=30.0)
    parser.add_argument("--no-report", action="store_true",
                        help="skip tools/soak_report.py on the finished log")
    parser.add_argument("--force", action="store_true",
                        help="overwrite a log that already holds a previous run")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    core = Path(args.core).resolve()
    web_root = Path(args.web_root).resolve()
    probe = Path(args.probe).resolve()
    if not core.is_file() or not os.access(core, os.X_OK):
        print(f"launch: core binary not executable: {core}", file=sys.stderr)
        return 2
    if not probe.is_file():
        print(f"launch: probe script not found: {probe}", file=sys.stderr)
        return 2
    if args.minutes <= 0:
        print("launch: --minutes must be greater than zero", file=sys.stderr)
        return 2

    workdir = Path(args.workdir) if args.workdir else Path(
        f"/tmp/molink-soak-cfg-{args.port}")
    workdir = workdir.resolve()
    log_path = Path(args.log) if args.log else workdir / (
        f"soak-{time.strftime('%Y-%m-%d')}.log")
    log_path.parent.mkdir(parents=True, exist_ok=True)

    if port_in_use(args.port):
        print(f"launch: port {args.port} is already in use; pick another "
              "--port", file=sys.stderr)
        return 2

    workdir.mkdir(parents=True, exist_ok=True)
    lock = lock_workdir(workdir)
    if lock is None:
        print(f"launch: another soak launcher is already using {workdir}",
              file=sys.stderr)
        return 2
    previous_handlers = install_stop_handlers()
    try:
        return run_soak(args, core, web_root, probe, workdir, log_path)
    finally:
        restore_handlers(previous_handlers)
        lock.close()


def run_soak(args: argparse.Namespace, core: Path, web_root: Path,
             probe: Path, workdir: Path, log_path: Path) -> int:
    if not args.force and log_has_data(log_path):
        print(f"launch: log already has data: {log_path} (use --force to "
              "overwrite)", file=sys.stderr)
        return 2
    for stale in clear_stale_sidecars(log_path):
        print(f"launch: cleared stale {stale}", flush=True)
    merge_settings(workdir / "settings", SOAK_SETTINGS)

    core_sha256 = file_sha256(core)
    env = dict(os.environ, MOLINK_CONFIG_DIR=str(workdir))
    host_log = open(log_path.with_suffix(log_path.suffix + ".host"), "wb")
    host = subprocess.Popen(core_command(core, args.port, web_root,
                                         args.capture),
                            env=env, stdout=host_log,
                            stderr=subprocess.STDOUT)
    probe_proc: subprocess.Popen | None = None
    probe_started: float | None = None
    preserved: Path | None = None
    try:
        try:
            health = wait_ready(args.port, host, args.ready_timeout)
            code = device_code(get_json(args.port, "/api/device"))
        except LaunchError as exc:
            print(f"launch: {exc}", file=sys.stderr)
            host_log.flush()
            tail = (log_path.with_suffix(log_path.suffix + ".host")
                    .read_text(encoding="utf-8", errors="replace")
                    .splitlines()[-5:])
            for line in tail:
                print(f"  host: {line}", file=sys.stderr)
            return 1

        duration = args.minutes * 60.0
        header = host_identity(health, core, core_sha256)
        if core_sha256 == "unknown":
            print("launch: core binary could not be hashed; no preserved copy",
                  file=sys.stderr, flush=True)
        else:
            preserved = preserved_core_path(core, log_path,
                                            health.get("version", "unknown"),
                                            core_sha256)
            if not preserve_core(core, preserved, core_sha256):
                print(f"launch: could not preserve the core binary at "
                      f"{preserved}", file=sys.stderr, flush=True)
                return 1
        print(f"launch: host pid={host.pid} port={args.port} "
              f"config={workdir}", flush=True)
        print(f"launch: {header}", flush=True)
        if preserved is not None:
            print(f"launch: preserved={preserved}", flush=True)
        print(f"launch: probe {duration / 3600:.1f}h -> {log_path}",
              flush=True)

        argv_probe = probe_command(probe, sys.executable or "/usr/bin/python3",
                                   args.port, code, host.pid, duration,
                                   args.max_rss_mb, args.pause)
        with open(log_path, "wb") as out:
            out.write((header + "\n").encode("utf-8"))
            out.flush()
            probe_started = time.monotonic()
            probe_proc = subprocess.Popen(argv_probe, stdout=out,
                                          stderr=subprocess.STDOUT)
            probe_proc.wait()
        probe_rc = probe_proc.returncode
        probe_elapsed = time.monotonic() - probe_started

        # A probe killed from outside (operator kill, OOM killer) leaves a log
        # with no summary and no FAIL row, which otherwise reads like a run
        # still being written. Record who ended it before the verdict runs.
        # The launcher's own stop signal is handled in the finally block,
        # where the probe is still running when the signal arrives.
        if probe_rc < 0:
            write_stop_note(log_path, -probe_rc, probe_elapsed)

        report_rc = 0
        if reports_enabled(args):
            report_rc = save_reports(log_path, preserved)
        print(f"launch: probe exit={probe_rc} report exit={report_rc}",
              flush=True)
        print(f"launch: log={log_path} host_log={host_log.name}",
              flush=True)
        return probe_rc if probe_rc != 0 else report_rc
    finally:
        for proc in (probe_proc, host):
            if proc is not None and proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        signum = stop_signal()
        if signum is not None and probe_started is not None:
            write_stop_note(log_path, signum,
                            time.monotonic() - probe_started)
            # The stop note says the run was interrupted from outside; the
            # verdict that reads it belongs beside the log the same way a
            # finished run's does, since a transient unit's stdout is only
            # the journal. The exit code stays 128+signal.
            if reports_enabled(args):
                save_reports(log_path, preserved)
        host_log.close()


if __name__ == "__main__":
    sys.exit(main())
