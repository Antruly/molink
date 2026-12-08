#!/usr/bin/env python3
"""Prove a moLink core serves a LAN viewer over IPv6 *and* IPv4 on one socket.

The core binds `::` by default. On Linux that is a dual-stack listener with
`IPV6_V6ONLY` off, so the same port answers both `[::1]` and `127.0.0.1`.
This probe starts a core on a scratch workdir and opens the real session
endpoint (`/ws/session`) twice, once per address family, sending the same
desktop `hello` a viewer sends. A pass prints exactly one `ipv6 ok` and one
`ipv4 ok` line, plus the host's own `listening on` line from its log.

The credential: `~/.config/molink/client_token` (and the per-workdir copy the
core writes) gates the *loopback web UI*, not the session socket. Presenting it
to `/ws/session` is answered with `host_locked`, so the probe reads the
loopback-only session token from `/api/device` instead and reuses it for both
connections (it is not single-use; the verification code is).

Loopback alone does not prove a *LAN* viewer can connect: a non-loopback peer
is refused with `remote_access_disabled` until the host turns LAN access on.
`--lan-host auto` (or an explicit IPv6 literal) opens one more session through
this machine's own global address, which the kernel sources from the interface
— the host sees a non-loopback peer — and turns LAN access on only in the
scratch settings file this run writes. It never touches `~/.config/molink`.

Usage:
    python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6
    python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6 \
        --lan-host auto

Exit code is 1 if an address family fails, if the welcome message carries no
`channels` map, or if `--lan-host` was requested and no global IPv6 exists.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import shutil
import socket
import subprocess
import sys
import time
import urllib.request

HOSTS = (("ipv6", "::1"), ("ipv4", "127.0.0.1"))


def authority(host: str, port: int) -> str:
    """host:port as it appears in a URL — IPv6 literals need brackets."""
    return f"[{host}]:{port}" if ":" in host else f"{host}:{port}"


def http_json(host: str, port: int, path: str, timeout: float = 2.0) -> dict:
    with urllib.request.urlopen(
            f"http://{authority(host, port)}{path}", timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_health(port: int, deadline: float) -> dict | None:
    while time.time() < deadline:
        try:
            return http_json("127.0.0.1", port, "/healthz", timeout=1.0)
        except Exception:
            time.sleep(0.2)
    return None


def listening_line(log_path: str) -> str:
    """The host's own startup banner line, verbatim, for the report."""
    try:
        with open(log_path, encoding="utf-8", errors="replace") as log:
            for line in log:
                if "listening on" in line:
                    return line.rstrip("\n")
    except OSError:
        pass
    return ""


def parse_global_ipv6(text: str) -> str | None:
    """First usable global address in `ip -6 addr show scope global` output.

    A host can carry several: the obsoleted privacy address is still printed
    but flagged `deprecated`, and connecting through it can fail on a router
    that has already dropped the prefix, so prefer the live one.
    """
    candidates: list[str] = []
    deprecated: list[str] = []
    for line in text.splitlines():
        fields = line.split()
        if len(fields) < 2 or fields[0] != "inet6":
            continue
        address = fields[1].split("/")[0]
        if address.startswith("fe80"):
            continue
        (deprecated if "deprecated" in fields else candidates).append(address)
    ordered = candidates or deprecated
    return ordered[0] if ordered else None


def global_ipv6() -> str | None:
    """This machine's first global IPv6 address, for `--lan-host auto`."""
    try:
        result = subprocess.run(["ip", "-6", "addr", "show", "scope", "global"],
                                capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.SubprocessError):
        return None
    return parse_global_ipv6(result.stdout)


def peer_log_lines(log_path: str, address: str) -> list[str]:
    """Lines of the core log that name `address`, i.e. the peer it logged."""
    hits: list[str] = []
    try:
        with open(log_path, encoding="utf-8", errors="replace") as log:
            for line in log:
                if address in line:
                    hits.append(line.rstrip("\n"))
    except OSError:
        pass
    return hits


