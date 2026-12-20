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

`--file-mib N` sizes that pass instead: the content comes from a seeded block,
so a 2 GiB acceptance neither allocates 2 GiB nor needs a prepared file, and the
upload is paced by the host's `file-ack` window (ignoring it stalls the pass at
about 1 GiB, which reads as a host bug). `--file-progress-mib` prints one line
per that many MiB so a stall is located instead of reported as a bare timeout.
The 2 GiB result and what it proves about the browser save branches are in
`docs/file-transfer-large.md`.

`--file-resume-mib N` splits that download: after N MiB the session is closed
and a second one, authenticated with the first welcome's resume token, pulls
the same file from that byte — the path `*.molink.part` takes after a drop.
Both halves feed one SHA-256 (it must still equal the source) and the host's
own `file.resume offset=` log line must name the same byte, so a viewer that
silently restarts at zero fails instead of passing on the final digest.

`--terminal-lines N` adds the terminal channel on that same stream: the probe
enables the host terminal, runs `seq 1 N` in a PTY, and checks every
`terminal_data` (0x1a) packet — `seq` must equal the running byte count, the
concatenated bytes must match the command's output, and no packet may exceed
the 64 KiB chunk limit. With `--terminal-concurrent` the pass runs while video
frames are flowing, so terminal integrity is judged behind a frame flood.

The probe also proves the M1 reconnect budget: it reconnects with the resume
token from the first welcome (no second code) and fails when the p95 time to
the authenticated welcome exceeds 1.5 s.

`--loss` and `--reorder` put a lossy UDP relay in front of the host's QUIC
listener, so the M2 "3% loss stays watchable" acceptance runs without root:
`tc netem` needs CAP_NET_ADMIN, a relay only needs a socket. The same session
then has to authenticate, move a 1 MiB file byte-for-byte and keep receiving
video frames with no gap longer than --max-frame-gap-ms.

`--terminal-lines N` also covers `--relay`: the probe flips the host's
remote-terminal switch through its loopback API, then runs `seq 1 N` on the
relayed session. Terminal packets share the relay's control queue with
clipboard and chat, so this pass is what catches a long terminal burst being
truncated by that queue's byte budget.

`--relay` also runs the M1 reconnect budget on the relayed path: the probe
reconnects with the first welcome's resume token through the viewer core's
`/ws/connect?relay=1`, times each welcome against `--reconnect-budget-ms`,
and requires every returned session to come back as `path=relay protocol=quic`
and to authenticate as `method=resume` instead of spending another code.

The QUIC client uses `aioquic`. If it is not importable, the probe creates a
private virtualenv in the system temp directory and re-executes itself there;
pass `--no-bootstrap` to make a missing dependency an error instead.

`--ipv6` binds the host dual-stack (`--host ::`) and drives every client
connection over `::1`. It is the only variant that notices a QUIC listener
which came up IPv4-only while the web port answered on both families: the
default run cannot tell the two apart.

A core built without OpenSSL has no TLS, so QUIC can never come up. The probe
reads the core's own `this build has no OpenSSL` verdict and exits 77 with
`SKIP` instead of reporting the eight assertions that can only fail in that
build. Exit codes: 0 pass, 1 failure, 2 bad invocation, 77 skipped because
the build cannot run the path at all (CI builds with TLS, so 77 there is a
regression, not a pass).

Usage:
    python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3probe
    python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3loss \
        --loss 0.03 --reorder 0.01 --video-soak 8 --min-frames 20
    python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3v6 \
        --ipv6 --loss 0.03 --video-soak 4 --min-frames 10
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
PACKET_FRAME = 0x02
PACKET_FILE_DATA = 0x12
PACKET_TERMINAL_DATA = 0x1A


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
        """Yields `(flags, type, payload)` for every whole packet buffered."""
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
            flags = struct.unpack_from("<H", packet, 6)[0]
            yield flags, packet[5], packet[HEADER.size:]


def file_data_of(payload: bytes):
    """(transfer id, offset, bytes) for a file_data packet body."""
    if len(payload) < 16:
        return None
    transfer_id, _reserved, offset = struct.unpack_from("<IIQ", payload, 0)
    return transfer_id, offset, payload[16:]


def terminal_body_of(payload: bytes):
    """(terminal id, first byte seq, bytes) for a terminal_data packet body.

    The body repeats the framing `/ws/terminal` uses: u8 kind (1 = output),
    u64 terminal id, u64 seq, then the raw bytes. Only output frames carry a
    sequence number; the probe is a viewer and never sends input frames.
    """
    if len(payload) < 17:
        return None
    kind = payload[0]
    terminal_id = struct.unpack_from("<Q", payload, 1)[0]
    if kind != 0x01 or terminal_id == 0:
        return None
    seq = struct.unpack_from("<Q", payload, 9)[0]
    return terminal_id, seq, payload[17:]


# --------------------------------------------------------------------------
# Host process
# --------------------------------------------------------------------------

# Where the probe's own clients connect and what the host binds. `--ipv6`
# moves both to the v6 side; keeping them as one pair means a URL, a UDP
# socket and the core's `--host` can never disagree about the family.
CLIENT_HOST = "127.0.0.1"
BIND_HOST = "127.0.0.1"


def url_host(host: str | None = None) -> str:
    """`host` as it belongs in a URL — an IPv6 literal needs brackets."""
    host = CLIENT_HOST if host is None else host
    return f"[{host}]" if ":" in host else host


def socket_family(host: str | None = None) -> int:
    host = CLIENT_HOST if host is None else host
    return socket.AF_INET6 if ":" in host else socket.AF_INET


UNSPECIFIED_HOSTS = {"", "0.0.0.0", "::"}


def advertised_quic_endpoint(info: dict, expected_port: int) -> tuple[str, int]:
    """Return the QUIC door the host advertises, and prove it is this listener.

    A client does not know `--quic-port`: it reads `/api/transports` and dials
    what is listed there. If the list names another port, an unspecified
    address or the other address family, the probe would still pass by dialling
    the port it was started with, while real clients fall back to WebSocket.
    """
    endpoints = [endpoint for endpoint in (info.get("endpoints") or [])
                 if endpoint.get("protocol") == "quic"]
    if not endpoints:
        raise RuntimeError("/api/transports lists no quic endpoint")
    endpoint = endpoints[0]
    port = int(endpoint.get("port") or 0)
    if port != expected_port:
        raise RuntimeError(
            f"the advertised quic endpoint uses port {port}, not the "
            f"listening port {expected_port}")
    host = str(endpoint.get("host") or "")
    if host.startswith("[") or host.endswith("]"):
        # Brackets belong to a URL, not to a `host` field: a peer that feeds
        # this into getaddrinfo gets EAI_NONAME, so the door is unreachable.
        raise RuntimeError(
            f"the advertised quic endpoint keeps URL brackets in its host "
            f"{host!r}; a peer cannot resolve it")
    if host in UNSPECIFIED_HOSTS:
        raise RuntimeError(
            "the advertised quic endpoint names an unspecified address "
            f"{host!r}, which a peer cannot dial")
    if (":" in host) != (":" in CLIENT_HOST):
        raise RuntimeError(
            f"the advertised quic endpoint {host!r} is in another address "
            f"family than the client ({CLIENT_HOST})")
    return host, port


def free_port() -> int:
    with socket.socket(socket_family(), socket.SOCK_DGRAM) as probe:
        probe.bind((CLIENT_HOST, 0))
        return probe.getsockname()[1]


def http_json(port: int, path: str, timeout: float = 5.0):
    with urllib.request.urlopen(
            f"http://{url_host()}:{port}{path}", timeout=timeout) as reply:
        return json.loads(reply.read())


def http_post_json(port: int, path: str, token: str = "",
                   timeout: float = 5.0):
    request = urllib.request.Request(
        f"http://{url_host()}:{port}{path}", data=b"", method="POST")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=timeout) as reply:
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


# --------------------------------------------------------------------------
# Lossy UDP relay (3% loss without root)
# --------------------------------------------------------------------------

class _RelayProtocol(asyncio.DatagramProtocol):
    def __init__(self, relay: "LossyRelay", direction: str) -> None:
        self.relay = relay
        self.direction = direction

    def datagram_received(self, data: bytes, addr) -> None:
        self.relay.handle(self.direction, data, addr)

    def error_received(self, exc: Exception) -> None:
        # An ICMP "port unreachable" from a client that already closed is a
        # normal part of a reconnect; it must not kill the relay.
        pass


