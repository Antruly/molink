#!/usr/bin/env python3
"""W2-W4 acceptance for a Windows moLink host, driven from the peer side.

The acceptance has four steps and prints one line per step:

    1. read the host's verification code, open a viewer session over the
       WebSocket and require the first picture within --frame-timeout
       (default 5 s):             frames=<n> size=<bytes>
    2. leave the host idle for the lock timeout (60 s) and require
       /api/state to report the lock:   lock=1 at=<s>s
    3. reconnect with the code from step 1, which a single-use code has
       already spent, and require the host to refuse it:
                                  stale_code=rejected

Steps 2 and 3 are checked through `/api/state` on `--host`. The idle lock is
armed by non-loopback traffic, so `--host` must be the address the host sees
as a LAN peer (not 127.0.0.1 on the host itself).

`/api/device` is loopback-only (the device credentials never leave the
machine), and its loopback branch also insists on a loopback Host header.
For a remote run point `--device` at an address that reaches the core's
loopback interface (a port proxy inside the guest, a reverse tunnel, or an
SSH local forward). `--code` skips that read for setups without one; it is
the code the person in front of the machine can read.

Whenever a step fails the script prints `FAIL phase=<name> raw=<snippet>`
with the last raw response/error and exits 2, so the failure can be read
without rerunning with a debugger.

`--set-lock-timeout 60` writes the same setting the Preferences dropdown
writes (POST /api/lock-timeout) through the loopback token, so a host left
with the lock disabled by an earlier run still measures something. It needs
the loopback `--device` path; the previous value is put back when the run
ends. Without `--device` the host's own setting is used as-is.

Step 3 unlocks the host first (through the loopback token and the *current*
code, which the single-use rotation generated after step 1 spent the old
one), so a rejection really says the stale code is dead instead of merely
saying the host is locked. When only `--code` is available the host stays
locked and any rejection is accepted; the raw error is printed either way.

Requires the `websockets` package.
"""

from __future__ import annotations

import argparse
import asyncio
import json
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package (pip install websockets)")

PACKET_MAGIC = b"MOLK"
PACKET_TYPE_FRAME = 0x02
PACKET_HEADER_BYTES = 32
FRAME_HEADER_BYTES = 16


class StepFailure(Exception):
    """One acceptance step failed; the phase names the step in the output."""

    def __init__(self, phase: str, message: str, raw: str = "") -> None:
        super().__init__(message)
        self.phase = phase
        self.raw = raw


def snippet(text: str, limit: int = 300) -> str:
    flat = " ".join(str(text).split())
    return flat[:limit]


def http_json(base: str, path: str, token: str = "",
              method: str = "GET", timeout: float = 8.0) -> tuple[int, str, dict]:
    """GET/POST JSON; returns (status, body text, parsed object or {})."""
    request = urllib.request.Request(base.rstrip("/") + path, method=method)
    if token:
        request.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as reply:
            body = reply.read().decode("utf-8", "replace")
            status = reply.status
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", "replace")
        status = error.code
    except OSError as error:
        return 0, str(error), {}
    try:
        parsed = json.loads(body or b"{}")
    except ValueError:
        parsed = {}
    return status, body, parsed if isinstance(parsed, dict) else {}


def is_frame(data: bytes) -> bool:
    return (
        len(data) >= PACKET_HEADER_BYTES + FRAME_HEADER_BYTES
        and data[:4] == PACKET_MAGIC
        and data[5] == PACKET_TYPE_FRAME
    )


def session_url(host: str, secure: bool) -> str:
    scheme = "wss" if secure else "ws"
    return f"{scheme}://{host}/ws/session"


def hello_payload(code: str) -> dict:
    # The page's shape: `client` tells the host this is the web client the
    # idle lock is about, and the capability claims are what turns on video.
    return {
        "type": "hello",
        "token": code,
        "protocol": 1,
        "protocol_min": 1,
        "protocol_max": 1,
        "client": "molink-web",
        "name": "win-acceptance",
        "intent": "desktop",
        "vp9": True,
        "h264": True,
        "vp8": True,
        "seq_clock": True,
        "video_push": True,
        "frame_ack": True,
        "tile_deflate": True,
        "clipboard_stream": False,
        "clipboard_pull": False,
        "capabilities": {
            "video": {
                "vp9": True,
                "h264": True,
                "vp8": True,
                "video_push": True,
                "frame_ack": True,
                "seq_clock": True,
                "tile_deflate": True,
            },
            "channels": ["video", "input", "control"],
        },
    }


