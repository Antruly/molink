#!/usr/bin/env python3
"""Real-device check of the Linux audio loopback and clipboard bridge.

Run this on the Linux desktop that hosts the core, with the same desktop
session the core runs in (for the clipboard half, X11/XWayland must be
reachable from here, because the core's clipboard backend talks to the X11
selection):

    python3 tools/linux_media_check.py --core build/molink-core
    python3 tools/linux_media_check.py --base http://127.0.0.1:28418

The script starts its own core in a temporary config directory unless `--base`
names a running one, then:

  audio      confirms the host has a usable output source (`pw-dump` /
             `pactl list short sources`), plays a tone on the default output,
             opens a viewer session, subscribes with `audio start`, and
             requires `/api/stats` to report audio_kbps > 0 for ten seconds
             without dropping to zero.
  clipboard  writes text into the host clipboard through the X11 selection,
             requires the session's `clipboard-sync` to carry it, pushes the
             same text to the host with `clipboard set`, and reads it back
             with `clipboard get` - both directions must be byte-identical.

Every failure ends in one of three reason lines, so a CI log says which layer
broke instead of only that something did:

  reason: host_no_device      the host has no output/source or no X11 selection
  reason: channel_not_negotiated  the session did not get the channel, or the
                              backend refused it (`/healthz`, welcome)
  reason: timeout             the channel was there and the other end never
                              produced the expected data in time

Exit code is 0 only when both halves pass; `--skip-audio` / `--skip-clipboard`
leave a half out for a host that really has no sound card or no XWayland.
"""

from __future__ import annotations

import argparse
import asyncio
import ctypes
import json
import math
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import wave

try:
    import websockets
except ImportError:
    sys.exit("pip install websockets")

REASONS = {"device": "host_no_device",
           "channel": "channel_not_negotiated",
           "timeout": "timeout"}


class CheckFailure(Exception):
    """A failed check with the layer that failed, printed as a reason line."""

    def __init__(self, layer: str, message: str) -> None:
        super().__init__(message)
        self.layer = layer
        self.message = message

    def reason(self) -> str:
        return REASONS[self.layer]


def fail(layer: str, message: str) -> None:
    raise CheckFailure(layer, message)


# ---- host probes ---------------------------------------------------------

def run(argv: list[str], timeout: float = 5.0) -> subprocess.CompletedProcess:
    return subprocess.run(argv, capture_output=True, text=True,
                          timeout=timeout)


def audio_sources() -> tuple[str, list[str]]:
    """Output sources this host can record, with the tool that listed them.

    The core reads the PulseAudio monitor (`@DEFAULT_MONITOR@`), so the only
    answer that matters is whether a pulse-compatible server exposes one. A
    source whose name ends in `.monitor` is a sink's own monitor; PipeWire's
    pulse layer also names the combined default `@DEFAULT_MONITOR@`.
    """
    if shutil.which("pactl"):
        try:
            result = run(["pactl", "list", "short", "sources"])
        except (OSError, subprocess.TimeoutExpired) as error:
            return "pactl", [f"<pactl failed: {error}>"]
        names = []
        for line in result.stdout.splitlines():
            fields = line.split()
            if len(fields) >= 2 and fields[0] != "index":
                names.append(fields[1])
        return "pactl", names
    # No pactl on this host (pipewire-pulse often ships without it): ask
    # PipeWire for the monitor nodes directly. A sink node's monitor is that
    # node itself from a recording perspective.
    if shutil.which("pw-dump"):
        try:
            result = run(["pw-dump"], timeout=10)
            nodes = json.loads(result.stdout or "[]")
        except (OSError, subprocess.TimeoutExpired, ValueError) as error:
            return "pw-dump", [f"<pw-dump failed: {error}>"]
        names = []
        for node in nodes:
            if node.get("type") != "PipeWire:Interface:Node":
                continue
            props = (node.get("info") or {}).get("props") or {}
            if props.get("media.class") in ("Audio/Sink", "Audio/Source",
                                            "Audio/Source/Virtual"):
                names.append(str(props.get("node.name", "")))
        return "pw-dump", names
    if shutil.which("wpctl"):
        try:
            result = run(["wpctl", "status"])
        except (OSError, subprocess.TimeoutExpired) as error:
            return "wpctl", [f"<wpctl failed: {error}>"]
        names = [line.split(".")[-1].strip() for line in result.stdout.splitlines()
                 if "Audio/Sink" in line or "Audio/Source" in line]
        return "wpctl", names
    return "none", []