class LossyRelay:
    """Forwards QUIC datagrams while dropping and reordering a fraction.

    The host is untouched: the viewer talks to the relay's address and every
    datagram crosses it exactly as it would cross a lossy link. This is the
    same impairment `tc netem loss 3%` applies, but it only needs a socket, so
    it runs without root and inside an unprivileged test job.

    QUIC connections are told apart by connection id inside the payload, not
    by UDP address, so replies are handed to every client address that spoke
    recently; each client's stack ignores packets for connection ids it does
    not own.
    """

    CLIENT_WINDOW = 5.0

    def __init__(self, upstream_port: int, loss: float, reorder: float,
                 seed: int, reorder_delay_ms: float = 8.0,
                 upstream_host: str | None = None) -> None:
        self.upstream_port = upstream_port
        self.upstream_host = CLIENT_HOST if upstream_host is None else upstream_host
        self.loss = max(0.0, min(1.0, loss))
        self.reorder = max(0.0, min(1.0, reorder))
        self.random = random.Random(seed)
        self.reorder_delay = reorder_delay_ms / 1000.0
        self.loop = asyncio.get_running_loop()
        self.clients: dict[tuple[str, int], float] = {}
        self.front: asyncio.DatagramTransport | None = None
        self.back: asyncio.DatagramTransport | None = None
        self.held: list[tuple[float, asyncio.DatagramTransport,
                              list[tuple[str, int]], bytes]] = []
        self.stats = {
            "to_host": {"recv": 0, "forwarded": 0, "dropped": 0,
                        "reordered": 0, "bytes": 0},
            "to_client": {"recv": 0, "forwarded": 0, "dropped": 0,
                          "reordered": 0, "bytes": 0},
        }
        self._flusher: asyncio.Task | None = None

    @property
    def port(self) -> int:
        assert self.front is not None
        return self.front.get_extra_info("sockname")[1]

    async def start(self) -> "LossyRelay":
        # The client-facing socket is what the probe connects to.
        self.front, _ = await self.loop.create_datagram_endpoint(
            lambda: _RelayProtocol(self, "to_host"),
            local_addr=(CLIENT_HOST, 0))
        # The host-facing socket is where every upstream reply lands.
        self.back, _ = await self.loop.create_datagram_endpoint(
            lambda: _RelayProtocol(self, "to_client"),
            local_addr=(CLIENT_HOST, 0))
        self._flusher = asyncio.create_task(self._flush_held())
        return self

    def _destination(self, direction: str, addr) -> list[tuple[str, int]]:
        if direction == "to_host":
            return [(self.upstream_host, self.upstream_port)]
        now = self.loop.time()
        recent = [client for client, seen in self.clients.items()
                  if now - seen <= self.CLIENT_WINDOW]
        return recent or [addr]

    def handle(self, direction: str, data: bytes, addr) -> None:
        stats = self.stats[direction]
        stats["recv"] += 1
        stats["bytes"] += len(data)
        if direction == "to_host":
            self.clients[addr] = self.loop.time()
        destinations = self._destination(direction, addr)
        transport = self.front if direction == "to_client" else self.back
        assert transport is not None
        if self.random.random() < self.loss:
            stats["dropped"] += 1
            return
        if self.random.random() < self.reorder:
            stats["reordered"] += 1
            # Deliver late so the next datagram overtakes it: this is the
            # reordering half of a weak link, not a simple delay.
            self.held.append((self.loop.time() + self.reorder_delay,
                              transport, destinations, data))
            return
        for destination in destinations:
            transport.sendto(data, destination)
        stats["forwarded"] += 1

    async def _flush_held(self) -> None:
        try:
            while True:
                await asyncio.sleep(0.002)
                now = self.loop.time()
                due = [item for item in self.held if item[0] <= now]
                if not due:
                    continue
                self.held = [item for item in self.held if item[0] > now]
                for _at, transport, destinations, data in sorted(due):
                    for destination in destinations:
                        transport.sendto(data, destination)
        except asyncio.CancelledError:
            raise

    def report(self) -> dict:
        """Measured impairment, so a run cannot pass with an idle relay."""
        report = {}
        for name, stats in self.stats.items():
            received = stats["recv"]
            report[name] = {
                "received": received,
                "forwarded": stats["forwarded"],
                "bytes": stats["bytes"],
                "drop_rate": stats["dropped"] / received if received else 0.0,
                "reorder_rate": stats["reordered"] / received if received else 0.0,
            }
        return report

    async def close(self) -> None:
        if self._flusher is not None:
            self._flusher.cancel()
            try:
                await self._flusher
            except asyncio.CancelledError:
                pass
            self._flusher = None
        for transport in (self.front, self.back):
            if transport is not None:
                transport.close()
        self.front = self.back = None


class ProbeSkip(Exception):
    """This build cannot run the acceptance at all, so nothing is proven.

    A core compiled without OpenSSL has no TLS, and QUIC/HTTP3/data-TCP stay
    unavailable no matter how long the probe waits. Reporting that as a
    failure turned one missing build dependency into eight misleading
    assertions ("no session transport=quic line" and friends) on a machine
    where QUIC could never have run. The build marker decides the skip; a
    host that has TLS but still refuses QUIC stays a hard failure.
    """


# Printed once by the core when the binary has no TLS at all:
#   molink tls: this build has no OpenSSL; encrypted transport is unavailable
NO_TLS_MARKER = "this build has no OpenSSL"


class Host:
    def __init__(self, core: str, workdir: str,
                 extra_settings: dict[str, str] | None = None) -> None:
        self.core = os.path.abspath(core)
        self.workdir = os.path.abspath(workdir)
        self.extra_settings = dict(extra_settings or {})
        self.port = free_port()
        self.quic_port = free_port()
        self.tcp_port = free_port()
        self.udp_port = free_port()
        self.http3_port = free_port()
        self.log_path = os.path.join(self.workdir, "core.log")
        self.upload_dir = os.path.join(self.workdir, "received")
        # The address the host advertises for QUIC; every client connection
        # dials this instead of the `--quic-port` the probe passed in.
        self.quic_host = CLIENT_HOST
        self.process: subprocess.Popen | None = None

    def start(self) -> None:
        os.makedirs(self.workdir, exist_ok=True)
        os.makedirs(self.upload_dir, exist_ok=True)
        env = dict(os.environ)
        config_dir = os.path.join(self.workdir, "config")
        env["MOLINK_CONFIG_DIR"] = config_dir
        env["MOLINK_DIAG_LOG_DIR"] = os.path.join(self.workdir, "logs")
        env["HOME"] = self.workdir
        # No STUN traffic in a loopback probe.
        env["MOLINK_STUN_HOST"] = "none"
        settings_lines: list[str] = []
        if ":" in BIND_HOST:
            # A dual-stack bind only reaches the network when remote access is
            # on; without this the QUIC listeners quietly fall back to
            # 127.0.0.1 and the ::1 client has nothing to talk to. The probe
            # still only connects from loopback (::1), so /api/device keeps
            # answering.
            settings_lines.append("allow_remote_access=1")
        for key, value in self.extra_settings.items():
            settings_lines.append(f"{key}={value}")
        if settings_lines and "allow_remote_access=1" not in settings_lines:
            settings_lines.insert(0, "allow_remote_access=1")
        if settings_lines:
            os.makedirs(config_dir, exist_ok=True)
            with open(os.path.join(config_dir, "settings"), "w",
                      encoding="ascii") as settings:
                settings.write("\n".join(settings_lines) + "\n")
        args = [
            self.core,
            "--host", BIND_HOST,
            "--port", str(self.port),
            "--quic-port", str(self.quic_port),
            "--tcp-data-port", str(self.tcp_port),
            "--udp-port", str(self.udp_port),
            "--http3-port", str(self.http3_port),
            "--no-capture", "--no-input", "--no-clipboard",
        ]
        if ":" in BIND_HOST:
            args.append("--allow-remote")
        log = open(self.log_path, "wb")
        self.process = subprocess.Popen(
            args, env=env, stdout=log, stderr=subprocess.STDOUT)

    def wait_ready(self, timeout: float) -> dict:
        deadline = time.time() + timeout
        device = wait_until(lambda: http_json(self.port, "/api/device"), deadline)
        if not device:
            raise RuntimeError("the host never answered /api/device")
        advertised: dict = {}

        def transports():
            info = http_json(self.port, "/api/transports")
            names = {t["name"]: t for t in info.get("transports", [])}
            if names.get("quic", {}).get("available"):
                advertised["info"] = info
                return info
            return None
        if not wait_until(transports, deadline):
            if NO_TLS_MARKER in self.log_text():
                raise ProbeSkip(
                    "this core was built without OpenSSL, so it has no TLS "
                    "and never serves QUIC; run the probe against a TLS build "
                    "(the functional workflow does)")
            raise RuntimeError("the host never advertised an available QUIC listener")
        self.quic_host, port = advertised_quic_endpoint(
            advertised["info"], self.quic_port)
        print(f"ok: /api/transports advertises quic on "
              f"{url_host(self.quic_host)}:{port}")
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
        # Every JSON control message seen, kept for checks that run after the
        # wait (term-exit arrives on the control queue, not the packet one).
        self.messages: list[dict] = []
        self.file_packets: list[tuple[int, int, bytes]] = []
        self.frames = 0
        self.frame_bytes = 0
        self.first_frame_at: float | None = None
        self.last_frame_at: float | None = None
        self.max_frame_gap_ms = 0.0
        # Longest gap inside the current window. The concurrent file pass
        # resets it so a stall caused by file traffic cannot hide behind a
        # quiet period before the transfer started.
        self.gap_window_ms = 0.0
        self.closed = False
        self._pending = asyncio.Queue()

    def _on_stream(self, event) -> None:
        for flags, ptype, payload in self.parser.feed(event.data):
            if ptype == PACKET_CONTROL:
                item = payload.decode("utf-8", "replace")
                self.controls.put_nowait(item)
                try:
                    message = json.loads(item)
                except Exception:
                    message = None
                if isinstance(message, dict):
                    self.messages.append(message)
            elif ptype == PACKET_FILE_DATA:
                item = file_data_of(payload)
                if item is not None:
                    self.file_packets.append(item)
                    self._pending.put_nowait(("file", item))
            elif ptype == PACKET_TERMINAL_DATA:
                item = terminal_body_of(payload)
                if item is not None:
                    self._pending.put_nowait(("terminal", item))
            elif ptype == PACKET_FRAME:
                # A frame that crossed the wire is the "still watchable"
                # signal; the gap between two frames is what a stall looks
                # like to a viewer.
                now = time.perf_counter()
                if self.first_frame_at is None:
                    self.first_frame_at = now
                elif self.last_frame_at is not None:
                    gap_ms = (now - self.last_frame_at) * 1000
                    self.max_frame_gap_ms = max(self.max_frame_gap_ms, gap_ms)
                    self.gap_window_ms = max(self.gap_window_ms, gap_ms)
                self.last_frame_at = now
                self.frames += 1
                self.frame_bytes += len(payload)
            else:
                # Flags ride along so a probe can see the audio resume bit
                # (0x10) without parsing the 32-byte header a second time.
                self._pending.put_nowait(("binary", (ptype, payload, flags)))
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

    async def next_packet(self, timeout: float = 10.0):
        """The next file or terminal packet, whichever the host sent."""
        return await asyncio.wait_for(self._pending.get(), timeout)

    def drain_packets(self) -> list:
        """Everything already queued, without waiting."""
        items = []
        while True:
            try:
                items.append(self._pending.get_nowait())
            except asyncio.QueueEmpty:
                return items

    def reset_gap_window(self) -> None:
        """Start measuring the longest frame gap from now on."""
        self.gap_window_ms = 0.0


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


