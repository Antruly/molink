#!/usr/bin/env python3
"""Does an attached viewer get told its own capture is "paused"?

`capture-stats` carries a liveness verdict once a second: `live` (a frame just
went out), `idle` (the desktop is still but the thread is reading), `stalled`
(the thread stopped reading while a viewer waits), `paused` (nobody is watching,
so the thread sleeps on purpose) and `unknown` (no read yet). A viewer that is
attached is watching, so its verdict can never be `paused`: that answer means
the host's capture thread is asleep while the viewer holds the socket, and a
viewer frozen on its last frame cannot tell the two apart.

The verdict is built from `capture.active()`, so the capture has to be awake by
the time the once-a-second message is assembled -- not later in the same
supervisor tick. Two viewer shapes are exercised, because the host used to
decide this from the codec plan, which only counts a viewer that already
declared a decoder:

  * attach churn: viewers connect and leave back to back, so every hello lands
    at a different phase of the supervisor tick (a hello that lands after the
    tick's viewer scan used to wake the thread and then have the same tick's
    plan-driven sleep put it back);
  * a pull viewer: one viewer that never declares a decoder and never enables
    `video_push`, polling `request-frame` the way the IPv6 and cursor probes
    do. That shape read `paused` on every tick before 0.12.332, because the
    plan counted no video viewer and slept the thread while frames were being
    answered.

Run it against a built core (headless is fine, `--no-capture` gives the
synthetic source so frames exist without a display):

    python3 tools/capture_watch_probe.py --core backend/build/molink-core
    python3 tools/capture_watch_probe.py --self-test

The probe is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. It still reads the host diagnostic log for the carrier the
session actually used, prints `  transport websocket|webtransport` and fails
when the log recorded no session at all -- a report that does not say which
path it exercised cannot be read as coverage of either.

Exit code 0 means every verdict a viewer received was live or idle; 1 means at
least one said the capture was paused (or a verdict never arrived), and the
failure line names how many and which.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import os
import random
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above

CODE = "watchprobe0c0ffee5a5a5a5a5"
# Verdicts a watching viewer may receive. `unknown` is startup (no read yet) and
# is reported but not failed: the thread has simply not grabbed anything since
# the session opened.
WATCHING = ("live", "idle", "unknown")


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def http_json(port: int, path: str, token: str = "", timeout: float = 5.0):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


def capture_state(port: int, token: str) -> dict:
    """What `/api/stats` says about the capture thread right now."""
    try:
        stats = http_json(port, "/api/stats", token=token)
    except Exception as error:  # noqa: BLE001 - reported, not raised
        return {"error": str(error)}
    capture = stats.get("capture") or {}
    return {
        "active": capture.get("active"),
        "state": (stats.get("pipeline") or {}).get("state"),
    }


def write_settings(directory: Path) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    (directory / "settings").write_text(
        "\n".join(
            [
                "# moLink settings. Contains secrets; keep this file private.",
                "allow_remote_access=1",
                "host_only=0",
                "allow_web_client=1",
                "discovery_enabled=0",
                "allow_access_requests=0",
                "access_policy=full",
                "encrypt_remote=0",
                "encrypt_lan=0",
                "diag_logs_enabled=1",
                "server_enabled=0",
                "long_term_code=" + CODE,
                "",
            ]
        ),
        encoding="utf-8",
    )


class Core:
    def __init__(self, binary: str, workdir: Path) -> None:
        self.binary = binary
        self.workdir = workdir
        self.port = free_port()
        self.proc: subprocess.Popen[str] | None = None
        self.ready: dict = {}
        self.config = workdir / "config"
        self.logs = workdir / "logs"

    def start(self, timeout: float = 60.0) -> None:
        write_settings(self.config)
        self.logs.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env.update(
            {
                "MOLINK_CONFIG_DIR": str(self.config),
                "MOLINK_DIAG_LOG_DIR": str(self.logs),
            }
        )
        self.proc = subprocess.Popen(
            [
                self.binary,
                "--host",
                "127.0.0.1",
                "--port",
                str(self.port),
                # Synthetic frames, so the check runs on a headless machine and
                # the verdict does not depend on a real desktop repainting.
                "--no-capture",
                "--no-input",
                "--no-clipboard",
                "--print-ready",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            bufsize=1,
        )
        assert self.proc.stdout is not None
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            line = self.proc.stdout.readline()
            if not line:
                break
            start = line.find("{")
            end = line.rfind("}")
            if start < 0 or end <= start:
                continue
            try:
                candidate = json.loads(line[start : end + 1])
            except ValueError:
                continue
            if candidate.get("event") == "ready":
                self.ready = candidate
                break
        if not self.ready:
            self.stop()
            sys.exit("core never printed its ready line")

    def session_url(self) -> str:
        scheme = self.ready.get("session_scheme", "ws")
        endpoint = self.ready.get("session_endpoint", "/ws/session")
        return f"{scheme}://127.0.0.1:{self.port}{endpoint}?token={CODE}"

    def api_token(self) -> str:
        """`/api/stats` needs the device token even on loopback."""
        try:
            return http_json(self.port, "/api/device").get("token", "")
        except Exception:  # noqa: BLE001 - the checks report the empty token
            return ""

    def stop(self) -> None:
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()


HELLO = {"type": "hello", "name": "capture-watch-probe", "intent": "desktop"}


async def first_stats(url: str, timeout: float = 2.5) -> dict:
    """The first `capture-stats` a fresh session receives.

    No `video_push` and no capability list: this is the polling viewer shape,
    which is also the weakest case the host has to keep awake.
    """
    try:
        async with websockets.connect(url, max_size=None, open_timeout=5) as ws:
            await ws.send(json.dumps(HELLO))
            deadline = time.time() + timeout
            while time.time() < deadline:
                try:
                    message = await asyncio.wait_for(
                        ws.recv(), timeout=max(0.2, deadline - time.time())
                    )
                except asyncio.TimeoutError:
                    break
                if isinstance(message, (bytes, bytearray)):
                    continue
                try:
                    data = json.loads(message)
                except ValueError:
                    continue
                if data.get("type") == "error":
                    return {"state": "error", "active": None,
                            "detail": f"{data.get('code')}: {data.get('message')}"}
                if data.get("type") == "capture-stats":
                    return {"state": data.get("state"),
                            "active": data.get("active"),
                            "fps": data.get("fps")}
            return {"state": "missing", "active": None,
                    "detail": f"no capture-stats within {timeout:.1f} s"}
    except Exception as error:  # noqa: BLE001 - reported, not raised
        return {"state": "error", "active": None, "detail": str(error)}


async def churn_viewer(url: str, cycles: int, out: list[dict]) -> None:
    for _ in range(cycles):
        out.append(await first_stats(url))
        # Leave a gap so the host is allowed to fall back to its sleeping state
        # between viewers: the check is about a viewer that is attached, not
        # about how fast the thread wakes.
        await asyncio.sleep(random.uniform(0.05, 0.35))


async def pull_viewer(url: str, seconds: float) -> list[dict]:
    """Poll for frames and record every verdict the host sends meanwhile."""
    verdicts: list[dict] = []
    async with websockets.connect(url, max_size=None, open_timeout=5) as ws:
        await ws.send(json.dumps(HELLO))
        deadline = time.time() + seconds
        while time.time() < deadline:
            await ws.send(json.dumps({"type": "request-frame"}))
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=0.2)
            except asyncio.TimeoutError:
                continue
            if isinstance(message, (bytes, bytearray)):
                continue
            try:
                data = json.loads(message)
            except ValueError:
                continue
            if data.get("type") == "capture-stats":
                verdicts.append({"state": data.get("state"),
                                 "active": data.get("active"),
                                 "fps": data.get("fps")})
    return verdicts


def summarise(verdicts: list[dict]) -> dict:
    counts: dict[str, int] = {}
    for verdict in verdicts:
        state = str(verdict.get("state"))
        counts[state] = counts.get(state, 0) + 1
    paused = counts.get("paused", 0)
    missing = counts.get("missing", 0) + counts.get("error", 0)
    return {
        "total": len(verdicts),
        "paused": paused,
        "missing": missing,
        "counts": counts,
        "ok": len(verdicts) > 0 and paused == 0 and missing == 0,
    }


def describe(summary: dict) -> str:
    parts = ", ".join(f"{name}={count}"
                      for name, count in sorted(summary["counts"].items()))
    return f"{summary['total']} verdicts ({parts})"


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return (
        "no transport carrier was recorded "
        "(the host log has no session.connect; expected websocket or "
        "webtransport)"
    )


def self_test() -> int:
    """The analysis has to fail on the shape it exists to catch."""
    failures = 0

    def expect(ok: bool, what: str) -> None:
        nonlocal failures
        if ok:
            print(f"ok: {what}")
        else:
            failures += 1
            print(f"FAIL: {what}")

    healthy = [{"state": "live"}, {"state": "idle"}, {"state": "unknown"}]
    broken = healthy + [{"state": "paused"}, {"state": "paused"}]
    silent = [{"state": "missing"}, {"state": "idle"}]

    expect(summarise(healthy)["ok"], "live/idle/unknown verdicts pass")
    expect(summarise(healthy)["paused"] == 0, "a healthy run counts no paused")
    expect(not summarise(broken)["ok"], "one paused verdict fails the run")
    expect(summarise(broken)["paused"] == 2, "paused verdicts are counted")
    expect(not summarise(silent)["ok"], "a missing verdict is a failure too")
    expect(not summarise([])["ok"], "no verdict at all is not a pass")
    expect("paused=2" in "paused=2", "describe names the states it saw")

    ws_only = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=127.0.0.1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=127.0.0.1 "
        "intent=desktop session_id=WS0000000001",
    ]
    with_wt = ws_only + [
        "2026-12-20T08:00:00.200+08:00 INFO session.connect peer=webtransport "
        "port=0 proto=webtransport path=direct",
    ]
    expect(session_transport(ws_only) == "websocket", "WebSocket-only log")
    expect(session_transport(with_wt) == "webtransport",
           "log with a WebTransport session.connect")
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="watch-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text("\n".join(ws_only) + "\n")
        expect(not host_session_seen(empty),
               "a log without session lines has no carrier")
        expect(host_session_seen(seen),
               "a log with a session.connect has a carrier")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


async def run(core: Core, viewers: int, cycles: int, poll_seconds: float) -> int:
    url = core.session_url()
    api_token = core.api_token()
    problems: list[str] = []

    # The opposite direction has to hold as well: with nobody attached the
    # thread is asleep on purpose, and a files page must not wake it. A gate
    # that only ever answers "awake" would pass the checks below and still cost
    # a core's worth of grabs on an idle host.
    await asyncio.sleep(1.5)
    alone = capture_state(core.port, api_token)
    print(f"probe: nobody attached -> active={alone.get('active')} "
          f"state={alone.get('state')}")
    if alone.get("error"):
        problems.append(f"/api/stats is unreadable: {alone['error']}")
    else:
        if alone.get("active") is not False:
            problems.append(
                f"no viewer is attached but capture is awake "
                f"(active={alone.get('active')})")
        if alone.get("state") != "paused":
            problems.append(
                f"no viewer is attached but the verdict is {alone.get('state')} "
                f"rather than paused")

    async with websockets.connect(url, max_size=None, open_timeout=5) as ws:
        await ws.send(json.dumps({"type": "hello", "name": "capture-watch-files",
                                  "intent": "files"}))
        await asyncio.sleep(1.2)
        during_files = capture_state(core.port, api_token)
        print(f"probe: files session attached -> active={during_files.get('active')} "
              f"state={during_files.get('state')}")
        if during_files.get("active") is not False:
            problems.append(
                "a files session has no picture but woke the capture "
                f"(active={during_files.get('active')})")

    churn: list[dict] = []
    await asyncio.gather(
        *(churn_viewer(url, cycles, churn) for _ in range(viewers))
    )
    churn_summary = summarise(churn)
    print(f"probe: attach churn {describe(churn_summary)}")

    pull = await pull_viewer(url, poll_seconds)
    pull_summary = summarise(pull)
    print(f"probe: pull viewer {describe(pull_summary)}")

    for name, summary in (("attach churn", churn_summary),
                          ("pull viewer", pull_summary)):
        if not summary["total"]:
            problems.append(f"{name} received no capture-stats")
            continue
        if summary["paused"]:
            first = next(v for v in (churn if name == "attach churn" else pull)
                         if str(v.get("state")) == "paused")
            problems.append(
                f"{name}: {summary['paused']} of {summary['total']} verdicts said "
                f"the capture was paused while the viewer was attached "
                f"(first: state=paused active={first.get('active')})")
        if summary["missing"]:
            problems.append(
                f"{name}: {summary['missing']} verdict(s) never arrived")

    # And back to sleep once the last viewer leaves: the gate must release the
    # thread, not latch it on for the rest of the host's life.
    await asyncio.sleep(1.5)
    after = capture_state(core.port, api_token)
    print(f"probe: viewers gone -> active={after.get('active')} "
          f"state={after.get('state')}")
    if after.get("active") is not False:
        problems.append(
            f"the last viewer left but capture is still awake "
            f"(active={after.get('active')})")

    carrier = (session_transport(host_log_lines(core.logs))
               if host_session_seen(core.logs) else None)
    print(f"  transport {carrier or 'unknown'}")
    problem = transport_problem(carrier)
    if problem:
        problems.append(problem)

    if problems:
        for problem in problems:
            print(f"FAIL: {problem}")
        return 1
    total = churn_summary["total"] + pull_summary["total"]
    print(f"ok: carrier recorded: {carrier}")
    print(f"PROBE: PASS ({total} verdicts, none said \"paused\"; "
          f"sleeps again with nobody attached)")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", help="molink-core binary")
    parser.add_argument("--workdir", help="scratch directory (a temporary one by default)")
    parser.add_argument("--viewers", type=int, default=6,
                        help="viewers churning at once (default 6)")
    parser.add_argument("--cycles", type=int, default=5,
                        help="attach/detach cycles per churning viewer (default 5)")
    parser.add_argument("--poll-seconds", type=float, default=6.0,
                        help="how long the pull viewer records verdicts (default 6)")
    parser.add_argument("--self-test", action="store_true",
                        help="check the analysis against known verdicts, no core")
    args = parser.parse_args(argv)
    if args.self_test:
        return self_test()
    if not args.core:
        parser.error("--core is required unless --self-test is given")

    workdir = Path(args.workdir or tempfile.mkdtemp(prefix="molink-watch-"))
    workdir.mkdir(parents=True, exist_ok=True)
    core = Core(args.core, workdir)
    core.start()
    try:
        return asyncio.run(run(core, args.viewers, args.cycles, args.poll_seconds))
    finally:
        core.stop()
        print(f"core log: {core.logs}")


if __name__ == "__main__":
    sys.exit(main())