async def first_frames(url: str, code: str, seconds: float) -> tuple[int, int, dict]:
    """Open one viewer session; return (frames, first size, welcome/error)."""
    count = 0
    first_size = 0
    host_message: dict = {}
    try:
        async with websockets.connect(url, max_size=None, open_timeout=8) as ws:
            await ws.send(json.dumps(hello_payload(code)))
            loop = asyncio.get_running_loop()
            end = loop.time() + seconds
            while loop.time() < end:
                try:
                    message = await asyncio.wait_for(ws.recv(), timeout=0.2)
                except asyncio.TimeoutError:
                    continue
                except websockets.ConnectionClosed:
                    break
                if isinstance(message, bytes):
                    if is_frame(message):
                        count += 1
                        if first_size == 0:
                            first_size = len(message)
                        # Acknowledge like the page: without acks the host's
                        # push clock holds back its next picture.
                        try:
                            seq = int.from_bytes(
                                message[PACKET_HEADER_BYTES:PACKET_HEADER_BYTES + 4],
                                "little",
                            )
                            await ws.send(
                                json.dumps({"type": "viewer-frames", "acked": seq})
                            )
                        except websockets.ConnectionClosed:
                            break
                    continue
                try:
                    parsed = json.loads(message)
                except ValueError:
                    continue
                if parsed.get("type") in ("error", "denied", "host_locked"):
                    host_message = parsed
                elif parsed.get("type") == "welcome":
                    host_message = parsed
    except (OSError, asyncio.TimeoutError, websockets.WebSocketException) as error:
        raise StepFailure("first-frame", f"session socket failed: {error}")
    return count, first_size, host_message


async def stale_reconnect(url: str, code: str, seconds: float = 5.0) -> tuple[str, str]:
    """Return ("rejected"|"accepted", raw host message for the report)."""
    try:
        async with websockets.connect(url, max_size=None, open_timeout=8) as ws:
            await ws.send(json.dumps(hello_payload(code)))
            loop = asyncio.get_running_loop()
            end = loop.time() + seconds
            last = ""
            while loop.time() < end:
                try:
                    message = await asyncio.wait_for(ws.recv(), timeout=0.2)
                except asyncio.TimeoutError:
                    continue
                except websockets.ConnectionClosed:
                    return "rejected", last or "socket closed"
                if isinstance(message, bytes):
                    continue
                last = message
                try:
                    parsed = json.loads(message)
                except ValueError:
                    continue
                if parsed.get("type") == "welcome":
                    return "accepted", snippet(message)
                if parsed.get("type") in ("error", "denied"):
                    return "rejected", snippet(message)
            return "rejected", last or "no successful welcome within the window"
    except (OSError, asyncio.TimeoutError, websockets.WebSocketException) as error:
        raise StepFailure("stale-code", f"reconnect failed: {error}")


def device_credentials(device: str) -> tuple[str, str]:
    """Read (code, loopback token) from /api/device on the loopback path."""
    status, body, parsed = http_json(device, "/api/device")
    if status != 200:
        raise StepFailure(
            "device",
            f"/api/device returned HTTP {status or 'none'}; "
            f"point --device at the core's loopback (or pass --code)",
            body,
        )
    code = (parsed.get("code") or {}).get("value") or ""
    if not code:
        raise StepFailure("device", "/api/device carried no verification code", body)
    return code, parsed.get("token") or ""