async def run_quic_session(port: int, hello: dict, body=None,
                           remote_host: str | None = None,
                           session_class=None):
    """Open one QUIC connection, send `hello`, and run `body(session, welcome)`.

    Returns `(welcome, ready_ms)`; `ready_ms` is measured from opening the
    connection to the welcome, which is what a reconnect is judged on before
    the session can move bytes again. `remote_host` is the address the host
    advertised; only its absence falls back to the probe's own loopback value.
    `session_class` lets a probe subclass `QuicSession` to keep more of what
    arrives (a probe reading audio flags, say) without changing this one.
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
    async with connect(remote_host or CLIENT_HOST, port, configuration=config,
                       create_protocol=protocol_class) as protocol:
        stream_id = protocol._quic.get_next_available_stream_id()
        session = (session_class or QuicSession)(protocol, stream_id)
        protocol.session = session
        session.send_json(hello)
        welcome = await session.recv_json("welcome", timeout=10.0)
        ready_ms = (time.perf_counter() - started) * 1000
        if body is not None:
            await body(session, welcome)
    return welcome, ready_ms


class PayloadSource:
    """Deterministic file content that is never held in memory as a whole.

    The 1 MiB pass fits in a bytes object, but a multi-gigabyte acceptance
    would need two of those buffers (source plus receive) and would spend its
    budget in `Random.randbytes`, which is pure Python. The pattern is one
    seeded 1 MiB block repeated at every offset: the receive side asserts each
    chunk's offset against the running byte count, so a duplicated, skipped or
    reordered chunk still fails even though the content is periodic, and the
    SHA-256 still covers the exact byte sequence the host stored.
    """

    def __init__(self, size: int, seed: int = 20261206) -> None:
        self.size = size
        self.block = random.Random(seed).randbytes(min(size, 1024 * 1024))

    def read(self, offset: int, length: int) -> bytes:
        block = self.block
        start = offset % len(block)
        first = block[start:start + length]
        if len(first) >= length:
            return first
        whole, rest = divmod(length - len(first), len(block))
        return first + block * whole + block[:rest]

    def digest(self) -> str:
        sha = hashlib.sha256()
        offset = 0
        step = len(self.block)
        while offset < self.size:
            want = min(step, self.size - offset)
            sha.update(self.read(offset, want))
            offset += want
        return sha.hexdigest()


def make_payload(mib: float, seed: int = 20261206) -> PayloadSource:
    return PayloadSource(max(1, int(mib * 1024 * 1024)), seed)


def sha256_of_file(path: str, block: int = 1024 * 1024) -> str:
    """Hash a file the host wrote without loading it whole (multi-GiB pass)."""
    sha = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            piece = f.read(block)
            if not piece:
                break
            sha.update(piece)
    return sha.hexdigest()


async def exercise_file_channel(session: "QuicSession | WsSession",
                                upload_dir: str,
                                payload: "PayloadSource",
                                progress_every: int = 0,
                                stall_timeout: float = 30.0,
                                label: str = "") -> tuple[str, str]:
    """Browse, upload and download one file; return (host path, received sha).

    `progress_every` prints one line per that many received bytes, so a stall
    the size of a multi-gigabyte download is located instead of just reported
    as "download stalled". `stall_timeout` is the silence budget per chunk, not
    a budget for the whole file: a slow but live link must not be failed for
    taking longer than one fixed number of seconds.
    """
    size = payload.size
    # 1. List the host's home folder.
    session.send_json({"type": "file", "action": "browse", "path": ""})
    listing = await session.recv_json(
        "file", timeout=10.0, where=lambda m: m.get("action") == "listing")
    if not listing.get("ok"):
        raise RuntimeError(f"browse failed: {listing}")
    print(f"ok: browse listed {len(listing.get('entries', []))} entries")

    # 2. Upload the payload.
    session.send_json({
        "type": "file", "action": "offer", "name": "probe.bin",
        "size": size, "dest": upload_dir,
    })
    accepted = await session.recv_json(
        "file", timeout=15.0,
        where=lambda m: m.get("action") in ("accept", "reject"))
    if accepted.get("action") != "accept":
        raise RuntimeError(f"upload refused: {accepted}")
    transfer_id = int(accepted["id"])
    chunk = int(accepted.get("chunk") or 262144)
    # The host only accepts chunks up to a fixed window ahead of the contiguous
    # point (kMaxAheadBytes, 16 chunks) and reports progress with `file-ack`.
    # A viewer that ignores that window — as this probe did before the
    # multi-gigabyte pass — gets the excess answered with `file-nack` and the
    # transfer never completes, which looked like a host stall at ~1 GiB.
    ahead_limit = int(accepted.get("ahead") or 16 * chunk)
    acked = 0
    sent = 0
    upload_started = time.perf_counter()
    next_upload_report = progress_every
    for offset in range(0, size, chunk):
        data = payload.read(offset, min(chunk, size - offset))
        session.send_bytes(molk_file_data(transfer_id, offset, data))
        sent = offset + len(data)
        while sent - acked >= ahead_limit:
            message = await session.recv_json(
                "file", timeout=stall_timeout,
                where=lambda m: m.get("action") in ("file-ack", "file-nack",
                                                    "cancel", "file-failed"))
            action = message.get("action")
            if action != "file-ack" or message.get("id") != transfer_id:
                raise RuntimeError(f"upload stopped mid-flight: {message}")
            acked = max(acked, int(message.get("received") or 0))
        if progress_every and sent >= next_upload_report:
            elapsed = max(time.perf_counter() - upload_started, 1e-6)
            print(f"upload {sent / (1024 * 1024):.0f}/"
                  f"{size / (1024 * 1024):.0f} MiB "
                  f"({sent / (1024 * 1024) / elapsed:.0f} MiB/s)")
            next_upload_report += progress_every
    session.send_json({"type": "file", "action": "complete",
                       "id": transfer_id})
    done = await session.recv_json(
        "file", timeout=stall_timeout,
        where=lambda m: m.get("action") == "done" and m.get("id") == transfer_id)
    host_path = done["path"]
    host_digest = sha256_of_file(host_path)
    print(f"ok: upload stored {os.path.basename(host_path)} "
          f"({size} bytes, sha256 {host_digest[:16]}…)")

    # 3. Download it again, pull-driven exactly like the page.
    session.send_json({"type": "file", "action": "request",
                       "path": host_path})
    sending = await session.recv_json(
        "file", timeout=15.0, where=lambda m: m.get("action") == "sending")
    download_id = int(sending["id"])
    sha = hashlib.sha256()
    received = 0
    started = time.perf_counter()
    next_report = progress_every
    while received < size:
        session.send_json({"type": "file", "action": "pull",
                           "id": download_id})
        try:
            kind, item = await session.wait_file_packet(timeout=stall_timeout)
            while kind != "file":
                kind, item = await session.wait_file_packet(
                    timeout=stall_timeout)
        except (TimeoutError, asyncio.TimeoutError):
            raise TimeoutError(
                f"download stalled after {received} of {size} bytes "
                f"({received / (1024 * 1024):.1f} MiB, "
                f"{time.perf_counter() - started:.1f} s)")
        _id, offset, data = item
        if offset != received:
            raise RuntimeError(
                f"file data out of order: got {offset}, expected {received}")
        sha.update(data)
        received += len(data)
        if progress_every and received >= next_report:
            elapsed = max(time.perf_counter() - started, 1e-6)
            print(f"download {label}{received / (1024 * 1024):.0f}/"
                  f"{size / (1024 * 1024):.0f} MiB "
                  f"({received / (1024 * 1024) / elapsed:.0f} MiB/s)")
            next_report += progress_every
    try:
        await session.recv_json(
            "file", timeout=15.0,
            where=lambda m: m.get("action") == "eof" and m.get("id") == download_id)
    except TimeoutError:
        # The eof may already have been consumed alongside the last chunk.
        pass
    elapsed = max(time.perf_counter() - started, 1e-6)
    print(f"ok: download reassembled {received} bytes in {elapsed:.1f} s "
          f"({received / (1024 * 1024) / elapsed:.1f} MiB/s)")
    return host_path, sha.hexdigest()


async def pull_download_range(session, path: str, offset: int,
                              stop_at: "int | None", hasher,
                              payload: "PayloadSource",
                              progress_every: int = 0,
                              stall_timeout: float = 30.0,
                              label: str = "") -> dict:
    """Pull `path` from `offset`, checking every chunk against the payload.

    `stop_at` bounds the pull (None reads to the end), which is how the resume
    pass drops a session in the middle of a download. Each chunk is compared
    with the deterministic source at its absolute offset, so a host that
    ignores the requested `offset` and restarts at zero, or that repeats or
    skips a chunk, fails here instead of surfacing as one hash mismatch at the
    end of a multi-gigabyte transfer. The hasher is the caller's, because the
    two halves of a resumed download are hashed by two sessions but must
    compose into one digest.
    """
    session.send_json({"type": "file", "action": "request", "path": path})
    sending = await session.recv_json(
        "file", timeout=15.0,
        where=lambda m: m.get("action") in ("sending", "error"))
    if sending.get("action") != "sending":
        raise RuntimeError(f"{label}download request failed: {sending}")
    transfer_id = int(sending["id"])
    size = int(sending["size"])
    limit = size if stop_at is None else min(size, int(stop_at))
    received = offset
    started = time.perf_counter()
    next_report = progress_every
    while received < limit:
        session.send_json({"type": "file", "action": "pull",
                           "id": transfer_id, "offset": received})
        while True:
            kind, item = await session.wait_file_packet(timeout=stall_timeout)
            if kind == "file":
                break
        chunk_id, chunk_offset, data = item
        if chunk_id != transfer_id:
            raise RuntimeError(
                f"{label}download id {chunk_id} arrived while waiting for "
                f"{transfer_id}")
        if chunk_offset != received:
            raise RuntimeError(
                f"{label}download started at {chunk_offset}, expected "
                f"{received}: the host ignored the pull offset")
        if data != payload.read(chunk_offset, len(data)):
            raise RuntimeError(
                f"{label}download chunk at {chunk_offset} does not match the "
                f"source")
        hasher.update(data)
        received += len(data)
        if progress_every and received >= next_report:
            elapsed = max(time.perf_counter() - started, 1e-6)
            print(f"{label}download {received / (1024 * 1024):.0f}/"
                  f"{size / (1024 * 1024):.0f} MiB "
                  f"({(received - offset) / (1024 * 1024) / elapsed:.0f} MiB/s)")
            next_report += progress_every
    return {"id": transfer_id, "size": size, "received": received,
            "seconds": time.perf_counter() - started}


async def exercise_terminal(session, lines: int,
                            timeout: float = 120.0) -> dict:
    """Check a large terminal output arrives byte-exact on this session.

    The host writes output as `terminal_data` (0x1a) packets whose header
    carries the sequence number of the chunk's first byte. `seq N` prints a
    deterministic, multi-megabyte stream, so this pass catches a chunk that
    was dropped, duplicated or reordered while video traffic shares the same
    QUIC stream: every chunk's `seq` must equal the running byte count, and
    the concatenation must match the command's output. The PTY may turn LF
    into CRLF, so comparison normalises that one difference (and nothing
    else).
    """
    command = f"/bin/sh -c 'seq 1 {int(lines)}'"
    frames_before = session.frames
    started = time.perf_counter()
    session.send_json({"type": "term-open", "cols": 200, "rows": 50,
                       "shell": command})
    opened = await session.recv_json("term-opened", timeout=15.0)
    terminal_id = int(opened.get("id") or 0)
    if terminal_id <= 0:
        raise RuntimeError(f"term-open returned id {terminal_id}")

    expected = "".join(f"{number}\n" for number in range(1, int(lines) + 1))
    pieces: list[bytes] = []
    seq_errors: list[str] = []
    chunk_sizes: list[int] = []
    total = 0
    exit_code = None
    deadline = time.time() + timeout

    def take(item) -> None:
        nonlocal total
        terminal, seq, data = item
        if terminal != terminal_id:
            return
        if seq != total:
            seq_errors.append(f"chunk at offset {total} carried seq {seq}")
        pieces.append(data)
        chunk_sizes.append(len(data))
        total += len(data)

    while time.time() < deadline:
        for message in session.messages:
            if (message.get("type") == "term-exit"
                    and message.get("id") == terminal_id):
                exit_code = message.get("code")
        if exit_code is not None:
            # The exit message rides the same ordered stream, so every output
            # packet is already queued; drain it instead of racing the loop.
            for kind, item in session.drain_packets():
                if kind == "terminal":
                    take(item)
            break
        try:
            kind, item = await session.next_packet(timeout=0.2)
        except asyncio.TimeoutError:
            continue
        if kind == "terminal":
            take(item)

    received = b"".join(pieces)
    normalized = received.replace(b"\r\n", b"\n")
    elapsed = max(time.perf_counter() - started, 1e-6)
    stats = {
        "id": terminal_id,
        "lines": int(lines),
        "bytes": total,
        "chunks": len(pieces),
        "max_chunk": max(chunk_sizes) if chunk_sizes else 0,
        "seconds": elapsed,
        "mib_per_s": total / (1024 * 1024) / elapsed,
        "frames": session.frames - frames_before,
        "exit_code": exit_code,
        "seq_errors": seq_errors,
        "content_ok": normalized == expected.encode("utf-8"),
        "crlf": received != normalized,
    }
    print(f"terminal: {total} bytes in {stats['chunks']} packets over "
          f"{elapsed:.2f} s ({stats['mib_per_s']:.2f} MiB/s), exit "
          f"{exit_code}, max packet {stats['max_chunk']} B, "
          f"seq {'ok' if not seq_errors else f'{len(seq_errors)} error(s)'}, "
          f"bytes {'ok' if stats['content_ok'] else 'MISMATCH'}, "
          f"{stats['frames']} video frames meanwhile")
    return stats


async def wait_first_frame(session: QuicSession, timeout: float = 10.0,
                           at_least: int = 1) -> None:
    """Block until the host's synthetic source is pushing frames."""
    deadline = time.time() + timeout
    while session.frames < at_least:
        if time.time() > deadline:
            raise TimeoutError(
                f"only {session.frames} video frame(s) before the file pass")
        await asyncio.sleep(0.02)