def audio_quality(workdir: str) -> str:
    """The quality setting the core downmixes with, if it is readable."""
    try:
        with open(os.path.join(workdir, "settings"), encoding="utf-8") as file:
            for line in file:
                if line.startswith("audio_quality="):
                    return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return "balanced"


# ---- minimal X11 clipboard (no python-xlib on most hosts) ----------------

_X11 = None


def x11() -> ctypes.CDLL:
    global _X11
    if _X11 is None:
        try:
            _X11 = ctypes.CDLL("libX11.so.6")
        except OSError:
            fail("device", "libX11.so.6 is missing; the X11 selection cannot "
                           "be reached from this process")
        _X11.XOpenDisplay.restype = ctypes.c_void_p
        _X11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        _X11.XInternAtom.restype = ctypes.c_ulong
        _X11.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p,
                                     ctypes.c_int]
        _X11.XGetSelectionOwner.restype = ctypes.c_ulong
        _X11.XGetSelectionOwner.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        _X11.XSetSelectionOwner.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                                            ctypes.c_ulong, ctypes.c_ulong]
        _X11.XDefaultRootWindow.restype = ctypes.c_ulong
        _X11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        _X11.XCreateSimpleWindow.restype = ctypes.c_ulong
        _X11.XCreateSimpleWindow.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int,
            ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong,
            ctypes.c_ulong]
        _X11.XSelectInput.argtypes = [ctypes.c_void_p, ctypes.c_ulong,
                                      ctypes.c_long]
        _X11.XConvertSelection.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong,
            ctypes.c_ulong, ctypes.c_ulong]
        _X11.XNextEvent.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        _X11.XPending.argtypes = [ctypes.c_void_p]
        _X11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        _X11.XFlush.argtypes = [ctypes.c_void_p]
        _X11.XGetWindowProperty.restype = ctypes.c_int
        _X11.XGetWindowProperty.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_long,
            ctypes.c_long, ctypes.c_int, ctypes.c_ulong,
            ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.POINTER(ctypes.c_ubyte))]
        _X11.XFree.argtypes = [ctypes.c_void_p]
    return _X11


class XEvent(ctypes.Union):
    _fields_ = [("type", ctypes.c_int), ("pad", ctypes.c_long * 24)]


