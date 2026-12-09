#!/usr/bin/env python3
"""Tests for the address handling in tools/ipv6_lan_probe.py.

The probe itself needs a live core, a real global IPv6 and the `websockets`
package, so CI never runs it. The parts that are pure text/bytes handling are
where a wrong answer silently invalidates a run: `--lan-host auto` reading
`ip -6 addr` must skip `fe80::` and prefer a live address over a `deprecated`
one, and a session that reported success on a 0-tile "nothing changed" frame
would prove nothing about media. Both are pinned here.

Usage (from the repository root):
    python3 tools/test-ipv6-lan-probe.py
"""

from __future__ import annotations

import importlib.util
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PROBE = ROOT / "tools/ipv6_lan_probe.py"

# Two interfaces on one host, as `ip -6 addr show scope global` prints them:
# the privacy address of a rotated prefix is still there but deprecated, and
# the link-local address never appears at this scope but is checked anyway.
IP_OUTPUT = """\
2: enp7s0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 state UP qlen 1000
    inet6 240e:370:503:1831:da43:aeff:fe51:21fc/64 scope global deprecated dynamic noprefixroute
       valid_lft 2591994sec preferred_lft 0sec
    inet6 240e:370:502:43c1::f3e/128 scope global dynamic noprefixroute
       valid_lft 2591994sec preferred_lft 2591994sec
4: docker0: <NO-CARRIER,BROADCAST,MULTICAST,UP> mtu 1500 state DOWN
    inet6 fe80::42:acff:fe11:1/64 scope link
"""


def load_probe():
    spec = importlib.util.spec_from_file_location("ipv6_lan_probe", PROBE)
    if spec is None or spec.loader is None:
        raise SystemExit(f"cannot import {PROBE}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check(cases: list, name: str, got, want) -> None:
    if got != want:
        cases.append(f"{name}: got {got!r}, want {want!r}")


def packet(kind: int = 0x02, magic: bytes = b"MOLK", tiles: int = 15,
           codec: int = 1, flags: int = 1, width: int = 640,
           height: int = 360, payload_len: int = 921600,
           body: bool = True) -> bytes:
    """One wire packet: 32-byte header, then the 16-byte FRAME body header."""
    header = struct.pack("<4sBBHIIQI", magic, 1, kind, 0, 7, 42, 1, payload_len)
    header += b"\0\0\0\0"
    if not body:
        return header
    return header + struct.pack("<IHBBHHHH", 120, tiles, codec, flags,
                                width, height, 128, 128)


def main() -> int:
    probe = load_probe()
    failures: list[str] = []

    check(failures, "live address beats deprecated",
          probe.parse_global_ipv6(IP_OUTPUT), "240e:370:502:43c1::f3e")
    check(failures, "deprecated is the fallback",
          probe.parse_global_ipv6(
              "2: eth0: <UP>\n"
              "    inet6 240e:370:503:1831::5/64 scope global deprecated dynamic\n"),
          "240e:370:503:1831::5")
    check(failures, "link-local only means none",
          probe.parse_global_ipv6(
              "4: docker0: <DOWN>\n"
              "    inet6 fe80::42:acff:fe11:1/64 scope link\n"),
          None)
    check(failures, "no inet6 at all",
          probe.parse_global_ipv6("1: lo: <LOOPBACK,UP>\n    inet 127.0.0.1/8 scope host lo\n"),
          None)
    check(failures, "empty output", probe.parse_global_ipv6(""), None)
    check(failures, "brackets for a v6 literal",
          probe.authority("240e:370:502:43c1::f3e", 40971),
          "[240e:370:502:43c1::f3e]:40971")
    check(failures, "no brackets for a v4 literal",
          probe.authority("127.0.0.1", 40971), "127.0.0.1:40971")
    check(failures, "loopback v6 is bracketed too",
          probe.authority("::1", 40971), "[::1]:40971")

    # A frame the probe must count as a picture.
    shape = probe.frame_shape(packet())
    check(failures, "a frame with tiles is a picture", shape is not None, True)
    if shape:
        check(failures, "screen size comes from the body header",
              (shape["width"], shape["height"]), (640, 360))
        check(failures, "the tile grid is reported",
              (shape["tile_w"], shape["tile_h"]), (128, 128))
        check(failures, "codec 1 is raw bgra", shape["codec"], "bgra")
        check(failures, "frame flag bit 0 is the keyframe bit",
              shape["keyframe"], True)
        check(failures, "tile count is read, not assumed",
              shape["tiles"], 15)
        check(failures, "packet size is the whole wire packet",
              shape["bytes"], len(packet()))
    # A pull the host answers with "nothing changed" carries no picture, so
    # the caller must still see tiles == 0 rather than a bare success.
    empty = probe.frame_shape(packet(tiles=0))
    check(failures, "a 0-tile frame is parsed but has no picture",
          (empty or {}).get("tiles"), 0)
    check(failures, "a delta frame is not a keyframe",
          probe.frame_shape(packet(flags=2))["keyframe"], False)
    check(failures, "an unknown codec still parses",
          probe.frame_shape(packet(codec=99))["codec"], "99")
    check(failures, "a non-frame packet is not a frame",
          probe.frame_shape(packet(kind=0x01)), None)
    check(failures, "a bad magic is not a frame",
          probe.frame_shape(packet(magic=b"MOLX")), None)
    check(failures, "a header without its body is not a frame",
          probe.frame_shape(packet(body=False)), None)
    check(failures, "short garbage is not a frame", probe.frame_shape(b"MOLK"), None)

    if failures:
        for line in failures:
            print(f"FAIL: {line}")
        return 1
    print("probe tests passed: 22 cases")
    return 0


if __name__ == "__main__":
    sys.exit(main())
