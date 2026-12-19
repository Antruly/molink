#!/usr/bin/env python3
"""Strict functional test of a moLink host, driven over the real protocol.

The suite starts a core, then does what a viewer does: a desktop session that
must produce frames and accept input, a terminal session that must run a
command and stream its output back, and a file listing over the loopback API.
Every step is an assertion; the exit code is non-zero as soon as one fails.

It is the same script on every platform, so CI can run it on Linux, on Windows
and against an Android client without a second implementation drifting away
from the first.

Usage:
    functional_suite.py --core build/molink-core --workdir /tmp/func \
        [--expect-desktop|--expect-synthetic] [--timeout 30]

--expect-desktop   capture must report a real backend and pixels must differ
                   from the synthetic pattern (a real desktop session).
--expect-synthetic capture may fall back to synthetic frames (headless runner);
                   frames are still required, pixel content is not asserted.
"""

import argparse
import asyncio
import hashlib
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from typing import Any

import websockets

FAILURES = []


def check(condition: bool, message: str) -> bool:
    if condition:
        print(f"ok: {message}")
        return True
    print(f"FAIL: {message}", file=sys.stderr)
    FAILURES.append(message)
    return False


def flatten_windows_pointer_curve():
    """Pins Windows' pointer curve to the linear mapping for one check.

    A relative step becomes a real pointer move through `SendInput`, which is
    the same call a physical mouse makes, so the host's "Enhance pointer
    precision" curve applies. That is the honest behaviour for a remote
    pointer (`windows_input.cpp` says so), but it makes "a 10% step moves the
    pointer by 10% of the display" impossible to assert on the runner's
    default curve. `pointerlock_probe.py` does the same thing for its
    displacement check; the saved curve is restored by the second half.
    Returns None on other platforms or when the setting cannot be flattened,
    and prints a warning so the report says which curve the numbers came from.
    """
    if sys.platform != "win32":
        return None
    import ctypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    user32.SystemParametersInfoW.argtypes = [
        ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p, ctypes.c_uint]
    user32.SystemParametersInfoW.restype = ctypes.c_int
    get_mouse, set_mouse = 0x0003, 0x0004
    get_speed, set_speed = 0x0070, 0x0071
    curve = (ctypes.c_int * 3)()
    speed = ctypes.c_int()
    if not user32.SystemParametersInfoW(get_mouse, 0, ctypes.byref(curve), 0):
        print("warning: could not read the pointer curve; the 10% step check "
              "keeps the host's acceleration", file=sys.stderr)
        return None
    if not user32.SystemParametersInfoW(get_speed, 0, ctypes.byref(speed), 0):
        print("warning: could not read the pointer speed; the 10% step check "
              "keeps the host's acceleration", file=sys.stderr)
        return None
    saved = (user32, (int(curve[0]), int(curve[1]), int(curve[2])),
             int(speed.value))
    flat = (ctypes.c_int * 3)(0, 0, 0)
    ok = bool(user32.SystemParametersInfoW(set_mouse, 0, ctypes.byref(flat), 0))
    ok = ok and bool(user32.SystemParametersInfoW(
        set_speed, 0, ctypes.c_void_p(10), 0))
    if not ok:
        print("warning: could not flatten the pointer curve; the 10% step "
              "check keeps the host's acceleration", file=sys.stderr)
        restore_windows_pointer_curve(saved)
        return None
    print("note: Windows pointer curve flattened for the 10% step check "
          "(restored afterwards)")
    return saved


def restore_windows_pointer_curve(saved) -> None:
    """Undoes `flatten_windows_pointer_curve`; no-op elsewhere."""
    if saved is None:
        return
    user32, curve_values, speed = saved
    import ctypes

    curve = (ctypes.c_int * 3)(*curve_values)
    user32.SystemParametersInfoW(0x0004, 0, ctypes.byref(curve), 0)
    user32.SystemParametersInfoW(0x0071, 0, ctypes.c_void_p(speed), 0)


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def http_json(port: int, path: str, timeout: float = 5.0, token: str = ""):
    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_for_host(port: int, deadline: float) -> bool:
    while time.time() < deadline:
        try:
            http_json(port, "/healthz", timeout=1.0)
            return True
        except Exception:
            time.sleep(0.2)
    return False


def ipv6_loopback_available() -> bool:
    try:
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as probe:
            probe.bind(("::1", 0))
        return True
    except OSError:
        return False


def http_ok(url: str, timeout: float = 3.0) -> bool:
    try:
        with urllib.request.urlopen(url, timeout=timeout) as reply:
            return 200 <= reply.status < 300
    except Exception:
        return False


def start_core(core: str, workdir: str, port: int,
               extra_args: list[str] | None = None) -> subprocess.Popen:
    env = dict(os.environ)
    env["MOLINK_CONFIG_DIR"] = workdir
    env.setdefault("RUST_BACKTRACE", "1")
    args = [
        core,
        "--port", str(port),
        "--quic-port", str(port + 1),
        "--tcp-data-port", str(port + 2),
        "--udp-port", str(port + 3),
        "--http3-port", str(port + 4),
    ]
    if extra_args:
        args += list(extra_args)
    web_root = os.path.join(os.path.dirname(core), "web")
    if os.path.isdir(web_root):
        args += ["--web-root", web_root]
    log = open(os.path.join(workdir, "core.log"), "wb")
    return subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT)


async def welcome_of(port: int, token: str, timeout: float = 10.0) -> dict:
    """Only the welcome: what a viewer is told before any picture arrives."""
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional",
            "intent": "desktop",
        }))
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            try:
                data = json.loads(message)
            except Exception:
                continue
            if data.get("type") == "welcome":
                return data
            if data.get("type") == "error":
                return {"error": f"{data.get('code')}: {data.get('message')}"}
    return {}


def idle_counters(port: int, api_token: str):
    """Cumulative screen reads and skipped slots from /api/stats.

    Both come from the capture source, so they only grow: the delta across a
    window is the sampling the thread actually did, however the session's own
    window counters got reset in between.
    """
    try:
        stats = http_json(port, "/api/stats", token=api_token)
    except Exception:
        return None
    capture = stats.get("capture") or {}
    return {
        "reads": int(capture.get("full_grabs", 0)) +
                 int(capture.get("rect_grabs", 0)),
        "skips": int(capture.get("grab_skips", 0)),
        "damage": str(capture.get("damage", "")),
        "backend": str(capture.get("backend", "")),
    }


async def desktop_session(port: int, token: str, timeout: float,
                          api_token: str = "") -> dict:
    """A viewer session: welcome, then tiles, then an input round trip."""
    result = {"frames": 0, "welcome": False, "error": None, "bytes": 0,
              "backend": "", "session_token": "", "channels": {},
              "first_frame_ms": 0, "input_events": 0, "input_age_ms": 0,
              "egress_drops": None, "backlog_bytes": None,
              "control_backlog_bytes": None, "welcome_capture_note": "",
              "welcome_audio": None, "welcome_audio_note": "",
              "welcome_audio_backend": "",
              "idle_windows": []}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional",
            "intent": "desktop",
            "video_push": True,
            "clipboard_pull": True,
            "tile_deflate": True,
        }))
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=max(0.2, deadline - time.time()))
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
            except Exception:
                continue
            kind = data.get("type")
            if kind == "welcome":
                result["welcome"] = True
                result["session_token"] = data.get("session_token", "")
                result["channels"] = data.get("channels") or {}
                # The same reason /healthz carries for a non-native capture
                # path: the page's first-frame banner shows it, so the two
                # sources must agree, field for field.
                result["welcome_capture_note"] = data.get("capture_note", "")
                # Same idea for audio: a host without a loopback backend says
                # so in the welcome, with the reason /healthz gives.
                result["welcome_audio"] = data.get("audio")
                result["welcome_audio_note"] = data.get("audio_note", "")
                result["welcome_audio_backend"] = data.get("audio_backend", "")
            elif kind == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
        if result["frames"] > 0:
            # The capture backend is only reported while a session is running.
            try:
                state = http_json(port, "/api/state")
                result["backend"] = (state.get("capture") or {}).get("backend") or ""
            except Exception:
                result["backend"] = ""
            # Read the host's own connect-to-first-frame latency while this
            # session is still live; /api/stats drops it once the socket closes.
            try:
                stats = http_json(port, "/api/stats", token=api_token)
                # The liveness verdict is most meaningful here: this session is
                # a live desktop viewer, so the capture thread has to be awake
                # and reading. Sampled from the same reply as the latency.
                result["capture_state"] = (stats.get("pipeline") or {}).get("state")
                result["capture_active"] = (stats.get("capture") or {}).get("active")
                live = [s for s in stats.get("sessions", [])
                        if int(s.get("frames_sent", 0)) > 0]
                if live:
                    result["first_frame_ms"] = int(live[-1].get("first_frame_ms", 0))
                    # Per-session backpressure must be reported even when it
                    # is idle: 0 drops and a 0-byte backlog are answers, not
                    # missing data. A core that omits the keys cannot be
                    # distinguished from a healthy one, which is exactly the
                    # observability gap this checks for.
                    result["egress_drops"] = live[-1].get("egress_drops")
                    result["backlog_bytes"] = live[-1].get("backlog_bytes")
                    result["control_backlog_bytes"] = \
                        live[-1].get("control_backlog_bytes")
            except Exception:
                result["first_frame_ms"] = 0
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
                        result["error"] = f"input: {data.get('code')} {data.get('message')}"
            except asyncio.TimeoutError:
                pass
            # Read the host's own counter back while the session is still live:
            # this is what the panel shows, and it proves an injected event
            # reached the input path rather than only the socket.
            await asyncio.sleep(0.2)
            try:
                stats = http_json(port, "/api/stats", token=api_token)
                live = [s for s in stats.get("sessions", [])
                        if int(s.get("frames_sent", 0)) > 0]
                if live:
                    result["input_events"] = int(live[-1].get("input_events", 0))
                    result["input_age_ms"] = int(live[-1].get("input_age_ms", 0))
            except Exception:
                pass
            # What a still desktop costs. Two seconds of asking for nothing is
            # long enough for the loop to settle onto its idle cadence and
            # short enough that three windows still fit a CI budget; the worst
            # window is reported, the best one decides, so a single repaint on
            # the runner's own desktop does not fail the job.
            for _ in range(3):
                before = idle_counters(port, api_token)
                started = time.monotonic()
                while time.monotonic() - started < 2.0:
                    try:
                        await asyncio.wait_for(ws.recv(), timeout=0.5)
                    except asyncio.TimeoutError:
                        pass
                elapsed = time.monotonic() - started
                after = idle_counters(port, api_token)
                if before and after:
                    result["idle_windows"].append({
                        "seconds": elapsed,
                        "reads": after["reads"] - before["reads"],
                        "skips": after["skips"] - before["skips"],
                        "damage": after["damage"],
                        "backend": after["backend"],
                    })
    return result


async def capture_stats_probe(port: int, token: str, api_token: str,
                              timeout: float = 8.0) -> dict:
    """The once-a-second `capture-stats` a viewer receives, verdict included.

    A viewer cannot poll `/api/stats`, so the liveness verdict has to reach it on
    the socket it already holds. Before 0.12.325 the message named only the
    rate, and a picture frozen at the last frame looked the same as a still
    desktop. The host's own `/api/stats` answer is read while this socket is
    still open, so the two surfaces can be compared instead of assumed equal.
    """
    result: dict[str, Any] = {"state": None, "active": None, "fps": None,
                              "api_state": None, "error": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    try:
        async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
            await ws.send(json.dumps({
                "type": "hello",
                "name": "functional-capture-stats",
                "intent": "desktop",
                "video_push": True,
            }))
            deadline = time.time() + timeout
            while time.time() < deadline:
                try:
                    message = await asyncio.wait_for(
                        ws.recv(), timeout=max(0.2, deadline - time.time()))
                except asyncio.TimeoutError:
                    break
                if isinstance(message, (bytes, bytearray)):
                    continue
                try:
                    data = json.loads(message)
                except Exception:
                    continue
                if data.get("type") == "error":
                    result["error"] = f"{data.get('code')}: {data.get('message')}"
                    break
                if data.get("type") != "capture-stats":
                    continue
                result["fps"] = data.get("fps")
                result["active"] = data.get("active")
                result["state"] = data.get("state")
                break
            try:
                stats = http_json(port, "/api/stats", token=api_token)
                result["api_state"] = (stats.get("pipeline") or {}).get("state")
            except Exception:
                result["api_state"] = None
    except Exception as error:  # noqa: BLE001 - reported, not raised
        result["error"] = str(error)
    return result


async def reconnect_session(port: int, resume: str, timeout: float) -> dict:
    """A viewer that dropped comes back with its resume token.

    The measured interval is the M1 acceptance: from opening the socket to the
    first video frame, not merely to the welcome. A session that authenticates
    but leaves the viewer on a black screen has not recovered.
    """
    result = {"ms": 0.0, "welcome_ms": 0.0, "frames": 0, "welcome": False,
              "error": None, "channels": {}}
    # perf_counter, not monotonic: on Windows time.monotonic() is GetTickCount64
    # with a ~15.6 ms tick, so a reconnect that really took 3 ms reports exactly
    # 0.0 and the "first frame within 1.5 s" check below rejects a perfectly
    # healthy session. perf_counter uses QueryPerformanceCounter there.
    started = time.perf_counter()
    url = f"ws://127.0.0.1:{port}/ws/session?token={resume}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-reconnect",
            "intent": "desktop",
            "video_push": True,
            "channels": ["video"],
        }))
        deadline = started + timeout
        while time.perf_counter() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.perf_counter()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                result["frames"] += 1
                if result["frames"] == 1:
                    result["ms"] = (time.perf_counter() - started) * 1000
                    break
                continue
            data = json.loads(message)
            kind = data.get("type")
            if kind == "welcome":
                result["welcome"] = True
                result["welcome_ms"] = (time.perf_counter() - started) * 1000
                result["channels"] = data.get("channels") or {}
            elif kind == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
    if result["error"] is None and result["frames"] == 0:
        result["error"] = "reconnect produced no frame"
    return result


async def terminal_session(port: int, token: str, timeout: float) -> dict:
    """Open a shell, run one command and read its output back."""
    result = {"opened": False, "output": "", "error": None}
    url = f"ws://127.0.0.1:{port}/ws/terminal?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({"type": "term-open", "cols": 120, "rows": 40}))
        term_id = None
        deadline = time.time() + timeout
        while term_id is None and time.time() < deadline:
            message = await asyncio.wait_for(ws.recv(), timeout=max(0.2, deadline - time.time()))
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "term-opened":
                term_id = int(data.get("id", 0))
                result["opened"] = True
            elif data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                return result
        if term_id is None:
            result["error"] = "term-open timed out"
            return result
        # A literal marker, not shell arithmetic: the host may hand the
        # session cmd.exe on Windows and sh on Unix, and only `echo <word>`
        # means the same thing in both.
        command = "echo FUNC-TERM-42\r\n".encode()
        # A ConPTY needs a moment before its shell reads input; writing first
        # thing after term-opened loses the line on Windows.
        await asyncio.sleep(1.5)
        for _ in range(3):
            await ws.send(b"\x02" + struct.pack("<Q", term_id) + command)
            await asyncio.sleep(1.5)
            if "FUNC-TERM-42" in result["output"]:
                break
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            # Output frames are [0x01][u64 id][u64 seq][payload]; input frames
            # are [0x02][u64 id][payload], which is why the two offsets differ.
            if isinstance(message, (bytes, bytearray)) and len(message) >= 17 and message[0] == 0x01:
                result["output"] += message[17:].decode("utf-8", "replace")
                if "FUNC-TERM-42" in result["output"]:
                    break
    return result


def molk_terminal_input(term_id: int, data: bytes) -> bytes:
    """A TERMINAL_DATA packet: MOLK header + [0x02][u64 id][payload]."""
    body = b"\x02" + struct.pack("<Q", term_id) + data
    return struct.pack("<4sBBHIIQII", b"MOLK", 1, 0x1A, 0, 0, 0, 0, len(body),
                       0) + body


def molk_terminal_outputs(message: bytes):
    """Yield (id, seq, bytes) for every output body in one terminal packet."""
    if len(message) < 32 + 17 or message[:4] != b"MOLK" or message[5] != 0x1A:
        return
    payload_len = struct.unpack_from("<I", message, 24)[0]
    if 32 + payload_len != len(message):
        return
    body = message[32:]
    if body[0] != 0x01:
        return
    term_id = struct.unpack_from("<Q", body, 1)[0]
    seq = struct.unpack_from("<Q", body, 9)[0]
    yield term_id, seq, body[17:]