async def transfer_with_video(session: QuicSession, upload_dir: str,
                              payload: "PayloadSource",
                              progress_every: int = 0
                              ) -> tuple[str, str, dict]:
    """Upload and download while video frames keep arriving on the session.

    The file channel is pull-driven and reliable; video is newest-frame-wins.
    Sharing one QUIC stream means a burst of frames can delay a `pull`, and a
    file chunk can delay a frame. Neither may stall the other: the file has to
    arrive byte-exact, and the viewer has to keep seeing frames.
    """
    started = time.perf_counter()
    frames_before = session.frames
    bytes_before = session.frame_bytes
    # Measure stalls from this instant, not from the session's first frame:
    # an earlier idle period must not mask a stall caused by file traffic.
    session.reset_gap_window()
    host_path, digest = await exercise_file_channel(
        session, upload_dir, payload, progress_every=progress_every,
        label="concurrent ")
    elapsed = max(time.perf_counter() - started, 1e-6)
    frames = session.frames - frames_before
    stats = {
        "seconds": elapsed,
        "frames": frames,
        "frame_bytes": session.frame_bytes - bytes_before,
        "max_gap_ms": session.gap_window_ms,
        "mib": payload.size / (1024 * 1024),
        "mib_per_s": payload.size / (1024 * 1024) / elapsed,
        "fps": frames / elapsed,
    }
    print(f"concurrent: {stats['mib']:.1f} MiB file in {elapsed:.2f} s "
          f"({stats['mib_per_s']:.1f} MiB/s) while {frames} video frames "
          f"arrived ({stats['fps']:.1f} fps), max gap "
          f"{stats['max_gap_ms']:.0f} ms")
    return host_path, digest, stats


async def soak_video(session: QuicSession, seconds: float,
                     codec: str = "", during=None) -> dict:
    """Keep a video session open and measure what a viewer would see.

    `--no-capture` makes the host run the synthetic frame source, so this
    measures the video path itself (capture -> encode -> transport) without a
    screen. A viewer judges a weak link by whether frames keep arriving, so
    the acceptance is frame count plus the longest gap between two frames.

    `codec` asks the host for a real encoder. The synthetic source otherwise
    sends raw BGRA frames (~900 KiB each at 640x360), which is not the shape a
    desktop viewer receives and would make a loss test measure the raw path.

    `during` runs once frames are flowing and before the remaining soak time;
    the concurrent file pass uses it so both channels compete on one session.
    """
    if codec:
        session.send_json({"type": "stream-codec", "value": codec})
        ack = await session.recv_json("stream-codec", timeout=10.0)
        print(f"ok: video codec {ack.get('value')} requested")
    started = time.perf_counter()
    concurrent = None
    if during is not None:
        concurrent = await during()
    remaining = seconds - (time.perf_counter() - started)
    if remaining > 0:
        await asyncio.sleep(remaining)
    elapsed = max(time.perf_counter() - started, 1e-6)
    result = {
        "seconds": elapsed,
        "frames": session.frames,
        "bytes": session.frame_bytes,
        "max_gap_ms": session.max_frame_gap_ms,
        "fps": session.frames / elapsed,
        "first_frame_ms": ((session.first_frame_at - started) * 1000
                           if session.first_frame_at else None),
        "concurrent": concurrent,
    }
    if result["first_frame_ms"] is None:
        print(f"note: no video frame arrived in {elapsed:.1f} s")
    else:
        first = result["first_frame_ms"]
        window = ("already flowing when the soak began" if first < 0
                  else f"first frame {first:.0f} ms")
        print(f"video: {result['frames']} frames in {elapsed:.1f} s "
              f"({result['fps']:.1f} fps), max gap "
              f"{result['max_gap_ms']:.0f} ms, "
              f"{result['bytes'] / max(1, result['frames']) / 1024:.1f} KiB/frame, "
              f"{window}")
    return result