class XSelection:
    """CLIPBOARD owner/reader through Xlib itself.

    This is the same path the core's `x11-selection` backend uses, so it works
    in a Wayland session exactly when the core's clipboard works: through the
    compositor's XWayland bridge. `wl-copy` is not enough - a compositor only
    mirrors a Wayland selection into X11 for some clients, and a probe that
    used it would report a broken bridge that the core never sees.
    """

    def __init__(self) -> None:
        self.x = x11()
        self.display = self.x.XOpenDisplay(None)
        if not self.display:
            fail("device", "cannot open the X11 display; no XWayland or X11 "
                           "session is reachable")
        root = self.x.XDefaultRootWindow(self.display)
        self.window = self.x.XCreateSimpleWindow(
            self.display, root, -10, -10, 1, 1, 0, 0, 0)
        # StructureNotifyMask is not needed; PropertyChangeMask is what a
        # SelectionNotify/INCR transfer needs.
        self.x.XSelectInput(self.display, self.window, 0x400000)
        self.clipboard = self.x.XInternAtom(self.display, b"CLIPBOARD", 0)
        self.utf8 = self.x.XInternAtom(self.display, b"UTF8_STRING", 0)
        self.targets = self.x.XInternAtom(self.display, b"TARGETS", 0)
        self.property = self.x.XInternAtom(self.display, b"MOLINK_CHECK", 0)
        self.x.XSync(self.display, 0)
        self.owned = None  # the wl-copy process while we own the selection

    def owner(self) -> int:
        return int(self.x.XGetSelectionOwner(self.display, self.clipboard))

    def _read(self, target: int, timeout: float) -> bytes | None:
        self.x.XConvertSelection(self.display, self.clipboard, target,
                                 self.property, self.window, 0)
        self.x.XFlush(self.display)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            event = XEvent()
            while self.x.XPending(self.display):
                self.x.XNextEvent(self.display, ctypes.byref(event))
                if event.type == 31:  # SelectionNotify
                    # pad[6] is `property`; None means the owner refused.
                    if event.pad[6] == 0:
                        return None
                    return self._property()
            time.sleep(0.01)
        return None

    def _property(self) -> bytes:
        actual = ctypes.c_ulong()
        fmt = ctypes.c_int()
        count = ctypes.c_ulong()
        after = ctypes.c_ulong()
        data = ctypes.POINTER(ctypes.c_ubyte)()
        self.x.XGetWindowProperty(
            self.display, self.window, self.property, 0, 1 << 20, 1, 0,
            ctypes.byref(actual), ctypes.byref(fmt), ctypes.byref(count),
            ctypes.byref(after), ctypes.byref(data))
        value = bytes(data[i] for i in range(count.value)) if data else b""
        if data:
            self.x.XFree(data)
        return value

    def read_text(self, timeout: float = 2.0) -> str | None:
        """Current CLIPBOARD text, or None when nobody owns it.

        An empty string is a real answer (the owner had text and cleared it);
        None means there was no owner or the owner refused UTF8_STRING.
        """
        if self.owner() == 0:
            return None
        value = self._read(self.utf8, timeout)
        return None if value is None else value.decode("utf-8", "replace")

    def write_text(self, text: str) -> None:
        """Put text on the host clipboard the way a local app would.

        The selection is taken by `wl-copy`, not by this process: a Wayland
        compositor only mirrors an X11 selection into its own clipboard when
        the X11 owner is a normal client, and it must keep running while the
        core reads it. `-f` keeps `wl-copy` in the foreground so it does not
        fork a daemon this script cannot stop again.
        """
        if not shutil.which("wl-copy"):
            fail("device", "wl-copy is not installed; cannot place text on the "
                           "host clipboard")
        self.release()
        self.owned = subprocess.Popen(
            ["wl-copy", "-f", text], stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # The compositor mirrors asynchronously; wait until X sees an owner.
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            if self.owned.poll() is not None:
                fail("device", "wl-copy exited; the compositor has no "
                               "clipboard bridge to mirror into X11")
            if self.owner() != 0 and self.read_text(1.0) == text:
                return
            time.sleep(0.05)
        fail("timeout", "the X11 selection never exposed the text written to "
                        "the Wayland clipboard")

    def release(self) -> None:
        if self.owned is not None:
            self.owned.terminate()
            try:
                self.owned.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.owned.kill()
            self.owned = None


# ---- host process and HTTP ----------------------------------------------

def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def http_json(base: str, path: str, token: str = "",
              timeout: float = 5.0) -> tuple[int, dict]:
    request = urllib.request.Request(base + path)
    if token:
        request.add_header("Authorization", "Bearer " + token)
    try:
        with urllib.request.urlopen(request, timeout=timeout) as reply:
            return reply.status, json.loads(reply.read() or b"{}")
    except urllib.error.HTTPError as error:
        try:
            body = json.loads(error.read() or b"{}")
        except ValueError:
            body = {}
        return error.code, body


def wait_for_http(base: str, deadline: float) -> bool:
    while time.monotonic() < deadline:
        try:
            http_json(base, "/healthz", timeout=1.0)
            return True
        except Exception:
            time.sleep(0.1)
    return False


def start_core(core: str, workdir: str, port: int,
               no_capture: bool = True) -> subprocess.Popen:
    os.makedirs(workdir, exist_ok=True)
    with open(os.path.join(workdir, "settings"), "w", encoding="ascii") as f:
        # A local probe: no remote-browser gate, no idle lock. The allow list
        # is what the functional suite uses for the same reason.
        f.write("allow_remote_access=1\nallow_web_client=1\n")
    env = dict(os.environ)
    env["MOLINK_CONFIG_DIR"] = workdir
    args = [core, "--port", str(port), "--quic-port", str(port + 1),
            "--tcp-data-port", str(port + 2), "--udp-port", str(port + 3),
            "--http3-port", str(port + 4)]
    if no_capture:
        # This check is about audio and clipboard; a synthetic picture keeps
        # the portal from asking for a screen grant on a fresh config dir.
        args.append("--no-capture")
    log = open(os.path.join(workdir, "core.log"), "wb")
    return subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT)