async def terminal_channel_session(port: int, token: str, timeout: float) -> dict:
    """Terminal over the session socket: hello declares `terminal`, no /ws/terminal."""
    result: dict[str, Any] = {
        "welcome_channels": None, "declared": None, "opened": False,
        "attached": None, "seq": None, "output": "", "replay": "",
        "input_verified": False, "error": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-term-channel",
            "intent": "terminal",
            "capabilities": {"channels": ["terminal"]},
        }))
        term_id = None
        welcomes = 0
        deadline = time.time() + timeout
        while term_id is None and time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "welcome":
                welcomes += 1
                result["welcome_channels"] = data.get("channels")
                result["declared"] = data.get("channels_declared")
                # A session authenticated by the query token gets its first
                # welcome before the hello is read; the hello's channel set is
                # echoed by a second one. Keep reading until that arrives (or
                # the host only ever sends one, which is still usable).
                if data.get("channels_declared") is True or welcomes >= 2:
                    break
                continue
            elif data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                return result
            elif data.get("type") == "term-opened":
                term_id = int(data.get("id", 0))
        if result["welcome_channels"] is not None:
            await ws.send(json.dumps({"type": "term-open", "cols": 120,
                                      "rows": 40}))
        while term_id is None and time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "term-opened":
                term_id = int(data.get("id", 0))
            elif data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                return result
        if term_id is None:
            result["error"] = "term-open over the session socket timed out"
            return result
        result["opened"] = True

        # A ConPTY needs a moment before its shell reads input.
        await asyncio.sleep(1.5)
        command = "echo FUNC-TERM-42\r\n".encode()
        for _ in range(3):
            await ws.send(molk_terminal_input(term_id, command))
            await asyncio.sleep(1.5)
            if "FUNC-TERM-42" in result["output"]:
                break
            while True:
                try:
                    message = await asyncio.wait_for(ws.recv(), timeout=0.05)
                except asyncio.TimeoutError:
                    break
                if isinstance(message, (bytes, bytearray)):
                    for _, _, chunk in molk_terminal_outputs(bytes(message)):
                        result["output"] += chunk.decode("utf-8", "replace")
            if "FUNC-TERM-42" in result["output"]:
                break
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, str):
                data = json.loads(message)
                if data.get("type") == "error":
                    result["error"] = f"{data.get('code')}: {data.get('message')}"
                    break
                continue
            for _, _, chunk in molk_terminal_outputs(message):
                result["output"] += chunk.decode("utf-8", "replace")
            if "FUNC-TERM-42" in result["output"]:
                break
        result["input_verified"] = "FUNC-TERM-42" in result["output"]

        # Re-attach from byte 0: the receipt names the first replayed byte and
        # the ring sends the whole transcript again on this same socket.
        await ws.send(json.dumps({"type": "term-attach", "id": term_id,
                                  "seq": 0}))
        attach_deadline = time.time() + max(5.0, timeout / 3)
        replayed = ""
        while time.time() < attach_deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, attach_deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, str):
                data = json.loads(message)
                if data.get("type") == "term-attached":
                    result["attached"] = True
                    result["seq"] = int(data.get("seq", -1))
                elif data.get("type") == "error":
                    result["error"] = f"{data.get('code')}: {data.get('message')}"
                    break
                continue
            for _, _, chunk in molk_terminal_outputs(message):
                replayed += chunk.decode("utf-8", "replace")
            if "FUNC-TERM-42" in replayed:
                break
        result["replay"] = replayed
        if not result["attached"] and result["error"] is None:
            result["error"] = "term-attach did not answer with a receipt"
    return result


async def terminal_channel_off_session(port: int, token: str) -> dict:
    """A hello without `terminal` must be refused by name, not silently."""
    result: dict[str, Any] = {"error": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-term-off",
            "intent": "terminal",
            "capabilities": {"channels": ["video"]},
        }))
        await ws.send(json.dumps({"type": "term-open", "cols": 80, "rows": 24}))
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
    return result


async def files_channel_session(port: int, token: str, channels: list,
                                timeout: float) -> dict:
    """File browsing over the session socket, with and without `files`."""
    result: dict[str, Any] = {"error": None, "reply": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-files",
            "intent": "desktop",
            "capabilities": {"channels": channels},
        }))
        await ws.send(json.dumps({"type": "file", "action": "browse",
                                  "path": "/"}))
        deadline = time.time() + max(5.0, timeout / 3)
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
            if data.get("type") == "file" and data.get("action") in ("browse",
                                                                   "listing"):
                result["reply"] = data
                break
    return result


def molk_file_data_packet(transfer_id: int, offset: int, data: bytes) -> bytes:
    """A FILE_DATA packet: MOLK header + [id][reserved][offset][bytes]."""
    body = struct.pack("<IIQ", transfer_id, 0, offset) + data
    return struct.pack("<4sBBHIIQII", b"MOLK", 1, 0x12, 0, 0, 0, 0,
                       len(body), 0) + body


async def files_upload_rounds_session(port: int, token: str, channels: list,
                                      destination: str, timeout: float) -> dict:
    """Upload several files over one files-channel session.

    The rounds cover consecutive transfers of different files and repeated
    uploads whose name matches an earlier one, including a same-name upload
    with the same byte length (so the host's resume identity is identical).
    Every round must be accepted, committed, byte-identical on disk, and the
    duplicate name must land under its own path instead of failing or
    overwriting the first file.
    """
    result: dict[str, Any] = {"error": None, "uploads": []}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    rounds = [
        ("functional-upload.txt", b"functional upload round one\n"),
        ("functional-upload-two.txt", b"functional upload round two\n"),
        ("functional-upload.txt", b"functional upload round three\n"),
        # Same name and the same 28 bytes as round one: the host must not
        # mistake this for the earlier upload's identity or a stale .part.
        ("functional-upload.txt", b"functional upload round six\n"),
    ]

    async def recv_file(ws, deadline: float, wanted: set[str]) -> dict[str, Any]:
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "error":
                return {"__error__": f"{data.get('code')}: {data.get('message')}"}
            if data.get("type") == "file" and data.get("action") in wanted:
                return data
        return {}

    async def offer(ws, name: str, size: int,
                    request: str) -> tuple[int | None, int, str | None]:
        await ws.send(json.dumps({
            "type": "file",
            "action": "offer",
            "name": name,
            "size": size,
            "dest": destination,
            "request": request,
        }))
        deadline = time.time() + max(5.0, timeout / 3)
        answer = await recv_file(ws, deadline, {
            "accept", "reject", "error", "cancel", "cancelled"})
        if "__error__" in answer:
            return None, 0, f"{name}: {answer['__error__']}"
        if not answer:
            return None, 0, f"{name}: no accept answer"
        if answer.get("action") != "accept" or not answer.get("ok") \
                or not answer.get("id"):
            return None, 0, (f"{name}: {answer.get('action', 'unknown')}: "
                             f"{answer.get('message', 'rejected')}")
        if answer.get("request") != request:
            return None, 0, (
                f"{name}: accept did not echo the offer request token "
                f"({answer.get('request')!r} != {request!r})")
        chunk = int(answer.get("chunk") or 0) or 256 * 1024
        return int(answer["id"]), chunk, None

    async def commit(ws, name: str, payload: bytes, transfer_id: int,
                     chunk: int) -> tuple[dict[str, Any] | None, str | None]:
        for offset in range(0, len(payload), chunk):
            await ws.send(molk_file_data_packet(
                transfer_id, offset, payload[offset:offset + chunk]))
        await ws.send(json.dumps({
            "type": "file", "action": "complete", "id": transfer_id,
        }))
        deadline = time.time() + max(5.0, timeout / 3)
        while time.time() < deadline:
            data = await recv_file(ws, deadline, {
                "done", "reject", "error", "cancel", "cancelled",
                "file-ack", "file-nack"})
            if "__error__" in data:
                return None, f"{name}: {data['__error__']}"
            if not data:
                break
            action = data.get("action")
            if action in ("file-ack", "file-nack"):
                continue
            if data.get("id") not in (None, 0, transfer_id):
                continue
            if action == "done" and data.get("ok"):
                return data, None
            return None, (f"{name}: {action}: "
                          f"{data.get('message', 'failed')}")
        return None, f"{name}: no done answer"

    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-upload",
            "intent": "files",
            "capabilities": {"channels": channels},
        }))
        for index, (name, payload) in enumerate(rounds):
            request = f"func-upload-{index}"
            transfer_id, chunk, failure = await offer(
                ws, name, len(payload), request)
            if failure is not None:
                result["error"] = failure
                return result
            assert transfer_id is not None
            outcome, failure = await commit(
                ws, name, payload, transfer_id, chunk)
            if failure is not None:
                result["error"] = failure
                return result
            assert outcome is not None
            saved_path = str(outcome.get("path") or "")
            try:
                with open(saved_path, "rb") as stored:
                    saved = stored.read()
            except OSError as error:
                result["error"] = f"{name}: saved file unreadable: {error}"
                return result
            result["uploads"].append({
                "name": name,
                "path": saved_path,
                "ok": saved == payload,
                "sha256": (hashlib.sha256(saved).hexdigest() ==
                           hashlib.sha256(payload).hexdigest()),
            })

        # Cancel a partially sent upload, then upload the same name again in
        # the same session: the host must release the slot/.part on cancel and
        # accept the replacement without leaving the next offer blocked.
        cancel_name = "functional-cancel.txt"
        cancel_payload = (b"functional cancel and reupload line\n" * 4000)
        cancel_id, cancel_chunk, failure = await offer(
            ws, cancel_name, len(cancel_payload), "func-cancel-first")
        if failure is not None:
            result["error"] = failure
            return result
        assert cancel_id is not None
        await ws.send(molk_file_data_packet(
            cancel_id, 0, cancel_payload[:1024]))
        await ws.send(json.dumps({
            "type": "file", "action": "cancel", "id": cancel_id,
        }))
        deadline = time.time() + max(5.0, timeout / 3)
        cancelled: dict[str, Any] | None = None
        while time.time() < deadline and cancelled is None:
            data = await recv_file(ws, deadline, {"cancelled", "error"})
            if "__error__" in data:
                result["error"] = f"{cancel_name}: {data['__error__']}"
                return result
            if not data:
                break
            if data.get("action") == "cancelled" \
                    and data.get("id") in (None, 0, cancel_id):
                cancelled = data
            elif data.get("action") == "cancelled":
                continue
            else:
                result["error"] = (
                    f"{cancel_name}: cancel failed: "
                    f"{data.get('message', data.get('action'))}")
                return result
        if cancelled is None:
            result["error"] = f"{cancel_name}: no cancelled answer"
            return result

        reupload_id, reupload_chunk, failure = await offer(
            ws, cancel_name, len(cancel_payload), "func-cancel-second")
        if failure is not None:
            result["error"] = failure
            return result
        assert reupload_id is not None
        outcome, failure = await commit(
            ws, cancel_name, cancel_payload, reupload_id, reupload_chunk)
        if failure is not None:
            result["error"] = failure
            return result
        assert outcome is not None
        saved_path = str(outcome.get("path") or "")
        try:
            with open(saved_path, "rb") as stored:
                saved = stored.read()
        except OSError as error:
            result["error"] = f"{cancel_name}: saved file unreadable: {error}"
            return result
        result["uploads"].append({
            "name": cancel_name,
            "path": saved_path,
            "ok": saved == cancel_payload,
            "sha256": (hashlib.sha256(saved).hexdigest() ==
                       hashlib.sha256(cancel_payload).hexdigest()),
        })
    return result


async def clipboard_file_pull_session(port: int, token: str, channels: list,
                                      timeout: float) -> dict:
    """A clipboard file pull on a session that has `clipboard`, not `files`.

    The reply rides the file transport as a CLIPBOARD_FILE packet; an unknown
    id must come back as `gone` (2), not as a `channel_off` refusal.
    """
    result: dict[str, Any] = {"error": None, "status": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-clip-files",
            "intent": "desktop",
            "capabilities": {"channels": channels},
        }))
        await ws.send(json.dumps({"type": "file", "action": "clipboard-pull",
                                  "id": 999, "offset": 0, "length": 64}))
        deadline = time.time() + max(5.0, timeout / 3)
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, str):
                data = json.loads(message)
                if data.get("type") == "error":
                    result["error"] = f"{data.get('code')}: {data.get('message')}"
                    break
                continue
            if (len(message) >= 40 and message[:4] == b"MOLK"
                    and message[5] == 0x18):
                result["status"] = struct.unpack_from("<I", message, 32 + 4)[0]
                break
    return result


async def clipboard_rich_sync_session(port: int, text: str, html: str,
                                      timeout: float) -> dict:
    """A rich local copy on the viewer reaches the host clipboard.

    The viewer sends the `clipboard-sync` a page produces when its local copy
    published `text/html`, then asks the host for its clipboard (`clipboard`
    get). The host answers by reading the value back through its own clipboard
    backend, so the reply proves the fragment landed on the OS clipboard rather
    than merely that the protocol handler accepted a field.

    One connection is enough and one verification code: the code the suite
    reads from `/api/device` is single-use, so a second socket would be turned
    away. The host clipboard is replaced by this test, like the X11 clipboard
    tests.
    """
    result: dict[str, Any] = {"error": None, "host_text": "", "host_html": "",
                              "asked": 0, "welcome": {}, "receipts": []}
    token = http_json(port, "/api/device")["code"]["value"]
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"

    async def read_until(ws, want: str, deadline: float):
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                return None
            if isinstance(message, (bytes, bytearray)):
                continue
            try:
                data = json.loads(message)
            except Exception:
                continue
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                return None
            # The per-copy receipt arrives on the same socket and in its own
            # turn; it is not the clipboard value, so it must not satisfy the
            # `clipboard` read the caller is waiting for.
            if data.get("type") == "clipboard" and \
                    data.get("action") == "applied":
                result["receipts"].append(data)
                continue
            if data.get("type") == want:
                return data
        return None

    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-rich-clip",
            "intent": "desktop",
            "capabilities": {
                "channels": ["video", "clipboard"],
                # `ack` is what makes the host answer each copy with a
                # receipt; a viewer that does not send it must never see one.
                "clipboard": {"stream": True, "pull": True, "ack": True},
            },
        }))
        welcome = await read_until(ws, "welcome", time.time() + 10)
        if welcome is None:
            return result
        result["welcome"] = welcome
        await ws.send(json.dumps({
            "type": "clipboard-sync", "text": text, "html": html,
            "hash": "", "chain": "",
        }))
        # The write is asynchronous (X11 hands the selection over on the next
        # round trip), so a single get can race it. Ask again until the
        # backend reports the fragment or the window closes.
        deadline = time.time() + max(5.0, timeout / 2)
        while time.time() < deadline and result["error"] is None:
            await ws.send(json.dumps({"type": "clipboard", "action": "get"}))
            result["asked"] += 1
            reply = await read_until(ws, "clipboard", deadline)
            if reply is None:
                break
            result["host_text"] = reply.get("text", "")
            result["host_html"] = reply.get("html", "")
            if result["host_html"]:
                break
            await asyncio.sleep(0.2)
    return result


async def clipboard_receipt_withheld_session(port: int, text: str,
                                             timeout: float) -> dict:
    """A viewer that did not ask for receipts must never be sent one.

    `applied` rides on the `clipboard` message type, which every client reads
    as the remote clipboard value. A host that sent it unconditionally would
    make each older client write an empty string over its own clipboard on
    every local copy, so the absence here is as important as the receipt.
    """
    result: dict[str, Any] = {"error": None, "receipts": 0, "sent": False}
    token = http_json(port, "/api/device")["code"]["value"]
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-no-ack",
            "intent": "desktop",
            "capabilities": {"channels": ["video", "clipboard"]},
        }))
        deadline = time.time() + max(5.0, timeout / 4)
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "welcome" and not result["sent"]:
                await ws.send(json.dumps({"type": "clipboard-sync",
                                          "text": text}))
                result["sent"] = True
                # Give the host the same window it uses for the receipted
                # viewer; anything it meant to send has landed by now.
                await asyncio.sleep(1.5)
                continue
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
            if data.get("type") == "clipboard" and \
                    data.get("action") == "applied":
                result["receipts"] += 1
    return result