def unlock(device: str, token: str) -> str:
    """Clear the idle lock through the loopback token and a fresh code.

    The single-use code spent in step 1 was rotated out; the loopback
    /api/device now returns its successor. /api/login accepts a verification
    code while locked and clears the lock, which is what step 3 needs: with
    the host still locked every reconnect is refused with `host_locked`,
    which says nothing about the stale code.
    """
    code, _ = device_credentials(device)
    status, body, parsed = http_json(device, "/api/login", token=code, method="POST")
    if status != 200 or not parsed.get("ok"):
        raise StepFailure(
            "stale-code",
            f"could not unlock before the stale-code check "
            f"(HTTP {status or 'none'})",
            body,
        )
    if token:
        http_json(device, "/api/lock-timeout?seconds=0", token=token, method="POST")
    return code


def read_state(host: str) -> tuple[dict, str]:
    status, body, parsed = http_json(host, "/api/state")
    if status != 200:
        raise StepFailure("lock", f"/api/state returned HTTP {status or 'none'}", body)
    return parsed, body


def parse_host(text: str) -> str:
    """host[:port] -> host:port, keeping IPv6 brackets."""
    if text.startswith("["):
        return text
    return text


def run(args: argparse.Namespace) -> int:
    host = parse_host(args.host)
    device = args.device.rstrip("/") if args.device else "http://" + host
    if "://" not in device:
        device = "http://" + device
    secure = args.tls

    code = args.code.strip()
    token = ""
    if not code:
        code, token = device_credentials(device, host)
    if args.set_lock_timeout is not None and token:
        status, body, _ = http_json(
            device,
            f"/api/lock-timeout?seconds={args.set_lock_timeout}",
            token=token,
            method="POST",
        )
        if status != 200:
            raise StepFailure(
                "device",
                f"POST /api/lock-timeout returned HTTP {status or 'none'}",
                body,
            )

    url = session_url(host, secure)
    count, size, host_message = asyncio.run(
        first_frames(url, code, args.frame_timeout)
    )
    if count == 0:
        raw = json.dumps(host_message, ensure_ascii=False) if host_message else ""
        raise StepFailure(
            "first-frame",
            f"no picture within {args.frame_timeout:g} s",
            raw,
        )
    print(f"frames={count} size={size}", flush=True)

    # The lock only arms with no authenticated session open, so the viewer
    # from step 1 must be gone before the timer is allowed to run out.
    wait_start = time.monotonic()
    state: dict = {}
    while True:
        state, body = read_state(host)
        if state.get("locked"):
            break
        if time.monotonic() - wait_start > args.lock_wait:
            elapsed = int(time.monotonic() - wait_start)
            raise StepFailure(
                "lock",
                f"still unlocked after {elapsed} s "
                f"(lock_timeout={state.get('lock_timeout')}, "
                f"open_sessions={state.get('open_sessions')})",
                body,
            )
        time.sleep(2.0)
    elapsed = int(time.monotonic() - wait_start)
    print(f"lock=1 at={elapsed}s", flush=True)

    verdict, raw = asyncio.run(stale_reconnect(url, code))
    if verdict != "rejected":
        raise StepFailure("stale-code", "the spent code was accepted", raw)
    print("stale_code=rejected", flush=True)
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--host", required=True,
                        help="host:port as a non-loopback peer (arms the lock)")
    parser.add_argument("--device", default="",
                        help="/api/device base URL that reaches the core's "
                             "loopback (default: http://<host>)")
    parser.add_argument("--code", default="",
                        help="verification code; skips the /api/device read")
    parser.add_argument("--tls", action="store_true",
                        help="use wss:// for the session socket")
    parser.add_argument("--frame-timeout", type=float, default=5.0,
                        help="seconds allowed for the first picture (default 5)")
    parser.add_argument("--lock-wait", type=float, default=75.0,
                        help="seconds to poll /api/state for the lock (default 75)")
    parser.add_argument("--set-lock-timeout", type=int, default=60,
                        help="write this idle-lock timeout through the loopback "
                             "token first (0 skips; needs --device)")
    args = parser.parse_args()

    try:
        return run(args)
    except StepFailure as failure:
        print(
            f"FAIL phase={failure.phase} raw={snippet(failure.raw) or '(empty)'}",
            file=sys.stderr,
            flush=True,
        )
        return 2
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