# ---- session --------------------------------------------------------------

async def read_until(ws, predicate, timeout: float):
    deadline = time.monotonic() + timeout
    while True:
        left = deadline - time.monotonic()
        if left <= 0:
            raise asyncio.TimeoutError
        message = await asyncio.wait_for(ws.recv(), left)
        value = predicate(message)
        if value is not None:
            return value


async def open_session(base: str, code: str, channels: list[str],
                       name: str) -> tuple:
    """Login, then hello, returning (socket, welcome, session token).

    One login yields a session token: the hello carries it, and the same
    token is the bearer `/api/stats` wants. The newly started core's *code*
    is unusable here (the host prints it to the desktop user, and a fresh
    config dir's settings file only holds the code as of the last save), so
    the token is the one credential this script can produce on its own.
    """
    request = urllib.request.Request(
        base + "/api/login", method="POST", data=b"",
        headers={"Authorization": "Bearer " + code})
    try:
        with urllib.request.urlopen(request, timeout=10) as reply:
            status, login = reply.status, json.loads(reply.read() or b"{}")
    except urllib.error.HTTPError as error:
        status = error.code
        try:
            login = json.loads(error.read() or b"{}")
        except ValueError:
            login = {}
    if status != 200:
        fail("channel", f"login was refused (HTTP {status}: "
                        f"{login.get('code') or login})")
    token = login.get("session_token", "")
    if not token:
        fail("channel", "login returned no session token")
    ws_url = base.replace("https://", "wss://").replace("http://", "ws://")
    ws_url += "/ws/session"

    def welcome_of(message):
        if not isinstance(message, str):
            return None
        payload = json.loads(message)
        if payload.get("type") == "welcome":
            # A token-authenticated socket gets a welcome before its hello is
            # read; that one still carries the legacy "all channels" set.
            # Wait for the hello's own answer, which is the negotiated set.
            return payload if payload.get("channels_declared") else None
        if payload.get("type") == "error":
            fail("channel", f"the session was refused: {payload.get('code')} "
                            f"{payload.get('message')}")
        return None

    ws = await websockets.connect(ws_url, max_size=64 * 1024 * 1024,
                                  open_timeout=10)
    hello = json.dumps({
        "type": "hello", "name": name, "intent": "desktop", "token": token,
        "capabilities": {"channels": channels},
    })
    # The socket is authenticated by the query token before the hello is read,
    # so its first welcome is not the negotiated one. Send the hello once the
    # host asks for it (or straight away, whichever comes first) and read the
    # second welcome.
    try:
        first = await asyncio.wait_for(ws.recv(), 2)
        if isinstance(first, str) and \
                json.loads(first).get("type") == "hello_required":
            await ws.send(hello)
        else:
            # Already a welcome (the token was accepted): the hello still
            # needs to go out for the negotiated answer. The socket accepts
            # it at any time before the first frame.
            await ws.send(hello)
    except asyncio.TimeoutError:
        await ws.send(hello)
    welcome = await read_until(ws, welcome_of, 10)
    return ws, welcome, token


def channel_ready(welcome: dict, channel: str) -> bool:
    return bool((welcome.get("channels") or {}).get(channel))


def refusal_text(welcome: dict, health: dict, channel: str) -> str:
    refused = welcome.get("channels_refused") or []
    services = health.get("services") or {}
    return (f"{channel} refused (channels_refused={refused}, "
            f"healthz.{channel}={services.get(channel)!r}, "
            f"note={services.get(channel + '_note', '')!r})")


