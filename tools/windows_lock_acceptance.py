#!/usr/bin/env python3
"""W3 acceptance: Windows idle lock, driven through the real UI over VNC.

The idle lock is a *remote-browser* lock: the core only locks after a
non-loopback client has been seen, no authenticated session is open, and that
client has been idle for `lock_timeout` seconds. Loopback (the shell sitting
on the VM's own desktop) is exempt, so the local shell can never show the
lock. This script therefore:

  1. records the current `lock_timeout` (the persisted value the UI writes),
  2. drives Preferences over VNC and picks "1 minute" (the 60 s floor),
  3. verifies the persisted value really is 60,
  4. sends one authenticated `/api/activity` request over the guest's LAN
     address (non-loopback, so it counts as remote user activity),
  5. polls `/api/state` over the same address until `locked` flips to true,
  6. runs `sc query moLinkSession` once and captures one screenshot,
  7. restores the original dropdown value and verifies the file again.

Requirements: the `win10` QEMU guest, its VNC on 127.0.0.1:5900, the host
share `/home/zwy/vms/share` exported as `\\\\host.lan\\Data`, and `vncdo`
from vncdotool. Guest command lines are typed with `vncdo type`, which never
presses Shift, so every quoted/redirected command lives in a `.cmd` on the
share and is executed by bare name after `copy /y`.

Exit codes: 0 lock observed and settings restored; 1 lock not observed or a
precondition failed (settings are still restored); 2 bad invocation.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

# Web Preferences layout at the guest's 1280x800 framebuffer. The dialog is
# centered in the moLink window; these are the coordinates that were read off
# a real capture (`--dry-run` prints them so a changed layout is obvious).
GEAR = (1261, 64)
DIALOG_CLOSE = (987, 71)
LOCK_FIELD = (720, 277)
OPTION_Y0 = 318
OPTION_STEP = 25
TASKBAR_APP = (322, 783)
CONSOLE_FOCUS = (640, 400)

# The web Preferences offers these first, then the current value if it is not
# one of them, then "never" (0). Kept in sync with PreferencesControls.tsx.
BASE_OPTIONS = [30, 60, 120, 300, 900]


def option_list(original: int) -> list[int]:
    opts = list(BASE_OPTIONS)
    if original not in opts:
        opts.append(original)
    opts.append(0)
    return opts


def option_y(index: int) -> int:
    return OPTION_Y0 + OPTION_STEP * index


def option_label(seconds: int) -> str:
    return "never" if seconds == 0 else f"{seconds // 60} minute(s)"


def crlf(text: str) -> bytes:
    return ("\r\n".join(text.splitlines()) + "\r\n").encode("ascii")


def find_vncdo(explicit: str | None) -> str:
    if explicit:
        return explicit
    found = shutil.which("vncdo")
    if found:
        return found
    guess = Path.home() / ".local/bin/vncdo"
    if guess.exists():
        return str(guess)
    raise SystemExit("vncdo not found; pass --vncdo PATH")


class Guest:
    """Drive the guest through the VNC console and the host share."""

    def __init__(self, vncdo: str, server: str, share: Path,
                 out_dir: Path, dry_run: bool) -> None:
        self.vncdo = vncdo
        self.server = server
        self.share = share
        self.out_dir = out_dir
        self.dry_run = dry_run

    # ---- host share -----------------------------------------------------
    def put(self, name: str, body: str) -> Path:
        path = self.share / name
        if not self.dry_run:
            path.write_bytes(crlf(body))
        return path

    def clear(self, *names: str) -> None:
        if self.dry_run:
            return
        for name in names:
            for suffix in ("", ".done"):
                try:
                    (self.share / (name + suffix)).unlink()
                except FileNotFoundError:
                    pass

    def wait_for(self, name: str, timeout: float) -> str | None:
        if self.dry_run:
            return
        path = self.share / name
        deadline = time.time() + timeout
        while time.time() < deadline:
            if path.exists():
                # The guest may still be writing; require a stable read.
                first = path.read_bytes()
                time.sleep(0.4)
                if path.read_bytes() == first:
                    return first.decode("ascii", "replace")
            time.sleep(0.5)
        return None

    # ---- VNC ------------------------------------------------------------
    def vnc(self, *args: str) -> None:
        if self.dry_run:
            print(f"  [dry-run] vncdo {' '.join(args)}")
            return
        subprocess.run([self.vncdo, "-s", self.server, "-t", "40", *args],
                       check=True, capture_output=True, text=True)

    def click(self, point: tuple[int, int], pause: float = 1.0) -> None:
        self.vnc("move", str(point[0]), str(point[1]), "click", "1",
                 "pause", str(pause))

    def capture(self, path: Path) -> None:
        self.vnc("capture", str(path))

    # ---- windows --------------------------------------------------------
    def show_app(self) -> None:
        """Raise the moLink window above the console(s) via the taskbar."""
        self.click(TASKBAR_APP, pause=1.0)
        self.vnc("key", "esc", "pause", "0.5")

    def show_console(self) -> None:
        self.vnc("key", "alt-tab", "pause", "0.8")

    # ---- guest console --------------------------------------------------
    def open_console(self) -> None:
        self.vnc("key", "super-r", "pause", "1.0",
                 "key", "ctrl-a", "type", "cmd", "key", "enter", "pause", "2.0")

    def focus_console(self) -> None:
        self.click(CONSOLE_FOCUS, pause=0.5)

    def run_script(self, name: str, done: str, timeout: float = 25.0) -> None:
        """copy a share .cmd into the guest and run it, retrying the copy.

        The guest caches the share listing for 1-3 minutes, so a freshly
        written file can be invisible to the first `copy`.
        """
        if self.dry_run:
            self.focus_console()
            self.vnc("type", f"copy /y \\\\host.lan\\Data\\{name}",
                     "key", "enter", "pause", "1.2",
                     "type", name, "key", "enter")
            return
        attempt = 0
        while True:
            attempt += 1
            self.focus_console()
            self.vnc("type", f"copy /y \\\\host.lan\\Data\\{name}",
                     "key", "enter", "pause", "1.2",
                     "type", name, "key", "enter")
            if self.wait_for(done, timeout) is not None:
                return
            if attempt >= 4:
                raise RuntimeError(f"guest script {name} did not finish")
            # Stop whatever is sitting at the prompt, then re-copy.
            self.vnc("key", "ctrl-c", "pause", "0.5")
            time.sleep(8.0)

    def set_lock_ui(self, seconds: int, original: int) -> None:
        """Open Preferences and pick `seconds` from the auto-lock dropdown."""
        opts = option_list(original)
        if seconds not in opts:
            raise ValueError(f"{seconds} is not in the dropdown {opts}")
        index = opts.index(seconds)
        self.show_app()
        self.click(APP_TITLE_STRIP, pause=0.4)
        self.vnc("key", "esc", "pause", "0.5")
        self.click(GEAR, pause=1.5)
        if not self.dry_run:
            self.capture(self.out_dir / "w3-preferences.png")
        self.click(LOCK_FIELD, pause=0.8)
        self.click((LOCK_FIELD[0], option_y(index)), pause=1.5)
        self.click(DIALOG_CLOSE, pause=0.8)


READ_CMD = r"""@echo off
set OUT=\\host.lan\Data\w3rw.txt
echo ===LOCK_TIMEOUT=== > %OUT%
if exist "%APPDATA%\moLink\lock_timeout" (type "%APPDATA%\moLink\lock_timeout" >> %OUT%) else (echo ABSENT >> %OUT%)
echo ===SETTINGS=== >> %OUT%
findstr /b /c:"allow_remote_access" "%APPDATA%\moLink\settings" >> %OUT% 2>&1
findstr /b /c:"allow_web_client" "%APPDATA%\moLink\settings" >> %OUT% 2>&1
echo ===SC=== >> %OUT%
sc query moLinkSession >> %OUT% 2>&1
echo ===HELPER=== >> %OUT%
powershell -NoProfile -ExecutionPolicy Bypass -Command "Get-Content 'C:\ProgramData\moLink\service\service.log' -Tail 8" >> %OUT% 2>&1
echo ===END=== >> %OUT%
echo DONE > \\host.lan\Data\w3rw.done
"""

HOLD_CMD = r"""@echo off
set OUT=\\host.lan\Data\w3hold.txt
set URL=http://172.17.0.4:28418/api/state
set ACT=http://172.17.0.4:28418/api/activity
echo ===HOLD_START=== > %OUT%
powershell -NoProfile -ExecutionPolicy Bypass -Command "try{$d=(Invoke-WebRequest -UseBasicParsing -TimeoutSec 5 'http://127.0.0.1:28418/api/device').Content|ConvertFrom-Json; $t=$d.token; $h=@{Authorization=('Bearer '+$t)}; $null=Invoke-WebRequest -UseBasicParsing -Method POST -TimeoutSec 5 -Headers $h '%ACT%'; Add-Content -Encoding ascii '%OUT%' ('activity ok token='+$t.Substring(0,4))}catch{Add-Content -Encoding ascii '%OUT%' ('activity ERR '+$_.Exception.Message)}; for($i=1;$i -le 18;$i++){Start-Sleep -Seconds 5; try{$r=Invoke-WebRequest -UseBasicParsing -TimeoutSec 5 '%URL%'; $j=$r.Content|ConvertFrom-Json; $l=('t='+($i*5)+' locked='+$j.locked+' local='+$j.local+' timeout='+$j.lock_timeout+' open='+$j.open_sessions); Add-Content -Encoding ascii '%OUT%' $l; if($j.locked -eq $true){break}}catch{Add-Content -Encoding ascii '%OUT%' ('t='+($i*5)+' ERR '+$_.Exception.Message)}}"
echo ===SC=== >> %OUT%
sc query moLinkSession >> %OUT% 2>&1
echo ===END=== >> %OUT%
type %OUT%
echo DONE > \\host.lan\Data\w3hold.done
"""

RESTORE_CMD = r"""@echo off
copy /y \\host.lan\Data\w3lock-original.txt "%APPDATA%\moLink\lock_timeout" >nul
echo DONE > \\host.lan\Data\w3restore.done
"""


def parse_sections(text: str) -> dict[str, list[str]]:
    sections: dict[str, list[str]] = {}
    current = ""
    for raw in text.splitlines():
        line = raw.rstrip()
        if line.startswith("===") and line.endswith("==="):
            current = line.strip("=")
            sections[current] = []
        elif current:
            sections[current].append(line)
    return sections


def first_value(lines: list[str]) -> str:
    for line in lines:
        value = line.strip()
        if value:
            return value
    return ""


def state_line(lines: list[str]) -> str:
    for line in lines:
        if "STATE" in line:
            return " ".join(line.split())
    return "STATE <missing>"


def run(args: argparse.Namespace) -> int:
    share = Path(args.share).expanduser()
    out_dir = Path(args.out_dir).expanduser()
    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir.mkdir(parents=True, exist_ok=True)

    guest = Guest(find_vncdo(args.vncdo), args.vnc, share, out_dir,
                  args.dry_run)

    print("windows_lock_acceptance: W3 idle lock")
    print(f"  vnc={args.vnc} share={share} remote={args.remote_url}")
    print(f"  out={out_dir}")
    print("  plan:")
    print("   1. guest: read lock_timeout, allow_remote_access, sc query")
    print("   2. vnc: Preferences -> Auto lock -> 1 minute (60 s)")
    print("   3. guest: verify the persisted lock_timeout is 60")
    print(f"   4. guest: POST {args.remote_url}/api/activity, poll /api/state "
          "for locked=true (90 s)")
    print("   5. capture screenshot + sc query moLinkSession once")
    print("   6. restore the original dropdown value and verify")

    guest.put("w3rw.cmd", READ_CMD)
    guest.put("w3hold.cmd", HOLD_CMD)
    guest.put("w3restore.cmd", RESTORE_CMD)

    if not args.dry_run and not share.is_dir():
        print(f"error: share {share} is not a directory", file=sys.stderr)
        return 2

    # ---- baseline -------------------------------------------------------
    guest.open_console()
    guest.clear("w3rw")
    guest.run_script("w3rw.cmd", "w3rw.done", timeout=25)
    before_text = guest.wait_for("w3rw.txt", 5) or ""
    (out_dir / "w3-before.txt").write_text(before_text, encoding="utf-8")
    before = parse_sections(before_text)
    raw_lock = first_value(before.get("LOCK_TIMEOUT", []))
    remote_access = "allow_remote_access=1" in "\n".join(before.get("SETTINGS", []))
    if not args.dry_run:
        print(f"  baseline lock_timeout={raw_lock} remote_access={remote_access}")
        print(f"  baseline {state_line(before.get('SC', []))}")
    if args.dry_run:
        original = 600
    else:
        if not remote_access:
            print("error: allow_remote_access is off; the idle lock cannot be "
                  "observed from a non-loopback peer", file=sys.stderr)
            return 1
        try:
            original = int(raw_lock)
        except ValueError:
            print(f"error: lock_timeout file is '{raw_lock}'", file=sys.stderr)
            return 1

    # ---- set 60 s through the real UI ----------------------------------
    print("  step 2: setting auto lock to 1 minute")
    guest.set_lock_ui(60, original)

    guest.clear("w3rw")
    guest.run_script("w3rw.cmd", "w3rw.done", timeout=25)
    after_set_text = guest.wait_for("w3rw.txt", 5) or ""
    (out_dir / "w3-after-set.txt").write_text(after_set_text, encoding="utf-8")
    after_set = parse_sections(after_set_text)
    set_value = first_value(after_set.get("LOCK_TIMEOUT", []))
    if not args.dry_run:
        print(f"  persisted lock_timeout after UI change: {set_value}")
    if not args.dry_run and set_value != "60":
        print("error: the UI did not persist 60 s (got "
              f"{set_value!r}); aborting before waiting", file=sys.stderr)
        guest.set_lock_ui(original, original)
        return 1

    # ---- remote idle, then lock ----------------------------------------
    print("  step 4: remote activity, then wait for the idle lock")
    guest.clear("w3hold")
    guest.run_script("w3hold.cmd", "w3hold.done", timeout=140)
    hold_text = guest.wait_for("w3hold.txt", 5) or ""
    (out_dir / "w3-hold.txt").write_text(hold_text, encoding="utf-8")
    hold = parse_sections(hold_text)
    samples = hold.get("HOLD_START", [])
    locked = any(re.search(r"locked=True", line) for line in samples)
    last = samples[-1] if samples else "<no samples>"
    if not args.dry_run:
        print(f"  last sample: {last}")

    # ---- one screenshot + sc query -------------------------------------
    shot = out_dir / f"w3-locked-{stamp}.png"
    print("  step 5: screenshot + sc query")
    guest.focus_console()
    guest.vnc("type", "type \\\\host.lan\\Data\\w3hold.txt", "key", "enter",
              "pause", "1.0")
    if not args.dry_run:
        guest.capture(shot)
        guest.focus_console()
        guest.vnc("type", "exit", "key", "enter", "pause", "1.0")
    sc_state = state_line(hold.get("SC", []))
    helper = hold.get("SC", [])
    helper_lines = before.get("HELPER", [])
    helper_ok = any("helper launched on winsta0" in line or
                    "helper running in session 1" in line
                    for line in helper_lines)

    # ---- restore --------------------------------------------------------
    print(f"  step 6: restoring auto lock to {option_label(original)}")
    restored = False
    if args.dry_run:
        restored = True
    else:
        try:
            guest.set_lock_ui(original, original)
            guest.clear("w3rw")
            guest.run_script("w3rw.cmd", "w3rw.done", timeout=25)
            restored_text = guest.wait_for("w3rw.txt", 5) or ""
            (out_dir / "w3-after-restore.txt").write_text(
                restored_text, encoding="utf-8")
            restored_value = first_value(
                parse_sections(restored_text).get("LOCK_TIMEOUT", []))
            restored = restored_value == str(original)
            if restored:
                print(f"  restored lock_timeout={restored_value}")
        except Exception as exc:  # noqa: BLE001 - report, then force the file
            print(f"  UI restore failed: {exc}")
        if not restored:
            # Last resort: put the persisted file back. The running core keeps
            # 60 s until its next start, which the report states.
            (share / "w3lock-original.txt").write_bytes(
                f"{original}\r\n".encode("ascii"))
            guest.clear("w3restore")
            try:
                guest.run_script("w3restore.cmd", "w3restore.done", timeout=25)
                restored = True
                print(f"  restored lock_timeout file to {original} "
                      "(core restart required)")
            except Exception as exc:  # noqa: BLE001
                print(f"  file restore failed too: {exc}")

    print()
    if args.dry_run:
        print("dry-run: plan printed; no guest state was touched")
        return 0
    print(f"lock_triggered={str(locked).lower()}")
    print(f"screenshot={shot}")
    print(f"sc_state={sc_state}")
    print(f"helper_console_session={str(helper_ok).lower()}")
    print(f"restored={str(restored).lower()} (lock_timeout={original})")
    print(f"evidence={out_dir}")
    if not locked:
        print("hint: check that allow_remote_access=1, the guest address in "
              "--remote-url answers /api/state, and that no remote session "
              "was open during the wait", file=sys.stderr)
    if not helper_ok:
        print("hint: the service log has no recent 'helper launched on "
              "winsta0\\default ... session=1'; the helper is not in the "
              "console session", file=sys.stderr)
    return 0 if (locked and restored) else 1


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="W3 acceptance: Windows idle lock over VNC")
    parser.add_argument("--dry-run", action="store_true",
                        help="print the plan without touching the guest")
    parser.add_argument("--vnc", default="127.0.0.1::5900",
                        help="VNC server (default 127.0.0.1::5900)")
    parser.add_argument("--share", default="/home/zwy/vms/share",
                        help="host directory exported as \\\\host.lan\\Data")
    parser.add_argument("--remote-url", default="http://172.17.0.4:28418",
                        help="the guest's own LAN URL, used as a non-loopback "
                             "peer for /api/activity and /api/state")
    parser.add_argument("--out-dir", default="/tmp/molink-w3",
                        help="where screenshots and evidence are written")
    parser.add_argument("--vncdo", default=None, help="path to vncdo")
    args = parser.parse_args(argv)
    try:
        return run(args)
    except subprocess.CalledProcessError as exc:
        print(f"vncdo failed ({exc.returncode}): {exc.stderr}", file=sys.stderr)
        return 1
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