# --------------------------------------------------------------------------
# Reconnect budget (M1: a resuming viewer is back within 1.5 s)
# --------------------------------------------------------------------------

def percentile(values: list[float], fraction: float) -> float:
    ordered = sorted(values)
    rank = max(1, int(len(ordered) * fraction + 0.999))
    return ordered[min(len(ordered), rank) - 1]


async def reconnect_once(host: "Host", resume: str, index: int,
                         port: int | None = None) -> float:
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
    _welcome, ready_ms = await run_quic_session(
        port if port is not None else host.quic_port, hello, body,
        host.quic_host)
    seen.setdefault("listing_ms", (time.perf_counter() - started) * 1000)
    print(f"reconnect {index}: welcome {ready_ms:.1f} ms, "
          f"file round trip {seen['listing_ms']:.1f} ms")
    return ready_ms


async def measure_reconnects(host: "Host", resume: str,
                             samples: int,
                             port: int | None = None) -> list[float]:
    latencies = []
    for index in range(1, samples + 1):
        latencies.append(await reconnect_once(host, resume, index, port))
    return latencies




# --------------------------------------------------------------------------
# WebSocket fallback session (only logs; proves the fallback line)
# --------------------------------------------------------------------------

def websocket_probe(port: int, token: str) -> None:
    from websockets.sync.client import connect

    with connect(f"ws://{url_host()}:{port}/ws/session",
                 open_timeout=10) as ws:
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


def check_relay(report: dict | None, args) -> list[str]:
    """Assert the impairment actually happened, not just that it was asked for.

    A relay that never saw traffic, or dropped 0.2% because the two peers
    only met once, would let the run pass on a clean path. Every direction
    must have carried real traffic and hit the target rate within sampling
    noise.
    """
    failures: list[str] = []
    if args.loss <= 0 and args.reorder <= 0:
        if report is not None:
            failures.append("a relay report exists for a clean run")
        return failures
    if report is None:
        return ["loss was requested but no relay report was produced"]
    for direction, stats in report.items():
        print(f"relay {direction}: {stats['received']} datagrams "
              f"({stats['bytes']} bytes), dropped {stats['drop_rate']:.2%}, "
              f"reordered {stats['reorder_rate']:.2%}")
        if stats["received"] < 100:
            failures.append(
                f"relay {direction} carried only {stats['received']} "
                "datagrams; the impairment never exercised the session")
            continue
        if args.loss > 0 and abs(stats["drop_rate"] - args.loss) > 0.015:
            failures.append(
                f"relay {direction} dropped {stats['drop_rate']:.2%}, "
                f"target {args.loss:.2%} (seed {args.loss_seed})")
        if args.reorder > 0 and stats["reorder_rate"] <= 0.0:
            failures.append(f"relay {direction} reordered nothing")
    return failures


def check_video(video: dict | None, args) -> list[str]:
    """The M2 acceptance in one place: frames kept coming, no long stall."""
    if args.video_soak <= 0:
        return []
    if not video or not video.get("frames"):
        return [f"no video frame arrived in {args.video_soak:.0f} s"]
    failures: list[str] = []
    if args.min_frames and video["frames"] < args.min_frames:
        failures.append(f"only {video['frames']} frames arrived, "
                        f"minimum is {args.min_frames}")
    if video["max_gap_ms"] > args.max_frame_gap_ms:
        failures.append(f"longest frame gap {video['max_gap_ms']:.0f} ms "
                        f"exceeds {args.max_frame_gap_ms:.0f} ms")
    return failures


def check_concurrent(video: dict | None, args) -> list[str]:
    """File and video on one stream: the file arrives, the picture keeps up."""
    if args.concurrent_file_mib <= 0:
        return []
    if args.video_soak <= 0:
        return ["--concurrent-file-mib needs --video-soak so both run together"]
    concurrent = (video or {}).get("concurrent")
    if not concurrent:
        return ["the file transfer did not run during the video soak"]
    failures: list[str] = []
    if abs(concurrent["mib"] - args.concurrent_file_mib) > 1e-6:
        failures.append(f"the concurrent pass moved {concurrent['mib']:.2f} MiB, "
                        f"not {args.concurrent_file_mib:.2f}")
    if concurrent["frames"] < args.concurrent_min_frames:
        failures.append(
            f"only {concurrent['frames']} frames arrived during the "
            f"{concurrent['mib']:.1f} MiB file pass, minimum is "
            f"{args.concurrent_min_frames}")
    if concurrent["max_gap_ms"] > args.max_frame_gap_ms:
        failures.append(
            f"longest frame gap during the file pass "
            f"{concurrent['max_gap_ms']:.0f} ms exceeds "
            f"{args.max_frame_gap_ms:.0f} ms")
    return failures


def check_terminal(result: dict | None, args) -> list[str]:
    """Terminal bytes behind a video flood: one stream, every byte in order."""
    if args.terminal_lines <= 0:
        return []
    if not result:
        return ["the terminal pass did not run"]
    failures: list[str] = []
    if args.terminal_concurrent and args.video_soak <= 0:
        failures.append("--terminal-concurrent needs --video-soak so both run together")
    if result["seq_errors"]:
        failures.append("terminal sequence gaps: " +
                        "; ".join(result["seq_errors"][:3]))
    if not result["content_ok"]:
        failures.append(
            f"terminal output differs from `seq 1 {result['lines']}` "
            f"({result['bytes']} bytes received)")
    if result["exit_code"] != 0:
        failures.append(f"terminal exited with {result['exit_code']}, not 0")
    if result["max_chunk"] > 64 * 1024:
        failures.append(f"one terminal packet carried {result['max_chunk']} "
                        "bytes, the chunk limit is 65536")
    if args.terminal_concurrent and args.video_soak > 0:
        if result["frames"] < 1:
            failures.append("no video frame arrived during the terminal pass")
    return failures


# --------------------------------------------------------------------------
# Dependency bootstrap
# --------------------------------------------------------------------------
# --------------------------------------------------------------------------
# Relay-path probe (path=relay protocol=quic)
# --------------------------------------------------------------------------


def wait_log_line(path: str, pattern: str, timeout: float) -> re.Match:
    """Wait for `pattern` to appear in a growing log file."""
    regex = re.compile(pattern)
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as handle:
                text = handle.read()
        except FileNotFoundError:
            text = ""
        match = regex.search(text)
        if match:
            return match
        time.sleep(0.1)
    raise TimeoutError(f"{pattern!r} never appeared in {path}")


class RelayServer:
    """A directory/relay server with only the QUIC relay endpoint enabled.

    TCP/HTTP3/UDP relay ports are 0, so the ladder has exactly one stream
    endpoint to prefer: a pass cannot be a silent fallback to something else.
    """

    def __init__(self, binary: str, workdir: str) -> None:
        self.binary = os.path.abspath(binary)
        self.dir = os.path.join(workdir, "server")
        self.log_path = os.path.join(self.dir, "server.log")
        os.makedirs(self.dir, exist_ok=True)
        self.port = free_port()
        self.quic_port = free_port()
        self.process: subprocess.Popen | None = None

    @property
    def url(self) -> str:
        return f"https://{url_host()}:{self.port}"

    @property
    def cert_path(self) -> str:
        return os.path.join(self.dir, "cer", "server.crt")

    def start(self) -> None:
        log = open(self.log_path, "wb")
        self.process = subprocess.Popen(
            [self.binary,
             "--data-dir", os.path.join(self.dir, "data"),
             "--port", str(self.port),
             "--admin-port", "0",
             "--relay-quic-port", str(self.quic_port),
             "--relay-tcp-port", "0",
             "--relay-udp-port", "0",
             "--relay-http3-port", "0",
             "--log-level", "info",
             "--print-ready"],
            cwd=self.dir, stdout=log, stderr=subprocess.STDOUT)
        wait_log_line(self.log_path, r"relay QUIC listening", 25.0)
        ready = wait_log_line(self.log_path, r'"event":"ready".*', 10.0).group(0)
        if '"listening":true}' not in ready:
            raise RuntimeError(f"the relay server has no QUIC relay: {ready}")
        deadline = time.time() + 10
        while not os.path.exists(self.cert_path) and time.time() < deadline:
            time.sleep(0.1)
        if not os.path.exists(self.cert_path):
            raise RuntimeError(
                f"the relay server never wrote {self.cert_path}")

    def stop(self) -> None:
        if self.process is None:
            return
        self.process.terminate()
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
        self.process = None