async def session_welcome(host: str, port: int, token: str,
                          timeout: float = 10.0) -> dict:
    """Send a desktop hello and return the welcome document."""
    import websockets

    url = f"ws://{authority(host, port)}/ws/session?token={token}"
    deadline = time.time() + timeout
    async with websockets.connect(url, open_timeout=5, max_size=None) as ws:
        await ws.send(json.dumps({
            "type": "hello", "name": "ipv6-lan-probe", "intent": "desktop",
        }))
        while time.time() < deadline:
            remaining = max(0.2, deadline - time.time())
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=remaining)
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue  # frames may precede the welcome; not our concern
            try:
                data = json.loads(message)
            except ValueError:
                continue
            if data.get("type") == "welcome":
                return data
            if data.get("type") == "error":
                raise RuntimeError(
                    f"{data.get('code')}: {data.get('message')}")
    raise TimeoutError(f"no welcome within {timeout:.0f}s")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Prove one core port serves an IPv6 and an IPv4 viewer.")
    parser.add_argument("--core", required=True, help="molink-core binary")
    parser.add_argument("--workdir", required=True,
                        help="scratch config dir; wiped before the run")
    parser.add_argument("--port", type=int, default=40971,
                        help="web/API/WS port (default 40971)")
    parser.add_argument("--lan-host", default="",
                        help="also open one session through this non-loopback "
                             "IPv6 literal, or 'auto' for this machine's first "
                             "global address")
    parser.add_argument("--timeout", type=float, default=20.0,
                        help="seconds to wait for the core to answer /healthz")
    args = parser.parse_args()

    if not socket.has_ipv6:
        print("FAIL: this Python has no IPv6 support")
        return 1

    shutil.rmtree(args.workdir, ignore_errors=True)
    os.makedirs(args.workdir, exist_ok=True)
    port = args.port
    lan_host = args.lan_host
    if lan_host == "auto":
        lan_host = global_ipv6() or ""
        if not lan_host:
            print("FAIL: --lan-host auto found no global IPv6 on this machine")
            return 1
    # Keep the auxiliary listeners next to the chosen port so a probe run
    # cannot collide with a real core on the defaults.
    argv = [args.core, "--port", str(port),
            "--quic-port", str(port + 1), "--tcp-data-port", str(port + 2),
            "--udp-port", str(port + 3), "--http3-port", str(port + 4),
            "--no-capture", "--no-clipboard"]
    if lan_host:
        # A non-loopback viewer is answered `remote_access_disabled` until the
        # host switches LAN access on. The probe flips it only in this scratch
        # settings file, never in ~/.config/molink, and asks the core to accept
        # the wildcard listener explicitly.
        with open(os.path.join(args.workdir, "settings"), "w",
                  encoding="utf-8") as settings:
            settings.write("allow_remote_access=1\n")
        argv.append("--allow-remote")
    log_path = os.path.join(args.workdir, "core.log")
    env = dict(os.environ, MOLINK_CONFIG_DIR=args.workdir)
    failures: list[str] = []

    with open(log_path, "wb") as log:
        core = subprocess.Popen(argv, env=env, stdout=log,
                                stderr=subprocess.STDOUT)
        try:
            health = wait_health(port, time.time() + args.timeout)
            if health is None:
                print("FAIL: core did not answer /healthz on 127.0.0.1:"
                      f"{port}")
                with open(log_path, encoding="utf-8",
                          errors="replace") as fh:
                    print(fh.read()[-2000:])
                return 1
            banner = listening_line(log_path)
            print(f"core: {banner or '(no listening line in log)'}")
            print(f"health: version={health.get('version')} "
                  f"status={health.get('status')}")

            # Loopback /api/device is exempt from the UI gate and hands back
            # the session token. The client_token in the same reply is only
            # the UI gate; /ws/session rejects it.
            device = http_json("127.0.0.1", port, "/api/device")
            token = device.get("token") or ""
            if not token:
                token = (device.get("code") or {}).get("value", "")
                print("note: falling back to the single-use verification code")
            if not token:
                print("FAIL: /api/device returned no session credential")
                return 1

            def try_session(family: str, host: str) -> None:
                try:
                    welcome = asyncio.run(
                        session_welcome(host, port, token))
                except (OSError, RuntimeError, TimeoutError,
                        asyncio.TimeoutError) as exc:
                    print(f"{family} FAIL: {type(exc).__name__}: {exc}")
                    failures.append(family)
                    return
                if not isinstance(welcome.get("channels"), dict):
                    print(f"{family} FAIL: welcome has no channels field")
                    failures.append(family)
                    return
                print(f"{family} ok  ws://{authority(host, port)}/ws/session "
                      f"channels={','.join(sorted(welcome['channels']))}")

            for family, host in HOSTS:
                try_session(family, host)
            if lan_host:
                # Connecting to our own global address leaves loopback: the
                # kernel sources the connection from the interface, so the
                # host sees a genuine LAN peer.
                try_session("lan", lan_host)
        finally:
            core.terminate()
            try:
                core.wait(timeout=10)
            except subprocess.TimeoutExpired:
                core.kill()
                core.wait()

    print(f"note: core log {log_path}")
    if lan_host:
        hits = peer_log_lines(log_path, lan_host)
        if hits:
            print(f"lan peer: {hits[0]}")
        else:
            print("lan note: the core log never names the peer address")
    if failures:
        print(f"FAILED: {', '.join(failures)}")
        if "lan" in failures:
            print(f"hint: LAN access needs allow_remote_access plus TCP {port} "
                  "open in the host firewall")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
