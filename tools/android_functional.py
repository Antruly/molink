#!/usr/bin/env python3
"""Drive the Android client against a host running on the same machine.

The emulator reaches its host at 10.0.2.2, so the host core started by CI is
addressable exactly like a machine on the LAN. The app already accepts the
address and code as intent extras (that is how a received link opens it), so
the test uses that path instead of typing into the form: `adb shell input
text` depends on the IME and on focus, and when either is off it silently
lands nothing — which looks exactly like a broken app.

Usage:
    android_functional.py --apk <path> --host 10.0.2.2 --port <n> \
        [--code <code>] [--adb <path>]

Exit code is non-zero as soon as one assertion fails, so a CI job can gate on
it. --code is optional: when omitted the code is read from the host's
/api/device over the runner's loopback, which is how CI supplies it.
"""

import argparse
import json
import os
import re
import struct
import subprocess
import sys
import time
import urllib.request

PACKAGE = "com.molink.remote"


def run(adb: str, *args: str, check: bool = False) -> str:
    result = subprocess.run([adb, *args], capture_output=True, text=True)
    if check and result.returncode != 0:
        raise RuntimeError(f"adb {' '.join(args)}: {result.stderr.strip()}")
    return result.stdout


def shell(adb: str, *args: str) -> str:
    return run(adb, "shell", *args)


def dump(adb: str) -> str:
    """The current UI hierarchy, or "" when the dump did not succeed.

    `uiautomator dump` can fail while the window is animating or the GPU
    process is restarting; the old /sdcard/ui.xml would still be there and
    `cat` would return a stale screen. Removing the file first and requiring
    uiautomator's own success line keeps a stale or empty document from
    standing in for the live UI.
    """
    shell(adb, "rm", "-f", "/sdcard/ui.xml")
    result = subprocess.run(
        [adb, "shell", "uiautomator", "dump", "/sdcard/ui.xml"],
        capture_output=True, text=True,
    )
    if "dumped to" not in result.stdout:
        return ""
    xml = shell(adb, "cat", "/sdcard/ui.xml")
    return xml if "<hierarchy" in xml else ""