class WsSession:
    """The same session surface as `QuicSession`, over one WebSocket.

    `/ws/connect?relay=1` gives the probe a viewer core that dials the host
    through the directory's relay; control messages are text frames and MOLK
    packets are binary frames, exactly like the page.
    """

    def __init__(self, websocket) -> None:
        self.ws = websocket
        self.parser = MolkParser()
        self.controls: asyncio.Queue = asyncio.Queue()
        # Same surface as `QuicSession`, so the terminal and file passes work
        # unchanged on a relayed session.
        self.messages: list[dict] = []
        self.frames = 0
        self._pending: asyncio.Queue = asyncio.Queue()
        # One writer drains the outbox so control frames and file chunks keep
        # the order `exercise_file_channel` issued them in.
        self._outbox: asyncio.Queue = asyncio.Queue()
        self.reader = asyncio.create_task(self._read())
        self.writer = asyncio.create_task(self._write())

    async def _write(self) -> None:
        try:
            while True:
                payload = await self._outbox.get()
                await self.ws.send(payload)
        except Exception:
            pass

    async def _read(self) -> None:
        try:
            async for message in self.ws:
                if isinstance(message, str):
                    await self.controls.put(message)
                    try:
                        decoded = json.loads(message)
                    except Exception:
                        decoded = None
                    if isinstance(decoded, dict):
                        self.messages.append(decoded)
                    continue
                for _flags, ptype, payload in self.parser.feed(message):
                    if ptype == PACKET_CONTROL:
                        item = payload.decode("utf-8", "replace")
                        await self.controls.put(item)
                        try:
                            decoded = json.loads(item)
                        except Exception:
                            decoded = None
                        if isinstance(decoded, dict):
                            self.messages.append(decoded)
                    elif ptype == PACKET_FILE_DATA:
                        item = file_data_of(payload)
                        if item is not None:
                            await self._pending.put(("file", item))
                    elif ptype == PACKET_TERMINAL_DATA:
                        item = terminal_body_of(payload)
                        if item is not None:
                            await self._pending.put(("terminal", item))
        except Exception:
            pass

    def send_bytes(self, data: bytes) -> None:
        self._outbox.put_nowait(data)

    def send_json(self, message: dict) -> None:
        self._outbox.put_nowait(json.dumps(message))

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

    async def next_packet(self, timeout: float = 10.0):
        """The next file or terminal packet, whichever the host sent."""
        return await asyncio.wait_for(self._pending.get(), timeout)

    def drain_packets(self) -> list:
        """Everything already queued, without waiting."""
        items = []
        while True:
            try:
                items.append(self._pending.get_nowait())
            except asyncio.QueueEmpty:
                return items

    async def close(self) -> None:
        """Stop the reader/writer tasks so they do not outlive this session.

        Without this a closed WebSocket leaves `_write` parked on the outbox
        and the loop reports the task as destroyed at shutdown, which reads
        like a probe failure in the log.
        """
        for task in (self.reader, self.writer):
            task.cancel()
        for task in (self.reader, self.writer):
            try:
                await task
            except asyncio.CancelledError:
                pass
            except Exception:
                pass


async def relay_reconnect_once(viewer_port: int, target: str, resume: str,
                               index: int) -> tuple[float, float]:
    """Reconnect through the relay with the session token; time to welcome.

    A viewer that dropped off a relayed session comes back the same way the
    direct probe does: it opens `/ws/connect?relay=1` again and presents the
    `session` token from its first welcome instead of another one-time code.
    The viewer core dials the relay afresh, so this also proves the relay
    ladder is not one-shot. Once the welcome arrives the session must still
    serve a file listing; a welcome that authenticates but leaves the channel
    dead fails the pass.
    """
    import websockets

    url = (f"ws://{url_host()}:{viewer_port}/ws/connect"
           f"?target={target}&relay=1")
    started = time.perf_counter()
    async with websockets.connect(url, open_timeout=15,
                                  max_size=16 * 1024 * 1024) as ws:
        session = WsSession(ws)
        session.send_json({
            "type": "hello",
            "session": resume,
            "name": f"relay-reconnect-{index}",
            "intent": "files",
            "capabilities": {"channels": ["files"]},
        })
        welcome = await session.recv_json("welcome", timeout=10.0)
        welcome_ms = (time.perf_counter() - started) * 1000
        if welcome.get("session_token") != resume:
            raise RuntimeError(
                "the relayed reconnect welcome did not echo the presented "
                "session token")
        if not (welcome.get("channels") or {}).get("files"):
            raise RuntimeError(
                "the relayed reconnect dropped the files channel: "
                f"{welcome.get('channels')}")
        session.send_json({"type": "file", "action": "browse", "path": ""})
        listing = await session.recv_json(
            "file", timeout=10.0,
            where=lambda m: m.get("action") == "listing")
        if not listing.get("ok"):
            raise RuntimeError(f"browse after relayed reconnect failed: {listing}")
        usable_ms = (time.perf_counter() - started) * 1000
        await session.close()
    print(f"relay reconnect {index}: welcome {welcome_ms:.1f} ms, "
          f"file round trip {usable_ms:.1f} ms")
    return welcome_ms, usable_ms


async def measure_relay_reconnects(viewer_port: int, target: str, resume: str,
                                   samples: int) -> list[float]:
    latencies = []
    for index in range(1, samples + 1):
        welcome_ms, _usable = await relay_reconnect_once(
            viewer_port, target, resume, index)
        latencies.append(welcome_ms)
    return latencies


async def run_relay_session(viewer_port: int, target: str, token: str,
                            upload_dir: str, payload: "PayloadSource",
                            terminal_lines: int = 0,
                            reconnect_samples: int = 0,
                            progress_every: int = 0
                            ) -> tuple[str, str, dict | None, str, list[float]]:
    """Drive one relayed session through the viewer core's `/ws/connect`."""
    import websockets

    url = (f"ws://{url_host()}:{viewer_port}/ws/connect"
           f"?target={target}&relay=1")
    async with websockets.connect(url, open_timeout=15,
                                  max_size=16 * 1024 * 1024) as ws:
        session = WsSession(ws)
        channels = ["files", "terminal"] if terminal_lines > 0 else ["files"]
        session.send_json({
            "type": "hello",
            "token": token,
            "name": "relay-probe",
            "intent": "files",
            "capabilities": {"channels": channels},
        })
        welcome = await session.recv_json("welcome", timeout=30.0)
        print(f"ok: welcome through the relay (session "
              f"{str(welcome.get('session', ''))[:8]}...)")
        host_path, digest = await exercise_file_channel(
            session, upload_dir, payload, progress_every=progress_every,
            label="relay ")
        terminal = None
        if terminal_lines > 0:
            # Terminal bytes on a relayed session share the control queue with
            # clipboard and chat, so this pass is what proves a long `seq`
            # burst is not truncated by that budget.
            terminal = await exercise_terminal(session, terminal_lines)
        resume = str(welcome.get("session_token") or "")
        await session.close()
    reconnects: list[float] = []
    if resume and reconnect_samples > 0:
        reconnects = await measure_relay_reconnects(
            viewer_port, target, resume, reconnect_samples)
    return host_path, digest, terminal, resume, reconnects


def run_relay(args, core: str) -> int:
    """Host and viewer cores paired only by the directory's QUIC relay."""
    if not os.path.isfile(args.relay_server):
        print(f"FAIL: relay server not found: {args.relay_server}",
              file=sys.stderr)
        return 2
    server = RelayServer(args.relay_server, args.workdir)
    settings = {
        "server_enabled": "1",
        "server_url": server.url,
        "server_ca": server.cert_path,
        "allow_remote_access": "1",
        "discovery_enabled": "0",
        "terminal_enabled": "0",
    }
    host = Host(core, os.path.join(args.workdir, "host"),
                extra_settings=settings)
    viewer = Host(core, os.path.join(args.workdir, "viewer"),
                  extra_settings=settings)
    failures: list[str] = []
    terminal_stats: dict | None = None
    reconnects: list[float] = []
    payload = make_payload(args.file_mib, 20261208)
    source_digest = payload.digest()
    print(f"sha256 (source)   {source_digest}")
    try:
        server.start()
        print(f"ok: relay server ready, QUIC relay on "
              f"{url_host()}:{server.quic_port}, directory {server.url}")
        host.start()
        if wait_until(lambda: NO_TLS_MARKER in host.log_text(),
                      time.time() + 10):
            raise ProbeSkip(
                "this core was built without OpenSSL, so it has no TLS and "
                "cannot register with the directory or serve the QUIC relay")
        host_match = wait_log_line(
            host.log_path, r"molink-server: registered as (\S+)", 90.0)
        host_id = host_match.group(1)
        print(f"ok: host registered as {host_id}")
        if args.terminal_lines > 0:
            # The remote terminal ships off by default. Turn it on through the
            # host's own loopback API, exactly as the direct run does.
            ready = host.wait_ready(args.timeout)
            settings_reply = http_post_json(
                host.port, "/api/settings?terminal_enabled=1",
                token=ready.get("token", ""))
            if not settings_reply.get("terminal_enabled"):
                raise RuntimeError("the host refused terminal_enabled=1")
            print("ok: host terminal enabled for this run")
        viewer.start()
        wait_log_line(viewer.log_path, r"molink-server: registered as (\S+)",
                      90.0)
        print("ok: viewer registered")

        device = wait_until(lambda: http_json(host.port, "/api/device"),
                            time.time() + args.timeout)
        if not device:
            raise RuntimeError("the host never answered /api/device")
        token = device.get("code", {}).get("value", "")
        if not token:
            raise RuntimeError("the host exposes no access code")

        host_path, received_digest, terminal_stats, resume, reconnects = \
            asyncio.run(run_relay_session(
                viewer.port, host_id, token, host.upload_dir, payload,
                args.terminal_lines, args.reconnect_samples,
                int(args.file_progress_mib * 1024 * 1024)))
        host_digest = sha256_of_file(host_path)
        print(f"sha256 (host copy) {host_digest}")
        print(f"sha256 (download)  {received_digest}")
        if host_digest != source_digest or received_digest != source_digest:
            failures.append("the relayed file round trip is not byte-exact")
        failures.extend(check_terminal(terminal_stats, args))

        if not resume:
            failures.append("the relayed welcome carried no resume token")
        elif args.reconnect_samples > 0:
            p50 = percentile(reconnects, 0.5)
            p95 = percentile(reconnects, 0.95)
            print(f"relay reconnect latency p50={p50:.1f}ms "
                  f"p95={p95:.1f}ms ({len(reconnects)} samples, budget "
                  f"{args.reconnect_budget_ms:.0f}ms)")
            if p95 > args.reconnect_budget_ms:
                failures.append(
                    f"relayed reconnect p95 {p95:.1f} ms exceeds the "
                    f"{args.reconnect_budget_ms:.0f} ms budget")
            if len(reconnects) < args.reconnect_samples:
                failures.append(
                    f"only {len(reconnects)} of {args.reconnect_samples} "
                    "relayed reconnects completed")

        time.sleep(0.5)
        text = host.log_text()
        lines = TRANSPORT_LINE.findall(text)
        print("--- session transport lines ---")
        for label, path, protocol in lines:
            print(f"session transport={label} path={path} protocol={protocol}")
        if not lines:
            print("<none>")
        ordered_quic = re.search(r"relay endpoint quic (\S+)", text)
        if ordered_quic:
            print(f"ok: the ladder's first relay endpoint is QUIC "
                  f"({ordered_quic.group(1)})")
        else:
            failures.append("the ladder never ordered a QUIC relay endpoint")
        relay_lines = [line for line in lines if line[1] == "relay"]
        if not relay_lines:
            failures.append("no `session transport=… path=relay` line")
        else:
            not_quic = [line for line in relay_lines if line[2] != "quic"]
            if not_quic:
                failures.append(
                    f"a relayed session did not use QUIC (lines: {not_quic})")
            expected_sessions = 1 + len(reconnects)
            if len(relay_lines) < expected_sessions:
                failures.append(
                    f"only {len(relay_lines)} relayed session(s) for "
                    f"{expected_sessions} attempt(s); a reconnect bypassed "
                    "the relay protocol")
        if any(path == "direct" for _label, path, _protocol in lines):
            failures.append("a direct session appeared in a relay-only run")
        resume_auths = re.findall(
            r"session\.auth [^\n]*method=resume [^\n]*ok=1", host.diag_text())
        print(f"relay resume-token authentications: {len(resume_auths)}")
        if reconnects and len(resume_auths) < len(reconnects):
            failures.append(
                f"only {len(resume_auths)} resume-token authentications for "
                f"{len(reconnects)} relayed reconnects; the reconnect may "
                "have spent a code")
    except ProbeSkip as skip:
        print(f"relay probe: SKIP ({skip})", file=sys.stderr)
        return 77
    except Exception as error:
        failures.append(f"{type(error).__name__}: {error}")
        if os.environ.get("MOLINK_PROBE_TRACE"):
            import traceback
            traceback.print_exc()
    finally:
        viewer.stop()
        host.stop()
        server.stop()

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        print(f"relay probe: FAIL ({len(failures)} failure(s))",
              file=sys.stderr)
        return 1
    print("relay probe: PASS")
    return 0