async def relative_pointer_session(port: int, timeout: float) -> dict:
    """A captive viewer moves the host pointer with steps, not positions.

    Pointer lock hands the page no absolute position: the pointer stops at the
    edge of the page and the page only learns how far the mouse travelled. The
    host has to turn that step into real motion of its own pointer, so the
    check reads the host's own `cursor-position` reports: park the pointer at
    the centre of the captured display, take a step worth 10% of its width, and
    compare where the host says its pointer ended up.
    """
    result: dict[str, Any] = {"error": None, "welcome": {}, "asserted": False,
                              "center": None, "after": None, "expected": None,
                              "size": None, "notes": []}
    token = http_json(port, "/api/device")["code"]["value"]
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    step_x, step_y = 0.1, 0.05
    last_position: dict[str, Any] = {}

    def is_position(data: dict) -> bool:
        """True for a visible cursor report; records it as the latest one."""
        if data.get("type") != "cursor-position" or data.get("visible") is not True:
            return False
        try:
            last_position["x"] = int(data["x"])
            last_position["y"] = int(data["y"])
        except (KeyError, TypeError, ValueError):
            return False
        return True

    def near(x: int, y: int):
        """Matches the cursor report that sits within 3 px of (@p x, @p y)."""
        def predicate(data: dict) -> bool:
            if not is_position(data):
                return False
            return (abs(last_position["x"] - x) <= 3 and
                    abs(last_position["y"] - y) <= 3)
        return predicate

    async def read_until(ws, predicate, deadline: float):
        while time.time() < deadline:
            try:
                message = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                return None
            if isinstance(message, (bytes, bytearray)):
                continue
            try:
                data = json.loads(message)
            except Exception:
                continue
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                return None
            if predicate(data):
                return data
        return None

    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-relative-pointer",
            "intent": "desktop",
            "capabilities": {"channels": ["video", "input"]},
        }))
        welcome = await read_until(ws, lambda d: d.get("type") == "welcome",
                                   time.time() + 10)
        if welcome is None:
            return result
        result["welcome"] = welcome
        if welcome.get("input_relative") is not True:
            return result

        async def keep_painting():
            """Ask for pictures the way a polling viewer does.

            The cursor reports ride along with a frame, so a viewer that never
            asks for one gets no frames and therefore no cursor either -- the
            check would read "no cursor position" on a host that injects
            perfectly well.
            """
            while True:
                try:
                    await ws.send(json.dumps({"type": "request-frame"}))
                    await ws.send(json.dumps({"type": "viewer", "fps": 15,
                                              "dropped": 0, "rx": 0, "rtt": 3}))
                except Exception:  # noqa: BLE001 - the socket closed
                    return
                await asyncio.sleep(0.3)

        painter = asyncio.create_task(keep_painting())
        try:
            displays = welcome.get("displays") or []
            index = welcome.get("display_index", 0)
            current = next((d for d in displays if d.get("index") == index),
                           displays[0] if displays else None)
            if not current:
                result["notes"].append("welcome lists no display")
                return result
            width = int(current.get("width") or 0)
            height = int(current.get("height") or 0)
            if width <= 0 or height <= 0:
                result["notes"].append("the captured display has no size")
                return result
            result["size"] = (width, height)
            origin_x = int(current.get("x") or 0)
            origin_y = int(current.get("y") or 0)

            deadline = time.time() + max(5.0, timeout / 3)
            # Park the pointer in the middle first: a step taken from the
            # screen edge is clipped by the pointer bounds and proves nothing.
            centre = (origin_x + int(round(0.5 * (width - 1))),
                      origin_y + int(round(0.5 * (height - 1))))
            await ws.send(json.dumps({"type": "input", "k": "move", "x": 0.5,
                                      "y": 0.5}))
            position = await read_until(ws, near(centre[0], centre[1]), deadline)
            if position is None:
                result["notes"].append("no cursor-position at the centre")
                return result
            result["center"] = (int(position["x"]), int(position["y"]))

            want_dx = int(round(step_x * width))
            want_dy = int(round(step_y * height))
            result["expected"] = (result["center"][0] + want_dx,
                                  result["center"][1] + want_dy)
            await ws.send(json.dumps({"type": "input", "events": [
                {"k": "rel", "dx": step_x, "dy": step_y}]}))
            await read_until(ws, near(result["expected"][0],
                                      result["expected"][1]), deadline)
            result["asserted"] = True
            if last_position:
                result["after"] = (last_position["x"], last_position["y"])
        finally:
            painter.cancel()
    return result


async def host_clipboard_announce_session(port: int, aux_port: int, text: str,
                                          html: str, text_after: str,
                                          timeout: float,
                                          api_token: str = "") -> dict:
    """A copy made on this machine by another app reaches the viewer.

    Two cores share one X11 selection: the host under test, and a second core
    that plays "some other application" by writing to the same clipboard from
    its own viewer. That is the same path a real Ctrl+C takes — an external
    owner appears — without needing xclip/xsel on the runner. The host's
    watcher must hand the copy to its viewer (formatting included) and count it
    in `/api/stats`; a second copy made after that viewer left must be counted
    as unrouted, because nobody was there to take it.
    """
    result: dict[str, Any] = {"error": None, "viewer_text": "",
                              "viewer_html": "", "aux_error": None,
                              "asked_after": False}
    baseline = http_json(port, "/api/stats", token=api_token).get("clipboard") or {}
    announced_before = int(baseline.get("announced") or 0)
    unrouted_before = int(baseline.get("announced_unrouted") or 0)

    async def open_viewer(target_port: int, name: str):
        device = http_json(target_port, "/api/device")
        token = device["code"]["value"]
        url = f"ws://127.0.0.1:{target_port}/ws/session?token={token}"
        ws = await websockets.connect(url, max_size=None, open_timeout=10)
        await ws.send(json.dumps({
            "type": "hello",
            "name": name,
            "intent": "desktop",
            "capabilities": {"channels": ["video", "clipboard"]},
        }))
        while True:
            message = await asyncio.wait_for(ws.recv(), timeout=10)
            if isinstance(message, (bytes, bytearray)):
                continue
            data = json.loads(message)
            if data.get("type") == "welcome":
                return ws, data
            if data.get("type") == "error":
                await ws.close()
                raise RuntimeError(f"{data.get('code')}: {data.get('message')}")

    async def set_clipboard(ws, value: str, fragment: str) -> None:
        # `clipboard` action=set is the viewer's way of putting a copy on this
        # machine's clipboard; through the shared selection it is what the
        # other core reads as an external copy.
        await ws.send(json.dumps({"type": "clipboard", "action": "set",
                                  "text": value, "html": fragment}))

    subject, _ = await open_viewer(port, "functional-announce")
    try:
        # A viewer that just connected is first handed the current clipboard
        # (the connect snapshot), and the watcher is registered on the same
        # path. Let both settle before the copy under test, otherwise the
        # snapshot can read the new value and the checks below would be
        # reading the wrong sender.
        await asyncio.sleep(1.5)
        quiet_until = time.time() + 2.0
        while time.time() < quiet_until:
            try:
                await asyncio.wait_for(subject.recv(), timeout=0.5)
            except asyncio.TimeoutError:
                break
        aux, _ = await open_viewer(aux_port, "functional-other-app")
        try:
            await set_clipboard(aux, text, html)
            deadline = time.time() + max(5.0, timeout / 2)
            while time.time() < deadline:
                try:
                    message = await asyncio.wait_for(
                        subject.recv(), timeout=max(0.2, deadline - time.time()))
                except asyncio.TimeoutError:
                    break
                if isinstance(message, (bytes, bytearray)):
                    continue
                data = json.loads(message)
                if data.get("type") == "error":
                    result["error"] = f"{data.get('code')}: {data.get('message')}"
                    break
                if (data.get("type") == "clipboard-sync"
                        and data.get("text") == text):
                    result["viewer_text"] = data.get("text", "")
                    result["viewer_html"] = data.get("html", "")
                    break
        finally:
            await aux.close()
    finally:
        await subject.close()

    # Nobody is on the clipboard channel now: the same kind of copy has to be
    # counted as unrouted rather than silently lost.
    await asyncio.sleep(0.5)
    grace, _ = await open_viewer(aux_port, "functional-other-app-2")
    try:
        await set_clipboard(grace, text_after, "")
        # The host's X11 watcher sleeps 800 ms between polls and then reads
        # the selection with a 400 ms budget, so a fixed one-second sleep can
        # return before the second copy is counted. Wait for both announces
        # to show up in /api/stats instead (the walk is capped, and the exact
        # count is still asserted by the caller).
        deadline = time.time() + max(5.0, timeout / 2)
        while True:
            now_clip = (http_json(port, "/api/stats",
                                  token=api_token).get("clipboard") or {})
            announced = int(now_clip.get("announced") or 0) - announced_before
            unrouted = (int(now_clip.get("announced_unrouted") or 0) -
                        unrouted_before)
            if (announced >= 2 and unrouted >= 1) or time.time() >= deadline:
                break
            await asyncio.sleep(0.2)
        result["asked_after"] = True
    finally:
        await grace.close()
    return result


async def channel_gate_session(port: int, token: str, channels: list,
                               message: dict, timeout: float) -> dict:
    """Send one message on a declared channel set and collect the answers.

    A channel the viewer left out of hello must come back as `channel_off`; the
    same message on a declared channel must not. Anything else the host answers
    (a receipt, `not_implemented`, a panel-shaped refusal) still counts as
    "the channel itself was fine", so the caller looks at `replies`.
    """
    result: dict[str, Any] = {"error": None, "replies": [],
                              "welcome_channels": None, "declared": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-gate",
            "intent": "desktop",
            "capabilities": {"channels": channels},
        }))
        await ws.send(json.dumps(message))
        deadline = time.time() + max(3.0, min(6.0, timeout / 4))
        while time.time() < deadline:
            try:
                incoming = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(incoming, (bytes, bytearray)):
                continue
            data = json.loads(incoming)
            if data.get("type") in ("welcome", "hello_required"):
                if data.get("type") == "welcome":
                    # The first welcome of a query-token session predates the
                    # hello read; the echo after it is the one that shows the
                    # intersection. Later wins, so keep reading past it.
                    result["welcome_channels"] = data.get("channels")
                    result["declared"] = data.get("channels_declared")
                continue
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
            result["replies"].append(data)
    return result


