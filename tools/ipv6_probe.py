#!/usr/bin/env python3
"""IPv6 acceptance for a moLink host.

Starts a core, then acts like a viewer: /healthz, /api/device, a desktop
WebSocket session that must deliver frames, and an input event that must not
be refused. Run it against `::1` to prove the default bind is a real
dual-stack listener, or against a global address (with --allow-remote and an
out-of-band code) to prove the LAN path.

A non-loopback bind authenticates /api/*, and /api/device refuses any peer
that is not loopback, so the remote case cannot read the single-use code the
way the loopback case does. Pass --long-term-code instead: the probe writes
that code into the settings file it owns before the core starts, then presents
it as the session token. Without a value it seeds a random one, so a global
address can be exercised unattended. --code stays for an operator who already
knows the host's code.

Usage:
    ipv6_probe.py --core build/molink-core --workdir /tmp/v6 --host ::1
    ipv6_probe.py --core build/molink-core --workdir /tmp/v6 \
        --bind :: --host 127.0.0.1 --allow-remote --long-term-code
    ipv6_probe.py --core build/molink-core --workdir /tmp/v6 \
        --host 240e:370:502:43c1:da43:aeff:fe51:21fc --allow-remote \
        --api-token SECRET --long-term-code
    ipv6_probe.py --self-test

Exit code is non-zero as soon as one assertion fails.

The viewer is a protocol client on `/ws/session` (no browser), so it rides the
plain WebSocket. The probe reads the host diagnostic log for the carrier the
session actually used, prints `  transport websocket|webtransport` in the
summary and fails when the log recorded no session at all -- a report that
does not say which path it exercised cannot be read as coverage of either.
`--self-test` checks the carrier readings on synthetic input without a host.
"""
import argparse
import asyncio
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))

from drag_probe import host_log_lines, host_session_seen, session_transport  # noqa: E402 - sys.path above


def free_port_base() -> int:
    with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as probe:
        probe.bind(("::1", 0))
        return probe.getsockname()[1]


def authority(host: str, port: int) -> str:
    """host:port as it appears in a URL — IPv6 literals need brackets."""
    literal = f"[{host}]" if ":" in host else host
    return f"{literal}:{port}"


def http_json(host: str, port: int, path: str, timeout: float = 5.0,
              token: str = ""):
    request = urllib.request.Request(f"http://{authority(host, port)}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_for_host(host: str, port: int, deadline: float):
    while time.time() < deadline:
        try:
            return http_json(host, port, "/healthz", timeout=1.0)
        except Exception:
            time.sleep(0.2)
    return None


def listeners(port: int) -> str:
    out = subprocess.run(["ss", "-ltnH", f"sport = :{port}"],
                         capture_output=True, text=True).stdout.strip()
    return " | ".join(line.split()[3] for line in out.splitlines()
                      if len(line.split()) > 3)


async def desktop_session(host: str, port: int, code: str, timeout: float,
                          api_token: str = "") -> dict:
    import websockets

    result = {"welcome": False, "frames": 0, "bytes": 0, "error": None,
              "channels": {}, "backend": ""}
    url = f"ws://{authority(host, port)}/ws/session?token={code}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello", "name": "ipv6-probe", "intent": "desktop",
            "video_push": True, "tile_deflate": True,
        }))
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                result["frames"] += 1
                result["bytes"] += len(message)
                if result["frames"] >= 3:
                    break
                continue
            try:
                data = json.loads(message)
            except ValueError:
                continue
            kind = data.get("type")
            if kind == "welcome":
                result["welcome"] = True
                result["channels"] = data.get("channels") or {}
            elif kind == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
        if result["frames"]:
            # The capture backend is only reported while a session is running.
            try:
                state = http_json(host, port, "/api/state", token=api_token)
                result["backend"] = (state.get("capture") or {}).get("backend") or ""
            except Exception:
                pass
        if result["error"] is None:
            # An input event must be accepted, not answered with an error.
            await ws.send(json.dumps({
                "type": "input",
                "events": [{"k": "move", "x": 0.1, "y": 0.1}],
            }))
            try:
                tail = await asyncio.wait_for(ws.recv(), timeout=3)
                if isinstance(tail, str):
                    data = json.loads(tail)
                    if data.get("type") == "error":
                        result["error"] = (f"input: {data.get('code')} "
                                           f"{data.get('message')}")
            except asyncio.TimeoutError:
                pass
    return result