def entry_script(argv0: str | None = None) -> str:
    """The script ensure_dependencies() re-execs once the virtualenv is ready.

    Other probes (audio_quic_probe.py, audio_quality_quic_probe.py) call
    ensure_dependencies() and keep their own command line. Re-executing
    quic_probe.py with those arguments fails in its option parser, so when
    the caller was started as a script, re-exec that script instead; fall
    back to quic_probe.py for `-c`/REPL invocations and missing paths.
    """
    if argv0 is None:
        argv0 = sys.argv[0] if sys.argv else ""
    if argv0 and argv0 not in ("-c", "-") and argv0.endswith(".py"):
        path = os.path.abspath(argv0)
        if os.path.isfile(path):
            return path
    return os.path.abspath(__file__)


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
    os.execve(python, [python, entry_script()] + sys.argv[1:], env)


# --------------------------------------------------------------------------
# Main
# --------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core", required=True, help="path to molink-core")
    parser.add_argument("--workdir", required=True,
                        help="scratch and log directory")
    parser.add_argument("--timeout", type=float, default=30.0)
    parser.add_argument("--ipv6", action="store_true",
                        help="bind the host to :: and run every client over "
                             "::1, so an IPv4-only QUIC listener fails")
    parser.add_argument("--no-bootstrap", action="store_true",
                        help="fail instead of creating a private virtualenv")
    parser.add_argument("--keep", action="store_true",
                        help="keep the work directory and the host running")
    parser.add_argument("--relay", action="store_true",
                        help="run the relay-path probe instead: a directory "
                             "server plus a host and a viewer core, paired "
                             "only by the QUIC relay endpoint")
    parser.add_argument("--relay-server",
                        default=os.environ.get("MOLINK_SERVER_BINARY", ""),
                        help="path to the molink-server binary (needed with "
                             "--relay); MOLINK_SERVER_BINARY also works")
    parser.add_argument("--reconnect-samples", type=int, default=5,
                        help="reconnects with the resume token to time "
                             "(0 disables the reconnect budget check)")
    parser.add_argument("--reconnect-budget-ms", type=float, default=1500.0,
                        help="p95 reconnect-to-welcome budget in milliseconds")
    parser.add_argument("--loss", type=float, default=0.0,
                        help="fraction of QUIC datagrams the relay drops "
                             "(0.03 = 3%%), applied in both directions")
    parser.add_argument("--reorder", type=float, default=0.0,
                        help="fraction of datagrams the relay delivers late")
    parser.add_argument("--loss-seed", type=int, default=20261206,
                        help="seed for the relay's drop/reorder decisions")
    parser.add_argument("--video-soak", type=float, default=0.0,
                        help="seconds to keep the session open counting "
                             "video frames (needs the synthetic capture)")
    parser.add_argument("--video-codec", default="",
                        help="encoder to request before the soak (e.g. h264); "
                             "local builds without an encoder refuse it, so "
                             "the default negotiates nothing")
    parser.add_argument("--min-frames", type=int, default=0,
                        help="minimum frames that must arrive during the soak")
    parser.add_argument("--max-frame-gap-ms", type=float, default=1500.0,
                        help="longest allowed gap between two frames")
    parser.add_argument("--file-mib", type=float, default=1.0,
                        help="size of the upload/download file pass in MiB "
                             "(default 1); the content is generated from a "
                             "seed, so a multi-gigabyte run needs no buffer")
    parser.add_argument("--file-progress-mib", type=float, default=0.0,
                        help="print one download progress line per this many "
                             "MiB, so a stall is located instead of reported "
                             "as a bare timeout")
    parser.add_argument("--file-resume-mib", type=float, default=0.0,
                        help="after this many MiB of the download, close the "
                             "session and resume it from that byte in a new "
                             "one with the resume token (0 disables); the "
                             "composed SHA-256 must still match the source")
    parser.add_argument("--concurrent-file-mib", type=float, default=0.0,
                        help="transfer this many MiB while the video soak is "
                             "running instead of before it (needs --video-soak)")
    parser.add_argument("--concurrent-min-frames", type=int, default=0,
                        help="frames that must arrive during the file pass")
    parser.add_argument("--terminal-lines", type=int, default=0,
                        help="open a terminal that prints `seq 1 N` and "
                             "verify every 0x1a packet's seq and bytes "
                             "(0 disables the terminal pass)")
    parser.add_argument("--terminal-concurrent", action="store_true",
                        help="run the terminal pass while video frames are "
                             "flowing on the same session (needs --video-soak)")
    args = parser.parse_args()

    global CLIENT_HOST, BIND_HOST
    if args.ipv6:
        CLIENT_HOST = "::1"
        BIND_HOST = "::"

    if not os.environ.get("MOLINK_PROBE_BOOTSTRAPPED"):
        ensure_dependencies(args.workdir, allow=not args.no_bootstrap)

    if os.path.isdir(args.workdir) and not args.keep:
        shutil.rmtree(args.workdir, ignore_errors=True)
    os.makedirs(args.workdir, exist_ok=True)
    core = args.core
    if not os.path.isfile(core):
        print(f"FAIL: core not found: {core}", file=sys.stderr)
        return 2

    if args.relay:
        if args.file_resume_mib > 0:
            print("FAIL: --file-resume-mib drives a direct session; the relay "
                  "run does not carry it", file=sys.stderr)
            return 2
        return run_relay(args, core)
    if args.file_resume_mib > 0 and (args.concurrent_file_mib > 0
                                     or args.terminal_concurrent):
        print("FAIL: --file-resume-mib needs the plain single-session file "
              "pass, not the concurrent video variants", file=sys.stderr)
        return 2

    host = Host(core, args.workdir)
    host.start()
    failures: list[str] = []
    payload = make_payload(args.file_mib)
    source_digest = payload.digest()
    print(f"sha256 (source)   {source_digest}")
    received_digest = ""
    reconnects: list[float] = []
    resume_offset = 0
    try:
        device = host.wait_ready(args.timeout)
        token = device["code"]["value"]
        print(f"ok: host ready on {host.port} "
              f"(quic {host.quic_port}, http3 {host.http3_port})")
        if args.terminal_lines > 0:
            # The remote terminal ships off by default; the probe is loopback,
            # so the host accepts the switch and the welcome can advertise it.
            settings = http_post_json(
                host.port, "/api/settings?terminal_enabled=1",
                token=device.get("token", ""))
            if not settings.get("terminal_enabled"):
                raise RuntimeError("the host refused terminal_enabled=1")
            print("ok: host terminal enabled for this run")

        outcome = asyncio.run(run_checks(
            host, token, payload, source_digest, args))
        received_digest = outcome["digest"]
        resume_token = outcome["resume"]
        reconnects = outcome["reconnects"]
        file_pass_ran = not (args.terminal_concurrent
                             and args.concurrent_file_mib <= 0
                             and args.video_soak > 0)
        if file_pass_ran and received_digest != source_digest:
            failures.append(
                f"download sha256 mismatch: {received_digest} != {source_digest}")
        failures.extend(check_relay(outcome["relay"], args))
        failures.extend(check_video(outcome["video"], args))
        failures.extend(check_concurrent(outcome["video"], args))
        failures.extend(check_terminal(outcome["terminal"], args))
        resume_pass = outcome.get("resume_pass") or {}
        if args.file_resume_mib > 0:
            if not resume_pass:
                failures.append(
                    "--file-resume-mib was requested but the resume pass "
                    "never ran")
            else:
                resume_offset = int(resume_pass["offset"])
                if not 0 < resume_pass["offset"] < resume_pass["size"]:
                    failures.append(
                        f"the resume pass stopped at {resume_pass['offset']} "
                        f"of {resume_pass['size']} bytes, not inside the "
                        "file, so it never exercised a partial download")
                if resume_pass["digest"] != source_digest:
                    failures.append(
                        "resumed download sha256 mismatch: "
                        f"{resume_pass['digest']} != {source_digest}")

        # M1 budget: the resume token a viewer got in its welcome must bring it
        # back within 1.5 s, through QUIC, without spending another code.
        if not resume_token:
            failures.append("the first welcome carried no resume token")
        elif args.reconnect_samples > 0:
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
    except ProbeSkip as skip:
        print(f"quic probe: SKIP ({skip})", flush=True)
        return 77
    except Exception as error:
        failures.append(f"{type(error).__name__}: {error}")
        if os.environ.get("MOLINK_PROBE_TRACE"):
            import traceback
            traceback.print_exc()
    finally:
        host.stop()

    print(f"sha256 (received) {received_digest or '<none>'}")
    expected_resumes = len(reconnects)
    if resume_offset > 0:
        # The resumed download is itself a resume-token authentication; require
        # it to be logged as one, so the second session did not spend a code.
        expected_resumes = max(expected_resumes, 1)
    lines, log_failures = check_logs(host, expected_resumes)
    failures.extend(log_failures)
    if resume_offset > 0:
        # The pull offset is only a resume if the host actually seeked: its own
        # diag log is the independent record (the `file.resume` line is not
        # mirrored to stdout), so a viewer that silently restarted at zero
        # cannot pass on the digest alone.
        logged = re.findall(r"file\.resume\b[^\n]*\boffset=(\d+)",
                            host.diag_text())
        if str(resume_offset) not in logged:
            failures.append(
                "the host logged no file.resume at the pulled offset "
                f"{resume_offset} (saw {logged or 'none'})")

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