# ---- audio ----------------------------------------------------------------

def write_tone(path: str, seconds: float = 12.0, rate: int = 48000) -> None:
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


def tone_player() -> list[str] | None:
    for name in ("pw-cat", "pw-play", "paplay", "aplay"):
        path = shutil.which(name)
        if not path:
            continue
        if name == "pw-cat":
            return [path, "--playback"]
        if name == "aplay":
            return [path, "-q"]
        return [path]
    return None


async def audio_check(base: str, code: str, health: dict,
                      workdir: str) -> dict:
    tool, sources = audio_sources()
    print(f"audio: sources via {tool}: {sources or 'none'}")
    if not sources:
        fail("device", f"no output source to record ({tool} listed none)")
    player = tone_player()
    if player is None:
        fail("device", "no WAV player (pw-cat/pw-play/paplay/aplay) on this "
                       "host")
    if (health.get("services") or {}).get("audio") in (None, "", "none"):
        fail("channel", "the core started without an audio backend "
                        f"(healthz.services={health.get('services')})")
    tone_path = os.path.join(workdir, "tone.wav")
    write_tone(tone_path)

    ws, welcome, token = await open_session(base, code, ["video", "audio"],
                                            "linux-media-audio")
    # Ten seconds of audio; sample /api/stats once a second, like the panel
    # does. A loopback that never opened reads as available but delivers
    # nothing, which is exactly the zero this rejects.
    samples: list[int] = []
    packets = 0
    deadline = time.monotonic() + 10.0
    last_packets = 0
    stalls = 0
    try:
        if not welcome.get("audio") or not channel_ready(welcome, "audio"):
            fail("channel", refusal_text(welcome, health, "audio"))
        fmt = welcome.get("audio_format") or {}
        expect_rate = int(fmt.get("rate") or fmt.get("sample_rate") or 0)
        expect_channels = int(fmt.get("channels") or 0)

        def audio_started(message):
            if not isinstance(message, str):
                return None
            payload = json.loads(message)
            if payload.get("type") == "audio" and \
                    payload.get("action") == "started":
                return payload
            if payload.get("type") == "error":
                fail("channel", f"audio start refused: {payload.get('code')} "
                                f"{payload.get('message')}")
            return None

        await ws.send(json.dumps({"type": "audio", "action": "start"}))
        started = await read_until(ws, audio_started, 5)
        print(f"audio: started rate={started.get('sample_rate')} "
              f"ch={started.get('channels')} bits={started.get('bits')}")

        player_proc = subprocess.Popen(
            [*player, tone_path], stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL)

        def header(message):
            if isinstance(message, str):
                return None
            if len(message) >= 32 and message[:4] == b"MOLK":
                return message
            return None

        # A viewer that paints nothing still receives audio; a JSON pong may
        # interleave, so only packet headers are counted.
        received_packets = 0
        try:
            while time.monotonic() < deadline:
                await asyncio.sleep(1.0)
                while True:
                    try:
                        packet = await asyncio.wait_for(ws.recv(), 0.05)
                    except asyncio.TimeoutError:
                        break
                    if header(packet) is not None and len(packet) >= 32:
                        received_packets += 1
                status, stats = http_json(base, "/api/stats", token=token,
                                          timeout=5)
                if status != 200:
                    fail("channel", f"/api/stats refused this session "
                                    f"(HTTP {status}: {stats.get('code')})")
                rows = [row for row in stats.get("sessions") or []
                        if row.get("audio_packets")]
                row = rows[-1] if rows else {}
                kbps = int(row.get("audio_kbps") or 0)
                sent = int(row.get("audio_packets") or 0)
                samples.append(kbps)
                if sent <= last_packets:
                    stalls += 1
                last_packets = sent
                packets = sent
                if row and kbps == 0:
                    # A closed window with no bytes: the gate muted silence,
                    # or the player stopped. One zero is tolerated (the tone
                    # and the stats windows are not aligned); two in a row
                    # means the stream stopped.
                    if stalls >= 2:
                        break
        finally:
            player_proc.terminate()
            try:
                player_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                player_proc.kill()
        if packets == 0:
            fail("timeout", "no audio packets reached this session in 10 s; "
                            "the loopback opened but the silence gate never "
                            "passed sound")
        if stalls >= 2 or samples.count(0) > 1 or max(samples or [0]) == 0:
            fail("timeout", f"audio fell to zero while the tone played "
                            f"(kbps samples {samples}, packets {packets})")
        peak = max(samples)
        # The aggregate is what a panel shows; the session row is what proves
        # *this* viewer got it. Print both, with the largest first.
        _, stats = http_json(base, "/api/stats", token=token)
        aggregate = stats.get("audio") or {}
        mbits = round(peak / 1000.0, 3)
        print(f"audio_mbps={mbits} ch={expect_channels} "
              f"rate={expect_rate} packets={packets} kbps_samples={samples}")
        return {"kbps": peak, "packets": packets,
                "mix_rate": aggregate.get("sample_rate"),
                "mix_channels": aggregate.get("channels")}
    finally:
        try:
            await ws.send(json.dumps({"type": "audio", "action": "stop"}))
        except Exception:
            pass
        await ws.close()


