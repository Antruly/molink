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

A welcome document alone only proves the handshake. Each session therefore
pulls frames for up to `--media-seconds` (default 4 s) and must receive at
least one FRAME packet that carries tiles. The host answers a pull with a
0-tile frame when nothing on screen changed, so the probe counts only frames
with a picture, and reports the codec, the screen size and the packet size it
saw.

Usage:
    python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6
    python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6 \
        --lan-host auto

Exit code is 1 if an address family fails, if the welcome message carries no
`channels` map, if a session delivers no frame with tiles inside the window,
or if `--lan-host` was requested and no global IPv6 exists.
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time
import urllib.request

HOSTS = (("ipv6", "::1"), ("ipv4", "127.0.0.1"))

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16

# codec enum, backend/src/protocol/frame_packet.h. Only the ones a viewer is
# likely to be handed are named; anything newer prints its number.
CODEC_NAMES = {
    1: "bgra", 2: "png", 3: "h264", 4: "av1", 5: "deflate-bgra", 6: "rgb24",
    7: "rgb565", 8: "deflate-rgb24", 9: "deflate-rgb565", 10: "gray8",
    11: "deflate-gray8", 12: "av1-stream", 13: "jpeg", 14: "h264-stream",
    15: "vp8-stream", 16: "vp9-stream",
}


def frame_shape(packet: bytes) -> dict | None:
    """Body header of a FRAME packet, or None when this is not one.

    Layout: the 32-byte "MOLK" packet header, then the FRAME body header
    (frame_seq, tile_count, codec, flags, screen_w, screen_h, tile_w, tile_h).
    A frame with zero tiles is the host's "nothing changed since your last
    pull" answer and carries no picture, so callers must look at `tiles`.
    """
    if len(packet) < PACKET_HEADER_BYTES + FRAME_HEADER_BYTES:
        return None
    if packet[:4] != PACKET_MAGIC or packet[5] != PACKET_TYPE_FRAME:
        return None
    (seq, tiles, codec, flags, width, height, tile_w,
     tile_h) = struct.unpack_from("<IHBBHHHH", packet, PACKET_HEADER_BYTES)
    return {
        "seq": seq,
        "tiles": tiles,
        "codec": CODEC_NAMES.get(codec, str(codec)),
        "keyframe": bool(flags & 0x01),
        "width": width,
        "height": height,
        "tile_w": tile_w,
        "tile_h": tile_h,
        "bytes": len(packet),
    }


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


async def session_media(host: str, port: int, token: str, seconds: float,
                        fps: float = 30.0) -> dict:
    """Open a session, pull frames, and return what actually arrived.

    The hello is the desktop one a viewer sends. Pulling instead of asking for
    `video_push` keeps this check valid for every client build: a pull is
    answered even when the host has nothing new (a 0-tile frame), so the loop
    ends early only after it has seen three frames that carry tiles.
    """
    import websockets

    url = f"ws://{authority(host, port)}/ws/session?token={token}"
    interval = 1.0 / fps
    deadline = time.time() + seconds
    welcome: dict | None = None
    pictures = 0
    picture_bytes = 0
    queries = 0
    first: dict | None = None
    async with websockets.connect(url, open_timeout=5, max_size=None) as ws:
        await ws.send(json.dumps({
            "type": "hello", "name": "ipv6-lan-probe", "intent": "desktop",
        }))
        while time.time() < deadline:
            await ws.send(json.dumps({"type": "request-frame"}))
            queries += 1
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=interval)
            except asyncio.TimeoutError:
                message = None
            if isinstance(message, (bytes, bytearray)):
                shape = frame_shape(bytes(message))
                if shape and shape["tiles"] > 0:
                    pictures += 1
                    picture_bytes += shape["bytes"]
                    if first is None:
                        first = shape
                    if pictures >= 3:
                        break
                continue
            if message is None:
                continue
            try:
                document = json.loads(message)
            except ValueError:
                continue
            if document.get("type") == "welcome":
                welcome = document
            elif document.get("type") == "error":
                raise RuntimeError(
                    f"{document.get('code')}: {document.get('message')}")
    if welcome is None:
        raise TimeoutError(f"no welcome within {seconds:.0f}s")
    return {
        "welcome": welcome,
        "pictures": pictures,
        "picture_bytes": picture_bytes,
        "queries": queries,
        "first": first,
    }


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
    parser.add_argument("--media-seconds", type=float, default=4.0,
                        help="seconds each session may take to deliver frames")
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
                    report = asyncio.run(session_media(
                        host, port, token, args.media_seconds))
                except (OSError, RuntimeError, TimeoutError,
                        asyncio.TimeoutError) as exc:
                    print(f"{family} FAIL: {type(exc).__name__}: {exc}")
                    failures.append(family)
                    return
                welcome = report["welcome"]
                if not isinstance(welcome.get("channels"), dict):
                    print(f"{family} FAIL: welcome has no channels field")
                    failures.append(family)
                    return
                first = report["first"]
                if first is None:
                    print(f"{family} FAIL: session carried no frame with tiles "
                          f"in {args.media_seconds:.0f}s "
                          f"({report['queries']} pulls answered with 0 tiles)")
                    failures.append(family)
                    return
                print(f"{family} ok  ws://{authority(host, port)}/ws/session "
                      f"channels={','.join(sorted(welcome['channels']))} "
                      f"frames={report['pictures']} "
                      f"bytes={report['picture_bytes']} "
                      f"{first['width']}x{first['height']} {first['codec']} "
                      f"key={int(first['keyframe'])} "
                      f"tile={first['tile_w']}x{first['tile_h']}")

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