async def _run_quic(host: Host, token: str, payload: "PayloadSource",
                    source_digest: str, port: int | None = None,
                    video_soak: float = 0.0,
                    video_codec: str = "",
                    concurrent: bool = False,
                    terminal_lines: int = 0,
                    terminal_under_video: bool = False,
                    concurrent_payload: "PayloadSource | None" = None,
                    file_progress: int = 0,
                    resume_after: int = 0):
    result = {"digest": "", "session_token": "", "video": None,
              "terminal": None, "resume_pass": None}
    resume_state: dict = {}

    async def body(session: QuicSession, welcome: dict) -> None:
        result["session_token"] = welcome.get("session_token", "")
        if video_soak > 0 and (concurrent or terminal_under_video):
            # The file and terminal bytes share this one stream with the
            # frames, so each pass starts only after the picture is actually
            # flowing: a session that never delivered a frame proves nothing
            # about whether its other traffic can starve the video.
            async def during() -> dict:
                await wait_first_frame(session)
                stats: dict = {}
                if concurrent:
                    host_path, digest, stats = await transfer_with_video(
                        session, host.upload_dir,
                        concurrent_payload if concurrent_payload is not None
                        else payload, progress_every=file_progress)
                    print("sha256 (host copy) "
                          f"{sha256_of_file(host_path)}")
                    print(f"sha256 (download)  {digest}")
                    result["digest"] = digest
                if terminal_lines > 0:
                    stats["terminal"] = await exercise_terminal(
                        session, terminal_lines)
                    result["terminal"] = stats["terminal"]
                return stats

            result["video"] = await soak_video(session, video_soak,
                                               video_codec, during)
            return
        if terminal_lines > 0:
            result["terminal"] = await exercise_terminal(session, terminal_lines)
        host_path, digest = await exercise_file_channel(
            session, host.upload_dir, payload, progress_every=file_progress)
        print("sha256 (host copy) " f"{sha256_of_file(host_path)}")
        print(f"sha256 (download)  {digest}")
        result["digest"] = digest
        if resume_after > 0:
            # Phase one of the resume pass: pull the head of the same file and
            # then return, which closes this session mid-download. A viewer
            # does the same when the network drops while `*.molink.part` is
            # still growing; the second session must continue, not restart.
            hasher = hashlib.sha256()
            part = await pull_download_range(
                session, host_path, 0, resume_after, hasher, payload,
                progress_every=file_progress, label="resume 1/2: ")
            resume_state.update(path=host_path, hasher=hasher,
                                offset=part["received"], size=part["size"])
            print(f"ok: closed the session after {part['received']} of "
                  f"{part['size']} downloaded bytes")
        if video_soak > 0:
            result["video"] = await soak_video(session, video_soak,
                                               video_codec)

    channels = ["video", "files"]
    if terminal_lines > 0:
        channels.append("terminal")
    hello = {
        "type": "hello",
        "token": token,
        "name": "quic-probe",
        "intent": "desktop",
        "video_push": True,
        "capabilities": {
            "channels": channels,
            "video": {"h264": True, "video_push": True,
                      "tile_deflate": True},
        },
    }
    await run_quic_session(port if port is not None else host.quic_port,
                           hello, body, host.quic_host)
    if resume_state:
        # Phase two: a new connection presents the resume token and pulls the
        # same file from the byte where phase one stopped, exactly like the
        # page after a drop. The digest is composed from both phases, so a
        # restart-from-zero or a skipped chunk changes it.
        resume_token = result["session_token"]
        if not resume_token:
            raise RuntimeError(
                "the first welcome carried no resume token, so the download "
                "cannot be resumed")

        async def resume_body(session: QuicSession, welcome: dict) -> None:
            if welcome.get("session_token") != resume_token:
                raise RuntimeError(
                    "the resume welcome did not echo the presented session "
                    "token, so the transfer would restart from zero")
            if not (welcome.get("channels") or {}).get("files"):
                raise RuntimeError(
                    "the resume welcome dropped the files channel: "
                    f"{welcome.get('channels')}")
            part = await pull_download_range(
                session, resume_state["path"], resume_state["offset"], None,
                resume_state["hasher"], payload,
                progress_every=file_progress, label="resume 2/2: ")
            if part["received"] != part["size"]:
                raise RuntimeError(
                    f"the resumed download stopped at {part['received']} of "
                    f"{part['size']} bytes")
            resume_state["second"] = part

        resume_hello = {
            "type": "hello",
            "session": resume_token,
            "name": "quic-probe-resume",
            "intent": "files",
            "capabilities": {"channels": ["files"]},
        }
        await run_quic_session(
            port if port is not None else host.quic_port, resume_hello,
            resume_body, host.quic_host)
        digest = resume_state["hasher"].hexdigest()
        print(f"ok: resumed {resume_state['path'].rsplit('/', 1)[-1]} at "
              f"{resume_state['offset']} bytes in a new session and pulled "
              f"the rest in {resume_state['second']['seconds']:.1f} s")
        print(f"sha256 (resumed)  {digest}")
        result["resume_pass"] = {"offset": resume_state["offset"],
                                 "size": resume_state["size"],
                                 "digest": digest}
    return result["digest"], result["session_token"], result["video"], \
        result["terminal"], result["resume_pass"]


async def run_checks(host: Host, token: str, payload: "PayloadSource",
                     source_digest: str, args) -> dict:
    """Run the session and its reconnects on one loop, behind the relay.

    The relay is an asyncio datagram endpoint; a reconnect that ran in a new
    asyncio.run() loop would bypass it and quietly test a clean path after the
    first session. One loop keeps every connection impaired.
    """
    relay = None
    if args.loss > 0 or args.reorder > 0:
        relay = await LossyRelay(host.quic_port, args.loss, args.reorder,
                                 args.loss_seed,
                                 upstream_host=host.quic_host).start()
        print(f"ok: lossy relay {url_host()}:{relay.port} -> quic "
              f"{url_host(host.quic_host)}:{host.quic_port} "
              f"(loss {args.loss:.1%}, reorder {args.reorder:.1%})")
    port = relay.port if relay is not None else host.quic_port
    outcome: dict = {"digest": "", "resume": "", "video": None,
                     "terminal": None, "reconnects": [], "relay": None,
                     "resume_pass": None}
    try:
        (outcome["digest"], outcome["resume"], outcome["video"],
         outcome["terminal"],
         outcome["resume_pass"]) = await _run_quic(
            host, token, payload, source_digest, port,
            args.video_soak, args.video_codec,
            args.concurrent_file_mib > 0, args.terminal_lines,
            args.terminal_concurrent,
            concurrent_payload=(
                make_payload(args.concurrent_file_mib, 20261207)
                if args.concurrent_file_mib > 0 else None),
            file_progress=int(args.file_progress_mib * 1024 * 1024),
            resume_after=int(args.file_resume_mib * 1024 * 1024))
        if outcome["resume"] and args.reconnect_samples > 0:
            outcome["reconnects"] = await measure_reconnects(
                host, outcome["resume"], args.reconnect_samples, port)
    finally:
        if relay is not None:
            outcome["relay"] = relay.report()
            await relay.close()
    return outcome


if __name__ == "__main__":
    sys.exit(main())