def bounds_of(xml: str, resource: str) -> tuple:
    match = re.search(
        r'resource-id="%s:id/%s"[^>]*?bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"'
        % (re.escape(PACKAGE), re.escape(resource)),
        xml,
    )
    if not match:
        return ()
    x1, y1, x2, y2 = (int(value) for value in match.groups())
    return ((x1 + x2) // 2, (y1 + y2) // 2)


def text_of(xml: str, resource: str) -> str:
    match = re.search(
        r'resource-id="%s:id/%s"[^>]*?text="([^"]*)"'
        % (re.escape(PACKAGE), re.escape(resource)),
        xml,
    )
    return match.group(1) if match else ""


def host_json(port: int, path: str) -> dict:
    with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=5) as reply:
        return json.loads(reply.read())


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--apk", required=True)
    parser.add_argument("--host", default="10.0.2.2")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--code", default="")
    parser.add_argument("--adb", default=os.environ.get("ADB", "adb"))
    parser.add_argument("--timeout", type=float, default=90.0)
    args = parser.parse_args()

    failures = []

    def check(condition: bool, message: str) -> None:
        if condition:
            print(f"ok: {message}")
        else:
            print(f"FAIL: {message}", file=sys.stderr)
            failures.append(message)

    code = args.code or host_json(args.port, "/api/device")["code"]["value"]

    run(args.adb, "install", "-r", "-g", args.apk, check=True)
    shell(args.adb, "am", "force-stop", PACKAGE)
    # The extras are the app's own deep-entry contract, not a test backdoor:
    # HostSetupActivity prefills from them, and the test still taps connect
    # like a person would.
    shell(
        args.adb, "am", "start", "-n", f"{PACKAGE}/.HostSetupActivity",
        "--es", "host", args.host,
        "--ei", "port", str(args.port),
        "--es", "code", code,
    )
    time.sleep(5)

    # uiautomator does not expose EditText contents for this layout, so the
    # prefilled values cannot be read back; the connection below is the real
    # assertion that they arrived.
    xml = dump(args.adb)

    target = bounds_of(xml, "button_connect")
    check(bool(target), "the connect button is on screen")
    if target:
        shell(args.adb, "input", "tap", str(target[0]), str(target[1]))

    deadline = time.time() + args.timeout
    ui_live = False
    returned_to_setup = False
    host_sessions = 0
    while time.time() < deadline:
        time.sleep(2)
        xml = dump(args.adb)
        if not xml:
            continue
        if "input_address" in xml or "button_connect" in xml:
            # Still on the setup screen. If the session screen was on screen
            # earlier and the app went back to setup, the session ended on
            # its own -- stop waiting and report it rather than spinning
            # until the timeout.
            if ui_live:
                returned_to_setup = True
                break
            continue
        if "text_status" in xml:
            ui_live = True
            if re.search(r'text="Ready"', xml) is not None:
                break
        try:
            host_sessions = int(host_json(args.port, "/api/state").get("open_sessions", 0))
        except Exception:
            host_sessions = 0

    # Read the screen one last time: a Ready label seen earlier does not
    # count if the client has since dropped back to the setup screen or the
    # session status has changed. The host's /api/state open_sessions counter
    # does not include a web client that connects over the same page it was
    # served, so it is reported, not asserted.
    xml = dump(args.adb)
    on_setup = ("input_address" in xml or "button_connect" in xml) if xml else False
    ready_text = (not on_setup) and re.search(r'text="Ready"', xml) is not None
    if not ui_live:
        ui_live = "text_status" in xml
    try:
        state = host_json(args.port, "/api/state")
        host_sessions = int(state.get("open_sessions", 0))
    except Exception:
        state = {}
    capture = state.get("capture") or {}

    check(ui_live and not on_setup and not returned_to_setup,
          "the client left the setup screen (MainActivity in front)")

    # The app's own status line is the authority on whether the session came
    # up: it only reads "Ready" once frames are flowing.
    check(ready_text, "the client reports the session is Ready")
    if returned_to_setup or (ui_live and on_setup and not ready_text):
        print("note: the client was back on the setup screen when checked")
    print(f"note: host reports open_sessions={host_sessions} "
          f"capture.running={capture.get('running')}")

    png = subprocess.run([args.adb, "exec-out", "screencap", "-p"],
                         capture_output=True).stdout
    # A mostly-black remote desktop compresses to a few KB; the PNG signature
    # and the IHDR dimensions are what prove the capture is real, not its size.
    is_png = png[:8] == b"\x89PNG\r\n\x1a\n"
    width = height = 0
    if is_png and len(png) >= 24:
        width, height = struct.unpack(">II", png[16:24])
    check(is_png and width >= 100 and height >= 100 and len(png) > 2000,
          f"a screenshot was captured ({len(png)} bytes, {width}x{height})")
    with open("android-session.png", "wb") as handle:
        handle.write(png)

    logcat = shell(args.adb, "logcat", "-d", "-t", "400")
    check("FATAL EXCEPTION" not in logcat, "no crash in logcat")
    alive = shell(args.adb, "pidof", PACKAGE).strip()
    check(bool(alive), f"client process is alive ({alive})")

    if failures:
        print("ui at the end:\n" + xml[:3000], file=sys.stderr)
        pid = shell(args.adb, "pidof", PACKAGE).strip().split()
        if pid:
            print(f"app logcat (pid {pid[0]}):\n" +
                  shell(args.adb, "logcat", "-d", "--pid", pid[0], "-t", "200"),
                  file=sys.stderr)
        print("resumed activity:\n" +
              shell(args.adb, "dumpsys", "activity", "activities", "|", "grep",
                    "mResumedActivity"), file=sys.stderr)
        print("host device state:\n" + json.dumps(host_json(args.port, "/api/device")),
              file=sys.stderr)
        print(f"\n{len(failures)} check(s) failed", file=sys.stderr)
        return 1
    print("\nall android checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
