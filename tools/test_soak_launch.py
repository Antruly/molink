#!/usr/bin/env python3
"""`tools/soak_launch.py` must give the probe an isolated host and clean up.

A 24 h soak that reuses the desktop host's config directory or default port
fails for reasons that have nothing to do with moLink (an app restart kills
it; the host competes with the real one for a device id). The launcher exists
to take those away, so the test pins the four things that make it isolated --
settings written, dedicated port checked, code read from `/api/device`, host
pid passed to the probe -- and runs the whole flow against a stub host and a
stub probe so no real 24 h wait is needed.
"""

from __future__ import annotations

import fcntl
import hashlib
import importlib.util
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "tools" / "soak_launch.py"

STUB_HOST = """#!{python}
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

port = int(sys.argv[sys.argv.index("--port") + 1])


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        if self.path == "/healthz":
            body = {{"ok": True, "version": "9.9.9", "platform": "linux"}}
        elif self.path == "/api/device":
            body = {{"code": {{"value": "424242"}}, "token": "stub-token"}}
        else:
            self.send_error(404)
            return
        data = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
print(f"stub host listening on {{port}}", flush=True)
server.serve_forever()
"""

STUB_PROBE = """#!{python}
import sys

print("stub probe argv: " + " ".join(sys.argv[1:]))
"""

STUB_SLEEPING_PROBE = """#!{python}
import os
import time

path = os.environ.get("SOAK_STUB_PROBE_PID")
if path:
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(str(os.getpid()))
print("[  1] terminal ok                                               "
      "connect=     1ms welcome=     1ms work=   100ms rss=  50.0MB",
      flush=True)
time.sleep(120)
"""

# A probe that writes a complete 24 h summary right away, so the launcher's
# final `soak_report.py` invocation can be exercised without waiting.
STUB_FINISHED_PROBE = """#!{python}
print("soak start at=2026-01-01T00:00:00 duration=86400s "
      "cycles=1000000 pause=0.5s intent=terminal")
for index in range(1, 4):
    print(f"[{{index:3d}}] terminal ok connect=1ms welcome=2ms work=100ms rss=40.0MB")
print("cycles=3 ok=3 failed=0 elapsed=86400.3s")
print("welcome latency p50=2ms p95=4ms")
print("host rss start=40.0MB peak=45.0MB end=42.0MB growth=+2.0MB "
      "slope=+0.10MB/h samples=3")
"""


# A probe that ends the run with a summary and a FAIL line (the consecutive
# timeout abort), so the launcher's verdict file is exercised on a failing log.
STUB_ABORT_PROBE = """#!{python}
import sys

print("soak start at=2026-01-01T00:00:00 duration=60.0s "
      "cycles=1000000 pause=0.5s intent=terminal")
for index in range(1, 6):
    print(f"[{{index:3d}}] terminal FAIL (timeout: timed out during opening "
          "handshake) connect=     0ms welcome=     0ms work=     0ms")
print("FAIL: 3 consecutive timeouts (last: timeout: timed out during opening "
      "handshake); run aborted")
print()
print("cycles=5 ok=0 failed=5 elapsed=0.1s")
sys.exit(1)
"""


def load_launcher():
    spec = importlib.util.spec_from_file_location("soak_launch", SCRIPT)
    assert spec and spec.loader
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def write_executable(path: Path, text: str) -> None:
    path.write_text(text.format(python=sys.executable), encoding="utf-8")
    path.chmod(0o755)