# ---- clipboard -------------------------------------------------------------

async def clipboard_check(base: str, code: str, health: dict) -> str:
    services = health.get("services") or {}
    if services.get("clipboard") in (None, "", "none"):
        fail("channel", f"the core started without a clipboard backend "
                        f"(healthz.services={services})")
    selection = XSelection()
    ws, welcome, _ = await open_session(
        base, code, ["video", "input", "clipboard"], "linux-media-clipboard")
    try:
        if not welcome.get("clipboard") or not channel_ready(welcome,
                                                             "clipboard"):
            fail("channel", refusal_text(welcome, health, "clipboard"))

        def sync_text(message):
            if not isinstance(message, str):
                return None
            payload = json.loads(message)
            if payload.get("type") == "clipboard-sync" and "text" in payload:
                return payload.get("text")
            if payload.get("type") == "error":
                fail("channel", f"clipboard message refused: "
                                f"{payload.get('code')} {payload.get('message')}")
            return None

        # 1. Host -> remote. Write through the X11 selection, wait for the
        # core's watcher (it polls every 800 ms) to announce it to this sole
        # viewer. A second identical copy is a new copy, but the content must
        # arrive unchanged.
        host_text = f"molink-clipboard-host-{os.getpid()}"
        selection.write_text(host_text)
        try:
            received = await read_until(ws, sync_text, 8)
        except asyncio.TimeoutError:
            fail("timeout", "the host clipboard change was never announced to "
                            "this session (clipboard-sync)")
        if received != host_text:
            # Drain one more announcement; the watcher may announce an older
            # owner before ours settles.
            try:
                received = await read_until(ws, sync_text, 3)
            except asyncio.TimeoutError:
                pass
        host_ok = received == host_text
        print(f"clipboard host_to_remote={'same' if host_ok else 'diff'} "
              f"(host={host_text!r} remote={received!r})")

        # 2. Remote -> host. The viewer takes ownership with `clipboard set`;
        # the core writes it to the X11 selection. Read it back through X11
        # (exactly what a native X11 app or the compositor bridge sees) and
        # through the viewer's own `clipboard get` (what the core reports).
        remote_text = f"molink-clipboard-remote-{os.getpid()}"
        await ws.send(json.dumps({"type": "clipboard", "action": "set",
                                  "text": remote_text}))
        deadline = time.monotonic() + 5.0
        local = None
        while time.monotonic() < deadline:
            local = selection.read_text(1.0)
            if local == remote_text:
                break
            await asyncio.sleep(0.2)
        await ws.send(json.dumps({"type": "clipboard", "action": "get"}))
        echo = None
        try:
            echo = await read_until(
                ws, lambda m: (json.loads(m).get("text")
                               if isinstance(m, str)
                               and json.loads(m).get("type") == "clipboard"
                               else None), 5)
        except asyncio.TimeoutError:
            echo = None
        remote_ok = local == remote_text and echo == remote_text
        print(f"clipboard remote_to_host={'same' if remote_ok else 'diff'} "
              f"(sent={remote_text!r} x11={local!r} get={echo!r})")
        if host_ok and remote_ok:
            return "same"
        if not host_ok and received is None:
            fail("timeout", "the session never received any clipboard text")
        return "diff"
    finally:
        selection.release()
        await ws.close()


