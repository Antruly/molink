#!/usr/bin/env python3
"""Drive the Android client against a host running on the same machine.

The emulator reaches its host at 10.0.2.2, so the host core started by CI is
addressable exactly like a machine on the LAN. The script installs the APK,
fills the connect form through uiautomator bounds (tapping raw coordinates is
unreliable once the keyboard shifts the layout), then asserts that the session
reaches the control state and paints a canvas.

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


def dump_bounds(adb: str) -> dict:
    """resource-id -> (x, y) centre of the view, read from a fresh dump."""
    shell(adb, "uiautomator", "dump", "/sdcard/ui.xml")
    xml = shell(adb, "cat", "/sdcard/ui.xml")
    bounds = {}
    for match in re.finditer(
        r'resource-id="%s:id/(\w+)"[^>]*?bounds="\[(\d+),(\d+)\]\[(\d+),(\d+)\]"'
        % re.escape(PACKAGE),
        xml,
    ):
        name, x1, y1, x2, y2 = match.groups()
        bounds[name] = ((int(x1) + int(x2)) // 2, (int(y1) + int(y2)) // 2)
    return bounds


def field_text(adb: str, resource: str) -> str:
    shell(adb, "uiautomator", "dump", "/sdcard/ui.xml")
    xml = shell(adb, "cat", "/sdcard/ui.xml")
    match = re.search(
        r'resource-id="%s:id/%s"[^>]*?text="([^"]*)"'
        % (re.escape(PACKAGE), re.escape(resource)),
        xml,
    )
    return match.group(1) if match else ""


def fill(adb: str, resource: str, text: str) -> None:
    bounds = dump_bounds(adb)
    if resource not in bounds:
        raise RuntimeError(f"{resource} not on screen: {sorted(bounds)}")
    x, y = bounds[resource]
    shell(adb, "input", "tap", str(x), str(y))
    time.sleep(0.8)
    # clear without ctrl+a (unreliable across IMEs): jump to the end, then
    # delete generously. A leftover prefix would silently corrupt the address
    # and the app would fail to connect for a reason nobody can see.
    shell(adb, "input", "keyevent", "123")
    for _ in range(len(text) + 24):
        shell(adb, "input", "keyevent", "67")
    run(adb, "shell", "input", "text", text)
    time.sleep(0.8)
    got = field_text(adb, resource)
    if got != text:
        raise RuntimeError(f"{resource} holds {got!r}, expected {text!r}")
    shell(adb, "input", "keyevent", "4")  # hide the keyboard again
    time.sleep(0.8)


def tap(adb: str, resource: str) -> None:
    bounds = dump_bounds(adb)
    if resource not in bounds:
        raise RuntimeError(f"{resource} not on screen: {sorted(bounds)}")
    x, y = bounds[resource]
    shell(adb, "input", "tap", str(x), str(y))


def host_code(port: int) -> str:
    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/device", timeout=5) as reply:
        return json.loads(reply.read())["code"]["value"]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--apk", required=True)
    parser.add_argument("--host", default="10.0.2.2")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--code", default="")
    parser.add_argument("--adb", default=os.environ.get("ADB", "adb"))
    parser.add_argument("--timeout", type=float, default=60.0)
    args = parser.parse_args()

    failures = []

    def check(condition: bool, message: str) -> None:
        if condition:
            print(f"ok: {message}")
        else:
            print(f"FAIL: {message}", file=sys.stderr)
            failures.append(message)

    code = args.code or host_code(args.port)
    run(args.adb, "install", "-r", "-g", args.apk, check=True)
    shell(args.adb, "am", "force-stop", PACKAGE)
    shell(args.adb, "am", "start", "-n", f"{PACKAGE}/.HostSetupActivity")
    time.sleep(5)

    fill(args.adb, "input_address", f"{args.host}:{args.port}")
    fill(args.adb, "input_code", code)
    tap(args.adb, "button_connect")

    deadline = time.time() + args.timeout
    state = ""
    while time.time() < deadline:
        time.sleep(2)
        shell(args.adb, "uiautomator", "dump", "/sdcard/ui.xml")
        xml = shell(args.adb, "cat", "/sdcard/ui.xml")
        resumed = shell(args.adb, "dumpsys", "activity", "activities")
        on_control_screen = "MainActivity" in resumed and "input_address" not in xml
        if on_control_screen:
            state = "live"
            break
        shell(args.adb, "uiautomator", "dump", "/sdcard/ui.xml")
        xml = shell(args.adb, "cat", "/sdcard/ui.xml")
        if "Load failed" in xml or "无法连接" in xml:
            state = "failed"
            break
    if state != "live":
        shell(args.adb, "uiautomator", "dump", "/sdcard/ui.xml")
        print("ui at failure:\n" + shell(args.adb, "cat", "/sdcard/ui.xml")[:4000],
              file=sys.stderr)
        print("logcat tail:\n" + shell(args.adb, "logcat", "-d", "-t", "200"),
              file=sys.stderr)
    check(state == "live", f"session reached the control state (state={state or 'timeout'})")

    shell(args.adb, "exec-out", "screencap", "-p")
    screenshot = subprocess.run(
        [args.adb, "exec-out", "screencap", "-p"], capture_output=True
    ).stdout
    # A mostly-black remote desktop compresses to a few KB; the PNG signature
    # and the IHDR dimensions are what prove the capture is real, not its size.
    is_png = screenshot[:8] == b"\x89PNG\r\n\x1a\n"
    width = height = 0
    if is_png and len(screenshot) >= 24:
        width, height = struct.unpack(">II", screenshot[16:24])
    check(is_png and width >= 100 and height >= 100 and len(screenshot) > 2000,
          f"a screenshot was captured ({len(screenshot)} bytes, {width}x{height})")
    with open("android-session.png", "wb") as handle:
        handle.write(screenshot)

    # The client claiming a control screen is one thing; the host agreeing that
    # a session is open is what proves the two ends actually met. Give it time:
    # the WebView finishes painting the control screen before the socket is up.
    host_state = None
    host_deadline = time.time() + 40
    while time.time() < host_deadline:
        try:
            host_state = json.loads(
                urllib.request.urlopen(
                    f"http://127.0.0.1:{args.port}/api/state", timeout=5
                ).read()
            )
            if int(host_state.get("open_sessions", 0)) >= 1:
                break
        except Exception:
            host_state = None
        time.sleep(2)

    try:
        state = host_state if host_state is not None else json.loads(
            urllib.request.urlopen(
                f"http://127.0.0.1:{args.port}/api/state", timeout=5
            ).read()
        )
        sessions = int(state.get("open_sessions", 0))
        capturing = bool((state.get("capture") or {}).get("running"))
        check(sessions >= 1, f"the host reports an open session (open_sessions={sessions})")
        check(capturing, f"the host is capturing for it (capture.running={capturing})")
    except Exception as error:  # noqa: BLE001 - the failure message is the report
        check(False, f"host state readable from the runner ({error})")

    crash = shell(args.adb, "logcat", "-d", "-t", "400")
    check("FATAL EXCEPTION" not in crash, "no crash in logcat")
    alive = shell(args.adb, "pidof", PACKAGE).strip()
    check(bool(alive), f"client process is alive ({alive})")

    if failures:
        print(f"\n{len(failures)} check(s) failed", file=sys.stderr)
        return 1
    print("\nall android checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