def transport_problem(carrier: str | None) -> str | None:
    """The verdict on the recorded carrier; None when it was named."""
    if carrier in ("websocket", "webtransport"):
        return None
    return ("no transport carrier was recorded "
            "(the host log has no session.connect/session.open; expected "
            "websocket or webtransport)")


def self_test() -> int:
    """The carrier readings, on synthetic input (no host, no IPv6)."""
    failures = 0

    def expect(condition: bool, name: str) -> None:
        nonlocal failures
        if condition:
            print(f"  ok: {name}")
        else:
            failures += 1
            print(f"SELF-TEST FAILED: {name}")

    session_lines = [
        "2026-12-20T08:00:00.000+08:00 INFO session.connect peer=::1 "
        "port=44372 proto=websocket path=direct",
        "2026-12-20T08:00:00.010+08:00 INFO session.open peer=::1 "
        "intent=desktop session_id=WS0000000001",
    ]
    expect(session_transport(session_lines) == "websocket",
           "WebSocket-only log")
    expect(session_transport(session_lines + [
        "2026-12-20T08:00:01.000+08:00 INFO session.connect peer=::1 "
        "port=44373 proto=webtransport path=direct"]) == "webtransport",
        "a WebTransport session.connect changes the carrier")
    expect(transport_problem("websocket") is None
           and transport_problem("webtransport") is None,
           "a recorded carrier is accepted")
    expect(transport_problem(None) is not None, "a missing carrier is refused")
    expect(transport_problem("unknown") is not None,
           "an unknown carrier is refused")
    with tempfile.TemporaryDirectory(prefix="ipv6-selftest-") as tmp:
        empty = Path(tmp) / "empty"
        empty.mkdir()
        (empty / "molink-2026-12-20.log").write_text("INFO app.start\n")
        seen = Path(tmp) / "seen"
        seen.mkdir()
        (seen / "molink-2026-12-20.log").write_text(
            "\n".join(session_lines) + "\n")
        expect(not host_session_seen(empty),
               "a log without session lines has no carrier")
        expect(host_session_seen(seen),
               "a log with a session.connect has a carrier")
    expect(authority("::1", 41071) == "[::1]:41071",
           "an IPv6 literal is bracketed in the URL authority")
    expect(authority("127.0.0.1", 41071) == "127.0.0.1:41071",
           "an IPv4 address is left as it is")

    print(f"self-test: {'PASS' if failures == 0 else 'FAIL'} ({failures} failed)")
    return 0 if failures == 0 else 1


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", help="molink-core binary")
    parser.add_argument("--workdir")
    parser.add_argument("--host",
                        help="address the viewer dials (::1 or a global IPv6)")
    parser.add_argument("--bind", default="",
                        help="address the core binds; defaults to --host. "
                             "--bind :: with --host 127.0.0.1 proves a "
                             "dual-stack listener still serves IPv4.")
    parser.add_argument("--allow-remote", action="store_true",
                        help="needed when the core binds a non-loopback address")
    parser.add_argument("--api-token", default="",
                        help="/api/* bearer token for a non-loopback bind")
    parser.add_argument("--code", default="",
                        help="verification code, for a non-loopback bind where "
                             "/api/device refuses")
    parser.add_argument("--long-term-code", nargs="?", const="", default=None,
                        metavar="CODE",
                        help="seed the settings file with this long-term code "
                             "and present it as the session token; without a "
                             "value a random one is generated. A non-loopback "
                             "bind needs this because /api/device refuses.")
    parser.add_argument("--timeout", type=float, default=25.0)
    parser.add_argument("--self-test", action="store_true",
                        help="check the carrier readings on synthetic input "
                             "without a host")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.core or not args.workdir or not args.host:
        parser.error("--core, --workdir and --host are required unless "
                     "--self-test is given")

    long_term = args.long_term_code
    if long_term == "":
        long_term = "ipv6-" + secrets.token_urlsafe(12)
    if long_term is not None:
        if not 8 <= len(long_term) <= 128 or any(
                ch.isspace() or ord(ch) < 0x20 for ch in long_term):
            parser.error("--long-term-code must be 8..128 characters "
                         "without spaces or control characters")

    shutil.rmtree(args.workdir, ignore_errors=True)
    os.makedirs(args.workdir, exist_ok=True)
    with open(os.path.join(args.workdir, "settings"), "w",
              encoding="ascii") as settings:
        settings.write("allow_remote_access=1\nallow_web_client=1\n"
                       "terminal_enabled=1\ndiag_logs_enabled=1\n")
        if long_term is not None:
            settings.write(f"long_term_code={long_term}\n")

    port = free_port_base()
    argv = [args.core, "--host", args.bind or args.host, "--port", str(port),
            "--quic-port", str(port + 1), "--tcp-data-port", str(port + 2),
            "--udp-port", str(port + 3), "--http3-port", str(port + 4),
            "--no-capture", "--no-clipboard"]
    if args.allow_remote:
        argv.append("--allow-remote")
    if args.api_token:
        argv += ["--token", args.api_token]
    logs_dir = os.path.join(args.workdir, "logs")
    os.makedirs(logs_dir, exist_ok=True)
    env = dict(os.environ, MOLINK_CONFIG_DIR=args.workdir,
               MOLINK_DIAG_LOG_DIR=logs_dir)
    log_path = os.path.join(args.workdir, "core.log")
    failures = []

    def check(ok: bool, message: str) -> bool:
        print(("ok: " if ok else "FAIL: ") + message)
        if not ok:
            failures.append(message)
        return ok

    with open(log_path, "wb") as log:
        core = subprocess.Popen(argv, env=env, stdout=log,
                                stderr=subprocess.STDOUT)
        try:
            health = wait_for_host(args.host, port, time.time() + 20)
            check(health is not None and health.get("status") == "ok",
                  f"http://{authority(args.host, port)}/healthz answers "
                  f"(version={(health or {}).get('version')})")
            if health is None:
                with open(log_path, encoding="utf-8", errors="replace") as fh:
                    print(fh.read()[-2000:])
                return 1
            print(f"note: listening sockets: {listeners(port)}")
            if args.code:
                code = args.code
                print("note: using the out-of-band verification code")
            elif long_term is not None:
                code = long_term
                print("note: using the seeded long-term code "
                      f"({len(code)} characters)")
            else:
                device = http_json(args.host, port, "/api/device",
                                   token=args.api_token)
                code = (device.get("code") or {}).get("value", "")
                check(bool(code), "host handed out a verification code")
            if not check(bool(code), "the probe has a code to present"):
                return 1
            session = asyncio.run(desktop_session(
                args.host, port, code, args.timeout, args.api_token))
            check(session["error"] is None,
                  f"desktop session through {args.host} has no host error "
                  f"({session['error']})")
            check(session["welcome"],
                  f"desktop session through {args.host} received a welcome")
            check(session["frames"] > 0,
                  f"desktop session through {args.host} received frames "
                  f"({session['frames']} frames, {session['bytes']} bytes, "
                  f"backend={session['backend'] or 'unreported'})")
        finally:
            core.terminate()
            try:
                core.wait(timeout=10)
            except subprocess.TimeoutExpired:
                core.kill()
    print(f"note: core log {log_path}")
    logs_path = Path(logs_dir)
    carrier = (session_transport(host_log_lines(logs_path))
               if host_session_seen(logs_path) else None)
    print(f"  transport {carrier or 'unknown'}")
    problem = transport_problem(carrier)
    if problem is not None:
        check(False, problem)
    else:
        check(True, f"the host log recorded the carrier ({carrier})")
    if failures:
        print(f"FAILED: {len(failures)} check(s)")
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