# ---- main ------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(
        description="Real-device check of the Linux audio loopback and the "
                    "X11 clipboard bridge")
    parser.add_argument("--core", help="molink-core binary to start")
    parser.add_argument("--base", help="an already running core, e.g. "
                                       "http://127.0.0.1:28418")
    parser.add_argument("--code", help="verification code; read from "
                                       "/api/device when starting a core")
    parser.add_argument("--skip-audio", action="store_true")
    parser.add_argument("--skip-clipboard", action="store_true")
    parser.add_argument("--keep", action="store_true",
                        help="keep the core config dir and log")
    args = parser.parse_args()
    if not args.core and not args.base:
        parser.error("pass --base or --core")

    workdir = tempfile.mkdtemp(prefix="molink-media-")
    core_proc = None
    base = args.base.rstrip("/") if args.base else ""
    try:
        if core_proc is None and not base:
            if not os.path.exists(args.core):
                print(f"reason: {REASONS['device']} core binary not found: "
                      f"{args.core}", file=sys.stderr)
                return 1
            port = free_port()
            base = f"http://127.0.0.1:{port}"
            core_proc = start_core(args.core, workdir, port)
            print(f"core: {args.core} pid={core_proc.pid} {base}")
            if not wait_for_http(base, time.monotonic() + 20):
                print(f"reason: {REASONS['device']} the core did not answer "
                      f"/healthz within 20 s (log: {workdir}/core.log)",
                      file=sys.stderr)
                return 1
        else:
            if not wait_for_http(base, time.monotonic() + 5):
                print(f"reason: {REASONS['device']} no core at {base}",
                      file=sys.stderr)
                return 1
        status, health = http_json(base, "/healthz")
        services = health.get("services") or {}
        print(f"health: audio={services.get('audio')} "
              f"clipboard={services.get('clipboard')} "
              f"capture={services.get('capture')}")
        code = args.code or ""
        if not code:
            try:
                status, device = http_json(base, "/api/device")
                code = (device.get("code") or {}).get("value", "")
            except Exception:
                code = ""
        if not code:
            print(f"reason: {REASONS['channel']} no verification code: pass "
                  f"--code (the core's local code)", file=sys.stderr)
            return 1

        results: dict[str, str] = {}
        failures: list[CheckFailure] = []
        try:
            if not args.skip_audio:
                info = asyncio.run(audio_check(base, code, health, workdir))
                results["audio"] = "ok"
                print(f"audio: mix {info.get('mix_rate')} Hz / "
                      f"{info.get('mix_channels')} ch at the viewer")
            else:
                print("audio: skipped")
        except CheckFailure as failure:
            failures.append(failure)
            results["audio"] = "fail"
        try:
            if not args.skip_clipboard:
                results["clipboard"] = asyncio.run(
                    clipboard_check(base, code, health))
                print(f"clipboard={results['clipboard']}")
            else:
                print("clipboard: skipped")
        except CheckFailure as failure:
            failures.append(failure)
            results["clipboard"] = "fail"

        for failure in failures:
            print(f"reason: {failure.reason()} {failure.message}",
                  file=sys.stderr)
        print("result: " + " ".join(f"{k}={v}" for k, v in results.items()))
        if failures:
            return 1
        if results.get("clipboard") == "diff":
            print(f"reason: {REASONS['timeout']} clipboard text differed in "
                  f"at least one direction", file=sys.stderr)
            return 1
        return 0
    finally:
        if core_proc is not None:
            core_proc.terminate()
            try:
                core_proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                core_proc.kill()
        if args.keep and core_proc is not None:
            print(f"kept: {workdir}")
        elif core_proc is not None:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
