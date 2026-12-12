#!/usr/bin/env python3
"""Checks the host's side of the WebRTC handshake against a real core.

Starts molink-core (a build with MOLINK_ENABLE_WEBRTC=ON), opens one session
that advertises `webrtc` in hello, and expects one of two consistent answers:

  * the host can encode the H.264 stream this track carries: `welcome.webrtc`
    is true and an `rtc-offer` arrives with a video section, a data channel
    and H.264 named in the SDP;
  * it cannot (no NVENC and no software H.264): `welcome.webrtc` is false, no
    offer is sent, and the welcome names H.264 as missing. A track that
    connects and never shows a picture is the failure this rule prevents.

which is everything the browser needs to answer. The answer itself needs a
real RTCPeerConnection, so it is not exercised here (the C++ loopback test
covers the full exchange).

Usage:
  python3 tools/smoke_webrtc_offer.py [--core build/webrtc/molink-core]
"""

import argparse
import asyncio
import json
import os
import subprocess
import sys
import time

try:
    import websockets
except ImportError:  # pragma: no cover - environment, not logic
    sys.exit("this check needs the `websockets` package")


def start_core(core: str) -> tuple[subprocess.Popen, int, str]:
    proc = subprocess.Popen(
        [core, "--host", "127.0.0.1", "--port", "0", "--no-capture",
         "--no-input", "--no-clipboard", "--print-ready"],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
    )
    deadline = time.time() + 20
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            break
        if '"event":"ready"' in line:
            ready = json.loads(line)
            return proc, int(ready["port"]), ready["token"]
    proc.kill()
    raise RuntimeError("molink-core did not report ready")


async def run(core: str) -> int:
    proc, port, token = start_core(core)
    failures = []
    try:
        url = f"ws://127.0.0.1:{port}/ws/session"
        async with websockets.connect(url, max_size=None) as ws:
            await ws.send(json.dumps({
                "type": "hello", "token": token, "protocol": 1,
                "client": "smoke", "webrtc": True,
                # A real browser declares the decoder it would use for the
                # track, so a host that cannot encode H.264 has a viewer to
                # name it to in `codecs_refused`.
                "h264_stream": True,
                "capabilities": {"video": {"h264": True, "webrtc": True}},
            }))
            welcome = None
            offer = None
            # A host with no H.264 stream encoder answers `webrtc=false` and
            # sends no offer; give a stray one 3 s to show up instead of the
            # full window.
            end = asyncio.get_running_loop().time() + 10
            while asyncio.get_running_loop().time() < end and offer is None:
                try:
                    message = await asyncio.wait_for(ws.recv(), timeout=0.5)
                except asyncio.TimeoutError:
                    if welcome is not None and welcome.get("webrtc") is not True:
                        break
                    continue
                if not isinstance(message, str):
                    continue
                document = json.loads(message)
                if document.get("type") == "welcome":
                    welcome = document
                elif document.get("type") == "rtc-offer":
                    offer = document

            if welcome is None:
                failures.append("no welcome")
            elif welcome.get("webrtc") is True:
                # A host that advertises the track must offer one the browser
                # can answer, and it must carry the H.264 the page decodes.
                if offer is None:
                    failures.append("no rtc-offer was sent")
                else:
                    sdp = offer.get("sdp", "")
                    if "m=video" not in sdp:
                        failures.append("the offer has no video section")
                    if "m=application" not in sdp:
                        failures.append("the offer has no data channel section")
                    if "H264" not in sdp:
                        failures.append("the offer does not name H.264")
                    print(f"offer: {len(sdp)} bytes, "
                          f"video={'m=video' in sdp}, "
                          f"data={'m=application' in sdp}, "
                          f"h264={'H264' in sdp}")
            else:
                # No encoder, no track: the whole point is that the page is not
                # handed a peer that connects and then stays black.
                if offer is not None:
                    failures.append("welcome says no webrtc but an offer was sent")
                codecs = welcome.get("stream_codecs") or []
                refused = welcome.get("codecs_refused") or []
                if "h264" not in refused and "h264" not in codecs:
                    failures.append(
                        "welcome offers no track but does not name H.264 as the "
                        f"missing encoder (stream_codecs={codecs}, "
                        f"codecs_refused={refused})")
                print(f"no track: welcome.webrtc=false, "
                      f"stream_codecs={codecs}, codecs_refused={refused}, "
                      f"offer=none (host has no H.264 stream encoder)")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()

    for failure in failures:
        print(f"FAIL: {failure}")
    print("SMOKE", "PASS" if not failures else "FAIL")
    return 0 if not failures else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--core",
        default=os.path.join(os.path.dirname(__file__), "..", "build",
                             "webrtc", "molink-core"),
    )
    args = parser.parse_args()
    return asyncio.run(run(args.core))


if __name__ == "__main__":
    sys.exit(main())