def main() -> int:
    launcher = load_launcher()

    # 1. Settings merge adds the soak keys and keeps unrelated ones.
    with tempfile.TemporaryDirectory() as tmp:
        settings = Path(tmp) / "settings"
        launcher.merge_settings(settings, {"a": "1", "b": "2"})
        text = settings.read_text(encoding="utf-8")
        check("a=1" in text and "b=2" in text, f"keys written: {text!r}")
        settings.write_text("keep=yes\na=old\n# note\n", encoding="utf-8")
        launcher.merge_settings(settings, {"a": "new", "c": "3"})
        lines = settings.read_text(encoding="utf-8").splitlines()
        check("keep=yes" in lines, "unrelated key is kept")
        check("# note" in lines, "comment is kept")
        check("a=new" in lines and "b=2" not in lines, "override replaces")
        check("c=3" in lines, "missing key appended")
        check(lines.count("a=new") == 1, "override is not duplicated")

    # 2. The core is bound to the dedicated port and the probe gets pid/code.
    core_argv = launcher.core_command(Path("/x/molink-core"), 28518, None)
    check(core_argv[:5] == ["/x/molink-core", "--host", "127.0.0.1",
                            "--port", "28518"],
          f"core argv: {core_argv}")
    # The core's default `::` listens on every interface (remote access is
    # only refused in the connection hook); an unattended test host must not
    # be reachable from the LAN in the first place.
    check("--host 127.0.0.1" in " ".join(core_argv),
          "soak host binds loopback only")
    check("--no-capture" in core_argv, "soak host does not touch the screen")
    joined_core = " ".join(core_argv)
    for flag, value in (("--http3-port", "28519"), ("--quic-port", "28520"),
                        ("--tcp-data-port", "28521"), ("--udp-port", "28522"),
                        ("--webtransport-port", "28523")):
        check(f"{flag} {value}" in joined_core,
              f"side port {flag} derived from --port: {joined_core}")
    screen_argv = launcher.core_command(Path("/x/molink-core"), 28518, None,
                                        "screen")
    check("--no-capture" not in screen_argv, "screen capture stays opt-in")
    check("--web-root" not in core_argv, "web root omitted when missing")
    with tempfile.TemporaryDirectory() as tmp:
        argv = launcher.core_command(Path("/x/molink-core"), 28518, Path(tmp))
        check("--web-root" in argv and str(tmp) in argv, "web root passed")
    argv = launcher.probe_command(Path("/t/soak_test.py"), "/usr/bin/python3",
                                  28518, "424242", 4321, 86400.0, 600.0, 0.5)
    joined = " ".join(argv)
    for needle in ("--port 28518", "--code 424242", "--pid 4321",
                   "--duration 86400", "--max-rss-mb 600",
                   "--intent terminal"):
        check(needle in joined, f"probe argv misses {needle}: {joined}")

    # 3. Settings the soak host must carry.
    for key, value in (("terminal_enabled", "1"), ("diag_logs_enabled", "0"),
                       ("server_enabled", "0")):
        check(launcher.SOAK_SETTINGS.get(key) == value,
              f"soak settings must set {key}={value}")

    # 3b. The log header names the build: version and platform from /healthz,
    #     core path from the argument and the binary's SHA-256 (the same path
    #     is rewritten by every dev build, so path + version cannot pin it).
    #     Host-supplied values cannot inject an extra log line.
    digest = "a" * 64
    ident = launcher.host_identity({"version": "9.9.9", "platform": "linux"},
                                   Path("/x/molink-core"), digest)
    check(ident == "host: version=9.9.9 platform=linux core=/x/molink-core "
                   f"sha256={digest}",
          f"host identity header: {ident!r}")
    missing = launcher.host_identity({}, Path("/x/molink-core"))
    check(missing == "host: version=unknown platform=unknown core=/x/molink-core",
          f"missing health fields say unknown: {missing!r}")
    forged = launcher.host_identity(
        {"version": "9.9.9\nFAIL: forged", "platform": None},
        Path("/x/molink-core"), "b" * 64)
    check("\n" not in forged and "version=9.9.9FAIL:forged" in forged
          and "platform=unknown" in forged,
          f"host values are single tokens: {forged!r}")
    with tempfile.TemporaryDirectory() as tmp:
        sample = Path(tmp) / "core.bin"
        sample.write_bytes(b"molink core bytes" * 1000)
        sample.chmod(0o755)
        expected = hashlib.sha256(sample.read_bytes()).hexdigest()
        check(launcher.file_sha256(sample) == expected,
              f"core digest matches hashlib: {launcher.file_sha256(sample)}")
        check(launcher.file_sha256(Path(tmp) / "absent") == "unknown",
              "unreadable core hashes as unknown")

        # 3c. The launcher keeps a copy of the soaked binary next to the log
        #     (a dev rebuild overwrites the path the header names), and
        #     refuses a copy whose bytes no longer match the launched digest.
        kept = launcher.preserved_core_path(
            Path("/x/molink-core"), Path(tmp) / "soak.log", "9.9.9", expected)
        check(kept == Path(tmp) / f"molink-core-9.9.9-{expected[:8]}",
              f"preserved name names version and digest: {kept}")
        check(launcher.preserve_core(sample, kept, expected)
              and kept.read_bytes() == sample.read_bytes(),
              "preserved copy holds the core bytes")
        check(bool(kept.stat().st_mode & 0o111),
              "preserved copy stays executable")
        before = kept.stat().st_mtime_ns
        check(launcher.preserve_core(sample, kept, expected)
              and kept.stat().st_mtime_ns == before,
              "identical preserved copy is not rewritten")
        stale = launcher.preserve_core(sample, kept, "c" * 64)
        check(not stale and kept.read_bytes() == sample.read_bytes()
              and not Path(str(kept) + f".tmp-{os.getpid()}").exists(),
              "digest mismatch is refused without touching the kept copy")

    # 3d. The report is saved beside the log, not only echoed to the journal
    #     of a transient unit. A failing report keeps its reasons on disk.
    with tempfile.TemporaryDirectory() as tmp:
        stub_report = Path(tmp) / "stub_report.py"
        stub_report.write_text(
            "import sys\n"
            "print('soak report: FAIL')\n"
            "print('  problem: stub failure', file=sys.stderr)\n"
            "sys.exit(1)\n", encoding="utf-8")
        out = Path(tmp) / "x.log.report"
        rc, written = launcher.write_report(
            stub_report, Path(tmp) / "x.log", None, out, markdown=False)
        body = out.read_text(encoding="utf-8") if out.is_file() else ""
        check(rc == 1 and written and "soak report: FAIL" in body
              and "problem: stub failure" in body,
              f"failing report is still written: rc={rc} written={written} "
              f"body={body!r}")
        missing_dir = launcher.write_report(
            stub_report, Path(tmp) / "x.log", None,
            Path(tmp) / "no-such-dir" / "x.log.report", markdown=True)
        check(missing_dir == (1, False),
              f"unwritable report path returns instead of raising: {missing_dir}")

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)

        # 4. A missing core binary is named, not waited on.
        missing = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(tmp_path / "nope")],
            capture_output=True, text=True, timeout=30)
        check(missing.returncode == 2 and "not executable" in missing.stderr,
              f"missing core: {missing.stderr}")

        # 5. A busy port is refused before anything is started.
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as held:
            held.bind(("0.0.0.0", 0))
            held.listen(1)
            busy_port = held.getsockname()[1]
            busy = subprocess.run(
                [sys.executable, str(SCRIPT), "--core", sys.executable,
                 "--port", str(busy_port), "--workdir", str(tmp_path / "b")],
                capture_output=True, text=True, timeout=30)
            check(busy.returncode == 2 and "already in use" in busy.stderr,
                  f"busy port: {busy.stderr}")

        # 6. Whole flow against a stub host and a stub probe.
        host = tmp_path / "stub-core"
        probe = tmp_path / "stub_probe.py"
        write_executable(host, STUB_HOST)
        write_executable(probe, STUB_PROBE)
        port = free_port()
        workdir = tmp_path / "cfg"
        log = tmp_path / "soak.log"
        done = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(probe), "--port", str(port),
             "--workdir", str(workdir), "--log", str(log),
             "--minutes", "1", "--no-report"],
            capture_output=True, text=True, timeout=60)
        check(done.returncode == 0,
              f"stub run exits 0: {done.returncode} {done.stdout} {done.stderr}")
        check("host pid=" in done.stdout and f"port={port}" in done.stdout,
              f"launcher reports host pid and port: {done.stdout}")
        pid = int(done.stdout.split("host pid=")[1].split()[0])
        log_text = log.read_text(encoding="utf-8")
        first_line = log_text.splitlines()[0]
        host_digest = hashlib.sha256(host.read_bytes()).hexdigest()
        check(first_line == f"host: version=9.9.9 platform=linux "
                            f"core={host.resolve()} sha256={host_digest}",
              f"first log line names the soaked build: {first_line!r}")
        check("version=9.9.9" in done.stdout,
              f"launcher prints the host identity: {done.stdout}")
        check("--code 424242" in log_text, f"code came from /api/device: {log_text}")
        check(f"--pid {pid}" in log_text, f"host pid passed: {log_text}")
        check("--max-rss-mb 600" in log_text, f"rss cap passed: {log_text}")
        check("--duration 60" in log_text, f"1 minute became 60s: {log_text}")
        settings = (workdir / "settings").read_text(encoding="utf-8")
        check("terminal_enabled=1" in settings and "server_enabled=0" in settings,
              f"isolated settings written: {settings}")
        check(log.with_suffix(".log.host").is_file(), "host log kept beside probe log")
        for _ in range(50):
            if not Path(f"/proc/{pid}").exists():
                break
            time.sleep(0.1)
        check(not Path(f"/proc/{pid}").exists(),
              f"stub host pid {pid} is cleaned up after the probe exits")
        kept = log.parent / f"{host.name}-9.9.9-{host_digest[:8]}"
        check(kept.is_file() and kept.read_bytes() == host.read_bytes()
              and bool(kept.stat().st_mode & 0o111),
              f"launcher preserves the soaked binary beside the log: {kept}")
        check(f"preserved={kept}" in done.stdout,
              f"launcher prints the preserved path: {done.stdout}")

        # 6b. The report at the end receives the preserved binary, so a
        #     future 24 h verdict carries the `binary:` line on its own.
        finished_probe = tmp_path / "finished_probe.py"
        write_executable(finished_probe, STUB_FINISHED_PROBE)
        report_log = tmp_path / "report-soak.log"
        report_done = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(finished_probe), "--port", str(free_port()),
             "--workdir", str(tmp_path / "cfg-report"),
             "--log", str(report_log), "--minutes", "1"],
            capture_output=True, text=True, timeout=60)
        report_kept = report_log.parent / f"{host.name}-9.9.9-{host_digest[:8]}"
        check(report_done.returncode == 0
              and "soak report: PASS" in report_done.stdout
              and f"binary: sha256={host_digest} size={host.stat().st_size} "
                  f"({report_kept})" in report_done.stdout,
              f"final report hashes the preserved binary: "
              f"{report_done.returncode} {report_done.stdout} {report_done.stderr}")
        report_text = report_log.with_name(report_log.name + ".report")
        report_md = report_log.with_name(report_log.name + ".report.md")
        text_body = report_text.read_text(encoding="utf-8") if report_text.is_file() else ""
        md_body = report_md.read_text(encoding="utf-8") if report_md.is_file() else ""
        check("soak report: PASS" in text_body
              and f"binary: sha256={host_digest}" in text_body,
              f"text verdict saved beside the log: {text_body!r}")
        check(md_body.startswith("soak report: PASS")
              and "cycles=3 ok=3 failed=0 elapsed=86400.3s" in md_body
              and f"binary: sha256={host_digest}" in md_body,
              f"markdown verdict is paste-ready: {md_body!r}")
        check(f"report={report_text} markdown={report_md}" in report_done.stdout,
              f"launcher names the report files: {report_done.stdout}")

        # 7. A log that already holds a run is not silently truncated; --force
        # overwrites it, and the same workdir works again once the lock is
        # released (a second launcher on a shared workdir is refused).
        log.write_text("previous run\n", encoding="utf-8")
        port = free_port()
        refused = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(probe), "--port", str(port),
             "--workdir", str(workdir), "--log", str(log),
             "--minutes", "1", "--no-report"],
            capture_output=True, text=True, timeout=30)
        check(refused.returncode == 2 and "already has data" in refused.stderr,
              f"existing log refused: {refused.returncode} {refused.stderr}")
        check(log.read_text(encoding="utf-8") == "previous run\n",
              "refused launch leaves the old log untouched")

        forced = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(probe), "--port", str(free_port()),
             "--workdir", str(workdir), "--log", str(log),
             "--minutes", "1", "--no-report", "--force"],
            capture_output=True, text=True, timeout=60)
        check(forced.returncode == 0,
              f"--force overwrites: {forced.returncode} {forced.stdout} {forced.stderr}")
        check("previous run" not in log.read_text(encoding="utf-8"),
              "--force replaces the old log content")

        # 7b. --force on a reused log path must not inherit the previous run's
        # verdict files: a leftover `.stopped` makes --progress call the fresh
        # run stopped (exit 6) from its first cycle on, and a leftover
        # `.report` reads as this run's verdict before it has one.
        stale_stop = log.with_name(log.name + ".stopped")
        stale_report = log.with_name(log.name + ".report")
        stale_md = log.with_name(log.name + ".report.md")
        for sidecar in (stale_stop, stale_report, stale_md):
            sidecar.write_text("previous verdict\n", encoding="utf-8")
        log.write_text("previous run\n", encoding="utf-8")
        cleared = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(probe), "--port", str(free_port()),
             "--workdir", str(workdir), "--log", str(log),
             "--minutes", "1", "--no-report", "--force"],
            capture_output=True, text=True, timeout=60)
        check(cleared.returncode == 0,
              f"--force with old sidecars runs: {cleared.returncode} "
              f"{cleared.stdout} {cleared.stderr}")
        leftover = [p.name for p in (stale_stop, stale_report, stale_md)
                    if p.exists()]
        check(not leftover,
              f"old verdict files are removed from a reused log path: {leftover}")
        check(f"cleared stale {stale_stop}" in cleared.stdout,
              f"launcher names the cleared sidecar: {cleared.stdout}")

        held_lock = workdir / "soak.lock"
        with open(held_lock, "a+") as held:
            fcntl.flock(held.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            blocked = subprocess.run(
                [sys.executable, str(SCRIPT), "--core", str(host),
                 "--probe", str(probe), "--port", str(free_port()),
                 "--workdir", str(workdir),
                 "--log", str(tmp_path / "other.log"),
                 "--minutes", "1", "--no-report"],
                capture_output=True, text=True, timeout=30)
            check(blocked.returncode == 2 and "already using" in blocked.stderr,
                  f"shared workdir refused: {blocked.returncode} {blocked.stderr}")
            check(not (tmp_path / "other.log").exists(),
                  "blocked launch does not create the new log")
        again = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(probe), "--port", str(free_port()),
             "--workdir", str(workdir), "--log", str(tmp_path / "third.log"),
             "--minutes", "1", "--no-report"],
            capture_output=True, text=True, timeout=60)
        check(again.returncode == 0,
              f"lock is released after exit: {again.returncode} {again.stderr}")

        # 8. A stop signal on the launcher takes the host and probe down too,
        # instead of leaving them holding the port for the next run.
        sleep_probe = tmp_path / "sleep_probe.py"
        write_executable(sleep_probe, STUB_SLEEPING_PROBE)
        pidfile = tmp_path / "probe.pid"
        stop_port = free_port()
        stop_workdir = tmp_path / "cfg-stop"
        stop_log = tmp_path / "stop.log"
        env = dict(os.environ, SOAK_STUB_PROBE_PID=str(pidfile))
        stopped = subprocess.Popen(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(sleep_probe), "--port", str(stop_port),
             "--workdir", str(stop_workdir), "--log", str(stop_log),
             "--minutes", "1", "--no-report"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        assert stopped.stdout is not None
        try:
            host_pid = None
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                line = stopped.stdout.readline()
                if not line:
                    break
                if "host pid=" in line:
                    host_pid = int(line.split("host pid=")[1].split()[0])
                    break
            check(host_pid is not None, "launcher reported the host pid")
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline and not pidfile.exists():
                time.sleep(0.1)
            check(pidfile.exists(), "sleeping probe started")
            probe_pid = int(pidfile.read_text(encoding="utf-8"))
            stopped.send_signal(signal.SIGTERM)
            try:
                rc = stopped.wait(timeout=20)
            except subprocess.TimeoutExpired:
                stopped.kill()
                stopped.wait()
                raise AssertionError("launcher did not exit on SIGTERM in 20s")
            check(rc == 128 + signal.SIGTERM, f"SIGTERM exit code: {rc}")
            for name, pid in (("host", host_pid), ("probe", probe_pid)):
                for _ in range(50):
                    if not Path(f"/proc/{pid}").exists():
                        break
                    time.sleep(0.1)
                check(not Path(f"/proc/{pid}").exists(),
                      f"stub {name} pid {pid} is stopped with the launcher")
            with open(stop_workdir / "soak.lock", "a+") as probe_lock:
                fcntl.flock(probe_lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            # The interrupted run left a note beside its log: without it a
            # stop from outside only looks like a log still being written.
            note = Path(str(stop_log) + ".stopped")
            check(note.exists(), "stop note is written beside the log")
            note_text = note.read_text(encoding="utf-8") if note.exists() else ""
            check("signal=SIGTERM signum=15" in note_text,
                  f"stop note names the signal: {note_text!r}")
            check("last_cycle=1 " in note_text,
                  f"stop note records the last cycle in the log: {note_text!r}")
            check("launch: stopped by SIGTERM" in stopped.stdout.read(),
                  "launcher says it was stopped")
        finally:
            if stopped.poll() is None:
                stopped.kill()
                stopped.wait()

        # 8b. A run stopped from outside saves its verdict beside the log as
        #     well: the stop note alone only says it was interrupted, and a
        #     transient unit's stdout is the journal. The saved report reads
        #     the note, so the reason names the signal without another run.
        report_pidfile = tmp_path / "probe-report.pid"
        report_stop_log = tmp_path / "stop-report.log"
        env = dict(os.environ, SOAK_STUB_PROBE_PID=str(report_pidfile))
        stopped_report = subprocess.Popen(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(sleep_probe), "--port", str(free_port()),
             "--workdir", str(tmp_path / "cfg-stop-report"),
             "--log", str(report_stop_log),
             "--minutes", "1"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        assert stopped_report.stdout is not None
        try:
            host_pid = None
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                line = stopped_report.stdout.readline()
                if not line:
                    break
                if "host pid=" in line:
                    host_pid = int(line.split("host pid=")[1].split()[0])
                    break
            check(host_pid is not None,
                  "reporting launcher reported the host pid")
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline and not report_pidfile.exists():
                time.sleep(0.1)
            check(report_pidfile.exists(), "reporting run's probe started")
            stopped_report.send_signal(signal.SIGTERM)
            try:
                rc = stopped_report.wait(timeout=30)
            except subprocess.TimeoutExpired:
                stopped_report.kill()
                stopped_report.wait()
                raise AssertionError(
                    "reporting launcher did not exit on SIGTERM in 30s")
            check(rc == 128 + signal.SIGTERM,
                  f"reporting stop exit code: {rc}")
            out = stopped_report.stdout.read()
            stop_text = Path(str(report_stop_log) + ".report")
            stop_md = Path(str(report_stop_log) + ".report.md")
            text_body = (stop_text.read_text(encoding="utf-8")
                         if stop_text.is_file() else "")
            md_body = (stop_md.read_text(encoding="utf-8")
                       if stop_md.is_file() else "")
            check(stop_text.is_file() and "soak report: FAIL" in text_body
                  and "run was stopped by SIGTERM" in text_body,
                  f"stopped run saves its verdict: rc={rc} {text_body!r}")
            check(md_body.startswith("soak report: FAIL")
                  and "run was stopped by SIGTERM" in md_body,
                  f"stopped run saves a paste-ready verdict: {md_body!r}")
            check(f"report={stop_text} markdown={stop_md}" in out,
                  f"launcher names the stopped run's report files: {out}")
        finally:
            if stopped_report.poll() is None:
                stopped_report.kill()
                stopped_report.wait()

        # 9. A probe that aborts with FAIL + summary leaves a non-zero launcher
        #    exit, kills the host, and writes a report naming the problem.
        abort_probe = tmp_path / "abort_probe.py"
        write_executable(abort_probe, STUB_ABORT_PROBE)
        abort_log = tmp_path / "abort.log"
        aborted = subprocess.run(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(abort_probe), "--port", str(free_port()),
             "--workdir", str(tmp_path / "cfg-abort"), "--log", str(abort_log),
             "--minutes", "1"],
            capture_output=True, text=True, timeout=60)
        check(aborted.returncode != 0,
              f"aborting probe makes the launcher exit non-zero: {aborted.returncode}")
        abort_report = Path(str(abort_log) + ".report")
        abort_body = (abort_report.read_text(encoding="utf-8")
                      if abort_report.is_file() else "")
        check(abort_report.is_file() and "soak report: FAIL" in abort_body
              and "problem:" in abort_body
              and "3 consecutive timeouts" in abort_body,
              f"aborted run report names the problem: {abort_body!r}")
        abort_pid = None
        for line in aborted.stdout.splitlines():
            if "host pid=" in line:
                abort_pid = int(line.split("host pid=")[1].split()[0])
                break
        for _ in range(50):
            if abort_pid is None or not Path(f"/proc/{abort_pid}").exists():
                break
            time.sleep(0.1)
        check(abort_pid is not None and not Path(f"/proc/{abort_pid}").exists(),
              f"host pid {abort_pid} is stopped after the probe aborts")

        # 9b. A probe killed from outside (SIGKILL) files a stop note naming
        #     the signal, kills the host, and still writes a verdict.
        kill_pidfile = tmp_path / "probe-kill.pid"
        kill_log = tmp_path / "kill.log"
        env = dict(os.environ, SOAK_STUB_PROBE_PID=str(kill_pidfile))
        killed = subprocess.Popen(
            [sys.executable, str(SCRIPT), "--core", str(host),
             "--probe", str(sleep_probe), "--port", str(free_port()),
             "--workdir", str(tmp_path / "cfg-kill"), "--log", str(kill_log),
             "--minutes", "1"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        assert killed.stdout is not None
        try:
            host_pid = None
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                line = killed.stdout.readline()
                if not line:
                    break
                if "host pid=" in line:
                    host_pid = int(line.split("host pid=")[1].split()[0])
                    break
            check(host_pid is not None, "kill-test launcher reported host pid")
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline and not kill_pidfile.exists():
                time.sleep(0.1)
            check(kill_pidfile.exists(), "kill-test probe started")
            probe_pid = int(kill_pidfile.read_text(encoding="utf-8"))
            os.kill(probe_pid, signal.SIGKILL)
            try:
                rc = killed.wait(timeout=20)
            except subprocess.TimeoutExpired:
                killed.kill()
                killed.wait()
                raise AssertionError("launcher did not exit after probe SIGKILL")
            check(rc != 0, f"killed probe makes the launcher exit non-zero: {rc}")
            for name, pid in (("host", host_pid), ("probe", probe_pid)):
                for _ in range(50):
                    if not Path(f"/proc/{pid}").exists():
                        break
                    time.sleep(0.1)
                check(not Path(f"/proc/{pid}").exists(),
                      f"stub {name} pid {pid} is stopped after probe SIGKILL")
            kill_note = Path(str(kill_log) + ".stopped")
            note_text = (kill_note.read_text(encoding="utf-8")
                         if kill_note.is_file() else "")
            check(kill_note.is_file() and "signal=SIGKILL signum=9" in note_text,
                  f"a killed probe leaves a stop note: {note_text!r}")
            kill_report = Path(str(kill_log) + ".report")
            report_text = (kill_report.read_text(encoding="utf-8")
                           if kill_report.is_file() else "")
            check("problem:" in report_text and "SIGKILL" in report_text,
                  f"the killed probe's report names the stop: {report_text!r}")
        finally:
            if killed.poll() is None:
                killed.kill()
                killed.wait()

    print("PASS: soak launch")
    return 0


if __name__ == "__main__":
    sys.exit(main())