async def channel_refusal_session(port: int, token: str, intent: str,
                                  channels: list | None, timeout: float,
                                  api_token: str = "") -> dict:
    """Read what the welcome says about a requested-but-not-granted channel.

    An intent that never carries video (`chat`) while hello still lists
    `video` is the reproducible refusal: the host strips the bit and must say
    so, otherwise the page cannot tell "I never asked" from "the host said no".
    `channels=None` sends a legacy hello that declares nothing. With
    `api_token` the live session row is also read back from `/api/stats`, so
    the panel's data source is checked, not just the welcome.
    """
    result: dict[str, Any] = {"error": None, "channels": None,
                              "requested": None, "refused": None,
                              "declared": None, "stats_requested": None,
                              "stats_refused": None, "stats_count": None,
                              "stats_transport": None,
                              "stats_error": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        hello: dict[str, Any] = {"type": "hello", "name": "functional-refusal",
                                 "intent": intent}
        if channels is not None:
            hello["capabilities"] = {"channels": channels}
        await ws.send(json.dumps(hello))
        deadline = time.time() + max(3.0, min(6.0, timeout / 4))
        welcomes = 0
        while time.time() < deadline:
            try:
                incoming = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(incoming, (bytes, bytearray)):
                continue
            data = json.loads(incoming)
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
            if data.get("type") != "welcome":
                continue
            welcomes += 1
            # The first welcome of a query-token session is sent before the
            # hello is read; the second one carries the echo.
            if welcomes >= 2 or data.get("channels_declared") is True:
                result["channels"] = data.get("channels")
                result["requested"] = data.get("channels_requested")
                result["refused"] = data.get("channels_refused")
                result["declared"] = data.get("channels_declared")
                break
        if result["declared"] is not None and api_token:
            # Same fields the panel reads; checked while this socket is still
            # open, because /api/stats drops the row when it closes.
            try:
                stats = http_json(port, "/api/stats", token=api_token)
                result["stats_count"] = len(stats.get("sessions") or [])
                live = [s for s in stats.get("sessions", [])
                        if bool(s.get("channels_declared")) ==
                        bool(result["declared"])]
                if live:
                    result["stats_requested"] = \
                        live[-1].get("channels_requested")
                    result["stats_refused"] = live[-1].get("channels_refused")
                    result["stats_transport"] = live[-1].get("transport")
            except Exception as exc:
                result["stats_error"] = repr(exc)
    return result


async def codec_refusal_session(port: int, token: str, timeout: float,
                                advertise: bool = True) -> dict:
    """Read what the welcome says about stream codecs the host cannot encode.

    The viewer advertises every low-delay decoder it knows; the host answers
    with the encoders it actually has. `codecs_refused` must name exactly the
    difference, in preference order, so the toolbar's shorter list is explained
    rather than left to look like a decoding failure on the viewer. With
    `advertise=False` the hello sends no video capabilities at all, which is
    what a pre-negotiation client does: nothing may be refused then.
    """
    result: dict[str, Any] = {"error": None, "refused": None,
                              "stream_codecs": None, "video_mode": None,
                              "echo": None}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        hello: dict[str, Any] = {"type": "hello", "name": "functional-codecs",
                                 "intent": "desktop"}
        if advertise:
            hello["capabilities"] = {"video": {
                "h264": True, "vp9": True, "vp8": True, "av1": True,
                "av1_stream": True}}
        await ws.send(json.dumps(hello))
        deadline = time.time() + max(3.0, min(6.0, timeout / 4))
        welcomes = 0
        while time.time() < deadline:
            try:
                incoming = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(incoming, (bytes, bytearray)):
                continue
            data = json.loads(incoming)
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
            if data.get("type") != "welcome":
                continue
            welcomes += 1
            echo = data.get("viewer_capabilities") or {}
            # The first welcome is sent before the hello is read; the second
            # carries the echo. Wait for the echo rather than counting alone,
            # so a slow hello read cannot be mistaken for a refusal.
            if welcomes < 2 and not echo.get("h264"):
                continue
            result["refused"] = data.get("codecs_refused")
            result["stream_codecs"] = data.get("stream_codecs")
            result["video_mode"] = data.get("video_mode")
            result["echo"] = echo
            break
    return result


def write_audio_tone(path: str, seconds: float = 10.0,
                     rate: int = 48000) -> None:
    """Write a stereo sine WAV for the host's output to play.

    The silence gate only forwards packets while the loopback hears something,
    so this has to be a real sound on the default output. A synthetic PCM
    source would exercise the hub but not the platform capture backend.
    """
    import math
    import wave

    frames = bytearray()
    step = 2.0 * math.pi * 440.0 / rate
    for i in range(int(rate * seconds)):
        sample = int(0.25 * 32767 * math.sin(step * i))
        frames += struct.pack("<hh", sample, sample)
    with wave.open(path, "wb") as sink:
        sink.setnchannels(2)
        sink.setsampwidth(2)
        sink.setframerate(rate)
        sink.writeframes(bytes(frames))


def audio_player_command() -> list | None:
    """A command that plays a WAV on the default output, if this host has one.

    Runners without sound have no player, and the caller turns that into a
    note instead of a failure: the channel gate above still runs everywhere.
    """
    for name, prefix in (("pw-play", []), ("paplay", []),
                         ("afplay", []), ("aplay", ["-q"])):
        path = shutil.which(name)
        if path:
            return [path, *prefix]
    return None


async def audio_stream_session(port: int, token: str, timeout: float,
                               tone_path: str,
                               player: list | None) -> dict:
    """M4: audio end-to-end, from a tone on the host to PCM packets on the wire.

    The gate checks above prove the channel is enforced. Here a viewer declares
    `audio`, starts the loopback, and counts real audio packets over the same
    socket while a local player keeps the host's output busy.
    """
    result: dict[str, Any] = {"welcome": False, "channels": {}, "format": {},
                              "started": None, "packets": 0, "bytes": 0,
                              "sizes": [], "error": None, "skipped": None,
                              "host_packets": 0, "host_bytes": 0,
                              "host_kbps": 0,
                              "session_token": "", "aggregate": {}}
    url = f"ws://127.0.0.1:{port}/ws/session?token={token}"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps({
            "type": "hello",
            "name": "functional-audio",
            "intent": "desktop",
            "capabilities": {"channels": ["video", "audio"]},
        }))
        await ws.send(json.dumps({"type": "audio", "action": "start"}))
        player_proc = None
        try:
            # A full second of tone is ~50 packets at 20 ms each; twenty is
            # enough to prove the stream runs and stays whole-framed.
            deadline = time.time() + max(3.0, min(10.0, timeout / 2))
            while time.time() < deadline:
                try:
                    incoming = await asyncio.wait_for(
                        ws.recv(), timeout=max(0.2, deadline - time.time()))
                except asyncio.TimeoutError:
                    break
                if isinstance(incoming, (bytes, bytearray)):
                    packet = bytes(incoming)
                    if (len(packet) >= 32 and packet[:4] == b"MOLK"
                            and packet[5] == 0x13):
                        result["packets"] += 1
                        result["bytes"] += len(packet) - 32
                        result["sizes"].append(len(packet) - 32)
                        if result["packets"] >= 20:
                            break
                    continue
                data = json.loads(incoming)
                kind = data.get("type")
                if kind == "welcome":
                    result["welcome"] = True
                    result["channels"] = data.get("channels") or {}
                    result["format"] = data.get("audio_format") or {}
                    result["session_token"] = data.get("session_token", "")
                elif kind == "audio" and data.get("action") == "started":
                    result["started"] = data
                    if player and player_proc is None:
                        player_proc = subprocess.Popen(
                            [*player, tone_path],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
                elif kind == "audio" and data.get("action") == "stopped":
                    break
                elif kind == "error":
                    code = str(data.get("code"))
                    if code in ("audio_unavailable", "audio_failed"):
                        result["skipped"] = f"{code}: {data.get('message')}"
                    else:
                        result["error"] = f"{code}: {data.get('message')}"
                    break
            # The host counts the same packets on its side. Read them while the
            # socket is still live: /api/stats drops the session when it closes.
            # The wire rate needs a closed window, so keep the subscription
            # open for one window plus a margin before asking; the host keeps
            # sending while this task sleeps.
            if result["packets"] > 0:
                await asyncio.sleep(2.2)
                try:
                    stats = http_json(port, "/api/stats",
                                      token=result["session_token"])
                    result["aggregate"] = stats.get("audio") or {}
                    live = [s for s in stats.get("sessions", [])
                            if (s.get("channels") or {}).get("audio")]
                    if live:
                        newest = max(live,
                                     key=lambda s: int(s.get("audio_packets", 0)))
                        result["host_packets"] = int(newest.get("audio_packets", 0))
                        result["host_bytes"] = int(newest.get("audio_bytes", 0))
                        result["host_kbps"] = int(newest.get("audio_kbps", 0))
                except Exception:
                    result["host_packets"] = 0
                    result["host_bytes"] = 0
                    result["host_kbps"] = 0
            if result["started"] is not None and result["skipped"] is None \
                    and player is None:
                result["skipped"] = "no audio player on this runner"
            if (result["started"] is None and result["error"] is None
                    and result["skipped"] is None):
                result["skipped"] = "host did not answer audio start"
        finally:
            if player_proc is not None:
                player_proc.terminate()
                try:
                    player_proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    player_proc.kill()
            try:
                await ws.send(json.dumps({"type": "audio", "action": "stop"}))
            except Exception:
                pass
    return result


async def hello_required_window(port: int, timeout: float) -> dict:
    """Read the window a host states before it asks for credentials.

    No hello is sent and no token is presented: the page's first contact with a
    host is this `hello_required` message, and it is the only place a viewer
    learns the host's wire window before spending a verification code.
    """
    result: dict[str, Any] = {"window": None, "protocol": None,
                              "error": None, "type": None}
    url = f"ws://127.0.0.1:{port}/ws/session"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                incoming = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(incoming, (bytes, bytearray)):
                continue
            data = json.loads(incoming)
            result["type"] = data.get("type")
            if data.get("type") == "hello_required":
                result["protocol"] = data.get("protocol")
                result["window"] = {"min": data.get("protocol_min"),
                                    "max": data.get("protocol_max")}
                break
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
    return result


async def protocol_window_session(port: int, token: str, claim, timeout: float) -> dict:
    """One hello carrying @p claim (or none), and the host's first answer.

    The credential travels in the hello, not in the URL: that is the order a
    browser uses after `hello_required`, and it is what makes the version gate
    run before the verification code is spent.
    """
    hello: dict[str, Any] = {
        "type": "hello",
        "token": token,
        "name": "functional-window",
        "intent": "files",
        "capabilities": {"channels": ["files"]},
    }
    if claim:
        hello.update(claim)
    result: dict[str, Any] = {"welcome": False, "error": None,
                              "viewer_protocol": None, "channels": None}
    url = f"ws://127.0.0.1:{port}/ws/session"
    async with websockets.connect(url, max_size=None, open_timeout=10) as ws:
        await ws.send(json.dumps(hello))
        deadline = time.time() + max(3.0, min(6.0, timeout / 4))
        while time.time() < deadline:
            try:
                incoming = await asyncio.wait_for(
                    ws.recv(), timeout=max(0.2, deadline - time.time()))
            except asyncio.TimeoutError:
                break
            if isinstance(incoming, (bytes, bytearray)):
                continue
            data = json.loads(incoming)
            if data.get("type") == "welcome":
                result["welcome"] = True
                result["viewer_protocol"] = data.get("viewer_protocol")
                result["channels"] = data.get("channels")
                break
            if data.get("type") == "error":
                result["error"] = f"{data.get('code')}: {data.get('message')}"
                break
    return result


def find_reply(result: dict, action: str) -> dict:
    """The first answer with a given `action` (history arrives on its own)."""
    for reply in result["replies"]:
        if reply.get("action") == action:
            return reply
    return {}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", required=True, help="molink-core binary")
    parser.add_argument("--workdir", required=True)
    parser.add_argument("--timeout", type=float, default=30.0)
    parser.add_argument("--allow-terminal-input-unverified", action="store_true",
                        help="a headless Windows session has no interactive "
                             "console; require the terminal to open and emit "
                             "output, but not to echo what was typed, on both "
                             "the dedicated socket and the session channel")
    parser.add_argument("--expect-desktop", action="store_true",
                        help="require a real capture backend (not synthetic)")
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()

    if not os.path.exists(args.core):
        print(f"FAIL: core binary not found: {args.core}", file=sys.stderr)
        return 1
    workdir = os.path.abspath(args.workdir)
    shutil.rmtree(workdir, ignore_errors=True)
    os.makedirs(workdir, exist_ok=True)
    with open(os.path.join(workdir, "settings"), "w", encoding="ascii") as settings:
        settings.write("allow_remote_access=1\nallow_web_client=1\nterminal_enabled=1\n")

    port = free_port()
    print(f"core: {args.core}\nport: {port}\nworkdir: {workdir}")
    core = start_core(args.core, workdir, port)
    try:
        if not check(wait_for_host(port, time.time() + 20), "core answers /healthz"):
            return 1

        # /healthz names the backend every platform service settled on, so the
        # platform matrix can compare hosts with one request instead of one
        # session each. Schema stability is the assertion here; the exact
        # backend names differ per platform (dxgi-duplication on Windows,
        # x11-shm here) and are printed for the run log.
        health = http_json(port, "/healthz")
        services = health.get("services", {})
        base = {"capture", "input", "clipboard", "audio"}
        notes = {k: v for k, v in services.items() if k.endswith("_note")}
        check(base <= set(services),
              f"/healthz reports the four platform services ({services})")
        # A *_note is the only allowed extra key: it explains a service instead
        # of adding one, and it must never be empty — a blank reason is a field
        # a monitor cannot act on.
        check(set(services) == base | set(notes) and
              all(isinstance(v, str) and v for v in notes.values()),
              f"/healthz explains services only through non-empty notes "
              f"({sorted(set(services) - base)}, {notes})")
        check(services.get("capture") not in (None, "", "none"),
              f"capture backend is named ({services.get('capture')})")
        print(f"services: capture={services.get('capture')} "
              f"input={services.get('input')} "
              f"clipboard={services.get('clipboard')} "
              f"audio={services.get('audio')}")
        for key in sorted(notes):
            print(f"note: {key}={notes[key]}")
        # A working backend is not a reason. The note explains a fallback, so a
        # native host may have none, and one that has a note must not simply
        # repeat the backend name: `capture_note: "x11-shm"` reads like a
        # diagnosis and is what the page showed instead of a reason.
        check(services.get("capture_note", "") != services.get("capture"),
              f"capture_note is a reason, not the backend name "
              f"({services.get('capture_note')!r})")
        check(services.get("capture") != "synthetic" or
              bool(services.get("capture_note", "")),
              f"a synthetic host always says why "
              f"({services.get('capture_note')!r})")
        # The same pair has to reach the page: /api/state and /api/device carry
        # a capture object so the home screen chip can name the backend (or the
        # reason it fell back) before any session exists, like the clipboard and
        # audio objects do.
        pc_state = http_json(port, "/api/state").get("capture") or {}
        check(pc_state.get("backend") == services.get("capture"),
              f"/api/state names the capture backend /healthz picked "
              f"({pc_state.get('backend')!r} vs "
              f"{services.get('capture')!r})")
        check(pc_state.get("note", "") == services.get("capture_note", ""),
              f"/api/state repeats the capture reason "
              f"({pc_state.get('note')!r})")
        check(pc_state.get("available") is
              (services.get("capture") != "synthetic"),
              f"/api/state says whether capture is the real grabber "
              f"({pc_state.get('available')!r}, "
              f"backend={services.get('capture')!r})")
        pc_device = http_json(port, "/api/device")
        pc_dev_cap = pc_device.get("capture") or {}
        check(pc_dev_cap.get("backend") == services.get("capture"),
              f"/api/device names the capture backend /healthz picked "
              f"({pc_dev_cap.get('backend')!r})")
        check(pc_dev_cap.get("available") == pc_state.get("available"),
              f"/api/device agrees with /api/state on capture availability "
              f"({pc_dev_cap.get('available')!r})")
        # Same rule for audio, which unlike capture has no synthetic backend:
        # when it is off the note is the only thing that separates "no sound
        # server on this box" from a build that cannot capture loopback at all.
        check(services.get("audio", "none") != "none" or
              bool(services.get("audio_note", "")),
              f"an audio-less host always says why "
              f"({services.get('audio_note')!r})")
        check(services.get("audio_note", "") != services.get("audio"),
              f"audio_note is a reason, not the backend name "
              f"({services.get('audio_note')!r})")

        # The reason capture is synthetic has to be machine-readable too: a host
        # started with --no-capture answers capture=synthetic, and without the
        # note a monitor cannot tell that decision from a missing screen
        # recording grant or a backend that failed to start.
        nc_port = free_port()
        nc_dir = os.path.join(workdir, "nocapture")
        os.makedirs(nc_dir, exist_ok=True)
        shutil.copyfile(os.path.join(workdir, "settings"),
                        os.path.join(nc_dir, "settings"))
        nc_core = start_core(args.core, nc_dir, nc_port, ["--no-capture"])
        try:
            if check(wait_for_host(nc_port, time.time() + 20),
                     "no-capture core answers /healthz"):
                nc_services = http_json(nc_port, "/healthz").get("services", {})
                check(nc_services.get("capture") == "synthetic",
                      f"no-capture host names the synthetic source "
                      f"({nc_services.get('capture')})")
                nc_note = nc_services.get("capture_note", "")
                check("disabled by configuration" in nc_note,
                      f"no-capture host explains why capture is synthetic "
                      f"({nc_note!r})")
                # The page polls /api/state and /api/device before any session
                # exists; both must say the same thing /healthz says, so the
                # screen chip can show synthetic (or why) instead of looking
                # like a working grabber.
                nc_state_cap = http_json(nc_port, "/api/state").get("capture") or {}
                check(nc_state_cap.get("backend") == "synthetic",
                      f"no-capture host names the synthetic source in "
                      f"/api/state ({nc_state_cap.get('backend')!r})")
                check(nc_state_cap.get("available") is False,
                      f"no-capture host says capture is not the real grabber "
                      f"in /api/state ({nc_state_cap.get('available')!r})")
                check(nc_state_cap.get("note") == nc_note,
                      f"no-capture host says why in /api/state "
                      f"({nc_state_cap.get('note')!r})")
                # The viewer needs the same reason on the session itself: a
                # page whose first frame never arrives only sees the welcome,
                # and without the note it can only guess between "locked",
                # "not allowed" and "busy". Same host, same fact, one wire.
                nc_device = http_json(nc_port, "/api/device")
                nc_token = nc_device.get("code", {})
                nc_token = nc_token.get("value", "") if isinstance(nc_token, dict) else ""
                nc_dev_cap = nc_device.get("capture") or {}
                check(nc_dev_cap.get("backend") == "synthetic",
                      f"no-capture host names the synthetic source in "
                      f"/api/device ({nc_dev_cap.get('backend')!r})")
                check(nc_dev_cap.get("available") is False,
                      f"no-capture host says capture is not the real grabber "
                      f"in /api/device ({nc_dev_cap.get('available')!r})")
                check(nc_dev_cap.get("note") == nc_note,
                      f"no-capture host says why in /api/device "
                      f"({nc_dev_cap.get('note')!r})")
                welcome = asyncio.run(welcome_of(nc_port, nc_token))
                check(welcome.get("tiles", {}).get("backend") == "synthetic",
                      f"no-capture welcome names the synthetic capture "
                      f"({welcome.get('tiles', {}).get('backend')!r})")
                check("disabled by configuration" in
                      str(welcome.get("capture_note", "")),
                      f"no-capture welcome carries the reason "
                      f"({welcome.get('capture_note')!r})")
        finally:
            nc_core.terminate()
            try:
                nc_core.wait(timeout=10)
            except subprocess.TimeoutExpired:
                nc_core.kill()

        # A host with input switched off must explain itself instead of
        # leaving "none"/"disabled" on its own: services.input is "none" and
        # services.input_note names the switch, and every endpoint a page
        # polls before a session exists repeats the same reason, so a chip
        # can say why clicks do nothing without the host's stderr.
        ni_port = free_port()
        ni_dir = os.path.join(workdir, "noinput")
        os.makedirs(ni_dir, exist_ok=True)
        shutil.copyfile(os.path.join(workdir, "settings"),
                        os.path.join(ni_dir, "settings"))
        ni_core = start_core(args.core, ni_dir, ni_port, ["--no-input"])
        try:
            if check(wait_for_host(ni_port, time.time() + 20),
                     "no-input core answers /healthz"):
                ni_services = http_json(ni_port, "/healthz").get("services", {})
                ni_note = "input disabled by configuration"
                check(ni_services.get("input") == "none",
                      f"no-input host names the switch "
                      f"({ni_services.get('input')})")
                check(ni_services.get("input_note") == ni_note,
                      f"no-input host says why in /healthz "
                      f"({ni_services.get('input_note')!r})")
                ni_state = http_json(ni_port, "/api/state").get("input") or {}
                check(ni_state.get("backend") == "none",
                      f"no-input host names the switch in /api/state "
                      f"({ni_state.get('backend')!r})")
                check(ni_state.get("available") is False,
                      f"no-input host says input is unavailable in /api/state "
                      f"({ni_state.get('available')!r})")
                check(ni_state.get("note") == ni_note,
                      f"no-input host says why in /api/state "
                      f"({ni_state.get('note')!r})")
                ni_device = http_json(ni_port, "/api/device")
                ni_api = ni_device.get("token", "")
                ni_dev = ni_device.get("input") or {}
                check(ni_dev.get("backend") == "none",
                      f"no-input host names the switch in /api/device "
                      f"({ni_dev.get('backend')!r})")
                check(ni_dev.get("available") is False,
                      f"no-input host says input is unavailable in /api/device "
                      f"({ni_dev.get('available')!r})")
                check(ni_dev.get("note") == ni_note,
                      f"no-input host says why in /api/device "
                      f"({ni_dev.get('note')!r})")
                ni_info = (http_json(ni_port, "/api/info", token=ni_api)
                           .get("input") or {})
                check(ni_info.get("backend") == "none",
                      f"no-input host names the switch in /api/info "
                      f"({ni_info.get('backend')!r})")
                check(ni_info.get("note") == ni_note,
                      f"no-input host says why in /api/info "
                      f"({ni_info.get('note')!r})")
                ni_stats = (http_json(ni_port, "/api/stats", token=ni_api)
                            .get("input") or {})
                check(ni_stats.get("backend") == "none",
                      f"no-input host names the switch in /api/stats "
                      f"({ni_stats.get('backend')!r})")
                check(ni_stats.get("note") == ni_note,
                      f"no-input host says why in /api/stats "
                      f"({ni_stats.get('note')!r})")
                ni_welcome = asyncio.run(welcome_of(
                    ni_port, http_json(ni_port, "/api/device")["code"]["value"]))
                check(ni_welcome.get("input") is False,
                      f"no-input welcome withholds input "
                      f"({ni_welcome.get('input')!r})")
                check(ni_welcome.get("input_backend") == "none",
                      f"no-input welcome names the missing backend "
                      f"({ni_welcome.get('input_backend')!r})")
                ni_token = http_json(ni_port, "/api/device")["code"]["value"]
                ni_gate = asyncio.run(channel_gate_session(
                    ni_port, ni_token, ["video", "input"],
                    {"type": "input", "k": "move", "x": 4, "y": 4},
                    args.timeout))
                check(ni_gate["error"] is not None and
                      "not_implemented" in ni_gate["error"] and
                      "unavailable" in ni_gate["error"],
                      f"input traffic on a no-input host is refused as "
                      f"unavailable ({ni_gate['error']})")
        finally:
            ni_core.terminate()
            try:
                ni_core.wait(timeout=10)
            except subprocess.TimeoutExpired:
                ni_core.kill()

        # The core's default bind is `::` with dual-stack on, so the same
        # listener must answer an IPv6 client while IPv4 keeps working. A
        # runner without IPv6 loopback reports the gap instead of failing.
        if ipv6_loopback_available():
            check(http_ok(f"http://[::1]:{port}/healthz"),
                  "core also answers healthz over IPv6 loopback "
                  "(dual-stack listener)")
        else:
            print("note: no IPv6 loopback on this runner; "
                  "dual-stack listener not exercised")

        device = http_json(port, "/api/device")
        api_token = device.get("token", "")
        token = device["code"]["value"]
        check(bool(token), "host handed out a verification code")

        desktop = asyncio.run(desktop_session(port, token, args.timeout,
                                              api_token))
        check(desktop["error"] is None, f"desktop session has no host error ({desktop['error']})")
        check(desktop["welcome"], "desktop session received a welcome")
        health_services = http_json(port, "/healthz").get("services", {})
        # The stats panel gets its own copy of the audio state; it has to say
        # the same thing as /healthz, including why the backend is off.
        stats_audio = http_json(port, "/api/stats",
                                token=api_token).get("audio") or {}
        check(stats_audio.get("note", "") ==
              health_services.get("audio_note", ""),
              f"/api/stats audio repeats the /healthz audio note "
              f"({stats_audio.get('note')!r} vs "
              f"{health_services.get('audio_note')!r})")
        check(bool(stats_audio.get("note")) or
              health_services.get("audio") != "none",
              f"a host without audio says why in /api/stats too "
              f"({stats_audio.get('note')!r})")
        # The injection backend belongs beside the capture backend on the
        # stats card: same name and reach note as /healthz and /api/info.
        stats_input = http_json(port, "/api/stats",
                                token=api_token).get("input") or {}
        check(stats_input.get("backend", "") ==
              health_services.get("input", ""),
              f"/api/stats names the same input backend as /healthz "
              f"({stats_input.get('backend')!r} vs "
              f"{health_services.get('input')!r})")
        check(isinstance(stats_input.get("available"), bool),
              f"/api/stats input says whether it is available "
              f"({stats_input.get('available')!r})")
        check(stats_input.get("note", "") ==
              health_services.get("input_note", ""),
              f"/api/stats input repeats the /healthz input note "
              f"({stats_input.get('note')!r} vs "
              f"{health_services.get('input_note')!r})")
        # /api/state is polled before any session exists (login page, home
        # page), so it is the only place the page can learn the audio
        # backend and its reason without connecting. Same pair as /healthz.
        state_audio = http_json(port, "/api/state").get("audio") or {}
        check(state_audio.get("backend", "") ==
              health_services.get("audio", ""),
              f"/api/state names the same audio backend as /healthz "
              f"({state_audio.get('backend')!r} vs "
              f"{health_services.get('audio')!r})")
        check(state_audio.get("note", "") ==
              health_services.get("audio_note", ""),
              f"/api/state audio repeats the /healthz audio note "
              f"({state_audio.get('note')!r} vs "
              f"{health_services.get('audio_note')!r})")
        check(bool(state_audio.get("note")) or
              health_services.get("audio") != "none",
              f"a host without audio says why in /api/state too "
              f"({state_audio.get('note')!r})")
        check(isinstance(state_audio.get("available"), bool),
              f"/api/state audio says whether it is available "
              f"({state_audio.get('available')!r})")
        # /api/info is the machine-readable capability snapshot; it already
        # names the input/clipboard/capture backends, so audio must join them
        # with the same backend name and reason /healthz reports.
        info = http_json(port, "/api/info", token=api_token)
        info_input = info.get("input") or {}
        check(info_input.get("backend", "") ==
              health_services.get("input", ""),
              f"/api/info names the same input backend as /healthz "
              f"({info_input.get('backend')!r} vs "
              f"{health_services.get('input')!r})")
        check(info_input.get("backend", "") ==
              stats_input.get("backend", ""),
              f"/api/info input backend agrees with /api/stats "
              f"({info_input.get('backend')!r} vs "
              f"{stats_input.get('backend')!r})")
        check(isinstance(info_input.get("available"), bool),
              f"/api/info input says whether it is available "
              f"({info_input.get('available')!r})")
        check(info_input.get("note", "") ==
              health_services.get("input_note", ""),
              f"/api/info input repeats the /healthz input note "
              f"({info_input.get('note')!r} vs "
              f"{health_services.get('input_note')!r})")
        # /api/state and /api/device are polled before any session exists; the
        # input chip reads the same backend and reach note /healthz reports.
        state_input = http_json(port, "/api/state").get("input") or {}
        check(state_input.get("backend", "") ==
              health_services.get("input", ""),
              f"/api/state names the same input backend as /healthz "
              f"({state_input.get('backend')!r} vs "
              f"{health_services.get('input')!r})")
        check(isinstance(state_input.get("available"), bool),
              f"/api/state input says whether it is available "
              f"({state_input.get('available')!r})")
        check(state_input.get("note", "") ==
              health_services.get("input_note", ""),
              f"/api/state input repeats the /healthz input note "
              f"({state_input.get('note')!r} vs "
              f"{health_services.get('input_note')!r})")
        device_input = device.get("input") or {}
        check(device_input.get("backend", "") ==
              health_services.get("input", ""),
              f"/api/device names the same input backend as /healthz "
              f"({device_input.get('backend')!r} vs "
              f"{health_services.get('input')!r})")
        check(device_input.get("available") == state_input.get("available"),
              f"/api/device agrees with /api/state on input availability "
              f"({device_input.get('available')!r} vs "
              f"{state_input.get('available')!r})")
        check(device_input.get("note", "") ==
              health_services.get("input_note", ""),
              f"/api/device input repeats the /healthz input note "
              f"({device_input.get('note')!r} vs "
              f"{health_services.get('input_note')!r})")
        # The clipboard has the same three-way agreement: the backend name and
        # the reach-or-reason note come from one place, so a Wayland bridge or
        # a backend that never started reads the same on every endpoint.
        stats_clipboard = http_json(port, "/api/stats",
                                    token=api_token).get("clipboard") or {}
        check(stats_clipboard.get("backend", "") ==
              health_services.get("clipboard", ""),
              f"/api/stats names the same clipboard backend as /healthz "
              f"({stats_clipboard.get('backend')!r} vs "
              f"{health_services.get('clipboard')!r})")
        check(stats_clipboard.get("note", "") ==
              health_services.get("clipboard_note", ""),
              f"/api/stats clipboard repeats the /healthz clipboard note "
              f"({stats_clipboard.get('note')!r} vs "
              f"{health_services.get('clipboard_note')!r})")
        state_clipboard = http_json(port, "/api/state").get("clipboard") or {}
        check(state_clipboard.get("note", "") ==
              health_services.get("clipboard_note", ""),
              f"/api/state clipboard repeats the /healthz clipboard note "
              f"({state_clipboard.get('note')!r} vs "
              f"{health_services.get('clipboard_note')!r})")
        check(state_clipboard.get("backend", "") ==
              health_services.get("clipboard", ""),
              f"/api/state names the same clipboard backend as /healthz "
              f"({state_clipboard.get('backend')!r} vs "
              f"{health_services.get('clipboard')!r})")
        check(isinstance(state_clipboard.get("available"), bool),
              f"/api/state clipboard says whether it is available "
              f"({state_clipboard.get('available')!r})")
        info_clipboard = info.get("clipboard") or {}
        check(info_clipboard.get("backend", "") ==
              health_services.get("clipboard", ""),
              f"/api/info names the same clipboard backend as /healthz "
              f"({info_clipboard.get('backend')!r} vs "
              f"{health_services.get('clipboard')!r})")
        check(isinstance(info_clipboard.get("available"), bool),
              f"/api/info clipboard says whether it is available "
              f"({info_clipboard.get('available')!r})")
        check(state_clipboard.get("available") ==
              info_clipboard.get("available"),
              f"/api/state clipboard availability agrees with /api/info "
              f"({state_clipboard.get('available')!r} vs "
              f"{info_clipboard.get('available')!r})")
        check(info_clipboard.get("note", "") ==
              health_services.get("clipboard_note", ""),
              f"/api/info clipboard repeats the /healthz clipboard note "
              f"({info_clipboard.get('note')!r} vs "
              f"{health_services.get('clipboard_note')!r})")
        # The capture object has the same three-way agreement as input and
        # clipboard: /api/stats and /api/info must carry the availability bit
        # and the reason /healthz already explains capture with, so the stats
        # card can hover the backend line and a monitor reading only /api/info
        # does not mistake a synthetic fallback for a real grabber.
        stats_capture = http_json(port, "/api/stats",
                                  token=api_token).get("capture") or {}
        check(stats_capture.get("backend", "") ==
              health_services.get("capture", ""),
              f"/api/stats names the same capture backend as /healthz "
              f"({stats_capture.get('backend')!r} vs "
              f"{health_services.get('capture')!r})")
        check(isinstance(stats_capture.get("available"), bool),
              f"/api/stats capture says whether it is available "
              f"({stats_capture.get('available')!r})")
        check(stats_capture.get("available") == pc_state.get("available"),
              f"/api/stats agrees with /api/state on capture availability "
              f"({stats_capture.get('available')!r} vs "
              f"{pc_state.get('available')!r})")
        check(stats_capture.get("note", "") ==
              health_services.get("capture_note", ""),
              f"/api/stats repeats the capture reason "
              f"({stats_capture.get('note')!r} vs "
              f"{health_services.get('capture_note')!r})")
        info_capture = info.get("capture") or {}
        check(info_capture.get("backend", "") ==
              health_services.get("capture", ""),
              f"/api/info names the same capture backend as /healthz "
              f"({info_capture.get('backend')!r} vs "
              f"{health_services.get('capture')!r})")
        check(isinstance(info_capture.get("available"), bool),
              f"/api/info capture says whether it is available "
              f"({info_capture.get('available')!r})")
        check(info_capture.get("available") == pc_state.get("available"),
              f"/api/info agrees with /api/state on capture availability "
              f"({info_capture.get('available')!r} vs "
              f"{pc_state.get('available')!r})")
        check(info_capture.get("note", "") ==
              health_services.get("capture_note", ""),
              f"/api/info repeats the capture reason "
              f"({info_capture.get('note')!r} vs "
              f"{health_services.get('capture_note')!r})")
        info_audio = info.get("audio") or {}
        check(info_audio.get("backend", "") ==
              health_services.get("audio", ""),
              f"/api/info names the same audio backend as /healthz "
              f"({info_audio.get('backend')!r} vs "
              f"{health_services.get('audio')!r})")
        check(info_audio.get("note", "") ==
              health_services.get("audio_note", ""),
              f"/api/info audio repeats the /healthz audio note "
              f"({info_audio.get('note')!r} vs "
              f"{health_services.get('audio_note')!r})")
        check(bool(info_audio.get("note")) or
              health_services.get("audio") != "none",
              f"a host without audio says why in /api/info too "
              f"({info_audio.get('note')!r})")
        check(isinstance(info_audio.get("available"), bool),
              f"/api/info audio says whether it is available "
              f"({info_audio.get('available')!r})")
        # The same boolean sits in the capability snapshot next to the other
        # platform services, so a monitor can read capabilities.audio alone.
        info_caps = info.get("capabilities") or {}
        check(isinstance(info_caps.get("audio"), bool),
              f"/api/info capabilities say whether audio is available "
              f"({info_caps.get('audio')!r})")
        check(info_caps.get("audio") == info_audio.get("available"),
              f"/api/info audio capability matches the audio object "
              f"({info_caps.get('audio')!r} vs "
              f"{info_audio.get('available')!r})")
        check(info_caps.get("audio") == state_audio.get("available"),
              f"/api/info audio capability matches /api/state "
              f"({info_caps.get('audio')!r} vs "
              f"{state_audio.get('available')!r})")
        check(health_services.get("audio") != "none" or
              info_caps.get("audio") is False,
              f"a host without audio does not claim audio in /api/info "
              f"({info_caps.get('audio')!r})")
        # The home page reads /api/device to draw its capability chips; the
        # audio chip must agree with the audio object /api/state exposes.
        device_caps = device.get("capabilities") or {}
        check(isinstance(device_caps.get("audio"), bool),
              f"/api/device capabilities say whether audio is available "
              f"({device_caps.get('audio')!r})")
        check(device_caps.get("audio") == state_audio.get("available"),
              f"/api/device audio capability matches /api/state "
              f"({device_caps.get('audio')!r} vs "
              f"{state_audio.get('available')!r})")
        check(health_services.get("audio") != "none" or
              device_caps.get("audio") is False,
              f"a host without audio does not claim audio in /api/device "
              f"({device_caps.get('audio')!r})")
        # The home page's capability chip gets its tooltip from this object:
        # same backend name and reason as /healthz and /api/state, so the
        # page can name the loopback backend before any session exists.
        device_audio = device.get("audio") or {}
        check(device_audio.get("backend", "") ==
              health_services.get("audio", ""),
              f"/api/device names the same audio backend as /healthz "
              f"({device_audio.get('backend')!r} vs "
              f"{health_services.get('audio')!r})")
        check(device_audio.get("backend", "") ==
              state_audio.get("backend", ""),
              f"/api/device audio backend agrees with /api/state "
              f"({device_audio.get('backend')!r} vs "
              f"{state_audio.get('backend')!r})")
        check(device_audio.get("note", "") ==
              health_services.get("audio_note", ""),
              f"/api/device audio repeats the /healthz audio note "
              f"({device_audio.get('note')!r} vs "
              f"{health_services.get('audio_note')!r})")
        check(isinstance(device_audio.get("available"), bool),
              f"/api/device audio says whether it is available "
              f"({device_audio.get('available')!r})")
        check(device_audio.get("available") == device_caps.get("audio"),
              f"/api/device audio.available matches its capability flag "
              f"({device_audio.get('available')!r} vs "
              f"{device_caps.get('audio')!r})")
        check(bool(device_audio.get("note")) or
              health_services.get("audio") != "none",
              f"a host without audio says why in /api/device too "
              f"({device_audio.get('note')!r})")
        # The home clipboard chip reads the same block: backend name and
        # reach-or-reason note as /healthz and /api/state, so the chip can
        # explain itself before a session exists.
        device_clipboard = device.get("clipboard") or {}
        check(device_clipboard.get("backend", "") ==
              health_services.get("clipboard", ""),
              f"/api/device names the same clipboard backend as /healthz "
              f"({device_clipboard.get('backend')!r} vs "
              f"{health_services.get('clipboard')!r})")
        check(device_clipboard.get("backend", "") ==
              stats_clipboard.get("backend", ""),
              f"/api/device clipboard backend agrees with /api/stats "
              f"({device_clipboard.get('backend')!r} vs "
              f"{stats_clipboard.get('backend')!r})")
        check(device_clipboard.get("note", "") ==
              health_services.get("clipboard_note", ""),
              f"/api/device clipboard repeats the /healthz clipboard note "
              f"({device_clipboard.get('note')!r} vs "
              f"{health_services.get('clipboard_note')!r})")
        check(isinstance(device_clipboard.get("available"), bool),
              f"/api/device clipboard says whether it is available "
              f"({device_clipboard.get('available')!r})")
        check(device_clipboard.get("available") ==
              state_clipboard.get("available"),
              f"/api/device clipboard.available matches /api/state "
              f"({device_clipboard.get('available')!r} vs "
              f"{state_clipboard.get('available')!r})")
        check(device_clipboard.get("available") ==
              device_caps.get("clipboard"),
              f"/api/device clipboard.available matches its capability flag "
              f"({device_clipboard.get('available')!r} vs "
              f"{device_caps.get('clipboard')!r})")
        check(desktop.get("welcome_capture_note", "") ==
              health_services.get("capture_note", ""),
              f"welcome repeats the capture reason /healthz gives "
              f"({desktop.get('welcome_capture_note')!r} vs "
              f"{health_services.get('capture_note')!r})")
        # The viewer toolbar hides the audio button when the host has no
        # audio; the welcome has to say why so the page can explain the
        # missing control instead of leaving it out silently.
        if desktop.get("welcome_audio") is False and \
                health_services.get("audio") == "none":
            check(desktop.get("welcome_audio_note", "") ==
                  health_services.get("audio_note", ""),
                  f"welcome repeats the audio reason /healthz gives "
                  f"({desktop.get('welcome_audio_note')!r} vs "
                  f"{health_services.get('audio_note')!r})")
            check(bool(desktop.get("welcome_audio_note", "")),
                  "an audio-less host names the reason in the welcome")
        # The other half of the same question: a host with loopback names the
        # backend that records it, the same one /healthz and /api/stats report,
        # so a viewer that shows "pulse" doesn't have to poll the stats API.
        if desktop.get("welcome_audio") is True:
            backend_name = desktop.get("welcome_audio_backend", "")
            check(backend_name == health_services.get("audio"),
                  f"welcome names the audio backend /healthz reports "
                  f"({backend_name!r} vs {health_services.get('audio')!r})")
            check(backend_name == stats_audio.get("backend"),
                  f"welcome audio backend agrees with /api/stats "
                  f"({backend_name!r} vs {stats_audio.get('backend')!r})")
        check(desktop["frames"] > 0,
              f"desktop session received frames ({desktop['frames']} frames, {desktop['bytes']} bytes)")
        backend = desktop.get("backend", "")
        if args.expect_desktop:
            # The host only publishes the backend while it is capturing; an
            # empty field means it did not answer that query, not that the
            # capture is fake. A backend that names the synthetic fallback is
            # a real failure: the job exists to prove real capture works.
            check(backend != "synthetic",
                  f"capture is not the synthetic fallback (backend={backend or 'unreported'})")
        print(f"note: capture backend = {backend or 'unreported'}")

        # M1 acceptance: the first picture must arrive inside the LAN budget.
        # desktop_session reads the host's own connect-to-first-wire-frame
        # latency from /api/stats while the socket is still live.
        first_frame = int(desktop.get("first_frame_ms", 0))
        check(first_frame > 0,
              f"host recorded the first-frame latency ({first_frame} ms)")
        check(0 < first_frame <= 800,
              f"first frame reached the wire within 800 ms ({first_frame} ms)")
        print(f"note: host-side first frame {first_frame} ms (budget 800 ms)")

        # The liveness verdict, read while that same desktop session was live.
        # `paused` here would mean the wake-up never reached the capture thread,
        # `stalled` that the reads stopped while a viewer waited; both are real
        # failures rather than a still desktop (which reads `idle`).
        check(desktop.get("capture_active") is True,
              f"a live desktop viewer keeps capture awake "
              f"(active={desktop.get('capture_active')})")
        check(desktop.get("capture_state") in {"live", "idle"},
              f"a live desktop session reports live or idle capture "
              f"({desktop.get('capture_state')})")
        print(f"note: capture state during the session "
              f"{desktop.get('capture_state')}")

        # The verdict a viewer can see without the host's stats page: the same
        # once-a-second message that already carries the rate now names the
        # state, so a viewer frozen on the last frame can say why. Checked on a
        # socket opened for this alone, because the desktop session above stops
        # reading as soon as it has three frames.
        token = http_json(port, "/api/device")["code"]["value"]
        stats_msg = asyncio.run(capture_stats_probe(port, token, api_token))
        check(stats_msg["error"] is None,
              f"capture-stats probe has no host error ({stats_msg['error']})")
        check(stats_msg["state"] in {"live", "idle", "paused", "stalled",
                                     "unknown"},
              f"a viewer is told the host's capture verdict "
              f"({stats_msg['state']})")
        check(stats_msg["state"] in {"live", "idle"},
              f"a watching viewer is told the capture is running "
              f"({stats_msg['state']})")
        check(stats_msg["active"] is True,
              f"capture-stats says the capture thread is awake "
              f"(active={stats_msg['active']})")
        check(stats_msg["api_state"] in {None, "live", "idle"},
              f"the stats page agrees the capture is running "
              f"({stats_msg['api_state']})")
        print(f"note: viewer-facing capture-stats state={stats_msg['state']} "
              f"active={stats_msg['active']} fps={stats_msg['fps']} "
              f"(api {stats_msg['api_state']})")

        # M2: the per-channel backlog must be observable per viewer, not only
        # as a host-wide aggregate. Both fields are answers even when idle
        # (0 drops, 0 bytes); a missing key means the panel cannot attribute
        # backpressure to the session that caused it.
        egress_drops = desktop.get("egress_drops")
        backlog_bytes = desktop.get("backlog_bytes")
        control_backlog = desktop.get("control_backlog_bytes")
        check(isinstance(egress_drops, int) and egress_drops >= 0,
              f"stats report this viewer's egress drops ({egress_drops!r})")
        check(isinstance(backlog_bytes, int) and backlog_bytes >= 0,
              f"stats report this viewer's video backlog ({backlog_bytes!r})")
        # Reliable traffic has its own queue: terminal output and clipboard
        # sync are never dropped, so a slow viewer shows up here as bytes
        # waiting, not as frames lost.
        check(isinstance(control_backlog, int) and control_backlog >= 0,
              f"stats report this viewer's control backlog ({control_backlog!r})")
        print(f"note: egress drops {egress_drops}, video backlog "
              f"{backlog_bytes} bytes, control backlog {control_backlog} bytes")

        # The input counter the panel shows must reflect the event this session
        # sent. Zero means the host never saw it (the "drag stopped moving"
        # report), not merely that the panel is stale.
        input_events = int(desktop.get("input_events", 0))
        input_age = int(desktop.get("input_age_ms", 0))
        check(input_events >= 1,
              f"host counted the input event this viewer sent ({input_events})")
        check(0 <= input_age <= 5000,
              f"last input event is recent ({input_age} ms)")
        print(f"note: host saw {input_events} input event(s), "
              f"last one {input_age} ms ago")

        # Soak budget: the host reports its own resident set, so a leak shows
        # up in /api/stats instead of only in an external ps. 0 means the
        # platform refused to answer, which is a failure for this check.
        try:
            totals = http_json(port, "/api/stats", token=api_token).get("totals") or {}
        except Exception:
            totals = {}
        rss = int(totals.get("rss_bytes", 0))
        check(rss > 0, f"host reports its resident set ({rss} bytes)")
        check(rss < 600 * 1024 * 1024,
              f"host resident set stays under the 600 MB budget ({rss} bytes)")
        print(f"note: host resident set {rss / (1024 * 1024):.1f} MiB (budget 600 MiB)")
        # A poll only sees the moment it lands; the ceiling is about the worst
        # moment, so the host also reports its high-water mark. It has to be
        # real, cover the current reading, and stay under the same budget.
        rss_peak = int(totals.get("rss_peak_bytes", 0))
        check(rss_peak > 0,
              f"host reports its peak resident set ({rss_peak} bytes)")
        check(rss_peak >= rss,
              f"peak resident set covers the current one ({rss_peak} >= {rss})")
        check(rss_peak < 600 * 1024 * 1024,
              f"peak resident set stays under the 600 MB budget ({rss_peak} bytes)")
        print(f"note: host peak resident set {rss_peak / (1024 * 1024):.1f} MiB "
              f"(budget 600 MiB)")

        # Monitors are host-wide and come from the same list a welcome carries.
        # A backend that cannot enumerate must report count 0; reporting one
        # fabricated screen would hide a real multi-monitor regression.
        try:
            display = http_json(port, "/api/stats", token=api_token).get("display") or {}
        except Exception:
            display = {}
        display_count = int(display.get("count", 0))
        current_display = int(display.get("current", -1))
        display_items = display.get("items") or []
        check(display_count > 0, f"host lists its monitors ({display_count})")
        check(len(display_items) == display_count,
              f"monitor list matches the count ({len(display_items)} vs {display_count})")
        check(0 <= current_display < display_count,
              f"captured monitor index is in the list (#{current_display} of {display_count})")
        check(int(display.get("width", 0)) > 0 and int(display.get("height", 0)) > 0,
              f"host reports the captured monitor size "
              f"({display.get('width')}x{display.get('height')})")
        if display_count > 0:
            check(sum(1 for item in display_items if item.get("current")) == 1,
                  "exactly one monitor is marked current")
        print(f"note: {display_count} monitor(s), capturing #{current_display} "
              f"{display.get('width')}x{display.get('height')}")

        # The other host endpoints carry the same display block from one shared
        # builder, so the home page and a monitor never read a different
        # resolution or monitor list than /api/stats reports.
        for display_path, display_token in (
                ("/api/state", ""),
                ("/api/device", ""),
                ("/api/info", api_token)):
            try:
                other_display = http_json(
                    port, display_path, token=display_token).get("display")
            except Exception:
                other_display = None
            check(other_display == display,
                  f"{display_path} display block matches /api/stats")

        # The host turns the two liveness ages into one verdict, so the panel,
        # the `video.pipeline` line and this suite cannot disagree about what a
        # still desktop looks like. `capture.active` is the expectation behind
        # it: with no viewer the capture thread sleeps and a long age is by
        # design, not a stall. `paused` and `active=false` are the same fact, so
        # the two fields must never contradict each other.
        try:
            host_stats = http_json(port, "/api/stats", token=api_token)
        except Exception:
            host_stats = {}
        pipeline = host_stats.get("pipeline") or {}
        state = pipeline.get("state")
        capture_active = (host_stats.get("capture") or {}).get("active")
        check(state in {"live", "idle", "paused", "stalled", "unknown"},
              f"/api/stats pipeline carries the capture verdict ({state})")
        check(isinstance(capture_active, bool),
              f"/api/stats capture says whether reads are expected "
              f"({capture_active})")
        if capture_active is False:
            check(state == "paused",
                  f"a host whose capture thread sleeps reports paused "
                  f"({state})")
        if state == "paused":
            check(capture_active is False,
                  f"paused implies the capture thread is asleep "
                  f"(active={capture_active})")
        print(f"note: capture state between sessions {state} "
              f"(active={capture_active}, "
              f"since_read_ms={pipeline.get('since_read_ms')}, "
              f"since_frame_ms={pipeline.get('since_frame_ms')})")

        # The capture section carries the same read counters the pipeline line
        # logs. A panel (and this suite) can then tell partial reads from whole
        # screen reads without opening the log. Which names are valid depends
        # on the backend: X11 reports damage, Windows reports DXGI dirty rects,
        # and a host that only samples on the frame clock says timer-only.
        try:
            capture_stats = http_json(port, "/api/stats",
                                      token=api_token).get("capture") or {}
        except Exception:
            capture_stats = {}
        check({"full_grabs", "rect_grabs", "tile_scan", "tile_total"} <=
              set(capture_stats),
              f"/api/stats capture carries the read counters "
              f"({sorted(capture_stats)})")
        # The third half of the same story: slots the damage source ruled out
        # before reading anything. Without it a still desktop that keeps
        # reading at the frame rate looks identical to a healthy one.
        check("grab_skips" in capture_stats,
              f"/api/stats capture counts the slots it skipped "
              f"({sorted(capture_stats)})")
        tile_total = int(capture_stats.get("tile_total", 0))
        tile_scan = int(capture_stats.get("tile_scan", 0))
        frames = int(capture_stats.get("frames", 0))
        # A keyframe marks every tile dirty without comparing any, so 0 is a
        # valid scan; what must never happen is a scan wider than the screen.
        check(0 <= tile_scan <= tile_total,
              f"tile scan is within the screen's tiles ({tile_scan}/{tile_total})")
        damage = capture_stats.get("damage")
        reads = int(capture_stats.get("full_grabs", 0)) + int(
            capture_stats.get("rect_grabs", 0))
        if frames > 0:
            # A published frame means the source read the screen at least
            # once, so the counters must agree with it.
            check(tile_total > 0 and reads > 0,
                  f"capture counted the reads behind {frames} frame(s) "
                  f"({reads} reads, {tile_total} tiles)")
        else:
            # Windows tears the capture down with the session, so a host polled
            # between sessions has nothing to count. Saying so is the point.
            print("note: capture has no frame yet; read counters are 0")
        if str(capture_stats.get("backend", "")).startswith("x11"):
            check(damage in ("xcb", "timer-only"),
                  f"X11 capture names its change source ({damage!r})")
        if damage is not None:
            # One vocabulary across platforms: a new backend must add its name
            # here rather than invent one a panel cannot render.
            check(damage in ("xcb", "timer-only", "dxgi"),
                  f"capture names a known change source ({damage!r})")
        # What the damage source reported, in the same shape everywhere: how
        # many rectangles and how much of the screen their union covers. A slot
        # that read everything because two changes were far apart shows up here
        # instead of looking like damage that never arrived.
        check({"damage_rects", "damage_area"} <= set(capture_stats),
              f"/api/stats capture reports what damage named "
              f"({sorted(capture_stats)})")
        damage_rects = int(capture_stats.get("damage_rects", 0))
        damage_area = int(capture_stats.get("damage_area", 0))
        check(damage_area >= 0 and (damage_rects == 0 or damage_area > 0),
              f"damage area matches the rectangles it came from "
              f"({damage_rects} rects, {damage_area} px)")
        print(f"note: capture damage={damage} full={capture_stats.get('full_grabs')} "
              f"rect={capture_stats.get('rect_grabs')} "
              f"tile_scan={tile_scan}/{tile_total} "
              f"damage_rects={damage_rects} damage_area={damage_area}")

        # M1 acceptance for the capture path: a desktop nobody is touching must
        # not be read at the frame rate. The damage watch is what makes that
        # possible, so the windows say which way the host was watching and the
        # read rate decides; the healthiest window is the one judged, because
        # the runner's own desktop can repaint once.
        windows = [w for w in desktop.get("idle_windows", [])
                   if w.get("seconds", 0) > 0]
        if windows:
            for w in windows:
                print(f"note: still desktop {w['seconds']:.1f}s "
                      f"damage={w['damage'] or 'none'} reads={w['reads']} "
                      f"skipped={w['skips']} "
                      f"reads_per_s={w['reads'] / w['seconds']:.2f}")
            watch = windows[-1].get("damage")
            best = min(windows, key=lambda w: w["reads"] / w["seconds"])
            rate = best["reads"] / best["seconds"]
            if watch == "xcb":
                # One read per second is the keepalive that keeps a missed
                # DAMAGE event from freezing the picture; every other slot is
                # skipped. 3/s leaves room for a keyframe or a repaint landing
                # in the window and still fails a loop that reads per frame.
                check(rate <= 3.0,
                      f"a still desktop is not read at the frame rate "
                      f"({rate:.2f} reads/s, best of {len(windows)} window(s))")
                check(best["skips"] > 0 or best["reads"] <= 2,
                      f"the damage watch lets a still desktop skip reads "
                      f"({best['skips']} slot(s) skipped in "
                      f"{best['seconds']:.1f}s)")
            else:
                print("note: no damage watch on this host; idle read rate "
                      "is not judged")

        # Host CPU is a cumulative counter divided by the wall-clock interval,
        # so the first poll after startup only primes the sampler. Poll until a
        # real share appears, then bound it by the machine's core count: a
        # multi-threaded encoder may legitimately exceed 100%.
        cpu = None
        for _ in range(8):
            try:
                totals = http_json(port, "/api/stats", token=api_token).get("totals") or {}
            except Exception:
                totals = {}
            if totals.get("cpu_measured"):
                cpu = float(totals.get("cpu_percent", 0.0))
                break
            time.sleep(0.5)
        check(cpu is not None, "host reports its own CPU use after a sample interval")
        if cpu is not None:
            cores = os.cpu_count() or 1
            check(0.0 <= cpu <= 100.0 * cores + 1.0,
                  f"host CPU share stays within {cores} cores ({cpu:.0f}%)")
            print(f"note: host CPU {cpu:.0f}% of one core on a {cores}-core machine")

        # M1 acceptance: a viewer that dropped must be back within 1.5 s, with
        # a picture. The metric is the first frame after the reconnect, not the
        # welcome: a welcome without a frame is exactly the black-screen case.
        resume_token = desktop.get("session_token", "")
        if check(bool(resume_token), "desktop welcome handed out a resume token"):
            reconnect = asyncio.run(reconnect_session(port, resume_token,
                                                      args.timeout))
            check(reconnect["error"] is None,
                  f"reconnect with the resume token has no host error "
                  f"({reconnect['error']})")
            check(reconnect["frames"] > 0,
                  f"reconnect resumed video ({reconnect['frames']} frames)")
            check(reconnect["ms"] > 0 and reconnect["ms"] <= 1500.0,
                  f"reconnect reached the first frame within 1.5 s "
                  f"({reconnect['ms']:.1f} ms, welcome at "
                  f"{reconnect['welcome_ms']:.1f} ms)")
            print(f"note: reconnect first frame {reconnect['ms']:.0f} ms "
                  f"(budget 1500 ms), welcome {reconnect['welcome_ms']:.0f} ms")

        # A second code: the first one was spent by the desktop session.
        token = http_json(port, "/api/device")["code"]["value"]
        terminal = asyncio.run(terminal_session(port, token, args.timeout))
        if terminal["error"] and "terminal_unavailable" in terminal["error"]:
            # A service-owned core in a session without a desktop cannot create
            # a PTY by design; that is a documented answer, not a failure.
            print(f"note: terminal unavailable by design ({terminal['error']})")
        else:
            check(terminal["opened"], "terminal session opened")
            if "FUNC-TERM-42" not in terminal["output"]:
                print(f"terminal saw: {terminal['output']!r}", file=sys.stderr)
            echoed = "FUNC-TERM-42" in terminal["output"]
            if args.allow_terminal_input_unverified and not echoed:
                check(len(terminal["output"]) > 0,
                      f"terminal emitted output ({len(terminal['output'])} bytes)")
                print("note: terminal input could not be confirmed in this "
                      "session (no interactive console); font/echo covered on "
                      "real hardware")
            else:
                if not echoed:
                    print(f"terminal saw: {terminal['output']!r}", file=sys.stderr)
                check(echoed,
                      f"terminal echoed the command output ({len(terminal['output'])} bytes)")

        # M2: the same terminal over the session socket. A viewer that declares
        # `terminal` in hello must get the channel granted, open a shell, type
        # into it and re-attach from byte 0 without a second connection.
        if not (terminal["error"] and "terminal_unavailable" in terminal["error"]):
            token = http_json(port, "/api/device")["code"]["value"]
            channel = asyncio.run(terminal_channel_session(port, token, args.timeout))
            check(channel["error"] is None,
                  f"terminal channel has no host error ({channel['error']})")
            check((channel["welcome_channels"] or {}).get("terminal") is True,
                  f"welcome grants the terminal channel ({channel['welcome_channels']})")
            check(channel["declared"] is True,
                  "welcome says the channel set came from hello")
            check(channel["opened"], "term-open on the session socket opened a terminal")
            if not channel["input_verified"]:
                print(f"terminal channel saw: {channel['output']!r}", file=sys.stderr)
            if args.allow_terminal_input_unverified and not channel["input_verified"]:
                check(len(channel["output"]) > 0,
                      f"terminal channel emitted output ({len(channel['output'])} bytes)")
                print("note: terminal channel input could not be confirmed in this "
                      "session (no interactive console); echo covered on real hardware")
            else:
                check(channel["input_verified"],
                      f"terminal channel echoed the command output ({len(channel['output'])} bytes)")
            check(channel["attached"] is True and channel["seq"] == 0,
                  f"term-attach answered with a receipt from byte 0 (seq={channel['seq']})")
            if args.allow_terminal_input_unverified and not channel["input_verified"]:
                check(len(channel["replay"]) > 0,
                      f"term-attach replayed the transcript ({len(channel['replay'])} bytes)")
            else:
                check("FUNC-TERM-42" in channel["replay"],
                      f"term-attach replayed the transcript from byte 0 ({len(channel['replay'])} bytes)")

            # A viewer that did not ask for the channel must be refused by name.
            token = http_json(port, "/api/device")["code"]["value"]
            refused = asyncio.run(terminal_channel_off_session(port, token))
            check(refused["error"] is not None and "channel_off" in refused["error"],
                  f"term-open without the channel is refused ({refused['error']})")

        # M2: file traffic belongs to the `files` channel. A viewer that did
        # not declare it is answered by name; a viewer that did gets the
        # listing over the same session socket.
        token = http_json(port, "/api/device")["code"]["value"]
        off = asyncio.run(files_channel_session(port, token, ["video"],
                                               args.timeout))
        refused = off["reply"] or {}
        check(off["error"] is None,
              f"file probe without the channel has no host error ({off['error']})")
        check(refused.get("action") == "browse" and refused.get("ok") is False
              and refused.get("code") == "channel_off",
              f"browse without the files channel is refused by name ({refused})")
        token = http_json(port, "/api/device")["code"]["value"]
        on = asyncio.run(files_channel_session(port, token,
                                              ["video", "files"], args.timeout))
        allowed = on["reply"] or {}
        check(on["error"] is None,
              f"file probe with the channel has no host error ({on['error']})")
        check(allowed.get("action") == "listing" and allowed.get("ok") is True,
              f"browse with the files channel lists the root ({allowed.get('action')}, "
              f"{len(allowed.get('entries') or [])} entries)")

        # Upload several files in a row over one files-channel session. The
        # second round uses another name and the third repeats the first name:
        # every round must land byte-for-byte, and the duplicate must get its
        # own path instead of overwriting or failing. Run the whole case twice
        # (two independent sessions into the same folder) so a stale slot,
        # offset or one-shot session cannot hide behind a single pass.
        upload_dir = os.path.join(workdir, "files-upload-check")
        os.makedirs(upload_dir, exist_ok=True)
        uploaded_runs = []
        for _ in range(2):
            # The device code is single-use; each round opens its own session.
            round_token = http_json(port, "/api/device")["code"]["value"]
            uploaded_runs.append(asyncio.run(files_upload_rounds_session(
                port, round_token, ["video", "files"], upload_dir,
                args.timeout)))
        uploads = [item for run in uploaded_runs
                   for item in (run.get("uploads") or [])]
        for round_index, uploaded in enumerate(uploaded_runs, start=1):
            check(uploaded["error"] is None,
                  f"files channel uploads in a row have no host error "
                  f"(round {round_index}: {uploaded['error']})")
        check(len(uploads) == 10 and
              all(item.get("ok") and item.get("sha256") for item in uploads),
              f"files channel stores every upload byte-for-byte with a "
              f"matching SHA-256 across two rounds "
              f"({[(item.get('name'), item.get('ok'), item.get('sha256')) for item in uploads]})")
        check(len({item.get("path") for item in uploads}) == 10,
              f"a repeated upload name gets its own file and a cancelled "
              f"upload re-sends cleanly across rounds "
              f"({[item.get('path') for item in uploads]})")

        # Clipboard file pulls travel in `file` messages but belong to the
        # clipboard channel: they still reach the host without `files`.
        token = http_json(port, "/api/device")["code"]["value"]
        clip = asyncio.run(clipboard_file_pull_session(
            port, token, ["video", "clipboard"], args.timeout))
        check(clip["error"] is None,
              f"clipboard file pull without files has no host error ({clip['error']})")
        check(clip["status"] == 2,
              f"clipboard file pull answered gone for an unknown id (status={clip['status']})")

        # M2: input, clipboard and chat are channels too. A viewer that left one
        # out is refused by name; the same message on a declared channel is not.
        input_move = {"type": "input", "k": "move", "x": 4, "y": 4}
        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "clipboard"], input_move, args.timeout))
        check(gate["error"] is not None and "channel_off" in gate["error"],
              f"input without the input channel is refused ({gate['error']})")
        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "input"], input_move, args.timeout))
        check(gate["error"] is None or "channel_off" not in gate["error"],
              f"input with the input channel is not refused by channel ({gate['error']})")

        # A viewer holding the pointer captive reports steps, not positions.
        # The host has to move its own pointer by that step, and the proof is
        # the host's own cursor report, not what the page sent. Cursor reports
        # only flow on a host that tracks the remote cursor, so this check runs
        # its own host instead of switching the shared one.
        rel_port = free_port()
        rel_dir = os.path.join(workdir, "relative")
        os.makedirs(rel_dir, exist_ok=True)
        with open(os.path.join(rel_dir, "settings"), "w",
                  encoding="ascii") as rel_settings:
            rel_settings.write("allow_remote_access=1\nallow_web_client=1\n"
                               "show_remote_cursor=1\n")
        saved_curve = flatten_windows_pointer_curve()
        rel_core = None
        try:
            rel_core = start_core(args.core, rel_dir, rel_port, ["--no-clipboard"])
            if check(wait_for_host(rel_port, time.time() + 20),
                     "the cursor-reporting host answers /healthz"):
                relative = asyncio.run(
                    relative_pointer_session(rel_port, args.timeout))
                check(relative["error"] is None,
                      "relative pointer session has no host error "
                      f"({relative['error']})")
                check(isinstance(relative["welcome"].get("input_relative"), bool),
                      "welcome says whether relative motion works "
                      f"({relative['welcome'].get('input_relative')!r})")
                if relative["welcome"].get("input_relative") is not True:
                    print("note: host has no relative pointer backend "
                          f"(input={relative['welcome'].get('input_backend')}); "
                          "pointer lock not exercised")
                elif (relative["welcome"].get("tiles") or {}).get(
                        "remote_cursor") is not True:
                    print("note: host does not track the remote cursor, so a "
                          "step cannot be measured from its own reports")
                elif relative["after"] is None:
                    print("note: host sent no cursor position "
                          f"({'; '.join(relative['notes'])}); "
                          "relative motion not measured")
                else:
                    check(relative["after"] == relative["expected"],
                          "a 10% step moves the host pointer by 10% of the "
                          f"display ({relative['center']} -> "
                          f"{relative['after']}, expected "
                          f"{relative['expected']} on {relative['size']})")
        finally:
            restore_windows_pointer_curve(saved_curve)
            if rel_core is not None:
                rel_core.terminate()
                try:
                    rel_core.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    rel_core.kill()

        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "files"],
            {"type": "clipboard-sync", "text": "FUNC-CLIP-OFF"}, args.timeout))
        check(gate["error"] is not None and "channel_off" in gate["error"],
              f"clipboard-sync without the clipboard channel is refused ({gate['error']})")

        # A granted subset must be explainable: a chat-intent page that still
        # lists `video` gets it stripped by the intent rule, and the welcome
        # has to say so rather than leaving the page to guess.
        token = http_json(port, "/api/device")["code"]["value"]
        refusal = asyncio.run(channel_refusal_session(
            port, token, "chat", ["video", "chat"], args.timeout, api_token))
        check(refusal["error"] is None,
              f"refusal probe has no host error ({refusal['error']})")
        check((refusal["channels"] or {}).get("video") is False,
              f"welcome does not grant video to a chat intent "
              f"({refusal['channels']})")
        check((refusal["channels"] or {}).get("chat") is True,
              f"welcome grants the chat channel ({refusal['channels']})")
        check((refusal["requested"] or {}).get("video") is True,
              f"welcome echoes the requested video bit ({refusal['requested']})")
        check(refusal["refused"] == ["video"],
              f"welcome names the held-back channel ({refusal['refused']})")
        check(refusal["declared"] is True,
              "welcome says the channel set came from hello")
        check((refusal["stats_requested"] or {}).get("video") is True,
              f"/api/stats echoes the requested video bit "
              f"({refusal['stats_requested']})")
        check(refusal["stats_refused"] == ["video"],
              f"/api/stats names the held-back channel "
              f"({refusal['stats_refused']})")
        token = http_json(port, "/api/device")["code"]["value"]
        legacy = asyncio.run(channel_refusal_session(
            port, token, "desktop", None, args.timeout, api_token))
        check(legacy["refused"] == [] and legacy["declared"] is False,
              f"a legacy hello reports no refusals "
              f"(refused={legacy['refused']}, declared={legacy['declared']})")
        check(legacy["stats_refused"] == [],
              f"/api/stats reports no refusals for a legacy hello "
              f"({legacy['stats_refused']}, sessions="
              f"{legacy['stats_count']}, err={legacy['stats_error']})")

        # The session row also names the carrier that moves this viewer's
        # control and file bytes, in the same words the host console prints
        # (`session transport=ws path=direct protocol=websocket`). This viewer
        # is a direct WebSocket session, so it is a fallback, and the reason
        # must follow the host's own QUIC door flags: peer-not-quic when a
        # QUIC/HTTP3 listener is up, quic-unavailable when there is none.
        info = http_json(port, "/api/info", token=api_token)
        info_caps = info.get("capabilities") or {}
        quic_doors = bool(info_caps.get("quic")) or bool(
            info_caps.get("http3"))
        expected_reason = "peer-not-quic" if quic_doors else "quic-unavailable"
        carrier = refusal["stats_transport"] or {}
        check(carrier.get("label") == "ws",
              f"/api/stats names the session carrier ({carrier})")
        check(carrier.get("protocol") == "websocket" and
              carrier.get("path") == "direct",
              f"/api/stats carrier names protocol and path ({carrier})")
        check(carrier.get("carrier") == "fallback",
              f"a WebSocket viewer is not reported as QUIC ({carrier})")
        check(carrier.get("reason") == expected_reason,
              f"/api/stats names why QUIC was not used, agreeing with this "
              f"host's QUIC doors ({carrier.get('reason')} vs "
              f"{expected_reason})")

        # The same explanation for encoders: a viewer that advertises every
        # low-delay decoder must hear which ones this host cannot encode.
        token = http_json(port, "/api/device")["code"]["value"]
        codecs = asyncio.run(codec_refusal_session(
            port, token, args.timeout))
        check(codecs["error"] is None,
              f"codec probe has no host error ({codecs['error']})")
        check((codecs["echo"] or {}).get("av1_stream") is True,
              f"welcome echoes the viewer's AV1 stream claim "
              f"({codecs['echo']})")
        requested_codecs = {"av1", "vp9", "vp8", "h264"}
        refused_codecs = set(codecs["refused"] or [])
        offered = set(codecs["stream_codecs"] or []) - {"tiles"}
        check(refused_codecs <= requested_codecs,
              f"codecs_refused only names real codecs ({codecs['refused']})")
        if codecs["video_mode"] == "tiles":
            print("note: host is in tiles mode; codec refusal equality skipped")
        else:
            check(refused_codecs == requested_codecs - offered,
                  f"welcome names exactly the codecs it cannot encode "
                  f"(refused={codecs['refused']}, "
                  f"stream={codecs['stream_codecs']}, "
                  f"mode={codecs['video_mode']})")
        token = http_json(port, "/api/device")["code"]["value"]
        legacy_codecs = asyncio.run(codec_refusal_session(
            port, token, args.timeout, advertise=False))
        check(legacy_codecs["refused"] == [],
              f"a hello without video capabilities refuses no codec "
              f"({legacy_codecs['refused']})")
        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "clipboard"],
            {"type": "clipboard", "action": "get"}, args.timeout))
        check(gate["error"] is None or "channel_off" not in gate["error"],
              f"clipboard read with the clipboard channel is not refused ({gate['error']})")

        # A host with the clipboard switched off must not advertise the
        # channel. The state block already reports clipboard=false; the
        # channel set has to agree, otherwise the page keeps a clipboard
        # panel that answers nothing. The refusal must also be explained: the
        # viewer asked for `clipboard` and the welcome has to say the host
        # held it back, and a clipboard message has to be told the host has
        # no backend rather than that the viewer never asked.
        np_port = free_port()
        np_dir = os.path.join(workdir, "noclipboard")
        os.makedirs(np_dir, exist_ok=True)
        shutil.copyfile(os.path.join(workdir, "settings"),
                        os.path.join(np_dir, "settings"))
        np_core = start_core(args.core, np_dir, np_port, ["--no-clipboard"])
        try:
            if check(wait_for_host(np_port, time.time() + 20),
                     "no-clipboard core answers /healthz"):
                np_health = http_json(np_port, "/healthz")
                np_services = np_health.get("services", {})
                check(np_services.get("clipboard") == "disabled",
                      f"no-clipboard host names the switch "
                      f"({np_services.get('clipboard')})")
                np_note = "clipboard sync disabled by configuration"
                check(np_services.get("clipboard_note") == np_note,
                      f"no-clipboard host says why in /healthz "
                      f"({np_services.get('clipboard_note')!r})")
                np_state = http_json(np_port, "/api/state").get("clipboard") or {}
                check(np_state.get("note") == np_note,
                      f"no-clipboard host says why in /api/state "
                      f"({np_state.get('note')!r})")
                check(np_state.get("backend") == "disabled",
                      f"no-clipboard host names the switch in /api/state "
                      f"({np_state.get('backend')!r})")
                check(np_state.get("available") is False,
                      f"no-clipboard host says its clipboard is unavailable "
                      f"in /api/state ({np_state.get('available')!r})")
                np_device = http_json(np_port, "/api/device")
                np_token = np_device["code"]["value"]
                np_api = np_device.get("token", "")
                np_dev_clip = np_device.get("clipboard") or {}
                check(np_dev_clip.get("backend") == "disabled",
                      f"no-clipboard host names the switch in /api/device "
                      f"({np_dev_clip.get('backend')!r})")
                check(np_dev_clip.get("note") == np_note,
                      f"no-clipboard host says why in /api/device "
                      f"({np_dev_clip.get('note')!r})")
                check(np_dev_clip.get("available") is False,
                      f"no-clipboard host says its clipboard is unavailable "
                      f"({np_dev_clip.get('available')!r})")
                np_info_clip = (http_json(np_port, "/api/info", token=np_api)
                                .get("clipboard") or {})
                check(np_info_clip.get("backend") == "disabled",
                      f"no-clipboard host names the switch in /api/info "
                      f"({np_info_clip.get('backend')!r})")
                check(np_info_clip.get("note") == np_note,
                      f"no-clipboard host says why in /api/info "
                      f"({np_info_clip.get('note')!r})")
                np_stats_clip = (http_json(np_port, "/api/stats", token=np_api)
                                 .get("clipboard") or {})
                check(np_stats_clip.get("backend") == "disabled",
                      f"no-clipboard host names the switch in /api/stats "
                      f"({np_stats_clip.get('backend')!r})")
                check(np_stats_clip.get("note") == np_note,
                      f"no-clipboard host says why in /api/stats "
                      f"({np_stats_clip.get('note')!r})")
                np_refusal = asyncio.run(channel_refusal_session(
                    np_port, np_token, "desktop", ["video", "clipboard"],
                    args.timeout, np_api))
                check(np_refusal["error"] is None,
                      f"no-clipboard session has no host error "
                      f"({np_refusal['error']})")
                check((np_refusal["channels"] or {}).get("clipboard") is False,
                      f"no-clipboard welcome withholds the clipboard channel "
                      f"({np_refusal['channels']})")
                check((np_refusal["channels"] or {}).get("video") is True,
                      f"no-clipboard welcome still grants video "
                      f"({np_refusal['channels']})")
                check(np_refusal["refused"] == ["clipboard"],
                      f"no-clipboard welcome names the held-back clipboard "
                      f"channel ({np_refusal['refused']})")
                check(np_refusal["stats_refused"] == ["clipboard"],
                      f"/api/stats names the held-back clipboard channel "
                      f"({np_refusal['stats_refused']}, "
                      f"sessions={np_refusal['stats_count']}, "
                      f"err={np_refusal['stats_error']})")
                np_token = http_json(np_port, "/api/device")["code"]["value"]
                np_gate = asyncio.run(channel_gate_session(
                    np_port, np_token, ["video", "clipboard"],
                    {"type": "clipboard-sync", "text": "FUNC-CLIP-OFF"},
                    args.timeout))
                check(np_gate["error"] is not None and
                      "channel_off" in np_gate["error"] and
                      "no clipboard backend" in np_gate["error"],
                      f"clipboard traffic on a no-clipboard host is refused "
                      f"as unavailable ({np_gate['error']})")
        finally:
            np_core.terminate()
            try:
                np_core.wait(timeout=10)
            except subprocess.TimeoutExpired:
                np_core.kill()

        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "files"],
            {"type": "chat", "action": "history"}, args.timeout))
        check(gate["error"] is not None and "channel_off" in gate["error"],
              f"chat without the chat channel is refused ({gate['error']})")
        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "chat"],
            {"type": "chat", "action": "send", "text": "FUNC-CHAT-GATE"},
            args.timeout))
        sent = find_reply(gate, "message")
        check(gate["error"] is None and sent.get("text") == "FUNC-CHAT-GATE",
              f"chat message travels on the chat channel ({sent.get('text')!r})")

        # Audio is the last channel that negotiated but did not enforce. A
        # viewer that never declared it must not be able to subscribe to the
        # host's loopback; the same request on a declared channel gets past the
        # gate (and then, on a host without a loopback, `audio_unavailable`).
        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "clipboard"],
            {"type": "audio", "action": "start"}, args.timeout))
        check(gate["error"] is not None and "channel_off" in gate["error"],
              f"audio without the audio channel is refused ({gate['error']})")
        check((gate["welcome_channels"] or {}).get("audio") is False,
              f"welcome withholds the audio channel it was not asked for "
              f"({gate['welcome_channels']})")
        token = http_json(port, "/api/device")["code"]["value"]
        gate = asyncio.run(channel_gate_session(
            port, token, ["video", "audio"],
            {"type": "audio", "action": "start"}, args.timeout))
        check(gate["error"] is None or "channel_off" not in gate["error"],
              f"audio with the audio channel is not refused by channel ({gate['error']})")
        # The welcome is where a client reads the intersection; the gate above
        # only proves the host enforced it. Pin the echo itself: audio granted,
        # every channel left out of hello named false rather than omitted.
        welcome = gate["welcome_channels"] or {}
        check(gate["declared"] is True,
              f"welcome says the channel set came from hello ({gate['declared']})")
        check(welcome.get("audio") is True and welcome.get("video") is True
              and welcome.get("clipboard") is False
              and welcome.get("files") is False,
              f"welcome echoes the declared audio set ({welcome})")

        # M4: audio is more than a negotiated channel. A tone on the host's
        # default output has to reach the viewer socket as PCM packets in the
        # format the welcome named. Runners without sound have no loopback and
        # no player; that is reported as a note, not a failure.
        token = http_json(port, "/api/device")["code"]["value"]
        tone_path = os.path.join(workdir, "tone.wav")
        write_audio_tone(tone_path)
        stream = asyncio.run(audio_stream_session(
            port, token, args.timeout, tone_path, audio_player_command()))
        if stream["skipped"]:
            print(f"note: audio loopback stream not exercised "
                  f"({stream['skipped']})")
        else:
            check(stream["error"] is None,
                  f"audio stream has no host error ({stream['error']})")
            check(stream["welcome"] and
                  (stream["channels"] or {}).get("audio") is True,
                  f"welcome grants the audio channel ({stream['channels']})")
            started = stream["started"] or {}
            fmt = stream["format"] or {}
            check(started.get("rate") == fmt.get("rate") and
                  started.get("channels") == fmt.get("channels") and
                  started.get("bits") == fmt.get("bits"),
                  f"audio start echoes the welcome format "
                  f"({started.get('rate')}/{started.get('channels')}/"
                  f"{started.get('bits')} vs {fmt})")
            check(stream["packets"] >= 10,
                  f"audio channel carried loopback packets "
                  f"({stream['packets']} packets, {stream['bytes']} bytes)")
            frame = 2 * int(started.get("channels") or 0)
            check(frame > 0 and
                  all(size % frame == 0 for size in stream["sizes"]),
                  f"every audio packet is whole {started.get('channels')}"
                  f"-channel 16-bit frames ({stream['sizes'][:3]})")
            # The panel reads per-session counters, so they have to agree with
            # the wire: every packet the viewer held was counted by the host,
            # and the host's payload (wire bytes minus the 32-byte header) is
            # at least what the viewer received.
            check(stream["host_packets"] >= stream["packets"] and
                  stream["host_bytes"] - 32 * stream["host_packets"] >=
                  stream["bytes"],
                  f"/api/stats counts the audio this session carried "
                  f"({stream['host_packets']} pkts / {stream['host_bytes']} B "
                  f"vs {stream['packets']} / {stream['bytes']} received)")
            # A lifetime byte total cannot say whether the channel is carrying
            # anything right now, which is exactly what the silence gate makes
            # ambiguous. The session row's rate window has to have closed while
            # the tone is still playing and report a real bitrate.
            check(stream["host_kbps"] > 0,
                  f"/api/stats reports the live audio rate "
                  f"({stream['host_kbps']} kbps)")
            # The panel reads the hub's own counters, not the session rows:
            # backend, output format, listener count and fan-out rate all have
            # to describe the same stream the socket just received.
            aggregate = stream["aggregate"] or {}
            check(aggregate.get("available") is True,
                  f"/api/stats reports the loopback backend ({aggregate})")
            check(int(aggregate.get("listeners") or 0) >= 1,
                  f"/api/stats counts the subscribed viewer "
                  f"({aggregate.get('listeners')})")
            check(int(aggregate.get("sent_packets") or 0) > 0,
                  f"/api/stats counts packets the hub fanned out "
                  f"({aggregate.get('sent_packets')})")
            check(aggregate.get("sample_rate") == fmt.get("rate") and
                  aggregate.get("channels") == fmt.get("channels"),
                  f"/api/stats reports the welcome audio format "
                  f"({aggregate.get('sample_rate')}/{aggregate.get('channels')}"
                  f" vs {fmt.get('rate')}/{fmt.get('channels')})")
            print(f"note: audio hub {aggregate.get('backend')} "
                  f"{aggregate.get('sample_rate')} Hz "
                  f"{aggregate.get('channels')} ch, "
                  f"{aggregate.get('listeners')} listener(s), "
                  f"{float(aggregate.get('kbps') or 0):.1f} kbps")
            print(f"note: audio stream {stream['packets']} packets / "
                  f"{stream['bytes']} bytes, {fmt.get('rate')} Hz "
                  f"{fmt.get('channels')} ch")

        # M2: the version window is stated before credentials are asked for,
        # and the host judges the viewer's claim before it spends the code.
        # Unit tests cover the arithmetic; this proves the order on the wire.
        opening = asyncio.run(hello_required_window(port, args.timeout))
        check(opening["error"] is None and opening["type"] == "hello_required",
              f"a fresh viewer is asked for a hello ({opening['type']}, "
              f"{opening['error']})")
        window = opening["window"] or {}
        host_min = window.get("min")
        host_max = window.get("max")
        check(isinstance(host_min, int) and isinstance(host_max, int) and
              1 <= host_min <= host_max,
              f"hello_required states a usable protocol window ({window})")
        check(opening["protocol"] == host_max,
              f"the announced window ends at the host version "
              f"({opening['protocol']} vs {host_max})")
        if isinstance(host_min, int) and isinstance(host_max, int) and \
                1 <= host_min <= host_max:
            # A viewer that speaks only newer versions must be refused.
            token = http_json(port, "/api/device")["code"]["value"]
            too_new = asyncio.run(protocol_window_session(
                port, token,
                {"protocol_min": host_max + 1, "protocol_max": host_max + 2},
                args.timeout))
            check(not too_new["welcome"] and too_new["error"] is not None and
                  "protocol_unsupported" in too_new["error"],
                  f"a viewer above the window is refused before a welcome "
                  f"({too_new['error']})")
            # The refused hello never reached the credential check, so the same
            # code still authenticates: no verification code is burned on a
            # version the host could never serve.
            reused = asyncio.run(protocol_window_session(
                port, token, None, args.timeout))
            check(reused["welcome"],
                  f"the refused hello did not spend the verification code "
                  f"({reused['error']})")
            # A viewer whose window overlaps the host's is carried at the
            # highest shared version, and the welcome says which one that is.
            token = http_json(port, "/api/device")["code"]["value"]
            overlapping = asyncio.run(protocol_window_session(
                port, token,
                {"protocol_min": host_min, "protocol_max": host_max + 1},
                args.timeout))
            check(overlapping["welcome"] and
                  overlapping["viewer_protocol"] == host_max,
                  f"an overlapping window is served at {host_max} "
                  f"(welcome viewer_protocol={overlapping['viewer_protocol']}, "
                  f"{overlapping['error']})")
            check((overlapping["channels"] or {}).get("files") is True,
                  f"the negotiated session keeps the declared channel "
                  f"({overlapping['channels']})")

        listing = http_json(port, f"/api/fs/list?path={urllib.parse.quote(workdir)}",
                            token=api_token)
        names = [entry.get("name") for entry in listing.get("entries", [])]
        check("settings" in names, f"file listing sees the workdir ({len(names)} entries)")

        # Rich text on the viewer -> host path: a page whose local copy also
        # published `text/html` must leave that fragment on the host clipboard.
        # The check reads it back through the host's own clipboard backend, so
        # it proves the OS clipboard holds it, not just that the field parsed.
        rich_text = "FUNC-RICH-CLIP"
        rich_html = "<p><b>FUNC-RICH-CLIP</b> \u4e2d\u6587</p>"
        rich = asyncio.run(clipboard_rich_sync_session(
            port, rich_text, rich_html, args.timeout))
        check(rich["error"] is None,
              f"rich clipboard sync has no host error ({rich['error']})")
        if (rich.get("welcome") or {}).get("clipboard_html") is True:
            check(rich["host_text"] == rich_text,
                  f"host clipboard holds the synced text ({rich['host_text']!r})")
            # X11 hands back the fragment as stored; Windows wraps it in a
            # CF_HTML frame. The fragment has to be inside the value, not
            # necessarily equal to it.
            check(rich_html in rich["host_html"],
                  f"host clipboard holds the html fragment "
                  f"({len(rich['host_html'])} chars after {rich['asked']} read(s))")
        else:
            print("note: host has no text/html clipboard backend; "
                  "rich clipboard sync not exercised")

        # What the viewer is told about the copy it just made: one receipt per
        # `clipboard-sync`, because the page asked for it in hello. Without it
        # a user who pasted on the host and got plain text has only the totals
        # in /api/stats to look at, and no way to know it was this copy.
        receipts = rich.get("receipts") or []
        check(len(receipts) >= 1,
              f"the host acknowledges the copy it applied "
              f"({len(receipts)} receipt(s))")
        if receipts:
            receipt = receipts[-1]
            check(int(receipt.get("text_bytes") or 0) == len(rich_text.encode()),
                  f"the receipt reports the text that landed "
                  f"({receipt.get('text_bytes')} bytes, "
                  f"sent {len(rich_text.encode())})")
            if (rich.get("welcome") or {}).get("clipboard_html") is True:
                check(int(receipt.get("html_bytes") or 0) ==
                      len(rich_html.encode()),
                      f"the receipt reports the fragment that landed "
                      f"({receipt.get('html_bytes')} bytes, "
                      f"sent {len(rich_html.encode())})")
                check("html_dropped" not in receipt,
                      f"a fragment that landed is not reported as dropped "
                      f"({receipt.get('html_dropped')!r})")
            print(f"note: copy receipt text={receipt.get('text_bytes')} B "
                  f"html={receipt.get('html_bytes')} B "
                  f"dropped={receipt.get('html_dropped') or 'none'}")

        # The same two outcomes as numbers on /api/stats: a copy that kept its
        # formatting, then one whose fragment is over the cap. The counters are
        # what a panel shows, so the suite proves they move for the paths it
        # just exercised rather than only that the fields exist.
        stats = http_json(port, "/api/stats", token=api_token)
        clip = stats.get("clipboard") or {}
        check(clip.get("rich_text") is True,
              f"/api/stats clipboard says the backend publishes html "
              f"({clip.get('backend')!r} rich_text={clip.get('rich_text')!r})")
        applied_before = int(clip.get("applied") or 0)
        rich_before = int(clip.get("applied_rich") or 0)
        check(applied_before >= 1,
              f"/api/stats counts the applied copies ({applied_before})")
        if (rich.get("welcome") or {}).get("clipboard_html") is True:
            check(rich_before >= 1,
                  f"/api/stats counts the rich subset ({rich_before})")

        # A fragment past kMaxClipboardHtmlBytes is dropped while the text still
        # lands: the counter has to say so, and the host clipboard must show the
        # text without the fragment.
        oversize_text = "FUNC-CLIP-OVERSIZE"
        oversize_html = "<p>" + ("x" * (512 * 1024 + 1)) + "</p>"
        oversize = asyncio.run(clipboard_rich_sync_session(
            port, oversize_text, oversize_html, args.timeout))
        check(oversize["error"] is None,
              f"an over-cap fragment does not fail the sync "
              f"({oversize['error']})")
        check(oversize["host_text"] == oversize_text,
              f"the text of an over-cap copy still lands "
              f"({oversize['host_text']!r})")
        check(oversize_html not in oversize["host_html"],
              f"the over-cap fragment is not on the host clipboard "
              f"({len(oversize['host_html'])} chars)")
        stats = http_json(port, "/api/stats", token=api_token)
        clip = stats.get("clipboard") or {}
        check(int(clip.get("html_dropped_too_large") or 0) >= 1,
              f"/api/stats counts the over-cap fragment "
              f"(html_dropped_too_large="
              f"{clip.get('html_dropped_too_large')})")
        check(int(clip.get("applied") or 0) > applied_before,
              f"/api/stats counts the over-cap copy as applied "
              f"({applied_before} -> {clip.get('applied')})")

        # The receipt has to name the cap, not just stay silent: "the text
        # arrived, the bold did not" is only actionable when the reason is on
        # the wire, and 0 fragment bytes says the host stored none of it.
        oversize_receipts = oversize.get("receipts") or []
        check(len(oversize_receipts) >= 1,
              f"an over-cap copy is acknowledged too "
              f"({len(oversize_receipts)} receipt(s))")
        if oversize_receipts:
            dropped = oversize_receipts[-1]
            check(dropped.get("html_dropped") == "too_large",
                  f"the receipt names the cap that dropped the fragment "
                  f"({dropped.get('html_dropped')!r})")
            check(int(dropped.get("html_bytes") or 0) == 0,
                  f"the receipt reports no fragment bytes for a dropped one "
                  f"({dropped.get('html_bytes')})")
            check(int(dropped.get("text_bytes") or 0) ==
                  len(oversize_text.encode()),
                  f"the over-cap receipt still reports the text "
                  f"({dropped.get('text_bytes')} bytes)")

        # Host -> viewer, the other direction: a copy made on this machine has
        # to reach the viewer with its formatting, and has to be countable.
        # The copy comes from a second core writing the same X11 selection,
        # which is the path an editor's Ctrl+C takes. Only a shared X11
        # selection lets two processes hand a clipboard to each other; the
        # Windows and macOS backends have their own unit tests.
        if clip.get("backend") == "x11-selection":
            aux_port = free_port()
            aux_dir = os.path.join(workdir, "auxhost")
            os.makedirs(aux_dir, exist_ok=True)
            shutil.copyfile(os.path.join(workdir, "settings"),
                            os.path.join(aux_dir, "settings"))
            aux = start_core(args.core, aux_dir, aux_port, ["--no-capture"])
            try:
                if check(wait_for_host(aux_port, time.time() + 20),
                         "the second host (another app on this desktop) "
                         "answers /healthz"):
                    host_text = "FUNC-HOST-COPY"
                    host_html = "<p><b>FUNC-HOST-COPY</b> \u4e2d\u6587</p>"
                    after_text = "FUNC-HOST-COPY-NOVIEWER"
                    announced_before = int(clip.get("announced") or 0)
                    rich_out_before = int(clip.get("announced_rich") or 0)
                    unrouted_before = int(clip.get("announced_unrouted") or 0)
                    ann = asyncio.run(host_clipboard_announce_session(
                        port, aux_port, host_text, host_html, after_text,
                        args.timeout, api_token))
                    check(ann["error"] is None,
                          f"the host copy does not error the viewer "
                          f"({ann['error']})")
                    if clip.get("rich_text") is True:
                        check(ann["viewer_text"] == host_text,
                              f"a copy made on the host reaches the viewer "
                              f"({ann['viewer_text']!r})")
                        check(host_html in ann["viewer_html"],
                              f"the host copy keeps its html on the way out "
                              f"({len(ann['viewer_html'])} chars)")
                    else:
                        print("note: host clipboard cannot publish html; "
                              "rich host copy not exercised")
                    stats = http_json(port, "/api/stats", token=api_token)
                    clip_out = stats.get("clipboard") or {}
                    announced_after = int(clip_out.get("announced") or 0)
                    rich_out_after = int(clip_out.get("announced_rich") or 0)
                    unrouted_after = int(clip_out.get("announced_unrouted") or 0)
                    check(announced_after - announced_before == 2,
                          f"/api/stats counts both host copies "
                          f"({announced_before} -> {announced_after})")
                    if clip.get("rich_text") is True:
                        check(rich_out_after - rich_out_before >= 1,
                              f"/api/stats counts the formatted host copy "
                              f"({rich_out_before} -> {rich_out_after})")
                    check(unrouted_after - unrouted_before == 1,
                          f"/api/stats says one host copy had no viewer "
                          f"({unrouted_before} -> {unrouted_after})")
                    # The same flow twice more: one host copy is one announce,
                    # with its fragment. The watcher and the safety-net poll
                    # read the same clipboard, so a second announce (or a
                    # fragment-less one) is the regression this catches —
                    # `announced` used to grow by three for two copies
                    # (issue #670).
                    for repeat in range(2):
                        tag = f"FUNC-HOST-COPY-R{repeat}"
                        before = http_json(port, "/api/stats",
                                           token=api_token).get("clipboard") or {}
                        again = asyncio.run(host_clipboard_announce_session(
                            port, aux_port, tag, f"<p><b>{tag}</b></p>",
                            tag + "-NOVIEWER", args.timeout, api_token))
                        after = http_json(port, "/api/stats",
                                          token=api_token).get("clipboard") or {}
                        announced_step = (int(after.get("announced") or 0) -
                                          int(before.get("announced") or 0))
                        rich_step = (int(after.get("announced_rich") or 0) -
                                     int(before.get("announced_rich") or 0))
                        check(again["error"] is None and
                              again["viewer_text"] == tag,
                              f"host copy {repeat + 2} reaches the viewer "
                              f"({again['viewer_text']!r}, {again['error']})")
                        check(announced_step == 2,
                              f"host copy {repeat + 2} is counted once per copy "
                              f"(announced +{announced_step})")
                        if clip.get("rich_text") is True:
                            check(tag in again["viewer_html"],
                                  f"host copy {repeat + 2} keeps its html "
                                  f"({len(again['viewer_html'])} chars)")
                            check(rich_step == 1,
                                  f"host copy {repeat + 2} is counted as "
                                  f"formatted once (announced_rich "
                                  f"+{rich_step})")
            finally:
                aux.terminate()
                try:
                    aux.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    aux.kill()
        else:
            print(f"note: host clipboard backend {clip.get('backend')!r} "
                  "cannot share a selection with a second process; "
                  "host copy announce not exercised")

        # Last of all, the other side of the receipt contract: a viewer that
        # never declared `clipboard.ack` gets none, because every older client
        # reads a `clipboard` message as the remote value. Kept after the
        # announce checks because it leaves another value on the host
        # clipboard, and those checks count a watcher window.
        token = http_json(port, "/api/device")["code"]["value"]
        withheld = asyncio.run(clipboard_receipt_withheld_session(
            port, "FUNC-CLIP-NOACK", args.timeout))
        check(withheld["error"] is None and withheld["sent"],
              f"a viewer without the receipt capability still syncs "
              f"({withheld['error']})")
        check(withheld["receipts"] == 0,
              f"a viewer without clipboard.ack is never sent a receipt "
              f"({withheld['receipts']})")

        check(core.poll() is None, "core is still running after the suite")
    finally:
        core.terminate()
        try:
            core.wait(timeout=10)
        except subprocess.TimeoutExpired:
            core.kill()

    log = os.path.join(workdir, "core.log")
    if os.path.exists(log):
        with open(log, "rb") as handle:
            text = handle.read().decode("utf-8", "replace")
        check("frame=" not in text or "signal=" not in text.split("frame=")[0][-200:],
              "core log has no crash report")
    if args.keep:
        print(f"kept: {workdir}")
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed", file=sys.stderr)
        return 1
    print("\nall functional checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
