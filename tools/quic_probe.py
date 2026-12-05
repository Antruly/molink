#!/usr/bin/env python3
"""End-to-end check of the M3 QUIC data plane (control + file over QUIC).

It starts a local host, connects over the direct QUIC session listener, speaks
the MOLK wire protocol on one bidirectional stream, then exercises the file
channel exactly as a viewer does:

  * browse a folder,
  * upload a 1 MiB random file and compare SHA-256 against the host's copy,
  * download that file again and compare SHA-256 with the original,
  * read the host log and assert the `session transport=` line names the
    carrier that actually carried the session (QUIC for this run), and that a
    WebSocket session on the same host is logged as the fallback with a reason.

The probe also proves the M1 reconnect budget: it reconnects with the resume
token from the first welcome (no second code) and fails when the p95 time to
the authenticated welcome exceeds 1.5 s.

The QUIC client uses `aioquic`. If it is not importable, the probe creates a
private virtualenv in the system temp directory and re-executes itself there;
pass `--no-bootstrap` to make a missing dependency an error instead.

Usage:
    python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3probe
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
import os
import random
import re
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request


# --------------------------------------------------------------------------
# MOLK wire framing
# --------------------------------------------------------------------------

MAGIC = b"MOLK"
HEADER = struct.Struct("<4sBBHIIQII")  # 32 bytes
PACKET_CONTROL = 0x7F
PACKET_FILE_DATA = 0x12


def molk_packet(ptype: int, payload: bytes = b"", seq: int = 0) -> bytes:
    return HEADER.pack(MAGIC, 1, ptype, 0, 0, seq, 0, len(payload), 0) + payload


def molk_control(text: str) -> bytes:
    return molk_packet(PACKET_CONTROL, text.encode("utf-8"))


def molk_file_data(transfer_id: int, offset: int, data: bytes) -> bytes:
    body = struct.pack("<IIQ", transfer_id, 0, offset) + data
    return molk_packet(PACKET_FILE_DATA, body)


class MolkParser:
    """Reassembles MOLK packets from a byte stream."""

    def __init__(self) -> None:
        self.buffer = bytearray()

    def feed(self, data: bytes):
        self.buffer.extend(data)
        while len(self.buffer) >= HEADER.size:
            if self.buffer[:4] != MAGIC:
                raise RuntimeError("bad MOLK magic on the QUIC stream")
            payload_len = struct.unpack_from("<I", self.buffer, 24)[0]
            total = HEADER.size + payload_len
            if len(self.buffer) < total:
                break
            packet = bytes(self.buffer[:total])
            del self.buffer[:total]
            yield packet[5], packet[HEADER.size:]


def file_data_of(payload: bytes):
    """(transfer id, offset, bytes) for a file_data packet body."""
    if len(payload) < 16:
        return None
    transfer_id, _reserved, offset = struct.unpack_from("<IIQ", payload, 0)
    return transfer_id, offset, payload[16:]


# --------------------------------------------------------------------------
# Host process
# --------------------------------------------------------------------------

def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def http_json(port: int, path: str, timeout: float = 5.0):
    with urllib.request.urlopen(
            f"http://127.0.0.1:{port}{path}", timeout=timeout) as reply:
        return json.loads(reply.read())


def wait_until(predicate, deadline: float, interval: float = 0.1):
    while time.time() < deadline:
        try:
            value = predicate()
        except Exception:
            value = None
        if value:
            return value
        time.sleep(interval)
    return None


class Host:
    def __init__(self, core: str, workdir: str) -> None:
        self.core = os.path.abspath(core)
        self.workdir = os.path.abspath(workdir)
        self.port = free_port()
        self.quic_port = free_port()
        self.tcp_port = free_port()
        self.udp_port = free_port()
        self.http3_port = free_port()
        self.log_path = os.path.join(self.workdir, "core.log")
        self.upload_dir = os.path.join(self.workdir, "received")
        self.process: subprocess.Popen | None = None

    def start(self) -> None:
        os.makedirs(self.workdir, exist_ok=True)
        os.makedirs(self.upload_dir, exist_ok=True)
        env = dict(os.environ)
        env["MOLINK_CONFIG_DIR"] = os.path.join(self.workdir, "config")
        env["MOLINK_DIAG_LOG_DIR"] = os.path.join(self.workdir, "logs")
        env["HOME"] = self.workdir
        # No STUN traffic in a loopback probe.
        env["MOLINK_STUN_HOST"] = "none"
        args = [
            self.core,
            "--host", "127.0.0.1",
            "--port", str(self.port),
            "--quic-port", str(self.quic_port),
            "--tcp-data-port", str(self.tcp_port),
            "--udp-port", str(self.udp_port),
            "--http3-port", str(self.http3_port),
            "--no-capture", "--no-input", "--no-clipboard",
        ]
        log = open(self.log_path, "wb")
        self.process = subprocess.Popen(
            args, env=env, stdout=log, stderr=subprocess.STDOUT)

    def wait_ready(self, timeout: float) -> dict:
        deadline = time.time() + timeout
        device = wait_until(lambda: http_json(self.port, "/api/device"), deadline)
        if not device:
            raise RuntimeError("the host never answered /api/device")
        def transports():
            info = http_json(self.port, "/api/transports")
            names = {t["name"]: t for t in info.get("transports", [])}
            if names.get("quic", {}).get("available"):
                return info
            return None
        if not wait_until(transports, deadline):
            raise RuntimeError("the host never advertised an available QUIC listener")
        return device

    def stop(self) -> None:
        if self.process is None:
            return
        self.process.terminate()
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait(timeout=5)
        self.process = None

    def log_text(self) -> str:
        try:
            with open(self.log_path, "r", encoding="utf-8", errors="replace") as f:
                return f.read()
        except OSError:
            return ""

    def diag_text(self) -> str:
        folder = os.path.join(self.workdir, "logs")
        text = []
        try:
            for name in sorted(os.listdir(folder)):
                if name.endswith(".log"):
                    with open(os.path.join(folder, name), "r",
                              encoding="utf-8", errors="replace") as f:
                        text.append(f.read())
        except OSError:
            pass
        return "\n".join(text)


# --------------------------------------------------------------------------
# QUIC session client
# --------------------------------------------------------------------------

class QuicSession:
    """One MOLK session over a direct QUIC stream."""

    def __init__(self, protocol, stream_id: int) -> None:
        self.protocol = protocol
        self.stream_id = stream_id
        self.parser = MolkParser()
        self.controls: asyncio.Queue = asyncio.Queue()
        self.file_packets: list[tuple[int, int, bytes]] = []
        self.closed = False
        self._pending = asyncio.Queue()

    def _on_stream(self, event) -> None:
        for ptype, payload in self.parser.feed(event.data):
            if ptype == PACKET_CONTROL:
                self.controls.put_nowait(payload.decode("utf-8", "replace"))
            elif ptype == PACKET_FILE_DATA:
                item = file_data_of(payload)
                if item is not None:
                    self.file_packets.append(item)
                    self._pending.put_nowait(("file", item))
            else:
                self._pending.put_nowait(("binary", (ptype, payload)))
        if event.end_stream:
            self.closed = True

    def send_bytes(self, data: bytes) -> None:
        self.protocol._quic.send_stream_data(self.stream_id, data)
        self.protocol.transmit()

    def send_json(self, message: dict) -> None:
        self.send_bytes(molk_control(json.dumps(message)))

    async def recv_json(self, kind: str, timeout: float = 10.0,
                        where=None) -> dict:
        deadline = time.time() + timeout
        while True:
            remaining = deadline - time.time()
            if remaining <= 0:
                raise TimeoutError(f"timed out waiting for {kind!r}")
            item = await asyncio.wait_for(self.controls.get(), remaining)
            try:
                message = json.loads(item)
            except Exception:
                continue
            if message.get("type") == kind and (where is None or where(message)):
                return message
            if message.get("type") == "error":
                raise RuntimeError(
                    f"host error while waiting for {kind}: "
                    f"{message.get('code')}: {message.get('message')}")

    async def wait_file_packet(self, timeout: float = 10.0):
        return await asyncio.wait_for(self._pending.get(), timeout)


def quic_protocol_class():
    from aioquic.asyncio.protocol import QuicConnectionProtocol
    from aioquic.quic.events import StreamDataReceived

    class ProbeProtocol(QuicConnectionProtocol):
        def __init__(self, *args, **kwargs) -> None:
            super().__init__(*args, **kwargs)
            self.session: QuicSession | None = None

        def quic_event_received(self, event) -> None:
            if isinstance(event, StreamDataReceived) and self.session is not None:
                self.session._on_stream(event)

    return ProbeProtocol


async def run_quic_session(port: int, hello: dict, body=None):
    """Open one QUIC connection, send `hello`, and run `body(session, welcome)`.

    Returns `(welcome, ready_ms)`; `ready_ms` is measured from opening the
    connection to the welcome, which is what a reconnect is judged on before
    the session can move bytes again.
    """
    from aioquic.asyncio.client import connect
    from aioquic.quic.configuration import QuicConfiguration

    config = QuicConfiguration(is_client=True, alpn_protocols=["molink"],
                               idle_timeout=30.0)
    config.verify_mode = ssl.CERT_NONE
    config.max_data = 64 * 1024 * 1024
    config.max_stream_data = 32 * 1024 * 1024
    protocol_class = quic_protocol_class()

    started = time.perf_counter()
    async with connect("127.0.0.1", port, configuration=config,
                       create_protocol=protocol_class) as protocol:
        stream_id = protocol._quic.get_next_available_stream_id()
        session = QuicSession(protocol, stream_id)
        protocol.session = session
        session.send_json(hello)
        welcome = await session.recv_json("welcome", timeout=10.0)
        ready_ms = (time.perf_counter() - started) * 1000
        if body is not None:
            await body(session, welcome)
    return welcome, ready_ms


async def exercise_file_channel(session: QuicSession, upload_dir: str,
                                payload: bytes) -> tuple[str, str]:
    """Browse, upload and download one file; return (host path, received sha)."""
    # 1. List the host's home folder.
    session.send_json({"type": "file", "action": "browse", "path": ""})
    listing = await session.recv_json(
        "file", timeout=10.0, where=lambda m: m.get("action") == "listing")
    if not listing.get("ok"):
        raise RuntimeError(f"browse failed: {listing}")
    print(f"ok: browse listed {len(listing.get('entries', []))} entries")

    # 2. Upload the 1 MiB payload.
    session.send_json({
        "type": "file", "action": "offer", "name": "probe.bin",
        "size": len(payload), "dest": upload_dir,
    })
    accepted = await session.recv_json(
        "file", timeout=15.0,
        where=lambda m: m.get("action") in ("accept", "reject"))
    if accepted.get("action") != "accept":
        raise RuntimeError(f"upload refused: {accepted}")
    transfer_id = int(accepted["id"])
    chunk = int(accepted.get("chunk") or 262144)
    for offset in range(0, len(payload), chunk):
        session.send_bytes(molk_file_data(transfer_id, offset,
                                          payload[offset:offset + chunk]))
    session.send_json({"type": "file", "action": "complete",
                       "id": transfer_id})
    done = await session.recv_json(
        "file", timeout=15.0,
        where=lambda m: m.get("action") == "done" and m.get("id") == transfer_id)
    host_path = done["path"]
    with open(host_path, "rb") as f:
        host_digest = hashlib.sha256(f.read()).hexdigest()
    print(f"ok: upload stored {os.path.basename(host_path)} "
          f"({len(payload)} bytes)")

    # 3. Download it again, pull-driven exactly like the page.
    session.send_json({"type": "file", "action": "request",
                       "path": host_path})
    sending = await session.recv_json(
        "file", timeout=15.0, where=lambda m: m.get("action") == "sending")
    download_id = int(sending["id"])
    received = bytearray()
    deadline = time.time() + 30.0
    while len(received) < len(payload):
        if time.time() > deadline:
            raise TimeoutError("download stalled")
        session.send_json({"type": "file", "action": "pull",
                           "id": download_id})
        kind, item = await session.wait_file_packet(timeout=15.0)
        while kind != "file":
            kind, item = await session.wait_file_packet(timeout=15.0)
        _id, offset, data = item
        if offset != len(received):
            raise RuntimeError(
                f"file data out of order: got {offset}, expected {len(received)}")
        received.extend(data)
    try:
        await session.recv_json(
            "file", timeout=15.0,
            where=lambda m: m.get("action") == "eof" and m.get("id") == download_id)
    except TimeoutError:
        # The eof may already have been consumed alongside the last chunk.
        pass
    print(f"ok: download reassembled {len(received)} bytes")
    return host_path, hashlib.sha256(bytes(received)).hexdigest()


# --------------------------------------------------------------------------
# Reconnect budget (M1: a resuming viewer is back within 1.5 s)
# --------------------------------------------------------------------------

def percentile(values: list[float], fraction: float) -> float:
    ordered = sorted(values)
    rank = max(1, int(len(ordered) * fraction + 0.999))
    return ordered[min(len(ordered), rank) - 1]


async def reconnect_once(host: "Host", resume: str, index: int) -> float:
    """Reconnect with the resume token and time the authenticated welcome.

    A reconnect presents `session` (the token the first welcome handed out),
    not a code: that is the path a viewer takes after a network drop, and it
    must not spend another use of a one-time code. The session is then asked
    for a file listing, so a welcome that authenticates but leaves the channel
    dead fails instead of passing on timing alone.
    """
    hello = {
        "type": "hello",
        "session": resume,
        "name": f"quic-reconnect-{index}",
        "intent": "files",
        "capabilities": {"channels": ["files"]},
    }
    seen: dict[str, float] = {}

    async def body(session: QuicSession, welcome: dict) -> None:
        if welcome.get("session_token") != resume:
            raise RuntimeError(
                "the reconnect welcome did not echo the presented session token")
        if not (welcome.get("channels") or {}).get("files"):
            raise RuntimeError(
                f"the reconnect welcome dropped the files channel: "
                f"{welcome.get('channels')}")
        session.send_json({"type": "file", "action": "browse", "path": ""})
        listing = await session.recv_json(
            "file", timeout=10.0,
            where=lambda m: m.get("action") == "listing")
        if not listing.get("ok"):
            raise RuntimeError(f"browse after reconnect failed: {listing}")
        seen["listing_ms"] = (time.perf_counter() - seen["started"]) * 1000

    started = time.perf_counter()
    seen["started"] = started
    _welcome, ready_ms = await run_quic_session(host.quic_port, hello, body)
    seen.setdefault("listing_ms", (time.perf_counter() - started) * 1000)
    print(f"reconnect {index}: welcome {ready_ms:.1f} ms, "
          f"file round trip {seen['listing_ms']:.1f} ms")
    return ready_ms


async def measure_reconnects(host: "Host", resume: str,
                             samples: int) -> list[float]:
    latencies = []
    for index in range(1, samples + 1):
        latencies.append(await reconnect_once(host, resume, index))
    return latencies




# --------------------------------------------------------------------------
# WebSocket fallback session (only logs; proves the fallback line)
# --------------------------------------------------------------------------

def websocket_probe(port: int, token: str) -> None:
    from websockets.sync.client import connect

    with connect(f"ws://127.0.0.1:{port}/ws/session", open_timeout=10) as ws:
        ws.send(json.dumps({
            "type": "hello",
            "token": token,
            "name": "quic-probe-ws",
            "intent": "files",
            "capabilities": {"channels": ["files"]},
        }))
        deadline = time.time() + 10
        while time.time() < deadline:
            message = ws.recv(timeout=max(0.2, deadline - time.time()))
            if isinstance(message, bytes):
                continue
            data = json.loads(message)
            if data.get("type") == "welcome":
                return
            if data.get("type") == "error":
                raise RuntimeError(f"ws fallback hello refused: {data}")
    raise TimeoutError("ws fallback session did not authenticate")


# --------------------------------------------------------------------------
# Log assertions
# --------------------------------------------------------------------------

TRANSPORT_LINE = re.compile(r"session transport=(\S+) path=(\S+) protocol=(\S+)")
FALLBACK_LINE = re.compile(r"session transport\.fallback reason=(\S+)")


def check_logs(host: Host, expected_resumes: int = 0) -> tuple[list[str], list[str]]:
    console = host.log_text()
    diag = host.diag_text()
    lines = TRANSPORT_LINE.findall(console)
    failures: list[str] = []
    carriers = {protocol for _label, _path, protocol in lines}
    if not lines:
        failures.append("no `session transport=` line in the host console log")
    if "quic" not in carriers:
        failures.append(
            f"the QUIC session was not logged as QUIC (lines: {lines})")
    if "websocket" not in carriers:
        failures.append(
            "the WebSocket fallback session was not logged "
            f"(lines: {lines})")
    labels = {label for label, _path, _protocol in lines}
    if "quic" not in labels:
        failures.append(f"no `session transport=quic` line (labels: {labels})")
    if "ws" not in labels:
        failures.append(f"no `session transport=ws` line (labels: {labels})")
    if "session.transport transport=\"quic\"" not in diag:
        # Accept any quoting the line formatter may pick.
        if not re.search(r"session\.transport\b.*transport=(?:\"quic\"|quic)\b",
                         diag):
            failures.append("the diagnostic log has no QUIC session.transport line")
    reasons = FALLBACK_LINE.findall(console)
    if "peer-not-quic" not in reasons:
        failures.append(
            "the fallback log line does not name `peer-not-quic` "
            f"(reasons: {reasons})")
    resumes = re.findall(r"session\.auth [^\n]*method=resume [^\n]*ok=1", diag)
    print(f"resume-token authentications: {len(resumes)}")
    if len(resumes) < expected_resumes:
        failures.append(
            f"only {len(resumes)} resume-token authentications for "
            f"{expected_resumes} reconnects; the reconnect may have spent a code")
    return lines, failures


# --------------------------------------------------------------------------
# Dependency bootstrap
# --------------------------------------------------------------------------

def ensure_dependencies(workdir: str, allow: bool) -> None:
    try:
        import aioquic  # noqa: F401
        import websockets.sync.client  # noqa: F401
        return
    except Exception:
        pass
    if not allow:
        sys.exit("aioquic and websockets are required; install them or let the "
                 "probe bootstrap a virtualenv")
    # The venv lives outside the work directory: the work directory is wiped
    # at startup, and deleting the interpreter's own site-packages mid-run
    # breaks the import that triggered this bootstrap.
    venv = os.path.join(tempfile.gettempdir(),
                        "molink-quic-probe-venv")
    python = os.path.join(venv, "bin", "python")
    if not os.path.exists(python):
        print(f"probe: creating private virtualenv at {venv}", file=sys.stderr)
        subprocess.run([sys.executable, "-m", "venv", venv], check=True)
        index = os.environ.get("MOLINK_PROBE_PIP_INDEX")
        base = [python, "-m", "pip", "install", "--quiet"]
        if index:
            base += ["--index-url", index]
        if subprocess.run(base + ["aioquic", "websockets"]).returncode != 0:
            mirror = "https://pypi.tuna.tsinghua.edu.cn/simple"
            print(f"probe: retrying dependency install via {mirror}",
                  file=sys.stderr)
            subprocess.run(base + ["--index-url", mirror, "aioquic",
                                   "websockets"], check=True)
    env = dict(os.environ)
    env["MOLINK_PROBE_BOOTSTRAPPED"] = "1"
    os.execve(python, [python, os.path.abspath(__file__)] + sys.argv[1:], env)


# --------------------------------------------------------------------------
# Main
# --------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", required=True, help="path to molink-core")
    parser.add_argument("--workdir", required=True,
                        help="scratch and log directory")
    parser.add_argument("--timeout", type=float, default=30.0)
    parser.add_argument("--no-bootstrap", action="store_true",
                        help="fail instead of creating a private virtualenv")
    parser.add_argument("--keep", action="store_true",
                        help="keep the work directory and the host running")
    parser.add_argument("--reconnect-samples", type=int, default=5,
                        help="reconnects with the resume token to time "
                             "(0 disables the reconnect budget check)")
    parser.add_argument("--reconnect-budget-ms", type=float, default=1500.0,
                        help="p95 reconnect-to-welcome budget in milliseconds")
    args = parser.parse_args()

    if not os.environ.get("MOLINK_PROBE_BOOTSTRAPPED"):
        ensure_dependencies(args.workdir, allow=not args.no_bootstrap)

    if os.path.isdir(args.workdir) and not args.keep:
        shutil.rmtree(args.workdir, ignore_errors=True)
    os.makedirs(args.workdir, exist_ok=True)
    core = args.core
    if not os.path.isfile(core):
        print(f"FAIL: core not found: {core}", file=sys.stderr)
        return 2

    host = Host(core, args.workdir)
    host.start()
    failures: list[str] = []
    payload = random.Random(20261206).randbytes(1024 * 1024)
    source_digest = hashlib.sha256(payload).hexdigest()
    print(f"sha256 (source)   {source_digest}")
    received_digest = ""
    reconnects: list[float] = []
    try:
        device = host.wait_ready(args.timeout)
        token = device["code"]["value"]
        print(f"ok: host ready on {host.port} "
              f"(quic {host.quic_port}, http3 {host.http3_port})")

        received_digest, resume_token = asyncio.run(
            _run_quic(host, token, payload, source_digest))
        if received_digest != source_digest:
            failures.append(
                f"download sha256 mismatch: {received_digest} != {source_digest}")

        # M1 budget: the resume token a viewer got in its welcome must bring it
        # back within 1.5 s, through QUIC, without spending another code.
        if not resume_token:
            failures.append("the first welcome carried no resume token")
        elif args.reconnect_samples > 0:
            reconnects = asyncio.run(measure_reconnects(
                host, resume_token, args.reconnect_samples))
            p50 = percentile(reconnects, 0.5)
            p95 = percentile(reconnects, 0.95)
            print(f"reconnect latency p50={p50:.1f}ms p95={p95:.1f}ms "
                  f"({len(reconnects)} samples, budget "
                  f"{args.reconnect_budget_ms:.0f}ms)")
            if p95 > args.reconnect_budget_ms:
                failures.append(
                    f"reconnect p95 {p95:.1f} ms exceeds the "
                    f"{args.reconnect_budget_ms:.0f} ms budget")

        # A second session over WebSocket proves the fallback line names a
        # different, truthful carrier. The verification code is single-use,
        # so ask for a fresh one first.
        fallback_token = http_json(host.port, "/api/device")["code"]["value"]
        websocket_probe(host.port, fallback_token)
        time.sleep(0.5)
    except Exception as error:
        failures.append(f"{type(error).__name__}: {error}")
        if os.environ.get("MOLINK_PROBE_TRACE"):
            import traceback
            traceback.print_exc()
    finally:
        host.stop()

    print(f"sha256 (received) {received_digest or '<none>'}")
    lines, log_failures = check_logs(host, len(reconnects))
    failures.extend(log_failures)

    print("--- session transport lines ---")
    for label, path, protocol in lines:
        print(f"session transport={label} path={path} protocol={protocol}")
    if not lines:
        print("<none>")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        print(f"quic probe: FAIL ({len(failures)} failure(s))", file=sys.stderr)
        return 1
    print("quic probe: PASS")
    return 0


async def _run_quic(host: Host, token: str, payload: bytes,
                    source_digest: str) -> tuple[str, str]:
    result = {"digest": "", "session_token": ""}

    async def body(session: QuicSession, welcome: dict) -> None:
        result["session_token"] = welcome.get("session_token", "")
        host_path, digest = await exercise_file_channel(
            session, host.upload_dir, payload)
        print("sha256 (host copy) "
              f"{hashlib.sha256(open(host_path, 'rb').read()).hexdigest()}")
        print(f"sha256 (download)  {digest}")
        result["digest"] = digest

    hello = {
        "type": "hello",
        "token": token,
        "name": "quic-probe",
        "intent": "desktop",
        "capabilities": {"channels": ["video", "files"]},
    }
    await run_quic_session(host.quic_port, hello, body)
    return result["digest"], result["session_token"]


if __name__ == "__main__":
    sys.exit(main())
